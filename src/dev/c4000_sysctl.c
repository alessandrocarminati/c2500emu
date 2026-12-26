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
 * opposite of the AGS bit). Shared-memory parity and its level-6 interrupt
 * come later, so the monitor now passes its main-memory test and stops at
 * "failed shared memory parity test".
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
#include "c4000_sysctl.h"
#include "../common.h"
#include "../machine.h"
#include "../state.h"

/* CONTROL register bits. The PERR lanes are
 * hardware status: read-only to the CPU, set only by parity errors. */
#define C4000_CTL_PERR_MASK     0xf0000000u  /* PARITY0-3: byte lanes 0-3 */
#define C4000_CTL_PARITY_CLEAR  0x00000080u  /* clear parity err, 0-to-1 */
#define C4000_CTL_ENABLE_BERR   0x00000020u  /* enable bus err, active hi */
#define C4000_CTL_PARITY_GEN    0x00000008u  /* 0: even par, 1: odd par */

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
        /* bits 31:28 are the PERR lanes: read-only, the write keeps them */
        s.control = (s.control & 0xf000ffffu) | ((uint32_t)(v & 0x0fff) << 16);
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
    if (off == 0)
        s.status = (s.status & 0xffffu) | ((uint32_t)v << 16);
    else
        s.status = (s.status & 0xffff0000u) | v;
    LOGD("c4000", "SHMEM/STATUS <- %08x", s.status);
}

/* The shared-memory window wraps at 1 MB: every access is masked to 20 bits,
 * so the sizing probe's write to 0x06100000 lands on offset 0. */
#define SHMEM_MASK 0xfffffu

static uint8_t shmem_read8(void *o, uint32_t off)
{
    (void)o;
    return shmem[off & SHMEM_MASK];
}

static uint16_t shmem_read16(void *o, uint32_t off)
{
    (void)o;
    return (uint16_t)(shmem[off & SHMEM_MASK] << 8 |
                      shmem[(off + 1) & SHMEM_MASK]);
}

static void shmem_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    shmem[off & SHMEM_MASK] = v;
}

static void shmem_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    shmem[off & SHMEM_MASK] = (uint8_t)(v >> 8);
    shmem[(off + 1) & SHMEM_MASK] = (uint8_t)v;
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

const io_region *c4000_ctl_region(void)    { return &ctl_region; }
const io_region *c4000_status_region(void) { return &status_region; }
const io_region *c4000_shmem_region(void)  { return &shmem_region; }

void c4000_sysctl_reset(void)
{
    s.control = 0;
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
}