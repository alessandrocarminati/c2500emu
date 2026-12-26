/* Am7990 LANCE Ethernet controllers at 0x02130000 (Ethernet0) and
 * 0x02130040 (Ethernet1). */
#ifndef C2500_LANCE_H
#define C2500_LANCE_H

#include <stdio.h>
#include "../bus.h"
#include "../host/net.h"

void lance_init(void);
void lance_reset(void);
void lance_attach(int unit, netdev *n);   /* NULL = no cable */
void lance_irq_enable(int unit, bool on); /* interrupt line wired up */
/* Register address of a unit's RDP/RAP pair. Units 0/1 keep the 2500's
 * 0x02130000/0x02130040; the 4000's EIM card places units 2-5 inside
 * its slot space. Call before bus_add_io(lance_region(unit)): the bus copies
 * the region, so a later base change would not take effect. */
void lance_set_base(int unit, uint32_t addr);
void lance_reset_unit(int unit);         /* one unit back to its reset state */
bool lance_irq_active(int unit);         /* a pending enabled interrupt */
void lance_step(void);                    /* transmit ring poll, every slice */
void lance_poll_rx(void);                 /* host -> receive ring */
unsigned lance_irq_status(void);          /* see lance_irq_bit() */
unsigned lance_irq_bit(int unit);         /* status/reset bit of a unit */
void lance_reset_lines(uint16_t mask);    /* system control reg2 */
const io_region *lance_region(int unit);
void lance_info(FILE *fp);

#endif
