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
void c4000_sysctl_info(FILE *fp);

#endif