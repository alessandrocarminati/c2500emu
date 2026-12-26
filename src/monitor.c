/*
 * Interactive debug monitor: a small gdb-like command line on the emulator's
 * terminal. Type "help" for the commands. Addresses and values are hex
 * (an optional 0x or $ prefix is accepted); register names can be used in
 * expressions, e.g. "x a6+8 32".
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "monitor.h"
#include "bus.h"
#include "cpu.h"
#include "intc.h"
#include "state.h"
#include "dev/nvram.h"
#include "idle.h"
#include "dev/duart.h"
#include "dev/flash.h"
#include "dev/lance.h"
#include "dev/sysctl.h"
#include "dev/timer.h"
#include "dev/tms380.h"
#include "dev/mc68302.h"
#include "dev/cd2430.h"
#include "dev/scc.h"
#include "dev/ags_sysctl.h"
#include "dev/ags_nvram.h"
#include "dev/ags_mci.h"
#include "dev/c4000_sysctl.h"
#include "machine.h"
#include "host/console.h"

#define RUNNING ((enum stop_reason)-1)

static uint32_t next_x, next_dis;      /* where a repeated x / dis continues */
static FILE    *trace_fp;

static const char help_text[] =
"Execution:\n"
"  c, cont               continue\n"
"  s, step [N]           execute N instructions (default 1)\n"
"  n, next               step over a BSR/JSR\n"
"  until ADDR            continue to ADDR\n"
"  q, quit               leave the emulator\n"
"Breakpoints and watchpoints:\n"
"  b, break [ADDR]       set a breakpoint at ADDR, or list them\n"
"  d, delete ID          delete breakpoint ID\n"
"  w, watch ADDR[:LEN] [r|w|rw] [log]\n"
"                        stop (or just log) on access; no args lists them\n"
"  wd, unwatch ID        delete watchpoint ID\n"
"Inspection:\n"
"  r, regs               registers and next instruction\n"
"  set REG VALUE         change a register (d0-d7 a0-a7 sp pc sr usp isp msp vbr ...)\n"
"  x ADDR [LEN]          hex dump (default 64 bytes)\n"
"  search START END HEX  find a byte pattern (hex string) in a range\n"
"  dis, l [ADDR] [N]     disassemble (default: PC, 12 instructions)\n"
"  bt                    backtrace through the A6 frame chain\n"
"  hist [N]              last N executed instructions (default 16, max 64)\n"
"  info                  device state\n"
"  env temp [normal|hot] Cisco 4000 temperature status and control\n"
"Idle skipping (see --idle):\n"
"  idle                  state and idle PC\n"
"  idle find             survey for the idle loop on continue, log its PC\n"
"  idle pc ADDR          use ADDR as the idle loop PC\n"
"  idle on|off           skip idle time or not\n"
"Cables (take effect on continue):\n"
"  link                  list the ports and what is attached\n"
"  link PORT SPEC        attach SPEC to PORT. 2500: eth0 eth1 serial0 serial1.\n"
"                        AGS: MODEL@SLOT/NAME (csc-e@0/eth, csc-mci@0/s0).\n"
"                        SPEC: none, udp:LPORT:HOST:RPORT, tap:NAME (2500 Eth only)\n"
"  poke ADDR VALUE [b|w|l]  write memory through the bus (default l)\n"
"Snapshots and tracing:\n"
"  save FILE, load FILE  save / restore the whole machine\n"
"  trace FILE | off      instruction trace\n"
"An empty line repeats step, next, x and dis.\n";

/* ---- parsing -------------------------------------------------------------- */

static bool parse_term(const char *t, uint32_t *v)
{
    char *end;
    if (cpu_get_reg_by_name(t, v))
        return true;
    if (*t == '$')
        t++;
    if (!*t)
        return false;
    *v = (uint32_t)strtoul(t, &end, 16);
    return *end == 0;
}

/* term {(+|-) term} */
static bool parse_expr(const char *s, uint32_t *v)
{
    char buf[64];
    uint32_t acc = 0;
    int sign = 1;

    if (!s || !*s || strlen(s) >= sizeof buf)
        return false;
    strcpy(buf, s);
    char *p = buf;
    for (;;) {
        char *q = p;
        while (*q && *q != '+' && *q != '-')
            q++;
        char op = *q;
        *q = 0;
        uint32_t t;
        if (!parse_term(p, &t))
            return false;
        acc += sign > 0 ? t : (uint32_t)-t;
        if (!op)
            break;
        sign = op == '+' ? 1 : -1;
        p = q + 1;
    }
    *v = acc;
    return true;
}

