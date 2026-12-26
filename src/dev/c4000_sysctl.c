/*
 * Cisco 4000 system control and shared-memory registers.
 *
 * Control register (0x02110000) and shared-memory/status
 * register (0x02110100): two 32-bit
 * read/write registers, reset to 0. Bit definitions are CONTROL_* and
 * SHMEM_*.
 *
 * The 11.2 monitor reads both after reset and requires the masked bits to be
 * zero (error 3: CONTROL's PERR/TIMER_CASCADE/WATCHDOG/
 * PARITY_CLEAR/FLASH_VPP/ENABLE_BERR/RUNLAMP/PARITY_GEN/MEM_MASK/BOOT and
 * SHMEM's PARITY_MASK/SLOT_RESET/CONFIG0/CONFIG1/PARITY_ODD/PERR_CLEAR). It
 * then writes 0xf098 (LEDs|PARITY_GEN|PARITY_CLEAR|RUNLAMP)
 * to the control register and reads the low halfword back (error 4),
 * so writes must stick and read back exactly.
 *
 * Main-memory parity: CONTROL bits 31:28 (PERR, the failing byte
 * lanes) are read-only to the CPU -- error events set them, the ROM's
 * read-modify-writes preserve them -- and a 0-to-1 change of PARITY_CLEAR
 * clears them (the ROM's clear sequence writes 0 then 1). The
 * bus RAM path drives the lanes through c4000_sysctl_parity_error(); the
 * PARITY_GEN bit selects the generation/check parity (0 = even -- the
 * opposite of the AGS bit).
 *
 * Shared-memory parity works like the main-memory one with three
 * differences: the SHMEM register's parity bit (0x02) set means ODD; an
 * error raises one level 6 interrupt (autovector 30), never a bus error;
 * and the status, bits 31:24, is 0x10 (CPU access) plus the lanes -- byte 0
 * is 0x08, byte 3 is 0x01 (the byte order is reversed against the CONTROL
 * lanes). A 0-to-1 change of PERR_CLEAR (0x01) clears the
 * status and drops level 6 (the ROM's clear sequence). With both
 * tests modelled the monitor passes them and prints "No system proms
 * present" (no system image is fitted yet).
 *
 * Shared-memory window (0x06000000): a 1 MB buffer over the
 * whole 0x06000000-0x06FFFFFF range. The monitor sizes it by writing
 * 0x06000000 and 0x06100000 and reading 0x06000000 back:
 * the window is 1 MB, so the second write aliases onto the first and the
 * monitor concludes 1 MB. The offset is addr & 0xFFFFF; the region is sized
 * to the full 16 MB range so the bus decoder claims every aliasing address.
 * (Sizing runs after the parity test, so the parity-stop boot does not
 * reach it; the unit test checks the wrap directly.)
 */
#include <string.h>
#include "c4000_sysctl.h"
#include "../common.h"
#include "../machine.h"
#include "../state.h"
#include "../intc.h"
#include "../cpu/musashi/m68k.h"

/* CONTROL register bits. The PERR lanes are
 * hardware status: read-only to the CPU, set only by parity errors. */
#define C4000_CTL_PERR_MASK     0xf0000000u  /* PARITY0-3: byte lanes 0-3 */
#define C4000_CTL_OVER_TEMP     0x02000000u  /* over temp; 0 if over temp (1 = normal) */
#define C4000_CTL_PARITY_CLEAR  0x00000080u  /* clear parity err, 0-to-1 */
#define C4000_CTL_ENABLE_BERR   0x00000020u  /* enable bus err, active hi */
#define C4000_CTL_PARITY_GEN    0x00000008u  /* 0: even par, 1: odd par */

/* SHMEM register bits. Unlike CONTROL's PARITY_GEN, the 0x02 bit
 * set means ODD. The status (bits 31:24) is read-only to the CPU: 0x10 marks
 * a CPU (MPU) access, and the lane bits run byte 0 = 0x08 down to byte 3 =
 * 0x01 (reversed against the CONTROL lane order). */
#define C4000_SHMEM_PARITY_ODD   0x00000002u
#define C4000_SHMEM_PERR_CLEAR   0x00000001u  /* clear status, 0-to-1 */
#define C4000_SHMEM_PARITY_MASK  0xff000000u
#define C4000_SHMEM_MPU_PERR     0x10000000u

