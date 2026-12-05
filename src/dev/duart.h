/* SCN2681 dual UART at 0x02120100: channel A = console, B = auxiliary. */
#ifndef C2500_DUART_H
#define C2500_DUART_H

#include <stdio.h>
#include "../bus.h"

void duart_init(uint32_t cpu_hz);
void duart_reset(void);
/* Advance time, move host input into the console FIFO, update the IRQ. */
void duart_advance(uint64_t cycles);
void duart_send_break(void);
/* The counter/timer is running with its interrupt enabled. */
bool duart_timed_event(void);   /* break condition on the console line */
const io_region *duart_region(void);
void duart_info(FILE *fp);

#endif
