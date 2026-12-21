/* CSC-E, one instance per Multibus I/O slot, unit 0 in the AGS Multibus
 * I/O map.
 * 3C400 register layout. No PHY/link
 * register on this card: the driver hands ownership of buffers to the MAC.
 * Only the register and buffer interface is modelled, not the wire. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ags_csce.h"

enum { CSR = 0, BACKOFF = 2, AROM = 0x400, ARAM = 0x600, TX = 0x800 };
enum { RESET = 0x0100, ADDRESS = 0x0800, TRANSMIT = 0x2000,
       RECEIVE_A = 0x4000, RECEIVE_B = 0x8000 };
#define BANK_SIZE AGS_CSCE_SIZE

static uint8_t bank[AGS_CSCE_SLOTS][BANK_SIZE];
static bool    fitted[AGS_CSCE_SLOTS];

void ags_csce_reset(void)
{
    for (int i = 0; i < AGS_CSCE_SLOTS; i++)
        memset(bank[i], 0, 4);      /* CSR and backoff; the MAC stays */
}

static uint8_t *slot_bank(void *opaque) { return bank[(intptr_t)opaque]; }

static uint8_t read8(void *opaque, uint32_t off)
{
    return off < BANK_SIZE ? slot_bank(opaque)[off] : 0xff;
}

static void write_csr(uint8_t *b, uint16_t v, uint16_t mask)
{
    if (v & RESET) {
        memset(b, 0, 4);
        LOGD("csce", "reset");
        return;
    }
    /* A zero in a buffer-ownership bit is not a request to take it back.
     * In particular, never return TX to the CPU as a successful send. */
    uint16_t csr = be16(b);
    csr &= ~(mask & 0x00ff);
    csr |= v & (0x00ff | ADDRESS | TRANSMIT | RECEIVE_A | RECEIVE_B);
    b[CSR] = (uint8_t)(csr >> 8);
    b[CSR + 1] = (uint8_t)csr;
    LOGD("csce", "CSR <- %04x (now %04x)", v, csr);
}

static void write8(void *opaque, uint32_t off, uint8_t v)
{
    uint8_t *b = slot_bank(opaque);
    if (off < BACKOFF) {
        unsigned shift = off == CSR ? 8 : 0;
        write_csr(b, (uint16_t)v << shift, 0xffu << shift);
    } else if (off < BACKOFF + 2 || (off >= ARAM && off < ARAM + 6) ||
               (off >= TX && off < BANK_SIZE)) {
        b[off] = v;
    }
}

static void write16(void *opaque, uint32_t off, uint16_t v)
{
    if (off == CSR) {
        write_csr(slot_bank(opaque), v, 0xffff);
    } else {
        write8(opaque, off, (uint8_t)(v >> 8));
        write8(opaque, off + 1, (uint8_t)v);
    }
}

void ags_csce_default_mac(int unit, uint8_t mac[6])
{
    memset(mac, 0, 6);
    mac[0] = 0x02;          /* locally administered */
    mac[4] = (uint8_t)unit; /* the penultimate byte counts the unit */
    mac[5] = 1;
}

const io_region *ags_csce_region(int slot, const uint8_t mac[6])
{
    if (slot < 0 || slot >= AGS_CSCE_SLOTS)
        return NULL;
    static io_region regions[AGS_CSCE_SLOTS];
    static bool inited;
    if (!inited) {
        for (int i = 0; i < AGS_CSCE_SLOTS; i++) {
            regions[i].name = "csce";
            regions[i].base = AGS_CSCE_BASE + (uint32_t)i * AGS_CSCE_SIZE;
            regions[i].size = BANK_SIZE;
            regions[i].opaque = (void *)(intptr_t)i;
            regions[i].read8 = read8;
            regions[i].write8 = write8;
            regions[i].write16 = write16;
            regions[i].peek_mem = bank[i];
        }
        inited = true;
    }
    fitted[slot] = true;
    memset(bank[slot], 0, sizeof bank[slot]);
    memcpy(bank[slot] + AROM, mac, 6);
    return &regions[slot];
}

void ags_csce_state(state *s)
{
    for (int i = 0; i < AGS_CSCE_SLOTS; i++)
        if (fitted[i]) {
            char tag[16];
            snprintf(tag, sizeof tag, "ags_csce%d", i);
            state_field(s, tag, bank[i], sizeof bank[i]);
        }
}