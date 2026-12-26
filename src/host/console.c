/* Host console: stdio or telnet backend, see console.h. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#include "console.h"
#include "../common.h"

#define ESCAPE_CHAR 0x1d   /* Ctrl-] */
#define IN_BUF 4096

/* telnet protocol bytes */
#define IAC  255
#define DONT 254
#define DO   253
#define WONT 252
#define WILL 251
#define SB   250
#define SE   240
#define BRK  243
#define OPT_ECHO 1
#define OPT_SGA  3

static struct termios saved_tio;
static bool raw, raw_wanted;
static bool stdin_guest = true;
static bool stdin_eof;
static bool escape_pending;

static int  listen_fd = -1, client_fd = -1;
static enum { T_DATA, T_IAC, T_OPT, T_SB, T_SB_IAC } tstate;
static bool last_cr;

static uint8_t in_buf[IN_BUF];
static size_t  in_head, in_tail;   /* ring buffer */

static uint8_t out_buf[4096];
static size_t  out_len;

static char  *watch;
static size_t watch_len, watch_pos;
static bool   watch_hit;

/* ---- common -------------------------------------------------------------- */

static void in_push(uint8_t c)
{
    size_t next = (in_head + 1) % IN_BUF;
    if (next != in_tail) {
        in_buf[in_head] = c;
        in_head = next;
    }
}

static size_t in_free(void)
{
    return IN_BUF - 1 - (in_head + IN_BUF - in_tail) % IN_BUF;
}

int console_getc(void)
{
    if (in_head == in_tail)
        return -1;
    uint8_t c = in_buf[in_tail];
    in_tail = (in_tail + 1) % IN_BUF;
    return c;
}

static void write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = fd == STDOUT_FILENO ? write(fd, p, n) : send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        p += w;
        n -= (size_t)w;
    }
}

void console_flush(void)
{
    if (!out_len)
        return;
    if (listen_fd < 0) {
        write_all(STDOUT_FILENO, out_buf, out_len);
    } else if (client_fd >= 0) {
        uint8_t tmp[sizeof out_buf * 2];
        size_t n = 0;
        for (size_t i = 0; i < out_len; i++) {
            tmp[n++] = out_buf[i];
            if (out_buf[i] == IAC)
                tmp[n++] = IAC;   /* escape 0xFF */
        }
        write_all(client_fd, tmp, n);
    }
    out_len = 0;
}

static void watch_feed(uint8_t c)
{
    if (!watch || watch_hit)
        return;
    for (;;) {
        if (c == (uint8_t)watch[watch_pos]) {
            if (++watch_pos == watch_len)
                watch_hit = true;
            return;
        }
        if (watch_pos == 0)
            return;
        /* fall back to the longest prefix that is also a suffix */
        size_t k = watch_pos - 1;
        while (k && memcmp(watch, watch + watch_pos - k, k) != 0)
            k--;
        watch_pos = k;
    }
}

void console_putc(uint8_t c)
{
    watch_feed(c);
    if (out_len == sizeof out_buf)
        console_flush();
    out_buf[out_len++] = c;
    if (c == '\n')
        console_flush();
}

void console_set_watch(const char *s)
{
    free(watch);
    watch = s && *s ? strdup(s) : NULL;
    watch_len = watch ? strlen(watch) : 0;
    watch_pos = 0;
    watch_hit = false;
}

bool console_watch_matched(void) { return watch_hit; }

/* One-shot: disarm the watch after it matched so the machine can be resumed
 * without stopping on the same string again. Frees the watch (console_shutdown
 * tolerates the NULL). */
void console_watch_consume(void)
{
    free(watch);
    watch = NULL;
    watch_len = 0;
    watch_pos = 0;
    watch_hit = false;
}

bool console_is_raw(void) { return raw; }

/* ---- stdio backend ------------------------------------------------------- */

static void restore_tty(void)
{
    if (raw) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        raw = false;
    }
}

static void stdio_init(void)
{
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
        struct termios t = saved_tio;
        cfmakeraw(&t);
        t.c_oflag |= OPOST | ONLCR;   /* keep our own diagnostics readable */
        if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0) {
            raw = raw_wanted = true;
            atexit(restore_tty);
        }
    }
}

static enum console_event stdio_poll(void)
{
    enum console_event ev = CONS_NONE;
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    uint8_t buf[256];

    if (stdin_eof || !stdin_guest || in_free() < sizeof buf)
        return CONS_NONE;
    if (poll(&p, 1, 0) <= 0 || !(p.revents & (POLLIN | POLLHUP)))
        return CONS_NONE;

    ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
    if (n <= 0) {
        if (n == 0 || errno != EINTR)
            stdin_eof = true;
        return CONS_NONE;
    }
    for (ssize_t i = 0; i < n; i++) {
        uint8_t c = buf[i];
        if (raw && escape_pending) {
            escape_pending = false;
            switch (c) {
            case 'q': case 'Q': ev = CONS_QUIT; break;
            case 'b': case 'B': ev = CONS_BREAK; break;
            case 'r': case 'R': ev = CONS_REGS; break;
            case 'd': case 'D': ev = CONS_MONITOR; break;
            case ESCAPE_CHAR:   in_push(c); break;
            default: break;
            }
            continue;
        }
        if (raw && c == ESCAPE_CHAR) {
            escape_pending = true;
            continue;
        }
        if (listen_fd < 0)
            in_push(c);   /* with telnet, terminal keys are not guest input */
    }
    return ev;
}

