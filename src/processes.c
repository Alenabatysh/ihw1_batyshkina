#include "io.h"
#include "rng.h"
#include "simulation.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

// Complete the configured service interval even if SIGINT/SIGTERM interrupts
// nanosleep. Shutdown stops new arrivals, but already queued customers finish.
static void sleep_for_service(int milliseconds) {
  if (milliseconds <= 0)
    return;
  struct timespec remaining = {
      .tv_sec = milliseconds / 1000,
      .tv_nsec = (long)(milliseconds % 1000) * 1000000L};
  while (nanosleep(&remaining, &remaining) == -1 && errno == EINTR) {
  }
}

// A semaphore notification normally wakes the cashier immediately. A bounded
// wait also makes the queue itself the source of truth: if a notification is
// lost during an unusual shutdown race, the cashier rechecks the queue instead
// of blocking forever. The timeout is deliberately small and does not create
// a busy loop.
static int wait_for_customer(sem_t *ready_sem) {
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline) == -1)
    return -1;

  deadline.tv_nsec += 250L * 1000L * 1000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000L;
  }

  while (sem_timedwait(ready_sem, &deadline) == -1) {
    if (errno == EINTR)
      continue;
    if (errno == ETIMEDOUT)
      return 0;
    return -1;
  }
  return 0;
}

// Cashier process routine: loops, serving customers one by one
void cashier_process(Simulation *sim, int cashier_id) {
  // Validate role parameters before indexing shared arrays or semaphore sets.
  if (sim == NULL || cashier_id < 0 || cashier_id >= NUM_CASHIERS) {
    fprintf(stderr, "Cashier: invalid cashier id %d\n", cashier_id);
    return;
  }
  while (1) {
    // Check for termination conditions
    sem_wait_retry(MUTEX_STATS);
    int all_processed =
        (sim->stats.total_served + sim->stats.total_left_no_service >=
         sim->stats.total_arrived);
    sem_post(MUTEX_STATS);

    // entrance_closed is written under MUTEX_TIME, so read it under the same
    // semaphore rather than relying on an unrelated statistics lock.
    sem_wait_retry(MUTEX_TIME);
    int entrance_closed = sim->entrance_closed;
    sem_post(MUTEX_TIME);

    // Cashiers keep serving people already in their queues during graceful
    // shutdown. The generator closes the entrance after all customer children
    // have either completed checkout or left without service.

    // If entrance is closed and queue is empty + all customers processed, exit
    if (entrance_closed) {
      sem_wait_retry(MUTEX_QUEUE(cashier_id));
      int q_size = sim->queues[cashier_id].size;
      sem_post(MUTEX_QUEUE(cashier_id));

      if (q_size == 0 && all_processed) {
        break;
      }
    }

    // Wait for a notification, but periodically re-check the queue in case
    // an unexpected shutdown/interruption race lost a wake-up token.
    if (wait_for_customer(CUSTOMERS_READY(cashier_id)) == -1) {
      perror("cashier: sem_timedwait");
      return;
    }

    // Extract the first customer from queue under lock
    sem_wait_retry(MUTEX_QUEUE(cashier_id));
    if (sim->queues[cashier_id].size == 0) {
      sem_post(MUTEX_QUEUE(cashier_id));
      continue; // Spurious wakeup
    }

    int cust_id = sim->queues[cashier_id].customer_ids[0];
    // Shift queue left to remove the served customer
    for (int i = 0; i < sim->queues[cashier_id].size - 1; i++) {
      sim->queues[cashier_id].customer_ids[i] =
          sim->queues[cashier_id].customer_ids[i + 1];
    }
    sim->queues[cashier_id].size--;
    sem_post(MUTEX_QUEUE(cashier_id));

    // Mark cashier as busy (for display)
    sem_wait_retry(MUTEX_QUEUE(cashier_id));
    sim->cashiers[cashier_id].is_sleeping = 0;
    sim->cashiers[cashier_id].current_customer_id = cust_id;
    sem_post(MUTEX_QUEUE(cashier_id));

    Customer *cust = &sim->customers[cust_id];

    // Record service start time
    sem_wait_retry(MUTEX_TIME);
    cust->service_start_time = sim->current_time;
    sem_post(MUTEX_TIME);

    int service_time = cust->items_count * sim->config.item_service_time;

    io_printf_log(
        "Cashier %d starts serving customer %d (items: %d, time: %d sec)\n",
        cashier_id, cust_id, cust->items_count, service_time);

    sleep_for_service(service_time * sim->config.time_scale);

    // Update statistics under lock
    sem_wait_retry(MUTEX_STATS);
    sim->cashiers[cashier_id].total_served++;
    sim->cashiers[cashier_id].total_service_time += service_time;
    sim->stats.total_served++;
    cust->total_wait_time = cust->service_start_time - cust->shopping_done_time;
    sim->stats.total_wait_time += cust->total_wait_time;
    sem_post(MUTEX_STATS);

    io_printf_log("Cashier %d finished serving customer %d\n", cashier_id,
                  cust_id);

    // Mark cashier as idle
    sem_wait_retry(MUTEX_QUEUE(cashier_id));
    sim->cashiers[cashier_id].current_customer_id = -1;
    sim->cashiers[cashier_id].is_sleeping = 1;
    sem_post(MUTEX_QUEUE(cashier_id));

    // Signal the customer that service is done
    sem_post(SERVICE_DONE(cust_id));
  }
}

