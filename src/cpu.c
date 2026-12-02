/*
 * Musashi <-> board glue: memory callbacks, bus errors, instruction hook.
 */
#include <string.h>
#include "cpu.h"
#include "bus.h"
#include "machine.h"
#include "dev/sysctl.h"
#include "cpu/musashi/m68k.h"

#define CPU_TYPE M68K_CPU_TYPE_68EC030
#define MAX_BP   64

static bool     in_execute;
static bool     dev_fault_pending;
static uint32_t dev_fault_addr;
static uint64_t n_insn, n_berr;

static FILE    *trace_fp;
static uint64_t trace_start;

static uint32_t bp[MAX_BP];
static int      n_bp;
static bool     bp_hit;
static uint32_t bp_pc;
static bool     bp_skip_once;   /* resume past the breakpoint we stopped on */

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

    uint32_t ppc = m68k_get_reg(NULL, M68K_REG_PPC);
    bool super = (m68k_get_reg(NULL, M68K_REG_SR) & 0x2000) != 0;
    char tmp[128];
    uint32_t len = m68k_disassemble(tmp, ppc, CPU_TYPE);

    /* 68030 special status word */
    uint32_t ssw = super ? (fetch ? 6 : 5) : (fetch ? 2 : 1);   /* FC2-0 */
    ssw |= size == 1 ? 0x10 : size == 2 ? 0x20 : 0x00;           /* SIZE */
    if (!write)
        ssw |= 0x40;                                             /* RW: read */
    ssw |= fetch ? 0x1000 : 0x0100;                              /* RB / DF */

    LOGD("cpu", "bus error: %s%d %08x at pc %08x (%s)", write ? "write" : "read",
         size * 8, addr, ppc, tmp);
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
    return v;
}

static inline void do_write(uint32_t a, int size, uint32_t v)
{
    bus_fault f = { 0 };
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
unsigned int m68k_read_immediate_16(unsigned int a) { return do_read(a, 2, true); }
unsigned int m68k_read_immediate_32(unsigned int a) { return do_read(a, 4, true); }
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
    if (n_bp) {
        if (bp_skip_once) {
            bp_skip_once = false;
        } else {
            for (int i = 0; i < n_bp; i++) {
                if (bp[i] == pc) {
                    bp_hit = true;
                    bp_pc = pc;
                    bp_skip_once = true;
                    m68k_stop_before_next();
                    return;
                }
            }
        }
    }

    n_insn++;
    if (trace_fp && n_insn >= trace_start) {
        char buf[128];
        m68k_disassemble(buf, pc, CPU_TYPE);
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
    m68k_init();
    m68k_set_cpu_type(CPU_TYPE);
}

void cpu_reset(void)
{
    in_execute = false;
    dev_fault_pending = false;
    m68k_pulse_reset();   /* loads SSP/PC from address 0 */
}

int cpu_run(int cycles)
{
    in_execute = true;
    int done = m68k_execute(cycles);
    in_execute = false;
    return done;
}

void cpu_set_trace(FILE *fp, uint64_t start) { trace_fp = fp; trace_start = start; }

void cpu_add_breakpoint(uint32_t pc)
{
    if (n_bp < MAX_BP)
        bp[n_bp++] = pc;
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
    int size = (int)m68k_disassemble(tmp, pc, CPU_TYPE);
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
