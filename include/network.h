#ifndef NETWORK_H
#define NETWORK_H

#include "types.h"

// Observer clients are registered by datagrams and
// are tracked through periodic leases rather than persistent connections.
int network_publish_udp_simulation(Simulation *sim, const char *host,
                                   const char *port);
int network_udp_server_run(const char *bind_host, const char *port);
int network_udp_client_run(const char *host, const char *port,
                           const char *bind_host, const char *local_port,
                           const char *observer_name);

#endif
