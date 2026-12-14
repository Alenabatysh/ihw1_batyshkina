#define _POSIX_C_SOURCE 200809L
#include "network.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define UDP_CLIENT_BUFFER 1500
#define UDP_HEARTBEAT_MS 1500
#define UDP_SERVER_TIMEOUT_MS 8000

typedef struct {
  unsigned long sequence;
  int model_time;
  int duration;
  int arrived;
  int served;
  int left;
  int queue_size[NUM_CASHIERS];
  char queue_ids[NUM_CASHIERS][400];
  int cashier_sleeping[NUM_CASHIERS];
  int cashier_customer[NUM_CASHIERS];
  int finished;
} UdpMonitorSnapshot;

static volatile sig_atomic_t udp_client_stop = 0;

static void udp_client_signal_handler(int signal_number) {
  (void)signal_number;
  udp_client_stop = 1;
}

static unsigned long long client_monotonic_ms(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
    return 0;
  return (unsigned long long)now.tv_sec * 1000ULL +
         (unsigned long long)now.tv_nsec / 1000000ULL;
}

static int parse_int_field(const char *text, int *value) {
  char *end = NULL;
  errno = 0;
  long parsed = strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || parsed < -1000000L ||
      parsed > 1000000L)
    return -1;
  *value = (int)parsed;
  return 0;
}

static int parse_udp_snapshot(char *line, UdpMonitorSnapshot *snapshot) {
  char *fields[16];
  char *save = NULL;
  int count = 0;
  char *token = strtok_r(line, "|", &save);
  while (token != NULL && count < 16) {
    fields[count++] = token;
    token = strtok_r(NULL, "|", &save);
  }
  if (count != 16 || token != NULL || strcmp(fields[0], "S") != 0)
    return -1;

  char *end = NULL;
  errno = 0;
  snapshot->sequence = strtoul(fields[1], &end, 10);
  if (errno != 0 || end == fields[1] || *end != '\0')
    return -1;

  int *numeric[] = {&snapshot->model_time,
                    &snapshot->duration,
                    &snapshot->arrived,
                    &snapshot->served,
                    &snapshot->left,
                    &snapshot->queue_size[0],
                    NULL,
                    &snapshot->queue_size[1],
                    NULL,
                    &snapshot->cashier_sleeping[0],
                    &snapshot->cashier_customer[0],
                    &snapshot->cashier_sleeping[1],
                    &snapshot->cashier_customer[1],
                    &snapshot->finished};
  const int field_index[] = {2, 3, 4, 5, 6, 7, -1, 9, -1, 11, 12, 13, 14, 15};
  for (size_t i = 0; i < sizeof(field_index) / sizeof(field_index[0]); ++i) {
    if (numeric[i] != NULL &&
        parse_int_field(fields[field_index[i]], numeric[i]) != 0)
      return -1;
  }

  if (strlen(fields[8]) >= sizeof(snapshot->queue_ids[0]) ||
      strlen(fields[10]) >= sizeof(snapshot->queue_ids[1]))
    return -1;
  strcpy(snapshot->queue_ids[0], fields[8]);
  strcpy(snapshot->queue_ids[1], fields[10]);

  if (snapshot->model_time < 0 || snapshot->duration <= 0 ||
      snapshot->arrived < 0 || snapshot->served < 0 || snapshot->left < 0 ||
      snapshot->queue_size[0] < 0 ||
      snapshot->queue_size[0] > MAX_QUEUE_CAPACITY ||
      snapshot->queue_size[1] < 0 ||
      snapshot->queue_size[1] > MAX_QUEUE_CAPACITY ||
      (snapshot->finished != 0 && snapshot->finished != 1) ||
      (snapshot->cashier_sleeping[0] != 0 &&
       snapshot->cashier_sleeping[0] != 1) ||
      (snapshot->cashier_sleeping[1] != 0 &&
       snapshot->cashier_sleeping[1] != 1))
    return -1;
  return 0;
}

/* Print every dashboard row at exactly the same width as the border.
 * This prevents long status/queue strings from pushing the right edge out. */
