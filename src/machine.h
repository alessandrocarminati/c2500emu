/* Cisco 2500 board: configuration, wiring and the main loop. */
#ifndef C2500_MACHINE_H
#define C2500_MACHINE_H

#include "common.h"
#include "ags_cards.h"

#define CPU_HZ 20000000u   /* 68EC030 at 20 MHz */

#define C4000_NIM_MAX 3    /* NIM slots on the Cisco 4000 core board (== C4000_EIM_SLOTS) */

typedef struct machine_config {
    enum emu_platform platform;  /* --platform: c2500 (default) or ags */
    enum emu_ags variant;        /* AGS board variant: --platform csc1..csc4 */
    struct ags_hw ags;           /* AGS Multibus cards: --card/--ethernet/... */
    const char *rom_path;
    const char *ags_image;        /* AGS: PROM1 system image (cdata) at 0x01080000 */
    const char *c4000_image;      /* c4000: IOS image served as a PROM1 EPROM block */
    const char *flash_path;      /* IOS image (flash contents), optional */
    const char *nvram_path;      /* optional */
    const char *cookie_path;     /* optional */
    int         rom_scrambled;   /* -1 auto, 0 plain, 1 scrambled */
    uint32_t    ram_mb;          /* 2500: 4/8/16; AGS: 8 (fixed); 4000: 8/16/32 */
    bool        nvram_readonly;  /* keep EEPROM writes in memory only */
    uint32_t    flash_mb;        /* 4, 8 or 16; 0 = from the image */
    bool        save_flash;      /* write flash back on exit */
    bool        watchdog_reset;
    bool        realtime;        /* throttle to wall-clock speed */
    int         idle;            /* skip IOS idle time: 1 on, 0 off, -1 = with realtime */
    uint32_t    idle_pc;         /* known idle loop PC, 0 = find it */
    /* Starting uptime (--uptime): once IOS runs, its millisecond clock is
     * advanced and its clock-wrap count set, as if it had been up this long.
     * The two RAM words are IOS-version specific (--uptime-words). */
    uint64_t    uptime_s;
    uint32_t    uptime_clock, uptime_wraps;
    uint32_t    timer_cycles_per_tick;
    const char *eth[2];          /* network backend specs, NULL = none */
    const char *serial[2];       /* serial backend specs, NULL = no cable */
    const char *token[2];        /* Token Ring backend specs, NULL = none */
    const char *bri;             /* BRI0 backend spec, NULL = none */
    const char *aux;             /* AGS AUX backend spec (tcp:PORT), NULL = none */
    const char *env_tcp;         /* c4000 env control port (tcp:PORT), NULL = none */
    const char *lines;           /* 2511 async lines backend (tcp:BASE), NULL = none */
    const char *line[16];        /* 2511: outgoing line connections (N=HOST:PORT) */
    int         n_line;          /* entries in line[] */
    /* Cisco 4000 NIM slots (--nim), c4000 only: the Ethernet backend spec per
     * slot, NULL = empty. Fitted by --nim eim@N,eth=SPEC. */
    const char *nim_eth[C4000_NIM_MAX];
    /* Cookie (board identity). Without cookie_path the cookie starts zeroed
     * and is built from these; with it, the ones given override the file. */
    int         board;           /* 0 = not given, else a --board model (2501..2515) */
    bool        c3000;           /* --c3000: the board is a Cisco 3000 (cookie processor byte 5) */
    bool        has_mac;
    uint8_t     mac[6];          /* Ethernet0; IOS derives Ethernet1 as +1 */
    bool        has_serial_number;
    uint32_t    serial_number;   /* 8 BCD digits */
    const char *save_cookie;     /* write the resulting cookie here, or NULL */
    int         confreg;         /* -1 = as in NVRAM, else the value to store */

    /* run control */
    uint64_t    max_cycles;      /* 0 = unlimited */
    const char *until;           /* stop when console output contains this */
    const char *trace_path;
    uint64_t    trace_start;     /* instruction number to start tracing at */
    uint32_t    breakpoints[16];
    int         n_breakpoints;
    uint32_t    watch_addr[8], watch_len[8];
    int         n_watches;
} machine_config;

enum stop_reason {
    STOP_QUIT, STOP_MAX_CYCLES, STOP_UNTIL, STOP_BREAKPOINT, STOP_HALTED,
    STOP_WATCHPOINT, STOP_MONITOR
};

int  machine_init(const machine_config *cfg);   /* 0 on success */
enum stop_reason machine_run(void);
/* Execute one instruction (breakpoints ignored); devices advance too.
 * Returns STOP_QUIT-like reasons or (enum stop_reason)-1 if nothing stopped. */
enum stop_reason machine_step(void);
const char *machine_stop_detail(void);   /* text for the last stop */
uint64_t machine_total_cycles(void);
void machine_shutdown(void);
void machine_report(enum stop_reason why);

/* Ask the main loop to stop (async-signal-safe). */
void machine_request_quit(void);

/* The emulated machine selected with --platform. */
enum emu_platform machine_platform(void);
/* The AGS board variant (only meaningful when machine_platform() == AGS). */
enum emu_ags machine_ags_variant(void);

/* Map a --board model (2501, 2502, ...) to the cookie's INTERFACE_* byte;
 * 0 for a model the 2500 family does not have. */
uint8_t machine_board_type(int model);

/* True when the board is a 2511 with its sixteen async lines fitted:
 * the CD2430 UARTs replace the absent-LSS probe reply. */
bool machine_has_lines(void);

/* Exact emulated time in CPU cycles, valid inside device handlers too. */
uint64_t machine_cycles(void);
/* Replace the backend of a port at run time ("cable swap").
 * port: eth0/eth1/serial0/serial1 (also e0, s1, ethernet0, ...);
 * spec: as --eth0 / --serial0. 0 on success, -1 (logged) on error. */
int  machine_set_link(const char *port, const char *spec);
void machine_links_info(FILE *fp);

/* Board reset: devices only (RESET instruction) or devices + CPU. */
void machine_reset_devices(void);
void machine_reset(void);

#endif
