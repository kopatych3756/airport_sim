#define _GNU_SOURCE
#include "udp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

static int endpoint_port(const UdpEndpoint *endpoint) {
    if (endpoint->address.ss_family == AF_INET)
        return ntohs(((const struct sockaddr_in *)&endpoint->address)->sin_port);
    return ntohs(((const struct sockaddr_in6 *)&endpoint->address)->sin6_port);
}

int udp_open(const char *host, int port, int *bound_port) {
    struct addrinfo *addr = net_address(host, port, SOCK_DGRAM);
    if (!addr) return -1;
    int fd = socket(addr->ai_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd >= 0) {
        UdpEndpoint local = {.length = sizeof(local.address)};
        int enabled = 1;
        int ipv6 = addr->ai_family == AF_INET6;
        int failed = bound_port
            ? ((ipv6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled))) ||
               setsockopt(fd, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP,
                          ipv6 ? IPV6_RECVPKTINFO : IP_PKTINFO, &enabled, sizeof(enabled)) ||
               bind(fd, addr->ai_addr, addr->ai_addrlen) ||
               getsockname(fd, (struct sockaddr *)&local.address, &local.length))
            : connect(fd, addr->ai_addr, addr->ai_addrlen);
        if (failed) {
            int error = errno;
            close(fd);
            errno = error;
            fd = -1;
        } else if (bound_port) {
            *bound_port = endpoint_port(&local);
        }
    }
    freeaddrinfo(addr);
    return fd;
}

int udp_send(int fd, const UdpEndpoint *endpoint, const char *format, ...) {
    char packet[UDP_PACKET_SIZE + 1];
    va_list args;
    va_start(args, format);
    int size = vsnprintf(packet, sizeof(packet), format, args);
    va_end(args);
    if (size <= 0 || size > UDP_PACKET_SIZE) return -1;
    struct iovec payload = {packet, (size_t)size};
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1};
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(struct in6_pktinfo))];
    } control = {0};
    if (endpoint) {
        message.msg_name = (void *)&endpoint->address;
        message.msg_namelen = endpoint->length;
    }
    if (endpoint && endpoint->has_local) {
        int ipv6 = endpoint->address.ss_family == AF_INET6;
        message.msg_control = control.bytes;
        message.msg_controllen = ipv6 ? CMSG_SPACE(sizeof(struct in6_pktinfo))
                                      : CMSG_SPACE(sizeof(struct in_pktinfo));
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        if (ipv6) {
            header->cmsg_level = IPPROTO_IPV6;
            header->cmsg_type = IPV6_PKTINFO;
            header->cmsg_len = CMSG_LEN(sizeof(struct in6_pktinfo));
            struct in6_pktinfo info = {.ipi6_addr = endpoint->local_v6};
            if (IN6_IS_ADDR_LINKLOCAL(&info.ipi6_addr)) info.ipi6_ifindex = endpoint->interface_index;
            memcpy(CMSG_DATA(header), &info, sizeof(info));
        } else {
            header->cmsg_level = IPPROTO_IP;
            header->cmsg_type = IP_PKTINFO;
            header->cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo));
            struct in_pktinfo info = {.ipi_spec_dst = endpoint->local_v4};
            memcpy(CMSG_DATA(header), &info, sizeof(info));
        }
    }
    return sendmsg(fd, &message, MSG_NOSIGNAL) == size ? 0 : -1;
}

int udp_read(int fd, UdpEndpoint *endpoint, char packet[UDP_PACKET_SIZE + 1]) {
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(struct in6_pktinfo))];
    } control;
    struct iovec payload = {packet, UDP_PACKET_SIZE + 1};
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1};
    if (endpoint) {
        message.msg_name = &endpoint->address;
        message.msg_namelen = sizeof(endpoint->address);
        message.msg_control = control.bytes;
        message.msg_controllen = sizeof(control.bytes);
    }
    ssize_t size = recvmsg(fd, &message, MSG_TRUNC);
    if (size < 0) return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -2;
    if (size == 0 || size > UDP_PACKET_SIZE) return -1;
    for (ssize_t i = 0; i < size; ++i) {
        unsigned char byte = (unsigned char)packet[i];
        if (byte < 32 || byte == 127) return -1;
    }
    if (endpoint) {
        endpoint->length = message.msg_namelen;
        for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header;
             header = CMSG_NXTHDR(&message, header)) {
            if (header->cmsg_level == IPPROTO_IP && header->cmsg_type == IP_PKTINFO &&
                header->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
                struct in_pktinfo info;
                memcpy(&info, CMSG_DATA(header), sizeof(info));
                endpoint->local_v4 = info.ipi_spec_dst;
                endpoint->has_local = 1;
            } else if (header->cmsg_level == IPPROTO_IPV6 && header->cmsg_type == IPV6_PKTINFO &&
                       header->cmsg_len >= CMSG_LEN(sizeof(struct in6_pktinfo))) {
                struct in6_pktinfo info;
                memcpy(&info, CMSG_DATA(header), sizeof(info));
                endpoint->local_v6 = info.ipi6_addr;
                endpoint->interface_index = info.ipi6_ifindex;
                endpoint->has_local = 1;
            }
        }
    }
    packet[size] = '\0';
    return 1;
}

int udp_same_endpoint(const UdpEndpoint *a, const UdpEndpoint *b) {
    if (a->address.ss_family != b->address.ss_family || endpoint_port(a) != endpoint_port(b))
        return 0;
    if (a->address.ss_family == AF_INET) {
        const struct sockaddr_in *x = (const struct sockaddr_in *)&a->address;
        const struct sockaddr_in *y = (const struct sockaddr_in *)&b->address;
        return x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)&a->address;
    const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)&b->address;
    return x->sin6_scope_id == y->sin6_scope_id &&
           !memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr));
}

int udp_loopback(const UdpEndpoint *endpoint) {
    if (endpoint->address.ss_family == AF_INET) {
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)&endpoint->address;
        return (ntohl(v4->sin_addr.s_addr) >> 24) == 127;
    }
    const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)&endpoint->address;
    return IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr);
}

int udp_valid_session(const char *session) {
    return strlen(session) == UDP_SESSION_LEN &&
           strspn(session, "0123456789abcdef") == UDP_SESSION_LEN;
}

int udp_make_session(char session[UDP_SESSION_LEN + 1]) {
    unsigned char bytes[UDP_SESSION_LEN / 2];
    if (getrandom(bytes, sizeof(bytes), 0) != (ssize_t)sizeof(bytes)) return -1;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        session[i * 2] = hex[bytes[i] >> 4];
        session[i * 2 + 1] = hex[bytes[i] & 15];
    }
    session[UDP_SESSION_LEN] = '\0';
    return 0;
}

int udp_sequence(const char *value, uint64_t *seq) {
    if (!*value || strspn(value, "0123456789") != strlen(value)) return -1;
    errno = 0;
    uintmax_t parsed = strtoumax(value, NULL, 10);
    if (errno || parsed > UINT64_MAX) return -1;
    *seq = (uint64_t)parsed;
    return 0;
}