#define UDP_MONITOR_WIDTH 66

static void print_monitor_border(void) {
  putchar('+');
  for (int i = 0; i < UDP_MONITOR_WIDTH; ++i)
    putchar('-');
  puts("+");
}

static void print_monitor_row(const char *text) {
  printf("| %-64.64s |\n", text != NULL ? text : "");
}

static void print_monitor_centered(const char *text) {
  size_t length = text != NULL ? strlen(text) : 0;
  if (length > UDP_MONITOR_WIDTH)
    length = UDP_MONITOR_WIDTH;
  int left = (UDP_MONITOR_WIDTH - (int)length) / 2;
  int right = UDP_MONITOR_WIDTH - (int)length - left;
  printf("|%*s%.*s%*s|\n", left, "", (int)length, text, right, "");
}

static void render_udp_snapshot(const UdpMonitorSnapshot *snapshot,
                                unsigned long long epoch) {
  /* Some IDE consoles do not interpret ANSI escape sequences. In that case
   * emit a compact one-line update instead of appending a broken full screen. */
  const char *term = getenv("TERM");
  int interactive_terminal = isatty(STDOUT_FILENO) &&
                             (term == NULL || strcmp(term, "dumb") != 0);
  if (!interactive_terminal) {
    printf("S%lu t%d/%d A%d S%d L%d | C0 q%d %s | C1 q%d %s%s\n",
           snapshot->sequence, snapshot->model_time, snapshot->duration,
           snapshot->arrived, snapshot->served, snapshot->left,
           snapshot->queue_size[0],
           snapshot->cashier_customer[0] >= 0 ? "serving" :
           (snapshot->cashier_sleeping[0] ? "waiting" : "idle"),
           snapshot->queue_size[1],
           snapshot->cashier_customer[1] >= 0 ? "serving" :
           (snapshot->cashier_sleeping[1] ? "waiting" : "idle"),
           snapshot->finished ? " | COMPLETE" : "");
    if (snapshot->finished)
      puts("Simulation complete. Latest final state received.");
    fflush(stdout);
    return;
  }

  /* Clear the visible screen and return the cursor to its top-left corner. */
  printf("\033[2J\033[H");
  print_monitor_border();
  print_monitor_centered("SUPERMARKET - REMOTE MONITOR (UDP)");
  print_monitor_border();

  char row[128];
  (void)snprintf(row, sizeof(row), "Model time: %d / %d | Snapshot: %lu",
                 snapshot->model_time, snapshot->duration,
                 snapshot->sequence);
  print_monitor_row(row);
  (void)snprintf(row, sizeof(row), "Session epoch: %llu", epoch);
  print_monitor_row(row);
  print_monitor_border();

  (void)snprintf(row, sizeof(row), "Arrived: %d | Served: %d | Left: %d",
                 snapshot->arrived, snapshot->served, snapshot->left);
  print_monitor_row(row);
  print_monitor_border();

  for (int i = 0; i < NUM_CASHIERS; ++i) {
    (void)snprintf(row, sizeof(row), "Cashier %d queue (%d): %.40s", i,
                   snapshot->queue_size[i], snapshot->queue_ids[i]);
    print_monitor_row(row);

    if (snapshot->cashier_customer[i] >= 0) {
      (void)snprintf(row, sizeof(row), "Cashier %d status: SERVING C%d", i,
                     snapshot->cashier_customer[i]);
    } else if (snapshot->cashier_sleeping[i]) {
      (void)snprintf(row, sizeof(row), "Cashier %d status: waiting", i);
    } else {
      (void)snprintf(row, sizeof(row), "Cashier %d status: idle", i);
    }
    print_monitor_row(row);
  }

  print_monitor_border();
  if (snapshot->finished) {
    print_monitor_row("Simulation complete. Latest final state received.");
  } else {
    print_monitor_row("UDP observer active. Ctrl+C disconnects only this observer.");
  }
  print_monitor_border();
  fflush(stdout);
}

