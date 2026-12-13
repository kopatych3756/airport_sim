#include "server_transport.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#define HANDSHAKE_MS 3000
#define DRAIN_MS 2000

typedef struct {
    Channel wire;
    int64_t deadline;
} TcpPeer;

const char transport_name[] = "TCP";
const char transport_log[] = "tcp_simulation.log";
static TcpPeer tcp_peers[MAX_PEERS];
static int listener;

int transport_open(const char *host, int port, int *bound_port) {
    for (int i = 0; i < MAX_PEERS; ++i) tcp_peers[i].wire.fd = -1;
    listener = net_listen(host, port, bound_port);
    return listener;
}

int transport_send(Peer *peer, const char *line) {
    TcpPeer *connection = &tcp_peers[peer - peers];
    if (!strncmp(line, "BYE ", 4)) connection->deadline = now_ms() + DRAIN_MS;
    return channel_send(&connection->wire, "%s", line);
}

static void accept_ready(int listener) {
    for (int accepted = 0; accepted < 32; ++accepted) {
        int loopback;
        int fd = net_accept(listener, &loopback);
        if (fd < 0) return;
        int slot = 0;
        while (slot < MAX_PEERS && tcp_peers[slot].wire.fd != -1) ++slot;
        if (slot == MAX_PEERS) {
            close(fd);
        } else {
            peers[slot] = (Peer){.loopback = loopback};
            tcp_peers[slot] = (TcpPeer){.wire.fd = fd, .deadline = now_ms() + HANDSHAKE_MS};
        }
    }
}

static int network_cycle(int listening, int timeout) {
    struct pollfd poll_fds[MAX_PEERS + 1];
    int slots[MAX_PEERS + 1];
    int count = 1;
    int64_t now = now_ms();
    poll_fds[0] = (struct pollfd){listening ? listener : -1, POLLIN, 0};
    for (int i = 0; i < MAX_PEERS; ++i) {
        Peer *p = &peers[i];
        TcpPeer *connection = &tcp_peers[i];
        if (connection->wire.fd < 0) continue;
        int timed = p->closing || peer_needs_handshake(p);
        if (p->broken || (p->closing && !channel_pending(&connection->wire)) ||
            (timed && now >= connection->deadline)) {
            peer_drop(p);
            channel_close(&connection->wire);
            *p = (Peer){0};
            continue;
        }
        if (timed && connection->deadline - now < timeout)
            timeout = (int)(connection->deadline - now);
        short events = p->closing ? 0 : POLLIN;
        if (channel_pending(&connection->wire)) events |= POLLOUT;
        slots[count] = i;
        poll_fds[count++] = (struct pollfd){connection->wire.fd, events, 0};
    }
    int ready = poll(poll_fds, (nfds_t)count, timeout);
    if (ready < 0) return errno == EINTR ? 0 : -1;
    if (poll_fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
    if (poll_fds[0].revents & POLLIN) accept_ready(listener);

    for (int i = 1; i < count; ++i) {
        Peer *peer = &peers[slots[i]];
        Channel *wire = &tcp_peers[slots[i]].wire;
        short events = poll_fds[i].revents;
        if (!events || peer->broken) continue;
        if (!peer->closing && (events & (POLLIN | POLLHUP))) {
            int result = channel_read(wire, server_receive_line, peer);
            if (result == 1 || result == -1) peer_disconnect(peer);
        }
        if (peer->broken) continue;
        if ((events & POLLOUT) && channel_flush(wire)) peer_disconnect(peer);
        if ((events & (POLLERR | POLLNVAL)) || (peer->closing && (events & POLLHUP)))
            peer_disconnect(peer);
    }
    return 0;
}

int transport_cycle(int timeout_ms) {
    return network_cycle(1, timeout_ms);
}

int transport_tick_ready(void) {
    return 1;
}

void transport_shutdown(const char *reason) {
    for (int i = 0; i < MAX_PEERS; ++i)
        if (tcp_peers[i].wire.fd >= 0 && !peers[i].closing && !peers[i].broken)
            peer_goodbye(&peers[i], reason);
    int64_t limit = now_ms() + DRAIN_MS;
    for (;;) {
        int pending = 0;
        for (int i = 0; i < MAX_PEERS; ++i)
            if (!peers[i].broken && channel_pending(&tcp_peers[i].wire)) ++pending;
        int64_t wait = limit - now_ms();
        if (!pending || wait <= 0 || network_cycle(0, (int)wait)) break;
    }
    for (int i = 0; i < MAX_PEERS; ++i) channel_close(&tcp_peers[i].wire);
    close(listener);
}
