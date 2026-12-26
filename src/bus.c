/* Address decoder: the 2500 map (default) or the AGS map (--platform ags).
 * Layouts documented in bus.h. */
#include <stdlib.h>
#include <string.h>
#include "bus.h"
#include "dev/flash.h"
#include "dev/ags_sysctl.h"
#include "dev/ags_nvram.h"
#include "dev/c4000_sysctl.h"
#include "dev/c4000_eim.h"
#include "state.h"

#define MAX_IO 24   /* a full AGS cage: 14 cards + 4 on-board regions, room to spare */

static enum emu_platform platform = PLATFORM_C2500;
static uint8_t  *ram;
static uint32_t  ram_size, ram_mask, ram_limit;
static uint8_t  *exp_ram;        /* c4000 expansion RAM (-m 32): 16 MB at 0x05000000 */
static uint32_t  exp_mask;
static uint8_t  *iomem;
static uint32_t  iomem_mask;
static uint8_t  *rom;
static uint32_t  rom_size;
static uint8_t  *ags_image;       /* PROM1 system image (--ags-image) */
static uint32_t  ags_image_size;
static uint32_t  ags_image_base;  /* the variant's PROM1 bank it is mapped at */
static uint8_t  *c4000_image;     /* EPROM system-image block (--c4000-image) */
static uint32_t  c4000_image_size;
static uint32_t  c4000_image_base;
static uint8_t  *ram_par;         /* AGS/c4000 main-memory parity: 1 bit/byte */
static uint32_t  ram_par_size;    /* ram_par bytes = (ram_size + 7) / 8 */
static io_region io[MAX_IO];
static int       n_io;

void bus_set_platform(enum emu_platform p) { platform = p; }

void bus_init(uint32_t size, uint32_t iomem_size)
{
    /* The c4000's 32 MB option is two banks: 16 MB of main RAM at 0 plus a
     * 16 MB expansion bank at 0x05000000 (rev-2 hardware; the
     * monitor's sizing probe sees the expansion and reports 32 MB). Keep main
     * RAM a contiguous 16 MB window and back the expansion separately. */
    uint32_t main_size = (platform == PLATFORM_C4000 && size == MB(32))
                         ? MB(16) : size;
    ram = calloc(1, main_size);
    if (main_size != size)
        exp_ram = calloc(1, size - main_size);
    if (iomem_size) {
        iomem = calloc(1, iomem_size);
        iomem_mask = iomem_size - 1;
    }
    if (!ram || (iomem_size && !iomem) || (main_size != size && !exp_ram)) {
        LOGE("bus", "out of memory allocating %u bytes of RAM", size);
        exit(1);
    }
    ram_size  = main_size;
    ram_mask  = main_size - 1;
    ram_limit = MB(16);
    if (exp_ram)
        exp_mask = (size - main_size) - 1;
    if (platform == PLATFORM_AGS || platform == PLATFORM_C4000) {
        ram_par_size = (main_size + 7) / 8;
        ram_par = calloc(1, ram_par_size);
        if (!ram_par) {
            LOGE("bus", "out of memory allocating parity for %u bytes of RAM", size);
            exit(1);
        }
        /* RAM starts zeroed. The AGS control register resets to odd parity
         * (ags_sysctl_reset), so every parity bit is 1, the odd-parity bit
         * for a zero byte, and reads only ever happen in odd mode. The c4000
         * one resets to even (CONTROL 0): the bits stay 0 (calloc), the
         * even-parity bit for a zero byte. Musashi's reset reads the vectors
         * from address 0/4 -- page 0, which the monitor deliberately leaves
         * out of its parity initialisation -- before the first instruction,
         * and the reset check (error 3) requires the PERR lanes to be clear
         * by then, so the reset-time state must be consistent for the zeroed
         * vectors. The monitor's first main-memory accesses are all writes
         * (each write computes the parity for the current PARITY_GEN), so
         * the 0s stay consistent until then. A software reset leaves RAM and
         * the parity bits intact, as the hardware does, and --load-state
         * restores the array alongside RAM (bus_state). */
        if (platform == PLATFORM_AGS)
            memset(ram_par, 0xff, ram_par_size);
    }
}

