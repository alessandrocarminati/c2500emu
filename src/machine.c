/* Cisco 2500 board wiring and main loop; the AGS variant shares the CPU/bus
 * plumbing and substitutes its own device set (see init_ags_devices). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <time.h>
#include "machine.h"
#include "state.h"
#include "bus.h"
#include "cpu.h"
#include "intc.h"
#include "idle.h"
#include "loader.h"
#include "dev/cookie.h"
#include "dev/duart.h"
#include "dev/flash.h"
#include "dev/hd64570.h"
#include "dev/lance.h"
#include "dev/nvram.h"
#include "dev/sysctl.h"
#include "dev/timer.h"
#include "dev/tms380.h"
#include "dev/mc68302.h"
#include "dev/cd2430.h"
#include "dev/ags_sysctl.h"
#include "dev/ags_nvram.h"
#include "dev/ags_csce.h"
#include "dev/ags_mci.h"
#include "dev/c4000_sysctl.h"
#include "dev/c4000_eim.h"
#include "dev/scc.h"
#include "host/auxline.h"
#include "host/lines.h"
#include "host/env.h"
#include "host/console.h"
#include "host/net.h"
#include "cpu/musashi/m68k.h"

#define SLICE_CYCLES 1000     /* 50 us of emulated time at 20 MHz */
#define POLL_SLICES  32       /* poll host input every 1.6 ms emulated */

static machine_config cfg;
static uint8_t  *rom;
static uint8_t  *ags_img;       /* PROM1 system image (--ags-image) */
static uint8_t  *c4000_img;     /* EPROM system-image block (--c4000-image) */
static netdev   *nets[2];
static netdev   *serials[2];
static netdev   *token_nets[2];
static netdev   *bri_net;
static netdev   *mci_nets[AGS_MCI_UNITS][AGS_MCI_MAX_CHAN];
static netdev   *csce_nets[AGS_CSC_E_SLOTS];
static uint32_t  rom_size;
static FILE     *trace_fp;
static uint64_t  total_cycles;
static struct timespec t_start;
static volatile sig_atomic_t quit_requested;

void machine_request_quit(void) { quit_requested = 1; }

enum emu_platform machine_platform(void) { return cfg.platform; }

enum emu_ags machine_ags_variant(void) { return cfg.variant; }

/* --board model -> the cookie's INTERFACE_* byte (cookie.c boards[]).
 * 0 = not a 2500-family model. */
uint8_t machine_board_type(int model)
{
    switch (model) {
    case 2501: return 0x07;   /* 1E2T:   Ethernet0, Serial0/1 */
    case 2511: return 0x07;   /* 2511: the 2501 set plus 16 async lines (LSS) */
    case 2502: return 0x08;   /* 1R2T:   TokenRing0, Serial0/1 */
    case 2503: return 0x0b;   /* 1E2T1B: Ethernet0, Serial0/1, BRI0 */
    case 2504: return 0x0c;   /* 1R2T1B: TokenRing0, Serial0/1, BRI0 */
    case 2513: return 0x12;   /* 1R2T1E: TokenRing0, Serial0/1, Ethernet0 */
    case 2514: return 0x14;   /* 2E2T:   Ethernet0/1, Serial0/1 */
    case 2515: return 0x13;   /* 2R2T:   TokenRing0/1, Serial0/1 */
    default:   return 0;
    }
}

bool machine_has_lines(void)
{
    return machine_platform() == PLATFORM_C2500 && cfg.board == 2511;
}

/* The PROM1 system-image bank for the variant: CSC3/CSC4 use the 8 MB bank
 * (0x01400000); CSC1/CSC2 the ROMSIZE-derived one. */
static uint32_t ags_prom1_base(void)
{
    return (cfg.variant == AGS_CSC3 || cfg.variant == AGS_CSC4) ? PROM1_8MB
                                                                : PROM1_BASE;
}

/* ---- 4000 EPROM system-image block (--c4000-image) -------------------------
 * The 4000 has no PROM1 socket, so the monitor's system-image scan (the
 * whole EPROM window past the ROM) finds nothing and prints "No system proms
 * present". --c4000-image fabricates a system image there: a relocation header
 * (magic 0xB0EE: load address, structure size), then a cdata/cload pair
 * (magic 0xABCD, one load structure) and the file. The monitor's boot loader
 * unpacks the cload -- copying cload.len bytes from cload.addr to the
 * header's load address (0x12000) -- and prints the
 * image's F3 text/data/bss sizes. machine.c builds the block; bus.c serves it
 * like the AGS PROM1 image. */
#define C4000_IMG_BASE 0x01020000u   /* EPROM window, clear of the ROM */

static void put_be(uint8_t *p, uint32_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
}

/* Build the block for a file of `file_size` bytes mapped at `base`: a
 * malloc'd buffer of 0x2E header bytes + the file, or NULL on OOM. The header
 * is big-endian, as the 68k reads it. */
static uint8_t *c4000_build_block(const uint8_t *file, uint32_t file_size,
                                  uint32_t base)
{
    const uint32_t hdr = 0x2E;   /* relochdr 0x20 + cdata 6 + cload 8 */
    uint8_t *blk = malloc(hdr + file_size);
    if (!blk)
        return NULL;
    memset(blk, 0, hdr);
    put_be(blk + 0x00, 0xB0EE, 2);            /* relocation header: magic */
    put_be(blk + 0x02, 0x20, 2);              /* relocation header: size, skip to cdata */
    put_be(blk + 0x04, 0x00012000u, 4);       /* relocation header: load address */
    put_be(blk + 0x20, 0xABCD, 2);            /* cdata: magic */
    put_be(blk + 0x22, 1, 2);                 /* cdata: one load structure */
    /* cdata checksum: the monitor's sum over the file: rotate
     * right, add the byte, mod 2^16. */
    uint32_t sum = 0;
    for (uint32_t i = 0; i < file_size; i++)
        sum = (((sum >> 1) | ((sum & 1) << 15)) + file[i]) & 0xFFFF;
    put_be(blk + 0x24, sum, 2);
    put_be(blk + 0x26, base + hdr, 4);        /* cload: the file's EPROM address */
    put_be(blk + 0x2A, file_size, 4);         /* cload: length */
    memcpy(blk + hdr, file, file_size);
    return blk;
}

