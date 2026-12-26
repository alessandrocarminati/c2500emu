/* MC68302 communications controller + TP3420 S/T transceiver: BRI0 of the
 * 2503/2504. Registers at 0x02101000, base address register at 0x021000F2. */
#ifndef C2500_MC68302_H
#define C2500_MC68302_H
#include <stdio.h>
#include "../bus.h"
#include "../host/net.h"

void mc68302_init(void);
void mc68302_attach(netdev *n);              /* "none": no line, never activates */
void mc68302_reset(void);                    /* system control reg2 bit 3 */
void mc68302_advance(uint64_t cpu_cycles);   /* timers and transmit, every slice */
void mc68302_poll_rx(void);                  /* host -> receive rings */
unsigned mc68302_irq_status(void);           /* bit for system control reg3 */
const io_region *mc68302_region(void);
const io_region *mc68302_bar_region(void);
void mc68302_info(FILE *fp);
#endif
