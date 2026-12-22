/* Host network backends, see net.h. */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include "net.h"
#include "../common.h"

enum kind { NET_NONE, NET_TAP, NET_UDP };

struct netdev {
    enum kind kind;
    int       fd;
    struct sockaddr_storage peer;
    socklen_t peer_len;
    char      desc[320];
};

static netdev *open_tap(netdev *n, const char *name)
{
    struct ifreq ifr = { 0 };

    n->fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
    if (n->fd < 0) {
        LOGE("net", "cannot open /dev/net/tun: %s", strerror(errno));
        return NULL;
    }
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
    if (ioctl(n->fd, TUNSETIFF, &ifr) < 0) {
        LOGE("net", "cannot attach to tap %s: %s (create it with: ip tuntap add dev %s mode tap user $USER)",
             name, strerror(errno), name);
        close(n->fd);
        return NULL;
    }
    n->kind = NET_TAP;
    snprintf(n->desc, sizeof n->desc, "tap %s", ifr.ifr_name);
    return n;
}

static netdev *open_udp(netdev *n, const char *args)
{
    char buf[256], *lport, *host, *rport;
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM }, *res;

    snprintf(buf, sizeof buf, "%s", args);
    lport = buf;
    host = strchr(lport, ':');
    rport = host ? strrchr(host + 1, ':') : NULL;
    if (!host || !rport) {
        LOGE("net", "udp backend: expected udp:LPORT:HOST:RPORT");
        return NULL;
    }
    *host++ = 0;
    *rport++ = 0;
    if (getaddrinfo(host, rport, &hints, &res) != 0) {
        LOGE("net", "udp backend: cannot resolve %s:%s", host, rport);
        return NULL;
    }
    memcpy(&n->peer, res->ai_addr, res->ai_addrlen);
    n->peer_len = res->ai_addrlen;
    int family = res->ai_family;
    freeaddrinfo(res);

    n->fd = socket(family, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (n->fd < 0)
        return NULL;
    struct addrinfo lh = { .ai_family = family, .ai_socktype = SOCK_DGRAM, .ai_flags = AI_PASSIVE };
    if (getaddrinfo(NULL, lport, &lh, &res) != 0 || bind(n->fd, res->ai_addr, res->ai_addrlen) < 0) {
        LOGE("net", "udp backend: cannot bind local port %s: %s", lport, strerror(errno));
        close(n->fd);
        return NULL;
    }
    freeaddrinfo(res);
    n->kind = NET_UDP;
    snprintf(n->desc, sizeof n->desc, "udp :%s -> %s:%s", lport, host, rport);
    return n;
}

netdev *net_open(const char *spec)
{
    netdev *n = calloc(1, sizeof *n);
    netdev *r = NULL;

    if (!n)
        return NULL;
    n->fd = -1;
    if (!spec || !strcmp(spec, "none")) {
        n->kind = NET_NONE;
        snprintf(n->desc, sizeof n->desc, "not connected");
        r = n;
    } else if (!strncmp(spec, "tap:", 4)) {
        r = open_tap(n, spec + 4);
    } else if (!strncmp(spec, "udp:", 4)) {
        r = open_udp(n, spec + 4);
    } else {
        LOGE("net", "unknown network backend '%s' (none, tap:NAME, udp:LPORT:HOST:RPORT)", spec);
    }
    if (!r)
        free(n);
    return r;
}

void net_close(netdev *n)
{
    if (!n)
        return;
    if (n->fd >= 0)
        close(n->fd);
    free(n);
}

bool net_connected(const netdev *n) { return n && n->kind != NET_NONE; }
const char *net_describe(const netdev *n) { return n ? n->desc : "not connected"; }

void net_send(netdev *n, const uint8_t *frame, size_t len)
{
    if (!n || n->fd < 0)
        return;
    ssize_t r = n->kind == NET_UDP
        ? sendto(n->fd, frame, len, 0, (struct sockaddr *)&n->peer, n->peer_len)
        : write(n->fd, frame, len);
    if (r < 0 && errno != EAGAIN && errno != ECONNREFUSED)
        LOGD("net", "%s: send failed: %s", n->desc, strerror(errno));
}

ssize_t net_recv(netdev *n, uint8_t *buf, size_t max)
{
    if (!n || n->fd < 0)
        return -1;
    /* Linux MSG_TRUNC returns the original datagram length, so a partial
     * datagram can never be delivered as a successful complete frame. */
    ssize_t r = n->kind == NET_UDP ? recv(n->fd, buf, max, MSG_TRUNC) : read(n->fd, buf, max);
    return r > 0 && (size_t)r <= max ? r : -1;
}