void bus_free(void)
{
    free(ram);
    free(iomem);
    free(exp_ram);
    free(ram_par);
    ram = iomem = exp_ram = ram_par = NULL;
}

uint8_t *bus_ram(void)       { return ram; }
uint32_t bus_ram_size(void)  { return ram_size; }

void bus_set_ram_limit(uint32_t limit)
{
    if (limit != ram_limit)
        LOGD("bus", "RAM window set to %u KB", limit >> 10);
    ram_limit = limit;
}

void bus_set_rom(uint8_t *data, uint32_t size)   { rom = data;   rom_size = size; }
void bus_set_ags_image(uint8_t *data, uint32_t size, uint32_t base)
{
    ags_image = data;
    ags_image_size = size;
    ags_image_base = base;
}

void bus_set_c4000_image(uint8_t *data, uint32_t size, uint32_t base)
{
    c4000_image = data;
    c4000_image_size = size;
    c4000_image_base = base;
}

void bus_add_io(const io_region *r)
{
    if (n_io == MAX_IO) {
        LOGE("bus", "too many I/O regions");
        exit(1);
    }
    io[n_io++] = *r;
}

static io_region *find_io(uint32_t addr)
{
    for (int i = 0; i < n_io; i++)
        if (addr - io[i].base < io[i].size)
            return &io[i];
    return NULL;
}

/* ---- I/O width composition ----------------------------------------------- */

static uint8_t io_read8(io_region *r, uint32_t off)
{
    if (r->read8)
        return r->read8(r->opaque, off);
    if (r->read16) {
        uint16_t w = r->read16(r->opaque, off & ~1u);
        return (off & 1) ? (uint8_t)w : (uint8_t)(w >> 8);
    }
    return 0;
}

static uint16_t io_read16(io_region *r, uint32_t off)
{
    if (r->read16)
        return r->read16(r->opaque, off);
    if (r->read8) {
        uint16_t high = r->read8(r->opaque, off);
        return (uint16_t)(high << 8 | r->read8(r->opaque, off + 1));
    }
    return 0;
}

static void io_write8(io_region *r, uint32_t off, uint8_t v)
{
    if (r->write8)
        r->write8(r->opaque, off, v);
    else
        LOGD("bus", "byte write %02x to 16-bit-only %s+%x ignored", v, r->name, off);
}

static void io_write16(io_region *r, uint32_t off, uint16_t v)
{
    if (r->write16) {
        r->write16(r->opaque, off, v);
    } else if (r->write8) {
        r->write8(r->opaque, off, (uint8_t)(v >> 8));
        r->write8(r->opaque, off + 1, (uint8_t)v);
    }
}

/* ---- decode -------------------------------------------------------------- */

enum region_kind { R_RAM, R_ROM, R_FLASH, R_IO, R_IOMEM, R_EMPTY_RO, R_EXP, R_FAULT };

/* AGS / CSC map: EPROM space at 0x01000000 (ROM0 + PROM1 banks), Multibus
 * memory and I/O windows -- a bus error means "no card fitted", including the
 * NVRAM card at 0x020B0000 and the CSC-E slots, unless --card declares them
 * -- on-board registers at 0x02110000-0x0212FFFF. No flash, no separate
 * I/O memory. RAM does not alias: everything at or above the installed size
 * bus-errors, which is how the ROM sizes memory. */
