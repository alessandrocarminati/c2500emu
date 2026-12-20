/* SCN68562 DUSCC: AGS console UART at 0x02120100 (channel A = console). */
#ifndef C2500_SCC_H
#define C2500_SCC_H

#include <stdio.h>
#include "../bus.h"

void scc_init(void);
void scc_reset(void);
/* Move host console input into the channel A RX FIFO (call once per slice). */
void scc_advance(uint64_t cycles);
/* Host BREAK: deliver a received break to the guest. */
void scc_send_break(void);
const io_region *scc_region(void);
void scc_info(FILE *fp);

#endif