/* c2500emu: Cisco router emulator (2500 and AGS/CSC), command-line front end. */
#include <getopt.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include "bus.h"
#include "cpu.h"
#include "machine.h"
#include "dev/c4000_eim.h"
#include "monitor.h"
#include "state.h"
#include <unistd.h>
#include "host/console.h"

static void usage(FILE *fp)
{
    fputs(
"usage: c2500emu --rom FILE [options]\n"
"\n"
"Platform:\n"
"      --platform NAME     emulated machine: c2500 (default), ags (= csc2),\n"
"                          an AGS/CSC board variant: csc2, csc3, csc4\n"
"                          (AGS: Multibus layout, SCC console; hardware partial),\n"
"                          or c4000 (Cisco 4000; hardware partial, Ethernet\n"
"                          NIM with --nim)\n"
"\n"
"Images:\n"
"  -r, --rom FILE          boot ROM image (required)\n"
"      --rom-scrambled MODE  auto|yes|no (default auto: detected from vectors)\n"
"      --ags-image FILE    AGS: PROM1 system image (cdata), mapped at the\n"
"                          variant's PROM1 bank (0x01080000/0x01400000)\n"
"      --c4000-image FILE  c4000: IOS image, served to the monitor as a\n"
"                          fabricated PROM1 EPROM block at 0x01020000\n"
"  -f, --flash FILE        system flash contents, e.g. an IOS image\n"
"      --flash-size MB     4 or 8 (one SIMM) or 16 (two 8 MB SIMMs); default\n"
"                          8 (2500: 16 if the --flash image needs it), 4\n"
"                          (Cisco 4000)\n"
"      --save-flash        write flash changes back to the --flash FILE on exit\n"
"  -n, --nvram FILE        configuration NVRAM (2500: 32 KB X28C256 EEPROM;\n"
"                          AGS: 64 KB Multibus NV RAM card, which --nvram alone\n"
"                          fits); created if missing, writes are saved to FILE\n"
"                          as they complete\n"
"      --nvram-readonly    do not write EEPROM changes to the --nvram FILE\n"
"      --confreg HEX       set the configuration register (NVRAM on the 2500,\n"
"                          status register on the AGS):\n"
"                          2500: 0x2100 ROM monitor, 0x2101 boot ROM image (RXBOOT),\n"
"                          0x2102 boot from flash, 0x2142 also ignore NVRAM\n"
"                          config. Stored in the --nvram FILE; an erased\n"
"                          EEPROM without it means 0x0101 (RXBOOT)\n"
"                          AGS: 0x2101 boot the PROM1 image, 0x2104 try network\n"
"                          boot then fall back to PROM1; default 0xffff reaches\n"
"                          the monitor prompt\n"
"  -m, --ram MB            DRAM size (default 8; the 4000 defaults to 16):\n"
"                          2500: 4, 8 or 16; 4000: 8, 16 or 32 (32 = main +\n"
"                          a 16 MB expansion bank); the AGS is fixed at 8 MB\n"
"                          and rejects -m\n"
"\n"
"Board identity (X24C44 cookie):\n"
"  -c, --cookie FILE       32-byte cookie image; the options below override\n"
"                          its fields. Without it the cookie is built from\n"
"                          them (defaults: 2501, MAC 0000.0c00.0001)\n"
"      --board MODEL       2500 board model, sets the cookie interface set:\n"
"                          2501 1E2T, 2502 1R2T, 2503 1E2T1B, 2504 1R2T1B,\n"
"                          2511 1E2T + 16 async lines, 2513 1R2T1E,\n"
"                          2514 2E2T, 2515 2R2T\n"
"      --c3000             the board is a Cisco 3000 (cookie processor byte 5);\n"
"                          combine with --board 2501 to 2504 to choose the\n"
"                          interfaces\n"
"      --mac ADDR          Ethernet MAC (0000.0c38.897e or 00:00:0c:38:89:7e).\n"
"                          2500: Ethernet0 (IOS gives Ethernet1 the next);\n"
"                          c4000: the board cookie's address for its EIM\n"
"      --serial-number N   processor board serial number, up to 8 digits\n"
"      --save-cookie FILE  write the resulting 32-byte cookie to FILE\n"
"\n"
"Console:\n"
"      --telnet PORT       console on telnet 127.0.0.1:PORT instead of stdio\n"
"      --telnet-wait       with --telnet, wait for a client before starting\n"
"      --realtime          do not run faster than real time\n"
"      --idle on|off|auto  skip the time IOS spends idle in its scheduler loop\n"
"                          (found automatically); saves host CPU with --realtime.\n"
"                          auto (default): on with --realtime only, since without\n"
"                          it idle routers would race ahead of busy ones\n"
"      --idle-pc ADDR      use this idle loop PC (as found by the automatic search\n"
"                          or the monitor's \"idle find\") instead of searching\n"
"      --uptime SECONDS    start as if IOS had been up this long (show version):\n"
"                          applied once, when IOS runs; needs --uptime-words\n"
"      --uptime-words CLOCK,WRAPS\n"
"                          RAM addresses (hex) of IOS's millisecond clock and its\n"
"                          wrap count; image specific (9.14(5): 610,388)\n"
"\n"
"Network:\n"
"      --serial0 SPEC, --serial1 SPEC   serial backend: none (no cable) or\n"
"                          udp:LPORT:HOST:RPORT (HDLC frames; V.35 DTE cable)\n"
"      --eth0 SPEC, --eth1 SPEC   Ethernet backend: none (default, no cable),\n"
"                          tap:NAME, or udp:LPORT:HOST:RPORT (one frame per\n"
"                          datagram; point two emulators at each other). The\n"
"                          2500's ports are fixed; the AGS uses --card below\n"
"      --token0 SPEC, --token1 SPEC   Token Ring backend: none (default, no\n"
"                          cable) or udp:LPORT:HOST:RPORT (one frame per\n"
"                          datagram; point two emulators at each other)\n"
"      --bri0 SPEC           ISDN BRI backend: none (default, no line) or\n"
"                          udp:LPORT:HOST:RPORT (one HDLC frame per datagram\n"
"                          after a channel byte, 1=B1 2=B2 3=D; point two\n"
"                          emulators at each other). Leased lines only\n"
"                          (\"isdn leased-line BRI0\"); dialled calls are not\n"
"                          supported yet\n"
"      --lines tcp:BASE      2511 only (--board 2511): serve the sixteen async\n"
"                          lines as raw TCP byte streams on 127.0.0.1, port\n"
"                          BASE+1..BASE+16 (line N = BASE+N, the numbers IOS\n"
"                          uses for reverse telnet). One client per line, no\n"
"                          telnet negotiation; the client raises DSR and CTS,\n"
"                          and the router drops it when it drops DTR (modem\n"
"                          inout lines)\n"
"      --line N=HOST:PORT    2511 only (--board 2511): connect line N to\n"
"                          HOST:PORT -- for example the --telnet console of\n"
"                          another emulator; it retries every 2 s and drops\n"
"                          telnet negotiation. Repeatable, up to 16. The line\n"
"                          needs \"transport input all\" and \"no exec\"\n"
"\n"
"AGS cards (Multibus cage; --platform ags/csc2..csc4 only):\n"
"      --card MODEL[@SLOT][,KEY=VALUE]...  fit a Multibus card and configure it\n"
"                          (repeatable). SLOT may be omitted, taking the lowest\n"
"                          free slot of that model. Each KEY=VALUE part\n"
"                          configures the card: a port name sets its backend\n"
"                          (eth for csc-e; s0, s1, e0, e1 for csc-mci: none\n"
"                          or udp:...), mac=ADDR sets the MAC of eth or e0\n"
"                          (e1 gets the next address). Models:\n"
"                          csc-e: Ethernet, slots 0-4, at 0x02102000+slot*0x2000\n"
"                          csc-mci: units 0-7, at 0x0210C000+unit*0x40; 2 serial\n"
"                                   ports, plus 2 Ethernet if e0 or e1 is\n"
"                                   named. IOS 11.2 needs this card for\n"
"                                   Ethernet: it has no csc-e driver\n"
"                          nvram: slot 0, configuration NVRAM at 0x020B0000\n"
"                                   (--nvram FILE fits it; --card nvram alone\n"
"                                   fits the card with no file)\n"
"                          e.g. --card csc-e@0,eth=none,mac=02:00:00:00:00:0a\n"
"                          The 2500 uses --eth0/--eth1/--serial0/--serial1\n"
"                          and a plain --mac ADDR instead.\n"
"\n"
"AGS AUX port (--platform ags only):\n"
"      --aux tcp:PORT     serve the AGS AUX line as a raw TCP byte stream on\n"
"                          127.0.0.1:PORT, one client at a time (no telnet\n"
"                          negotiation)\n"
"\n"
"Cisco 4000 Ethernet NIM (--platform c4000 only):\n"
"      --nim eim[@N][,eth=SPEC]  fit a single-port Ethernet card (EIM) in slot\n"
"                          N (0-2); N may be omitted, taking the lowest free\n"
"                          slot. SPEC is the same backend as --eth0 (none,\n"
"                          tap:NAME, udp:LPORT:HOST:RPORT), e.g.\n"
"                          --nim eim@0,eth=udp:5001:127.0.0.1:4000\n"
"\n"
"Cisco 4000 environmental control (--platform c4000 only):\n"
"      --env-tcp tcp:PORT  serve a line protocol on 127.0.0.1:PORT to read and\n"
"                          set the emulated temperature: 'temp', 'temp normal',\n"
"                          'temp hot' (one client at a time)\n"
"\n"
"Run control:\n"
"      --max-cycles N      stop after N CPU cycles (20 MHz clock)\n"
"      --until TEXT        stop once the console prints TEXT (exit 0)\n"
"  -b, --break ADDR        stop before executing ADDR (hex, repeatable)\n"
"  -w, --watch ADDR[:LEN]  log CPU reads/writes of LEN bytes at ADDR (hex)\n"
"      --watchdog          reset the board when the watchdog expires\n"
"      --timer-div N       CPU cycles per system timer tick (default 20 = 1 MHz,\n"
"                          the real clock; other values skew IOS's time)\n"
"\n"
"Debugging:\n"
"  -d, --debug             start in the debug monitor (\"help\" lists commands);\n"
"                          on a terminal breakpoints/watchpoints and Ctrl-] d\n"
"                          enter it anyway\n"
"      --load-state FILE   resume from a snapshot saved with the monitor's save\n"
"      --disasm ADDR[:N]   disassemble N (default 32) instructions at ADDR and exit;\n"
"                          with --break/--until/--max-cycles, after the run stops\n"
"      --dump ADDR[:LEN]   hex dump LEN (default 256) bytes at ADDR, same timing\n"
"  -t, --trace FILE        write an instruction trace (disassembly) to FILE\n"
"      --trace-start N     start tracing at instruction N\n"
"  -l, --log FILE          diagnostics to FILE instead of stderr\n"
"  -v, --verbose           more diagnostics (repeat for debug)\n"
"  -q, --quiet             errors only\n"
"\n"
"Console: stdin/stdout. On a terminal, Ctrl-] then q quits, b sends BREAK,\n"
"r dumps CPU registers, d enters the debug monitor.\n"
"\n"
"Exit status: 0 normal stop or --until matched, 1 error, 2 cycle limit hit\n"
"while waiting for --until, 3 CPU halted.\n", fp);
}

