/*
 * Host side of the 2511's 16 async lines: raw byte streams over TCP.
 *
 * --lines tcp:BASE listens on 127.0.0.1, port BASE+N for line N (1-16), so
 * BASE 2000 gives the numbers IOS uses for reverse telnet. One client per
 * line, bytes pass unchanged (no telnet negotiation), sockets never block.
 *
 * --line N=HOST:PORT instead connects line N to a telnet port, for example the
 * --telnet console of another emulator, and tries again every 2 s. Telnet
 * negotiation from that side is dropped, not answered.
 */
#ifndef C2500_LINES_H
#define C2500_LINES_H

#include <stdbool.h>
#include <stdint.h>

#define LINES_COUNT 16

int  lines_open(const char *spec);        /* "tcp:BASE"; 0, or -1 with a message */
int  lines_connect(const char *spec);     /* "N=HOST:PORT"; after lines_open() */
void lines_poll(void);                    /* accept, receive and send, all lines */
bool lines_connected(int n);              /* n = 0-15 */
int  lines_getc(int n);                   /* -1 = no input */
void lines_putc(int n, uint8_t c);        /* dropped without a client */
void lines_hangup(int n);                 /* DTR dropped: disconnect the client */
void lines_close(void);

#endif
