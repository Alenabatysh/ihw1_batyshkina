#include "config.h"
#include "io.h"
#include "network.h"
#include "rng.h"
#include "simulation.h"
#include "types.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SHM_NAME "/supermarket_shm"
static Simulation *g_sim = NULL; // Global pointer for SIGINT handler

// SIGINT/SIGTERM handler: stop new arrivals and wake idle cashiers.
// Do not release SERVICE_DONE: a customer waiting for checkout must remain
// blocked until a cashier actually completes service, otherwise statistics
// can report a customer as served when the cashier was interrupted mid-checkout.
void sigint_handler(int sig) {
  (void)sig;
  if (g_sim != NULL) {
    Simulation *sim = g_sim;
    sim->interrupted = 1;
    for (int i = 0; i < NUM_CASHIERS; i++)
      (void)sem_post(CUSTOMERS_READY(i));
  }
}

// entry point: init, UDP publisher, cashiers, generator and cleanup.
int main(int argc, char *argv[]) {
  if (argc < 2) {
    printf("Usage: %s <role> [args]\n", argv[0]);
    printf("Roles: init, publisher-udp <server_ip> <port>,\n");
    printf("       cashier <id>, generator, cleanup\n");
    return 1;
  }

  const char *role = argv[1];
  int shm_fd;
  Simulation *sim;

  // init (create shared memory + semaphores)
  if (strcmp(role, "init") == 0) {
    Config config;
    config_set_defaults(&config);

    if (argc > 2) {
      if (config_load(argv[2], &config) != STATUS_OK) {
        printf("ERROR: Failed to load config file: %s\n", argv[2]);
        return 1;
      }
    }

    if (config_validate(&config) != STATUS_OK) {
      printf("ERROR: Invalid configuration!\n");
      return 1;
    }

    rng_init(config.random_seed);
    io_init_log("simulation.log");
    config_print(&config);

    // Create and map shared memory
    shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (shm_fd < 0) {
      perror("shm_open");
      return 1;
    }
    if (ftruncate(shm_fd, (off_t)sizeof(Simulation)) == -1) {
      perror("ftruncate");
      close(shm_fd);
      shm_unlink(SHM_NAME);
      return 1;
    }
    sim = mmap(NULL, sizeof(Simulation), PROT_READ | PROT_WRITE, MAP_SHARED,
               shm_fd, 0);
    if (sim == MAP_FAILED) {
      perror("mmap");
      close(shm_fd);
      shm_unlink(SHM_NAME);
      return 1;
    }
    if (sim_init(sim, &config) != STATUS_OK) {
      fprintf(stderr, "ERROR: failed to initialize semaphores.\n");
      munmap(sim, sizeof(Simulation));
      close(shm_fd);
      shm_unlink(SHM_NAME);
      return 1;
    }

    munmap(sim, sizeof(Simulation));
    close(shm_fd);
    printf("Shared memory and semaphores initialized.\n");
    return 0;
  }
  // cleanup (print stats + free resources)
  else if (strcmp(role, "cleanup") == 0) {
    shm_fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (shm_fd == -1)
      return 1;
    sim = mmap(NULL, sizeof(Simulation), PROT_READ | PROT_WRITE, MAP_SHARED,
               shm_fd, 0);
    if (sim == MAP_FAILED) {
      perror("mmap");
      close(shm_fd);
      return 1;
    }

    // Attach to named semaphores so cleanup does not destroy invalid handles.
    if (sim_attach_named_sems(sim) != STATUS_OK) {
      fprintf(stderr, "ERROR: cannot open simulation semaphores.\n");
      munmap(sim, sizeof(Simulation));
      close(shm_fd);
      return 1;
    }

    if (io_open_log_append("simulation.log") != STATUS_OK)
      fprintf(stderr, "WARNING: simulation.log is unavailable for appending.\n");
    sim->stats.simulation_end_time = sim->current_time;
    sim_print_stats(sim);

    // Verify invariant: arrived = served + left
    int processed = sim->stats.total_served + sim->stats.total_left_no_service;
    if (processed != sim->stats.total_arrived) {
      printf("\nError: Conservation law violated!\n");
      printf("Arrived: %d, Served: %d, Left: %d\n", sim->stats.total_arrived,
             sim->stats.total_served, sim->stats.total_left_no_service);
      sim_destroy(sim);
      munmap(sim, sizeof(Simulation));
      close(shm_fd);
      shm_unlink(SHM_NAME);
      io_close_log();
      return 1;
    }

    printf("\nConservation law verified: %d = %d + %d\n",
           sim->stats.total_arrived, sim->stats.total_served,
           sim->stats.total_left_no_service);

    // Free all resources
    sim_destroy(sim);
    munmap(sim, sizeof(Simulation));
    close(shm_fd);
    shm_unlink(SHM_NAME);
    io_close_log();
    printf("Cleaned up resources.\n");
    return 0;
  }

  if (strcmp(role, "publisher-udp") == 0 && argc != 4) {
    fprintf(stderr, "Usage: %s %s <server_ip> <port>\n", argv[0], role);
    return 1;
  }

  // attach to already existing shared memory
  shm_fd = shm_open(SHM_NAME, O_RDWR, 0666);
  if (shm_fd == -1) {
    perror("shm_open (did you run 'init'?)");
    return 1;
  }
  sim = mmap(NULL, sizeof(Simulation), PROT_READ | PROT_WRITE, MAP_SHARED,
             shm_fd, 0);
  if (sim == MAP_FAILED) {
    perror("mmap");
    close(shm_fd);
    return 1;
  }
  g_sim = sim;

  // Open and validate named semaphore handles in this process.
  if (sim_attach_named_sems(sim) != STATUS_OK) {
    fprintf(stderr, "ERROR: cannot open simulation semaphores.\n");
    munmap(sim, sizeof(Simulation));
    close(shm_fd);
    return 1;
  }
  if (io_open_log_append("simulation.log") != STATUS_OK)
    fprintf(stderr, "WARNING: simulation.log is unavailable for appending.\n");

  // Handle both interactive Ctrl+C and the TERM signal used by supervisors.
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = sigint_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if (sigaction(SIGINT, &sa, NULL) == -1 ||
      sigaction(SIGTERM, &sa, NULL) == -1) {
    perror("sigaction");
    munmap(sim, sizeof(Simulation));
    close(shm_fd);
    return 1;
  }

  // UDP publisher sends integrated snapshots without modifying the model.
  if (strcmp(role, "publisher-udp") == 0 && argc > 3) {
    (void)network_publish_udp_simulation(sim, argv[2], argv[3]);
  }
  // cashier
  else if (strcmp(role, "cashier") == 0 && argc > 2) {
    char *end = NULL;
    errno = 0;
    long parsed_id = strtol(argv[2], &end, 10);
    if (errno != 0 || end == argv[2] || *end != '\0' ||
        parsed_id < 0 || parsed_id >= NUM_CASHIERS) {
      fprintf(stderr, "ERROR: cashier id must be 0 or 1.\n");
      munmap(sim, sizeof(Simulation));
      close(shm_fd);
      return 1;
    }
    cashier_process(sim, (int)parsed_id);
  }
  // Generator creates one child process per customer and waits for all of them.
  else if (strcmp(role, "generator") == 0) {
    pid_t child_pids[MAX_CUSTOMERS];
    int child_count = 0;
    rng_init(sim->config.random_seed);

    for (int i = 0; i < sim->config.total_customers; ++i) {
      if (sim->interrupted)
        break;

      sem_wait_retry(MUTEX_TIME);
      int current_time = sim->current_time;
      sem_post(MUTEX_TIME);
      if (current_time >= sim->config.work_day_duration)
        break;

      int interval = rng_range(sim->config.arrival_interval_min,
                               sim->config.arrival_interval_max);
      usleep((useconds_t)interval * 1000U *
             (useconds_t)sim->config.time_scale);
      if (sim->interrupted)
        break;

      sem_wait_retry(MUTEX_TIME);
      sim->current_time += interval;
      sim->customers[i].arrival_time = sim->current_time;
      sem_post(MUTEX_TIME);

      sim->customers[i].id = i;
      sim->customers[i].items_count =
          rng_range(sim->config.items_min, sim->config.items_max);
      sim->customers[i].queue_id = -1;
      sim->customers[i].pid = -1;

      sem_wait_retry(MUTEX_STATS);
      sim->stats.total_arrived++;
      sem_post(MUTEX_STATS);

      // Publish the upper ID bound before the signal handler can wake a child.
      sim->customers_generated = i + 1;

      pid_t c_pid = fork();
      if (c_pid == 0) {
        // Customer children are released by the parent/cashier semaphores.
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        if (sim_attach_named_sems(sim) != STATUS_OK)
          _exit(1);
        customer_process(sim, i);
        _exit(0);
      } else if (c_pid > 0) {
        sim->customers[i].pid = c_pid;
        child_pids[child_count++] = c_pid;
      } else {
        // Keep the accounting invariant even if the OS refuses a fork.
        perror("fork customer failed; customer leaves without service");
        sem_wait_retry(MUTEX_STATS);
        sim->stats.total_left_no_service++;
        sem_post(MUTEX_STATS);
      }
    }

    // Reap every child even when waitpid is interrupted by SIGINT/SIGTERM.
    for (int i = 0; i < child_count; ++i) {
      int status;
      pid_t waited;
      do {
        waited = waitpid(child_pids[i], &status, 0);
      } while (waited == -1 && errno == EINTR);
      if (waited == -1)
        perror("waitpid customer");
    }

    // No new customers will enter; wake idle cashiers so they can terminate.
    sem_wait_retry(MUTEX_TIME);
    sim->entrance_closed = 1;
    sem_post(MUTEX_TIME);
    for (int i = 0; i < NUM_CASHIERS; ++i)
      sem_post(CUSTOMERS_READY(i));
  }
  else {
    fprintf(stderr, "ERROR: unknown role '%s'.\\n", role);
    munmap(sim, sizeof(Simulation));
    close(shm_fd);
    return 1;
  }

  io_close_log();
  munmap(sim, sizeof(Simulation));
  close(shm_fd);
  return 0;
}