static double elapsed_host(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - t_start.tv_sec) + (now.tv_nsec - t_start.tv_nsec) / 1e9;
}

static uint64_t pace_cycles;   /* pacing baseline, reset on every machine_run() */
static double   pace_host;
static char     stop_detail[256];

const char *machine_stop_detail(void) { return stop_detail; }

/* Sleep while emulated time is ahead of the wall clock. */
static void pace(void)
{
    double ahead = (double)(total_cycles - pace_cycles) / CPU_HZ - (elapsed_host() - pace_host);
    if (ahead > 0.002) {
        struct timespec ts = { .tv_sec = (time_t)ahead,
                               .tv_nsec = (long)((ahead - (double)(time_t)ahead) * 1e9) };
        nanosleep(&ts, NULL);
    }
}

void machine_reset_devices(void)
{
    if (cfg.platform == PLATFORM_C2500) {
        sysctl_reset();
        cookie_reset();
        timer_reset();
        duart_reset();
        lance_reset();
        hd64570_reset();
        tms380_reset();
        mc68302_reset();
        cd2430_reset();
        flash_reset();
    } else if (cfg.platform == PLATFORM_C4000) {
        c4000_sysctl_reset();
        c4000_eim_reset();
        timer_reset();
        duart_reset();
        flash_reset();
    } else {
        ags_sysctl_reset();
        ags_csce_reset();
        ags_mci_reset();
        scc_reset();
        timer_reset();
    }
    intc_reset();
    idle_reset();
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

/* 2500-only devices: flash, NVRAM EEPROM, cookie, sysctl, timer, DUART,
 * LANCE, HD64570. Returns 0 on success, -1 on error. */
static int init_c2500_devices(void)
{
    if (cfg.ags_image)
        LOGW("machine", "--ags-image ignored: the 2500 boots from flash, not PROM1");
    if (!cfg.flash_mb) {
        long need = cfg.flash_path ? flash_image_need(cfg.flash_path) : 0;
        cfg.flash_mb = need > (long)MB(8) ? 16 : 8;
        if (need > (long)MB(8))
            LOGI("machine", "%s needs more than 8 MB: two 8 MB flash SIMMs (16 MB)",
                 cfg.flash_path);
    }
    if (flash_init(cfg.flash_mb) != 0)
        return -1;
    if (cfg.flash_path && flash_load(cfg.flash_path) != 0) {
        LOGE("machine", "cannot load flash image %s", cfg.flash_path);
        return -1;
    }

    nvram_init(machine_cycles, CPU_HZ);
    if (!cfg.nvram_path)
        LOGI("machine", "no --nvram: the configuration EEPROM is not backed by a file, "
             "changes are lost on exit");
    else if (nvram_open(cfg.nvram_path, cfg.nvram_readonly) != 0) {
        LOGE("machine", "cannot open NVRAM image %s", cfg.nvram_path);
        return -1;
    }
    if (cfg.confreg >= 0)
        nvram_set_confreg((uint16_t)cfg.confreg);
    if (nvram_confreg() >= 0)
        LOGI("machine", "configuration register 0x%04x", nvram_confreg());
    else
        LOGI("machine", "no configuration register in NVRAM: the boot ROM uses 0x0101 "
             "(boot ROM image, RXBOOT); --confreg 0x2102 boots flash");
    cookie_init();
    if (cfg.cookie_path) {
        if (cookie_load(cfg.cookie_path) != 0) {
            LOGE("machine", "cannot load cookie image %s", cfg.cookie_path);
            return -1;
        }
    } else {
        /* No cookie file: a blank PROM programmed from the command line.
         * Fields not given get a 2501 with a fixed MAC. */
        static const uint8_t default_mac[6] = { 0x00, 0x00, 0x0c, 0x00, 0x00, 0x01 };
        cookie_set_byte(1, 0x01);                    /* vendor: cisco */
        if (!cfg.board)
            cfg.board = 2501;
        if (!cfg.has_mac)
            cookie_set_mac(default_mac);
        LOGI("machine", "no --cookie: built from the command line%s",
             cfg.has_mac ? "" : " (default MAC 0000.0c00.0001: give each instance its own --mac)");
    }
    /* processor field: Cancun = 6 */
    if (cfg.board)
        cookie_set_board(machine_board_type(cfg.board), 6);
    if (cfg.c3000)
        cookie_set_byte(8, 5);   /* the Cisco 3000's processor byte */
    if (cfg.has_mac)
        cookie_set_mac(cfg.mac);
    if (cfg.has_serial_number)
        cookie_set_serial_number(cfg.serial_number);
    if (cfg.save_cookie) {
        if (cookie_save(cfg.save_cookie) != 0) {
            LOGE("machine", "cannot write cookie image %s", cfg.save_cookie);
            return -1;
        }
        LOGI("machine", "cookie written to %s", cfg.save_cookie);
    }
    cookie_describe();
    for (int i = 0; i < 2; i++)
        if (cfg.serial[i] && cookie_serial_ports() <= i)
            LOGW("machine", "--serial%d: the cookie's board type %02x has %d serial ports, "
                 "IOS will not see Serial%d (use --board 2501 or 2514)",
                 i, cookie_board_type(), cookie_serial_ports(), i);
    sysctl_init();
    timer_init(cfg.timer_cycles_per_tick, cfg.watchdog_reset, machine_cycles);
    duart_init(CPU_HZ);
    lance_init();
    /* Both LANCEs answer on the bus (the boot ROM probes 0x02130040
     * unguarded), but with this cookie/ROM pair the firmware never expects an
     * interrupt from the second one: it is only wired up with --eth1. */
    for (int i = 0; i < 2; i++) {
        nets[i] = net_open(cfg.eth[i]);
        if (!nets[i])
            return -1;
        lance_attach(i, nets[i]);
        LOGI("machine", "Ethernet%d: %s", i, net_describe(nets[i]));
    }

    bus_add_io(nvram_region());
    bus_add_io(sysctl_region());
    bus_add_io(cookie_region());
    /* The 3000 programs a byte-wide 8254 at 0x02120000; the AGS region is
     * exactly that, the 2500's word registers are not. */
    bus_add_io(cfg.c3000 ? ags_timer_region() : timer_region());
    bus_add_io(duart_region());
    bus_add_io(lance_region(0));
    bus_add_io(lance_region(1));
    lance_irq_enable(1, cfg.eth[1] != NULL || cookie_board_type() == 0x14);

    hd64570_init();
    for (int i = 0; i < 2; i++) {
        if (cfg.serial[i] && !strncmp(cfg.serial[i], "tap:", 4)) {
            LOGE("machine", "serial ports carry HDLC frames: use none or udp:, not tap:");
            return -1;
        }
        serials[i] = net_open(cfg.serial[i]);
        if (!serials[i])
            return -1;
        hd64570_attach(i, serials[i]);
    }
    bus_add_io(hd64570_region());
    bus_add_io(hd64570_devreg_region());
    /* Token Ring (TMS380): ring 0 at 0x02131000, ring 1 of a 2R2T
     * board at 0x02133000. Both regions answer like the LANCEs'; IOS only
     * creates the interfaces the cookie advertises. */
    tms380_init();
    for (int i = 0; i < 2; i++) {
        if (cfg.token[i] && !strncmp(cfg.token[i], "tap:", 4)) {
            LOGE("machine", "Token Ring carries frames: use none or udp:, not tap:");
            return -1;
        }
        token_nets[i] = net_open(cfg.token[i]);
        if (!token_nets[i])
            return -1;
        tms380_attach(i, token_nets[i]);
        LOGI("machine", "TokenRing%d: %s", i, net_describe(token_nets[i]));
    }
    bus_add_io(tms380_region(0));
    bus_add_io(tms380_region(1));
    /* BRI (MC68302 + TP3420): the controller at 0x02101000 and its
     * base address register at 0x021000f2. Leased lines only: there is no
     * D-channel switch, so dialled calls do not work. */
    mc68302_init();
    if (cfg.bri && !strncmp(cfg.bri, "tap:", 4)) {
        LOGE("machine", "BRI carries HDLC frames: use none or udp:, not tap:");
        return -1;
    }
    bri_net = net_open(cfg.bri);
    if (!bri_net)
        return -1;
    mc68302_attach(bri_net);
    LOGI("machine", "BRI0: %s", net_describe(bri_net));
    bus_add_io(mc68302_region());
    bus_add_io(mc68302_bar_region());
    /* Async serial block (LSS) of 2509-2512 boards: IOS probes it with
     * probe reads to tell a 2511 from a 2501; nothing is fitted.
     * The 2511 fits its CD2430 UARTs instead: the chips at
     * 0x02100000 and an LSS register that answers the probe. */
    if (machine_has_lines()) {
        cd2430_init();
        bus_add_io(cd2430_region());
        bus_add_io(cd2430_lss_region());
        /* --lines: serve the sixteen lines as raw TCP streams. */
        if (cfg.lines && lines_open(cfg.lines) != 0)
            return -1;
        /* --line: outgoing connections, with or without --lines. */
        for (int i = 0; i < cfg.n_line; i++)
            if (lines_connect(cfg.line[i]) != 0)
                return -1;
    } else {
        static const io_region lss = { .name = "lss", .base = 0x02134000, .size = 0x100,
                                       .absent = true };
        bus_add_io(&lss);
    }
    if (cfg.eth[1] && cookie_board_type() != 0x14)
        LOGW("machine", "--eth1 with a single-Ethernet cookie (type %02x, dual is 14): "
             "the boot ROM and IOS will not service its interrupts", cookie_board_type());
    return 0;
}

/* AGS: the on-board devices are the real ones (control/status, timer, SCC
 * console); the Multibus cards are declared with --card/--ethernet/--serial
 * and only the declared ones are fitted. The 2500-only options do not
 * apply and are warned about and dropped. */
static int init_ags_devices(void)
{
    if (cfg.flash_path || cfg.save_flash)
        LOGW("machine", "--flash/--save-flash ignored: the AGS has no flash "
             "(the system image comes from PROM1 or TFTP)");
    cfg.flash_path = NULL;
    if (cfg.cookie_path || cfg.board || cfg.has_serial_number ||
        cfg.save_cookie)
        LOGW("machine", "cookie options ignored: the AGS has no configuration cookie");
    cfg.cookie_path = NULL;
    cfg.save_cookie = NULL;

    /* Fit the declared Multibus cards, in declaration order:
     * nvram@0 is the NVRAM card at 0x020B0000; csc-e@N the CSC-E Ethernet at
     * 0x02102000 + N*0x2000 (the 3COM slots); csc-mci@N the CSC-MCI
     * serial and Ethernet controller at 0x0210C000 + N*0x40. An
     * Ethernet port keeps its declared MAC, else the card default for its
     * slot. */
    for (int i = 0; i < cfg.ags.n_cards; i++) {
        const ags_card *card = &cfg.ags.cards[i];
        if (!strcmp(card->model, "nvram")) {
            ags_nvram_init();
            bus_add_io(ags_nvram_region());
            if (cfg.nvram_path) {
                if (ags_nvram_open(cfg.nvram_path, cfg.nvram_readonly) != 0) {
                    LOGE("machine", "cannot open AGS NVRAM image %s",
                         cfg.nvram_path);
                    return -1;
                }
            }
        } else if (!strcmp(card->model, "csc-e")) {
            uint8_t mac[6];
            const ags_port *p = &card->ports[0];    /* Ethernet port 0 */
            if (p->has_mac)
                memcpy(mac, p->mac, sizeof mac);
            else
                ags_csce_default_mac(card->slot, mac);
            bus_add_io(ags_csce_region(card->slot, mac));
            if (p->spec) {
                /* One Ethernet frame per UDP datagram (the LANCE contract),
                 * or a "none" backend that leaves the card unwired. */
                netdev *n = net_open(p->spec);
                if (!n)
                    return -1;
                ags_csce_attach(card->slot, n);
                csce_nets[card->slot] = n;
            }
        } else if (!strcmp(card->model, "csc-mci")) {
            int nports = ags_card_n_ports(card);
            const ags_port *e0 = &card->ports[AGS_MCI_SERIAL_PORTS];
            uint8_t mac[6] = { 0x02, 0, 0, 0, (uint8_t)(0x10 + card->slot), 0x01 };
            if (e0->has_mac)
                memcpy(mac, e0->mac, sizeof mac);
            bus_add_io(ags_mci_region(card->slot, AGS_MCI_SERIAL_PORTS));
            ags_mci_set_ethernet(card->slot, nports - AGS_MCI_SERIAL_PORTS, mac);
            /* One frame per datagram: HDLC on s0/s1 (the HD64570 contract),
             * Ethernet on e0/e1 (the LANCE contract). */
            for (int p = 0; p < nports; p++) {
                const ags_port *port = &card->ports[p];
                if (!port->spec)
                    continue;
                if (!strncmp(port->spec, "tap:", 4)) {
                    LOGE("machine", "MCI ports carry framed data: use "
                         "none or udp:, not tap:");
                    return -1;
                }
                netdev *n = net_open(port->spec);
                if (!n)
                    return -1;
                ags_mci_attach(card->slot, p, n);
                mci_nets[card->slot][p] = n;
            }
        } else {
            LOGE("machine", "unknown card model '%s' (validated already?)",
                 card->model);
            return -1;
        }
    }

    /* One line per fitted card and port, named as --card spells them,
     * so a forgotten cable is visible at start-up. An empty cage says so. */
    if (cfg.ags.n_cards == 0) {
        LOGI("machine", "no cards fitted");
    } else {
        for (int i = 0; i < cfg.ags.n_cards; i++) {
            const ags_card *card = &cfg.ags.cards[i];
            if (!strcmp(card->model, "nvram")) {
                LOGI("machine", "%s@%d: %s", card->model, card->slot,
                     cfg.nvram_path ? cfg.nvram_path : "no file");
            } else if (!strcmp(card->model, "csc-e")) {
                LOGI("machine", "%s@%d/%s: %s", card->model, card->slot,
                     ags_port_name(card, 0),
                     net_describe(csce_nets[card->slot]));
            } else if (!strcmp(card->model, "csc-mci")) {
                int nports = ags_card_n_ports(card);
                for (int p = 0; p < nports; p++)
                    LOGI("machine", "%s@%d/%s: %s", card->model, card->slot,
                         ags_port_name(card, p),
                         net_describe(mci_nets[card->slot][p]));
            }
        }
    }

    ags_sysctl_init(cfg.confreg,
                    cfg.variant == AGS_CSC3 ? 1 : cfg.variant == AGS_CSC4 ? 2 : 0);
    if (cfg.confreg >= 0)
        LOGI("machine", "configuration register 0x%04x (status register, inverted "
             "on read)", cfg.confreg);
    else
        LOGI("machine", "no --confreg: confreg 0xffff (bootfile 0xf: no autoboot, "
             "straight to the monitor prompt)");
    bus_add_io(ags_ctl_region());
    bus_add_io(ags_status_region());
    timer_init(cfg.timer_cycles_per_tick, cfg.watchdog_reset, machine_cycles);
    bus_add_io(ags_timer_region());
    scc_init();
    bus_add_io(scc_region());
    static const char *const names[] = { "csc1", "csc2", "csc3", "csc4" };
    LOGI("machine", "AGS platform (%s): control/status registers, 8254 timer, "
         "SCC console, %d Multibus card%s fitted", names[cfg.variant],
         cfg.ags.n_cards, cfg.ags.n_cards == 1 ? "" : "s");
    return 0;
}

/* Cisco 4000: the on-board devices are the real ones -- control and
 * shared-memory/status registers, the 8254 timer (the AGS model: 0x02120000 +
 * TCONTROL 0x02120040) and the DUART console on channel A. There is no
 * Multibus cage, no flash and no cookie yet.
 * RAM defaults to 16 MB: the monitor's sizing probe assumes it. */
static int init_c4000_devices(void)
{
    if (cfg.ags_image)
        LOGW("machine", "--ags-image ignored: the 4000 has no PROM1 system image");
    /* System flash: the 2500's flash model, fitted at 0x03000000. The
     * monitor sizes it by touching 1 MB blocks until a bus error, so bus.c
     * faults past the fitted size. Default 4 MB; --flash-size selects the
     * size (and thus the Intel chip), --flash loads an image. */
    if (!cfg.flash_mb)
        cfg.flash_mb = 4;
    if (flash_init(cfg.flash_mb) != 0)
        return -1;
    if (cfg.flash_path && flash_load(cfg.flash_path) != 0) {
        LOGE("machine", "cannot load flash image %s", cfg.flash_path);
        return -1;
    }
    if (cfg.cookie_path || cfg.board || cfg.has_serial_number || cfg.save_cookie)
        LOGW("machine", "cookie options ignored: the 4000 has no cookie yet");
    cfg.cookie_path = NULL;
    cfg.save_cookie = NULL;
    if (cfg.ags.n_cards)
        LOGW("machine", "--card ignored: the 4000 has no Multibus cage "
             "(its Ethernet NIMs use --nim)");

    nvram_init(machine_cycles, CPU_HZ);
    nvram_set_immediate();   /* the 4000's NVRAM driver does not poll */
    if (!cfg.nvram_path)
        LOGI("machine", "no --nvram: the configuration EEPROM is not backed by a file, "
             "changes are lost on exit");
    else if (nvram_open(cfg.nvram_path, cfg.nvram_readonly) != 0) {
        LOGE("machine", "cannot open NVRAM image %s", cfg.nvram_path);
        return -1;
    }
    if (cfg.confreg >= 0)
        nvram_set_confreg((uint16_t)cfg.confreg);

    c4000_sysctl_reset();
    if (cfg.has_mac)
        c4000_cookie_set_mac(cfg.mac);   /* --mac: the board cookie's Ethernet address */
    timer_init(cfg.timer_cycles_per_tick, cfg.watchdog_reset, machine_cycles);
    duart_init(CPU_HZ);

    bus_add_io(c4000_ctl_region());
    bus_add_io(c4000_status_region());
    bus_add_io(c4000_shmem_region());
    bus_add_io(c4000_cookie_region());
    bus_add_io(nvram_region());
    bus_add_io(ags_timer_region());
    bus_add_io(duart_region());

    /* Ethernet NIMs: fit the --nim cards, each a LANCE unit in its slot
     * plus the card registers, and wire the level-3 vector provider. */
    if (c4000_eim_init(cfg.nim_eth) != 0)
        return -1;

    if (cfg.env_tcp && env_open(cfg.env_tcp) != 0)
        return -1;

    LOGI("machine", "Cisco 4000: control/status registers, board cookie, "
         "1 MB shmem window, 8254 timer, DUART console (channel A)");
    return 0;
}

static bool uptime_pending;          /* --uptime not yet applied (once per run) */

int machine_init(const machine_config *c)
{
    cfg = *c;
    uptime_pending = cfg.uptime_s && cfg.uptime_clock && cfg.uptime_wraps;
    /* RAM size is platform-specific: the 2500 takes 4/8/16 MB; the AGS is
     * fixed at 8 MB (its ROM sizes RAM by bus-errors above the installed
     * size, and main rejects -m for it); the 4000 takes 8/16 MB of main RAM
     * or, at 32, main plus a 16 MB expansion bank (rev-2 hardware). The 4000
     * hardware also has a 4 MB setting, but the emulator's RAM wraps at the
     * installed size, so the monitor's sizing probe misreads 4 MB as 8 MB;
     * 4 MB could not run an image anyway, so it is not offered. */
    bool ram_ok;
    switch (cfg.platform) {
    case PLATFORM_C2500:
        ram_ok = (cfg.ram_mb == 4 || cfg.ram_mb == 8 || cfg.ram_mb == 16);
        break;
    case PLATFORM_AGS:
        ram_ok = (cfg.ram_mb == 8);
        break;
    case PLATFORM_C4000:
        ram_ok = (cfg.ram_mb == 8 || cfg.ram_mb == 16 || cfg.ram_mb == 32);
        break;
    default:
        ram_ok = false;
        break;
    }
    if (!ram_ok) {
        LOGE("machine", "RAM size %u MB not valid for this platform "
                        "(2500: 4/8/16, AGS: 8 fixed, 4000: 8/16/32)",
             cfg.ram_mb);
        return -1;
    }
    bus_set_platform(cfg.platform);
    /* With a full 16 MB the 2500 ROM looks for separate 2 MB I/O memory at
     * 0x04000000 (the 2500's 18 MB maximum); smaller sizes carve I/O memory
     * out of main memory, and the ROM expects a bus error there. A Cisco 3000
     * always has the separate 2 MB, whatever the RAM size. The AGS has
     * no separate I/O memory, and its RAM does not alias: everything at or
     * above the installed size bus-errors, which is how the ROM sizes it. */
    bus_init(MB(cfg.ram_mb),
             (cfg.platform == PLATFORM_C2500 &&
              (cfg.ram_mb == 16 || cfg.c3000)) ? MB(2) : 0);
    if (cfg.platform == PLATFORM_AGS)
        bus_set_ram_limit(MB(cfg.ram_mb));

    rom = load_file(cfg.rom_path, &rom_size, MB(16));
    if (!rom) {
        LOGE("machine", "cannot load boot ROM %s", cfg.rom_path);
        return -1;
    }
    if (rom_prepare(rom, rom_size, cfg.rom_scrambled, cfg.rom_path) != 0)
        return -1;
    bus_set_rom(rom, rom_size);
    if (cfg.platform == PLATFORM_AGS && cfg.ags_image) {
        uint32_t img_size;
        uint32_t base = ags_prom1_base();
        ags_img = load_file(cfg.ags_image, &img_size, MB(4));
        if (!ags_img) {
            LOGE("machine", "cannot load AGS system image %s", cfg.ags_image);
            return -1;
        }
        bus_set_ags_image(ags_img, img_size, base);
        LOGI("machine", "AGS system image %s (%u KB) at %08x", cfg.ags_image,
             img_size >> 10, base);
    }
    if (cfg.platform == PLATFORM_C4000 && cfg.c4000_image) {
        uint32_t file_size, max = 0x02000000u - C4000_IMG_BASE - 0x2E;
        uint8_t *file = load_file(cfg.c4000_image, &file_size, MB(16));
        if (!file) {
            LOGE("machine", "cannot load 4000 system image %s", cfg.c4000_image);
            return -1;
        }
        /* The block (header + file) must stay inside the EPROM window, below
         * 0x02000000, or the monitor's scan would walk off the end of it. */
        if (file_size > max) {
            LOGE("machine", "4000 system image %s is %u bytes: the EPROM block "
                 "must fit below 0x02000000 (at most %u bytes)",
                 cfg.c4000_image, file_size, max);
            free(file);
            return -1;
        }
        c4000_img = c4000_build_block(file, file_size, C4000_IMG_BASE);
        free(file);
        if (!c4000_img) {
            LOGE("machine", "out of memory building the 4000 EPROM block");
            return -1;
        }
        bus_set_c4000_image(c4000_img, 0x2E + file_size, C4000_IMG_BASE);
        LOGI("machine", "4000 system image %s (%u KB) as an EPROM block at %08x",
             cfg.c4000_image, (0x2E + file_size) >> 10, C4000_IMG_BASE);
    }

    idle_init(cfg.idle > 0 || (cfg.idle < 0 && cfg.realtime), cfg.idle_pc,
              machine_cycles, CPU_HZ);

    if (cfg.platform == PLATFORM_C2500) {
        if (init_c2500_devices() != 0)
            return -1;
    } else if (cfg.platform == PLATFORM_C4000) {
        if (init_c4000_devices() != 0)
            return -1;
    } else {
        if (init_ags_devices() != 0)
            return -1;
        if (cfg.aux && auxline_open(cfg.aux) != 0)
            return -1;
    }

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
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    return 0;
}

/* port name -> kind ('e' or 's') and unit, -1 if unknown */
static int parse_port(const char *p, char *kind)
{
    static const char *eth[] = { "ethernet", "eth", "e" };
    static const char *ser[] = { "serial", "s" };
    for (int k = 0; k < 2; k++) {
        const char **names = k ? ser : eth;
        int n = k ? 2 : 3;
        for (int j = 0; j < n; j++) {
            size_t l = strlen(names[j]);
            if (!strncasecmp(p, names[j], l) && (p[l] == '0' || p[l] == '1') && !p[l + 1]) {
                *kind = k ? 's' : 'e';
                return p[l] - '0';
            }
        }
    }
    return -1;
}

int machine_set_link(const char *port, const char *spec)
{
    if (cfg.platform == PLATFORM_AGS) {
        int pidx = -1;
        ags_card *card = ags_find_port(&cfg.ags, port, &pidx);
        if (!card) {
            LOGE("machine", "no such port '%s' (use MODEL@SLOT/NAME)", port);
            return -1;
        }
        if (!strncmp(spec, "tap:", 4)) {
            LOGE("machine", "AGS card ports carry framed data: use none or "
                 "udp:, not tap:");
            return -1;
        }
        netdev *n = net_open(spec);      /* open first: keep the old one on error */
        if (!n)
            return -1;
        /* Attach before freeing the old backend: ags_mci_attach reads the
         * card's current netdev to report a carrier change, and machine.c's
         * mci_nets/csce_nets entry and the card's own reference are the same
         * pointer, so closing it first would dangle inside the attach. */
        if (!strcmp(card->model, "csc-e")) {
            ags_csce_attach(card->slot, n);
            net_close(csce_nets[card->slot]);
            csce_nets[card->slot] = n;
        } else {
            ags_mci_attach(card->slot, pidx, n);
            net_close(mci_nets[card->slot][pidx]);
            mci_nets[card->slot][pidx] = n;
        }
        LOGI("machine", "%s@%d/%s: %s", card->model, card->slot,
             ags_port_name(card, pidx), net_describe(n));
        return 0;
    }
    char kind;
    int u = parse_port(port, &kind);
    if (u < 0) {
        LOGE("machine", "unknown port '%s' (eth0, eth1, serial0, serial1)", port);
        return -1;
    }
    if (kind == 's' && !strncmp(spec, "tap:", 4)) {
        LOGE("machine", "serial ports carry HDLC frames: use none or udp:, not tap:");
        return -1;
    }
    netdev *n = net_open(spec);          /* open first: keep the old one on error */
    if (!n)
        return -1;
    if (kind == 'e') {
        net_close(nets[u]);
        nets[u] = n;
        lance_attach(u, n);
        if (u == 1)
            lance_irq_enable(1, net_connected(n) || cookie_board_type() == 0x14);
        LOGI("machine", "Ethernet%d: %s", u, net_describe(n));
    } else {
        net_close(serials[u]);
        serials[u] = n;
        hd64570_attach(u, n);
        hd64570_cable_changed(u);
        if (net_connected(n) && cookie_serial_ports() <= u)
            LOGW("machine", "Serial%d: the board (cookie type %02x) has no such port",
                 u, cookie_board_type());
        LOGI("machine", "Serial%d: %s", u, net_describe(n));
    }
    return 0;
}

void machine_links_info(FILE *fp)
{
    if (cfg.platform == PLATFORM_AGS) {
        bool any = false;
        for (int i = 0; i < cfg.ags.n_cards; i++) {
            const ags_card *c = &cfg.ags.cards[i];
            if (!strcmp(c->model, "csc-e")) {
                fprintf(fp, "csc-e@%d/%s     CSC-E: %s\n",
                        c->slot, ags_port_name(c, 0),
                        net_describe(csce_nets[c->slot]));
                any = true;
            } else if (!strcmp(c->model, "csc-mci")) {
                int nports = ags_card_n_ports(c);
                for (int p = 0; p < nports; p++) {
                    fprintf(fp, "csc-mci@%d/%s   CSC-MCI: %s\n",
                            c->slot, ags_port_name(c, p),
                            net_describe(mci_nets[c->slot][p]));
                    any = true;
                }
            }
        }
        if (!any)
            fputs("no cards fitted\n", fp);
        return;
    }
    for (int i = 0; i < 2; i++)
        fprintf(fp, "Ethernet%d  %s\n", i, net_describe(nets[i]));
    for (int i = 0; i < 2; i++)
        fprintf(fp, "Serial%d    %s%s\n", i, net_describe(serials[i]),
                cookie_serial_ports() <= i ? "  (board has no such port)" : "");
}

uint64_t machine_cycles(void)
{
    return total_cycles + (uint64_t)cpu_slice_cycles();
}

/* IOS is idle in its scheduler loop: let time run to the next event, unless
 * something must happen before it. Returns the cycles skipped. */
static uint64_t idle_skip(void)
{
    if (intc_level() != 0)
        return 0;
    if ((cfg.platform == PLATFORM_C2500 || cfg.platform == PLATFORM_C4000) &&
        (nvram_busy() || duart_timed_event()))
        return 0;
    uint64_t n = timer_cycles_to_event();
    if (n == UINT64_MAX || n == 0)
        return 0;
    if (cfg.max_cycles && total_cycles + n > cfg.max_cycles)
        n = cfg.max_cycles > total_cycles ? cfg.max_cycles - total_cycles : 0;
    return n;
}

static const char *eol(void) { return console_is_raw() ? "\r\n" : "\n"; }

#define RUNNING ((enum stop_reason)-1)

/* --uptime: IOS keeps a 32-bit millisecond clock and counts its wraps (49.7
 * days each); "show version" adds the two. Applied once, as soon as the CPU
 * runs from flash (IOS, not the boot ROM) and the clock has passed 5 s: the
 * whole wraps go into the count, the rest is added to the clock in ONE jump.
 * Every timer already scheduled sees the jump as elapsed time, and IOS
 * compares timers by signed difference, so the jump stays below 2^31 ms
 * (24.8 days) with a margin. A longer rest is cut to that: the uptime shown
 * is then up to 25 days short. (Two smaller jumps do not work: a timer not
 * re-armed in between ends up 2^31 ms "in the future" and stalls; seen on
 * DECnet routing updates.) */
static void uptime_apply(void)
{
    uint32_t pc;
    cpu_get_reg_by_name("pc", &pc);
    if ((pc & 0xff000000u) != 0x03000000u)
        return;
    bus_fault f = { 0 };
    uint32_t ms = bus_read(cfg.uptime_clock, 4, &f);
    if (f.faulted || ms < 5000)
        return;
    uptime_pending = false;
    uint64_t total = cfg.uptime_s * 1000u;
    uint32_t wraps = (uint32_t)(total >> 32);
    uint32_t add = (uint32_t)(total & 0xffffffffu);
    const uint32_t max_add = 0x7fffffffu - 3600u * 1000u;
    bool cut = add > max_add;
    if (cut)
        add = max_add;
    bus_write(cfg.uptime_clock, 4, ms + add, &f);
    bus_write(cfg.uptime_wraps, 4, wraps, &f);
    if (f.faulted)
        LOGE("machine", "--uptime: bus error at %08x/%08x", cfg.uptime_clock, cfg.uptime_wraps);
    else
        LOGI("machine", "--uptime %llu s: wraps %08x = %u, clock %08x +%u ms%s",
             (unsigned long long)cfg.uptime_s, cfg.uptime_wraps, wraps, cfg.uptime_clock, add,
             cut ? " (cut to one safe jump: shown up to 25 days short)" : "");
}

/* Run the CPU for up to `cycles`, then bring the devices up to date. */
static enum stop_reason run_slice(int cycles, bool poll_host)
{
    static unsigned slices;
    int done = cpu_run(cycles);
    total_cycles += (uint64_t)done;
    uint64_t advanced = (uint64_t)done;
    bool skipped = false;
    if (idle_skip_pending) {
        idle_skip_pending = false;
        uint64_t n = poll_host ? idle_skip() : 0;
        idle_skipped(n);
        total_cycles += n;
        advanced += n;
        skipped = n != 0;
    }

    uint32_t pc;
    if (cpu_breakpoint_hit(&pc)) {
        snprintf(stop_detail, sizeof stop_detail, "breakpoint at %08x", pc);
        return STOP_BREAKPOINT;
    }

    if (timer_advance())
        machine_reset();
    if (uptime_pending)
        uptime_apply();
    if (cfg.platform == PLATFORM_C2500) {
        duart_advance(advanced);
        lance_step();
        hd64570_step();
        tms380_step();
        mc68302_advance(advanced);
        if (machine_has_lines())
            cd2430_advance(advanced);
        nvram_step();
    } else if (cfg.platform == PLATFORM_C4000) {
        duart_advance(advanced);
        nvram_step();
    } else {
        scc_advance(advanced);
    }

    if (cpu_watch_hit(stop_detail, sizeof stop_detail))
        return STOP_WATCHPOINT;
    if (cpu_halted()) {
        snprintf(stop_detail, sizeof stop_detail, "CPU halted (double bus fault)");
        return STOP_HALTED;
    }
    if (quit_requested)
        return STOP_QUIT;
    if (poll_host && (++slices % POLL_SLICES == 0 || skipped)) {
        idle_poll();
        if (cfg.realtime)
            pace();
        lance_poll_rx();
        hd64570_poll_rx();
        tms380_poll_rx();
        mc68302_poll_rx();
        if (machine_has_lines())
            cd2430_poll();
        ags_mci_poll();
        ags_csce_poll();
        env_poll();
        switch (console_poll()) {
        case CONS_QUIT:
            return STOP_QUIT;
        case CONS_MONITOR:
            snprintf(stop_detail, sizeof stop_detail, "interrupted by user");
            return STOP_MONITOR;
        case CONS_BREAK:
            if (cfg.platform == PLATFORM_AGS)
                scc_send_break();
            else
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
        console_watch_consume();   /* one-shot: let a resumed run continue */
        return STOP_UNTIL;
    }
    if (cfg.max_cycles && total_cycles >= cfg.max_cycles)
        return STOP_MAX_CYCLES;
    return RUNNING;
}

enum stop_reason machine_run(void)
{
    enum stop_reason why;

    stop_detail[0] = 0;
    pace_cycles = total_cycles;
    pace_host = elapsed_host();
    while ((why = run_slice(SLICE_CYCLES, true)) == RUNNING)
        ;
    console_flush();
    if (why == STOP_HALTED)
        LOGE("machine", "%s", stop_detail);
    return why;
}

enum stop_reason machine_step(void)
{
    enum stop_reason why;

    stop_detail[0] = 0;
    cpu_bp_enable(false);
    why = run_slice(1, false);
    cpu_bp_enable(true);
    console_flush();
    return why;
}

uint64_t machine_total_cycles(void) { return total_cycles; }

void machine_report(enum stop_reason why)
{
    static const char *reasons[] = {
        "quit", "cycle limit reached", "watched output seen", "breakpoint", "CPU halted",
        "watchpoint", "monitor"
    };
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double host = (double)(now.tv_sec - t_start.tv_sec) + (now.tv_nsec - t_start.tv_nsec) / 1e9;
    double emu = (double)total_cycles / CPU_HZ;
    uint64_t insn = cpu_instructions();

    fprintf(stderr, "%s--- stopped: %s%s%s%s", eol(), reasons[why], stop_detail[0] ? ": " : "",
            stop_detail, eol());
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
    nvram_close();
    ags_nvram_close();
    if (cfg.save_flash && cfg.flash_path && flash_dirty()) {
        if (flash_save(cfg.flash_path) == 0)
            LOGI("machine", "flash saved to %s", cfg.flash_path);
        else
            LOGE("machine", "failed to save flash to %s", cfg.flash_path);
    }
    if (trace_fp)
        fclose(trace_fp);
    free(rom);
    free(ags_img);
    free(c4000_img);
    flash_free();
    for (int i = 0; i < 2; i++) {
        net_close(nets[i]);
        net_close(serials[i]);
        net_close(token_nets[i]);
        nets[i] = serials[i] = token_nets[i] = NULL;
    }
    net_close(bri_net);
    bri_net = NULL;
    for (int i = 0; i < AGS_MCI_UNITS; i++)
        for (int p = 0; p < AGS_MCI_MAX_CHAN; p++) {
            net_close(mci_nets[i][p]);
            mci_nets[i][p] = NULL;
        }
    for (int i = 0; i < AGS_CSC_E_SLOTS; i++) {
        net_close(csce_nets[i]);
        csce_nets[i] = NULL;
    }
    auxline_close();
    lines_close();
    env_close();
    bus_free();
}

void machine_state(state *s)
{
    /* Identify the machine: platform, AGS variant and the fitted Multibus
     * card set (CSC-E slots, MCI units and in bits 8-15
     * those with Ethernet, NVRAM card). A snapshot of a
     * different configuration must be refused whatever the rest of the state
     * holds. On the 2500 the AGS half is all zero. */
    uint32_t hw[5] = { 0, 0, 0, 0, 0 };
    hw[0] = (uint32_t)cfg.platform;
    if (cfg.platform == PLATFORM_AGS) {
        hw[1] = (uint32_t)cfg.variant;
        for (int i = 0; i < cfg.ags.n_cards; i++) {
            const ags_card *c = &cfg.ags.cards[i];
            if (!strcmp(c->model, "csc-e"))
                hw[2] |= 1u << c->slot;
            else if (!strcmp(c->model, "csc-mci"))
                hw[3] |= (ags_card_n_ports(c) > AGS_MCI_SERIAL_PORTS ? 0x101u
                                                                     : 1u) << c->slot;
            else if (!strcmp(c->model, "nvram"))
                hw[4] = 1;
        }
    }
    state_match(s, "hw", hw, sizeof hw);
    if (cfg.platform == PLATFORM_AGS) {
        ags_csce_state(s);
        ags_mci_state(s);
    }
    state_field(s, "cycles", &total_cycles, sizeof total_cycles);
    if (state_loading(s))
        idle_reset();
}
