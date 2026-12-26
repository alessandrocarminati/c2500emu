/* Firmware-free regressions through the real MCI register file, UDP
 * backend, interrupt controller and snapshot implementation. */
#include <arpa/inet.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "bus.h"
#include "cpu/musashi/m68k.h"
#include "dev/ags_mci.h"
#include "dev/ags_sysctl.h"
#include "dev/c4000_sysctl.h"
#include "dev/flash.h"
#include "host/console.h"
#include "intc.h"

/* No CPU or unrelated board devices are fitted. Only the CPU/logging hooks
 * and unrelated snapshot describers are replaced, never MCI/net/state/intc/bus. */
void m68k_set_irq(unsigned int level) { (void)level; }
unsigned int m68k_get_reg(void *context, m68k_register_t reg)
{
    (void)context;
    (void)reg;
    return 0;
}
bool console_is_raw(void) { return false; }
void machine_state(state *s) { ags_mci_state(s); }
void cpu_state(state *s) { (void)s; }
void sysctl_state(state *s) { (void)s; }
void nvram_state(state *s) { (void)s; }
void cookie_state(state *s) { (void)s; }
void timer_state(state *s) { (void)s; }
void duart_state(state *s) { (void)s; }
void scc_state(state *s) { (void)s; }
void ags_sysctl_state(state *s) { (void)s; }
void ags_nvram_state(state *s) { (void)s; }
void c4000_sysctl_state(state *s) { (void)s; }
void lance_state(state *s) { (void)s; }
void c4000_eim_state(state *s) { (void)s; }
void flash_state(state *s) { (void)s; }
void hd64570_state(state *s) { (void)s; }
void tms380_state(state *s) { (void)s; }
void mc68302_state(state *s) { (void)s; }
void cd2430_state(state *s) { (void)s; }

/* Only the fitted I/O region is used, not flash or parity-backed RAM. */
static _Noreturn void unexpected_handler(const char *name)
{
    fprintf(stderr, "unexpected bus handler: %s\n", name);
    abort();
}

uint32_t flash_read(uint32_t off, int size)
{
    (void)off; (void)size;
    unexpected_handler(__func__);
}

void flash_write(uint32_t off, int size, uint32_t val)
{
    (void)off; (void)size; (void)val;
    unexpected_handler(__func__);
}

uint8_t flash_peek8(uint32_t off)
{
    (void)off;
    unexpected_handler(__func__);
}

uint32_t flash_size(void)
{
    unexpected_handler(__func__);
}

bool ags_sysctl_evenpar(void) { unexpected_handler(__func__); }
void ags_sysctl_parity_error(uint32_t lane_mask)
{
    (void)lane_mask;
    unexpected_handler(__func__);
}

bool c4000_sysctl_evenpar(void) { unexpected_handler(__func__); }
bool c4000_sysctl_parity_error(uint32_t lanes)
{
    (void)lanes;
    unexpected_handler(__func__);
}

uint8_t c4000_shmem_dma_read8(uint32_t off)
{
    (void)off;
    unexpected_handler(__func__);
}

void c4000_shmem_dma_write8(uint32_t off, uint8_t v)
{
    (void)off; (void)v;
    unexpected_handler(__func__);
}

/* Public register/command values. */
enum { R_CMD = 0, R_ARG = 2, R_READ = 4, R_WRITE0 = 8, R_WRITE1 = 12,
       R_RXSTATUS = 16, R_RXLENGTH = 18, R_RXTYPE = 20, R_MEMX = 24 };
enum { CMD_RESET = 1, CMD_SELECT = 3, CMD_MEMD_SELECT = 4, CMD_RX_SELECT = 5,
       CMD_TX0_SELECT = 6, CMD_TX1_SELECT = 7, CMD_RX_SETUP = 8, CMD_ASR = 9,
       CMD_CONDITIONS = 10, CMD_RX_MOVE = 11, CMD_INTERRUPT = 12,
       CMD_RX_FLUSH = 13, CMD_TX0_RESERVE = 14, CMD_TX1_RESERVE = 15,
       CMD_OVERHEAD = 21, CMD_BUFFERSIZE = 22, CMD_TX_ALLOCATE = 23,
       CMD_STATUS = 32, CMD_STATION = 33, CMD_AF_SELECT = 34,
       CMD_AF_READ = 35, CMD_AF_WRITE = 36, CMD_CARRIER = 37, CMD_TX0_START = 39,
       CMD_TX1_START = 40, CMD_RX_ALLOCATE = 41 };
enum { RSP_OK = 0, RSP_FNV = 0x8005, RSP_IVO = 0x8006, RSP_CMD = 0x8008,
       IF_ENABLE = 0, IF_DISABLE = 1, IF_LOOPBACK = 2, COND_DCD = 0x4000,
       RX_OFFSET = 48, ETH_OFFSET = 43, BUFFER_WORDS = 760,
       SLOT_WORDS = 810, MAX_FRAME = 4500, IRQ = 3 };

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); \
        return false; \
    } \
} while (0)

static const io_region *r;
static struct {
    netdev *net;
    int peer;
    struct sockaddr_in device;
} links[2] = { { .peer = -1 }, { .peer = -1 } };
static char snapshot_path[PATH_MAX];
static const uint8_t packet[] = { 0x0f, 0x00, 0x08, 0x00, 0x11,
                                  0x22, 0x33, 0x44, 0x55 };

