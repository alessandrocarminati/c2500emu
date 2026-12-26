/*
 * Cisco 2500 physical address space (see docs/hardware.md).
 *
 *   0x00000000-0x00FFFFFF  DRAM, aliased modulo the installed size; accesses
 *                          at or above the size programmed in system control
 *                          register 1 bus-error
 *   0x01000000-0x01FFFFFF  boot ROM (writes bus-error)
 *   0x02000000-0x02007FFF  NVRAM (32 KB)
 *   0x02008000-0x0200FFFF  bus error
 *   0x02010000-0x023FFFFF  on-board I/O (registered regions), rest reads 0
 *   0x02400000-0x02FFFFFF  bus error
 *   0x03000000-0x03FFFFFF  system flash (dev/flash.c)
 *   0x04000000-0x04FFFFFF  2 MB on-board I/O memory (aliased) when 16 MB of
 *                          DRAM is installed, otherwise bus error
 *   0x05000000-0xFFFFFFFF  empty, reads 0, writes ignored
 *
 * Cisco AGS / CSC physical address space (--platform ags):
 *
 *   0x00000000-…           DRAM, up to the installed size; bus error above
 *                          it (the ROM sizes memory; no aliasing, no window
 *                          switch register)
 *   0x01000000-0x01FFFFFF  EPROM space: ROM0 monitor at 0x01000000 (size code
 *                          byte at 0x0100000f), PROM1 system-image banks at
 *                          0x01080000/0x01100000/0x01200000/0x01400000 by
 *                          EPROM size; --ags-image maps an image at the
 *                          variant's bank (0x01080000 CSC1/CSC2, 0x01400000
 *                          CSC3/CSC4), reads 0 when no image is fitted;
 *                          writes bus-error
 *   0x02000000-0x020FFFFF  Multibus memory window: bus error, no cards fitted
 *                          (the NVRAM card at 0x020B0000 is --card nvram@0)
 *   0x02100000-0x0210FFFF  Multibus I/O window: bus error, no cards; the CSC-E
 *                          slots are --card csc-e@0..4
 *   0x02110000-0x0212FFFF  on-board I/O: control/status/Multibus base
 *                          registers (dev/ags_sysctl.c), 8254 + TCONTROL
 *                          (dev/timer.c), SCC console (dev/scc.c); unclaimed
 *                          reads 0, writes ignored
 *   0x02130000-0x04FFFFFF  bus error: no flash, no separate I/O memory
 *   0x05000000-0xFFFFFFFF  empty, reads 0, writes ignored
 */
#ifndef C2500_BUS_H
#define C2500_BUS_H

#include "common.h"

#define ROM_BASE     0x01000000u
#define NVRAM_BASE   0x02000000u
#define FLASH_BASE   0x03000000u
#define FLASH_WINDOW MB(16)
#define PROM1_BASE   0x01080000u   /* AGS PROM1 bank, CSC1/CSC2 */
#define PROM1_8MB    0x01400000u   /* AGS PROM1 bank, CSC3/CSC4 */

/* I/O handlers. Offsets are relative to the region base. A region may leave
 * the 8- or 16-bit handlers NULL; the bus then composes the access from the
 * other width (big-endian). 32-bit accesses are always two 16-bit accesses. */
typedef struct io_region {
    const char *name;
    uint32_t    base;
    uint32_t    size;
    void       *opaque;
    uint8_t   (*read8)(void *opaque, uint32_t off);
    void      (*write8)(void *opaque, uint32_t off, uint8_t val);
    uint16_t  (*read16)(void *opaque, uint32_t off);
    void      (*write16)(void *opaque, uint32_t off, uint16_t val);
    const uint8_t *peek_mem;   /* optional backing store for bus_peek8() */
    bool        absent;        /* nothing fitted: accesses bus-error, so
                                  IOS probe reads see no device */
} io_region;

/* Result of a bus access that hit an invalid address. */
typedef struct bus_fault {
    bool     faulted;
    uint32_t addr;
} bus_fault;

void bus_set_platform(enum emu_platform p);   /* default c2500; call before bus_init */
void bus_init(uint32_t ram_size, uint32_t iomem_size);   /* iomem_size 0 = none */
void bus_free(void);

uint8_t *bus_ram(void);
uint32_t bus_ram_size(void);
void     bus_set_ram_limit(uint32_t limit);   /* from system control reg 1 */
void     bus_set_rom(uint8_t *data, uint32_t size);
void     bus_set_ags_image(uint8_t *data, uint32_t size, uint32_t base);   /* PROM1 */
void     bus_set_c4000_image(uint8_t *data, uint32_t size, uint32_t base); /* EPROM block */

void bus_add_io(const io_region *r);

/* Musashi's reset reads the vectors from address 0/4 through the bus; the
 * real machine fetches them from the boot EPROM, not from parity-checked
 * RAM, and after a warm reset that RAM holds the previous boot's vector
 * table with the opposite parity bits -- checking them would latch PERR
 * lanes before the monitor's reset check. cpu_reset() raises this around
 * the reset fetch so the c4000 parity model stays out of the way. */
void bus_set_parity_bypass(bool on);

/* Guest accesses (may have side effects on devices). size = 1, 2 or 4. */
uint32_t bus_read(uint32_t addr, int size, bus_fault *f);
void     bus_write(uint32_t addr, int size, uint32_t val, bus_fault *f);

/* LANCE DMA: 24-bit addresses into I/O memory. When I/O memory is carved
 * out of main memory they are plain DRAM addresses; with the separate 2 MB
 * I/O memory (16 MB boards) they land in it (IOS then writes 0x04 into CSR2's
 * upper byte, which the chip ignores). */
uint8_t  bus_dma_read8(uint32_t addr);
void     bus_dma_write8(uint32_t addr, uint8_t v);
uint16_t bus_dma_read16(uint32_t addr);
void     bus_dma_write16(uint32_t addr, uint16_t v);

/* Side-effect free read for the disassembler and debugger: memory-backed
 * regions only, I/O reads as 0xFF. */
uint8_t  bus_peek8(uint32_t addr);

#endif
