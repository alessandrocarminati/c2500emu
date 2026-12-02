/* c2500emu: Cisco 2500 series router emulator, command-line front end. */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "machine.h"
#include "host/console.h"

static void usage(FILE *fp)
{
    fputs(
"usage: c2500emu --rom FILE [options]\n"
"\n"
"Images:\n"
"  -r, --rom FILE          boot ROM image (required)\n"
"      --rom-scrambled MODE  auto|yes|no (default auto: detected from vectors)\n"
"  -f, --flash FILE        system flash contents, e.g. an IOS image\n"
"  -n, --nvram FILE        32 KB configuration NVRAM image\n"
"      --save-nvram        write NVRAM changes back to FILE on exit\n"
"  -c, --cookie FILE       32-byte X24C44 cookie (board id, serial, MAC)\n"
"  -m, --ram MB            DRAM size: 4, 8 or 16 (default 8)\n"
"\n"
"Run control:\n"
"      --max-cycles N      stop after N CPU cycles (20 MHz clock)\n"
"      --until TEXT        stop once the console prints TEXT (exit 0)\n"
"  -b, --break ADDR        stop before executing ADDR (hex, repeatable)\n"
"      --watchdog          reset the board when the watchdog expires\n"
"      --timer-div N       CPU cycles per system timer tick (default 20 = 1 MHz)\n"
"\n"
"Debugging:\n"
"  -t, --trace FILE        write an instruction trace (disassembly) to FILE\n"
"      --trace-start N     start tracing at instruction N\n"
"  -l, --log FILE          diagnostics to FILE instead of stderr\n"
"  -v, --verbose           more diagnostics (repeat for debug)\n"
"  -q, --quiet             errors only\n"
"\n"
"Console: stdin/stdout. On a terminal, Ctrl-] then q quits, b sends BREAK,\n"
"r dumps CPU registers.\n"
"\n"
"Exit status: 0 normal stop or --until matched, 1 error, 2 cycle limit hit\n"
"while waiting for --until, 3 CPU halted.\n", fp);
}

static uint64_t parse_u64(const char *s, const char *what)
{
    char *end;
    unsigned long long v = strtoull(s, &end, 0);
    if (*s == '\0' || *end != '\0') {
        fprintf(stderr, "invalid %s: %s\n", what, s);
        exit(1);
    }
    return v;
}

int main(int argc, char **argv)
{
    enum { OPT_SCRAMBLED = 256, OPT_SAVE_NVRAM, OPT_MAX_CYCLES, OPT_UNTIL,
           OPT_WATCHDOG, OPT_TIMER_DIV, OPT_TRACE_START };
    static const struct option opts[] = {
        { "rom",           required_argument, 0, 'r' },
        { "rom-scrambled", required_argument, 0, OPT_SCRAMBLED },
        { "flash",         required_argument, 0, 'f' },
        { "nvram",         required_argument, 0, 'n' },
        { "save-nvram",    no_argument,       0, OPT_SAVE_NVRAM },
        { "cookie",        required_argument, 0, 'c' },
        { "ram",           required_argument, 0, 'm' },
        { "max-cycles",    required_argument, 0, OPT_MAX_CYCLES },
        { "until",         required_argument, 0, OPT_UNTIL },
        { "break",         required_argument, 0, 'b' },
        { "watchdog",      no_argument,       0, OPT_WATCHDOG },
        { "timer-div",     required_argument, 0, OPT_TIMER_DIV },
        { "trace",         required_argument, 0, 't' },
        { "trace-start",   required_argument, 0, OPT_TRACE_START },
        { "log",           required_argument, 0, 'l' },
        { "verbose",       no_argument,       0, 'v' },
        { "quiet",         no_argument,       0, 'q' },
        { "help",          no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };
    machine_config cfg = {
        .rom_scrambled = -1,
        .ram_mb = 8,
        .timer_cycles_per_tick = 20,   /* 1 MHz timer clock: IOS programs 4000 for its 4 ms tick */
    };
    const char *log_path = NULL;
    int c;

    while ((c = getopt_long(argc, argv, "r:f:n:c:m:b:t:l:vqh", opts, NULL)) != -1) {
        switch (c) {
        case 'r': cfg.rom_path = optarg; break;
        case 'f': cfg.flash_path = optarg; break;
        case 'n': cfg.nvram_path = optarg; break;
        case 'c': cfg.cookie_path = optarg; break;
        case 'm': cfg.ram_mb = (uint32_t)parse_u64(optarg, "RAM size"); break;
        case 'b':
            if (cfg.n_breakpoints == (int)(sizeof cfg.breakpoints / sizeof cfg.breakpoints[0])) {
                fprintf(stderr, "too many breakpoints\n");
                return 1;
            }
            cfg.breakpoints[cfg.n_breakpoints++] = (uint32_t)strtoul(optarg, NULL, 16);
            break;
        case 't': cfg.trace_path = optarg; break;
        case 'l': log_path = optarg; break;
        case 'v': log_verbosity++; break;
        case 'q': log_verbosity = LOG_ERROR; break;
        case OPT_SCRAMBLED:
            if (!strcmp(optarg, "auto")) cfg.rom_scrambled = -1;
            else if (!strcmp(optarg, "yes")) cfg.rom_scrambled = 1;
            else if (!strcmp(optarg, "no")) cfg.rom_scrambled = 0;
            else { fprintf(stderr, "--rom-scrambled: auto, yes or no\n"); return 1; }
            break;
        case OPT_SAVE_NVRAM:  cfg.save_nvram = true; break;
        case OPT_MAX_CYCLES:  cfg.max_cycles = parse_u64(optarg, "cycle count"); break;
        case OPT_UNTIL:       cfg.until = optarg; break;
        case OPT_WATCHDOG:    cfg.watchdog_reset = true; break;
        case OPT_TIMER_DIV:   cfg.timer_cycles_per_tick = (uint32_t)parse_u64(optarg, "timer divisor"); break;
        case OPT_TRACE_START: cfg.trace_start = parse_u64(optarg, "instruction number"); break;
        case 'h': usage(stdout); return 0;
        default:  usage(stderr); return 1;
        }
    }
    if (!cfg.rom_path || optind != argc) {
        usage(stderr);
        return 1;
    }

    log_open(log_path);
    if (machine_init(&cfg) != 0) {
        log_close();
        return 1;
    }
    console_init();
    enum stop_reason why = machine_run();
    console_shutdown();
    if (log_verbosity >= LOG_INFO || why == STOP_HALTED)
        machine_report(why);
    machine_shutdown();
    log_close();

    switch (why) {
    case STOP_HALTED:     return 3;
    case STOP_MAX_CYCLES: return cfg.until ? 2 : 0;
    default:              return 0;
    }
}
