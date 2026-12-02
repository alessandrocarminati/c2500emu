/* 32 KB battery-backed configuration NVRAM at 0x02000000. */
#ifndef C2500_NVRAM_H
#define C2500_NVRAM_H

#include "../bus.h"

#define NVRAM_SIZE KB(32)

void nvram_init(void);
int  nvram_load(const char *path);   /* 0 on success */
int  nvram_save(const char *path);
bool nvram_dirty(void);
const io_region *nvram_region(void);

#endif
