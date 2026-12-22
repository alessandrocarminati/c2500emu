/* Firmware-free regressions through the AGS 8254 register file: per-counter
 * byte state, latch release and split 16-bit loads. Only the timer's own
 * dependencies (intc pulses, snapshot describer, console logging hook) are
 * replaced; the clock is supplied through timer_init. */
#include <stdio.h>
#include <stdlib.h>
#include "dev/timer.h"
#include "intc.h"
#include "state.h"

bool console_is_raw(void) { return false; }

static unsigned pulses, clears;
static uint64_t now_cycles;

void intc_pulse(int level) { (void)level; pulses++; }
void intc_clear(int level) { (void)level; clears++; }
void state_field(state *s, const char *tag, void *p, size_t len)
{
    (void)s; (void)tag; (void)p; (void)len;
}

static uint64_t fake_now(void) { return now_cycles; }

/* One cycle per tick: the count is the cycle count. */
#define CPT 1u

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); \
        return false; \
    } \
} while (0)

/* Control words (boot/i8254.h): SEL counter c in bits 7-6, RW in 5-4, mode
 * in 3-1. RW=0 selects the counter latch command. */
enum { CTL_C0_LSBMSB_MODE0 = 0x30, CTL_C2_LSBMSB_MODE0 = 0xB0,
       CTL_C2_LSBMSB_MODE2 = 0xB4, LATCH_C0 = 0x00, LATCH_C2 = 0x80 };

static const io_region *r;

#define CTL(v)  r->write8(r->opaque, 0x03, (v))
#define PUT(c, v) do { \
    r->write8(r->opaque, (c), (uint8_t)(v)); \
    r->write8(r->opaque, (c), (uint8_t)((v) >> 8)); \
} while (0)
#define GET(c)  r->read8(r->opaque, (c))

static void setup(void)
{
    pulses = clears = 0;
    now_cycles = 0;
    timer_init(CPT, false, fake_now);
}

/* Latching two counters and reading their bytes alternately: a control word
 * or a byte sequence belonging to one counter must not disturb the other.
 * With the old shared control word/sequence the second counter's first read
 * returned its MSB instead of its LSB (0x56 instead of 0x78). */
static bool test_interleaved_read(void)
{
    setup();
    CTL(CTL_C0_LSBMSB_MODE0); PUT(0, 0x1234);
    CTL(CTL_C2_LSBMSB_MODE0); PUT(2, 0x5678);
    CTL(LATCH_C0);
    CTL(LATCH_C2);
    now_cycles += 0x100;          /* the live counts move; the latches hold */
    REQUIRE(GET(0) == 0x34);      /* counter 0 LSB */
    REQUIRE(GET(2) == 0x78);      /* counter 2 LSB */
    REQUIRE(GET(0) == 0x12);      /* counter 0 MSB */
    REQUIRE(GET(2) == 0x56);      /* counter 2 MSB */
    return true;
}

/* After a latched pair the reads must return the live count, not the frozen
 * one: the latch is released after its last byte. */
static bool test_latch_release(void)
{
    setup();
    CTL(CTL_C0_LSBMSB_MODE0); PUT(0, 0x1234);
    CTL(LATCH_C0);
    now_cycles += 0x40;           /* the live count moves to 0x11f4 */
    REQUIRE(GET(0) == 0x34);      /* latched LSB */
    REQUIRE(GET(0) == 0x12);      /* latched MSB */
    REQUIRE(GET(0) == 0xf4);      /* live LSB */
    REQUIRE(GET(0) == 0x11);      /* live MSB */
    return true;
}

/* A split load keeps its value even when the clock advances between the LSB
 * and the MSB: the LSB waits outside the live count, and the rate generator
 * reloads exactly the loaded value. */
static bool test_split_load(void)
{
    setup();
    CTL(CTL_C2_LSBMSB_MODE2);
    r->write8(r->opaque, 2, 0x34);    /* LSB of 0x1234 */
    now_cycles += 0x28;               /* 40 ticks between the two writes */
    timer_advance();
    r->write8(r->opaque, 2, 0x12);    /* MSB: the load must stay exact */
    REQUIRE(timer_cycles_to_event() == 0x1234);
    now_cycles += 0x1234;
    timer_advance();
    REQUIRE(pulses == 1);             /* one period, exactly */
    return true;
}

int main(void)
{
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "interleaved-read", test_interleaved_read },
        { "latch-release", test_latch_release },
        { "split-load", test_split_load }
    };
    unsigned passed = 0, failed = 0;
    log_verbosity = LOG_ERROR;
    r = ags_timer_region();
    if (!r) {
        fprintf(stderr, "FAIL ags-timer-unit:fixture\n");
        failed++;
    }
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        bool okay = tests[i].run();
        printf("%s ags-timer-unit:%s\n", okay ? "PASS" : "FAIL", tests[i].name);
        if (okay) passed++; else failed++;
    }
    printf("ags_timer_unit: %u passed, %u failed, 0 skipped\n", passed, failed);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}