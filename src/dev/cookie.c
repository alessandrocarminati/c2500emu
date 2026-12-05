/*
 * X24C44 serial NOVRAM, ported from legacy/cookie.pas.
 *
 * Region 0x02110040, 0x21 bytes:
 *   +0x00..0x1F  read 0xFF
 *   +0x20        control register: bit3 CE, bit2 SK (clock), bit1 DI,
 *                bit0 DO (read back)
 *
 * Commands are shifted in LSB-first (first bit received lands in bit 0), as
 * in the original. After masking with 0xE1:
 *   0x81 STO   RAM -> EEPROM        0xA1 RCL  EEPROM -> RAM
 *   0xC1 WRITE address (cmd>>1)&15   0xE1 READ address (cmd>>1)&15
 *   0x01 WRDS, 0x21 WREN, 0x61       ignored
 * READ puts data bit 0 on DO at once, then bits 1..15 on the next clocks.
 *
 * Fixes compared with the original:
 *  - WRITE stored into temp[read address] (always 0xFF: out of bounds);
 *    it now uses the write address, and shifts bits in LSB-first like READ
 *    (the original was MSB-first, which would bit-reverse written words);
 *  - dropping CE now also aborts a pending data phase;
 *  - the RAM copy is recalled from EEPROM at power-up, as the real chip does.
 */
#include <stdio.h>
#include <string.h>
#include "cookie.h"
#include "../state.h"

static struct {
    uint16_t stored[16];   /* EEPROM */
    uint16_t ram[16];      /* RAM array ("temp" in the original) */
    uint8_t  reg, command, bitno, clock;
    int      raddr, waddr; /* -1 when idle */
    bool     data_phase;
} c;

static void cookie_abort(void)
{
    c.bitno = 0;
    c.clock = 0;
    c.raddr = c.waddr = -1;
    c.data_phase = false;
}

static void set_do(int bit)
{
    c.reg = (uint8_t)((c.reg & ~1u) | (bit & 1));
}

static void decode_command(void)
{
    switch (c.command & 0xe1) {
    case 0x81:
        memcpy(c.stored, c.ram, sizeof c.stored);
        break;
    case 0xa1:
        memcpy(c.ram, c.stored, sizeof c.ram);
        break;
    case 0xc1:
        c.waddr = (c.command >> 1) & 15;
        c.bitno = 0;
        c.data_phase = true;
        break;
    case 0xe1:
        c.raddr = (c.command >> 1) & 15;
        set_do(c.ram[c.raddr] & 1);
        c.bitno = 1;
        c.data_phase = true;
        break;
    default:
        break;
    }
}

static void control_write(uint8_t data)
{
    if (!(data & 8)) {             /* CE low */
        c.reg = data;
        cookie_abort();
        return;
    }
    c.reg = (uint8_t)((data & ~1u) | (c.reg & 1));

    bool rising = !c.clock && (data & 4);
    c.clock = (data & 4) ? 1 : 0;
    if (!rising)
        return;

    if (!c.data_phase) {
        if (data & 2)
            c.command |= (uint8_t)(1u << c.bitno);
        else
            c.command &= (uint8_t)~(1u << c.bitno);
        c.bitno = (c.bitno + 1) & 7;
        if (c.bitno == 0)
            decode_command();
        return;
    }

    if (c.raddr >= 0) {
        set_do(c.ram[c.raddr] >> c.bitno);
    } else if (c.waddr >= 0) {
        if (data & 2)
            c.ram[c.waddr] |= (uint16_t)(1u << c.bitno);
        else
            c.ram[c.waddr] &= (uint16_t)~(1u << c.bitno);
    }
    c.bitno = (c.bitno + 1) & 15;
    if (c.bitno == 0)
        cookie_abort();
}

static uint8_t cookie_read8(void *o, uint32_t off)
{
    (void)o;
    return off < 0x20 ? 0xff : c.reg;
}

static void cookie_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    if (off == 0x20)
        control_write(v);
}

static const io_region region = {
    .name = "cookie", .base = 0x02110040, .size = 0x21,
    .read8 = cookie_read8, .write8 = cookie_write8,
};