static enum region_kind ags_classify(uint32_t a)
{
    if (a < 0x01000000u) return a < ram_limit ? R_RAM : R_FAULT;
    if (a < 0x02000000u) return R_ROM;
    if (a < AGS_NVRAM_BASE) return R_FAULT;                 /* Multibus, no card */
    if (a < AGS_NVRAM_BASE + AGS_NVRAM_SIZE)
        return find_io(a) ? R_IO : R_FAULT;                 /* NVRAM card, if fitted */
    if (a < 0x02110000u) return find_io(a) ? R_IO : R_FAULT; /* fitted cards only */
    if (a < 0x02130000u) return R_IO;
    if (a < 0x05000000u) return R_FAULT;
    return R_EMPTY_RO;
}

/* Cisco 4000 map: RAM below the window,
 * EPROM 0x01000000-0x01FFFFFF, NVRAM 0x02000000 (128 KB), on-board I/O
 * 0x02110000-0x0213FFFF (control/status, 8254 + TCONTROL, DUART console), and
 * the shared-memory window 0x06000000-0x06FFFFFF (1 MB, dev/c4000_sysctl.c).
 * Expansion RAM at 0x05000000 is fitted as a second 16 MB bank with --ram 32
 * (R_EXP); absent otherwise -- reads 0, writes discarded, no fault -- so the
 * 32 MB probe concludes "absent", not trap into the monitor.
 * System flash (0x03000000-) reuses the 2500's flash model (see below).
 * The NIM slots (0x08000000 + slot*0x100000) decode only a fitted card's
 * registers; an empty slot, and the gaps inside a fitted one, bus-error, which
 * is how the firmware's slot probe finds an absent card. */
static enum region_kind c4000_classify(uint32_t a)
{
    if (a < 0x01000000u) return a < ram_limit ? R_RAM : R_FAULT;
    if (a < 0x02000000u) return R_ROM;
    if (a < 0x02020000u) return R_IO;              /* NVRAM: 128 KB */
    if (a < 0x02110000u) return R_FAULT;
    if (a < 0x02140000u) return R_IO;              /* on-board I/O */
    if (a < 0x03000000u) return R_FAULT;
    /* System flash: the 2500's flash model, so IOS reads a valid chip
     * id. R_FLASH within the fitted size; R_FAULT past it, so the monitor's
     * sizing touch stops at the installed size instead of
     * concluding the whole 16 MB window is present. */
    if (a < 0x04000000u) return a - FLASH_BASE < flash_size() ? R_FLASH : R_FAULT;
    if (a < 0x05000000u) return R_FAULT;
    if (exp_ram && a < 0x06000000u) return R_EXP;  /* expansion RAM: fitted (-m 32) */
    if (a < 0x05200000u) return R_EMPTY_RO;        /* expansion RAM: absent */
    if (a < 0x06000000u) return R_FAULT;
    if (a < 0x07000000u) return R_IO;              /* shared-memory window */
    if (a >= C4000_SLOT_BASE &&
        a < C4000_SLOT_BASE + C4000_EIM_SLOTS * C4000_SLOT_SEP)
        return find_io(a) ? R_IO : R_FAULT;        /* NIM slots */
    return R_FAULT;
}

static enum region_kind classify(uint32_t a)
{
    if (platform == PLATFORM_AGS)
        return ags_classify(a);
    if (platform == PLATFORM_C4000)
        return c4000_classify(a);
    if (a < 0x01000000u) return a < ram_limit ? R_RAM : R_FAULT;
    if (a < 0x02000000u) return R_ROM;
    if (a < 0x02008000u) return R_IO;           /* NVRAM */
    if (a < 0x02010000u) return R_FAULT;
    if (a < 0x02400000u) return R_IO;
    if (a < 0x03000000u) return R_FAULT;
    if (a < 0x04000000u) return R_FLASH;
    if (a < 0x05000000u) return iomem ? R_IOMEM : R_FAULT;
    return R_EMPTY_RO;
}

