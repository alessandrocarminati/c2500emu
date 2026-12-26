/*
 * Interrupt routing to the 68030 IPL lines. All interrupts are autovectored
 * (vector 24 + level).
 *
 * Two kinds of sources:
 *  - level sources (intc_set_line): asserted until the device deasserts them,
 *    e.g. the DUART while (ISR & IMR) != 0;
 *  - pulse sources (intc_pulse): latched until the CPU acknowledges that
 *    level. This is how the original emulator delivered every interrupt.
 *
 * Unlike the original single "pending" slot, every level is tracked
 * separately, so a new request no longer overwrites an older one.
 */
#ifndef C2500_INTC_H
#define C2500_INTC_H

#include <stdio.h>
#include "common.h"

/* Levels used on the 2500 (from the original emulator) */
#define IRQ_LEVEL_TIMER   7   /* system timer, NMI */
#define IRQ_LEVEL_DUART   5
#define IRQ_LEVEL_SCC     5   /* AGS console SCC (S68562), LEVEL_CONSOLE; shares
                                 IPL 5 with the 2500 DUART - platform-exclusive */
#define IRQ_LEVEL_LANCE   4   /* network interfaces (LANCE, HD64570) */
#define IRQ_LEVEL_SERIAL_MODEM 3   /* serial modem-control change */
/* The 4000's EIM Ethernet: the NIM interrupt level is 3 there,
 * not the 2500's 4. It shares the number with the 2500 modem level, but the EIM LANCE units (2-5) only exist
 * on the 4000, and the level takes a device vector, not the IPL
 * autovector -- see the EIM card's vector provider. */
#define IRQ_LEVEL_EIM     3

/* Level-source identifiers (bit positions) */
enum irq_source { IRQ_SRC_DUART = 0, IRQ_SRC_LANCE0, IRQ_SRC_LANCE1, IRQ_SRC_SERIAL,
                  IRQ_SRC_MODEM, IRQ_SRC_SCC, IRQ_SRC_CSCE, IRQ_SRC_C4000_PERR,
                  /* 4000 LANCE units: appended, not inserted -- these are
                   * bit positions in the snapshotted lines[] mask, so the sources
                   * above must keep their values or old snapshots misread. */
                  IRQ_SRC_LANCE2, IRQ_SRC_LANCE3, IRQ_SRC_LANCE4, IRQ_SRC_LANCE5,
                  /* 2500 Token Ring: appended for the same reason. */
                  IRQ_SRC_TOKEN0, IRQ_SRC_TOKEN1,
                  /* 2500 BRI: appended for the same reason. */
                  IRQ_SRC_BRI,
                  /* 2511 async UARTs: appended for the same reason. */
                  IRQ_SRC_CD2430,
                  IRQ_SRC_COUNT };
/* IRQ_SRC_C4000_PERR: the 4000 shared-memory parity error, level 6,
 * which takes the normal autovector (30) -- no vector provider. */

void intc_reset(void);
void intc_set_line(int level, enum irq_source src, bool asserted);
void intc_pulse(int level);
void intc_clear(int level);     /* drop pending pulse requests for a level */
int  intc_level(void);          /* highest requested level, 0 = none */
void intc_info(FILE *fp);

/* Vectored (non-autovectored) interrupts. Most sources take the IPL autovector
 * (vector 24 + level); the AGS console SCC instead takes a device vector from
 * its Interrupt Vector Register (the UART IRQ vectors 1-8 = 0x40-0x47). A device that needs
 * this registers a provider for its level; c2500_int_ack calls it at ack time
 * and uses the returned vector. The provider returns 0 when it has nothing
 * pending, in which case the IPL autovector is used. */
typedef unsigned int (*intc_vector_fn)(void);
void intc_set_vector_provider(int level, intc_vector_fn fn);

#endif
