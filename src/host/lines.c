/* 16 async lines as raw TCP streams, see lines.h. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "lines.h"
#include "common.h"

#define IN_SIZE  4096
#define OUT_SIZE 65536

typedef struct {
    int      listener, client;           /* -1 = none */
    bool     eof;                        /* the peer closed: drain the input first */
    uint8_t  in[IN_SIZE], out[OUT_SIZE];
    size_t   in_pos, in_len, out_len;
    /* --line: connect out instead of listening */
    bool     dial;
    struct sockaddr_in peer;
    int      pending;                    /* socket being connected, -1 = none */
    time_t   retry;                      /* no attempt before this time */
    int      telnet;                     /* received: 1 after IAC, 2 option, 3 in SB, 4 IAC in SB */
} line_port;

static line_port port[LINES_COUNT];
static bool opened;

static void client_close(int n)
{
    line_port *p = &port[n];
    if (p->client < 0)
        return;
    close(p->client);
    p->client = -1;
    p->eof = false;
    p->telnet = 0;
    p->in_pos = p->in_len = p->out_len = 0;
    LOGI("lines", "line %d: client disconnected", n + 1);
}

static void ports_init(void)
{
    if (opened)
        return;
    for (int n = 0; n < LINES_COUNT; n++)
        port[n].listener = port[n].client = port[n].pending = -1;
    opened = true;
}

int lines_open(const char *spec)
{
    char *end = NULL;
    long base = strncmp(spec, "tcp:", 4) ? -1 : strtol(spec + 4, &end, 10);
    if (base < 1 || base > 65535 - LINES_COUNT || end == spec + 4 || *end) {
        LOGE("lines", "--lines expects tcp:BASE (1-%d), got '%s'", 65535 - LINES_COUNT, spec);
        return -1;
    }
    ports_init();
    for (int n = 0; n < LINES_COUNT; n++) {
        struct sockaddr_in a = { .sin_family = AF_INET,
                                 .sin_port = htons((uint16_t)(base + n + 1)),
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
        port[n].listener = fd;
        if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
            bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1) < 0 ||
            fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
            LOGE("lines", "line %d: cannot listen on 127.0.0.1:%ld: %s", n + 1,
                 base + n + 1, strerror(errno));
            lines_close();
            return -1;
        }
    }
    LOGI("lines", "lines 1-%d on 127.0.0.1:%ld-%ld", LINES_COUNT, base + 1, base + LINES_COUNT);
    return 0;
}

int lines_connect(const char *spec)
{
    int n, used = 0;
    char host[256], service[16];
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;

    if (sscanf(spec, "%d=%255[^:]:%15[0-9]%n", &n, host, service, &used) != 3 ||
        spec[used] || n < 1 || n > LINES_COUNT) {
        LOGE("lines", "--line expects N=HOST:PORT with N 1-%d, got '%s'", LINES_COUNT, spec);
        return -1;
    }
    int rc = getaddrinfo(host, service, &hints, &res);
    if (rc) {
        LOGE("lines", "--line %s: %s", spec, gai_strerror(rc));
        return -1;
    }
    ports_init();
    line_port *p = &port[n - 1];
    memcpy(&p->peer, res->ai_addr, sizeof p->peer);
    freeaddrinfo(res);
    p->dial = true;
    if (p->listener >= 0)                /* --lines has opened it */
        close(p->listener);
    p->listener = -1;
    LOGI("lines", "line %d connects to %s:%s", n, host, service);
    return 0;
}

/* One step of an outgoing connection: start it, or see whether it is made.
 * Returns the connected socket or -1. */
