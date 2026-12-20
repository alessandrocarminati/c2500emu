/* System timer / watchdog at 0x02120040 (2500 word registers) or the AGS
 * 8254 at 0x02120000 + TCONTROL at 0x02120040 (ags_timer_region). */
#ifndef C2500_TIMER_H
#define C2500_TIMER_H

#include <stdio.h>
#include "../bus.h"

/* now: returns the exact emulated time in CPU cycles */
void timer_init(uint32_t cycles_per_tick, bool watchdog_reset, uint64_t (*now)(void));
void timer_reset(void);
/* Bring the counters up to date (call once per slice). Returns true if the
 * watchdog expired and a board reset was requested. */
bool timer_advance(void);
/* Cycles until the next timer interrupt or watchdog expiry, UINT64_MAX if
 * none is due (idle skipping). */
uint64_t timer_cycles_to_event(void);
const io_region *timer_region(void);
const io_region *ags_timer_region(void);
void timer_info(FILE *fp);

#endif