static int valid_observer_name(const char *name) {
  if (name == NULL || name[0] == '\0' || strlen(name) >= 48)
    return 0;
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
    if (!( (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
           (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.'))
      return 0;
  }
  return 1;
}

static int make_udp_client_socket(const struct addrinfo *server,
                                  const char *bind_host,
                                  const char *local_port,
                                  struct sockaddr_storage *server_address,
                                  socklen_t *server_address_length) {
  struct addrinfo hints;
  struct addrinfo *bind_addresses = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = server->ai_family;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_flags = AI_PASSIVE;

  int gai = getaddrinfo(bind_host, local_port, &hints, &bind_addresses);
  if (gai != 0) {
    fprintf(stderr, "UDP client: bind address: %s\n", gai_strerror(gai));
    return -1;
  }

  int fd = -1;
  for (struct addrinfo *it = bind_addresses; it != NULL; it = it->ai_next) {
    fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
    if (fd < 0)
      continue;
    if (bind(fd, it->ai_addr, it->ai_addrlen) == 0)
      break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(bind_addresses);
  if (fd < 0)
    return -1;

  if (server->ai_addrlen > sizeof(*server_address)) {
    close(fd);
    errno = EOVERFLOW;
    return -1;
  }
  memset(server_address, 0, sizeof(*server_address));
  memcpy(server_address, server->ai_addr, server->ai_addrlen);
  *server_address_length = (socklen_t)server->ai_addrlen;
  return fd;
}

static int send_hello(int fd, const struct sockaddr_storage *server,
                      socklen_t server_length, const char *name,
                      unsigned long long epoch, long long sequence) {
  char hello[128];
  int count = snprintf(hello, sizeof(hello), "OBSERVER|HELLO|%s|%llu|%lld",
                       name, epoch, sequence);
  if (count < 0 || (size_t)count >= sizeof(hello))
    return -1;
  ssize_t sent = sendto(fd, hello, (size_t)count, 0,
                        (const struct sockaddr *)server, server_length);
  return sent == count ? 0 : -1;
}

int network_udp_client_run(const char *host, const char *port,
                           const char *bind_host, const char *local_port,
                           const char *observer_name) {
  if (host == NULL || port == NULL || bind_host == NULL ||
      local_port == NULL || !valid_observer_name(observer_name)) {
    fprintf(stderr, "UDP client: invalid command-line arguments\n");
    return 2;
  }

  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = udp_client_signal_handler;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) == -1 ||
      sigaction(SIGTERM, &action, NULL) == -1) {
    perror("UDP client: sigaction");
    return 1;
  }

  struct addrinfo hints;
  struct addrinfo *servers = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  int gai = getaddrinfo(host, port, &hints, &servers);
  if (gai != 0) {
    fprintf(stderr, "UDP client: cannot resolve %s: %s\n", host,
            gai_strerror(gai));
    return 1;
  }

  int fd = -1;
  struct sockaddr_storage server_address;
  socklen_t server_address_length = 0;
  for (struct addrinfo *it = servers; it != NULL; it = it->ai_next) {
    fd = make_udp_client_socket(it, bind_host, local_port, &server_address,
                                &server_address_length);
    if (fd >= 0)
      break;
  }
  freeaddrinfo(servers);
  if (fd < 0) {
    perror("UDP client: cannot create and bind socket");
    return 1;
  }
  // Connect the datagram socket to the selected server endpoint. This does
  // not create a TCP-like session, but filters unrelated incoming datagrams.
  if (connect(fd, (const struct sockaddr *)&server_address,
              server_address_length) == -1) {
    perror("UDP client: connect datagram socket");
    close(fd);
    return 1;
  }

  int socket_flags = fcntl(fd, F_GETFL, 0);
  if (socket_flags == -1 || fcntl(fd, F_SETFL, socket_flags | O_NONBLOCK) == -1) {
    perror("UDP client: nonblocking socket");
    close(fd);
    return 1;
  }

  printf("UDP observer '%s' listening locally on %s:%s; server %s:%s.\n",
         observer_name, bind_host, local_port, host, port);
  printf("Press Ctrl+C to disconnect this observer only.\n");
  fflush(stdout);

  unsigned long long epoch = 0;
  long long last_sequence = -1;
  unsigned long long last_server_response = client_monotonic_ms();
  unsigned long long next_heartbeat = 0;
  int finished = 0;
  int welcomed = 0;

  while (!udp_client_stop && !finished) {
    unsigned long long now_ms = client_monotonic_ms();
    if (now_ms >= next_heartbeat) {
      if (send_hello(fd, &server_address, server_address_length,
                     observer_name, epoch, last_sequence) == -1 && errno != 0)
        fprintf(stderr, "UDP client: heartbeat send failed: %s\n",
                strerror(errno));
      next_heartbeat = now_ms + UDP_HEARTBEAT_MS;
    }

    struct pollfd poll_fd = {.fd = fd, .events = POLLIN, .revents = 0};
    int ready = poll(&poll_fd, 1, 250);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      perror("UDP client: poll");
      break;
    }

    if (ready > 0 && (poll_fd.revents & POLLIN)) {
      for (;;) {
        char buffer[UDP_CLIENT_BUFFER + 1];
        ssize_t received = recvfrom(fd, buffer, UDP_CLIENT_BUFFER, 0, NULL, NULL);
        if (received < 0) {
          if (errno == EINTR)
            continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
          perror("UDP client: recvfrom");
          finished = 1;
          break;
        }
        if (received == 0)
          continue;
        buffer[received] = '\0';
        last_server_response = client_monotonic_ms();

        if (strncmp(buffer, "WELCOME|OBSERVER|", 17) == 0) {
          if (!welcomed) {
            printf("Registered with UDP monitoring server.\n");
            fflush(stdout);
            welcomed = 1;
          }
        } else if (strncmp(buffer, "SERVER|PONG|", 12) == 0) {
          // Server liveness response; the next HELLO also asks for missed data.
        } else if (strcmp(buffer, "SERVER|STOPPING") == 0) {
          printf("Monitoring server is shutting down; observer stopped cleanly.\n");
          finished = 1;
          break;
        } else if (strcmp(buffer, "ERROR|SERVER_FULL") == 0) {
          fprintf(stderr, "UDP server has reached its observer limit.\n");
          finished = 1;
          break;
        } else if (strncmp(buffer, "DATA|", 5) == 0) {
          char *epoch_end = NULL;
          errno = 0;
          unsigned long long incoming_epoch = strtoull(buffer + 5, &epoch_end, 10);
          if (errno != 0 || epoch_end == buffer + 5 || *epoch_end != '|')
            continue;
          char snapshot_line[UDP_CLIENT_BUFFER];
          snprintf(snapshot_line, sizeof(snapshot_line), "%s", epoch_end + 1);
          UdpMonitorSnapshot snapshot;
          if (parse_udp_snapshot(snapshot_line, &snapshot) != 0)
            continue;

          if (epoch != incoming_epoch) {
            epoch = incoming_epoch;
            last_sequence = -1;
          }
          if ((long long)snapshot.sequence <= last_sequence)
            continue;
          last_sequence = (long long)snapshot.sequence;
          render_udp_snapshot(&snapshot, epoch);
          if (snapshot.finished)
            finished = 1;
        }
      }
    }

    now_ms = client_monotonic_ms();
    if (!finished && now_ms - last_server_response > UDP_SERVER_TIMEOUT_MS) {
      fprintf(stderr,
              "UDP client: no server heartbeat for %d ms; stopping observer.\n",
              UDP_SERVER_TIMEOUT_MS);
      finished = 1;
    }
  }

  // Best-effort explicit unregister. If this datagram is lost, the server
  // removes the observer automatically when its lease expires.
  (void)sendto(fd, "OBSERVER|BYE", strlen("OBSERVER|BYE"), 0,
               (const struct sockaddr *)&server_address,
               server_address_length);
  close(fd);
  if (udp_client_stop)
    printf("UDP observer disconnected. The simulation and server continue.\n");
  return 0;
}