/* ---- AGS main-memory parity ---------------------------------------------
 * One parity bit per RAM byte, generated on write and checked on read per
 * AGS_CTL_EVENPAR (odd by default). ram_par is
 * NULL on the 2500, which has no parity model; every hook below is gated on
 * the platform, so the 2500 path is byte-for-byte unchanged. */
static inline uint8_t par_read(uint32_t a)
{
    return (uint8_t)((ram_par[a >> 3] >> (a & 7)) & 1);
}

static inline void par_write(uint32_t a, uint8_t bit)
{
    if (bit)
        ram_par[a >> 3] |= (uint8_t)(1u << (a & 7));
    else
        ram_par[a >> 3] &= (uint8_t)~(1u << (a & 7));
}

/* The parity bit a byte must carry under the current mode: even parity makes
 * the byte's 1-count plus the bit even, odd parity makes it odd. */
static inline uint8_t par_expected(uint8_t b, bool even)
{
    uint8_t ones = (uint8_t)__builtin_parity(b);
    return even ? ones : (uint8_t)!ones;
}

/* Failing byte lanes (bit per lane, lane = address bits A1-A0) of a size-byte
 * RAM read at addr, or 0 when parity is consistent. */
static uint32_t ram_parity_check(uint32_t addr, int size)
{
    bool even = ags_sysctl_evenpar();
    uint32_t bad = 0;
    for (int i = 0; i < size; i++) {
        uint32_t a = addr + (uint32_t)i;
        if (par_read(a) != par_expected(ram[a & ram_mask], even))
            bad |= 1u << (a & 3);
    }
    return bad;
}

/* Musashi's reset reads the vectors from address 0/4; on the real machine
 * they come from the boot EPROM, not from parity-checked RAM, so cpu_reset()
 * raises this around the fetch. */
static bool parity_bypass;

void bus_set_parity_bypass(bool on) { parity_bypass = on; }

/* Failing byte lanes of the longword containing addr. The 4000
 * checks all four bytes of the longword on any read -- the monitor's read
 * subtests expect all four lanes (0x0f) even for a byte read -- so a narrow
 * access still reports every bad byte of its longword. Lane 0 is the
 * longword's first (most significant, big-endian) byte; CONTROL_PARITY0 is
 * the control register's bit 31. */
static uint32_t c4000_ram_parity_check(uint32_t addr)
{
    if (parity_bypass)
        return 0;
    bool even = c4000_sysctl_evenpar();
    uint32_t base = addr & ~3u;
    uint32_t bad = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t a = base + (uint32_t)i;
        if (par_read(a) != par_expected(ram[a & ram_mask], even))
            bad |= 1u << i;
    }
    return bad;
}

static uint8_t mem_read8(enum region_kind k, uint32_t a)
{
    switch (k) {
    case R_RAM:   return ram[a & ram_mask];
    case R_EXP:   return exp_ram[a & exp_mask];
    case R_ROM:
        if (ags_image && a >= ags_image_base && a - ags_image_base < ags_image_size)
            return ags_image[a - ags_image_base];
        if (c4000_image && a >= c4000_image_base &&
            a - c4000_image_base < c4000_image_size)
            return c4000_image[a - c4000_image_base];
        a -= ROM_BASE;
        return a < rom_size ? rom[a] : 0;
    case R_FLASH: return flash_peek8(a - FLASH_BASE);
    case R_IOMEM: return iomem[a & iomem_mask];
    default:      return 0;
    }
}

