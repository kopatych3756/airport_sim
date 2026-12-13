#define _POSIX_C_SOURCE 200809L
#include "server_transport.h"
#include "udp.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UDP_WINDOW 24
#define UDP_QUEUE_BYTES (512u * 1024u)
#define UDP_QUEUE_SOFT (128u * 1024u)
#define UDP_PRESSURE_MS 750
#define UDP_DRAIN_MS 4000
#define UDP_RETIRED_COUNT 4096

typedef struct Frame {
    struct Frame *next;
    uint64_t seq;
    size_t size;
    char line[];
} Frame;

typedef struct {
    UdpEndpoint endpoint;
    char session[UDP_SESSION_LEN + 1];
    int64_t lease_until, close_until, resend_at, last_progress, pressure_until;
    uint64_t last_seq, sent_through, acked;
    size_t queued_bytes;
    Frame *first, *last;
} UdpPeer;

typedef struct {
    char session[UDP_SESSION_LEN + 1];
    int64_t until;
} RetiredSession;

const char transport_name[] = "UDP";
const char transport_log[] = "udp_simulation.log";
static UdpPeer clients[MAX_PEERS];
static RetiredSession retired[UDP_RETIRED_COUNT];
static size_t retired_next, retired_size;
static uint64_t sent, resent, confirmed, expired, dropped;
static int udp_fd, stopping;

int transport_open(const char *host, int port, int *bound_port) {
    udp_fd = udp_open(host, port, bound_port);
    return udp_fd;
}

static void retire(int index) {
    UdpPeer *client = &clients[index];
    RetiredSession *entry = &retired[retired_next];
    strcpy(entry->session, client->session);
    entry->until = now_ms() + UDP_IDLE_MS;
    retired_next = (retired_next + 1) % UDP_RETIRED_COUNT;
    if (retired_size < UDP_RETIRED_COUNT) ++retired_size;

    Frame *frame = client->first;
    while (frame) {
        Frame *next = frame->next;
        free(frame);
        frame = next;
    }
    *client = (UdpPeer){0};
    peers[index] = (Peer){0};
}

static int was_retired(const char *session) {
    int64_t now = now_ms();
    for (size_t offset = 1; offset <= retired_size; ++offset) {
        size_t i = (retired_next + UDP_RETIRED_COUNT - offset) % UDP_RETIRED_COUNT;
        if (retired[i].until <= now) break;
        if (!strcmp(retired[i].session, session)) return 1;
    }
    return 0;
}

int transport_send(Peer *peer, const char *line) {
    UdpPeer *client = &clients[peer - peers];
    if (!client->session[0]) return -1;
    size_t length = strlen(line);
    size_t size = sizeof(Frame) + length + 1;
    if (length + UDP_SESSION_LEN + 27 > UDP_PACKET_SIZE ||
        client->queued_bytes + size > UDP_QUEUE_BYTES) return -1;
    Frame *frame = malloc(size);
    if (!frame) return -1;
    *frame = (Frame){.seq = ++client->last_seq, .size = size};
    memcpy(frame->line, line, length + 1);
    if (client->last) client->last->next = frame;
    else client->first = frame;
    client->last = frame;
    client->queued_bytes += size;
    if (!strncmp(line, "BYE ", 4)) client->close_until = now_ms() + UDP_DRAIN_MS;
    return 0;
}

static void acknowledge(UdpPeer *client, uint64_t seq) {
    if (seq <= client->acked || seq > client->sent_through) return;
    confirmed += seq - client->acked;
    client->acked = seq;
    client->last_progress = now_ms();
    while (client->first && client->first->seq <= seq) {
        Frame *head = client->first;
        client->first = head->next;
        client->queued_bytes -= head->size;
        free(head);
    }
    if (!client->first) client->last = NULL;
}

static void send_window(UdpPeer *client, int64_t now) {
    int retry = now >= client->resend_at && client->acked < client->sent_through;
    if (retry || client->acked == client->sent_through)
        client->resend_at = now + UDP_RETRY_MS;
    for (Frame *frame = client->first; frame && frame->seq - client->acked <= UDP_WINDOW;
         frame = frame->next) {
        int repeated = frame->seq <= client->sent_through;
        if (repeated && !retry) continue;
        if (udp_send(udp_fd, &client->endpoint, "DATA %s %" PRIu64 " %s",
                     client->session, frame->seq, frame->line)) break;
        if (repeated) {
            ++resent;
        } else {
            client->sent_through = frame->seq;
            ++sent;
        }
    }
}

static void register_session(int index, char **words, int count) {
    Peer *peer = &peers[index];
    enum Role role = parse_role(words[3]);
    char line[NET_LINE] = "HELLO " NET_PROTOCOL;
    if (role != CONTROL && count == 5) {
        snprintf(line, sizeof(line), "HELLO " NET_PROTOCOL " %s %s", words[3], words[4]);
    } else if (role == CONTROL && (count == 6 || count == 8)) {
        const char *auth = words[4];
        if (!strcmp(auth, "-")) {
            strcpy(line, "HELLO " NET_PROTOCOL " CONTROL");
        } else if (*auth == '+' && valid_token(auth + 1, NET_TOKEN_LIMIT)) {
            snprintf(line, sizeof(line), "HELLO " NET_PROTOCOL " CONTROL %s", auth + 1);
        }
    }
    if (server_receive_line(peer, line)) return;

    if (role == AIRCRAFT) strcpy(line, "REQUEST");
    else if (role == RUNWAY) strcpy(line, "READY");
    else if (role == CONTROL) {
        if (count == 6) snprintf(line, sizeof(line), "%s", words[5]);
        else snprintf(line, sizeof(line), "%s %s %s", words[5], words[6], words[7]);
    } else return;
    server_receive_line(peer, line);
}