static uint16_t command(uint16_t cmd, uint16_t arg)
{
    r->write16(r->opaque, R_ARG, arg);
    r->write16(r->opaque, R_CMD, cmd);
    return r->read16(r->opaque, R_CMD);
}

static uint16_t argument(void) { return r->read16(r->opaque, R_ARG); }

static bool quiet(int fd)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    return poll(&p, 1, 0) == 0;
}

static bool received(int ch, const uint8_t *expected, size_t len)
{
    uint8_t buf[MAX_FRAME + 1];
    struct pollfd p = { .fd = links[ch].peer, .events = POLLIN };
    REQUIRE(poll(&p, 1, 1000) == 1);
    REQUIRE(p.revents & POLLIN);
    ssize_t n = recv(p.fd, buf, sizeof buf, MSG_TRUNC);
    if (n != (ssize_t)len) {
        fprintf(stderr, "received: channel %d length %zd, expected %zu\n", ch, n, len);
        return false;
    }
    REQUIRE(memcmp(buf, expected, len) == 0);
    REQUIRE(quiet(p.fd));
    return true;
}

static bool open_link(int ch)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    REQUIRE(fd >= 0);
    links[ch].peer = fd;
    struct sockaddr_in addr = { .sin_family = AF_INET,
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    REQUIRE(bind(fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    socklen_t len = sizeof addr;
    REQUIRE(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    char spec[80];
    snprintf(spec, sizeof spec, "udp:0:127.0.0.1:%u", (unsigned)ntohs(addr.sin_port));
    links[ch].net = net_open(spec);
    REQUIRE(links[ch].net != NULL);
    REQUIRE(net_connected(links[ch].net));

    /* Learn the backend's ephemeral port from a real outgoing datagram, not
     * a bind/close/rebind race or a private netdev layout. */
    const uint8_t hello = 0xa5;
    net_send(links[ch].net, &hello, sizeof hello);
    struct pollfd p = { .fd = fd, .events = POLLIN };
    REQUIRE(poll(&p, 1, 1000) == 1);
    uint8_t got;
    len = sizeof links[ch].device;
    REQUIRE(recvfrom(fd, &got, sizeof got, MSG_TRUNC,
                     (struct sockaddr *)&links[ch].device, &len) == 1);
    REQUIRE(got == hello);
    REQUIRE(links[ch].device.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    return true;
}

static bool inject(int ch, const uint8_t *buf, size_t len)
{
    return sendto(links[ch].peer, buf, len, 0,
                  (struct sockaddr *)&links[ch].device,
                  sizeof links[ch].device) == (ssize_t)len;
}

static bool prepare(unsigned nrx, uint16_t words)
{
    intc_reset();
    REQUIRE(command(CMD_RESET, 0) == RSP_OK);
    REQUIRE(command(CMD_OVERHEAD, 0) == RSP_OK);
    REQUIRE(argument() == SLOT_WORDS - BUFFER_WORDS);
    REQUIRE(command(CMD_BUFFERSIZE, words) == RSP_OK);
    for (unsigned ch = 0; ch < 2; ch++) {
        REQUIRE(command(CMD_SELECT, ch) == RSP_OK);
        for (unsigned i = 0; i < nrx; i++)
            REQUIRE(command(CMD_RX_ALLOCATE, RX_OFFSET) == RSP_OK);
        REQUIRE(command(CMD_STATUS, IF_ENABLE) == RSP_OK);
    }
    for (int i = 0; i < 2; i++)
        REQUIRE(command(CMD_TX_ALLOCATE, 0) == RSP_OK);
    REQUIRE(command(CMD_INTERRUPT, IRQ) == RSP_OK);
    for (unsigned ch = 0; ch < 2; ch++)
        REQUIRE(command(CMD_CONDITIONS, ch) == RSP_OK);
    intc_clear(IRQ);
    REQUIRE(intc_level() == 0);
    REQUIRE(command(CMD_SELECT, 0) == RSP_OK);
    return true;
}

/* Leave the frame owned by RX until the caller explicitly flushes it. Both
 * halves of the longword read port must advance the same read cursor. */
static bool rx_frame(unsigned ch, const uint8_t *expected, size_t len)
{
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    unsigned got_ch = argument();
    unsigned got_len = r->read16(r->opaque, R_RXLENGTH);
    if (got_ch != ch || got_len != len) {
        fprintf(stderr, "rx_frame: channel %u length %u, expected %u/%zu\n",
                got_ch, got_len, ch, len);
        return false;
    }
    REQUIRE(r->read16(r->opaque, R_RXSTATUS) == 0);
    REQUIRE(r->read16(r->opaque, R_RXTYPE) == 0);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET) == RSP_OK);
    for (size_t i = 0; i < len; i += 2) {
        uint16_t w = (uint16_t)(expected[i] << 8);
        if (i + 1 < len)
            w |= expected[i + 1];
        REQUIRE(r->read16(r->opaque, R_READ + (i & 2)) == w);
    }
    return true;
}

static bool test_first_rx(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    REQUIRE(inject(0, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(intc_level() == IRQ);
    REQUIRE(rx_frame(0, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET) == RSP_IVO);
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    intc_clear(IRQ);
    REQUIRE(intc_level() == 0);
    return true;
}

static bool test_fifo(void)
{
    REQUIRE(prepare(4, BUFFER_WORDS));
    /* Eight queued frames per burst, 160 total: wrap the 64-entry queue
     * twice and reuse every RX slot, without relying on single-frame polls. */
    for (unsigned round = 0; round < 20; round++) {
        uint8_t frames[2][4][sizeof packet];
        for (unsigned ch = 0; ch < 2; ch++)
            for (unsigned i = 0; i < 4; i++) {
                memcpy(frames[ch][i], packet, sizeof packet);
                frames[ch][i][4] = (uint8_t)ch;
                frames[ch][i][5] = (uint8_t)round;
                frames[ch][i][6] = (uint8_t)i;
                REQUIRE(inject(ch, frames[ch][i], sizeof packet));
            }
        ags_mci_poll();
        for (unsigned ch = 0; ch < 2; ch++)
            for (unsigned i = 0; i < 4; i++) {
                REQUIRE(rx_frame(ch, frames[ch][i], sizeof packet));
                REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
            }
        REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
        REQUIRE(argument() == 0xffff);
        intc_clear(IRQ);
    }
    return true;
}

static bool test_rx_ownership(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    uint8_t other[sizeof packet];
    memset(other, 0x7b, sizeof other);
    REQUIRE(inject(0, packet, sizeof packet));
    REQUIRE(inject(0, other, sizeof other));
    ags_mci_poll();
    REQUIRE(rx_frame(0, packet, sizeof packet));
    REQUIRE(command(CMD_RX_MOVE, 0) == RSP_CMD);
    REQUIRE(r->read16(r->opaque, R_RXLENGTH) == sizeof packet);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET) == RSP_OK);
    REQUIRE(r->read16(r->opaque, R_READ) == be16(packet));
    REQUIRE(command(CMD_TX1_START, sizeof packet) == RSP_IVO);
    REQUIRE(quiet(links[0].peer));
    /* A failed RX_MOVE must not free the current RX slot. */
    REQUIRE(inject(0, other, sizeof other));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(inject(0, other, sizeof other));
    ags_mci_poll();
    REQUIRE(rx_frame(0, other, sizeof other));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    return true;
}

static bool test_cursors(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    REQUIRE(command(CMD_MEMD_SELECT, AGS_MCI_MEMD_WORDS - 2) == RSP_OK);
    const uint16_t words[] = { 0x1234, 0x5678, 0x9abc };
    for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++) {
        r->write16(r->opaque, R_WRITE0 + 2 * (i & 1), words[i]);
        REQUIRE(r->read16(r->opaque, R_READ + 2 * (i & 1)) == words[i]);
    }
    REQUIRE(inject(0, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET) == RSP_OK);
    REQUIRE(r->read16(r->opaque, R_READ) == be16(packet));
    REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_SELECT, 3) == RSP_OK);
    r->write16(r->opaque, R_WRITE0, 0x1122);
    REQUIRE(command(CMD_TX1_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX1_SELECT, 5) == RSP_OK);
    r->write16(r->opaque, R_WRITE1, 0xaabb);
    REQUIRE(r->read16(r->opaque, R_READ + 2) == be16(packet + 2));
    r->write16(r->opaque, R_WRITE0 + 2, 0x3344);
    r->write16(r->opaque, R_WRITE1 + 2, 0xccdd);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET + 2) == RSP_OK);
    REQUIRE(r->read16(r->opaque, R_READ) == be16(packet + 4));
    r->write16(r->opaque, R_WRITE1, 0xeeff);
    r->write16(r->opaque, R_WRITE0, 0x5566);
    REQUIRE(r->read16(r->opaque, R_READ + 2) == be16(packet + 6));
    REQUIRE(r->read16(r->opaque, R_READ) == (uint16_t)(packet[8] << 8));
    REQUIRE(command(CMD_SELECT, 1) == RSP_OK);
    REQUIRE(command(CMD_TX1_START, 5) == RSP_OK);
    REQUIRE(received(1, (const uint8_t *)"\xaa\xbb\xcc\xdd\xee", 5));
    REQUIRE(command(CMD_SELECT, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_START, 5) == RSP_OK);
    REQUIRE(received(0, (const uint8_t *)"\x11\x22\x33\x44\x55", 5));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    return true;
}