uint32_t bus_read(uint32_t addr, int size, bus_fault *f)
{
    enum region_kind k = classify(addr);

    /* fast path: aligned RAM access fully inside the window */
    if (k == R_RAM && addr + size <= ram_limit) {
        const uint8_t *p = &ram[addr & ram_mask];
        if ((addr & ram_mask) + size <= ram_size) {
            if (platform == PLATFORM_AGS) {
                uint32_t lanes = ram_parity_check(addr, size);
                if (lanes) {
                    ags_sysctl_parity_error(lanes);
                    f->faulted = true;
                    f->addr = addr;
                    return 0;
                }
            }
            if (platform == PLATFORM_C4000) {
                uint32_t lanes = c4000_ram_parity_check(addr);
                if (lanes && c4000_sysctl_parity_error(lanes)) {
                    f->faulted = true;
                    f->addr = addr;
                    return 0;
                }
            }
            switch (size) {
            case 1: return p[0];
            case 2: return be16(p);
            default: return be32(p);
            }
        }
    }

    if (k == R_FAULT) {
        f->faulted = true;
        f->addr = addr;
        return 0;
    }

    if (k == R_FLASH && addr - FLASH_BASE + (uint32_t)size <= FLASH_WINDOW)
        return flash_read(addr - FLASH_BASE, size);

    if (k == R_IO) {
        io_region *r = find_io(addr);
        if (!r) {
            LOGD("bus", "read%d from unclaimed I/O %08x", size * 8, addr);
            return 0;
        }
        if (r->absent) {
            f->faulted = true;
            f->addr = addr;
            return 0;
        }
        uint32_t off = addr - r->base;
        /* A misaligned access (Musashi reads a bitfield as a long) is split
         * into bytes; those past the end of the region read as zero. */
        if (size > 1 && (addr & 1)) {
            uint32_t v = 0;
            for (int i = 0; i < size; i++)
                v = v << 8 | (off + (uint32_t)i < r->size ? io_read8(r, off + (uint32_t)i) : 0);
            return v;
        }
        switch (size) {
        case 1: return io_read8(r, off);
        case 2: return io_read16(r, off);
        default: {
            /* Stateful ports must consume the high word before the low word. */
            uint32_t high = io_read16(r, off);
            return high << 16 | io_read16(r, off + 2);
        }
        }
    }

    /* memory-backed, byte by byte (handles misalignment and region edges) */
    if (platform == PLATFORM_C4000 && k == R_RAM) {
        uint32_t lanes = c4000_ram_parity_check(addr);
        if (lanes && c4000_sysctl_parity_error(lanes)) {
            f->faulted = true;
            f->addr = addr;
            return 0;
        }
    }
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        uint32_t a = addr + (uint32_t)i;
        enum region_kind ki = classify(a);
        if (ki == R_FAULT) {
            f->faulted = true;
            f->addr = a;
            return 0;
        }
        if (ki == R_RAM && platform == PLATFORM_AGS) {
            uint32_t lanes = ram_parity_check(a, 1);
            if (lanes) {
                ags_sysctl_parity_error(lanes);
                f->faulted = true;
                f->addr = a;
                return 0;
            }
        }
        v = v << 8 | mem_read8(ki, a);
    }
    return v;
}