static int split(char *line, char **argv, int max)
{
    int n = 0;
    for (char *t = strtok(line, " \t\r\n"); t && n < max; t = strtok(NULL, " \t\r\n"))
        argv[n++] = t;
    return n;
}

/* ---- output helpers ------------------------------------------------------- */

static uint32_t peek32(uint32_t a)
{
    return (uint32_t)bus_peek8(a) << 24 | (uint32_t)bus_peek8(a + 1) << 16 |
           (uint32_t)bus_peek8(a + 2) << 8 | bus_peek8(a + 3);
}

static uint32_t disasm(uint32_t pc, unsigned n)
{
    char buf[128];
    while (n--) {
        int len = cpu_disasm(pc, buf, sizeof buf);
        printf("%s%08x  ", cpu_bp_find(pc) ? "*" : " ", pc);
        for (int i = 0; i < 6; i += 2)
            printf(i < len ? "%02x%02x " : "     ", bus_peek8(pc + (uint32_t)i),
                   bus_peek8(pc + (uint32_t)i + 1));
        printf(" %s\n", buf);
        pc += (uint32_t)len;
    }
    return pc;
}

static uint32_t hexdump(uint32_t a, uint32_t len)
{
    for (uint32_t i = 0; i < len; i += 16) {
        char ascii[17] = { 0 };
        printf("%08x ", a + i);
        for (uint32_t j = 0; j < 16; j++) {
            if (i + j < len) {
                uint8_t b = bus_peek8(a + i + j);
                printf("%s%02x", j % 4 ? "" : " ", b);
                ascii[j] = isprint(b) ? (char)b : '.';
            } else {
                printf("%s  ", j % 4 ? "" : " ");
            }
        }
        printf("  %s\n", ascii);
    }
    return a + len;
}

/* Scan [start, end) for a byte pattern given as a hex string (e.g.
 * "0007b1c0"); print every address where it occurs. Memory-backed reads only
 * (bus_peek8), so it is safe to point at I/O or holes. */
static void cmd_search(int argc, char **argv)
{
    uint32_t start, end;
    uint8_t pat[256];
    int patlen = 0;

    if (argc < 4 || !parse_expr(argv[1], &start) || !parse_expr(argv[2], &end)) {
        printf("usage: search START END HEXBYTES\n");
        return;
    }
    for (const char *p = argv[3]; *p && patlen < (int)sizeof pat; ) {
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        /* Every byte needs two hex digits: sscanf("%2x") would take a
         * single digit and the p += 2 step would run past the string's
         * end (e.g. "abc"). */
        if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1])) {
            printf("bad pattern or range\n");
            return;
        }
        unsigned v;
        sscanf(p, "%2x", &v);
        pat[patlen++] = (uint8_t)v;
        p += 2;
    }
    if (!patlen || start + (uint32_t)patlen > end) {
        printf("bad pattern or range\n");
        return;
    }
    /* The last start address that fits, computed once: testing
     * a + patlen <= end inside the loop wraps at the top of the address
     * space (end ffffffff never ended). a <= last also ends at once when
     * the range check above wrapped and no start address fits. */
    uint32_t last = end - (uint32_t)patlen;
    uint32_t hits = 0;
    for (uint32_t a = start; a <= last; a++) {
        int i;
        for (i = 0; i < patlen; i++) {
            if (bus_peek8(a + i) != pat[i])
                break;
        }
        if (i == patlen) {
            printf("%08x\n", a);
            hits++;
        }
    }
    printf("%u hit%s in %08x..%08x\n", hits, hits == 1 ? "" : "s", start, end);
}

static void where(void)
{
    uint32_t pc;
    cpu_get_reg_by_name("pc", &pc);
    disasm(pc, 1);
}

static void backtrace(void)
{
    uint32_t pc, a6;
    cpu_get_reg_by_name("pc", &pc);
    cpu_get_reg_by_name("a6", &a6);
    printf("#0  %08x\n", pc);
    for (int i = 1; i < 32 && a6 && !(a6 & 1) && a6 < bus_ram_size(); i++) {
        uint32_t ret = peek32(a6 + 4), next = peek32(a6);
        printf("#%-2d %08x   (frame %08x)\n", i, ret, a6);
        if (next <= a6)   /* frames grow towards higher addresses */
            break;
        a6 = next;
    }
}

