/*
 * System control registers, ported from legacy/sysregs.pas.
 *
 *  off 0  reg0  status/control. Bit 0x0100 is set on a bus error. Reading it
 *               clears the high byte. Writing a value with bits 0x000C both
 *               set loads 0xC200 and raises a bus error (original code:
 *               intc.irq($02), which reached the CPU as vector 2).
 *  off 2  reg1  control. High byte always reads 0x03. Bits 0x30 select the
 *               valid DRAM window: 00=16MB 10=4MB 20=2MB 30=8MB.
 *  off 4  reg2  interface reset lines, one bit per interface slot, numbered
 *               like reg3 (observed: the ROM pulses 0x000F before starting
 *               IOS, IOS pulses Ethernet0's bit before initialising it)
 *  off 6  reg3  interface interrupt status, read by the level 4 handler:
 *               live state of the interface sources -- Ethernet (lance.c),
 *               serial (hd64570.c), Token Ring (tms380.c) and BRI
 *               (mc68302.c); the original only echoed the last written value
 *  off 8  reg4  unknown
 *  off A  reg5  Cancun ASIC register: 0x6F48 after
 *               reset, flash SIMM bits 12:9 from the flash model
 *
 * Byte reads use 68k order: the high byte at the even offset, the low byte at
 * the odd one (observed: the 2500 boot ROM's IOS sets the flash Vpp bit, 0x80
 * of reg1, and tests it with a byte read at off 3). Only a word read clears
 * reg0's high byte. Byte writes are ignored, as in the original.
 */
#include "sysctl.h"
#include "flash.h"
#include "../cpu.h"
#include "../intc.h"
#include "lance.h"
#include "hd64570.h"
#include "tms380.h"
#include "mc68302.h"
#include "../state.h"

static uint16_t regs[6];
static uint16_t interfaces_int;

static void update_status(void)
{
    static const uint32_t window[4] = { MB(16), MB(4), MB(2), MB(8) };

    if ((regs[0] & 0x000c) == 0x000c) {
        regs[0] = 0xc200;
        LOGI("sysctl", "reg0 trigger (bits 0x0c): raising bus error as the original did");
        cpu_signal_bus_error(0x02110000);
    }
    bus_set_ram_limit(window[(regs[1] >> 4) & 3]);
}

/* reg3: interface interrupt status (see lance_irq_bit) */
static uint16_t interface_status(void)
{
    return (uint16_t)((interfaces_int & ~0x043f) | lance_irq_status() |
                      hd64570_irq_status() | tms380_irq_status() |
                      mc68302_irq_status());
}

static uint8_t sysctl_read8(void *o, uint32_t off)
{
    (void)o;
    unsigned idx = (off >> 1) % 6;
    uint16_t w = idx == 3 ? interface_status() : regs[idx];
    return (off & 1) ? (uint8_t)w : (uint8_t)(w >> 8);
}

static void sysctl_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    LOGD("sysctl", "byte write %02x to +%x ignored", v, off);
}

static uint16_t sysctl_read16(void *o, uint32_t off)
{
    (void)o;
    unsigned idx = (off >> 1) % 6;
    uint16_t v = regs[idx];
    if (idx == 0)
        regs[0] &= 0x00ff;
    if (idx == 3)
        v = interface_status();
    return v;
}

static void sysctl_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    unsigned idx = (off >> 1) % 6;
    LOGD("sysctl", "reg%u <- %04x", idx, v);
    regs[idx] = v;
    regs[1] = (uint16_t)(0x0300 | (regs[1] & 0xff));
    if (idx == 3)
        interfaces_int = v;
    if (idx == 2) {   /* network reset lines */
        lance_reset_lines(v);
        tms380_reset_lines(v);
        if (v & 0x0008)
            mc68302_reset();      /* the BRI; bit 2 is the serial */
        if (v & 0x0004)
            hd64570_reset();
    }
    update_status();
}

void sysctl_note_bus_error(void)
{
    regs[0] = (uint16_t)((regs[0] | 0x0100) & 0x01ff);
}

void sysctl_reset(void)
{
    regs[0] = 0;
    regs[1] = 0x0300;
    regs[2] = regs[3] = regs[4] = 0;
    /* Cancun ASIC register: 0x6F48 as the original had it, with
     * the flash SIMM presence/size bits from the flash model */
    regs[5] = (uint16_t)((0x6f48 & ~0x1e00) | flash_asic_bits());
    /* the original reset the DRAM window to the full 16 MB */
    bus_set_ram_limit(MB(16));
}

static const io_region region = {
    .name = "sysctl", .base = 0x02110000, .size = 0x0c,
    .read8 = sysctl_read8, .write8 = sysctl_write8,
    .read16 = sysctl_read16, .write16 = sysctl_write16,
};

void sysctl_init(void) { interfaces_int = 0; sysctl_reset(); }
const io_region *sysctl_region(void) { return &region; }

void sysctl_state(state *s)
{
    state_field(s, "sysctl_regs", regs, sizeof regs);
    state_field(s, "sysctl_ifint", &interfaces_int, sizeof interfaces_int);
}

void sysctl_info(FILE *fp)
{
    fprintf(fp, "sysctl: reg0=%04x reg1=%04x reg2=%04x reg3=%04x reg4=%04x reg5=%04x\n",
            regs[0], regs[1], regs[2], regs[3], regs[4], regs[5]);
}