void bus_write(uint32_t addr, int size, uint32_t val, bus_fault *f)
{
    enum region_kind k = classify(addr);

    switch (k) {
    case R_RAM: {
        bool even = platform == PLATFORM_C4000 ? c4000_sysctl_evenpar()
                  : platform == PLATFORM_AGS   ? ags_sysctl_evenpar()
                  : false;
        for (int i = 0; i < size; i++) {
            uint32_t a = addr + (uint32_t)i;
            if (a >= ram_limit) {
                f->faulted = true;
                f->addr = a;
                return;
            }
            uint8_t b = (uint8_t)(val >> (8 * (size - 1 - i)));
            ram[a & ram_mask] = b;
            if (platform == PLATFORM_AGS || platform == PLATFORM_C4000)
                par_write(a, par_expected(b, even));
        }
        return;
    }
    case R_EXP: {
        /* c4000 expansion bank (-m 32): no parity -- the monitor's parity test
         * fudges memsize back to 16 MB and never checks this bank -- and no
         * ram_limit window; it is exactly the 16 MB at 0x05000000. */
        for (int i = 0; i < size; i++) {
            uint32_t a = addr + (uint32_t)i;
            exp_ram[a & exp_mask] = (uint8_t)(val >> (8 * (size - 1 - i)));
        }
        return;
    }
    case R_FAULT:
        f->faulted = true;
        f->addr = addr;
        return;
    case R_ROM:
        /* bus error: the ROM's 16 MB memory sizing relies on it, otherwise
         * its probe walks on into NVRAM (the original ignored the write) */
        f->faulted = true;
        f->addr = addr;
        return;
    case R_FLASH:
        flash_write(addr - FLASH_BASE, size, val);
        return;
    case R_IOMEM:
        for (int i = 0; i < size; i++)
            iomem[(addr + (uint32_t)i) & iomem_mask] = (uint8_t)(val >> (8 * (size - 1 - i)));
        return;
    case R_EMPTY_RO:
        return;
    case R_IO: {
        io_region *r = find_io(addr);
        if (!r) {
            LOGD("bus", "write%d %08x to unclaimed I/O %08x", size * 8, val, addr);
            return;
        }
        if (r->absent) {
            f->faulted = true;
            f->addr = addr;
            return;
        }
        uint32_t off = addr - r->base;
        switch (size) {
        case 1: io_write8(r, off, (uint8_t)val); break;
        case 2: io_write16(r, off, (uint16_t)val); break;
        default:
            io_write16(r, off, (uint16_t)(val >> 16));
            io_write16(r, off + 2, (uint16_t)val);
            break;
        }
        return;
    }
    }
}

static inline uint8_t *dma_ptr(uint32_t a)
{
    a &= 0xffffff;
    return iomem ? &iomem[a & iomem_mask] : &ram[a & ram_mask];
}

/* On the 4000 the LANCE DMAs through the shared-memory window, so its
 * buffer addresses index shmem and writes must carry parity; elsewhere DMA
 * goes to the 2500's I/O memory or main RAM. */
uint8_t bus_dma_read8(uint32_t a)
{
    if (platform == PLATFORM_C4000)
        return c4000_shmem_dma_read8(a);
    return *dma_ptr(a);
}

void bus_dma_write8(uint32_t a, uint8_t v)
{
    if (platform == PLATFORM_C4000) {
        c4000_shmem_dma_write8(a, v);
        return;
    }
    *dma_ptr(a) = v;
}

uint16_t bus_dma_read16(uint32_t a)
{
    if (platform == PLATFORM_C4000)
        return (uint16_t)(c4000_shmem_dma_read8(a) << 8 |
                          c4000_shmem_dma_read8(a + 1));
    return (uint16_t)(*dma_ptr(a) << 8 | *dma_ptr(a + 1));
}

void bus_dma_write16(uint32_t a, uint16_t v)
{
    if (platform == PLATFORM_C4000) {
        c4000_shmem_dma_write8(a, (uint8_t)(v >> 8));
        c4000_shmem_dma_write8(a + 1, (uint8_t)v);
        return;
    }
    *dma_ptr(a) = (uint8_t)(v >> 8);
    *dma_ptr(a + 1) = (uint8_t)v;
}

uint8_t bus_peek8(uint32_t addr)
{
    enum region_kind k = classify(addr);
    if (k == R_IO) {
        io_region *r = find_io(addr);
        if (r && r->peek_mem)
            return r->peek_mem[addr - r->base];
        return 0xff;
    }
    if (k == R_FAULT)
        return addr < 0x01000000u ? ram[addr & ram_mask] : 0xff;
    return mem_read8(k, addr);
}

void bus_state(state *s)
{
    state_field(s, "ram", ram, ram_size);
    state_field(s, "exp_ram", exp_ram, exp_ram ? exp_mask + 1 : 0);
    state_field(s, "ram_limit", &ram_limit, sizeof ram_limit);
    state_field(s, "iomem", iomem, iomem ? iomem_mask + 1 : 0);
    state_field(s, "rampar", ram_par, ram_par ? ram_par_size : 0);
}
