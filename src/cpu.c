/*
 * Musashi <-> board glue: memory callbacks, bus errors, instruction hook.
 */
#include <string.h>
#include <strings.h>
#include "idle.h"
#include "cpu.h"
#include "bus.h"
#include "machine.h"
#include "dev/sysctl.h"
#include "cpu/musashi/m68k.h"
#include "state.h"
#include <stdlib.h>

/* CPU type per board: the 2500 has a 68EC030 and IOS runs with
 * its instruction cache (fetch32 below). The AGS variants: CSC1 = 68000,
 * CSC2 "68020 @ 12MHz" / CSC3 "68020 @ 30 MHz", CSC4 = 68EC040 @ 25 MHz.
 * GS 8.0(9) enables the 68020's instruction cache at boot -- the log says
 * `instruction cache enabled` -- and fetch32 below models it; cacr starts
 * at 0 (off, reads straight through) until the guest writes it. A CSC4 still
 * needs the 68040 cache model (ICACHE_040/DCACHE_040 in CACR) and the
 * bus-error PC fixup -- no CSC4 ROM exists to verify against. */
static unsigned int cpu_type = M68K_CPU_TYPE_68EC030;
#define MAX_BP   64

static bool     in_execute;
/* True while raise_bus_error is delivering a bus error (musashi is building
 * the exception frame). A fault re-entering raise_bus_error then is a nested
 * bus error -- a double bus fault -- and halts the CPU instead of recursing. */
static bool     berr_in_flight;
static bool     dev_fault_pending;
static uint32_t dev_fault_addr;
static uint64_t n_insn, n_berr;

static FILE    *trace_fp;
static uint64_t trace_start;

#define MAX_WATCH 16
#define HISTORY   64

static struct watch {
    bool     used;
    uint32_t lo, hi;
    unsigned flags;
} watch[MAX_WATCH];
static int      n_watch;          /* slots in use */
static bool     watch_stop;
static char     watch_desc[192];

static void watch_check(uint32_t a, int size, bool write, uint32_t v)
{
    for (int i = 0; i < MAX_WATCH; i++) {
        struct watch *w = &watch[i];
        if (!w->used || !(w->flags & (write ? WATCH_W : WATCH_R)))
            continue;
        if (a < w->hi && a + (uint32_t)size > w->lo) {
            char msg[128];
            snprintf(msg, sizeof msg, "%s%d %08x %s %0*x at pc %08x", write ? "write" : "read",
                     size * 8, a, write ? "<-" : "->", size * 2, v, m68k_get_reg(NULL, M68K_REG_PPC));
            if (w->flags & WATCH_STOP) {
                if (!watch_stop) {
                    snprintf(watch_desc, sizeof watch_desc, "watchpoint %d: %s", i + 1, msg);
                    watch_stop = true;
                    m68k_end_timeslice();   /* stop once this instruction completes */
                }
            } else {
                LOGI("watch", "%s", msg);
            }
            return;
        }
    }
}

static struct { bool used; uint32_t pc; } bp[MAX_BP];
static int      n_bp;             /* slots in use */
static bool     bp_enabled = true;
static bool     bp_hit;
static uint32_t bp_pc;
static bool     bp_skip_once;   /* resume past the breakpoint we stopped on */

static uint32_t history[HISTORY];
static unsigned hist_pos;

/* ---- bus errors ----------------------------------------------------------- */

