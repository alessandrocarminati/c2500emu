/*
 * AGS system control, Multibus base registers and system status register:
 * the control block at 0x02110000 and the status register at 0x02110100.
 *
 * Control: the 8.0(9) ROM read-modify-writes the whole word early in init
 * (disassembly: ori.w #$16 sets RUNLAMP|LAMP|MBRESET, andi.w #$fffd clears
 * MBRESET) and reads it back for the parity snapshot. The writable
 * bits round-trip exactly through those RMWs. The eight hardware status bits
 * (PARITY0-3, PARITY, MBCOL, MBTO, LOCTO) are set only by error events, and a
 * read returns them and then clears them (the hardware clears all eight bits
 * after a snapshot read); writes ignore them. The parity bits are driven from
 * the bus RAM path (ags_sysctl_parity_error); the Multibus sources (MBCOL/
 * MBTO/LOCTO) come with the Multibus cards. SLAVEPAR stays software-writable
 * until a model needs it. The AGS_CTL_BOOT bit: a later IOS clears it but the
 * running 8.0(9) ROM never needs the 0x0X->0x1X boot-state remap modelled --
 * it boots from vectors loaded straight out of the ROM image (as for the
 * 2500) with zero bus errors (verified: --platform ags reaches the monitor
 * prompt).
 *
 * MBLBASE/MBMBASE/MBSIZE (0x02110040/80/C0): the ROM zeroes them (no cards
 * fitted); stored and read back. The Multibus decoding that uses them comes
 * with the memory and I/O cards.
 *
 * Status: two halfwords. The first is the raw config word; the ROM computes
 * conf = ~config (stored as the global `config`) -- the IOS-style
 * configuration register (bootfile bits 3:0, consspeed 12:11, diag 15, ...).
 * The second halfword carries the Multibus IRQ state/control (mbs4..1,
 * mbc4..1), the 5-bit capabilities mask and the 2-bit version (0 = CSC2,
 * 1 = CSC3, 2 = CSC4).
 *
 * The 8.0(9) ROM reads only the first halfword (verified with watchpoints:
 * one move.w of 0x02110100 at 0x010008bc, nothing at 0x02110102) -- its
 * "CSC2 processor" banner is a fixed string -- so the second halfword's field
 * layout is not verified against a running consumer. Later board software
 * reads the version to pick the CPU type and PROM1 address: verify the bit
 * order when such a ROM or IOS runs.
 *
 * Boot behaviour: the bootfile = (~config.bootfile) & 0xF with config the
 * confreg; non-zero -> the monitor autoboots the system image (a failed load
 * gives up and drops to the prompt), 0 -> straight to the prompt. Default
 * config 0 -> confreg 0xffff -> bootfile 0xf -> prompt.
 * --confreg X stores ~X.
 */
#include "ags_sysctl.h"
#include "../common.h"
#include "../state.h"

static struct {
    uint16_t control;
    uint16_t mblbase;         /* Multibus local base */
    uint16_t mmbase;          /* Multibus memory base */
    uint16_t mbsize;
    uint16_t config;          /* raw status word 0: the ROM sees ~config */
    uint16_t status1;         /* raw status word 1: mbs/mbc/capabilities/version */
    uint16_t confinit;        /* value from --confreg, restored on reset */
    uint16_t status1_init;    /* version field for the board variant */
} s;

static uint16_t ctl_read16(void *o, uint32_t off)
{
    (void)o;
    switch (off) {
    case 0x00: {
        /* the bus-error handler's snapshot: return the status bits, then the
         * hardware clears them */
        uint16_t v = s.control;
        s.control = (uint16_t)(s.control & (uint16_t)~AGS_CTL_STATUS);
        return v;
    }
    case 0x40: return s.mblbase;
    case 0x80: return s.mmbase;
    case 0xc0: return s.mbsize;
    default:   return 0;
    }
}

