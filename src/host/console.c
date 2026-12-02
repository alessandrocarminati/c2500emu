/* Host console on stdin/stdout, see console.h. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "console.h"

#define ESCAPE_CHAR 0x1d   /* Ctrl-] */
#define IN_BUF 4096

static struct termios saved_tio;
static bool raw;
static bool stdin_eof;
static bool escape_pending;

static uint8_t in_buf[IN_BUF];
static size_t  in_head, in_tail;   /* ring buffer */

static uint8_t out_buf[4096];
static size_t  out_len;

static char  *watch;
static size_t watch_len, watch_pos;
static bool   watch_hit;

static void restore_tty(void)
{
    if (raw) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        raw = false;
    }
}

void console_init(void)
{
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
        struct termios t = saved_tio;
        cfmakeraw(&t);
        t.c_oflag |= OPOST | ONLCR;   /* keep our own diagnostics readable */
        if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0) {
            raw = true;
            atexit(restore_tty);
        }
    }
}

void console_shutdown(void)
{
    console_flush();
    restore_tty();
    free(watch);
    watch = NULL;
}

bool console_is_raw(void) { return raw; }

void console_flush(void)
{
    size_t off = 0;
    while (off < out_len) {
        ssize_t n = write(STDOUT_FILENO, out_buf + off, out_len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        off += (size_t)n;
    }
    out_len = 0;
}

static void watch_feed(uint8_t c)
{
    if (!watch || watch_hit)
        return;
    /* naive matcher with restart; fine for short banner strings */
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
    /* in raw mode the guest's own CR LF is passed through untouched */
    if (out_len == sizeof out_buf)
        console_flush();
    out_buf[out_len++] = c;
    if (c == '\n')
        console_flush();
}

int console_getc(void)
{
    if (in_head == in_tail)
        return -1;
    uint8_t c = in_buf[in_tail];
    in_tail = (in_tail + 1) % IN_BUF;
    return c;
}

static void in_push(uint8_t c)
{
    size_t next = (in_head + 1) % IN_BUF;
    if (next != in_tail) {
        in_buf[in_head] = c;
        in_head = next;
    }
}

enum console_event console_poll(void)
{
    enum console_event ev = CONS_NONE;
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    uint8_t buf[256];

    console_flush();
    if (stdin_eof)
        return CONS_NONE;
    /* keep room in the ring so a paste is never dropped */
    size_t used = (in_head + IN_BUF - in_tail) % IN_BUF;
    if (used > IN_BUF - sizeof buf - 1)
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
            case ESCAPE_CHAR:   in_push(c); break;
            default: break;
            }
            continue;
        }
        if (raw && c == ESCAPE_CHAR) {
            escape_pending = true;
            continue;
        }
        in_push(c);
    }
    return ev;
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
