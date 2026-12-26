/* c4000_sysctl_unit: the 4000 control/status registers and the
 * shared-memory window. Drives the io_region callbacks directly the way the
 * bus does (a 32-bit access is two big-endian halfwords); only the device's
 * own dependencies (snapshot describer, console raw-mode query, platform
 * query) are stubbed.
 *
 * Checks: reset reads 0, the monitor's error-3 masked bits read 0, writes
 * stick and read back (the error-4 check), and the 1 MB shmem window wraps
 * (the monitor's sizing probe). */
#include <stdio.h>
#include <stdlib.h>
#include "dev/c4000_sysctl.h"
#include "intc.h"
#include "cpu/musashi/m68k.h"
#include "state.h"

void state_field(state *s, const char *tag, void *p, size_t len)
{
    (void)s; (void)tag; (void)p; (void)len;
}

bool console_is_raw(void) { return false; }

/* c4000_sysctl_state() is platform-guarded; this test links the device
 * object, so supply the platform query it (and only it) references. */
enum emu_platform machine_platform(void) { return PLATFORM_C4000; }

/* The shared-memory parity check raises the level-6 line and ends the time
 * slice; this test links neither the interrupt controller nor the CPU core,
 * so stub both and record what they get. */
static int      stub_intc_calls;
static int      stub_level;
static enum irq_source stub_src;
static bool     stub_asserted;
static int      stub_slice_calls;

void intc_set_line(int level, enum irq_source src, bool asserted)
{
    stub_intc_calls++;
    stub_level = level;
    stub_src = src;
    stub_asserted = asserted;
}

void m68k_end_timeslice(void) { stub_slice_calls++; }

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); \
        return false; \
    } \
} while (0)

/* A 32-bit register access, split the way bus.c splits it. */
static uint32_t read32(const io_region *r, uint32_t off)
{
    return (uint32_t)r->read16(r->opaque, off) << 16 |
           (uint32_t)r->read16(r->opaque, off + 2);
}

static void write32(const io_region *r, uint32_t off, uint32_t v)
{
    r->write16(r->opaque, off, (uint16_t)(v >> 16));
    r->write16(r->opaque, off + 2, (uint16_t)v);
}

/* Error-3 masks: the CONTROL and SHMEM
 * bits the monitor requires to read 0 after reset. */
#define CTL_E3_MASK   (0xf0000000u /*PERR*/ | 0x200u | 0x100u | 0x80u | \
                       0x40u | 0x20u | 0x10u | 0x8u | 0x6u | 0x1u)
#define SHMEM_E3_MASK (0xff000000u /*PARITY*/ | 0x80u | 0x8u | 0x4u | 0x2u | 0x1u)

static bool test_reset_zero(void)
{
    const io_region *ctl = c4000_ctl_region();
    const io_region *st = c4000_status_region();
    c4000_sysctl_reset();
    /* CONTROL reads back with OVER_TEMP (bit 25, active-low: 1 = normal) set;
     * the status register reads 0. Bit 25 is outside the error-3 mask. */
    REQUIRE(read32(ctl, 0) == 0x02000000u);
    REQUIRE(read32(st, 0) == 0);
    REQUIRE((read32(ctl, 0) & CTL_E3_MASK) == 0);
    REQUIRE((read32(st, 0) & SHMEM_E3_MASK) == 0);
    return true;
}

static bool test_readback(void)
{
    const io_region *ctl = c4000_ctl_region();
    const io_region *st = c4000_status_region();
    c4000_sysctl_reset();
    /* INITIAL_CONTROL (0xf098) write + readback: the error-4 check. Bit 25
     * (OVER_TEMP) is read-only and stays set, so the readback carries it too. */
    write32(ctl, 0, 0xf098u);
    REQUIRE(read32(ctl, 0) == 0x0200f098u);
    REQUIRE((read32(ctl, 0) & CTL_E3_MASK) != 0);   /* the written bits stick */
    /* every writable bit round-trips -- except the read-only PERR lanes
     * (bits 31:28) and OVER_TEMP (bit 25), which ignore the write -- and the
     * two registers are independent */
    write32(ctl, 0, 0xdeadbeefu);
    write32(st, 0, 0x12345678u);
    REQUIRE(read32(ctl, 0) == 0x0eadbeefu);
    /* the status register's bits 31:24 are read-only: the written
     * parity information is ignored, the rest round-trips */
    REQUIRE(read32(st, 0) == 0x00345678u);
    write32(ctl, 0, 0x00000000u);
    REQUIRE(read32(st, 0) == 0x00345678u);         /* status untouched */
    c4000_sysctl_reset();
    REQUIRE(read32(ctl, 0) == 0x02000000u);        /* OVER_TEMP set again */
    REQUIRE(read32(st, 0) == 0);
    return true;
}

/* The PERR lanes latch, writes cannot change them, ENABLE_BERR decides
 * the fault, and a 0-to-1 PARITY_CLEAR change clears the lanes (the ROM's
 * clear sequence: write 0, then 1). */
