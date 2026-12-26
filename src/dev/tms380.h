/* TMS380 Token Ring controllers (2500 boards with a Token Ring interface):
 * ring 0 at 0x02131000, ring 1 of a 2R2T board at 0x02133000. */
#ifndef C2500_TMS380_H
#define C2500_TMS380_H
#include <stdio.h>
#include "../bus.h"
#include "../host/net.h"

void tms380_init(void);
void tms380_attach(int unit, netdev *n);     /* "none": a ring with one station */
void tms380_reset_lines(uint16_t mask);      /* system control reg2 */
void tms380_reset(void);
void tms380_step(void);                      /* transmit slots, every slice */
void tms380_poll_rx(void);                   /* host -> receive slots */
unsigned tms380_irq_status(void);            /* bits for system control reg3 */
const io_region *tms380_region(int unit);
void tms380_info(FILE *fp);
#endif
