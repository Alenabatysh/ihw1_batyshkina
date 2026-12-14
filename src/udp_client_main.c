#include "network.h"

#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc < 3 || argc > 6) {
    fprintf(stderr,
            "Usage: %s <server_ip> <server_port> [bind_ip] [local_port] "
            "[observer_name]\n",
            argv[0]);
    return 2;
  }

  const char *bind_ip = argc >= 4 ? argv[3] : "0.0.0.0";
  const char *local_port = argc >= 5 ? argv[4] : "0";
  char default_name[48];
  (void)snprintf(default_name, sizeof(default_name), "observer-%ld",
                 (long)getpid());
  const char *name = argc >= 6 ? argv[5] : default_name;

  return network_udp_client_run(argv[1], argv[2], bind_ip, local_port, name);
}