static int find_session(const UdpEndpoint *sender, const char *session, int *slot) {
    *slot = -1;
    for (int i = 0; i < MAX_PEERS; ++i) {
        UdpPeer *client = &clients[i];
        if (!client->session[0]) {
            if (*slot < 0) *slot = i;
        } else if (!strcmp(session, client->session) && udp_same_endpoint(sender, &client->endpoint)) {
            return i;
        }
    }
    return -1;
}

static void packet_received(char *packet, const UdpEndpoint *sender) {
    char *words[8];
    int count = split_line(packet, words, 8);
    if (count < 2) return;
    int hello = !strcmp(words[0], "HELLO");
    if (hello && (count < 5 || strcmp(words[1], UDP_VERSION))) return;
    const char *session = words[hello ? 2 : 1];
    if (!udp_valid_session(session)) return;
    uint64_t ack = 0;
    int ping = count == 2 && !strcmp(words[0], "PING");
    int leave = count == 2 && !strcmp(words[0], "LEAVE");
    int valid_ack = count == 3 && !strcmp(words[0], "ACK") && !udp_sequence(words[2], &ack);
    if (!hello && !ping && !leave && !valid_ack) return;

    int slot;
    int index = find_session(sender, session, &slot);
    int64_t now = now_ms();
    if (index >= 0) {
        UdpPeer *client = &clients[index];
        client->lease_until = now + UDP_LEASE_MS;
        if (ping) udp_send(udp_fd, sender, "PONG %s", session);
        if (valid_ack) {
            acknowledge(client, ack);
            if (peers[index].closing && !client->first)
                udp_send(udp_fd, sender, "CLOSED %s", session);
        }
        if (leave) {
            peer_disconnect(&peers[index]);
            retire(index);
        }
    } else if (hello) {
        if (was_retired(session)) {
            udp_send(udp_fd, sender, "DROP %s SESSION_ENDED", session);
        } else if (stopping || slot < 0) {
            udp_send(udp_fd, sender, "DROP %s %s", session, stopping ? "SERVER_STOPPING" : "SERVER_FULL");
        } else {
            UdpPeer *client = &clients[slot];
            strcpy(client->session, session);
            client->endpoint = *sender;
            client->lease_until = now + UDP_LEASE_MS;
            peers[slot].loopback = udp_loopback(sender);
            register_session(slot, words, count);
        }
    }
}

static int service_peers(void) {
    int pending = 0;
    int64_t now = now_ms();
    for (int i = 0; i < MAX_PEERS; ++i) {
        UdpPeer *client = &clients[i];
        Peer *peer = &peers[i];
        if (!client->session[0]) continue;
        if (peer->broken) {
            ++dropped;
            udp_send(udp_fd, &client->endpoint, "DROP %s OUTPUT_LIMIT", client->session);
            retire(i);
        } else if (peer->closing && (!client->first || now >= client->close_until)) {
            retire(i);
        } else if (!peer->closing && now >= client->lease_until) {
            ++expired;
            peer_disconnect(peer);
            retire(i);
        } else if (client->first) {
            send_window(client, now);
            ++pending;
        }
    }
    return pending;
}

int transport_cycle(int timeout_ms) {
    if (service_peers() && timeout_ms > 20) timeout_ms = 20;
    struct pollfd fd = {udp_fd, POLLIN, 0};
    int ready = poll(&fd, 1, timeout_ms);
    if (ready <= 0) return ready < 0 && errno != EINTR ? -1 : 0;
    if (fd.revents & (POLLERR | POLLNVAL | POLLHUP)) return -1;
    for (int i = 0; i < 512; ++i) {
        UdpEndpoint sender = {0};
        char packet[UDP_PACKET_SIZE + 1];
        int result = udp_read(udp_fd, &sender, packet);
        if (result == 0) break;
        if (result == -2) return -1;
        if (result == 1) packet_received(packet, &sender);
    }
    service_peers();
    return 0;
}

int transport_tick_ready(void) {
    int ready = 1;
    int64_t now = now_ms();
    for (int i = 0; i < MAX_PEERS; ++i) {
        UdpPeer *client = &clients[i];
        if (peers[i].role != WATCH || peers[i].closing || peers[i].broken) continue;
        if (client->queued_bytes < UDP_QUEUE_SOFT) {
            client->pressure_until = 0;
            continue;
        }
        if (!client->pressure_until && client->last_progress && now - client->last_progress < UDP_PRESSURE_MS)
            client->pressure_until = now + UDP_PRESSURE_MS;
        if (now < client->pressure_until) ready = 0;
    }
    return ready;
}

void transport_shutdown(const char *reason) {
    stopping = 1;
    for (int i = 0; i < MAX_PEERS; ++i)
        if (clients[i].session[0] && !peers[i].closing && !peers[i].broken)
            peer_goodbye(&peers[i], reason);
    int64_t until = now_ms() + UDP_DRAIN_MS;
    while (now_ms() < until && service_peers())
        if (transport_cycle(20)) break;
    for (int i = 0; i < MAX_PEERS; ++i)
        if (clients[i].session[0]) retire(i);
    close(udp_fd);
    dprintf(STDOUT_FILENO, "UDP_STATS sent=%" PRIu64 " resent=%" PRIu64 " confirmed=%" PRIu64
            " expired=%" PRIu64 " dropped=%" PRIu64 "\n", sent, resent, confirmed, expired, dropped);
}
