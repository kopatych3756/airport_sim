#define _POSIX_C_SOURCE 200809L
#include "airport.h"
#include "udp.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef CLIENT_ROLE
#error CLIENT_ROLE is required
#endif

typedef struct {
    int fd, exit_code, result_ok;
    uint64_t received;
    int64_t last_response, bye_until;
    char session[UDP_SESSION_LEN + 1];
} Client;

static void usage(const char *program) {
    if (CLIENT_ROLE == CONTROL) {
        printf("Usage: %s IP PORT status|start\n"
               "       %s IP PORT off|on AIRCRAFT|RUNWAY|WATCH NAME\n"
               "Use AIRPORT_CONTROL_TOKEN if configured on the server.\n", program, program);
    } else {
        printf("Usage: %s IP PORT NAME\n", program);
    }
}

static int make_hello(char hello[UDP_PACKET_SIZE + 1], const Client *client, int argc, char **argv) {
    const char *request = argv[3];
    if (CLIENT_ROLE != CONTROL) {
        if (argc != 4 || !valid_token(request, NAME_LEN - 1)) return -1;
        snprintf(hello, UDP_PACKET_SIZE + 1, "HELLO " UDP_VERSION " %s %s %s",
                 client->session, role_name(CLIENT_ROLE), request);
        return 0;
    }
    const char *token = getenv("AIRPORT_CONTROL_TOKEN");
    if (token && !valid_token(token, NET_TOKEN_LIMIT)) return -1;
    const char *prefix = token ? "+" : "-";
    const char *secret = token ? token : "";
    if (argc == 4 && (!strcmp(request, "status") || !strcmp(request, "start"))) {
        snprintf(hello, UDP_PACKET_SIZE + 1, "HELLO " UDP_VERSION " %s CONTROL %s%s %s",
                 client->session, prefix, secret, !strcmp(request, "status") ? "STATUS" : "START");
        return 0;
    }
    if (argc != 6 || (strcmp(request, "off") && strcmp(request, "on")) ||
        parse_role(argv[4]) < AIRCRAFT || parse_role(argv[4]) > WATCH ||
        !valid_token(argv[5], NAME_LEN - 1)) return -1;
    snprintf(hello, UDP_PACKET_SIZE + 1, "HELLO " UDP_VERSION " %s CONTROL %s%s %s %s %s",
             client->session, prefix, secret, !strcmp(request, "off") ? "OFF" : "ON", argv[4], argv[5]);
    return 0;
}

static int application_line(Client *client, const char *line) {
    if (net_show_line(line)) return -1;
    if (!strcmp(line, "RESULT OK")) client->result_ok = 1;
    else if (!strncmp(line, "ERROR ", 6) || !strncmp(line, "RESULT ERROR ", 13))
        client->exit_code = 2;
    else if (!strncmp(line, "BYE ", 4)) {
        client->bye_until = now_ms() + UDP_BYE_CONFIRM_MS;
        if (CLIENT_ROLE == CONTROL && !client->result_ok && !client->exit_code)
            client->exit_code = 3;
    }
    return 0;
}

static int receive_packet(Client *client, char *packet) {
    char *save;
    char *kind = strtok_r(packet, " ", &save);
    char *session = strtok_r(NULL, " ", &save);
    if (!session || strcmp(session, client->session)) return 0;

    if (!strcmp(kind, "PONG") && !*save) {
        client->last_response = now_ms();
        return 0;
    }
    if (!strcmp(kind, "DROP") && *save && !client->bye_until) {
        dprintf(STDERR_FILENO, "UDP session ended: %s\n", save);
        client->exit_code = 3;
        client->bye_until = now_ms();
        return 0;
    }
    if (!strcmp(kind, "CLOSED") && !*save && client->bye_until)
        client->bye_until = now_ms();
    if (strcmp(kind, "DATA")) return 0;

    char *number = strtok_r(NULL, " ", &save);
    uint64_t seq;
    if (!number || udp_sequence(number, &seq) || seq == 0 || !*save) return 0;
    client->last_response = now_ms();
    if (seq == client->received + 1 && !client->bye_until) {
        if (application_line(client, save)) return -1;
        client->received = seq;
    }
    udp_send(client->fd, NULL, "ACK %s %" PRIu64, client->session, client->received);
    return 0;
}

static int exchange(Client *client, const char *hello) {
    int64_t wake = now_ms();
    client->last_response = wake;
    while (!interrupted) {
        int64_t now = now_ms();
        if (client->bye_until && now >= client->bye_until) return client->exit_code;
        if (!client->bye_until && now - client->last_response >= (client->received ? UDP_IDLE_MS : UDP_LEASE_MS)) {
            dprintf(STDERR_FILENO, "UDP timeout: %s.\n",
                    client->received ? "server stopped responding" : "no registration response");
            return 3;
        }
        if (!client->bye_until && now >= wake) {
            if (client->received) udp_send(client->fd, NULL, "PING %s", client->session);
            else udp_send(client->fd, NULL, "%s", hello);
            wake = now + (client->received ? UDP_HEARTBEAT_MS : UDP_RETRY_MS);
        }
        struct pollfd fd = {client->fd, POLLIN, 0};
        int ready = poll(&fd, 1, 50);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (fd.revents & POLLNVAL)) return 3;
        if (!(fd.revents & (POLLIN | POLLERR))) continue;
        for (int i = 0; i < 128; ++i) {
            char packet[UDP_PACKET_SIZE + 1];
            int result = udp_read(client->fd, NULL, packet);
            if (result == 0) break;
            if (result == -2) {
                if (errno == ECONNREFUSED || errno == EHOSTUNREACH || errno == ENETUNREACH) break;
                return 3;
            }
            if (result == 1 && receive_packet(client, packet)) return 4;
        }
    }
    return 130;
}

int main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(argv[0]);
        return 0;
    }
    int port;
    if (argc < 4 || parse_number(argv[2], 65535, &port) || !port) {
        usage(argv[0]);
        return 2;
    }

    Client client = {0};
    char hello[UDP_PACKET_SIZE + 1];
    if (setup_signals() || udp_make_session(client.session)) {
        perror("UDP initialization");
        return 3;
    }
    if (make_hello(hello, &client, argc, argv)) {
        usage(argv[0]);
        return 2;
    }
    client.fd = udp_open(argv[1], port, NULL);
    if (client.fd < 0) {
        perror("UDP socket");
        return 3;
    }
    int result = exchange(&client, hello);
    if (result == 130 || result == 4) {
        udp_send(client.fd, NULL, "LEAVE %s", client.session);
        udp_send(client.fd, NULL, "LEAVE %s", client.session);
    }
    close(client.fd);
    return result;
}
