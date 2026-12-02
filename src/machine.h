/* Cisco 2500 board: configuration, wiring and the main loop. */
#ifndef C2500_MACHINE_H
#define C2500_MACHINE_H

#include "common.h"

#define CPU_HZ 20000000u   /* 68EC030 at 20 MHz */

typedef struct machine_config {
    const char *rom_path;
    const char *flash_path;      /* IOS image (flash contents), optional */
    const char *nvram_path;      /* optional */
    const char *cookie_path;     /* optional */
    int         rom_scrambled;   /* -1 auto, 0 plain, 1 scrambled */
    uint32_t    ram_mb;          /* 4, 8 or 16 */
    bool        save_nvram;      /* write NVRAM back on exit */
    uint32_t    flash_mb;        /* 4 or 8 */
    bool        save_flash;      /* write flash back on exit */
    bool        watchdog_reset;
    bool        realtime;        /* throttle to wall-clock speed */
    uint32_t    timer_cycles_per_tick;
    const char *eth[2];          /* network backend specs, NULL = none */
    const char *serial[2];       /* serial backend specs, NULL = no cable */
    int         board;           /* 0 = as in the cookie, else 2501, 2514 */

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

/* Exact emulated time in CPU cycles, valid inside device handlers too. */
uint64_t machine_cycles(void);

/* Board reset: devices only (RESET instruction) or devices + CPU. */
void machine_reset_devices(void);
void machine_reset(void);

#endif
