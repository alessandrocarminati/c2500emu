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
 */
#include "timer.h"
#include "../intc.h"
#include "../state.h"

static struct {
    uint8_t  control;
    uint16_t count[3];
    uint32_t reload2;          /* counter 2 period, 0 = not started */
    bool     wd_armed;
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

    /* counter 0: watchdog, one-shot (8254 mode 0), keeps counting after 0 */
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
    t.count[0] = (uint16_t)(t.count[0] - ticks);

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

void timer_state(state *s)
{
    state_field(s, "timer_control", &t.control, sizeof t.control);
    state_field(s, "timer_count", t.count, sizeof t.count);
    state_field(s, "timer_reload2", &t.reload2, sizeof t.reload2);
    state_field(s, "timer_wd_armed", &t.wd_armed, sizeof t.wd_armed);
    state_field(s, "timer_last", &t.last, sizeof t.last);
}

void timer_info(FILE *fp)
{
    sync();
    fprintf(fp, "timer: control=%02x  c0 (watchdog)=%u%s  c1=%u  c2=%u/%u%s\n", t.control,
            t.count[0], t.wd_armed ? " armed" : "", t.count[1], t.count[2], t.reload2,
            t.reload2 == 1 ? " (NMI off)" : "");
}
