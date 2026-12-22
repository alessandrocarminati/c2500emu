/*
 * Idle detection ("idle PC", found automatically).
 *
 * IOS has no halt instruction in its idle path: the scheduler
 * loops over its run queues for ever, and an
 * idle router spends its whole time doing so until the next interrupt
 * changes something. Emulating that loop costs host CPU for nothing.
 *
 * 1. Profile. A few seconds after reset, count the instructions executed
 *    over a short window (interrupts enabled only). Every instruction of
 *    the scheduler loop body runs once per pass, so they form the largest
 *    group of PCs with the same count; each also always runs with the same
 *    stack pointer. The first PC of that group becomes the candidate.
 * 2. Validate. Over a second window, time the passes between two hits of
 *    the candidate (same SP) and hash the data addresses each pass
 *    touches. An idle scheduler touches the same addresses every pass. A
 *    loop doing work (a copy, a checksum) walks through memory, and a pure
 *    register delay loop touches no memory: both are rejected, since
 *    skipping time in them would slow IOS down instead of saving work.
 * 3. Run. A pass that touches exactly the same addresses as one of the
 *    last eight found nothing to do (the idle loop can alternate between a
 *    few shapes, e.g. checking queues on every other pass); after two such passes the machine is told to
 *    skip to the next interrupt (the 4 ms system tick). A process that
 *    ran, an interrupt or an expired timer changes the set and resets the
 *    streak. (Pass length is no measure: it grows with the number of
 *    processes IOS has created.) Skips are refused while
 *    interrupts are masked or a device has a timed event pending
 *    (machine.c).
 *
 * The emulated clock stays exact: skipped time is simply time in which
 * IOS would have found nothing to do. With --realtime the run loop then
 * sleeps until the wall clock catches up, which is the saving.
 *
 * Boot has two phases: the boot ROM (System Bootstrap, and RXBOOT, itself
 * a small IOS with its own scheduler loop) loads the system image and
 * jumps to it. The search must find the final system's loop, so when the
 * configuration register's boot field (2-F) says an image is booted, it
 * waits until the CPU runs outside the boot ROM and never accepts a ROM
 * address. With boot field 0 (rommon) or 1 (RXBOOT) the ROM is the final
 * system. "idle find" surveys wherever the CPU is, as asked.
 *
 * A failed attempt is retried later; a reset (reload) or restored snapshot
 * starts again from step 1, and so does a locked loop that has not run at
 * all for 5 s (the boot ROM's loop, once IOS has started without a reset).
 */
#include <stdlib.h>
#include <string.h>
#include "idle.h"
#include "common.h"
#include "cpu/musashi/m68k.h"
#include "bus.h"
#include "dev/nvram.h"
#include "dev/ags_sysctl.h"
#include "machine.h"

bool     idle_profiling;
uint32_t idle_watch_pc = 0xffffffffu;
bool     idle_mem_watch;
bool     idle_skip_pending;

enum { ST_OFF, ST_WAIT, ST_PROFILE, ST_VALIDATE, ST_LOCKED };

#define PROF_SLOTS  16384u            /* power of two */
#define MIN_PASSES  20u
#define MAX_PASSES  4096u
#define STREAK      2
#define RECENT      8         /* a pass "repeats" if it matches one of these */

struct prof { uint32_t pc, sp, count; bool sp_varies; };

static struct prof prof[PROF_SLOTS];
static uint32_t    pass_len[MAX_PASSES];

static struct {
    int      st;
    bool     enabled;         /* skipping allowed (--idle / "idle on") */
    bool     manual;          /* --idle-pc / "idle pc": validate that PC, never search */
    uint32_t manual_pc;
    bool     survey;          /* "idle find": report the result */
    bool     sp_known;
    bool     rom_final;       /* boot field 0/1: the boot ROM is the final system */
    bool     in_image;        /* the system image has been entered since reset */
    uint64_t (*now)(void);
    uint32_t hz;
    uint64_t t_next;          /* WAIT: when to profile; PROFILE/VALIDATE: window end */
    unsigned attempts;

    uint32_t pc, sp;          /* candidate / locked loop */
    uint64_t last_hit;
    bool     have_last;

    /* validation */
    uint32_t hash;
    bool     pass_memory, pass_outside_stack;
    unsigned n_pass, n_same, n_memory;

    /* running */
    uint32_t pass;            /* cycles of an empty pass */
    uint32_t recent[RECENT];  /* address hashes of the last passes */
    unsigned recent_pos;
    uint64_t last_seen;       /* last hit of the loop (any pass) */
    int      streak;
    uint64_t skips, skipped, refused, locked_at, hits;
} s;

