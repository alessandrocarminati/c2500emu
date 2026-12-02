/* Cisco 2500 board wiring and main loop. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include "machine.h"
#include "bus.h"
#include "cpu.h"
#include "intc.h"
#include "loader.h"
#include "dev/cookie.h"
#include "dev/duart.h"
#include "dev/flash.h"
#include "dev/lance.h"
#include "dev/nvram.h"
#include "dev/sysctl.h"
#include "dev/timer.h"
#include "host/console.h"
#include "cpu/musashi/m68k.h"

#define SLICE_CYCLES 1000     /* 50 us of emulated time at 20 MHz */
#define POLL_SLICES  32       /* poll host input every 1.6 ms emulated */

static machine_config cfg;
static uint8_t  *rom;
static uint32_t  rom_size;
static FILE     *trace_fp;
static uint64_t  total_cycles;
static struct timespec t_start;
static volatile sig_atomic_t quit_requested;

void machine_request_quit(void) { quit_requested = 1; }

static double elapsed_host(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - t_start.tv_sec) + (now.tv_nsec - t_start.tv_nsec) / 1e9;
}

/* Sleep while emulated time is ahead of the wall clock. */
static void pace(void)
{
    double ahead = (double)total_cycles / CPU_HZ - elapsed_host();
    if (ahead > 0.002) {
        struct timespec ts = { .tv_sec = (time_t)ahead,
                               .tv_nsec = (long)((ahead - (double)(time_t)ahead) * 1e9) };
        nanosleep(&ts, NULL);
    }
}

void machine_reset_devices(void)
{
    sysctl_reset();
    cookie_reset();
    timer_reset();
    duart_reset();
    lance_reset();
    flash_reset();
    intc_reset();
}

void machine_reset(void)
{
    machine_reset_devices();
    cpu_reset();
    /* No boot-ROM overlay at address 0 is modelled (neither did the original):
     * take the reset vectors straight from the ROM. */
    m68k_set_reg(M68K_REG_A7, be32(rom));
    m68k_set_reg(M68K_REG_PC, be32(rom + 4));
    m68k_set_reg(M68K_REG_SR, 0x2700);
}

int machine_init(const machine_config *c)
{
    cfg = *c;
    if (cfg.ram_mb != 4 && cfg.ram_mb != 8 && cfg.ram_mb != 16) {
        LOGE("machine", "RAM size must be 4, 8 or 16 MB");
        return -1;
    }
    /* With a full 16 MB the ROM looks for separate 2 MB I/O memory at
     * 0x04000000 (the 2500's 18 MB maximum); smaller sizes carve I/O memory
     * out of main memory, and the ROM expects a bus error there. */
    bus_init(MB(cfg.ram_mb), cfg.ram_mb == 16 ? MB(2) : 0);

    rom = load_file(cfg.rom_path, &rom_size, MB(16));
    if (!rom) {
        LOGE("machine", "cannot load boot ROM %s", cfg.rom_path);
        return -1;
    }
    if (rom_prepare(rom, rom_size, cfg.rom_scrambled, cfg.rom_path) != 0)
        return -1;
    bus_set_rom(rom, rom_size);

    if (flash_init(cfg.flash_mb) != 0)
        return -1;
    if (cfg.flash_path && flash_load(cfg.flash_path) != 0) {
        LOGE("machine", "cannot load flash image %s", cfg.flash_path);
        return -1;
    }

    nvram_init();
    if (cfg.nvram_path && nvram_load(cfg.nvram_path) != 0) {
        LOGE("machine", "cannot load NVRAM image %s", cfg.nvram_path);
        return -1;
    }
    cookie_init();
    if (cfg.cookie_path && cookie_load(cfg.cookie_path) != 0) {
        LOGE("machine", "cannot load cookie image %s", cfg.cookie_path);
        return -1;
    }
    sysctl_init();
    timer_init(cfg.timer_cycles_per_tick, cfg.watchdog_reset, machine_cycles);
    duart_init(CPU_HZ);
    lance_init();

    bus_add_io(nvram_region());
    bus_add_io(sysctl_region());
    bus_add_io(cookie_region());
    bus_add_io(timer_region());
    bus_add_io(duart_region());
    bus_add_io(lance_region(0));
    bus_add_io(lance_region(1));

    cpu_init();
    if (cfg.trace_path) {
        trace_fp = fopen(cfg.trace_path, "w");
        if (!trace_fp) {
            LOGE("machine", "cannot open trace file %s", cfg.trace_path);
            return -1;
        }
        cpu_set_trace(trace_fp, cfg.trace_start);
    }
    for (int i = 0; i < cfg.n_breakpoints; i++)
        cpu_add_breakpoint(cfg.breakpoints[i]);
    for (int i = 0; i < cfg.n_watches; i++)
        cpu_add_watch(cfg.watch_addr[i], cfg.watch_len[i]);
    if (cfg.until)
        console_set_watch(cfg.until);

    machine_reset();
    return 0;
}

