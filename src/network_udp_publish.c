#include "network.h"

#include <errno.h>
#include <netdb.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define UDP_SNAPSHOT_SIZE 1200

static void udp_sleep_ms(int milliseconds) {
  struct timespec delay = {
      .tv_sec = milliseconds / 1000,
      .tv_nsec = (long)(milliseconds % 1000) * 1000000L};
  while (nanosleep(&delay, &delay) == -1 && errno == EINTR) {
  }
}

static int queue_to_text_udp(const Queue *queue, char *dst, size_t dst_size) {
  size_t used = 0;
  if (queue->size <= 0) {
    if (dst_size < 2)
      return -1;
    strcpy(dst, "-");
    return 0;
  }
  if (queue->size > queue->capacity || queue->size > MAX_QUEUE_CAPACITY)
    return -1;

  for (int i = 0; i < queue->size; ++i) {
    int count = snprintf(dst + used, dst_size - used, "%s%d",
                         i == 0 ? "" : ",", queue->customer_ids[i]);
    if (count < 0 || (size_t)count >= dst_size - used)
      return -1;
    used += (size_t)count;
  }
  return 0;
}

// Collect a consistent-enough snapshot by locking each independently updated
// section. The network publisher never changes the supermarket model.
static int create_udp_snapshot(Simulation *sim, unsigned long sequence,
                               char *snapshot, size_t snapshot_size,
                               int *finished) {
  int model_time;
  int entrance_closed;
  int arrived, served, left;
  int queue_size[NUM_CASHIERS];
  int cashier_sleeping[NUM_CASHIERS];
  int cashier_customer[NUM_CASHIERS];
  char queue_text[NUM_CASHIERS][400];

  if (sem_wait_retry(MUTEX_TIME) == -1)
    return -1;
  model_time = sim->current_time;
  entrance_closed = sim->entrance_closed;
  (void)sem_post(MUTEX_TIME);

  if (sem_wait_retry(MUTEX_STATS) == -1)
    return -1;
  arrived = sim->stats.total_arrived;
  served = sim->stats.total_served;
  left = sim->stats.total_left_no_service;
  (void)sem_post(MUTEX_STATS);

  for (int i = 0; i < NUM_CASHIERS; ++i) {
    if (sem_wait_retry(MUTEX_QUEUE(i)) == -1)
      return -1;
    queue_size[i] = sim->queues[i].size;
    cashier_sleeping[i] = sim->cashiers[i].is_sleeping;
    cashier_customer[i] = sim->cashiers[i].current_customer_id;
    int queue_ok = queue_to_text_udp(&sim->queues[i], queue_text[i],
                                     sizeof(queue_text[i]));
    (void)sem_post(MUTEX_QUEUE(i));
    if (queue_ok != 0)
      return -1;
  }

  *finished = entrance_closed && served + left >= arrived &&
              queue_size[0] == 0 && queue_size[1] == 0 &&
              cashier_customer[0] < 0 && cashier_customer[1] < 0;

  int count = snprintf(
      snapshot, snapshot_size,
      "S|%lu|%d|%d|%d|%d|%d|%d|%s|%d|%s|%d|%d|%d|%d|%d",
      sequence, model_time, sim->config.work_day_duration, arrived, served,
      left, queue_size[0], queue_text[0], queue_size[1], queue_text[1],
      cashier_sleeping[0], cashier_customer[0], cashier_sleeping[1],
      cashier_customer[1], *finished);
  if (count < 0 || (size_t)count >= snapshot_size)
    return -1;
  return count;
}

static unsigned long long create_publisher_session_id(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_REALTIME, &now) == -1)
    return (unsigned long long)getpid();
  // PID alone is not unique across different computers. Mix it with a
  // high-resolution timestamp so a restarted publisher forms a new epoch.
  return ((unsigned long long)now.tv_sec << 32) ^
         ((unsigned long long)now.tv_nsec << 1) ^ (unsigned long long)getpid();
}

static int udp_send_text(int fd, const struct addrinfo *server,
                         const char *text, size_t length) {
  ssize_t sent = sendto(fd, text, length, 0, server->ai_addr,
                        server->ai_addrlen);
  if (sent < 0)
    return -1;
  return (size_t)sent == length ? 0 : -1;
}

// Send snapshots as independent UDP datagrams. Sequence numbers let observers
// discard duplicates and stale packets; their heartbeats request retransmission
// of the latest snapshot when a datagram is lost.
int network_publish_udp_simulation(Simulation *sim, const char *host,
                                   const char *port) {
  if (sim == NULL || host == NULL || port == NULL)
    return 1;

  struct addrinfo hints;
  struct addrinfo *addresses = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;

  int gai = getaddrinfo(host, port, &hints, &addresses);
  if (gai != 0) {
    fprintf(stderr, "UDP publisher: cannot resolve %s: %s\n", host,
            gai_strerror(gai));
    return 1;
  }

  int fd = -1;
  struct addrinfo *server = NULL;
  for (struct addrinfo *it = addresses; it != NULL; it = it->ai_next) {
    fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
    if (fd >= 0) {
      server = it;
      break;
    }
  }
  if (fd < 0 || server == NULL) {
    perror("UDP publisher: socket");
    freeaddrinfo(addresses);
    return 1;
  }

  char datagram[UDP_SNAPSHOT_SIZE];
  char payload[UDP_SNAPSHOT_SIZE];
  unsigned long sequence = 0;
  int finished = 0;
  int interval_ms = sim->config.display_delay_ms;
  if (interval_ms < 100)
    interval_ms = 100;

  char hello[96];
  unsigned long long session_id = create_publisher_session_id();
  int hello_len = snprintf(hello, sizeof(hello), "PUBLISHER|HELLO|%llu",
                           session_id);
  if (hello_len > 0)
    (void)udp_send_text(fd, server, hello, (size_t)hello_len);

  fprintf(stderr, "UDP publisher: sending to %s:%s\n", host, port);
  while (!finished && !sim->interrupted) {
    int payload_len = create_udp_snapshot(sim, sequence++, payload,
                                          sizeof(payload), &finished);
    if (payload_len < 0) {
      fprintf(stderr, "UDP publisher: cannot serialize simulation snapshot\n");
      close(fd);
      freeaddrinfo(addresses);
      return 1;
    }

    int datagram_len = snprintf(datagram, sizeof(datagram),
                                "PUBLISHER|SNAPSHOT|%s", payload);
    if (datagram_len < 0 || (size_t)datagram_len >= sizeof(datagram)) {
      fprintf(stderr, "UDP publisher: snapshot exceeds datagram buffer\n");
      close(fd);
      freeaddrinfo(addresses);
      return 1;
    }
    if (udp_send_text(fd, server, datagram, (size_t)datagram_len) != 0) {
      if (errno != 0)
        fprintf(stderr, "UDP publisher: sendto: %s\n", strerror(errno));
    }

    // Repeat the publisher hello periodically so a server started later can
    // register the source without requiring the simulation to restart.
    if (sequence % 20UL == 0UL && hello_len > 0)
      (void)udp_send_text(fd, server, hello, (size_t)hello_len);

    if (!finished)
      udp_sleep_ms(interval_ms);
  }

  close(fd);
  freeaddrinfo(addresses);
  fprintf(stderr, "UDP publisher: stopped%s\n",
          finished ? " (simulation complete)" : " (interrupted)");
  return 0;
}