static bool test_parity_ctl(void)
{
    const io_region *ctl = c4000_ctl_region();
    c4000_sysctl_reset();
    /* bits 31:28 are read-only: a write cannot set them. Bit 25 (OVER_TEMP)
     * is also read-only and reads 1 throughout, so every readback below
     * carries it. */
    write32(ctl, 0, 0xf0000008u);
    REQUIRE(read32(ctl, 0) == 0x02000008u);
    /* a parity error latches the lanes; without ENABLE_BERR it does not
     * fault (the data is returned instead) */
    REQUIRE(c4000_sysctl_parity_error(0x5u) == false);  /* lanes 0 and 2 */
    REQUIRE(read32(ctl, 0) == 0xa2000008u);             /* bit 31 + bit 29 */
    /* the latched lanes survive writes */
    write32(ctl, 0, 0x00000000u);
    REQUIRE(read32(ctl, 0) == 0xa2000000u);
    /* a 0-to-1 change of PARITY_CLEAR clears them */
    write32(ctl, 0, 0x00000080u);
    REQUIRE(read32(ctl, 0) == 0x02000080u);
    /* with ENABLE_BERR set, the fault decision is true */
    write32(ctl, 0, 0x00000020u);
    REQUIRE(c4000_sysctl_parity_error(0x1u) == true);
    REQUIRE(read32(ctl, 0) == 0x82000020u);
    c4000_sysctl_reset();
    return true;
}

/* A shared-memory read checks all four bytes of its longword; a
 * mismatch ORs 0x10 | lanes into status bits 31:24 (byte 0 = 0x08 down to
 * byte 3 = 0x01, reversed against the CONTROL lanes), raises level 6 with the new source and
 * ends the time slice -- never a fault. The status bits are read-only, and
 * a 0-to-1 write of PERR_CLEAR clears them and drops level 6 (the
 * ROM's sequence: write the bit clear, then set). */
static bool test_shmem_parity(void)
{
    const io_region *st = c4000_status_region();
    const io_region *sh = c4000_shmem_region();
    c4000_sysctl_reset();
    stub_intc_calls = 0;
    stub_slice_calls = 0;

    /* consistent odd-mode read: data back, no status change, no interrupt */
    write32(st, 0, 0x00000002u);                    /* PARITY_ODD: odd mode */
    write32(sh, 0x000000, 0x11223344u);
    REQUIRE(read32(sh, 0x000000) == 0x11223344u);
    REQUIRE(read32(st, 0) == 0x00000002u);
    REQUIRE(stub_intc_calls == 0);
    REQUIRE(stub_slice_calls == 0);

    /* write in even mode, read in odd: all four bytes mismatch */
    write32(st, 0, 0x00000000u);                    /* even mode */
    write32(sh, 0x000004, 0xdeadbeefu);
    write32(st, 0, 0x00000002u);                    /* odd mode again */
    REQUIRE(read32(sh, 0x000004) == 0xdeadbeefu);   /* the data is returned */
    REQUIRE(read32(st, 0) == 0x1f000002u);          /* 0x10 | all four lanes */
    REQUIRE(stub_intc_calls > 0);
    REQUIRE(stub_level == 6);
    REQUIRE(stub_src == IRQ_SRC_C4000_PERR);
    REQUIRE(stub_asserted);
    REQUIRE(stub_slice_calls > 0);

    /* The ROM's clear: PERR_CLEAR 0, then 1 -- the written value keeps
     * bits 31:24 out (they are read-only), the edge clears them */
    write32(st, 0, 0x00000002u);                    /* status & ~PERR_CLEAR */
    write32(st, 0, 0x00000003u);                    /* status | PERR_CLEAR */
    REQUIRE(read32(st, 0) == 0x00000003u);          /* bits 31:24 cleared */
    REQUIRE(!stub_asserted);                        /* level 6 dropped */

    /* one bad byte reports one lane: byte 5 of memory is byte 1 of its
     * longword -> 0x04; a byte read still checks all four bytes */
    write32(st, 0, 0x00000002u);                    /* odd mode */
    write32(sh, 0x000004, 0x11223344u);             /* all four bytes odd */
    write32(st, 0, 0x00000000u);                    /* even mode */
    sh->write8(sh->opaque, 0x000005, 0x5a);         /* byte 5: even bits */
    write32(st, 0, 0x00000002u);                    /* odd mode again */
    REQUIRE(sh->read8(sh->opaque, 0x000005) == 0x5a);
    REQUIRE(read32(st, 0) == 0x14000002u);          /* 0x10 | byte 1 lane */

    /* the status bits are read-only: a write cannot set them */
    write32(st, 0, 0xfffffffeu);                    /* bits 23:0, not 31:24 */
    REQUIRE(read32(st, 0) == 0x14fffffeu);
    c4000_sysctl_reset();
    return true;
}

