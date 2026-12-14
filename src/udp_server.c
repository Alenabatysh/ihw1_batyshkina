#define _POSIX_C_SOURCE 200809L
#include "network.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define UDP_MAX_OBSERVERS 128
#define UDP_MAX_DATAGRAM 1400
#define UDP_LEASE_MS 7000ULL
#define UDP_PUBLISHER_LEASE_MS 12000ULL
#define UDP_POLL_MS 250

typedef struct {
  int active;
  struct sockaddr_storage address;
  socklen_t address_length;
  char name[48];
  unsigned long long last_seen_ms;
} UdpObserver;

static volatile sig_atomic_t udp_server_stop = 0;

static void udp_server_signal_handler(int signal_number) {
  (void)signal_number;
  udp_server_stop = 1;
}

static unsigned long long monotonic_ms(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
    return 0;
  return (unsigned long long)now.tv_sec * 1000ULL +
         (unsigned long long)now.tv_nsec / 1000000ULL;
}

static int set_nonblocking_udp(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1)
    return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int same_endpoint(const struct sockaddr_storage *left,
                         socklen_t left_len,
                         const struct sockaddr_storage *right,
                         socklen_t right_len) {
  (void)left_len;
  (void)right_len;
  if (left->ss_family != right->ss_family)
    return 0;
  if (left->ss_family == AF_INET) {
    const struct sockaddr_in *a = (const struct sockaddr_in *)left;
    const struct sockaddr_in *b = (const struct sockaddr_in *)right;
    return a->sin_port == b->sin_port &&
           a->sin_addr.s_addr == b->sin_addr.s_addr;
  }
  if (left->ss_family == AF_INET6) {
    const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)left;
    const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)right;
    return a->sin6_port == b->sin6_port &&
           a->sin6_scope_id == b->sin6_scope_id &&
           memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(a->sin6_addr)) == 0;
  }
  return 0;
}

static int send_udp_text(int fd, const struct sockaddr_storage *address,
                         socklen_t address_length, const char *message) {
  size_t length = strlen(message);
  ssize_t sent = sendto(fd, message, length, 0,
                        (const struct sockaddr *)address, address_length);
  if (sent < 0)
    return -1;
  return (size_t)sent == length ? 0 : -1;
}

static int create_udp_listener(const char *bind_ip, const char *port) {
  struct addrinfo hints;
  struct addrinfo *addresses = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_flags = AI_PASSIVE;

  int gai = getaddrinfo(bind_ip, port, &hints, &addresses);
  if (gai != 0) {
    fprintf(stderr, "UDP server: getaddrinfo: %s\n", gai_strerror(gai));
    return -1;
  }

  int fd = -1;
  for (struct addrinfo *it = addresses; it != NULL; it = it->ai_next) {
    fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
    if (fd < 0)
      continue;
    int reuse = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(fd, it->ai_addr, it->ai_addrlen) == 0 &&
        set_nonblocking_udp(fd) == 0)
      break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(addresses);
  return fd;
}

static int observer_count(const UdpObserver observers[]) {
  int count = 0;
  for (int i = 0; i < UDP_MAX_OBSERVERS; ++i)
    if (observers[i].active)
      ++count;
  return count;
}

static int find_observer(const UdpObserver observers[],
                         const struct sockaddr_storage *address,
                         socklen_t address_length) {
  for (int i = 0; i < UDP_MAX_OBSERVERS; ++i) {
    if (observers[i].active &&
        same_endpoint(&observers[i].address, observers[i].address_length,
                      address, address_length))
      return i;
  }
  return -1;
}

static void send_latest_snapshot(int fd, const UdpObserver *observer,
                                 unsigned long long epoch,
                                 const char *snapshot, int have_snapshot) {
  if (!have_snapshot)
    return;
  char envelope[UDP_MAX_DATAGRAM];
  int count = snprintf(envelope, sizeof(envelope), "DATA|%llu|%s", epoch,
                       snapshot);
  if (count < 0 || (size_t)count >= sizeof(envelope))
    return;
  if (send_udp_text(fd, &observer->address, observer->address_length,
                    envelope) == -1 && errno != EAGAIN && errno != EWOULDBLOCK)
    fprintf(stderr, "UDP server: failed to send snapshot to %s: %s\n",
            observer->name, strerror(errno));
}

static void broadcast_snapshot(int fd, UdpObserver observers[],
                               unsigned long long epoch,
                               const char *snapshot) {
  for (int i = 0; i < UDP_MAX_OBSERVERS; ++i) {
    if (observers[i].active)
      send_latest_snapshot(fd, &observers[i], epoch, snapshot, 1);
  }
}