static void enter(int st, uint64_t now)
{
    s.st = st;
    idle_profiling = st == ST_PROFILE;
    idle_mem_watch = st == ST_VALIDATE || st == ST_LOCKED;
    idle_watch_pc = (st == ST_VALIDATE || st == ST_LOCKED) ? s.pc : 0xffffffffu;
    s.have_last = false;
    s.streak = 0;
    switch (st) {
    case ST_WAIT:     s.t_next = now + (uint64_t)s.hz * (s.attempts ? 2 : 3); break;
    case ST_PROFILE:  memset(prof, 0, sizeof prof); s.t_next = now + s.hz / 20; break;
    case ST_VALIDATE: s.n_pass = s.n_same = s.n_memory = 0; s.hash = 0;
                      memset(s.recent, 0, sizeof s.recent);
                      s.pass_memory = s.pass_outside_stack = false;
                      s.t_next = now + s.hz / 20; break;
    default: break;
    }
}

void idle_init(bool enabled, uint32_t pc, uint64_t (*clock)(void), uint32_t cpu_hz)
{
    memset(&s, 0, sizeof s);
    s.now = clock;
    s.hz = cpu_hz;
    s.enabled = enabled;
    s.manual = pc != 0;
    s.manual_pc = pc;
    idle_reset();
}

static bool in_rom(uint32_t pc) { return (pc >> 24) == (ROM_BASE >> 24); }

void idle_reset(void)
{
    idle_skip_pending = false;
    if (machine_platform() == PLATFORM_AGS) {
        /* AGS: boot field 0 stays in the ROM monitor (the final system);
         * 1 and above start the PROM1 system image, so the search waits for
         * the image instead of learning the ROM's loop. No --confreg means
         * confreg 0xffff (no autoboot): confinit 0, boot field 0. */
        s.rom_final = (ags_sysctl_confreg() & 0xf) == 0;
    } else {
        int cr = nvram_confreg();
        if (cr < 0)
            cr = 0x0101;                   /* the boot ROM's default */
        s.rom_final = (cr & 0xf) <= 1;
    }
    s.in_image = false;
    s.attempts = 0;
    enter(s.enabled || s.survey ? ST_WAIT : ST_OFF, s.now());
}

static void start_validate(uint32_t pc, uint64_t t)
{
    s.pc = pc;
    s.sp_known = false;                /* learnt from the first hit */
    enter(ST_VALIDATE, t);
}

void idle_survey(void)
{
    s.survey = true;
    s.manual = false;
    s.attempts = 0;
    enter(ST_PROFILE, s.now());
}

void idle_set_pc(uint32_t pc)
{
    s.manual = true;
    s.manual_pc = pc;
    s.attempts = 0;
    if (s.enabled)
        start_validate(pc, s.now());
}

void idle_enable(bool on)
{
    s.enabled = on;
    s.attempts = 0;
    if (!on)
        enter(ST_OFF, s.now());
    else if (s.st == ST_OFF) {
        if (s.manual)
            start_validate(s.manual_pc, s.now());
        else if (s.pass)                   /* found earlier, e.g. by "idle find" */
            start_validate(s.pc, s.now());
        else
            enter(ST_WAIT, s.now());
    }
}

static uint32_t cur_sp(void) { return m68k_get_reg(NULL, M68K_REG_A7); }
static bool ints_enabled(void) { return (m68k_get_reg(NULL, M68K_REG_SR) & 0x700) == 0; }

/* ---- step 1: profile ------------------------------------------------------ */

void idle_profile(uint32_t pc)
{
    if (!ints_enabled() || (!s.rom_final && !s.survey && in_rom(pc)))
        return;
    uint32_t sp = cur_sp();
    uint32_t h = (pc * 2654435761u) >> 18;
    for (unsigned i = 0; i < PROF_SLOTS; i++) {
        struct prof *p = &prof[(h + i) & (PROF_SLOTS - 1)];
        if (p->count == 0) {
            p->pc = pc;
            p->sp = sp;
            p->count = 1;
            return;
        }
        if (p->pc == pc) {
            p->count++;
            if (p->sp != sp)
                p->sp_varies = true;
            return;
        }
    }
}

static int cmp_count(const void *a, const void *b)
{
    const struct prof *x = a, *y = b;
    if (x->count != y->count)
        return x->count < y->count ? 1 : -1;
    return x->pc < y->pc ? -1 : x->pc > y->pc;
}

/* The largest group of PCs with the same count (±1: the window cuts a pass)
 * and a fixed SP. Returns false if nothing looks like a loop. */