static void raise_bus_error(uint32_t addr, int size, bool write, bool fetch, bool decode)
{
    n_berr++;
    /* only address-decode faults set the status bit; a device-requested
     * fault (sysctl reg0 trigger) must leave reg0 = 0xC200 for the ROM test */
    if (decode)
        sysctl_note_bus_error();
    if (!in_execute)
        return;

    /* A fault re-entering raise_bus_error while a bus error is still being
     * delivered (musashi is writing the exception frame) is a double bus
     * fault. Musashi's own guard halts it with a read of 0x00ffff01, but that
     * read faults too and re-enters here -- unbounded recursion, stack
     * overflow, SIGSEGV. Halt the CPU instead (exit 3). */
    if (berr_in_flight) {
        LOGW("cpu", "bus error at %08x while delivering a bus error: "
             "double bus fault, halting", addr);
        m68k_pulse_halt();
        m68k_stop_before_next();
        return;
    }

    uint32_t ppc = m68k_get_reg(NULL, M68K_REG_PPC);
    bool super = (m68k_get_reg(NULL, M68K_REG_SR) & 0x2000) != 0;
    char tmp[128];
    uint32_t len = m68k_disassemble(tmp, ppc, cpu_type);

    /* 68030 special status word */
    uint32_t ssw = super ? (fetch ? 6 : 5) : (fetch ? 2 : 1);   /* FC2-0 */
    ssw |= size == 1 ? 0x10 : size == 2 ? 0x20 : 0x00;           /* SIZE */
    if (!write)
        ssw |= 0x40;                                             /* RW: read */
    ssw |= fetch ? 0x1000 : 0x0100;                              /* RB / DF */

    LOGD("cpu", "bus error: %s%d %08x at pc %08x (%s)", write ? "write" : "read",
         size * 8, addr, ppc, tmp);
    berr_in_flight = true;
    m68k_set_bus_fault(addr, ssw, ppc + len);
    m68k_pulse_bus_error();   /* longjmps back into m68k_execute */
}

void cpu_signal_bus_error(uint32_t addr)
{
    dev_fault_pending = true;
    dev_fault_addr = addr;
}

static inline uint32_t do_read(uint32_t a, int size, bool fetch)
{
    bus_fault f = { 0 };
    uint32_t v = bus_read(a, size, &f);
    if (f.faulted)
        raise_bus_error(f.addr, size, false, fetch, true);
    if (n_watch && !fetch)
        watch_check(a, size, false, v);
    if (idle_mem_watch && !fetch)
        idle_mem(a);
    return v;
}

static inline void do_write(uint32_t a, int size, uint32_t v)
{
    bus_fault f = { 0 };
    if (n_watch)
        watch_check(a, size, true, v);
    if (idle_mem_watch)
        idle_mem(a);
    bus_write(a, size, v, &f);
    if (f.faulted) {
        raise_bus_error(f.addr, size, true, false, true);
    } else if (dev_fault_pending) {
        dev_fault_pending = false;
        raise_bus_error(dev_fault_addr, size, true, false, false);
    }
}

unsigned int m68k_read_memory_8(unsigned int a)   { return do_read(a, 1, false); }
unsigned int m68k_read_memory_16(unsigned int a)  { return do_read(a, 2, false); }
unsigned int m68k_read_memory_32(unsigned int a)  { return do_read(a, 4, false); }
/* ---- 68030 instruction cache ----------------------------------------------
 * 256 bytes: 16 lines of 4 longwords, indexed by A7-A4, tagged by A31-A8,
 * one valid bit per longword. Function codes are not part of the tag here.
 * Needed because IOS probes the flash chips it is running from: while a chip
 * is in read-identifier mode, the probe loop must come from the cache.
 *
 * CACR bits used: 0 EI enable, 1 FI freeze, 2 CEI clear entry (CAAR),
 * 3 CI clear all, 4 IBE burst fill (whole line on a miss).
 */
#define CACR_EI  0x01
#define CACR_FI  0x02
#define CACR_CEI 0x04
#define CACR_CI  0x08
#define CACR_IBE 0x10

static struct icache_line {
    uint32_t tag;
    uint8_t  valid;
    uint32_t data[4];
} icache[16];
static uint32_t cacr;
static uint64_t ic_hits, ic_misses;

static void icache_flush(void)
{
    for (int i = 0; i < 16; i++)
        icache[i].valid = 0;
}

