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
#define IRQ_LEVEL_LANCE   4   /* network interfaces (LANCE, HD64570) */
#define IRQ_LEVEL_SERIAL_MODEM 3   /* serial modem-control change */

/* Level-source identifiers (bit positions) */
enum irq_source { IRQ_SRC_DUART = 0, IRQ_SRC_LANCE0, IRQ_SRC_LANCE1, IRQ_SRC_SERIAL,
                  IRQ_SRC_MODEM, IRQ_SRC_COUNT };

void intc_reset(void);
void intc_set_line(int level, enum irq_source src, bool asserted);
void intc_pulse(int level);
int  intc_level(void);          /* highest requested level, 0 = none */
void intc_info(FILE *fp);

#endif
