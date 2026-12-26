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
/* --mac: program the cookie's Ethernet address (bytes 2-7) before boot,
 * so two 4000s on one link differ; the rest of the cookie stays fixed. */
void c4000_cookie_set_mac(const uint8_t mac[6]);
void c4000_sysctl_info(FILE *fp);

/* LANCE DMA: the 4000's Ethernet DMAs frames through the shared-memory
 * window, so bus.c routes DMA reads/writes here on the c4000. A write stores
 * correct parity; a read does not check it (the LANCE never does). */
uint8_t c4000_shmem_dma_read8(uint32_t off);
void    c4000_shmem_dma_write8(uint32_t off, uint8_t v);

/* Main-memory parity: the bus calls these on RAM accesses. The
 * PARITY_GEN bit is inverted against the AGS one: 0 selects even parity. */
bool c4000_sysctl_evenpar(void);
bool c4000_sysctl_parity_error(uint32_t lanes);  /* latch lanes; fault? */

/* Overtemperature: CONTROL bit 25 is active-low hardware status
 * (1 = normal). The CPU cannot write it; these are for the operator
 * interfaces (the monitor's env command and --env-tcp). */
void c4000_set_overtemp(bool hot);
bool c4000_get_overtemp(void);

#endif