void m68k_cacr_written(unsigned int value)
{
    if (value & CACR_CI)
        icache_flush();
    if (value & CACR_CEI) {
        uint32_t caar = m68k_get_reg(NULL, M68K_REG_CAAR);
        struct icache_line *l = &icache[(caar >> 4) & 15];
        if (l->tag == caar >> 8)
            l->valid &= (uint8_t)~(1u << ((caar >> 2) & 3));
    }
    if ((value ^ cacr) & CACR_EI)
        LOGD("cpu", "instruction cache %s", value & CACR_EI ? "enabled" : "disabled");
    cacr = value & 0xff13;
    /* the clear bits always read back as zero */
    m68k_set_reg(M68K_REG_CACR, value & 0xff13);
}

static uint32_t fetch32(uint32_t a)   /* a is longword aligned */
{
    if (!(cacr & CACR_EI))
        return do_read(a, 4, true);

    struct icache_line *l = &icache[(a >> 4) & 15];
    unsigned lw = (a >> 2) & 3;
    if (l->tag == a >> 8 && (l->valid & (1u << lw))) {
        ic_hits++;
        return l->data[lw];
    }
    ic_misses++;
    uint32_t v = do_read(a, 4, true);
    if (cacr & CACR_FI)
        return v;
    if (l->tag != a >> 8) {
        l->tag = a >> 8;
        l->valid = 0;
    }
    l->data[lw] = v;
    l->valid |= (uint8_t)(1u << lw);
    if (cacr & CACR_IBE) {
        uint32_t base = a & ~15u;
        for (unsigned i = 0; i < 4; i++) {
            if (l->valid & (1u << i))
                continue;
            bus_fault f = { 0 };
            uint32_t w = bus_read(base + 4 * i, 4, &f);
            if (!f.faulted) {
                l->data[i] = w;
                l->valid |= (uint8_t)(1u << i);
            }
        }
    }
    return v;
}

unsigned int m68k_read_immediate_16(unsigned int a)
{
    uint32_t v = fetch32(a & ~3u);
    return (a & 2) ? (v & 0xffff) : (v >> 16);
}

unsigned int m68k_read_immediate_32(unsigned int a)
{
    if (!(a & 3))
        return fetch32(a);
    return m68k_read_immediate_16(a) << 16 | m68k_read_immediate_16(a + 2);
}
unsigned int m68k_read_pcrelative_8(unsigned int a)  { return do_read(a, 1, true); }
unsigned int m68k_read_pcrelative_16(unsigned int a) { return do_read(a, 2, true); }
unsigned int m68k_read_pcrelative_32(unsigned int a) { return do_read(a, 4, true); }
void m68k_write_memory_8(unsigned int a, unsigned int v)  { do_write(a, 1, v); }
void m68k_write_memory_16(unsigned int a, unsigned int v) { do_write(a, 2, v); }
void m68k_write_memory_32(unsigned int a, unsigned int v) { do_write(a, 4, v); }

/* The disassembler must not touch devices. */
unsigned int m68k_read_disassembler_8(unsigned int a) { return bus_peek8(a); }
unsigned int m68k_read_disassembler_16(unsigned int a)
{
    return (unsigned)bus_peek8(a) << 8 | bus_peek8(a + 1);
}
unsigned int m68k_read_disassembler_32(unsigned int a)
{
    return m68k_read_disassembler_16(a) << 16 | m68k_read_disassembler_16(a + 2);
}

/* ---- callbacks configured in c2500_m68kconf.h ----------------------------- */

void c2500_instr_hook(unsigned int pc)
{
    /* Normal execution resumed: the bus error being delivered (if any) has
     * its exception frame written and its handler running. Clear the flag
     * here, before the breakpoint branch below returns early, so the next
     * fault is delivered as an ordinary bus error, not treated as nested. */
    berr_in_flight = false;
    if (n_bp && bp_enabled) {
        if (bp_skip_once) {
            bp_skip_once = false;
        } else {
            for (int i = 0; i < MAX_BP; i++) {
                if (bp[i].used && bp[i].pc == pc) {
                    bp_hit = true;
                    bp_pc = pc;
                    m68k_stop_before_next();
                    return;
                }
            }
        }
    }

    if (idle_profiling)
        idle_profile(pc);
    else if (pc == idle_watch_pc)
        idle_hit();

    n_insn++;
    history[hist_pos++ % HISTORY] = pc;
    if (trace_fp && n_insn >= trace_start) {
        char buf[128];
        m68k_disassemble(buf, pc, cpu_type);
        fprintf(trace_fp, "%08x  %s\n", pc, buf);
    }
}