static bool pick_candidate(void)
{
    static struct prof c[PROF_SLOTS];
    unsigned n = 0;
    for (unsigned i = 0; i < PROF_SLOTS; i++)
        if (prof[i].count >= MIN_PASSES && !prof[i].sp_varies)
            c[n++] = prof[i];
    if (n == 0)
        return false;
    qsort(c, n, sizeof c[0], cmp_count);
    unsigned best = 0, best_n = 0;
    for (unsigned i = 0; i < n;) {
        unsigned j = i;
        while (j < n && c[i].count - c[j].count <= 1)
            j++;
        if (j - i > best_n) {
            best_n = j - i;
            best = i;
        }
        i = j;
    }
    if (best_n < 8)                    /* a loop of a few instructions: not the scheduler */
        return false;
    uint32_t pc = c[best].pc;          /* lowest address of the group */
    uint32_t sp = c[best].sp;
    for (unsigned i = best; i < best + best_n; i++)
        if (c[i].pc < pc) {
            pc = c[i].pc;
            sp = c[i].sp;
        }
    s.pc = pc;
    s.sp = sp;
    s.sp_known = true;
    LOGD("idle", "candidate loop at %08x (sp %08x): %u instructions, %u passes in 50 ms",
         pc, sp, best_n, c[best].count);
    return true;
}

/* Does this pass touch the same addresses as one of the last RECENT? Then
 * remember it. */
static bool repeats(uint32_t h)
{
    bool same = false;
    for (unsigned i = 0; i < RECENT; i++)
        if (s.recent[i] == h)
            same = true;
    s.recent[s.recent_pos++ % RECENT] = h;
    return same;
}

/* ---- step 2: validate ----------------------------------------------------- */

