/*
 * Host side of the AGS AUX port: a raw byte stream over TCP.
 *
 * --aux tcp:PORT listens on 127.0.0.1:PORT and serves one client at a time.
 * Bytes pass unchanged -- there is no telnet negotiation as on the console --
 * and every socket is non-blocking. This is only the listener: connecting it
 * to the SCC channel is not done yet, so on its own nothing reads or writes
 * it yet.
 */
#ifndef C2500_AUXLINE_H
#define C2500_AUXLINE_H

#include <stdbool.h>
#include <stdint.h>

/* Open the listener for "tcp:PORT" on 127.0.0.1. PORT 0 lets the kernel pick
 * the port (and it is logged). Returns 0 on success, -1 (with a message) on a
 * bad spec or a port that cannot be bound, so the start-up stops. */
int  auxline_open(const char *spec);

/* Accept a waiting client and return whether one is connected. While a client
 * is connected, a further one is closed at once. */
bool auxline_connected(void);

/* Next input byte from the client, -1 when there is none. End of file closes
 * the client. */
int  auxline_getc(void);

/* One output byte to the client; dropped when there is no client or the socket
 * would block. */
void auxline_putc(uint8_t c);

/* Disconnect the current client but keep listening for the next one. */
void auxline_hangup(void);

/* Close the listener and any client. Safe when never opened. */
void auxline_close(void);

#endif