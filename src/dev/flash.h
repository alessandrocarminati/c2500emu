/*
 * System flash at 0x03000000: one or two SIMMs of four 8-bit Intel flash
 * chips, one per byte lane of the 32-bit bus.
 */
#ifndef C2500_FLASH_H
#define C2500_FLASH_H

#include <stdio.h>
#include "../bus.h"

/* size_mb: 4 (one SIMM, 4 x 28F008SA), 8 (one SIMM, 4 x 28F016SA) or 16
 * (two 8 MB SIMMs). Returns 0 on success. */
int  flash_init(uint32_t size_mb);
/* Load an image at the start of flash. A raw a.out image without a flash
 * file header gets one (as "copy tftp flash" would write it). */
int  flash_load(const char *path);
long flash_image_need(const char *path);    /* bytes it needs in flash, -1 error */
uint16_t flash_asic_bits(void);             /* SIMM bits of the Cancun ASIC reg */
uint32_t flash_size(void);                  /* installed bank size in bytes, 0 if none */
int  flash_save(const char *path);          /* whole bank */
bool flash_dirty(void);
void flash_reset(void);                     /* all chips back to read-array */
void flash_free(void);

uint32_t flash_read(uint32_t off, int size);          /* off from FLASH_BASE */
void     flash_write(uint32_t off, int size, uint32_t val);
uint8_t  flash_peek8(uint32_t off);
void     flash_info(FILE *fp);

#endif