static bool test_bus_longwords(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    bus_fault f = { 0 };
    uint32_t absent = r->base + AGS_MCI_STRIDE;
    REQUIRE(bus_read(absent, 4, &f) == 0);
    REQUIRE(f.faulted && f.addr == absent);
    f = (bus_fault){ 0 };
    bus_write(absent, 4, 0x11223344, &f);
    REQUIRE(f.faulted && f.addr == absent);

    REQUIRE(inject(0, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET) == RSP_OK);
    REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_SELECT, 3) == RSP_OK);
    REQUIRE(command(CMD_TX1_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX1_SELECT, 7) == RSP_OK);
    const uint32_t tx[2][2] = {
        { 0x11223344, 0x55667788 }, { 0xaabbccdd, 0xeeff9876 }
    };
    /* Each bus access must transfer high then low, advancing exactly two
     * words on its own cursor even when the three data ports interleave. */
    for (unsigned i = 0; i < 2; i++) {
        f = (bus_fault){ 0 };
        bus_write(r->base + R_WRITE0, 4, tx[0][i], &f);
        REQUIRE(!f.faulted);
        f = (bus_fault){ 0 };
        REQUIRE(bus_read(r->base + R_READ, 4, &f) == be32(packet + i * 4));
        REQUIRE(!f.faulted);
        f = (bus_fault){ 0 };
        bus_write(r->base + R_WRITE1, 4, tx[1][i], &f);
        REQUIRE(!f.faulted);
    }
    f = (bus_fault){ 0 };
    REQUIRE(bus_read(r->base + R_READ, 2, &f) == (uint16_t)(packet[8] << 8));
    REQUIRE(!f.faulted);
    const uint8_t expected[2][8] = {
        { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 },
        { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x98, 0x76 }
    };
    for (unsigned ch = 0; ch < 2; ch++) {
        REQUIRE(command(CMD_SELECT, ch) == RSP_OK);
        REQUIRE(command(ch ? CMD_TX1_START : CMD_TX0_START, 8) == RSP_OK);
        REQUIRE(received(ch, expected[ch], sizeof expected[ch]));
    }
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    return true;
}