static int parse_snapshot_sequence(const char *snapshot,
                                   unsigned long *sequence) {
  if (strncmp(snapshot, "S|", 2) != 0)
    return -1;
  char *end = NULL;
  errno = 0;
  unsigned long value = strtoul(snapshot + 2, &end, 10);
  if (errno != 0 || end == snapshot + 2 || *end != '|')
    return -1;
  *sequence = value;
  return 0;
}

static unsigned long long create_epoch(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_REALTIME, &now) == -1)
    return (unsigned long long)getpid();
  return (unsigned long long)now.tv_sec * 1000000ULL +
         (unsigned long long)now.tv_nsec / 1000ULL +
         (unsigned long long)getpid();
}

static void expire_observers(UdpObserver observers[],
                             unsigned long long now_ms) {
  for (int i = 0; i < UDP_MAX_OBSERVERS; ++i) {
    if (observers[i].active &&
        now_ms - observers[i].last_seen_ms > UDP_LEASE_MS) {
      fprintf(stderr, "UDP server: observer lease expired (%s)\n",
              observers[i].name);
      memset(&observers[i], 0, sizeof(observers[i]));
    }
  }
}

// The UDP server is a single-process event loop. There is no per-observer
// connection: the source IP/port identifies an observer until its lease
// expires or it sends an explicit BYE datagram.
int network_udp_server_run(const char *bind_host, const char *port) {
  if (port == NULL)
    return 1;

  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = udp_server_signal_handler;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) == -1 ||
      sigaction(SIGTERM, &action, NULL) == -1) {
    perror("UDP server: sigaction");
    return 1;
  }

  int fd = create_udp_listener(bind_host, port);
  if (fd < 0) {
    perror("UDP server: cannot bind socket");
    return 1;
  }

  UdpObserver observers[UDP_MAX_OBSERVERS];
  memset(observers, 0, sizeof(observers));
  struct sockaddr_storage publisher_address;
  memset(&publisher_address, 0, sizeof(publisher_address));
  socklen_t publisher_address_length = 0;
  int publisher_active = 0;
  unsigned long long publisher_last_seen = 0;
  unsigned long long publisher_tag = 0;
  unsigned long long epoch = create_epoch();
  int have_snapshot = 0;
  unsigned long last_sequence = 0;
  char last_snapshot[UDP_MAX_DATAGRAM];
  last_snapshot[0] = '\0';

  printf("UDP monitoring server listening on %s:%s\n",
         bind_host != NULL && bind_host[0] != '\0' ? bind_host : "*", port);
  printf("Maximum observers: %d. Press Ctrl+C to stop.\n", UDP_MAX_OBSERVERS);
  fflush(stdout);

  while (!udp_server_stop) {
    struct pollfd poll_fd = {.fd = fd, .events = POLLIN, .revents = 0};
    int ready = poll(&poll_fd, 1, UDP_POLL_MS);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      perror("UDP server: poll");
      break;
    }

    if (ready > 0 && (poll_fd.revents & POLLIN)) {
      for (;;) {
        char buffer[UDP_MAX_DATAGRAM + 1];
        struct sockaddr_storage source;
        socklen_t source_length = sizeof(source);
        ssize_t received = recvfrom(fd, buffer, UDP_MAX_DATAGRAM, 0,
                                    (struct sockaddr *)&source,
                                    &source_length);
        if (received < 0) {
          if (errno == EINTR)
            continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
          perror("UDP server: recvfrom");
          break;
        }
        if (received == 0)
          continue;
        buffer[received] = '\0';

        unsigned long long now_ms = monotonic_ms();
        if (strncmp(buffer, "PUBLISHER|HELLO|", 16) == 0) {
          unsigned long long tag = 0;
          char *end = NULL;
          errno = 0;
          tag = strtoull(buffer + 16, &end, 10);
          if (errno != 0 || end == buffer + 16 || *end != '\0')
            continue;

          int same = publisher_active &&
                     same_endpoint(&publisher_address,
                                   publisher_address_length, &source,
                                   source_length);
          int stale = publisher_active &&
                      now_ms - publisher_last_seen > UDP_PUBLISHER_LEASE_MS;
          if (!publisher_active || same || stale || tag != publisher_tag) {
            if (!same || tag != publisher_tag) {
              if (publisher_active)
                fprintf(stderr, "UDP server: registering a new publisher session\n");
              epoch = create_epoch();
              have_snapshot = 0;
              last_sequence = 0;
              last_snapshot[0] = '\0';
            }
            publisher_address = source;
            publisher_address_length = source_length;
            publisher_active = 1;
            publisher_last_seen = now_ms;
            publisher_tag = tag;
            (void)send_udp_text(fd, &source, source_length,
                                "WELCOME|PUBLISHER");
            fprintf(stderr, "UDP server: publisher session registered (id=%llu)\n",
                    tag);
          }
          continue;
        }

        if (strncmp(buffer, "PUBLISHER|SNAPSHOT|", 19) == 0) {
          const char *snapshot = buffer + 19;
          unsigned long sequence;
          int same = publisher_active &&
                     same_endpoint(&publisher_address,
                                   publisher_address_length, &source,
                                   source_length);
          int stale = publisher_active &&
                      now_ms - publisher_last_seen > UDP_PUBLISHER_LEASE_MS;
          if (!publisher_active || same || stale) {
            if (!same) {
              epoch = create_epoch();
              have_snapshot = 0;
              last_sequence = 0;
              last_snapshot[0] = '\0';
              publisher_address = source;
              publisher_address_length = source_length;
              publisher_active = 1;
              publisher_tag = 0;
            }
            publisher_last_seen = now_ms;
            if (parse_snapshot_sequence(snapshot, &sequence) == 0 &&
                (!have_snapshot || sequence > last_sequence)) {
              size_t length = strlen(snapshot);
              if (length < sizeof(last_snapshot)) {
                memcpy(last_snapshot, snapshot, length + 1);
                last_sequence = sequence;
                have_snapshot = 1;
                broadcast_snapshot(fd, observers, epoch, last_snapshot);
              }
            }
          }
          continue;
        }

        if (strncmp(buffer, "OBSERVER|HELLO|", 15) == 0) {
          char name[48];
          unsigned long long client_epoch = 0;
          long long client_sequence = -1;
          int parsed = sscanf(buffer + 15, "%47[^|]|%llu|%lld", name,
                              &client_epoch, &client_sequence);
          if (parsed != 3 || name[0] == '\0')
            continue;

          int index = find_observer(observers, &source, source_length);
          int is_new = 0;
          if (index < 0) {
            for (int i = 0; i < UDP_MAX_OBSERVERS; ++i) {
              if (!observers[i].active) {
                index = i;
                break;
              }
            }
            if (index < 0) {
              (void)send_udp_text(fd, &source, source_length,
                                  "ERROR|SERVER_FULL");
              continue;
            }
            memset(&observers[index], 0, sizeof(observers[index]));
            observers[index].active = 1;
            observers[index].address = source;
            observers[index].address_length = source_length;
            snprintf(observers[index].name, sizeof(observers[index].name),
                     "%s", name);
            is_new = 1;
          }
          observers[index].last_seen_ms = now_ms;

          if (is_new) {
            char welcome[96];
            (void)snprintf(welcome, sizeof(welcome), "WELCOME|OBSERVER|%d",
                           index + 1);
            (void)send_udp_text(fd, &source, source_length, welcome);
            fprintf(stderr, "UDP server: observer registered (%s), active=%d\n",
                    observers[index].name, observer_count(observers));
          }
          char pong[80];
          (void)snprintf(pong, sizeof(pong), "SERVER|PONG|%llu", epoch);
          (void)send_udp_text(fd, &source, source_length, pong);

          if (have_snapshot &&
              (client_epoch != epoch || client_sequence < 0 ||
               (unsigned long long)client_sequence < last_sequence)) {
            send_latest_snapshot(fd, &observers[index], epoch, last_snapshot,
                                 have_snapshot);
          }
          continue;
        }

        if (strcmp(buffer, "OBSERVER|BYE") == 0) {
          int index = find_observer(observers, &source, source_length);
          if (index >= 0) {
            fprintf(stderr, "UDP server: observer left (%s), active=%d\n",
                    observers[index].name, observer_count(observers) - 1);
            memset(&observers[index], 0, sizeof(observers[index]));
          }
          continue;
        }
      }
    }

    expire_observers(observers, monotonic_ms());
  }

  // Best-effort shutdown notice: send several copies because UDP delivery is
  // not guaranteed. Clients also have a heartbeat timeout as a fallback.
  for (int attempt = 0; attempt < 3; ++attempt) {
    for (int i = 0; i < UDP_MAX_OBSERVERS; ++i) {
      if (observers[i].active)
        (void)send_udp_text(fd, &observers[i].address,
                            observers[i].address_length, "SERVER|STOPPING");
    }
    if (attempt < 2) {
      struct timespec pause = {.tv_sec = 0, .tv_nsec = 50000000L};
      (void)nanosleep(&pause, NULL);
    }
  }

  close(fd);
  printf("UDP monitoring server stopped.\n");
  return 0;
}
