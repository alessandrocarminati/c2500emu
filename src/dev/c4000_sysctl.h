/* Cisco 4000 system control register (0x02110000), shared-memory/status
 * register (0x02110100) and the shared-memory window (0x06000000).
 * See the .c for the register model. */
#ifndef C2500_C4000_SYSCTL_H
#define C2500_C4000_SYSCTL_H

#include <stdio.h>
#include "../bus.h"

void c4000_sysctl_reset(void);
const io_region *c4000_ctl_region(void);      /* 0x02110000, 32-bit RW */
const io_region *c4000_status_region(void);   /* 0x02110100, 32-bit RW */
const io_region *c4000_shmem_region(void);    /* 0x06000000, 1 MB window */
const io_region *c4000_cookie_region(void);   /* 0x02110040, read-only */
void c4000_sysctl_info(FILE *fp);

/* Main-memory parity: the bus calls these on RAM accesses. The
 * PARITY_GEN bit is inverted against the AGS one: 0 selects even parity. */
bool c4000_sysctl_evenpar(void);
bool c4000_sysctl_parity_error(uint32_t lanes);  /* latch lanes; fault? */

#endif