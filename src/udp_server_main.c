#include "network.h"

#include <stdio.h>

int main(int argc, char **argv) {
  const char *bind_ip = "0.0.0.0";
  const char *port = "5556";

  if (argc == 2) {
    port = argv[1];
  } else if (argc == 3) {
    bind_ip = argv[1];
    port = argv[2];
  } else if (argc != 1) {
    fprintf(stderr, "Usage: %s [bind_ip] [port]\n", argv[0]);
    return 2;
  }
  return network_udp_server_run(bind_ip, port);
}