uint64_t machine_cycles(void)
{
    return total_cycles + (uint64_t)cpu_slice_cycles();
}

static const char *eol(void) { return console_is_raw() ? "\r\n" : "\n"; }

enum stop_reason machine_run(void)
{
    unsigned slices = 0;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    for (;;) {
        int done = cpu_run(SLICE_CYCLES);
        total_cycles += (uint64_t)done;

        uint32_t pc;
        if (cpu_breakpoint_hit(&pc)) {
            console_flush();
            LOGI("machine", "breakpoint at %08x", pc);
            return STOP_BREAKPOINT;
        }
        if (cpu_halted()) {
            console_flush();
            LOGE("machine", "CPU halted (double bus fault)");
            return STOP_HALTED;
        }

        if (timer_advance())
            machine_reset();
        duart_advance((uint64_t)done);
        lance_step();

        if (quit_requested) {
            console_flush();
            return STOP_QUIT;
        }
        if (++slices % POLL_SLICES == 0) {
            if (cfg.realtime)
                pace();
            switch (console_poll()) {
            case CONS_QUIT:
                return STOP_QUIT;
            case CONS_BREAK:
                duart_send_break();
                break;
            case CONS_REGS:
                console_flush();
                fputs(eol(), stderr);
                cpu_dump_regs(stderr, eol());
                break;
            default:
                break;
            }
        }
        if (console_watch_matched()) {
            console_flush();
            return STOP_UNTIL;
        }
        if (cfg.max_cycles && total_cycles >= cfg.max_cycles) {
            console_flush();
            return STOP_MAX_CYCLES;
        }
    }
}

void machine_report(enum stop_reason why)
{
    static const char *reasons[] = {
        "quit", "cycle limit reached", "watched output seen", "breakpoint", "CPU halted"
    };
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double host = (double)(now.tv_sec - t_start.tv_sec) + (now.tv_nsec - t_start.tv_nsec) / 1e9;
    double emu = (double)total_cycles / CPU_HZ;
    uint64_t insn = cpu_instructions();

    fprintf(stderr, "%s--- stopped: %s%s", eol(), reasons[why], eol());
    fprintf(stderr, "cycles %llu (%.3f s emulated), instructions %llu, bus errors %llu%s",
            (unsigned long long)total_cycles, emu, (unsigned long long)insn,
            (unsigned long long)cpu_bus_errors(), eol());
    if (host > 0)
        fprintf(stderr, "host time %.3f s, %.1f MIPS, %.2fx real time%s",
                host, insn / host / 1e6, emu / host, eol());
    cpu_dump_regs(stderr, eol());
}

void machine_shutdown(void)
{
    if (cfg.save_nvram && cfg.nvram_path && nvram_dirty()) {
        if (nvram_save(cfg.nvram_path) == 0)
            LOGI("machine", "NVRAM saved to %s", cfg.nvram_path);
        else
            LOGE("machine", "failed to save NVRAM to %s", cfg.nvram_path);
    }
    if (cfg.save_flash && cfg.flash_path && flash_dirty()) {
        if (flash_save(cfg.flash_path) == 0)
            LOGI("machine", "flash saved to %s", cfg.flash_path);
        else
            LOGE("machine", "failed to save flash to %s", cfg.flash_path);
    }
    if (trace_fp)
        fclose(trace_fp);
    free(rom);
    flash_free();
    bus_free();
}
