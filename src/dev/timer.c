/*
 * System timer: three 16-bit down-counters clocked at 1 MHz, region
 * 0x02120040, 0x40 bytes.
 *
 *   +0x00 (byte)  control. Bit 0x40 enables the watchdog (legacy).
 *   +0x10 (word)  counter 0: watchdog. IOS loads 1000 x milliseconds.
 *   +0x20 (word)  counter 1: free-running down-counter used for delays and
 *                 calibration. IOS loads 0x4000, waits, reads it back and
 *                 computes elapsed = 0x4000 - count. No interrupt.
 *   +0x30 (word)  counter 2: rate generator, level 7 interrupt (NMI) every
 *                 time it reloads. IOS loads 4000 (4 ms system tick) and
 *                 reads it back for the sub-tick residual.
 *
 * Writing a counter loads it; reading returns the current count. Where this
 * comes from (observed in IOS 10.3(9), routines at 0x0311756c..0x0311780c):
 * IOS has two drivers, picked by board type. One uses the word registers
 * above; the other drives an Intel 8254 at 0x02120000..3 (control word at +3:
 * 0x30 counter 0 mode 0, 0x78 counter 1 mode 4, 0xB4 counter 2 mode 2) with
 * the same values, so these counters behave like 8254 counters.
 *
 * The original emulator counted UP from 0 and pulsed the NMI from counter 1
 * as well. That broke IOS's delay calibration (the flash-probe delay came out
 * 30 ms long instead of microseconds) and gave "%SYS-3-BADRESID".
 *
 * Kept from the original: a counter 2 value of 1 stops the periodic
 * interrupt (the boot ROM writes 1 when it is done with the timer).
 *
 * The counter-latch command (control word with the RW bits clear) freezes
 * the selected counter's value for two byte reads; the IOS reads the residual
 * and calibrates delays that way.
 * Writing TCONTROL clears the pending 8254 interrupt.
 */
#include "timer.h"
#include "../intc.h"
#include "../state.h"

static struct {
    uint8_t  control;
    uint16_t count[3];
    uint32_t reload2;          /* counter 2 period, 0 = not started */
    bool     wd_armed;
    uint8_t  ctl8254;          /* AGS: last 8254 control word written (offset 3 reads) */
    uint8_t  ctl[3];           /* AGS: per-counter control word: mode and RW */
    uint8_t  rd_msb[3];        /* AGS: read sequence: the next byte is the MSB */
    uint8_t  wr_msb[3];        /* AGS: write sequence: the next byte is the MSB */
    uint8_t  wr_lsb[3];        /* AGS: LSB held for a split 16-bit load */
    bool     latched[3];       /* AGS: counter-latch command froze the value */
    uint16_t latchval[3];      /* AGS: frozen count for latched reads */
    uint32_t cycles_per_tick;
    uint64_t last;             /* cycle stamp of the last update */
    uint64_t (*now)(void);
    bool     watchdog_reset;
    bool     watchdog_warned;
    bool     reset_request;
} t;

static void sync(void)
{
    uint64_t now = t.now();
    uint64_t ticks = (now - t.last) / t.cycles_per_tick;
    if (!ticks)
        return;
    t.last += ticks * t.cycles_per_tick;

    /* counter 0: watchdog, one-shot (8254 mode 0), stops at 0 */
    if (t.wd_armed && ticks >= t.count[0]) {
        t.wd_armed = false;
        if (t.control & 0x40) {
            if (t.watchdog_reset) {
                LOGW("timer", "watchdog expired: resetting the board");
                t.reset_request = true;
            } else if (!t.watchdog_warned) {
                LOGW("timer", "watchdog expired (ignored; use --watchdog to reset)");
                t.watchdog_warned = true;
            }
        }
    }
    t.count[0] = t.count[0] >= ticks ? (uint16_t)(t.count[0] - ticks) : 0;

    /* counter 1: free-running */
    t.count[1] = (uint16_t)(t.count[1] - ticks);

    /* counter 2: rate generator, counts reload..1 */
    if (t.reload2) {
        uint32_t c = t.count[2] ? t.count[2] : 0x10000u;
        if (ticks < c) {
            t.count[2] = (uint16_t)(c - ticks);
        } else {
            uint64_t rest = ticks - c;
            t.count[2] = (uint16_t)(t.reload2 - rest % t.reload2);
            if (t.reload2 != 1)
                intc_pulse(IRQ_LEVEL_TIMER);
        }
    } else {
        t.count[2] = (uint16_t)(t.count[2] - ticks);
    }
}

static uint8_t timer_read8(void *o, uint32_t off)
{
    (void)o;
    return off == 0 ? t.control : 0;
}

static void timer_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    if (off == 0) {
        sync();
        LOGD("timer", "control <- %02x", v);
        t.control = v;
    }
}

static uint16_t timer_read16(void *o, uint32_t off)
{
    (void)o;
    sync();
    switch (off) {
    case 0x10: return t.count[0];
    case 0x20: return t.count[1];
    case 0x30:
        if (log_verbosity > LOG_DEBUG)
            log_msg(LOG_DEBUG, "timer", "counter 2 read %u", t.count[2]);
        return t.count[2];
    default:   return 0;
    }
}