/* memxreg (0x18) is the applique memory data port. This card has no NVRAM
 * applique, so every access size reads all ones and writes are dropped: IOS's
 * NVRAM probe (write TESTPATTERN, read it back) must not read its own pattern
 * back and mistake the card for an NVRAM. */
static bool test_memx_absent(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    bus_fault f = { 0 };
    /* One longword write, read back as one longword. */
    f = (bus_fault){ 0 };
    bus_write(r->base + R_MEMX, 4, 0x89abcdefu, &f);
    REQUIRE(!f.faulted);            /* the card answers, no bus error */
    f = (bus_fault){ 0 };
    REQUIRE(bus_read(r->base + R_MEMX, 4, &f) == 0xffffffffu);
    REQUIRE(!f.faulted);
    /* Two word writes, read back as one longword. */
    f = (bus_fault){ 0 };
    bus_write(r->base + R_MEMX, 2, 0x89abu, &f);
    REQUIRE(!f.faulted);
    f = (bus_fault){ 0 };
    bus_write(r->base + R_MEMX + 2, 2, 0xcdefu, &f);
    REQUIRE(!f.faulted);
    f = (bus_fault){ 0 };
    REQUIRE(bus_read(r->base + R_MEMX, 4, &f) == 0xffffffffu);
    REQUIRE(!f.faulted);
    return true;
}

static bool test_tx_offsets(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    const struct { uint16_t offset, len; } cases[] = {
        { 0, 1 }, { 3, 5 }, { 48, 9 }, { 809, 1 }, { 809, 2 },
        { 808, 3 }, { 0, 1620 }
    };
    const uint16_t bad_offsets[] = { SLOT_WORDS, SLOT_WORDS + 1, 0xffff };
    for (unsigned window = 0; window < 2; window++) {
        uint16_t reserve = window ? CMD_TX1_RESERVE : CMD_TX0_RESERVE;
        uint16_t select = window ? CMD_TX1_SELECT : CMD_TX0_SELECT;
        uint16_t start = window ? CMD_TX1_START : CMD_TX0_START;
        unsigned port = window ? R_WRITE1 : R_WRITE0;
        for (unsigned c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            uint8_t frame[SLOT_WORDS * 2];
            for (size_t i = 0; i < cases[c].len; i++)
                frame[i] = (uint8_t)(0x31 + i * 3 + c + window);
            REQUIRE(command(reserve, 0) == RSP_OK);
            REQUIRE(command(select, 0) == RSP_OK);
            r->write16(r->opaque, port, 0xdead);
            REQUIRE(command(select, cases[c].offset) == RSP_OK);
            for (size_t i = 0; i < cases[c].len; i += 2) {
                uint16_t w = (uint16_t)(frame[i] << 8);
                w |= i + 1 < cases[c].len ? frame[i + 1] : 0x7e;
                r->write16(r->opaque, port + (i & 2), w);
            }
            for (unsigned i = 0; i < sizeof bad_offsets / sizeof bad_offsets[0]; i++)
                REQUIRE(command(select, bad_offsets[i]) == RSP_IVO);
            const uint16_t bad_lengths[] = {
                0, (uint16_t)((SLOT_WORDS - cases[c].offset) * 2 + 1),
                MAX_FRAME + 1, 0xffff
            };
            for (unsigned i = 0; i < sizeof bad_lengths / sizeof bad_lengths[0]; i++) {
                REQUIRE(command(start, bad_lengths[i]) == RSP_IVO);
                REQUIRE(quiet(links[0].peer));
            }
            REQUIRE(command(start, cases[c].len) == RSP_OK);
            REQUIRE(received(0, frame, cases[c].len));
            REQUIRE(intc_level() == IRQ);
            REQUIRE(command(CMD_CONDITIONS, 0) == RSP_OK);
            REQUIRE(argument() == 1);
            REQUIRE(command(CMD_CONDITIONS, 0) == RSP_OK);
            REQUIRE(argument() == 0);
            intc_clear(IRQ);
            REQUIRE(command(start, cases[c].len) == RSP_IVO);
            REQUIRE(quiet(links[0].peer));
        }
    }
    return true;
}

