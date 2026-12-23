/*
 * AGS AUX port: a raw, single-client TCP byte stream on 127.0.0.1.
 *
 * Modelled on the telnet listener in console.c but without telnet
 * negotiation: bytes pass unchanged and the socket is non-blocking. The SCC
 * channel B carries the bytes and follows the client's carrier.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "auxline.h"
#include "../common.h"

#define AUX_IN_BUF 4096

static int  listen_fd = -1, client_fd = -1;
static uint8_t in_buf[AUX_IN_BUF];
static size_t in_head, in_tail;   /* ring buffer of client input */

static void in_reset(void) { in_head = in_tail = 0; }

static void in_push(uint8_t c)
{
    size_t next = (in_head + 1) % AUX_IN_BUF;
    if (next != in_tail) {
        in_buf[in_head] = c;
        in_head = next;
    }
}

/* Accept a waiting client. While one is connected a further one is closed at
 * once (single client), so the port never blocks. */
static void client_accept(void)
{
    int c = accept(listen_fd, NULL, NULL);
    if (c < 0)
        return;
    if (client_fd >= 0) {
        close(c);
        return;
    }
    fcntl(c, F_SETFL, O_NONBLOCK);
    client_fd = c;
    in_reset();
    LOGI("aux", "AUX client connected");
}

static void client_close(void)
{
    if (client_fd < 0)
        return;
    close(client_fd);
    client_fd = -1;
    in_reset();
    LOGI("aux", "AUX client disconnected");
}

int auxline_open(const char *spec)
{
    if (!spec || strncmp(spec, "tcp:", 4) != 0) {
        LOGE("aux", "--aux expects tcp:PORT, got '%s'", spec ? spec : "(none)");
        return -1;
    }
    const char *digits = spec + 4;
    char *end;
    errno = 0;
    long port = strtol(digits, &end, 10);
    if (*digits == '\0' || *end != '\0' || errno != 0 || port < 0 || port > 65535) {
        LOGE("aux", "--aux expects tcp:PORT, got '%s'", spec);
        return -1;
    }
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int one = 1;
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        LOGE("aux", "cannot create socket: %s", strerror(errno));
        return -1;
    }
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(listen_fd, (struct sockaddr *)&a, sizeof a) < 0 ||
        listen(listen_fd, 1) < 0) {
        LOGE("aux", "cannot listen on 127.0.0.1:%ld: %s", port, strerror(errno));
        close(listen_fd);
        listen_fd = -1;
        return -1;
    }
    if (port == 0) {              /* the kernel picked it: report the port */
        struct sockaddr_in got;
        socklen_t gotlen = sizeof got;
        if (getsockname(listen_fd, (struct sockaddr *)&got, &gotlen) == 0)
            LOGI("aux", "AUX listening on 127.0.0.1:%d", ntohs(got.sin_port));
        else
            LOGI("aux", "AUX listening on 127.0.0.1 (kernel-assigned port)");
    } else {
        LOGI("aux", "AUX listening on 127.0.0.1:%ld", port);
    }
    fcntl(listen_fd, F_SETFL, O_NONBLOCK);
    return 0;
}

bool auxline_enabled(void)
{
    return listen_fd >= 0;
}

bool auxline_connected(void)
{
    if (listen_fd < 0)
        return false;
    struct pollfd p = { .fd = listen_fd, .events = POLLIN };
    if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN))
        client_accept();          /* accepts, or closes a further one */
    return client_fd >= 0;
}

int auxline_getc(void)
{
    if (client_fd < 0)
        return -1;
    if (in_head == in_tail) {
        uint8_t buf[256];
        ssize_t n = recv(client_fd, buf, sizeof buf, 0);
        if (n == 0) {             /* end of file closes the client */
            client_close();
            return -1;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return -1;        /* no data yet */
            client_close();       /* a real error drops the client */
            return -1;
        }
        for (ssize_t i = 0; i < n; i++)
            in_push(buf[i]);
    }
    if (in_head == in_tail)
        return -1;
    uint8_t c = in_buf[in_tail];
    in_tail = (in_tail + 1) % AUX_IN_BUF;
    return c;
}

void auxline_putc(uint8_t c)
{
    if (client_fd < 0)
        return;                   /* no client: drop */
    ssize_t w = send(client_fd, &c, 1, MSG_NOSIGNAL);
    (void)w;                      /* would block: dropped, no retry */
}

void auxline_hangup(void)
{
    client_close();               /* disconnect the client, keep listening */
}

void auxline_close(void)
{
    client_close();
    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
}