static void timer_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    sync();
    switch (off) {
    case 0x10:
        t.count[0] = v;
        t.wd_armed = true;
        break;
    case 0x20:
        t.count[1] = v;
        break;
    case 0x30:
        t.count[2] = v;
        t.reload2 = v ? v : 0x10000u;
        LOGD("timer", "counter 2 period <- %u", v);
        break;
    default:
        break;
    }
}

/* ---- AGS view: 8254 at 0x02120000 + TCONTROL at 0x02120040 ----------------
 *
 * The AGS drives a byte-register Intel 8254: counters 0/1/2
 * at +0/+1/+2, control word at +3 (SEL_COUNTERn bits 7-6, RW bits 5-4, mode
 * bits 3-1, BCD bit 0). The ROM programs counter 2 in mode 2 (reload 4000:
 * the 4 ms rate generator whose wrap pulses the level 7 timer interrupt) and
 * counter 0 in mode 0 (reload 16000: the watchdog refresh() re-arms every
 * tick); TCONTROL's WE bit (0x40) enables the watchdog -- the same bit as
 * the 2500 control register above, so the state is shared. Writing TCONTROL
 * clears the pending 8254 interrupt (the boot ROM clears it with a write of
 * 0, resuming the timer interrupts).
 *
 * The 4 ms tick reaches the CPU even while the SR masks level 7: musashi
 * treats a 0->7 IPL transition as an unmaskable exception, which is how the
 * AGS ROM's delay() works during early init (its refresh handler sits in the
 * level 7 autovector slot and reads TCONTROL to ack).
 *
 * Not modelled: BCD counting, the read-back command (SEL_READBACK), and the
 * TCONTROL clock-source selects S1/S0 and G2 -- no AGS code path ever
 * programs them, so the counters simply run at cycles_per_tick.
 */
/* Per-counter byte state: an NMI that programs another counter must not
 * disturb a read in progress. The watchdog refresh() rewrites counter 0's
 * control word on every level-7 tick, so a shared control word/sequence
 * made a two-byte read of another counter return the same byte twice
 * (0x3434 instead of 0x1234). */
static uint8_t count_byte_read(int c)
{
    uint8_t rw = (t.ctl[c] >> 4) & 3;
    uint16_t v = t.latched[c] ? t.latchval[c] : t.count[c];
    uint8_t b;

    switch (rw) {
    case 1:  b = (uint8_t)v; break;                           /* LSB only */
    case 2:  b = (uint8_t)(v >> 8); break;                    /* MSB only */
    default: b = (uint8_t)(t.rd_msb[c] ? v >> 8 : v);         /* LSB then MSB */
             t.rd_msb[c] ^= 1;
             break;
    }
    /* The latch is released after the last byte of the read sequence. */
    if (t.latched[c] && (rw != 3 || t.rd_msb[c] == 0))
        t.latched[c] = false;
    return b;
}

/* A completed 16-bit load: counter 0 arms the watchdog (mode 0 one-shot),
 * counter 2 in mode 2 becomes the rate generator that pulses the timer
 * interrupt; other counters just count down. The rate generator's period is
 * the value that was loaded -- sync() may advance the live count by the time
 * that elapsed since the last sync, but the reload value is what was written
 * (an 8254 reloads the initial value, not the current count). */
static void counter_load(int c)
{
    uint16_t loaded = t.count[c];
    sync();
    if (c == 0) {
        t.wd_armed = true;
    } else if (c == 2) {
        if (((t.ctl[c] >> 1) & 7) == 2)
            t.reload2 = loaded ? loaded : 0x10000u;
        else
            t.reload2 = 0;
        LOGD("timer", "AGS counter 2 <- %u (reload2 %u)", loaded, t.reload2);
    }
}

static void count_byte_write(int c, uint8_t v)
{
    uint8_t rw = (t.ctl[c] >> 4) & 3;

    switch (rw) {
    case 1:  /* LSB only */
        t.count[c] = (uint16_t)((t.count[c] & 0xff00u) | v);
        counter_load(c);
        break;
    case 2:  /* MSB only */
        t.count[c] = (uint16_t)((t.count[c] & 0x00ffu) | (uint16_t)v << 8);
        counter_load(c);
        break;
    default: /* LSB then MSB. The LSB waits in wr_lsb[c]: putting it into
              * the live count would let a sync() between the two writes
              * corrupt the load (measured: 79960 instead of 80000). */
        if (t.wr_msb[c]) {
            t.wr_msb[c] = 0;
            sync();
            t.count[c] = (uint16_t)((uint16_t)v << 8 | t.wr_lsb[c]);
            counter_load(c);
        } else {
            t.wr_lsb[c] = v;
            t.wr_msb[c] = 1;
        }
        break;
    }
}

static uint8_t ags_timer_read8(void *o, uint32_t off)
{
    (void)o;
    sync();
    switch (off) {
    case 0x00: case 0x01: case 0x02:
        return count_byte_read((int)off);
    case 0x03:
        return t.ctl8254;
    case 0x40:
        return t.control;       /* TCONTROL */
    default:
        return 0;
    }
}