static struct {
    uint32_t control;   /* control register, 0x02110000 */
    uint32_t status;    /* shared-memory/status register, 0x02110100 */
} s;

static uint8_t shmem[MB(1)];   /* shared-memory window, 1 MB */

/* A 32-bit register is two big-endian halfwords: offset 0 is the high half. */
static uint16_t ctl_read16(void *o, uint32_t off)
{
    (void)o;
    return off == 0 ? (uint16_t)(s.control >> 16) : (uint16_t)s.control;
}

static void ctl_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    uint32_t old = s.control;
    if (off == 0)
        /* bits 31:28 are the PERR lanes and bit 25 OVER_TEMP are read-only
         * hardware status: the write keeps them. The monitor's error-4 check
         * writes INITIAL_CONTROL (0xf098) as a 32-bit longword with an empty
         * upper halfword, so without this the temperature bit
         * would be cleared at every boot and IOS would log OVERTEMP forever. */
        s.control = (s.control & 0xf200ffffu) | ((uint32_t)(v & 0x0dff) << 16);
    else
        s.control = (s.control & 0xffff0000u) | v;
    /* A 0-to-1 change of PARITY_CLEAR clears the latched lanes: the ROM's
     * clear sequence writes the register with the bit clear, then with it set. */
    if ((old & C4000_CTL_PARITY_CLEAR) == 0 &&
        (s.control & C4000_CTL_PARITY_CLEAR) != 0)
        s.control &= ~C4000_CTL_PERR_MASK;
    LOGD("c4000", "CONTROL <- %08x", s.control);
}

static uint16_t status_read16(void *o, uint32_t off)
{
    (void)o;
    return off == 0 ? (uint16_t)(s.status >> 16) : (uint16_t)s.status;
}

static void status_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    uint32_t old = s.status;
    if (off == 0)
        /* bits 31:24 are the parity status: read-only, the write keeps them */
        s.status = (s.status & 0xff00ffffu) | ((uint32_t)(v & 0x00ff) << 16);
    else
        s.status = (s.status & 0xffff0000u) | v;
    /* A 0-to-1 change of PERR_CLEAR clears the status bits and drops level
     * 6: the ROM's clear sequence writes the register with the bit clear,
     * then with it set. */
    if ((old & C4000_SHMEM_PERR_CLEAR) == 0 &&
        (s.status & C4000_SHMEM_PERR_CLEAR) != 0) {
        s.status &= ~C4000_SHMEM_PARITY_MASK;
        intc_set_line(6, IRQ_SRC_C4000_PERR, false);
    }
    LOGD("c4000", "SHMEM/STATUS <- %08x", s.status);
}

/* The shared-memory window wraps at 1 MB: every access is masked to 20 bits,
 * so the sizing probe's write to 0x06100000 lands on offset 0. */
#define SHMEM_MASK 0xfffffu

/* Shared-memory parity: one bit per byte, valid for odd parity at
 * power-on (shmem is zero, the odd bit of zero is 1). Writes update it for
 * the current generation mode; a soft reset keeps it, as it keeps the shmem
 * contents themselves. */
static uint8_t shmem_par[MB(1) / 8];

static inline uint8_t spar_read(uint32_t off)
{
    return (uint8_t)((shmem_par[off >> 3] >> (off & 7)) & 1);
}

static inline void spar_write(uint32_t off, uint8_t bit)
{
    if (bit)
        shmem_par[off >> 3] |= (uint8_t)(1u << (off & 7));
    else
        shmem_par[off >> 3] &= (uint8_t)~(1u << (off & 7));
}

/* The parity bit a byte must carry under the current mode: even parity makes
 * the byte's 1-count plus the bit even, odd parity makes it odd. */
static inline uint8_t spar_expected(uint8_t b, bool even)
{
    uint8_t ones = (uint8_t)__builtin_parity(b);
    return even ? ones : (uint8_t)!ones;
}

/* The SHMEM register's parity bit is inverted against CONTROL's: 0x02 set
 * selects odd. */
static bool shmem_evenpar(void)
{
    return (s.status & C4000_SHMEM_PARITY_ODD) == 0;
}