static bool test_shmem_wrap(void)
{
    const io_region *sh = c4000_shmem_region();
    /* The sizing probe: write 0x06000000 and 0x06100000, read 0x06000000
     * back. The window is 1 MB, so the second write aliases onto the first
     * and the monitor concludes "1 MB". */
    write32(sh, 0x000000, 0x00000001u);
    write32(sh, 0x100000, 0xfeedfaceu);            /* offset 0x100000 wraps to 0 */
    REQUIRE(read32(sh, 0x000000) == 0xfeedfaceu);
    /* distinct offsets inside the window do not alias */
    write32(sh, 0x000000, 0x11111111u);
    write32(sh, 0x001000, 0x22222222u);
    REQUIRE(read32(sh, 0x000000) == 0x11111111u);
    REQUIRE(read32(sh, 0x001000) == 0x22222222u);
    /* byte granularity wraps the same way */
    sh->write8(sh->opaque, 0x0fffff, 0x5a);
    REQUIRE(sh->read8(sh->opaque, 0x0fffff) == 0x5a);
    sh->write8(sh->opaque, 0x100000, 0xa5);        /* wraps to offset 0 */
    REQUIRE(sh->read8(sh->opaque, 0x000000) == 0xa5);
    REQUIRE(sh->read8(sh->opaque, 0x0fffff) == 0x5a);
    return true;
}

/* OVER_TEMP (bit 25) is active-low hardware status (1 = normal). It
 * reads set after reset; the operator setter drives it; a CPU write cannot
 * change it. */
static bool test_overtemp(void)
{
    const io_region *ctl = c4000_ctl_region();
    c4000_sysctl_reset();
    REQUIRE(read32(ctl, 0) == 0x02000000u);           /* normal */
    REQUIRE(c4000_get_overtemp() == false);
    c4000_set_overtemp(true);                         /* hot: bit clears */
    REQUIRE(c4000_get_overtemp() == true);
    REQUIRE((read32(ctl, 0) & 0x02000000u) == 0);
    c4000_set_overtemp(false);                        /* normal: bit sets */
    REQUIRE(c4000_get_overtemp() == false);
    REQUIRE((read32(ctl, 0) & 0x02000000u) != 0);
    /* a CPU write cannot change bit 25: all-ones while normal keeps it set */
    write32(ctl, 0, 0xffffffffu);
    REQUIRE((read32(ctl, 0) & 0x02000000u) != 0);
    /* ... and while hot cannot bring it back */
    c4000_set_overtemp(true);
    write32(ctl, 0, 0xffffffffu);
    REQUIRE((read32(ctl, 0) & 0x02000000u) == 0);
    REQUIRE(c4000_get_overtemp() == true);
    c4000_sysctl_reset();
    return true;
}

/* The 4000's LANCE DMAs received frames through the shared-memory
 * window. A DMA write must store parity under the current generation mode,
 * so the CPU's read-back -- which checks it -- returns the data and raises
 * no level-6 parity error. The check covers all four bytes of a longword,
 * so whole longwords are DMA-written. */
static bool test_dma_parity(void)
{
    const io_region *st = c4000_status_region();
    const io_region *sh = c4000_shmem_region();
    c4000_sysctl_reset();
    stub_intc_calls = 0;
    stub_slice_calls = 0;

    /* odd mode (the power-on default): DMA-write two whole longwords, as a
     * frame lands in a ring buffer, and read them back */
    write32(st, 0, 0x00000002u);                    /* PARITY_ODD: odd mode */
    static const uint8_t frame[] = { 0xff, 0x00, 0x5a, 0xa5,
                                     0x11, 0x22, 0x33, 0x44 };
    for (unsigned i = 0; i < sizeof frame; i++)
        c4000_shmem_dma_write8(0x000100 + i, frame[i]);
    for (unsigned i = 0; i < sizeof frame; i++)
        REQUIRE(sh->read8(sh->opaque, 0x000100 + i) == frame[i]);
    REQUIRE(read32(st, 0) == 0x00000002u);          /* odd mode, no error bits */
    REQUIRE(stub_intc_calls == 0);
    REQUIRE(stub_slice_calls == 0);

    /* even mode: the DMA write follows the current generation, so the read
     * still matches */
    write32(st, 0, 0x00000000u);                    /* even mode */
    static const uint8_t even[] = { 0x3c, 0x00, 0xff, 0x5a };
    for (unsigned i = 0; i < sizeof even; i++)
        c4000_shmem_dma_write8(0x000200 + i, even[i]);
    REQUIRE(sh->read8(sh->opaque, 0x000200) == 0x3c);
    REQUIRE(read32(st, 0) == 0x00000000u);
    REQUIRE(stub_intc_calls == 0);

    c4000_sysctl_reset();
    return true;
}

int main(void)
{
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "reset-zero", test_reset_zero },
        { "readback", test_readback },
        { "parity-ctl", test_parity_ctl },
        { "shmem-parity", test_shmem_parity },
        { "shmem-wrap", test_shmem_wrap },
        { "overtemp", test_overtemp },
        { "dma-parity", test_dma_parity },
    };
    unsigned passed = 0, failed = 0;
    log_verbosity = LOG_ERROR;
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        bool okay = tests[i].run();
        printf("%s c4000-sysctl-unit:%s\n", okay ? "PASS" : "FAIL", tests[i].name);
        if (okay) passed++; else failed++;
    }
    printf("c4000_sysctl_unit: %u passed, %u failed, 0 skipped\n", passed, failed);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}