static bool test_loopback_completion(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    REQUIRE(command(CMD_STATUS, IF_LOOPBACK) == RSP_OK);
    const uint8_t echoed[] = { 0x11, 0x22, 0x33 };
    for (unsigned window = 0; window < 2; window++) {
        REQUIRE(command(window ? CMD_TX1_RESERVE : CMD_TX0_RESERVE, 0) == RSP_OK);
        REQUIRE(command(window ? CMD_TX1_SELECT : CMD_TX0_SELECT, 1) == RSP_OK);
        unsigned port = window ? R_WRITE1 : R_WRITE0;
        r->write16(r->opaque, port, 0x1122);
        r->write16(r->opaque, port + 2, 0x337e);
        REQUIRE(command(window ? CMD_TX1_START : CMD_TX0_START, sizeof echoed) == RSP_OK);
        REQUIRE(quiet(links[0].peer));
        REQUIRE(intc_level() == IRQ);
        REQUIRE(command(CMD_ASR, 0) == RSP_OK);
        REQUIRE(argument() == 1);
        REQUIRE(command(CMD_CONDITIONS, 0) == RSP_OK);
        REQUIRE(argument() == 1);
        REQUIRE(command(CMD_ASR, 0) == RSP_OK);
        REQUIRE(argument() == 0);
        REQUIRE(rx_frame(0, echoed, sizeof echoed));
        REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
        intc_clear(IRQ);
        REQUIRE(intc_level() == 0);
    }
    return true;
}

