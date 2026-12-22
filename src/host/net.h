/*
 * Host network backends for the emulated Ethernet ports.
 *
 *   none                      no cable: transmits fail with loss of carrier
 *   tap:NAME                  Linux TAP interface (must exist and be usable
 *                             by this user, e.g. "ip tuntap add dev NAME mode
 *                             tap user $USER")
 *   udp:LPORT:HOST:RPORT      one Ethernet frame per UDP datagram, sent to
 *                             HOST:RPORT and received on local port LPORT;
 *                             two emulators pointed at each other share a
 *                             segment
 */
#ifndef C2500_NET_H
#define C2500_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct netdev netdev;

netdev *net_open(const char *spec);   /* NULL on error (logged) */
void    net_close(netdev *n);
bool    net_connected(const netdev *n);            /* false for "none" */
void    net_send(netdev *n, const uint8_t *frame, size_t len);
/* Non-blocking: returns a complete frame's length, or -1 when nothing is
 * waiting or an oversized UDP datagram was discarded. */
ssize_t net_recv(netdev *n, uint8_t *buf, size_t max);
const char *net_describe(const netdev *n);

#endif