static void ctl_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    switch (off) {
    case 0x00:
        /* writable bits only; the status bits are hardware-owned */
        s.control = (uint16_t)((s.control & AGS_CTL_STATUS) |
                               (v & (uint16_t)~AGS_CTL_STATUS));
        LOGD("ags", "CONTROL <- %04x (now %04x)", v, s.control);
        break;
    case 0x40: s.mblbase = v; LOGD("ags", "MBLBASE <- %04x", v); break;
    case 0x80: s.mmbase = v;  LOGD("ags", "MBMBASE <- %04x", v); break;
    case 0xc0: s.mbsize = v;  LOGD("ags", "MBSIZE <- %04x", v);  break;
    default:   break;
    }
}

static uint16_t status_read16(void *o, uint32_t off)
{
    (void)o;
    return off == 0 ? s.config : s.status1;
}

static void status_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    if (off == 0) {
        s.config = v;
        LOGD("ags", "status config <- %04x", v);
    } else {
        s.status1 = v;
        LOGD("ags", "status1 <- %04x", v);
    }
}

bool ags_sysctl_evenpar(void)
{
    return (s.control & AGS_CTL_EVENPAR) != 0;
}

void ags_sysctl_parity_error(uint32_t lane_mask)
{
    uint16_t bits = AGS_CTL_PARITY;
    for (int i = 0; i < 4; i++)
        if (lane_mask & (1u << i))
            bits |= (uint16_t)(0x8000u >> i);   /* PARITY0-3: lane i */
    s.control |= bits;
    LOGD("ags", "parity error lanes %x -> control %04x", lane_mask, s.control);
}

static const io_region ctl_region = {
    .name = "ags-ctl", .base = 0x02110000, .size = 0x100,
    .read16 = ctl_read16, .write16 = ctl_write16,
};

static const io_region status_region = {
    .name = "ags-status", .base = 0x02110100, .size = 0x4,
    .read16 = status_read16, .write16 = status_write16,
};

const io_region *ags_ctl_region(void)    { return &ctl_region; }
const io_region *ags_status_region(void) { return &status_region; }

void ags_sysctl_reset(void)
{
    s.control = 0;
    s.mblbase = s.mmbase = s.mbsize = 0;
    s.config = s.confinit;
    s.status1 = s.status1_init;
}

void ags_sysctl_init(int confreg, uint8_t version)
{
    s.confinit = confreg >= 0 ? (uint16_t)confreg : 0;
    /* version sits at status1 bits 2-1
     * (unverified -- the 8.0(9) ROM never reads the halfword); 1 = CSC3,
     * 2 = CSC4, else 0 (CSC1/CSC2). */
    s.status1_init = (uint16_t)(version & 3) << 1;
    ags_sysctl_reset();
}

/* The --confreg value this machine started with (0 when none was given, i.e.
 * confreg 0xffff: no autoboot, straight to the monitor). Not the live
 * register: the ROM's read-modify-writes change s.config, this stays put. */
uint16_t ags_sysctl_confreg(void)
{
    return s.confinit;
}

void ags_sysctl_info(FILE *fp)
{
    fprintf(fp, "ags sysctl: control=%04x mblbase=%04x mbmbase=%04x mbsize=%04x\n",
            s.control, s.mblbase, s.mmbase, s.mbsize);
    fprintf(fp, "ags status: config=%04x status1=%04x\n", s.config, s.status1);
}

void ags_sysctl_state(state *s2)
{
    state_field(s2, "agsctl_control", &s.control, sizeof s.control);
    state_field(s2, "agsctl_mblbase", &s.mblbase, sizeof s.mblbase);
    state_field(s2, "agsctl_mmbase", &s.mmbase, sizeof s.mmbase);
    state_field(s2, "agsctl_mbsize", &s.mbsize, sizeof s.mbsize);
    state_field(s2, "agsctl_config", &s.config, sizeof s.config);
    state_field(s2, "agsctl_status1", &s.status1, sizeof s.status1);
    state_field(s2, "agsctl_confinit", &s.confinit, sizeof s.confinit);
}