static void history(int n)
{
    uint32_t pcs[64];
    if (n <= 0 || n > 64)
        n = 64;
    int got = cpu_history(pcs, n);
    for (int i = 0; i < got; i++)
        disasm(pcs[i], 1);
}

static void report_stop(enum stop_reason why)
{
    const char *d = machine_stop_detail();
    if (why == STOP_MONITOR && !*d)
        d = "stopped";
    if (*d)
        printf("%s\n", d);
    where();
}

/* ---- running ---------------------------------------------------------------- */

/* STOP_UNTIL is deliberately not terminal: the console watch is one-shot
 * (consumed when it matches), so the monitor can keep running after it.
 * STOP_HALTED is terminal: the CPU is dead (a double bus fault), so there is
 * nothing left to inspect -- exit with the halt status (3). */
static bool terminal(enum stop_reason why)
{
    return why == STOP_QUIT || why == STOP_MAX_CYCLES || why == STOP_HALTED;
}

static enum stop_reason do_continue(void)
{
    enum stop_reason why;
    cpu_bp_resume();
    console_resume();
    why = machine_run();
    console_suspend();
    if (!terminal(why))
        report_stop(why);
    return why;
}

/* Continue until PC reaches addr, then drop the temporary breakpoint. */
static enum stop_reason run_to(uint32_t addr)
{
    bool temp = cpu_bp_find(addr) == 0;
    int id = cpu_bp_add(addr);
    enum stop_reason why = do_continue();
    if (temp && id > 0)
        cpu_bp_del(id);
    return why;
}

static enum stop_reason do_step(unsigned n)
{
    enum stop_reason why = RUNNING;
    while (n-- && (why = machine_step()) == RUNNING)
        ;
    if (why != RUNNING && !terminal(why)) {
        report_stop(why);
        return RUNNING;
    }
    if (why == RUNNING)
        where();
    return why;
}

static enum stop_reason do_next(void)
{
    uint32_t pc;
    char buf[128];
    cpu_get_reg_by_name("pc", &pc);
    int len = cpu_disasm(pc, buf, sizeof buf);
    if (!strncmp(buf, "bsr", 3) || !strncmp(buf, "jsr", 3)) {
        enum stop_reason why = run_to(pc + (uint32_t)len);
        return terminal(why) ? why : RUNNING;
    }
    return do_step(1);
}

/* ---- commands ------------------------------------------------------------- */

static void cmd_watch(int argc, char **argv)
{
    if (argc < 2) {
        cpu_watch_list(stdout);
        return;
    }
    char *colon = strchr(argv[1], ':');
    uint32_t addr, len = 1;
    if (colon) {
        *colon = 0;
        if (!parse_expr(colon + 1, &len)) {
            printf("bad length\n");
            return;
        }
    }
    if (!parse_expr(argv[1], &addr)) {
        printf("bad address\n");
        return;
    }
    unsigned flags = WATCH_R | WATCH_W | WATCH_STOP;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "r"))
            flags = (flags & ~(WATCH_R | WATCH_W)) | WATCH_R;
        else if (!strcmp(argv[i], "w"))
            flags = (flags & ~(WATCH_R | WATCH_W)) | WATCH_W;
        else if (!strcmp(argv[i], "rw"))
            flags |= WATCH_R | WATCH_W;
        else if (!strcmp(argv[i], "log"))
            flags &= ~WATCH_STOP;
        else {
            printf("unknown watch option '%s'\n", argv[i]);
            return;
        }
    }
    int id = cpu_watch_add(addr, len, flags);
    if (id < 0)
        printf("too many watchpoints\n");
    else
        printf("watchpoint %d at %08x (%u bytes)\n", id, addr, len);
}

static void cmd_poke(int argc, char **argv)
{
    uint32_t addr, val;
    int size = 4;
    if (argc < 3 || !parse_expr(argv[1], &addr) || !parse_expr(argv[2], &val)) {
        printf("usage: poke ADDR VALUE [b|w|l]\n");
        return;
    }
    if (argc > 3)
        size = argv[3][0] == 'b' ? 1 : argv[3][0] == 'w' ? 2 : 4;
    bus_fault f = { 0 };
    bus_write(addr, size, val, &f);
    if (f.faulted)
        printf("bus error at %08x\n", f.addr);
}

