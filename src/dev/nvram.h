/* Configuration EEPROM at 0x02000000. The 2500 fits a Xicor X28C256
 * (32 KB); the Cisco 4000 fits a 128 KB chip (its boot ROM sizes the
 * region by bus error and mis-reports a 32 KB part as "33K", then faults
 * writing the configuration past 0x8000). NVRAM_SIZE is the 2500/AGS part
 * and the default; NVRAM_SIZE_MAX is the array bound and the 4000's size. */
#ifndef C2500_NVRAM_H
#define C2500_NVRAM_H

#include <stdio.h>
#include "../bus.h"

#define NVRAM_SIZE     KB(32)    /* 2500/AGS X28C256; also the default */
#define NVRAM_SIZE_MAX KB(128)   /* array bound; the 4000's chip */

/* clock: current CPU cycle, for the chip's write timing */
void nvram_init(uint64_t (*clock)(void), uint32_t cpu_hz);
/* The 4000's configuration NVRAM: writes take effect immediately (its driver
 * stores configuration bytes and reads them back without polling for write
 * completion; the 2500's driver does poll), and the chip is 128 KB rather than
 * the 2500/AGS 32 KB. Only the 4000 calls this. */
void nvram_set_immediate(void);
/* Back the chip with FILE (created erased if missing). Completed write
 * cycles go to the file at once unless readonly. 0 on success. */
int  nvram_open(const char *path, bool readonly);
void nvram_step(void);    /* finish write cycles that have timed out */
void nvram_close(void);
bool nvram_busy(void);      /* a page load or write cycle is in progress */   /* complete a pending cycle and close the file */
const io_region *nvram_region(void);
void nvram_info(FILE *fp);
/* Virtual configuration register: magic 0x1315 at offset 0, value at 2.
 * Returns -1 when the magic is absent. */
int  nvram_confreg(void);
/* Program it directly (an EEPROM programmer, not a bus write). */
void nvram_set_confreg(uint16_t value);

#endif