int c2500_illegal_instr(int opcode)
{
    static int reported;
    if (reported < 32) {
        reported++;
        LOGW("cpu", "illegal opcode %04x at %08x%s", opcode,
             m68k_get_reg(NULL, M68K_REG_PPC), reported == 32 ? " (further reports suppressed)" : "");
    }
    return 0;   /* take the exception normally */
}

void c2500_reset_instr(void)
{
    LOGD("cpu", "RESET instruction at %08x", m68k_get_reg(NULL, M68K_REG_PPC));
    machine_reset_devices();
}

/* ---- public API ----------------------------------------------------------- */

void cpu_init(void)
{
    static const char *const ags_names[] = { "68000 (csc1)", "68020 (csc2)",
                                             "68020 (csc3)", "68EC040 (csc4)" };
    const char *name;

    if (machine_platform() == PLATFORM_AGS) {
        enum emu_ags v = machine_ags_variant();
        switch (v) {
        case AGS_CSC1: cpu_type = M68K_CPU_TYPE_68000;  break;
        case AGS_CSC4: cpu_type = M68K_CPU_TYPE_68EC040; break;
        default:       cpu_type = M68K_CPU_TYPE_68020;  break;   /* csc2/csc3 */
        }
        name = ags_names[v];
    } else if (machine_platform() == PLATFORM_C4000) {
        /* Cisco 4000: a 40 MHz 68030. The
         * monitor uses the cache but never the MMU, so Musashi's
         * MMU stays off and addressing is linear. */
        cpu_type = M68K_CPU_TYPE_68030;
        name = "68030 (4000)";
    } else {
        cpu_type = M68K_CPU_TYPE_68EC030;
        name = "68EC030 (2500)";
    }
    LOGD("cpu", "CPU type %s", name);
    m68k_init();
    m68k_set_cpu_type(cpu_type);
}

void cpu_reset(void)
{
    in_execute = false;
    dev_fault_pending = false;
    berr_in_flight = false;
    cacr = 0;
    icache_flush();
    /* musashi reads the reset vectors from address 0/4 through the bus. On
     * the real machine they come from the boot EPROM, not from parity-
     * checked RAM, and a warm reset leaves the previous boot's vector table
     * there with the opposite parity bits: keep the c4000 parity
     * model out of the way for these two reads. */
    bus_set_parity_bypass(true);
    m68k_pulse_reset();   /* loads SSP/PC from address 0 */
    bus_set_parity_bypass(false);
}

int cpu_run(int cycles)
{
    in_execute = true;
    int done = m68k_execute(cycles);
    in_execute = false;
    return done;
}

int cpu_slice_cycles(void)
{
    return in_execute ? m68k_cycles_run() : 0;
}

void cpu_set_trace(FILE *fp, uint64_t start) { trace_fp = fp; trace_start = start; }

int cpu_bp_add(uint32_t pc)
{
    for (int i = 0; i < MAX_BP; i++) {
        if (bp[i].used && bp[i].pc == pc)
            return i + 1;
    }
    for (int i = 0; i < MAX_BP; i++) {
        if (!bp[i].used) {
            bp[i].used = true;
            bp[i].pc = pc;
            n_bp++;
            return i + 1;
        }
    }
    return -1;
}

bool cpu_bp_del(int id)
{
    if (id < 1 || id > MAX_BP || !bp[id - 1].used)
        return false;
    bp[id - 1].used = false;
    n_bp--;
    return true;
}

void cpu_bp_list(FILE *fp)
{
    if (!n_bp)
        fprintf(fp, "no breakpoints\n");
    for (int i = 0; i < MAX_BP; i++)
        if (bp[i].used)
            fprintf(fp, "%2d  %08x\n", i + 1, bp[i].pc);
}

