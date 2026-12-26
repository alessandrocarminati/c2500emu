/*
 * Host side of the Cisco 4000 environmental control port.
 *
 * --env-tcp tcp:PORT listens on 127.0.0.1:PORT and serves one client at a
 * time. It is a line protocol: "temp" reports the emulated overtemperature
 * status, "temp normal" / "temp hot" set it (CONTROL bit 25, active-low).
 * Modelled on auxline.c (single client, non-blocking) but line-oriented, and
 * polled from the machine loop rather than carried by a device.
 */
#ifndef C2500_ENV_H
#define C2500_ENV_H

/* Open the listener for "tcp:PORT" on 127.0.0.1. PORT 0 lets the kernel pick
 * the port (and it is logged). Returns 0 on success, -1 (with a message) on a
 * bad spec or a port that cannot be bound, so the start-up stops. */
int  env_open(const char *spec);

/* Accept a waiting client and process any complete input lines. Called from
 * the machine loop's poll block; a no-op when the listener was never opened. */
void env_poll(void);

/* Close the listener and any client. Safe when never opened. */
void env_close(void);

#endif