// Customer process routine: shops, chooses queue, waits for service
void customer_process(Simulation *sim, int customer_id) {
  if (sim == NULL || customer_id < 0 || customer_id >= MAX_CUSTOMERS)
    return;
  Customer *cust = &sim->customers[customer_id];

  // Simulate shopping time
  int shop_time =
      rng_range(sim->config.shopping_time_min, sim->config.shopping_time_max);
  usleep(shop_time * 1000 * sim->config.time_scale);

  // If Ctrl+C pressed while shopping — leave without service
  if (sim->interrupted) {
    sem_wait_retry(MUTEX_STATS);
    sim->stats.total_left_no_service++;
    sem_post(MUTEX_STATS);
    return;
  }

  // Record shopping completion time
  sem_wait_retry(MUTEX_TIME);
  cust->shopping_done_time = sim->current_time;
  sem_post(MUTEX_TIME);

  // Accumulate shopping time statistics
  sem_wait_retry(MUTEX_STATS);
  sim->stats.total_shopping_time +=
      (cust->shopping_done_time - cust->arrival_time);
  sem_post(MUTEX_STATS);

  io_printf_log("Customer %d finished shopping\n", cust->id);

  // Choose queue according to configured strategy
  sem_wait_retry(MUTEX_QUEUE(0));
  sem_wait_retry(MUTEX_QUEUE(1));

  int q_id = 0;
  if (sim->config.queue_strategy == STRATEGY_SHORTEST) {
    q_id = (sim->queues[0].size <= sim->queues[1].size) ? 0 : 1;
  } else if (sim->config.queue_strategy == STRATEGY_FIRST) {
    q_id = 0;
  } else {
    q_id = rng_range(0, NUM_CASHIERS - 1);
  }

  sem_post(MUTEX_QUEUE(1));
  sem_post(MUTEX_QUEUE(0));

  cust->queue_id = q_id;
  io_printf_log("Customer %d chooses queue %d\n", cust->id, q_id);

  // Another Ctrl+C check before joining queue
  if (sim->interrupted) {
    sem_wait_retry(MUTEX_STATS);
    sim->stats.total_left_no_service++;
    sem_post(MUTEX_STATS);
    return;
  }

  // Try to join the chosen queue
  int final_q = q_id;
  sem_wait_retry(MUTEX_QUEUE(final_q));

  if (sim->queues[final_q].size >= sim->queues[final_q].capacity) {
    sem_post(MUTEX_QUEUE(final_q));

    // Queue is full — try the other one
    int alt_id = (final_q == 0) ? 1 : 0;
    sem_wait_retry(MUTEX_QUEUE(alt_id));

    if (sim->queues[alt_id].size >= sim->queues[alt_id].capacity) {
      // Both queues are full — leave without service
      sem_post(MUTEX_QUEUE(alt_id));
      sem_wait_retry(MUTEX_STATS);
      sim->stats.total_left_no_service++;
      sem_post(MUTEX_STATS);
      io_printf_log("Both queues full! Customer %d leaves without service\n",
                    cust->id);
      return;
    }

    io_printf_log("Queue %d full, customer %d switches to queue %d\n", final_q,
                  cust->id, alt_id);
    final_q = alt_id;
  }

  // Add customer ID to the queue
  sim->queues[final_q].customer_ids[sim->queues[final_q].size++] = cust->id;
  cust->queue_id = final_q;

  // Update max queue size stats
  sem_wait_retry(MUTEX_STATS);
  if (final_q == 0 && sim->queues[final_q].size > sim->stats.max_queue_0_size)
    sim->stats.max_queue_0_size = sim->queues[final_q].size;
  if (final_q == 1 && sim->queues[final_q].size > sim->stats.max_queue_1_size)
    sim->stats.max_queue_1_size = sim->queues[final_q].size;
  sem_post(MUTEX_STATS);

  sem_post(MUTEX_QUEUE(final_q));

  // Wake up cashier of that queue
  sem_post(CUSTOMERS_READY(final_q));

  // Wait until cashier signals our service is complete
  sem_wait_retry(SERVICE_DONE(cust->id));
}