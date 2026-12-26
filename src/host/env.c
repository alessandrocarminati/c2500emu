/*
 * Cisco 4000 environmental control port: a single-client, non-blocking TCP
 * line protocol on 127.0.0.1. Modelled on auxline.c, but line-oriented
 * and polled from the machine loop instead of carried by a device.
 *
 * Commands: "temp" reports the emulated overtemperature status; "temp normal"
 * and "temp hot" set it (CONTROL bit 25, active-low: 1 = normal).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "env.h"
#include "../common.h"
#include "../dev/c4000_sysctl.h"

#define ENV_IN_BUF 1024

static int    listen_fd = -1, client_fd = -1;
static char   in_buf[ENV_IN_BUF];
static size_t in_len;            /* bytes received but not yet split into lines */

static void in_reset(void) { in_len = 0; }

static void env_send(const char *s)
{
    if (client_fd < 0)
        return;
    ssize_t w = send(client_fd, s, strlen(s), MSG_NOSIGNAL);
    (void)w;                     /* would block: dropped, no retry */
}

/* One complete input line, without its newline. Trailing CR/LF/space are
 * stripped so "temp\r\n" (telnet-style) matches "temp". */
static void env_line(char *line)
{
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' ||
                     line[n - 1] == ' '  || line[n - 1] == '\t'))
        line[--n] = '\0';
    if (n == 0)
        return;                 /* blank line: no reply */

    char *arg = strchr(line, ' ');
    if (arg)
        *arg++ = '\0';

    if (strcmp(line, "temp") == 0) {
        if (arg) {
            if (!strcmp(arg, "normal"))
                c4000_set_overtemp(false);
            else if (!strcmp(arg, "hot"))
                c4000_set_overtemp(true);
            else {
                env_send("usage: temp [normal | hot]\r\n");
                return;
            }
        }
        char resp[64];
        snprintf(resp, sizeof resp, "temperature: %s\r\n",
                 c4000_get_overtemp() ? "hot" : "normal");
        env_send(resp);
    } else {
        env_send("usage: temp [normal | hot]\r\n");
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
    env_send("c2500emu env port: temp [normal | hot]\r\n");
    LOGI("env", "env client connected");
}

static void client_close(void)
{
    if (client_fd < 0)
        return;
    close(client_fd);
    client_fd = -1;
    in_reset();
    LOGI("env", "env client disconnected");
}

int env_open(const char *spec)
{
    if (!spec || strncmp(spec, "tcp:", 4) != 0) {
        LOGE("env", "--env-tcp expects tcp:PORT, got '%s'", spec ? spec : "(none)");
        return -1;
    }
    const char *digits = spec + 4;
    char *end;
    errno = 0;
    long port = strtol(digits, &end, 10);
    if (*digits == '\0' || *end != '\0' || errno != 0 || port < 0 || port > 65535) {
        LOGE("env", "--env-tcp expects tcp:PORT, got '%s'", spec);
        return -1;
    }
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int one = 1;
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        LOGE("env", "cannot create socket: %s", strerror(errno));
        return -1;
    }
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(listen_fd, (struct sockaddr *)&a, sizeof a) < 0 ||
        listen(listen_fd, 1) < 0) {
        LOGE("env", "cannot listen on 127.0.0.1:%ld: %s", port, strerror(errno));
        close(listen_fd);
        listen_fd = -1;
        return -1;
    }
    if (port == 0) {             /* the kernel picked it: report the port */
        struct sockaddr_in got;
        socklen_t gotlen = sizeof got;
        if (getsockname(listen_fd, (struct sockaddr *)&got, &gotlen) == 0)
            LOGI("env", "env listening on 127.0.0.1:%d", ntohs(got.sin_port));
        else
            LOGI("env", "env listening on 127.0.0.1 (kernel-assigned port)");
    } else {
        LOGI("env", "env listening on 127.0.0.1:%ld", port);
    }
    fcntl(listen_fd, F_SETFL, O_NONBLOCK);
    return 0;
}

void env_poll(void)
{
    if (listen_fd < 0)
        return;
    struct pollfd p = { .fd = listen_fd, .events = POLLIN };
    if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN))
        client_accept();         /* accepts, or closes a further one */
    if (client_fd < 0)
        return;

    if (in_len < sizeof in_buf) {
        char tmp[256];
        ssize_t n = recv(client_fd, tmp, sizeof tmp, 0);
        if (n == 0) {            /* end of file closes the client */
            client_close();
            return;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                client_close();  /* a real error drops the client */
        } else {
            for (ssize_t i = 0; i < n && in_len < sizeof in_buf - 1; i++)
                in_buf[in_len++] = tmp[i];
            in_buf[in_len] = '\0';
        }
    }

    /* Process every complete line; keep any partial trailing line for next
     * time. Each line is NUL-terminated in place before env_line() sees it. */
    size_t start = 0;
    for (size_t i = 0; i < in_len; i++) {
        if (in_buf[i] == '\n') {
            in_buf[i] = '\0';
            env_line(in_buf + start);
            start = i + 1;
        }
    }
    if (start > 0) {
        memmove(in_buf, in_buf + start, in_len - start);
        in_len -= start;
    }
}

void env_close(void)
{
    client_close();
    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
}