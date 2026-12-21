/* CSC-E, unit 0 in the AGS Multibus I/O map.
 * 3C400 register layout. No PHY/link
 * register on this card: the driver hands ownership of buffers to the MAC.
 * Only the register and buffer interface is modelled, not the wire. */
#include <string.h>
#include "ags_csce.h"

enum { CSR = 0, BACKOFF = 2, AROM = 0x400, ARAM = 0x600, TX = 0x800,
       BANK_SIZE = 0x2000 };
enum { RESET = 0x0100, ADDRESS = 0x0800, TRANSMIT = 0x2000,
       RECEIVE_A = 0x4000, RECEIVE_B = 0x8000 };

static uint8_t bank[BANK_SIZE];

void ags_csce_reset(void)
{
    memset(bank, 0, 4);
}

static uint8_t read8(void *opaque, uint32_t off)
{
    return off < BANK_SIZE ? bank[off] : 0xff;
}

static void write_csr(uint16_t v, uint16_t mask)
{
    if (v & RESET) {
        ags_csce_reset();
        LOGD("csce", "reset");
        return;
    }
    /* A zero in a buffer-ownership bit is not a request to take it back.
     * In particular, never return TX to the CPU as a successful send. */
    uint16_t csr = be16(bank);
    csr &= ~(mask & 0x00ff);
    csr |= v & (0x00ff | ADDRESS | TRANSMIT | RECEIVE_A | RECEIVE_B);
    bank[CSR] = (uint8_t)(csr >> 8);
    bank[CSR + 1] = (uint8_t)csr;
    LOGD("csce", "CSR <- %04x (now %04x)", v, csr);
}

static void write8(void *opaque, uint32_t off, uint8_t v)
{
    if (off < BACKOFF) {
        unsigned shift = off == CSR ? 8 : 0;
        write_csr((uint16_t)v << shift, 0xffu << shift);
    } else if (off < BACKOFF + 2 || (off >= ARAM && off < ARAM + 6) ||
               (off >= TX && off < BANK_SIZE)) {
        bank[off] = v;
    }
}

static void write16(void *opaque, uint32_t off, uint16_t v)
{
    if (off == CSR) {
        write_csr(v, 0xffff);
    } else {
        write8(opaque, off, (uint8_t)(v >> 8));
        write8(opaque, off + 1, (uint8_t)v);
    }
}

const io_region *ags_csce_region(const uint8_t mac[6])
{
    static const io_region r = { .name = "csce", .base = 0x02102000,
        .size = BANK_SIZE, .read8 = read8, .write8 = write8, .write16 = write16,
        .peek_mem = bank };
    memset(bank, 0, sizeof bank);
    memcpy(bank + AROM, mac, 6);
    return &r;
}

void ags_csce_state(state *s)
{
    state_field(s, "ags_csce", bank, sizeof bank);
}
