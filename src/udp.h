#ifndef AIRPORT_UDP_H
#define AIRPORT_UDP_H

#include "net.h"

#include <netinet/in.h>
#include <sys/socket.h>

#define UDP_VERSION "U1"
#define UDP_SESSION_LEN 32
#define UDP_PACKET_SIZE 1200
#define UDP_RETRY_MS 120
#define UDP_HEARTBEAT_MS 400
#define UDP_LEASE_MS 5000
#define UDP_IDLE_MS (UDP_LEASE_MS + 1000)
#define UDP_BYE_CONFIRM_MS (4 * UDP_RETRY_MS)

typedef struct {
    struct sockaddr_storage address;
    socklen_t length;
    int has_local;
    struct in_addr local_v4;
    struct in6_addr local_v6;
    unsigned interface_index;
} UdpEndpoint;

int udp_open(const char *host, int port, int *bound_port);
int udp_send(int fd, const UdpEndpoint *endpoint, const char *format, ...);
int udp_read(int fd, UdpEndpoint *endpoint, char packet[UDP_PACKET_SIZE + 1]);
int udp_same_endpoint(const UdpEndpoint *a, const UdpEndpoint *b);
int udp_loopback(const UdpEndpoint *endpoint);
int udp_valid_session(const char *session);
int udp_make_session(char session[UDP_SESSION_LEN + 1]);
int udp_sequence(const char *value, uint64_t *seq);

#endif
