#define _POSIX_C_SOURCE 200809L
#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t interrupted;

static void interrupt_handler(int signal_number) {
    (void)signal_number;
    interrupted = 1;
}

int setup_signals(void) {
    struct sigaction action = {.sa_handler = interrupt_handler};
    sigemptyset(&action.sa_mask);
    return sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
           signal(SIGPIPE, SIG_IGN) == SIG_ERR;
}

const char *role_name(enum Role role) {
    static const char *names[] = {"NONE", "AIRCRAFT", "RUNWAY", "WATCH", "CONTROL"};
    return names[role];
}

enum Role parse_role(const char *name) {
    for (enum Role role = AIRCRAFT; role <= CONTROL; ++role)
        if (!strcmp(name, role_name(role))) return role;
    return NONE;
}

int valid_token(const char *token, size_t limit) {
    if (!*token || strlen(token) > limit) return 0;
    for (const unsigned char *p = (const unsigned char *)token; *p; ++p)
        if (*p <= 32 || *p == 127) return 0;
    return 1;
}

int split_line(char *line, char **words, int size) {
    int count = 0;
    char *save;
    for (char *word = strtok_r(line, " ", &save); word; word = strtok_r(NULL, " ", &save)) {
        if (count == size) return -1;
        words[count++] = word;
    }
    return count;
}

int parse_number(const char *text, int max, int *value) {
    if (!*text || strspn(text, "0123456789") != strlen(text)) return -1;
    errno = 0;
    long number = strtol(text, NULL, 10);
    if (errno || number > max) return -1;
    *value = (int)number;
    return 0;
}

int64_t now_ms(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

struct addrinfo *net_address(const char *host, int port, int socket_type) {
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned int)(unsigned short)port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = socket_type,
                             .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV};
    struct addrinfo *result;
    int status = getaddrinfo(host, service, &hints, &result);
    if (!status) return result;
    fprintf(stderr, "IP %s: %s\n", host, gai_strerror(status));
    errno = EINVAL;
    return NULL;
}

int net_show_line(const char *line) {
    size_t size = strlen(line);
    while (size) {
        ssize_t written = write(STDOUT_FILENO, line, size);
        if (written < 0 && errno == EINTR && !interrupted) continue;
        if (written <= 0) return -1;
        size -= (size_t)written;
        line += written;
    }
    return write(STDOUT_FILENO, "\n", 1) == 1 ? 0 : -1;
}