void cpu_bp_enable(bool on) { bp_enabled = on; }

int cpu_bp_find(uint32_t pc)
{
    for (int i = 0; i < MAX_BP; i++)
        if (bp[i].used && bp[i].pc == pc)
            return i + 1;
    return 0;
}

void cpu_bp_resume(void)
{
    bp_skip_once = cpu_bp_find(m68k_get_reg(NULL, M68K_REG_PC)) != 0;
}

void cpu_add_breakpoint(uint32_t pc) { cpu_bp_add(pc); }

int cpu_watch_add(uint32_t addr, uint32_t len, unsigned flags)
{
    for (int i = 0; i < MAX_WATCH; i++) {
        if (!watch[i].used) {
            watch[i].used = true;
            watch[i].lo = addr;
            watch[i].hi = addr + (len ? len : 1);
            watch[i].flags = flags;
            n_watch++;
            return i + 1;
        }
    }
    return -1;
}

bool cpu_watch_del(int id)
{
    if (id < 1 || id > MAX_WATCH || !watch[id - 1].used)
        return false;
    watch[id - 1].used = false;
    n_watch--;
    return true;
}

void cpu_watch_list(FILE *fp)
{
    if (!n_watch)
        fprintf(fp, "no watchpoints\n");
    for (int i = 0; i < MAX_WATCH; i++) {
        struct watch *w = &watch[i];
        if (w->used)
            fprintf(fp, "%2d  %08x-%08x  %s%s  %s\n", i + 1, w->lo, w->hi - 1,
                    w->flags & WATCH_R ? "r" : "", w->flags & WATCH_W ? "w" : "",
                    w->flags & WATCH_STOP ? "stop" : "log");
    }
}

void cpu_add_watch(uint32_t addr, uint32_t len) { cpu_watch_add(addr, len, WATCH_R | WATCH_W); }

bool cpu_watch_hit(char *desc, size_t len)
{
    if (!watch_stop)
        return false;
    watch_stop = false;
    if (desc)
        snprintf(desc, len, "%s", watch_desc);
    return true;
}

int cpu_history(uint32_t *out, int max)
{
    int n = hist_pos < HISTORY ? (int)hist_pos : HISTORY;
    if (n > max)
        n = max;
    for (int i = 0; i < n; i++)
        out[i] = history[(hist_pos - (unsigned)n + (unsigned)i) % HISTORY];
    return n;
}

static const struct { const char *name; m68k_register_t reg; } reg_names[] = {
    { "d0", M68K_REG_D0 }, { "d1", M68K_REG_D1 }, { "d2", M68K_REG_D2 }, { "d3", M68K_REG_D3 },
    { "d4", M68K_REG_D4 }, { "d5", M68K_REG_D5 }, { "d6", M68K_REG_D6 }, { "d7", M68K_REG_D7 },
    { "a0", M68K_REG_A0 }, { "a1", M68K_REG_A1 }, { "a2", M68K_REG_A2 }, { "a3", M68K_REG_A3 },
    { "a4", M68K_REG_A4 }, { "a5", M68K_REG_A5 }, { "a6", M68K_REG_A6 }, { "a7", M68K_REG_A7 },
    { "sp", M68K_REG_A7 }, { "pc", M68K_REG_PC }, { "sr", M68K_REG_SR }, { "usp", M68K_REG_USP },
    { "isp", M68K_REG_ISP }, { "msp", M68K_REG_MSP }, { "vbr", M68K_REG_VBR },
    { "cacr", M68K_REG_CACR }, { "caar", M68K_REG_CAAR }, { "sfc", M68K_REG_SFC },
    { "dfc", M68K_REG_DFC },
};

static int find_reg(const char *name)
{
    for (size_t i = 0; i < sizeof reg_names / sizeof reg_names[0]; i++)
        if (!strcasecmp(name, reg_names[i].name))
            return (int)i;
    return -1;
}

