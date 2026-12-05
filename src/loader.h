/* Loading of ROM and flash images. */
#ifndef C2500_LOADER_H
#define C2500_LOADER_H

#include "common.h"

/* Read a whole file. Returns a malloc'd buffer or NULL. */
uint8_t *load_file(const char *path, uint32_t *size, uint32_t max_size);

/*
 * Boot ROM images may be stored scrambled (XOR with a key starting at 0xA7
 * and increasing by 0x77 per byte, see legacy/cisco_2500.pas: xbuf).
 * mode: -1 detect from the reset vectors, 0 plain, 1 scrambled.
 * Returns 0 on success.
 */
int rom_prepare(uint8_t *rom, uint32_t size, int mode, const char *path);

#endif