static void on_signal(int sig)
{
    (void)sig;
    machine_request_quit();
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

/* True when the first comma-separated part of a MODEL[@SLOT] selector names a
 * slot (MODEL@SLOT), as against a bare MODEL that takes the lowest free slot.
 * The @SLOT cards are fitted first -- both --card and --nim run a two-pass fit
 * -- so a bare MODEL then sees which slots are free. Works on the string
 * before or after the fit function has split it in place: once split, the first
 * part is NUL-terminated and still holds the '@'. */
static bool sel_has_slot(const char *s)
{
    const char *comma = strchr(s, ',');
    size_t len = comma ? (size_t)(comma - s) : strlen(s);
    return memchr(s, '@', len) != NULL;
}

int main(int argc, char **argv)
{
    enum { OPT_SCRAMBLED = 256, OPT_SAVE_NVRAM, OPT_MAX_CYCLES, OPT_UNTIL,
           OPT_WATCHDOG, OPT_TIMER_DIV, OPT_TRACE_START, OPT_FLASH_SIZE, OPT_SAVE_FLASH, OPT_DISASM, OPT_DUMP,
           OPT_TELNET, OPT_TELNET_WAIT, OPT_REALTIME, OPT_IDLE, OPT_IDLE_PC,
           OPT_UPTIME, OPT_UPTIME_WORDS,
           OPT_DEBUG, OPT_LOAD_STATE, OPT_ETH0, OPT_ETH1, OPT_SERIAL0, OPT_SERIAL1,
           OPT_TOKEN0, OPT_TOKEN1, OPT_BRI0,
           OPT_BOARD, OPT_CONFREG, OPT_NVRAM_RO, OPT_MAC, OPT_SERIAL_NUMBER, OPT_SAVE_COOKIE,
           OPT_PLATFORM, OPT_AGS_IMAGE, OPT_C4000_IMAGE, OPT_CARD, OPT_ETHERNET, OPT_SERIAL,
           OPT_AUX, OPT_ENV_TCP, OPT_NIM, OPT_C3000, OPT_LINES, OPT_LINE };
    static const struct option opts[] = {
        { "platform",      required_argument, 0, OPT_PLATFORM },
        { "ags-image",     required_argument, 0, OPT_AGS_IMAGE },
        { "c4000-image",   required_argument, 0, OPT_C4000_IMAGE },
        { "card",          required_argument, 0, OPT_CARD },
        { "nim",           required_argument, 0, OPT_NIM },
        { "aux",           required_argument, 0, OPT_AUX },
        { "env-tcp",       required_argument, 0, OPT_ENV_TCP },
        { "ethernet",      required_argument, 0, OPT_ETHERNET },
        { "serial",        required_argument, 0, OPT_SERIAL },
        { "rom",           required_argument, 0, 'r' },
        { "rom-scrambled", required_argument, 0, OPT_SCRAMBLED },
        { "flash",         required_argument, 0, 'f' },
        { "flash-size",    required_argument, 0, OPT_FLASH_SIZE },
        { "save-flash",    no_argument,       0, OPT_SAVE_FLASH },
        { "nvram",         required_argument, 0, 'n' },
        { "save-nvram",    no_argument,       0, OPT_SAVE_NVRAM },
        { "nvram-readonly", no_argument,      0, OPT_NVRAM_RO },
        { "cookie",        required_argument, 0, 'c' },
        { "ram",           required_argument, 0, 'm' },
        { "max-cycles",    required_argument, 0, OPT_MAX_CYCLES },
        { "until",         required_argument, 0, OPT_UNTIL },
        { "break",         required_argument, 0, 'b' },
        { "watch",         required_argument, 0, 'w' },
        { "watchdog",      no_argument,       0, OPT_WATCHDOG },
        { "timer-div",     required_argument, 0, OPT_TIMER_DIV },
        { "trace",         required_argument, 0, 't' },
        { "disasm",        required_argument, 0, OPT_DISASM },
        { "dump",          required_argument, 0, OPT_DUMP },
        { "telnet",        required_argument, 0, OPT_TELNET },
        { "telnet-wait",   no_argument,       0, OPT_TELNET_WAIT },
        { "realtime",      no_argument,       0, OPT_REALTIME },
        { "idle",          required_argument, 0, OPT_IDLE },
        { "idle-pc",       required_argument, 0, OPT_IDLE_PC },
        { "uptime",        required_argument, 0, OPT_UPTIME },
        { "uptime-words",  required_argument, 0, OPT_UPTIME_WORDS },
        { "debug",         no_argument,       0, OPT_DEBUG },
        { "eth0",          required_argument, 0, OPT_ETH0 },
        { "eth1",          required_argument, 0, OPT_ETH1 },
        { "serial0",       required_argument, 0, OPT_SERIAL0 },
        { "serial1",       required_argument, 0, OPT_SERIAL1 },
        { "token0",        required_argument, 0, OPT_TOKEN0 },
        { "token1",        required_argument, 0, OPT_TOKEN1 },
        { "bri0",          required_argument, 0, OPT_BRI0 },
        { "board",         required_argument, 0, OPT_BOARD },
        { "c3000",         no_argument,       0, OPT_C3000 },
        { "lines",         required_argument, 0, OPT_LINES },
        { "line",          required_argument, 0, OPT_LINE },
        { "confreg",       required_argument, 0, OPT_CONFREG },
        { "mac",           required_argument, 0, OPT_MAC },
        { "serial-number", required_argument, 0, OPT_SERIAL_NUMBER },
        { "save-cookie",   required_argument, 0, OPT_SAVE_COOKIE },
        { "load-state",    required_argument, 0, OPT_LOAD_STATE },
        { "trace-start",   required_argument, 0, OPT_TRACE_START },
        { "log",           required_argument, 0, 'l' },
        { "verbose",       no_argument,       0, 'v' },
        { "quiet",         no_argument,       0, 'q' },
        { "help",          no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };
    machine_config cfg = {
        .platform = PLATFORM_C2500,
        .rom_scrambled = -1,
        .ram_mb = 8,
        .flash_mb = 0,                 /* auto: 8, or 16 if the image needs it */
        .confreg = -1,
        .idle = -1,
        .timer_cycles_per_tick = 20,   /* 1 MHz timer clock: IOS programs 4000 for its 4 ms tick */
    };
    const char *log_path = NULL;
    const char *disasm = NULL;
    const char *dump = NULL;
    int telnet_port = 0;
    bool debug = false;
    const char *load_state = NULL;
    bool telnet_wait = false;
    /* AGS card selectors, kept verbatim until the platform is known
     * (--platform may come after them); validated before machine_init.
     * card_sels is char * because ags_declare_card splits each one in place
     * at its commas so the KEY=VALUE values keep pointing into argv.
     * --ethernet/--serial/qualified --mac are removed: --card is the only
     * way to fit or configure a card, so their selector arrays are gone. */
    enum { AGS_SEL_MAX = 32 };
    char *card_sels[AGS_SEL_MAX];
    int n_card_sels = 0;
    /* --nim (c4000 NIM cards): at most one per slot. Collected as char *
     * because c4000_parse_nim splits each in place so the eth= spec keeps
     * pointing into argv. */
    char *nim_sels[C4000_NIM_MAX];
    int n_nim_sels = 0;
    bool ram_given = false;   /* --ram was given explicitly (else the 4000 wants 16) */
    int c;

    while ((c = getopt_long(argc, argv, "r:f:n:c:m:b:w:t:l:dvqh", opts, NULL)) != -1) {
        switch (c) {
        case OPT_PLATFORM: {
            /* csc1 is a 68000: its 24 address bits cannot reach the AGS ROM
             * and I/O, so it would run through empty RAM. Refuse it; the
             * deferred csc1 boot task still needs AGS_CSC1 and the
             * 68000 case in cpu.c, which stay. */
            if (!strcmp(optarg, "csc1")) {
                fprintf(stderr, "--platform csc1: not supported yet (a 68000 "
                                "cannot reach the AGS ROM and I/O addresses)\n");
                return 1;
            }
            static const struct {
                const char    *name;
                enum emu_platform plat;
                enum emu_ags    ags;
            } plats[] = {
                { "c2500", PLATFORM_C2500, AGS_CSC2 },
                { "ags",   PLATFORM_AGS,   AGS_CSC2 },
                { "csc2",  PLATFORM_AGS,   AGS_CSC2 },
                { "csc3",  PLATFORM_AGS,   AGS_CSC3 },
                { "csc4",  PLATFORM_AGS,   AGS_CSC4 },
                { "c4000", PLATFORM_C4000, AGS_CSC2 },
            };
            bool ok = false;
            for (size_t i = 0; i < sizeof plats / sizeof plats[0]; i++)
                if (!strcmp(optarg, plats[i].name)) {
                    cfg.platform = plats[i].plat;
                    cfg.variant = plats[i].ags;
                    ok = true;
                    break;
                }
            if (!ok) {
                fprintf(stderr, "--platform: c2500, ags (=csc2), csc2, csc3, csc4, c4000\n");
                return 1;
            }
            break;
        }
        case OPT_AGS_IMAGE:   cfg.ags_image = optarg; break;
        case OPT_C4000_IMAGE: cfg.c4000_image = optarg; break;
        case OPT_CARD:
            if (n_card_sels == AGS_SEL_MAX) {
                fprintf(stderr, "too many --card options\n");
                return 1;
            }
            card_sels[n_card_sels++] = optarg;
            break;
        case OPT_NIM:
            if (n_nim_sels == C4000_NIM_MAX) {
                fprintf(stderr, "too many --nim options\n");
                return 1;
            }
            nim_sels[n_nim_sels++] = optarg;
            break;
        case OPT_ETHERNET:
            fprintf(stderr, "--ethernet was removed: use --card csc-e@N,eth=SPEC "
                    "(2500: --eth0)\n");
            return 1;
        case OPT_SERIAL:
            fprintf(stderr, "--serial was removed: use --card csc-mci@N,s0=SPEC "
                    "(2500: --serial0)\n");
            return 1;
        case 'r': cfg.rom_path = optarg; break;
        case 'f': cfg.flash_path = optarg; break;
        case 'n': cfg.nvram_path = optarg; break;
        case 'c': cfg.cookie_path = optarg; break;
        case 'm': cfg.ram_mb = (uint32_t)parse_u64(optarg, "RAM size"); ram_given = true; break;
        case 'b':
            if (cfg.n_breakpoints == (int)(sizeof cfg.breakpoints / sizeof cfg.breakpoints[0])) {
                fprintf(stderr, "too many breakpoints\n");
                return 1;
            }
            cfg.breakpoints[cfg.n_breakpoints++] = (uint32_t)strtoul(optarg, NULL, 16);
            break;
        case 'w': {
            char *end;
            if (cfg.n_watches == 8) {
                fprintf(stderr, "too many watches\n");
                return 1;
            }
            cfg.watch_addr[cfg.n_watches] = (uint32_t)strtoul(optarg, &end, 16);
            cfg.watch_len[cfg.n_watches] = *end == ':' ? (uint32_t)strtoul(end + 1, NULL, 0) : 1;
            cfg.n_watches++;
            break;
        }
        case 't': cfg.trace_path = optarg; break;
        case 'l': log_path = optarg; break;
        case 'd': debug = true; break;
        case 'v': log_verbosity++; break;
        case 'q': log_verbosity = LOG_ERROR; break;
        case OPT_SCRAMBLED:
            if (!strcmp(optarg, "auto")) cfg.rom_scrambled = -1;
            else if (!strcmp(optarg, "yes")) cfg.rom_scrambled = 1;
            else if (!strcmp(optarg, "no")) cfg.rom_scrambled = 0;
            else { fprintf(stderr, "--rom-scrambled: auto, yes or no\n"); return 1; }
            break;
        case OPT_SAVE_NVRAM:
            fprintf(stderr, "warning: --save-nvram is obsolete: NVRAM writes are saved "
                    "as they happen (--nvram-readonly to discard them)\n");
            break;
        case OPT_NVRAM_RO:    cfg.nvram_readonly = true; break;
        case OPT_FLASH_SIZE:  cfg.flash_mb = (uint32_t)parse_u64(optarg, "flash size"); break;
        case OPT_SAVE_FLASH:  cfg.save_flash = true; break;
        case OPT_DISASM:      disasm = optarg; break;
        case OPT_DUMP:        dump = optarg; break;
        case OPT_TELNET:
            telnet_port = (int)parse_u64(optarg, "port");
            if (telnet_port < 1 || telnet_port > 65535) {
                fprintf(stderr, "invalid telnet port\n");
                return 1;
            }
            break;
        case OPT_TELNET_WAIT: telnet_wait = true; break;
        case OPT_REALTIME:    cfg.realtime = true; break;
        case OPT_UPTIME: {
            char *end;
            unsigned long long v = strtoull(optarg, &end, 10);
            if (!*optarg || *end) {
                fprintf(stderr, "--uptime: seconds expected: %s\n", optarg);
                return 1;
            }
            cfg.uptime_s = v;
            break;
        }
        case OPT_UPTIME_WORDS: {                 /* CLOCK,WRAPS in hex */
            char *end, *end2;
            unsigned long ck = strtoul(optarg, &end, 16);
            unsigned long w = *end == ',' ? strtoul(end + 1, &end2, 16) : 0;
            if (*end != ',' || *end2 || !ck || !w || ck > 0xffffffffUL || w > 0xffffffffUL) {
                fprintf(stderr, "--uptime-words: CLOCK,WRAPS (hex) expected: %s\n", optarg);
                return 1;
            }
            cfg.uptime_clock = (uint32_t)ck;
            cfg.uptime_wraps = (uint32_t)w;
            break;
        }
        case OPT_IDLE_PC: {                      /* hex, with or without 0x */
            char *end;
            unsigned long v = strtoul(optarg, &end, 16);
            if (!*optarg || *end || !v || v > 0xffffffffUL) {
                fprintf(stderr, "invalid idle PC: %s\n", optarg);
                return 1;
            }
            cfg.idle_pc = (uint32_t)v;
            break;
        }
        case OPT_IDLE:
            if (!strcmp(optarg, "on"))
                cfg.idle = 1;
            else if (!strcmp(optarg, "off"))
                cfg.idle = 0;
            else if (!strcmp(optarg, "auto"))
                cfg.idle = -1;
            else {
                fprintf(stderr, "--idle: expected on, off or auto\n");
                return 1;
            }
            break;
        case OPT_DEBUG:       debug = true; break;
        case OPT_ETH0:        cfg.eth[0] = optarg; break;
        case OPT_ETH1:        cfg.eth[1] = optarg; break;
        case OPT_SERIAL0:     cfg.serial[0] = optarg; break;
        case OPT_SERIAL1:     cfg.serial[1] = optarg; break;
        case OPT_TOKEN0:      cfg.token[0] = optarg; break;
        case OPT_TOKEN1:      cfg.token[1] = optarg; break;
        case OPT_BRI0:        cfg.bri = optarg; break;
        case OPT_AUX:         cfg.aux = optarg; break;
        case OPT_ENV_TCP:     cfg.env_tcp = optarg; break;
        case OPT_BOARD:
            cfg.board = (int)parse_u64(optarg, "board");
            if (machine_board_type(cfg.board) == 0) {
                fprintf(stderr, "--board: 2501, 2502, 2503, 2504, 2511, "
                        "2513, 2514 or 2515\n");
                return 1;
            }
            break;
        case OPT_MAC:
            if (strchr(optarg, '@')) {       /* qualified: removed */
                fprintf(stderr, "--mac on the AGS: use --card csc-e@N,mac=ADDR\n");
                return 1;
            }
            if (ags_parse_mac(optarg, cfg.mac) != 0) {
                fprintf(stderr, "--mac: expected 0000.0c38.897e or 00:00:0c:38:89:7e\n");
                return 1;
            }
            if (cfg.mac[0] & 1)
                fprintf(stderr, "warning: --mac %s is a multicast address\n", optarg);
            cfg.has_mac = true;
            break;
        case OPT_SERIAL_NUMBER: {
            size_t n = strlen(optarg);
            if (n == 0 || n > 8 || strspn(optarg, "0123456789") != n) {
                fprintf(stderr, "--serial-number: up to 8 decimal digits\n");
                return 1;
            }
            /* stored as packed BCD, as IOS prints it */
            cfg.serial_number = (uint32_t)strtoul(optarg, NULL, 16);
            cfg.has_serial_number = true;
            break;
        }
        case OPT_SAVE_COOKIE: cfg.save_cookie = optarg; break;
        case OPT_C3000:       cfg.c3000 = true; break;
        case OPT_LINES:       cfg.lines = optarg; break;
        case OPT_LINE:
            if (cfg.n_line >= 16) {
                fprintf(stderr, "--line: at most 16, one per line\n");
                return 1;
            }
            cfg.line[cfg.n_line++] = optarg;
            break;
        case OPT_CONFREG: {
            char *end;
            unsigned long v = strtoul(optarg, &end, 16);   /* hex, like IOS */
            if (*optarg == '\0' || *end != '\0' || v > 0xffff) {
                fprintf(stderr, "--confreg: 16-bit hex value, e.g. 0x2102\n");
                return 1;
            }
            cfg.confreg = (int)v;
            break;
        }
        case OPT_LOAD_STATE:  load_state = optarg; break;
        case OPT_MAX_CYCLES:  cfg.max_cycles = parse_u64(optarg, "cycle count"); break;
        case OPT_UNTIL:       cfg.until = optarg; break;
        case OPT_WATCHDOG:    cfg.watchdog_reset = true; break;
        case OPT_TIMER_DIV:   cfg.timer_cycles_per_tick = (uint32_t)parse_u64(optarg, "timer divisor"); break;
        case OPT_TRACE_START: cfg.trace_start = parse_u64(optarg, "instruction number"); break;
        case 'h': usage(stdout); return 0;
        default:  usage(stderr); return 1;
        }
    }
    /* --lines/--line serve and wire the 2511's async lines:
     * board 2511 only, on every platform. */
    if ((cfg.lines || cfg.n_line) && cfg.board != 2511) {
        fprintf(stderr, "--lines/--line: only with --board 2511, whose "
                "sixteen async lines they serve\n");
        return 1;
    }
    /* Card options are platform-specific: the 2500's ports are fixed,
     * the AGS declares its Multibus cards explicitly. --platform may appear
     * anywhere, so this runs after the whole command line is parsed, before
     * machine_init. */
    if (cfg.platform == PLATFORM_C2500) {
        if (n_card_sels) {
            fprintf(stderr, "--card is AGS-only: the 2500's ports are fixed "
                    "(--eth0/--eth1/--serial0/--serial1, --mac ADDR)\n");
            return 1;
        }
        if (cfg.aux) {
            fprintf(stderr, "--aux is AGS-only: the 2500 has no AUX port\n");
            return 1;
        }
        if (cfg.c4000_image) {
            fprintf(stderr, "--c4000-image is c4000-only: the 2500 boots from flash\n");
            return 1;
        }
        if (cfg.env_tcp) {
            fprintf(stderr, "--env-tcp is c4000-only: the 2500 has no environmental controls\n");
            return 1;
        }
        if (n_nim_sels) {
            fprintf(stderr, "--nim is c4000-only: the 2500's Ethernet is fixed "
                    "(--eth0/--eth1)\n");
            return 1;
        }
        if (cfg.c3000 && (cfg.board == 2511 || cfg.board == 2513 ||
                          cfg.board == 2514 || cfg.board == 2515)) {
            fprintf(stderr, "--c3000 does not apply to --board "
                    "2511/2513/2514/2515: "
                    "use --board 2501 to 2504 to choose the interfaces\n");
            return 1;
        }
    } else if (cfg.platform == PLATFORM_C4000) {
        /* The 4000 has no Multibus cage and no 2500-style fixed Ethernet/serial
         * ports; its Ethernet NIMs are fitted with --nim. RAM defaults
         * to 16 MB: the monitor's sizing probe assumes it. */
        if (cfg.c3000) {
            fprintf(stderr, "--c3000 is 2500-only: the 4000 is its own board\n");
            return 1;
        }
        if (n_card_sels || cfg.eth[0] || cfg.eth[1] || cfg.serial[0] ||
            cfg.serial[1] || cfg.token[0] || cfg.token[1] || cfg.bri ||
            cfg.aux) {
            fprintf(stderr, "the 4000 has no Multibus cage or 2500-style fixed "
                    "ports: fit Ethernet with --nim eim@N,eth=SPEC; --card/"
                    "--eth0/--eth1/--serial0/--serial1/--token0/--token1/--bri0/"
                    "--aux do not apply\n");
            return 1;
        }
        /* Cards that name a slot (@) are fitted first, in command-line order,
         * so a bare eim (no @) then takes the lowest slot still free -- the
         * same two-pass order the AGS --card MODEL uses. */
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < n_nim_sels; i++)
                if (sel_has_slot(nim_sels[i]) == (pass == 0) &&
                    c4000_parse_nim(nim_sels[i], cfg.nim_eth) != 0)
                    return 1;
        if (!ram_given)
            cfg.ram_mb = 16;
    } else {
        if (ram_given) {
            fprintf(stderr, "the AGS RAM is fixed at 8 MB; -m/--ram does not apply\n");
            return 1;
        }
        if (cfg.c4000_image) {
            fprintf(stderr, "--c4000-image is c4000-only: the AGS loads its PROM1 "
                    "image with --ags-image\n");
            return 1;
        }
        if (cfg.env_tcp) {
            fprintf(stderr, "--env-tcp is c4000-only: the AGS has no environmental controls\n");
            return 1;
        }
        if (n_nim_sels) {
            fprintf(stderr, "--nim is c4000-only: the AGS fits cards with --card\n");
            return 1;
        }
        if (cfg.eth[0] || cfg.eth[1] || cfg.serial[0] || cfg.serial[1] ||
            cfg.token[0] || cfg.token[1] || cfg.bri) {
            fprintf(stderr, "--eth0/--eth1/--serial0/--serial1/--token0/--token1/"
                    "--bri0 are 2500-only: the AGS fits cards with --card\n");
            return 1;
        }
        if (cfg.has_mac) {
            fprintf(stderr, "--mac on the AGS: use --card csc-e@N,mac=ADDR\n");
            return 1;
        }
        if (cfg.c3000) {
            fprintf(stderr, "--c3000 is 2500-only: the AGS is its own board\n");
            return 1;
        }
        /* Cards that name a slot (@) are fitted first, in command-line order,
         * so a bare MODEL card (no @) then takes the lowest slot still free.
         * Each group keeps its command-line order. */
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < n_card_sels; i++)
                if (sel_has_slot(card_sels[i]) == (pass == 0) &&
                    ags_declare_card(&cfg.ags, card_sels[i]) != 0)
                    return 1;
        /* --nvram alone is enough to get the NVRAM card: fit it here so
         * the validation below sees the whole cage. ags_declare_card splits its
         * argument in place, so it needs a writable copy, not a string literal. */
        if (cfg.nvram_path && !ags_card_find(&cfg.ags, "nvram", 0)) {
            char nvram_sel[] = "nvram@0";
            if (ags_declare_card(&cfg.ags, nvram_sel) != 0)
                return 1;
        }
        if (ags_hw_validate(&cfg.ags) != 0)
            return 1;
    }
    if (cfg.uptime_s && !cfg.uptime_clock) {
        fprintf(stderr, "--uptime needs --uptime-words\n");
        return 1;
    }
    if (cfg.uptime_s && load_state) {
        fprintf(stderr, "--uptime cannot be used with --load-state: a snapshot keeps its own uptime\n");
        return 1;
    }
    if (!cfg.rom_path || optind != argc) {
        usage(stderr);
        return 1;
    }

    log_open(log_path);
    if (cfg.timer_cycles_per_tick != 20)
        LOGW("main", "--timer-div %u: the system timer runs at %.2f MHz instead of 1 MHz, "
             "%.1fx too %s: IOS's uptime, timers and CPUHOG reports will be wrong",
             cfg.timer_cycles_per_tick, 20.0 / cfg.timer_cycles_per_tick,
             cfg.timer_cycles_per_tick < 20 ? 20.0 / cfg.timer_cycles_per_tick
                                            : cfg.timer_cycles_per_tick / 20.0,
             cfg.timer_cycles_per_tick < 20 ? "fast" : "slow");
    if (machine_init(&cfg) != 0) {
        log_close();
        return 1;
    }
    bool run_first = cfg.n_breakpoints || cfg.until || cfg.max_cycles;
    enum stop_reason why = STOP_QUIT;
    if (run_first || !(disasm || dump)) {
        struct sigaction sa = { .sa_handler = on_signal };
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        if (console_init(telnet_port, telnet_wait) != 0) {
            machine_shutdown();
            log_close();
            return 1;
        }
        if (load_state && state_load(load_state) != 0) {
            LOGE("main", "cannot load snapshot %s", load_state);
            console_shutdown();
            machine_shutdown();
            log_close();
            return 1;
        }
        /* The monitor needs a terminal, or --debug (then it reads commands
         * from stdin, which is no longer guest input). */
        bool interactive = debug || isatty(STDIN_FILENO);
        if (debug && !isatty(STDIN_FILENO))
            console_stdin_is_guest(false);
        why = debug ? STOP_MONITOR : machine_run();
        if (interactive && (why == STOP_BREAKPOINT || why == STOP_WATCHPOINT ||
                            why == STOP_MONITOR || why == STOP_HALTED))
            why = monitor_session(why);
        console_shutdown();
        if ((log_verbosity >= LOG_INFO && !interactive) || why == STOP_HALTED ||
            why == STOP_BREAKPOINT || why == STOP_WATCHPOINT)
            machine_report(why);
    }
    if (disasm) {
        char *end;
        uint32_t pc = (uint32_t)strtoul(disasm, &end, 16);
        unsigned n = *end == ':' ? (unsigned)strtoul(end + 1, NULL, 0) : 32;
        while (n--) {
            char buf[128];
            int len = cpu_disasm(pc, buf, sizeof buf);
            printf("%08x  %s\n", pc, buf);
            pc += (uint32_t)len;
        }
    }
    if (dump) {
        char *end;
        uint32_t a = (uint32_t)strtoul(dump, &end, 16);
        uint32_t len = *end == ':' ? (uint32_t)strtoul(end + 1, NULL, 0) : 256;
        for (uint32_t i = 0; i < len; i += 16) {
            printf("%08x ", a + i);
            for (uint32_t j = 0; j < 16 && i + j < len; j++)
                printf("%s%02x", j % 4 ? "" : " ", bus_peek8(a + i + j));
            printf("\n");
        }
    }
    machine_shutdown();
    log_close();

    switch (why) {
    case STOP_HALTED:     return 3;
    case STOP_MAX_CYCLES: return cfg.until ? 2 : 0;
    default:              return 0;
    }
}
