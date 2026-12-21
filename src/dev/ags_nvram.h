/* AGS Multibus NVRAM card: 64 KB of non-volatile RAM at the NVRAM base
 * 0x020B0000, Multibus memory window offset 0xB0000. See the .c for the
 * model. */
#ifndef C2500_AGS_NVRAM_H
#define C2500_AGS_NVRAM_H

#include <stdio.h>
#include "../bus.h"

#define AGS_NVRAM_BASE 0x020B0000u   /* the NVRAM base */
#define AGS_NVRAM_SIZE 0x10000u      /* 64 KB */

void ags_nvram_init(void);
/* Back the card with FILE (created erased if missing). 0 on success. */
int  ags_nvram_open(const char *path, bool readonly);
void ags_nvram_close(void);
const io_region *ags_nvram_region(void);
void ags_nvram_info(FILE *fp);

#endif