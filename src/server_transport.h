#ifndef AIRPORT_SERVER_TRANSPORT_H
#define AIRPORT_SERVER_TRANSPORT_H

#include "airport.h"
#include "net.h"

#define MAX_WATCHES 48
#define MAX_PEERS (MAX_PLANES + MAX_RUNWAYS + MAX_WATCHES + 24)

typedef struct {
    enum Role role;
    int index, loopback, closing, broken;
    char name[NAME_LEN];
} Peer;

extern Peer peers[MAX_PEERS];
extern const char transport_name[];
extern const char transport_log[];
extern const char *control_token;

int server_receive_line(void *context, char *line);
int peer_needs_handshake(const Peer *peer);
void peer_drop(Peer *peer);
void peer_disconnect(Peer *peer);
void peer_goodbye(Peer *peer, const char *reason);

int transport_open(const char *host, int port, int *bound_port);
int transport_cycle(int timeout_ms);
int transport_tick_ready(void);
int transport_send(Peer *peer, const char *line);
void transport_shutdown(const char *reason);

#endif