static bool test_disable(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    REQUIRE(command(CMD_STATUS, IF_DISABLE) == RSP_OK);
    REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_SELECT, 2) == RSP_OK);
    r->write16(r->opaque, R_WRITE0, 0x1122);
    r->write16(r->opaque, R_WRITE0 + 2, 0x337e);
    REQUIRE(command(CMD_TX1_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX1_SELECT, 4) == RSP_OK);
    r->write16(r->opaque, R_WRITE1, 0xaabb);
    r->write16(r->opaque, R_WRITE1 + 2, 0xcc7e);
    REQUIRE(inject(0, packet, sizeof packet));
    REQUIRE(inject(1, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(rx_frame(1, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    intc_clear(IRQ);
    REQUIRE(command(CMD_TX0_START, 3) == RSP_FNV);
    REQUIRE(command(CMD_TX1_START, 3) == RSP_FNV);
    REQUIRE(quiet(links[0].peer));
    REQUIRE(intc_level() == 0);
    REQUIRE(command(CMD_ASR, 0) == RSP_OK);
    REQUIRE(argument() == 0);
    REQUIRE(command(CMD_STATUS, IF_ENABLE) == RSP_OK);
    REQUIRE(command(CMD_CONDITIONS, 0) == RSP_OK);
    intc_clear(IRQ);
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    /* No re-reserve, re-select or rewrite: disabled starts retain ownership. */
    REQUIRE(command(CMD_TX0_START, 3) == RSP_OK);
    REQUIRE(received(0, (const uint8_t *)"\x11\x22\x33", 3));
    REQUIRE(command(CMD_TX1_START, 3) == RSP_OK);
    REQUIRE(received(0, (const uint8_t *)"\xaa\xbb\xcc", 3));
    REQUIRE(inject(0, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(rx_frame(0, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    return true;
}

static bool test_rx_capacity(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    uint8_t frame[1525];
    for (size_t i = 0; i < sizeof frame; i++)
        frame[i] = (uint8_t)(i * 13 + 7);
    const size_t lengths[] = { 1520, 1521, 1523, 1524, 1525 };
    for (unsigned i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
        REQUIRE(inject(0, frame, lengths[i]));
        ags_mci_poll();
        if (lengths[i] <= 1524) {
            REQUIRE(rx_frame(0, frame, lengths[i]));
            REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
        } else {
            REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
            REQUIRE(argument() == 0xffff);
        }
    }
    REQUIRE(inject(1, packet, sizeof packet));
    REQUIRE(inject(0, frame, sizeof frame));
    ags_mci_poll();
    REQUIRE(rx_frame(1, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    return true;
}

static bool test_udp_truncation(void)
{
    /* A large slot lets an erroneously truncated 4501-byte UDP datagram
     * reach RX as a seemingly valid 4500-byte frame, exposing net_recv bugs. */
    REQUIRE(prepare(1, 2300));
    uint8_t frame[MAX_FRAME + 1], got[MAX_FRAME];
    for (size_t i = 0; i < sizeof frame; i++)
        frame[i] = (uint8_t)(i * 7 + 3);
    REQUIRE(inject(0, frame, MAX_FRAME));
    REQUIRE(net_recv(links[0].net, got, sizeof got) == MAX_FRAME);
    REQUIRE(memcmp(got, frame, sizeof got) == 0);
    REQUIRE(inject(0, frame, sizeof frame));
    REQUIRE(inject(0, packet, sizeof packet));
    REQUIRE(net_recv(links[0].net, got, sizeof got) == -1);
    REQUIRE(net_recv(links[0].net, got, sizeof got) == sizeof packet);
    REQUIRE(memcmp(got, packet, sizeof packet) == 0);
    REQUIRE(inject(0, frame, MAX_FRAME));
    ags_mci_poll();
    REQUIRE(rx_frame(0, frame, MAX_FRAME));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(inject(0, frame, sizeof frame));
    REQUIRE(inject(0, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    ags_mci_poll();
    REQUIRE(rx_frame(0, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    return true;
}

static bool test_carrier(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    for (unsigned ch = 0; ch < 2; ch++) {
        REQUIRE(command(CMD_SELECT, ch) == RSP_OK);
        REQUIRE(command(CMD_CARRIER, 0) == RSP_OK);
        REQUIRE(argument() == 1);
        for (unsigned attached = 0; attached < 2; attached++) {
            ags_mci_attach(0, ch, attached ? links[ch].net : NULL);
            REQUIRE(intc_level() == IRQ);
            REQUIRE(command(CMD_ASR, 0) == RSP_OK);
            REQUIRE(argument() == (1u << ch));
            REQUIRE(command(CMD_CARRIER, 0) == RSP_OK);
            REQUIRE(argument() == attached);
            REQUIRE(command(CMD_SELECT, 1 - ch) == RSP_OK);
            REQUIRE(command(CMD_CARRIER, 0) == RSP_OK);
            REQUIRE(argument() == 1);
            /* CONDITIONS supplies GS 8.0(9)'s following CARRIER context. */
            REQUIRE(command(CMD_CONDITIONS, ch) == RSP_OK);
            REQUIRE(argument() == COND_DCD);
            REQUIRE(command(CMD_CARRIER, 0) == RSP_OK);
            REQUIRE(argument() == attached);
            REQUIRE(command(CMD_ASR, 0) == RSP_OK);
            REQUIRE(argument() == 0);
            intc_clear(IRQ);
            REQUIRE(intc_level() == 0);
        }
    }
    return true;
}

static bool test_reset(void)
{
    REQUIRE(prepare(1, BUFFER_WORDS));
    REQUIRE(inject(0, packet, sizeof packet));
    REQUIRE(inject(1, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(intc_level() == IRQ);
    REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX1_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_RESET, 0) == RSP_OK);
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    REQUIRE(command(CMD_TX0_START, 1) == RSP_IVO);
    REQUIRE(command(CMD_TX1_START, 1) == RSP_IVO);
    REQUIRE(command(CMD_ASR, 0) == RSP_OK);
    REQUIRE(argument() == 0);
    /* Controller reset cannot acknowledge a pulse already latched by intc. */
    intc_clear(IRQ);
    REQUIRE(intc_level() == 0);
    REQUIRE(prepare(1, BUFFER_WORDS));
    /* Reallocation, but no backend reattachment or reopening. */
    REQUIRE(inject(1, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(rx_frame(1, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(command(CMD_SELECT, 1) == RSP_OK);
    REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_SELECT, 1) == RSP_OK);
    r->write16(r->opaque, R_WRITE0, 0x9876);
    REQUIRE(command(CMD_TX0_START, 2) == RSP_OK);
    REQUIRE(received(1, (const uint8_t *)"\x98\x76", 2));
    return true;
}

static bool test_snapshot(void)
{
    REQUIRE(prepare(2, BUFFER_WORDS));
    uint8_t queued[2][sizeof packet];
    for (unsigned ch = 0; ch < 2; ch++) {
        memcpy(queued[ch], packet, sizeof packet);
        queued[ch][4] = (uint8_t)(0x80 + ch);
    }
    REQUIRE(inject(0, packet, sizeof packet));
    REQUIRE(inject(0, queued[0], sizeof packet));
    REQUIRE(inject(1, queued[1], sizeof packet));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0);
    REQUIRE(command(CMD_RX_SELECT, RX_OFFSET) == RSP_OK);
    REQUIRE(r->read16(r->opaque, R_READ) == be16(packet));
    REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_SELECT, 3) == RSP_OK);
    r->write16(r->opaque, R_WRITE0, 0x1122);
    r->write16(r->opaque, R_WRITE0 + 2, 0x3344);
    REQUIRE(command(CMD_TX1_RESERVE, 0) == RSP_OK);
    REQUIRE(command(CMD_TX1_SELECT, 7) == RSP_OK);
    r->write16(r->opaque, R_WRITE1, 0xaabb);
    REQUIRE(r->read16(r->opaque, R_READ + 2) == be16(packet + 2));
    REQUIRE(command(CMD_SELECT, 1) == RSP_OK);
    REQUIRE(intc_level() == IRQ);
    REQUIRE(state_save(snapshot_path) == 0);

    /* Damage both data and control state, so loading cannot pass as a no-op. */
    REQUIRE(command(CMD_TX0_SELECT, 3) == RSP_OK);
    r->write16(r->opaque, R_WRITE0, 0xdead);
    REQUIRE(command(CMD_TX1_SELECT, 7) == RSP_OK);
    r->write16(r->opaque, R_WRITE1, 0xbeef);
    REQUIRE(command(CMD_MEMD_SELECT, RX_OFFSET) == RSP_OK);
    r->write16(r->opaque, R_WRITE0, 0xffff);
    REQUIRE(command(CMD_RESET, 0) == RSP_OK);
    REQUIRE(command(CMD_BUFFERSIZE, 17) == RSP_OK);
    intc_reset();
    REQUIRE(intc_level() == 0);
    REQUIRE(state_load(snapshot_path) == 0);
    REQUIRE(intc_level() == IRQ);
    REQUIRE(r->read16(r->opaque, R_RXLENGTH) == sizeof packet);
    /* Resume all three ports without SELECT: the saved cursors and the
     * separate TX start offsets must survive even after the pool was reset. */
    REQUIRE(r->read16(r->opaque, R_READ) == be16(packet + 4));
    r->write16(r->opaque, R_WRITE1 + 2, 0xccdd);
    r->write16(r->opaque, R_WRITE0 + 2, 0x5566);
    REQUIRE(r->read16(r->opaque, R_READ + 2) == be16(packet + 6));
    r->write16(r->opaque, R_WRITE1, 0xeeff);
    r->write16(r->opaque, R_WRITE0, 0x7788);
    REQUIRE(r->read16(r->opaque, R_READ) == (uint16_t)(packet[8] << 8));
    REQUIRE(command(CMD_TX1_START, 5) == RSP_OK);
    REQUIRE(received(1, (const uint8_t *)"\xaa\xbb\xcc\xdd\xee", 5));
    REQUIRE(command(CMD_SELECT, 0) == RSP_OK);
    REQUIRE(command(CMD_TX0_START, 7) == RSP_OK);
    REQUIRE(received(0, (const uint8_t *)"\x11\x22\x33\x44\x55\x66\x77", 7));
    REQUIRE(command(CMD_ASR, 0) == RSP_OK);
    REQUIRE(argument() == 3);
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    for (unsigned ch = 0; ch < 2; ch++) {
        REQUIRE(rx_frame(ch, queued[ch], sizeof packet));
        REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    }
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK);
    REQUIRE(argument() == 0xffff);
    /* The real host sockets remain usable across state_load. */
    REQUIRE(inject(1, packet, sizeof packet));
    ags_mci_poll();
    REQUIRE(rx_frame(1, packet, sizeof packet));
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    intc_clear(IRQ);
    REQUIRE(intc_level() == 0);
    return true;
}

/* Ethernet: channels 2 and 3 of unit 0, channel 2 on links[0]. The filter is
 * set as the driver does: bit 8 for the station address, bit 9 for broadcast. */
static const uint8_t eth_mac[6] = { 2, 0, 0, 0, 0x10, 1 };
static bool eth_prepare(void)
{
    ags_mci_set_ethernet(0, 2, eth_mac);
    ags_mci_attach(0, 0, NULL);
    ags_mci_attach(0, 2, links[0].net);
    REQUIRE(prepare(1, BUFFER_WORDS));
    REQUIRE(command(CMD_SELECT, 2) == RSP_OK);
    REQUIRE(command(CMD_RX_ALLOCATE, ETH_OFFSET) == RSP_OK);
    REQUIRE(command(CMD_RX_ALLOCATE, ETH_OFFSET) == RSP_OK);
    REQUIRE(command(CMD_AF_SELECT, 0) == RSP_OK);
    for (int i = 0; i < 0x7ff; i++)
        REQUIRE(command(CMD_AF_WRITE, 0) == RSP_OK);
    for (int i = 0; i < 6; i++) {
        REQUIRE(command(CMD_AF_SELECT, (uint16_t)(i << 8 | eth_mac[i])) == RSP_OK);
        REQUIRE(command(CMD_AF_WRITE, 0x100) == RSP_OK);
        REQUIRE(command(CMD_AF_SELECT, (uint16_t)(i << 8 | 0xff)) == RSP_OK);
        REQUIRE(command(CMD_AF_WRITE, 0x200) == RSP_OK);
    }
    REQUIRE(command(CMD_STATUS, IF_ENABLE) == RSP_OK);
    REQUIRE(command(CMD_CONDITIONS, 2) == RSP_OK);
    return true;
}

static bool eth_id(void)
{
    REQUIRE(eth_prepare());
    REQUIRE(command(CMD_SELECT, 0) == RSP_OK && argument() == 1);
    REQUIRE(command(CMD_STATION, 0) == RSP_FNV);
    REQUIRE(command(CMD_AF_SELECT, 0) == RSP_FNV);
    REQUIRE(command(CMD_SELECT, 4) == 0x8003);
    REQUIRE(command(CMD_SELECT, 3) == RSP_OK && argument() == 0);
    REQUIRE(command(CMD_STATION, 5) == RSP_OK && argument() == 2);
    REQUIRE(command(CMD_STATION, 6) == RSP_FNV);
    REQUIRE(command(CMD_SELECT, 2) == RSP_OK && argument() == 0);
    for (int i = 0; i < 6; i++)
        REQUIRE(command(CMD_STATION, i) == RSP_OK && argument() == eth_mac[i]);
    REQUIRE(state_save(snapshot_path) == 0);
    REQUIRE(command(CMD_AF_SELECT, 0x0010) == RSP_OK && command(CMD_AF_WRITE, 0xbeef) == RSP_OK);
    REQUIRE(command(CMD_AF_SELECT, 0x0010) == RSP_OK && command(CMD_AF_READ, 0) == RSP_OK && argument() == 0xbeef);
    REQUIRE(state_load(snapshot_path) == 0);
    REQUIRE(command(CMD_AF_SELECT, 0x0010) == RSP_OK && command(CMD_AF_READ, 0) == RSP_OK && argument() == 0);
    REQUIRE(command(CMD_AF_SELECT, 0x0002) == RSP_OK && command(CMD_AF_READ, 0) == RSP_OK && argument() == 0x100);
    return true;
}

static bool eth_rx(void)
{
    REQUIRE(eth_prepare());
    uint8_t f[1515] = { 2, 0, 0, 0, 0x10, 1, 2, 0, 0, 0xaa, 0xbb, 1, 8, 0 };
    f[14] = 0x45;
    REQUIRE(inject(0, f, 20));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK && argument() == 2);
    REQUIRE(r->read16(r->opaque, R_RXLENGTH) == 60);
    REQUIRE(r->read16(r->opaque, R_RXSTATUS) == 0x100);
    REQUIRE(command(CMD_RX_SELECT, ETH_OFFSET + 7) == RSP_OK);
    REQUIRE(r->read16(r->opaque, R_READ) == 0x4500);
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    REQUIRE(inject(0, f, 1514));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK && argument() == 2);
    REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    f[5] = 9;
    REQUIRE(inject(0, f, 60));
    ags_mci_poll();
    f[5] = 1;
    REQUIRE(inject(0, f, 13));
    REQUIRE(inject(0, f, 1515));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK && argument() == 0xffff);
    memset(f, 0xff, 6);
    REQUIRE(inject(0, f, 60));
    ags_mci_poll();
    REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK && argument() == 2);
    REQUIRE(r->read16(r->opaque, R_RXSTATUS) == 0x200);
    return true;
}

static bool eth_tx(void)
{
    REQUIRE(eth_prepare());
    uint8_t want[60] = { 2, 0, 0, 0, 0x10, 1, 2, 0, 0, 0, 0x10, 1, 0x90, 0, 7 };
    /* odd 0: HEARSELF brings the frame back; odd 1: ODDALIGN, no echo. */
    for (int odd = 0; odd < 2; odd++) {
        REQUIRE(command(CMD_SELECT, 2) == RSP_OK);
        REQUIRE(command(CMD_TX0_RESERVE, 0) == RSP_OK);
        REQUIRE(command(CMD_TX0_SELECT, 0) == RSP_OK);
        uint8_t raw[18] = { 0 };
        memcpy(raw + odd, want, 15);
        for (int i = 0; i < 16; i += 2)
            r->write16(r->opaque, R_WRITE0, be16(raw + i));
        REQUIRE(command(CMD_TX0_START, (uint16_t)(odd ? 0x4000 | 15 : 0x8000 | 15)) == RSP_OK);
        REQUIRE(received(0, want, 60));
        REQUIRE(command(CMD_CONDITIONS, 2) == RSP_OK && argument() == 1);
        REQUIRE(command(CMD_RX_SETUP, 0) == RSP_OK && argument() == (odd ? 0xffff : 2));
        if (!odd)
            REQUIRE(command(CMD_RX_FLUSH, 0) == RSP_OK);
    }
    return true;
}
/* The other tests expect a serial-only unit, also after a failure here. */
static bool with_ethernet(bool (*body)(void))
{
    bool ok = body();
    ags_mci_attach(0, 2, NULL);
    ags_mci_set_ethernet(0, 0, eth_mac);
    return ok;
}

static bool test_eth_id(void) { return with_ethernet(eth_id); }

static bool test_eth_rx(void) { return with_ethernet(eth_rx); }

static bool test_eth_tx(void) { return with_ethernet(eth_tx); }

int main(void)
{
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "first-rx", test_first_rx },
        { "fifo-wrap-channels", test_fifo },
        { "rx-flush-move-ownership", test_rx_ownership },
        { "independent-cursors", test_cursors },
        { "bus-longword-order", test_bus_longwords },
        { "memx-absent", test_memx_absent },
        { "tx-offsets-boundaries", test_tx_offsets },
        { "loopback-tx-completion", test_loopback_completion },
        { "disabled-reenable", test_disable },
        { "rx-capacity", test_rx_capacity },
        { "udp-truncation", test_udp_truncation },
        { "carrier", test_carrier },
        { "reset-recovery", test_reset },
        { "snapshot-roundtrip", test_snapshot },
        { "eth-identify", test_eth_id },
        { "eth-receive", test_eth_rx },
        { "eth-transmit", test_eth_tx }
    };
    unsigned passed = 0, failed = 0;
    log_verbosity = LOG_ERROR;
    r = ags_mci_region(0, 2);
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir)
        tmpdir = "/tmp";
    int path_len = snprintf(snapshot_path, sizeof snapshot_path,
                            "%s/ags-mci-unit-XXXXXX", tmpdir);
    int fd = path_len >= 0 && (size_t)path_len < sizeof snapshot_path
        ? mkstemp(snapshot_path) : -1;
    if (!r || fd < 0) {
        fprintf(stderr, "FAIL ags-mci-unit:fixture\n");
        failed++;
    } else {
        bus_set_platform(PLATFORM_AGS);
        bus_add_io(r);
        for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
            /* Fresh sockets keep a failed test's unread datagrams from
             * changing the outcome of subsequent independent tests. */
            bool okay = open_link(0) && open_link(1);
            if (okay) {
                for (int ch = 0; ch < 2; ch++)
                    ags_mci_attach(0, ch, links[ch].net);
                okay = tests[i].run();
            }
            printf("%s ags-mci-unit:%s\n", okay ? "PASS" : "FAIL", tests[i].name);
            if (okay) passed++; else failed++;
            for (int ch = 0; ch < 2; ch++) {
                ags_mci_attach(0, ch, NULL);
                net_close(links[ch].net);
                links[ch].net = NULL;
                if (links[ch].peer >= 0)
                    close(links[ch].peer);
                links[ch].peer = -1;
            }
        }
    }
    if (fd >= 0) {
        close(fd);
        if (unlink(snapshot_path) != 0) {
            fprintf(stderr, "FAIL ags-mci-unit:unlink-snapshot\n");
            failed++;
        }
    }
    printf("ags_mci_unit: %u passed, %u failed, 0 skipped\n", passed, failed);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