/* A shared-memory read checks all four bytes of its longword -- the
 * monitor's read subtests expect every lane even for a byte read -- and on a
 * mismatch ORs 0x10 | lanes into status bits 31:24 and raises one level 6
 * interrupt (the normal autovector, 30); it never faults. The ROM
 * snapshots (status & 0xff000000) >> 24 and clears it with a 0-to-1 write of
 * PERR_CLEAR. The CPU core looks for interrupts only when a time slice
 * starts, so end the current one: the test leaves two nops before it checks
 * the read. */
static void shmem_parity_check(uint32_t off)
{
    bool even = shmem_evenpar();
    uint32_t base = (off & SHMEM_MASK) & ~3u;
    uint32_t lanes = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t a = base + (uint32_t)i;
        if (spar_read(a) != spar_expected(shmem[a], even))
            lanes |= 0x08000000u >> i;
    }
    if (!lanes)
        return;
    s.status |= C4000_SHMEM_MPU_PERR | lanes;
    intc_set_line(6, IRQ_SRC_C4000_PERR, true);
    m68k_end_timeslice();
    LOGD("c4000", "shmem parity: lanes %x -> status %08x", lanes, s.status);
}

static uint8_t shmem_read8(void *o, uint32_t off)
{
    (void)o;
    shmem_parity_check(off);
    return shmem[off & SHMEM_MASK];
}

static uint16_t shmem_read16(void *o, uint32_t off)
{
    (void)o;
    shmem_parity_check(off);
    return (uint16_t)(shmem[off & SHMEM_MASK] << 8 |
                      shmem[(off + 1) & SHMEM_MASK]);
}

static void shmem_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    uint32_t a = off & SHMEM_MASK;
    shmem[a] = v;
    spar_write(a, spar_expected(v, shmem_evenpar()));
}

static void shmem_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    uint32_t a = off & SHMEM_MASK;
    shmem[a] = (uint8_t)(v >> 8);
    shmem[(a + 1) & SHMEM_MASK] = (uint8_t)v;
    spar_write(a, spar_expected((uint8_t)(v >> 8), shmem_evenpar()));
    spar_write((a + 1) & SHMEM_MASK,
               spar_expected((uint8_t)v, shmem_evenpar()));
}

/* LANCE DMA: a 4000 Ethernet buffer address is an offset into shmem.
 * The write must carry parity -- the CPU reads a received frame back through
 * shmem_read8, which checks it, and a mismatch raises a level-6 parity error. */
uint8_t c4000_shmem_dma_read8(uint32_t off)
{
    return shmem[off & SHMEM_MASK];
}

void c4000_shmem_dma_write8(uint32_t off, uint8_t v)
{
    uint32_t a = off & SHMEM_MASK;
    shmem[a] = v;
    spar_write(a, spar_expected(v, shmem_evenpar()));
}

/* The board cookie. The monitor's get-cookie call is not supported (it
 * returns -1), so IOS reads the cookie straight out of memory at
 * 0x02110040. Read-only to IOS: vendor Cisco, the Ethernet address and a
 * BCD serial. The fields IOS uses are vendor (1), the
 * Ethernet address (2-7) and the serial (16-19); the rest stays
 * zero. The Ethernet address defaults to 00:00:0c:00:00:01 and --mac overrides
 * it at init (c4000_cookie_set_mac), so two 4000s on one link can have
 * different addresses; the rest of the cookie stays fixed. */
static uint8_t cookie[32] = {
    [1]  = 0x01,                                  /* vendor: Cisco */
    [2]  = 0x00, [3] = 0x00, [4] = 0x0c,          /* Ethernet address: */
    [5]  = 0x00, [6] = 0x00, [7] = 0x01,          /*   00:00:0c:00:00:01 */
    [16] = 0x12, [17] = 0x34, [18] = 0x56, [19] = 0x78, /* serial BCD 12345678 */
};

static uint8_t cookie_read8(void *o, uint32_t off)
{
    (void)o;
    return off < sizeof cookie ? cookie[off] : 0;
}

static const io_region ctl_region = {
    .name = "c4000-ctl", .base = 0x02110000, .size = 0x4,
    .read16 = ctl_read16, .write16 = ctl_write16,
};

static const io_region status_region = {
    .name = "c4000-status", .base = 0x02110100, .size = 0x4,
    .read16 = status_read16, .write16 = status_write16,
};

