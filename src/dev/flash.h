/*
 * System flash at 0x03000000: one bank of four 8-bit Intel flash chips,
 * one per byte lane of the 32-bit bus.
 */
#ifndef C2500_FLASH_H
#define C2500_FLASH_H

#include <stdio.h>
#include "../bus.h"

/* size_mb: 4 (4 x 28F008SA) or 8 (4 x 28F016SA). Returns 0 on success. */
int  flash_init(uint32_t size_mb);
int  flash_load(const char *path);          /* image at the start of the bank */
int  flash_save(const char *path);          /* whole bank */
bool flash_dirty(void);
void flash_reset(void);                     /* all chips back to read-array */
void flash_free(void);

uint32_t flash_read(uint32_t off, int size);          /* off from FLASH_BASE */
void     flash_write(uint32_t off, int size, uint32_t val);
uint8_t  flash_peek8(uint32_t off);
void     flash_info(FILE *fp);

#endif