void cookie_reset(void)
{
    c.reg = 0;
    c.command = 0;
    cookie_abort();
}

void cookie_init(void)
{
    memset(&c, 0, sizeof c);
    cookie_reset();
}

int cookie_load(const char *path)
{
    uint8_t buf[32];
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (n != sizeof buf) {
        LOGE("cookie", "%s: expected 32 bytes, got %zu", path, n);
        return -1;
    }
    for (int i = 0; i < 16; i++)
        c.stored[i] = be16(&buf[2 * i]);
    memcpy(c.ram, c.stored, sizeof c.ram);   /* power-up recall */
    return 0;
}

const io_region *cookie_region(void) { return &region; }
uint8_t cookie_board_type(void) { return (uint8_t)(c.stored[0] >> 8); }

void cookie_set_byte(int off, uint8_t v)
{
    uint16_t *w = &c.stored[off / 2];
    if (off & 1)
        *w = (uint16_t)((*w & 0xff00) | v);
    else
        *w = (uint16_t)((*w & 0x00ff) | v << 8);
    c.ram[off / 2] = *w;
}

void cookie_set_board(uint8_t interfaces, uint8_t processor)
{
    cookie_set_byte(0, interfaces);
    cookie_set_byte(8, processor);
}

void cookie_set_mac(const uint8_t mac[6])
{
    for (int i = 0; i < 6; i++)
        cookie_set_byte(2 + i, mac[i]);
}

void cookie_set_serial_number(uint32_t bcd)
{
    for (int i = 0; i < 4; i++)
        cookie_set_byte(16 + i, (uint8_t)(bcd >> (24 - 8 * i)));
}

int cookie_save(const char *path)
{
    uint8_t buf[32];
    for (int i = 0; i < 16; i++) {
        buf[2 * i] = (uint8_t)(c.stored[i] >> 8);
        buf[2 * i + 1] = (uint8_t)c.stored[i];
    }
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t n = fwrite(buf, 1, sizeof buf, f);
    return (fclose(f) != 0 || n != sizeof buf) ? -1 : 0;
}

/* INTERFACE_* values seen on 2500 boards */
static const struct { uint8_t type; const char *name; int serials; } boards[] = {
    { 0x01, "1E1T",   1 }, { 0x02, "2E",     0 }, { 0x03, "1R1T",   1 },
    { 0x04, "1R1E",   0 }, { 0x05, "2R",     0 }, { 0x06, "1E1B",   0 },
    { 0x07, "1E2T",   2 }, { 0x08, "1R2T",   2 }, { 0x09, "1E1T1B", 1 },
    { 0x0a, "1R1T1B", 1 }, { 0x0b, "1E2T1B", 2 }, { 0x0c, "1R2T1B", 2 },
    { 0x0d, "1R1B",   0 }, { 0x0e, "1E2T8A", 2 }, { 0x0f, "1R2T8A", 2 },
    { 0x12, "1R2T1E", 2 }, { 0x13, "2R2T",   2 }, { 0x14, "2E2T",   2 },
};

int cookie_serial_ports(void)
{
    for (size_t i = 0; i < sizeof boards / sizeof boards[0]; i++)
        if (boards[i].type == cookie_board_type())
            return boards[i].serials;
    return 0;
}

void cookie_describe(void)
{
    uint8_t b[32];
    const char *name = "unknown";
    for (int i = 0; i < 16; i++) {
        b[2 * i] = (uint8_t)(c.stored[i] >> 8);
        b[2 * i + 1] = (uint8_t)c.stored[i];
    }
    for (size_t i = 0; i < sizeof boards / sizeof boards[0]; i++)
        if (boards[i].type == b[0])
            name = boards[i].name;
    LOGI("cookie", "interfaces %02x (%s: E=Ethernet R=Token Ring T=serial B=BRI), "
         "vendor %02x, processor %02x, MAC %02x%02x.%02x%02x.%02x%02x, serial %02x%02x%02x%02x",
         b[0], name, b[1], b[8], b[2], b[3], b[4], b[5], b[6], b[7], b[16], b[17], b[18], b[19]);
}

void cookie_state(state *s)
{
    state_field(s, "cookie", &c, sizeof c);
}
