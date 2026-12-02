/*
 * System timer, ported from legacy/timer.pas. Region 0x02120040, 0x40 bytes:
 *
 *   +0x00 (byte)  control. Bit 0x40 enables the watchdog (counter 0).
 *   +0x10 (word)  counter 0 limit: watchdog. Writing restarts the count.
 *   +0x20 (word)  counter 1 limit: one-shot, level 7 interrupt on expiry.
 *   +0x30 (word)  counter 2 limit: periodic, level 7 interrupt on expiry.
 *   Reading a counter's word returns its current count.
 *
 * Counters count UP from 0 and expire when count > limit. A limit of 0
 * disables the counter; a limit of 1 expires without an interrupt. All of
 * this is the original's model and is NOT yet verified against hardware:
 * IOS 11.0 reports "Clock hardware returned bad residual", which points at
 * these semantics (to be revisited in phase 2).
 *
 * The original advanced the counters by a count of memory accesses. Here
 * they advance by CPU cycles / cycles_per_tick.
 */
#include "timer.h"
#include "../intc.h"

static struct {
    uint8_t  control;
    uint16_t limit[3];
    uint16_t count[3];
    uint32_t cycles_per_tick;
    uint64_t cycle_acc;
    bool     watchdog_reset;
    bool     watchdog_warned;
} t;

static uint8_t timer_read8(void *o, uint32_t off)
{
    (void)o;
    return off == 0 ? t.control : 0;
}

static void timer_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    if (off == 0) {
        LOGD("timer", "control <- %02x", v);
        t.control = v;
    }
}

static uint16_t timer_read16(void *o, uint32_t off)
{
    (void)o;
    switch (off) {
    case 0x10: return t.count[0];
    case 0x20: return t.count[1];
    case 0x30: return t.count[2];
    default:   return 0;
    }
}

static void timer_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    int n;
    switch (off) {
    case 0x10: n = 0; break;
    case 0x20: n = 1; break;
    case 0x30: n = 2; break;
    default:   return;
    }
    if (n != 0 || v != t.limit[0])
        LOGD("timer", "counter %d limit <- %u", n, v);
    t.limit[n] = v;
    t.count[n] = 0;
}

bool timer_advance(uint64_t cycles)
{
    bool reset = false;

    t.cycle_acc += cycles;
    uint64_t ticks = t.cycle_acc / t.cycles_per_tick;
    if (!ticks)
        return false;
    t.cycle_acc -= ticks * t.cycles_per_tick;
    /* the original added the elapsed amount to 16-bit counters (wrapping) */
    uint16_t d = (uint16_t)(ticks > 0xffff ? 0xffff : ticks);

    for (int n = 0; n < 3; n++)
        if (t.limit[n])
            t.count[n] = (uint16_t)(t.count[n] + d);

    if (t.count[0] > t.limit[0]) {
        t.count[0] = 0;
        t.limit[0] = 0;
        if (t.control & 0x40) {
            if (t.watchdog_reset) {
                LOGW("timer", "watchdog expired: resetting the board");
                reset = true;
            } else if (!t.watchdog_warned) {
                LOGW("timer", "watchdog expired (ignored; use --watchdog to reset)");
                t.watchdog_warned = true;
            }
        }
    }
    if (t.count[1] > t.limit[1]) {
        if (t.limit[1] != 1)
            intc_pulse(IRQ_LEVEL_TIMER);
        t.count[1] = 0;
        t.limit[1] = 0;
    }
    if (t.count[2] > t.limit[2]) {
        if (t.limit[2] != 1)
            intc_pulse(IRQ_LEVEL_TIMER);
        t.count[2] = 0;
    }
    return reset;
}

void timer_reset(void)
{
    t.control = 0;
    for (int n = 0; n < 3; n++)
        t.limit[n] = t.count[n] = 0;
    t.cycle_acc = 0;
}

static const io_region region = {
    .name = "timer", .base = 0x02120040, .size = 0x40,
    .read8 = timer_read8, .write8 = timer_write8,
    .read16 = timer_read16, .write16 = timer_write16,
};

void timer_init(uint32_t cycles_per_tick, bool watchdog_reset)
{
    t.cycles_per_tick = cycles_per_tick ? cycles_per_tick : 1;
    t.watchdog_reset = watchdog_reset;
    t.watchdog_warned = false;
    timer_reset();
}

const io_region *timer_region(void) { return &region; }