static int dial_step(line_port *p)
{
    if (p->client >= 0)
        return -1;
    if (p->pending < 0) {
        time_t now = time(NULL);
        if (now < p->retry)
            return -1;
        p->retry = now + 2;
        p->pending = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (p->pending < 0)
            return -1;
        connect(p->pending, (struct sockaddr *)&p->peer, sizeof p->peer);
    }
    struct pollfd f = { .fd = p->pending, .events = POLLOUT };
    int err = 0;
    socklen_t len = sizeof err;
    if (poll(&f, 1, 0) <= 0)
        return -1;                       /* still connecting */
    getsockopt(p->pending, SOL_SOCKET, SO_ERROR, &err, &len);
    int fd = p->pending;
    p->pending = -1;
    if (!err && !(f.revents & (POLLERR | POLLHUP)))
        return fd;
    close(fd);
    return -1;
}

/* Remove telnet commands from what a dialled peer sent. */
static size_t telnet_filter(line_port *p, uint8_t *b, size_t len)
{
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = b[i];
        switch (p->telnet) {
        case 0:
            if (c == 255)
                p->telnet = 1;
            else
                b[out++] = c;
            break;
        case 1:
            p->telnet = c >= 251 && c <= 254 ? 2 : c == 250 ? 3 : 0;
            if (c == 255)
                b[out++] = c;            /* an escaped data byte */
            break;
        case 2: p->telnet = 0; break;
        case 3: p->telnet = c == 255 ? 4 : 3; break;
        default: p->telnet = c == 240 ? 0 : 3; break;
        }
    }
    return out;
}

static bool would_block(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static void flush(int n)
{
    line_port *p = &port[n];
    if (p->client < 0 || !p->out_len)
        return;
    ssize_t w = send(p->client, p->out, p->out_len, MSG_NOSIGNAL);
    if (w > 0) {
        p->out_len -= (size_t)w;
        memmove(p->out, p->out + w, p->out_len);
    } else if (w < 0 && !would_block()) {
        client_close(n);
    }
}

void lines_poll(void)
{
    if (!opened)
        return;
    for (int n = 0; n < LINES_COUNT; n++) {
        line_port *p = &port[n];
        int c = -1;
        if (p->dial)
            c = dial_step(p);
        else if (p->listener >= 0)
            c = accept(p->listener, NULL, NULL);
        if (c >= 0 && p->client >= 0) {
            close(c);                    /* the line is taken */
        } else if (c >= 0) {
            fcntl(c, F_SETFL, O_NONBLOCK);
            p->client = c;
            LOGI("lines", "line %d: client connected", n + 1);
        }
        if (p->client < 0)
            continue;
        flush(n);
        if (p->client >= 0 && !p->eof && !p->in_len) {
            ssize_t r = recv(p->client, p->in, sizeof p->in, 0);
            p->in_pos = 0;
            if (r > 0)
                p->in_len = p->dial ? telnet_filter(p, p->in, (size_t)r) : (size_t)r;
            else if (r == 0 || !would_block())
                p->eof = true;
        }
        if (p->eof && !p->in_len)
            client_close(n);
    }
}

bool lines_connected(int n) { return opened && port[n].client >= 0; }

int lines_getc(int n)
{
    line_port *p = &port[n];
    if (!p->in_len)
        return -1;
    p->in_len--;
    return p->in[p->in_pos++];
}

void lines_putc(int n, uint8_t c)
{
    line_port *p = &port[n];
    if (!lines_connected(n) || p->out_len + 2 > OUT_SIZE)
        return;
    p->out[p->out_len++] = c;
    if (p->dial && c == 255)
        p->out[p->out_len++] = c;        /* telnet escape */
}

void lines_hangup(int n)
{
    if (!lines_connected(n))
        return;
    flush(n);                            /* the last output, e.g. a goodbye */
    client_close(n);
}

void lines_close(void)
{
    if (!opened)
        return;
    for (int n = 0; n < LINES_COUNT; n++) {
        flush(n);
        client_close(n);
        if (port[n].listener >= 0)
            close(port[n].listener);
        port[n].listener = -1;
        if (port[n].pending >= 0)
            close(port[n].pending);
        port[n].pending = -1;
    }
    opened = false;
}