bool cpu_get_reg_by_name(const char *name, uint32_t *val)
{
    int i = find_reg(name);
    if (i < 0)
        return false;
    *val = m68k_get_reg(NULL, reg_names[i].reg);
    return true;
}

bool cpu_set_reg_by_name(const char *name, uint32_t val)
{
    int i = find_reg(name);
    if (i < 0)
        return false;
    m68k_set_reg(reg_names[i].reg, val);
    return true;
}

bool cpu_breakpoint_hit(uint32_t *pc)
{
    if (!bp_hit)
        return false;
    bp_hit = false;
    if (pc)
        *pc = bp_pc;
    return true;
}

uint64_t cpu_instructions(void) { return n_insn; }
uint64_t cpu_bus_errors(void)   { return n_berr; }
bool     cpu_halted(void)       { return m68k_get_stop_state() == 1; }

int cpu_disasm(uint32_t pc, char *buf, size_t len)
{
    char tmp[128];
    int size = (int)m68k_disassemble(tmp, pc, cpu_type);
    snprintf(buf, len, "%s", tmp);
    return size;
}

void cpu_dump_regs(FILE *fp, const char *eol)
{
    static const char *flags = "CVZNX";
    uint32_t sr = m68k_get_reg(NULL, M68K_REG_SR);
    uint32_t pc = m68k_get_reg(NULL, M68K_REG_PC);
    char f[6], dis[128];

    for (int i = 0; i < 8; i++)
        fprintf(fp, "D%d=%08x%s", i, m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + i)),
                i == 3 || i == 7 ? eol : "  ");
    for (int i = 0; i < 8; i++)
        fprintf(fp, "A%d=%08x%s", i, m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + i)),
                i == 3 || i == 7 ? eol : "  ");
    for (int i = 0; i < 5; i++)
        f[i] = (sr >> i) & 1 ? flags[i] : '-';
    f[5] = 0;
    fprintf(fp, "PC=%08x  SR=%04x [%s %c%c I%u]  USP=%08x ISP=%08x MSP=%08x VBR=%08x%s",
            pc, sr, f, sr & 0x2000 ? 'S' : 'U', sr & 0x1000 ? 'M' : '-', (sr >> 8) & 7,
            m68k_get_reg(NULL, M68K_REG_USP), m68k_get_reg(NULL, M68K_REG_ISP),
            m68k_get_reg(NULL, M68K_REG_MSP), m68k_get_reg(NULL, M68K_REG_VBR), eol);
    cpu_disasm(pc, dis, sizeof dis);
    fprintf(fp, "next: %08x  %s%s", pc, dis, eol);
}

void cpu_state(state *s)
{
    unsigned size = m68k_context_size();
    uint8_t *ctx = malloc(size);
    if (!ctx) {
        state_field(s, "m68k", NULL, 1);   /* forces an error */
        return;
    }
    m68k_get_context(ctx);
    state_field(s, "m68k", ctx, size);
    if (state_loading(s)) {
        m68k_set_context(ctx);
        /* the context holds host pointers (cycle tables, callbacks) that are
         * only valid in the process that saved it: rebuild them */
        m68k_set_cpu_type(cpu_type);
        m68k_set_int_ack_callback(NULL);
        m68k_set_bkpt_ack_callback(NULL);
        m68k_set_reset_instr_callback(NULL);
        m68k_set_tas_instr_callback(NULL);
        m68k_set_illg_instr_callback(NULL);
        m68k_set_trap_instr_callback(NULL);
        m68k_set_pc_changed_callback(NULL);
        m68k_set_fc_callback(NULL);
        m68k_set_instr_hook_callback(NULL);
    }
    free(ctx);
    state_field(s, "cacr", &cacr, sizeof cacr);
    state_field(s, "icache", icache, sizeof icache);
    state_field(s, "insn_count", &n_insn, sizeof n_insn);
    state_field(s, "berr_count", &n_berr, sizeof n_berr);
    state_field(s, "history", history, sizeof history);
    state_field(s, "hist_pos", &hist_pos, sizeof hist_pos);
}