static void ags_timer_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    switch (off) {
    case 0x00: case 0x01: case 0x02:
        count_byte_write((int)off, v);
        break;
    case 0x03:
        sync();
        t.ctl8254 = v;
        {
            int c = (v >> 6) & 3;
            if (((v >> 4) & 3) == 0) {
                /* counter latch command: freeze the count for the reads
                 * that follow, unless it is already frozen; the counter's
                 * own mode stays in ctl[c] */
                if (c < 3 && !t.latched[c]) {
                    t.latchval[c] = t.count[c];
                    t.latched[c] = true;
                }
            } else if (c < 3) {
                t.ctl[c] = v;
                t.rd_msb[c] = 0;   /* a new control word restarts the sequence */
                t.wr_msb[c] = 0;
                t.latched[c] = false;
            }
        }
        LOGD("timer", "AGS 8254 control <- %02x", v);
        break;
    case 0x40:
        sync();
        t.control = v;
        /* writing TCONTROL clears any existing IRQ from the 8254 */
        intc_clear(IRQ_LEVEL_TIMER);
        LOGD("timer", "AGS TCONTROL <- %02x", v);
        break;
    default:
        break;
    }
}

static const io_region ags_region = {
    .name = "ags-timer", .base = 0x02120000, .size = 0x80,
    .read8 = ags_timer_read8, .write8 = ags_timer_write8,
};

uint64_t timer_cycles_to_event(void)
{
    sync();
    uint64_t into = t.now() - t.last;          /* < one tick */
    uint64_t best = UINT64_MAX;
    if (t.reload2 && t.reload2 != 1) {
        uint64_t c = t.count[2] ? t.count[2] : 0x10000u;
        best = c * t.cycles_per_tick - into;
    }
    if (t.wd_armed && (t.control & 0x40)) {
        uint64_t w = (uint64_t)(t.count[0] ? t.count[0] : 1) * t.cycles_per_tick - into;
        if (w < best)
            best = w;
    }
    return best;
}

bool timer_advance(void)
{
    sync();
    bool r = t.reset_request;
    t.reset_request = false;
    return r;
}

void timer_reset(void)
{
    t.control = 0;
    t.count[0] = t.count[1] = t.count[2] = 0;
    t.reload2 = 0;
    t.wd_armed = false;
    t.reset_request = false;
    t.ctl8254 = 0;
    for (int i = 0; i < 3; i++) {
        t.ctl[i] = 0;
        t.rd_msb[i] = 0;
        t.wr_msb[i] = 0;
        t.wr_lsb[i] = 0;
        t.latched[i] = false;
    }
    if (t.now)
        t.last = t.now();
}

static const io_region region = {
    .name = "timer", .base = 0x02120040, .size = 0x40,
    .read8 = timer_read8, .write8 = timer_write8,
    .read16 = timer_read16, .write16 = timer_write16,
};

void timer_init(uint32_t cycles_per_tick, bool watchdog_reset, uint64_t (*now)(void))
{
    t.cycles_per_tick = cycles_per_tick ? cycles_per_tick : 1;
    t.watchdog_reset = watchdog_reset;
    t.watchdog_warned = false;
    t.now = now;
    timer_reset();
}

const io_region *timer_region(void) { return &region; }
const io_region *ags_timer_region(void) { return &ags_region; }

void timer_state(state *s)
{
    state_field(s, "timer_control", &t.control, sizeof t.control);
    state_field(s, "timer_count", t.count, sizeof t.count);
    state_field(s, "timer_reload2", &t.reload2, sizeof t.reload2);
    state_field(s, "timer_wd_armed", &t.wd_armed, sizeof t.wd_armed);
    state_field(s, "timer_8254ctl", &t.ctl8254, sizeof t.ctl8254);
    state_field(s, "timer_8254ctlper", t.ctl, sizeof t.ctl);
    state_field(s, "timer_8254rdmsb", t.rd_msb, sizeof t.rd_msb);
    state_field(s, "timer_8254wrmsb", t.wr_msb, sizeof t.wr_msb);
    state_field(s, "timer_8254wrlsb", t.wr_lsb, sizeof t.wr_lsb);
    state_field(s, "timer_latched", t.latched, sizeof t.latched);
    state_field(s, "timer_latchval", t.latchval, sizeof t.latchval);
    state_field(s, "timer_last", &t.last, sizeof t.last);
}

void timer_info(FILE *fp)
{
    sync();
    fprintf(fp, "timer: control=%02x  c0 (watchdog)=%u%s  c1=%u  c2=%u/%u%s\n", t.control,
            t.count[0], t.wd_armed ? " armed" : "", t.count[1], t.count[2], t.reload2,
            t.reload2 == 1 ? " (NMI off)" : "");
    if (t.ctl8254)
        fprintf(fp, "  8254 (AGS view): control=%02x  ctl0=%02x ctl1=%02x ctl2=%02x\n",
                t.ctl8254, t.ctl[0], t.ctl[1], t.ctl[2]);
}
