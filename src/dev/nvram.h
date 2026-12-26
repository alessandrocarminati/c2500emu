/* Configuration EEPROM (Xicor X28C256, 32 KB) at 0x02000000. */
#ifndef C2500_NVRAM_H
#define C2500_NVRAM_H

#include <stdio.h>
#include "../bus.h"

#define NVRAM_SIZE KB(32)

/* clock: current CPU cycle, for the chip's write timing */
void nvram_init(uint64_t (*clock)(void), uint32_t cpu_hz);
/* Make writes take effect immediately (no X28C256 write-cycle simulation).
 * The 4000's NVRAM driver does not poll for write completion; the 2500 does. */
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