static const io_region shmem_region = {
    .name = "c4000-shmem", .base = 0x06000000, .size = 0x1000000,
    .read8 = shmem_read8, .write8 = shmem_write8,
    .read16 = shmem_read16, .write16 = shmem_write16,
};

static const io_region cookie_region = {
    .name = "c4000-cookie", .base = 0x02110040, .size = 0x20,
    .read8 = cookie_read8, .peek_mem = cookie,
};

const io_region *c4000_ctl_region(void)    { return &ctl_region; }
const io_region *c4000_status_region(void) { return &status_region; }
const io_region *c4000_shmem_region(void)  { return &shmem_region; }
const io_region *c4000_cookie_region(void) { return &cookie_region; }

/* --mac: program the board cookie's Ethernet address (bytes 2-7)
 * before boot, so two 4000s on one link differ. The cookie is
 * fixed hardware otherwise, and IOS reads it read-only. */
void c4000_cookie_set_mac(const uint8_t mac[6])
{
    for (int i = 0; i < 6; i++)
        cookie[2 + i] = mac[i];
}

void c4000_sysctl_reset(void)
{
    /* The shmem parity bits are initialised once, at power-on: valid for
     * odd parity (shmem is zero, the odd bit of zero is 1). A soft reset
     * keeps them, as it keeps the shmem contents themselves. */
    static bool par_init;
    if (!par_init) {
        memset(shmem_par, 0xff, sizeof shmem_par);
        par_init = true;
    }
    /* The thermal circuit holds the board at normal temperature, so the
     * active-low OVER_TEMP bit (1 = normal) reads set after reset; bit 25 is
     * outside the monitor's error-3 mask, so this is safe. */
    s.control = C4000_CTL_OVER_TEMP;
    s.status = 0;
    /* shmem keeps its contents across a soft reset, as the hardware does;
     * only the power-on value is zero (BSS). */
}

/* The PARITY_GEN bit is inverted against the AGS one: 0 selects even. */
bool c4000_sysctl_evenpar(void)
{
    return (s.control & C4000_CTL_PARITY_GEN) == 0;
}

/* Latch the failing byte lanes (lane 0 = the longword's first byte = the
 * CONTROL bit 31 lane) and report whether the read should bus-error: only
 * with ENABLE_BERR set. Without it the data is returned and the lanes stay
 * latched for the ROM to snapshot. */
bool c4000_sysctl_parity_error(uint32_t lanes)
{
    for (int i = 0; i < 4; i++)
        if (lanes & (1u << i))
            s.control |= 0x80000000u >> i;
    LOGD("c4000", "parity error lanes %x -> control %08x", lanes, s.control);
    return (s.control & C4000_CTL_ENABLE_BERR) != 0;
}

/* The thermal circuit is hardware status, not software-writable: the monitor
 * and IOS can only read bit 25. These set and read it for the operator
 * interfaces (the monitor's env command and --env-tcp). Active-low: the bit
 * is clear when hot. */
void c4000_set_overtemp(bool hot)
{
    if (hot)
        s.control &= ~C4000_CTL_OVER_TEMP;
    else
        s.control |= C4000_CTL_OVER_TEMP;
    LOGD("c4000", "overtemp %s -> control %08x", hot ? "hot" : "normal", s.control);
}

bool c4000_get_overtemp(void)
{
    return (s.control & C4000_CTL_OVER_TEMP) == 0;
}

void c4000_sysctl_info(FILE *fp)
{
    fprintf(fp, "c4000 sysctl: control=%08x status=%08x\n", s.control, s.status);
}

void c4000_sysctl_state(state *st)
{
    /* The c4000 records exist only on a c4000 machine.  Guarding on the
     * platform keeps version-2 2500/AGS snapshots -- which predate them --
     * loadable: on those machines this module writes and reads nothing. */
    if (machine_platform() != PLATFORM_C4000)
        return;
    state_field(st, "c4000_control", &s.control, sizeof s.control);
    state_field(st, "c4000_status", &s.status, sizeof s.status);
    state_field(st, "c4000_shmem", shmem, sizeof shmem);
    state_field(st, "c4000_shmemp", shmem_par, sizeof shmem_par);
}