static void cmd_info(void)
{
    intc_info(stdout);
    sysctl_info(stdout);
    nvram_info(stdout);
    idle_info(stdout);
    timer_info(stdout);
    duart_info(stdout);
    if (machine_platform() == PLATFORM_AGS) {
        scc_info(stdout);
        ags_sysctl_info(stdout);
        ags_nvram_info(stdout);
        ags_mci_info(stdout);
    }
    flash_info(stdout);
    lance_info(stdout);
    if (machine_platform() == PLATFORM_C2500) {
        tms380_info(stdout);
        mc68302_info(stdout);
        if (machine_has_lines())
            cd2430_info(stdout);
    }
    printf("cycles %llu (%.3f s emulated), instructions %llu, bus errors %llu\n",
           (unsigned long long)machine_total_cycles(),
           (double)machine_total_cycles() / CPU_HZ,
           (unsigned long long)cpu_instructions(), (unsigned long long)cpu_bus_errors());
}

static void cmd_trace(int argc, char **argv)
{
    if (argc < 2 || !strcmp(argv[1], "off")) {
        if (trace_fp) {
            fclose(trace_fp);
            trace_fp = NULL;
        }
        cpu_set_trace(NULL, 0);
        printf("trace off\n");
        return;
    }
    FILE *fp = fopen(argv[1], "w");
    if (!fp) {
        printf("cannot open %s\n", argv[1]);
        return;
    }
    if (trace_fp)
        fclose(trace_fp);
    trace_fp = fp;
    cpu_set_trace(fp, 0);
    printf("tracing to %s\n", argv[1]);
}

enum stop_reason monitor_session(enum stop_reason why)
{
    char line[256], last[256] = "";

    console_suspend();
    printf("\n");
    report_stop(why);