/* ---- telnet backend ------------------------------------------------------ */

static void client_accept(int fd)
{
    static const uint8_t hello[] = { IAC, WILL, OPT_ECHO, IAC, WILL, OPT_SGA, IAC, DO, OPT_SGA };
    struct sockaddr_in peer;
    socklen_t len = sizeof peer;
    int c = accept(fd, (struct sockaddr *)&peer, &len);
    if (c < 0)
        return;
    if (client_fd >= 0) {
        static const char busy[] = "console busy: another client is connected\r\n";
        write_all(c, (const uint8_t *)busy, sizeof busy - 1);
        close(c);
        return;
    }
    client_fd = c;
    tstate = T_DATA;
    last_cr = false;
    write_all(client_fd, hello, sizeof hello);
    LOGI("console", "telnet client connected from %s", inet_ntoa(peer.sin_addr));
}

static void client_close(void)
{
    close(client_fd);
    client_fd = -1;
    LOGI("console", "telnet client disconnected");
}

static enum console_event telnet_feed(const uint8_t *p, ssize_t n)
{
    enum console_event ev = CONS_NONE;
    for (ssize_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        switch (tstate) {
        case T_DATA:
            if (c == IAC) {
                tstate = T_IAC;
            } else if (last_cr && (c == 0 || c == '\n')) {
                last_cr = false;   /* CR NUL / CR LF -> CR */
            } else {
                last_cr = c == '\r';
                in_push(c);
            }
            break;
        case T_IAC:
            tstate = T_DATA;
            if (c == IAC)
                in_push(IAC);
            else if (c == BRK)
                ev = CONS_BREAK;
            else if (c >= WILL && c <= DONT)
                tstate = T_OPT;
            else if (c == SB)
                tstate = T_SB;
            break;
        case T_OPT:          /* option negotiation replies: ignored */
            tstate = T_DATA;
            break;
        case T_SB:
            if (c == IAC)
                tstate = T_SB_IAC;
            break;
        case T_SB_IAC:
            tstate = c == SE ? T_DATA : T_SB;
            break;
        }
    }
    return ev;
}

static int telnet_init(int port, bool wait)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int one = 1;

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0)
        return -1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(listen_fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(listen_fd, 1) < 0) {
        LOGE("console", "cannot listen on 127.0.0.1:%d: %s", port, strerror(errno));
        close(listen_fd);
        listen_fd = -1;
        return -1;
    }
    LOGI("console", "console on telnet 127.0.0.1 %d%s", port, wait ? ", waiting for a client" : "");
    if (wait)
        client_accept(listen_fd);   /* blocking */
    fcntl(listen_fd, F_SETFL, O_NONBLOCK);
    return 0;
}

static enum console_event telnet_poll(void)
{
    struct pollfd p[2] = { { .fd = listen_fd, .events = POLLIN },
                           { .fd = client_fd, .events = POLLIN } };
    uint8_t buf[256];

    if (poll(p, client_fd >= 0 ? 2 : 1, 0) <= 0)
        return CONS_NONE;
    if (p[0].revents & POLLIN)
        client_accept(listen_fd);
    if (client_fd < 0 || !(p[1].revents & (POLLIN | POLLHUP | POLLERR)) || in_free() < sizeof buf)
        return CONS_NONE;
    ssize_t n = recv(client_fd, buf, sizeof buf, 0);
    if (n <= 0) {
        if (n == 0 || errno != EINTR)
            client_close();
        return CONS_NONE;
    }
    return telnet_feed(buf, n);
}

/* ---- dispatch ------------------------------------------------------------ */

int console_init(int telnet_port, bool wait)
{
    if (telnet_port && telnet_init(telnet_port, wait) != 0)
        return -1;
    stdio_init();   /* also with telnet: the terminal takes the Ctrl-] keys */
    return 0;
}

enum console_event console_poll(void)
{
    console_flush();
    enum console_event ev = stdio_poll();
    if (ev == CONS_NONE && listen_fd >= 0)
        ev = telnet_poll();
    return ev;
}

void console_suspend(void)
{
    console_flush();
    restore_tty();
}

void console_resume(void)
{
    struct termios t;
    if (raw_wanted && !raw && tcgetattr(STDIN_FILENO, &t) == 0) {
        cfmakeraw(&t);
        t.c_oflag |= OPOST | ONLCR;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0)
            raw = true;
    }
}

void console_stdin_is_guest(bool on) { stdin_guest = on; }

void console_shutdown(void)
{
    console_flush();
    restore_tty();
    if (client_fd >= 0)
        close(client_fd);
    if (listen_fd >= 0)
        close(listen_fd);
    client_fd = listen_fd = -1;
    free(watch);
    watch = NULL;
}
