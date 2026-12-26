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
 * No parity logic yet: the PARITY bits are plain writable state, so
 * the main-memory parity test finds no PERR lanes and fails -- the
 * stopping point ("failed main memory parity test").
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
    if (off == 0)
        s.control = (s.control & 0xffffu) | ((uint32_t)v << 16);
    else
        s.control = (s.control & 0xffff0000u) | v;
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