    for (;;) {
        printf("(c2500) ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) {
            printf("\n");
            return STOP_QUIT;
        }
        if (strspn(line, " \t\r\n") == strlen(line)) {
            /* repeat step/next/x/dis */
            if (!strcmp(last, "x") || !strcmp(last, "dis") || !strcmp(last, "l")) {
                if (last[0] == 'x')
                    next_x = hexdump(next_x, 64);
                else
                    next_dis = disasm(next_dis, 12);
                continue;
            }
            if (strcmp(last, "s") && strcmp(last, "step") && strcmp(last, "n") && strcmp(last, "next"))
                continue;
            snprintf(line, sizeof line, "%s", last);
        }

        char copy[256];
        char *argv[8];
        snprintf(copy, sizeof copy, "%s", line);
        int argc = split(copy, argv, 8);
        if (!argc)
            continue;
        const char *c = argv[0];
        snprintf(last, sizeof last, "%s", c);
        enum stop_reason r = RUNNING;
        uint32_t a, n;

        if (!strcmp(c, "help") || !strcmp(c, "h") || !strcmp(c, "?")) {
            fputs(help_text, stdout);
        } else if (!strcmp(c, "q") || !strcmp(c, "quit")) {
            return STOP_QUIT;
        } else if (!strcmp(c, "c") || !strcmp(c, "cont") || !strcmp(c, "continue")) {
            r = do_continue();
        } else if (!strcmp(c, "s") || !strcmp(c, "step")) {
            n = 1;
            if (argc > 1 && !parse_expr(argv[1], &n))
                n = 1;
            r = do_step(n ? n : 1);
        } else if (!strcmp(c, "n") || !strcmp(c, "next")) {
            r = do_next();
        } else if (!strcmp(c, "until")) {
            if (argc < 2 || !parse_expr(argv[1], &a))
                printf("usage: until ADDR\n");
            else
                r = run_to(a);
        } else if (!strcmp(c, "r") || !strcmp(c, "regs")) {
            cpu_dump_regs(stdout, "\n");
        } else if (!strcmp(c, "set")) {
            if (argc < 3 || !parse_expr(argv[2], &a) || !cpu_set_reg_by_name(argv[1], a))
                printf("usage: set REG VALUE\n");
        } else if (!strcmp(c, "b") || !strcmp(c, "break")) {
            if (argc < 2)
                cpu_bp_list(stdout);
            else if (!parse_expr(argv[1], &a))
                printf("bad address\n");
            else
                printf("breakpoint %d at %08x\n", cpu_bp_add(a), a);
        } else if (!strcmp(c, "d") || !strcmp(c, "delete")) {
            if (argc < 2 || !cpu_bp_del(atoi(argv[1])))
                printf("usage: delete ID (see 'break')\n");
        } else if (!strcmp(c, "w") || !strcmp(c, "watch")) {
            cmd_watch(argc, argv);
        } else if (!strcmp(c, "wd") || !strcmp(c, "unwatch")) {
            if (argc < 2 || !cpu_watch_del(atoi(argv[1])))
                printf("usage: unwatch ID (see 'watch')\n");
        } else if (!strcmp(c, "x")) {
            n = 64;
            if (argc < 2 || !parse_expr(argv[1], &a) || (argc > 2 && !parse_expr(argv[2], &n)))
                printf("usage: x ADDR [LEN]\n");
            else
                next_x = hexdump(a, n);
        } else if (!strcmp(c, "search")) {
            cmd_search(argc, argv);
        } else if (!strcmp(c, "dis") || !strcmp(c, "l")) {
            n = 12;
            if (argc < 2)
                cpu_get_reg_by_name("pc", &a);
            else if (!parse_expr(argv[1], &a)) {
                printf("bad address\n");
                continue;
            }
            if (argc > 2 && !parse_expr(argv[2], &n))
                n = 12;
            next_dis = disasm(a, n);
        } else if (!strcmp(c, "bt")) {
            backtrace();
        } else if (!strcmp(c, "hist")) {
            history(argc > 1 ? atoi(argv[1]) : 16);
        } else if (!strcmp(c, "info")) {
            cmd_info();
        } else if (!strcmp(c, "env")) {
            if (machine_platform() != PLATFORM_C4000)
                printf("env: only the Cisco 4000 has environmental controls\n");
            else if (argc == 1 || (argc == 2 && !strcmp(argv[1], "temp")))
                printf("temperature: %s\n", c4000_get_overtemp() ? "hot" : "normal");
            else if (argc == 3 && !strcmp(argv[1], "temp") &&
                     (!strcmp(argv[2], "normal") || !strcmp(argv[2], "hot"))) {
                c4000_set_overtemp(!strcmp(argv[2], "hot"));
                printf("temperature: %s\n", c4000_get_overtemp() ? "hot" : "normal");
            } else
                printf("usage: env temp [normal | hot]\n");
        } else if (!strcmp(c, "idle")) {
            uint32_t ipc;
            if (argc == 1)
                idle_info(stdout);
            else if (!strcmp(argv[1], "find")) {
                idle_survey();
                printf("survey starts on continue; the result is logged\n");
            } else if (!strcmp(argv[1], "on") || !strcmp(argv[1], "off")) {
                idle_enable(argv[1][1] == 'n');
                idle_info(stdout);
            } else if (!strcmp(argv[1], "pc") && argc == 3 && parse_expr(argv[2], &ipc)) {
                idle_set_pc(ipc);
                idle_info(stdout);
            } else
                printf("usage: idle [find | on | off | pc ADDR]\n");
        } else if (!strcmp(c, "link")) {
            if (argc == 1)
                machine_links_info(stdout);
            else if (argc == 3) {
                if (machine_set_link(argv[1], argv[2]) == 0)
                    machine_links_info(stdout);
            } else
                printf("usage: link [PORT SPEC]\n");
        } else if (!strcmp(c, "poke")) {
            cmd_poke(argc, argv);
        } else if (!strcmp(c, "save")) {
            if (argc < 2)
                printf("usage: save FILE\n");
            else
                printf(state_save(argv[1]) == 0 ? "saved %s\n" : "failed to save %s\n", argv[1]);
        } else if (!strcmp(c, "load")) {
            if (argc < 2)
                printf("usage: load FILE\n");
            else if (state_load(argv[1]) == 0) {
                printf("loaded %s\n", argv[1]);
                where();
            } else {
                printf("failed to load %s (machine unchanged)\n", argv[1]);
            }
        } else if (!strcmp(c, "trace")) {
            cmd_trace(argc, argv);
        } else {
            printf("unknown command '%s' (try help)\n", c);
        }

        if (r != RUNNING && terminal(r))
            return r;
    }
}
