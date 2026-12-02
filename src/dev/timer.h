/* System timer / watchdog at 0x02120040. */
#ifndef C2500_TIMER_H
#define C2500_TIMER_H

#include "../bus.h"

void timer_init(uint32_t cycles_per_tick, bool watchdog_reset);
void timer_reset(void);
/* Advance by elapsed CPU cycles. Returns true if the watchdog expired and
 * a board reset was requested. */
bool timer_advance(uint64_t cycles);
const io_region *timer_region(void);

#endif