void idle_mem(uint32_t addr)
{
    s.hash = (s.hash ^ addr) * 16777619u;
    s.pass_memory = true;
    if (addr - (s.sp - 0x1000) > 0x2000)
        s.pass_outside_stack = true;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static bool validate(void)
{
    if (s.n_pass < MIN_PASSES) {
        LOGD("idle", "%08x: %u passes, too few", s.pc, s.n_pass);
        return false;
    }
    if (s.n_same * 10 < s.n_pass * 8 || s.n_memory * 10 < s.n_pass * 8) {
        LOGD("idle", "%08x: not an idle loop (%u passes, %u repeat their accesses, "
             "%u read memory)", s.pc, s.n_pass, s.n_same, s.n_memory);
        return false;
    }
    unsigned n = s.n_pass < MAX_PASSES ? s.n_pass : MAX_PASSES;
    qsort(pass_len, n, sizeof pass_len[0], cmp_u32);
    s.pass = pass_len[n / 2];
    return true;
}

/* ---- step 3: run ---------------------------------------------------------- */

void idle_hit(void)
{
    if (!s.sp_known) {                 /* given by hand: take the scheduler's SP */
        if (!ints_enabled())
            return;
        s.sp = cur_sp();
        s.sp_known = true;
    }
    if (cur_sp() != s.sp)              /* same code, another context */
        return;
    uint64_t t = s.now();
    uint64_t d = s.have_last ? t - s.last_hit : 0;
    bool had = s.have_last;
    s.last_hit = t;
    s.have_last = true;

    if (s.st == ST_VALIDATE) {
        if (!had)
            goto next_pass;
        if (s.n_pass < MAX_PASSES)
            pass_len[s.n_pass] = d > 0xffffffffu ? 0xffffffffu : (uint32_t)d;
        s.n_pass++;
        if (repeats(s.hash))
            s.n_same++;
        if (s.pass_memory && s.pass_outside_stack)
            s.n_memory++;
next_pass:
        s.hash = 0;
        s.pass_memory = s.pass_outside_stack = false;
        return;
    }

    /* An empty pass repeats the previous one exactly: the same addresses
     * read and written. A process that ran, an interrupt or a timer that
     * expired in between changes the set. */
    s.hits++;
    bool same = repeats(s.hash) && had && ints_enabled();
    s.last_seen = t;
    s.hash = 0;
    if (!same) {
        s.streak = 0;
        return;
    }
    if (++s.streak >= STREAK) {
        s.streak = 0;
        s.have_last = false;           /* the pass after the skip is not "empty" */
        idle_skip_pending = true;
        m68k_end_timeslice();
    }
}

void idle_skipped(uint64_t cycles)
{
    if (cycles) {
        s.skips++;
        s.skipped += cycles;
    } else {
        s.refused++;
    }
}

/* ---- state machine, driven from the run loop ------------------------------ */

static void failed(uint64_t t)
{
    s.attempts++;
    if (s.survey && s.attempts >= 5) {
        LOGI("idle", "survey: no idle loop found in 5 attempts; is the router idle?");
        s.survey = false;
        if (!s.enabled) {
            enter(ST_OFF, t);
            return;
        }
    }
    enter(ST_WAIT, t);
}

void idle_poll(void)
{
    if (s.st == ST_OFF)
        return;
    uint64_t t = s.now();
    if (s.st == ST_WAIT && s.survey && s.attempts == 0)
        s.t_next = t;                  /* "idle find": no start-up delay */
    if (s.st == ST_WAIT && !s.rom_final && !s.survey && !s.in_image) {
        /* first phase: wait for the boot ROM to start the system image */
        if (in_rom(m68k_get_reg(NULL, M68K_REG_PC)))
            return;
        s.in_image = true;
        s.t_next = t + 3ull * s.hz;
        LOGD("idle", "system image running: searching its idle loop in 3 s");
        return;
    }
    if (s.st == ST_LOCKED && t - s.last_seen > 5ull * s.hz) {
        LOGI("idle", "loop at %08x no longer runs: looking for IOS's idle loop again", s.pc);
        s.attempts = 0;
        enter(ST_WAIT, t);
        return;
    }
    if (s.st == ST_LOCKED) {
        static uint64_t next_report, last_skipped, last_refused, last_skips, last_hits;
        if (log_verbosity >= LOG_DEBUG && t >= next_report) {
            if (next_report)
                LOGD("idle", "last 10 s: %.1f%% skipped in %llu skips (%.1f passes each), "
                     "%llu refused",
                     100.0 * (double)(s.skipped - last_skipped) / (10.0 * s.hz),
                     (unsigned long long)(s.skips - last_skips),
                     s.skips > last_skips ? (double)(s.hits - last_hits) / (double)(s.skips - last_skips) : 0.0,
                     (unsigned long long)(s.refused - last_refused));
            last_hits = s.hits;
            last_skipped = s.skipped;
            last_skips = s.skips;
            last_refused = s.refused;
            next_report = t + 10ull * s.hz;
        }
        return;
    }
    if (t < s.t_next)
        return;
    switch (s.st) {
    case ST_WAIT:
        if (s.manual)
            start_validate(s.manual_pc, t);
        else
            enter(ST_PROFILE, t);
        break;
    case ST_PROFILE:
        if (pick_candidate()) {
            enter(ST_VALIDATE, t);
        } else {
            failed(t);
        }
        break;
    case ST_VALIDATE:
        if (validate()) {
            if (s.survey)
                LOGI("idle", "survey: idle PC is 0x%08x (empty pass %u cycles); "
                     "--idle-pc 0x%08x or \"idle pc %08x\" uses it without searching",
                     s.pc, s.pass, s.pc, s.pc);
            s.survey = false;
            if (!s.enabled) {
                enter(ST_OFF, t);
                LOGI("idle", "skipping is off (\"idle on\" or --idle on to use it)");
                break;
            }
            enter(ST_LOCKED, t);
            s.locked_at = s.last_seen = t;
            s.skips = s.skipped = s.refused = 0;
            if (s.manual)
                LOGI("idle", "using the given idle loop at %08x (empty pass %u cycles): "
                     "idle time is skipped", s.pc, s.pass);
            else
                LOGI("idle", "%s idle loop found at %08x (empty pass %u cycles): idle time is "
                     "skipped; --idle-pc 0x%08x skips the search next time",
                     s.rom_final ? "boot ROM" : "IOS", s.pc, s.pass, s.pc);
        } else {
            if (s.manual)
                LOGD("idle", "%08x does not behave as an idle loop yet; retrying", s.pc);
            failed(t);
        }
        break;
    default:
        break;
    }
}

void idle_info(FILE *fp)
{
    static const char *st[] = { "off", "waiting", "profiling", "validating", "locked" };
    fprintf(fp, "idle:  %s", st[s.st]);
    if (s.st == ST_LOCKED) {
        uint64_t span = s.now() - s.locked_at;
        fprintf(fp, " at %08x (sp %08x, empty pass %u cycles), %llu skips, %.1f%% of time skipped",
                s.pc, s.sp, s.pass, (unsigned long long)s.skips,
                span ? 100.0 * (double)s.skipped / (double)span : 0.0);
    } else if (s.st == ST_WAIT && !s.rom_final && !s.in_image && !s.survey) {
        fprintf(fp, " for the system image to start (boot ROM still running)");
    } else if (s.st != ST_OFF) {
        fprintf(fp, " (%u failed attempts)", s.attempts);
    }
    if (s.manual)
        fprintf(fp, ", PC given: %08x", s.manual_pc);
    else if (s.pass)
        fprintf(fp, ", last found: %08x (--idle-pc 0x%08x)", s.pc, s.pc);
    if (s.survey)
        fprintf(fp, ", survey pending");
    fputc('\n', fp);
}
