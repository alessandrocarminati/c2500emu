/* CSC-E, one instance per Multibus I/O slot, unit 0 in the AGS Multibus
 * I/O map.
 * 3C400 register layout. No PHY/link
 * register on this card: the driver hands ownership of buffers to the MAC.
 * Only the register and buffer interface is modelled, not the wire. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ags_csce.h"
#include "../intc.h"

enum { CSR = 0, BACKOFF = 2, AROM = 0x400, ARAM = 0x600, TX = 0x800,
       RXA = 0x1000, RXB = 0x1800 };
/* CSR bits. For the buffer ownership bits (ADDRESS/AMSW, TRANSMIT/TBSW,
 * RECEIVE_A/B = ABSW/BBSW) a 1 means the card owns that memory and it clears
 * the bit when done; the CPU cannot take it back by writing 0. ADDRESS is
 * AMSW: ARAM handed to the card, the receiver runs. */
enum { RBBA = 0x0400, RESET = 0x0100, JAM = 0x1000, ADDRESS = 0x0800,
       TRANSMIT = 0x2000, RECEIVE_A = 0x4000, RECEIVE_B = 0x8000,
       BINT = 0x0080, AINT = 0x0040, TINT = 0x0020, JINT = 0x0010 };
#define BANK_SIZE AGS_CSCE_SIZE

static uint8_t bank[AGS_CSCE_SLOTS][BANK_SIZE];
static bool    fitted[AGS_CSCE_SLOTS];
static netdev *net[AGS_CSCE_SLOTS];    /* packet backend per slot */

/* The line follows the CSR at all times: GS 8.0(9)'s handler clears BINT/AINT
 * while it works, so a stale assertion would stall it. Level 4, autovector;
 * one source shared by
 * every fitted slot. */
static void update_irq(void)
{
    bool on = false;
    for (int i = 0; i < AGS_CSCE_SLOTS; i++) {
        if (!fitted[i])
            continue;
        uint16_t c = be16(bank[i]);
        if (((c & BINT) && !(c & RECEIVE_B)) || ((c & AINT) && !(c & RECEIVE_A)) ||
            ((c & TINT) && !(c & TRANSMIT)) || ((c & JINT) && (c & JAM)))
            on = true;
    }
    intc_set_line(IRQ_LEVEL_LANCE, IRQ_SRC_CSCE, on);
}

void ags_csce_reset(void)
{
    for (int i = 0; i < AGS_CSCE_SLOTS; i++)
        memset(bank[i], 0, 4);      /* CSR and backoff; the MAC stays */
    update_irq();
}

void ags_csce_attach(int slot, netdev *n)
{
    if (slot >= 0 && slot < AGS_CSCE_SLOTS)
        net[slot] = n;
}

static uint8_t *slot_bank(void *opaque) { return bank[(intptr_t)opaque]; }

static uint8_t read8(void *opaque, uint32_t off)
{
    return off < BANK_SIZE ? slot_bank(opaque)[off] : 0xff;
}

static void write_csr(int slot, uint16_t v, uint16_t mask)
{
    uint8_t *b = bank[slot];
    if (v & RESET) {
        memset(b, 0, 4);          /* CSR and backoff; the MAC stays */
        LOGD("csce", "reset");
        update_irq();
        return;
    }
    /* A zero in a buffer-ownership bit is not a request to take it back: the
     * OR below only ever sets them, and TBSW is cleared solely by a completed
     * send, never by the CPU writing 0. */
    uint16_t csr = be16(b);
    csr &= ~(mask & 0x00ff);
    csr |= v & (0x00ff | ADDRESS | RECEIVE_A | RECEIVE_B);
    if (v & JAM)
        csr &= (uint16_t)~JAM;    /* writing JAM clears it */
    if ((v & TRANSMIT) && !(csr & TRANSMIT)) {
        /* The driver right-justifies the frame in the TX buffer and puts its
         * start offset, 0x800 - length, in the first word. TBSW then
         * triggers the send; with no backend the card stays busy, as on
         * real hardware. */
        csr |= TRANSMIT;
        unsigned off = be16(b + TX) & 0x7ff;
        if (net_connected(net[slot]) && off >= 2) {
            net_send(net[slot], b + TX + off, 0x800u - off);
            csr &= (uint16_t)~TRANSMIT;
        }
    }
    b[CSR] = (uint8_t)(csr >> 8);
    b[CSR + 1] = (uint8_t)csr;
    LOGD("csce", "CSR <- %04x (now %04x)", v, csr);
    update_irq();
}

static void write8(void *opaque, uint32_t off, uint8_t v)
{
    uint8_t *b = slot_bank(opaque);
    if (off < BACKOFF) {
        unsigned shift = off == CSR ? 8 : 0;
        write_csr((int)(intptr_t)opaque, (uint16_t)v << shift, 0xffu << shift);
    } else if (off < BACKOFF + 2 || (off >= ARAM && off < ARAM + 6) ||
               (off >= TX && off < BANK_SIZE)) {
        b[off] = v;
    }
}

static void write16(void *opaque, uint32_t off, uint16_t v)
{
    if (off == CSR) {
        write_csr((int)(intptr_t)opaque, v, 0xffff);
    } else {
        write8(opaque, off, (uint8_t)(v >> 8));
        write8(opaque, off + 1, (uint8_t)v);
    }
}

/* Deliver received frames to the RX buffers. The receiver runs while
 * AMSW (ADDRESS) is set; with both buffers full it stops and the host queue
 * holds the rest. A frame is accepted when it is a group address
 * (multicast/broadcast) or its first six bytes equal ARAM -- the station
 * address in use, which DECnet rewrites at runtime; AROM keeps the burned-in
 * address and is never used to filter.
 */
void ags_csce_poll(void)
{
    static const uint8_t bc[6] = { 255, 255, 255, 255, 255, 255 };
    for (int i = 0; i < AGS_CSCE_SLOTS; i++) {
        if (!fitted[i] || !net_connected(net[i]))
            continue;
        uint8_t f[2048];
        for (;;) {
            uint16_t c = be16(bank[i]);
            /* Receiver on and both buffers full: stop -- net_recv is not
             * called and the host queue holds the rest. With the receiver off
             * (AMSW clear) the frames below are read and dropped, draining
             * the host queue. */
            if ((c & ADDRESS) && !(c & (RECEIVE_A | RECEIVE_B)))
                break;
            ssize_t n = net_recv(net[i], f, sizeof f);
            if (n <= 0)
                break;
            if (!(c & ADDRESS) || n < 14 || n > 1514)
                continue;                    /* not running, runt or jumbo */
            if (!(f[0] & 1) && memcmp(f, bank[i] + ARAM, 6))
                continue;                    /* foreign unicast */
            if (n < 60) {                    /* pad runts to the minimum */
                memset(f + n, 0, (size_t)(60 - n));
                n = 60;
            }
            bool b = !(c & RECEIVE_A);       /* B if A is taken, else A */
            uint8_t *d = bank[i] + (b ? RXB : RXA);
            /* Status word: length without FCS plus 6, bit 0x4000 set when
             * the frame is not a broadcast; then the frame and 4 FCS bytes. */
            unsigned h = (unsigned)n + 6;
            if (memcmp(f, bc, 6))
                h |= 0x4000;
            d[0] = (uint8_t)(h >> 8);
            d[1] = (uint8_t)h;
            memcpy(d + 2, f, (size_t)n);
            memset(d + 2 + n, 0, 4);
            c &= (uint16_t)~(b ? RECEIVE_B : RECEIVE_A);   /* frame delivered */
            /* RBBA names the older buffer when both are full: 0 = A, 1 = B. */
            if (b)
                c &= (uint16_t)~RBBA;
            else if (!(c & RECEIVE_B))
                c |= RBBA;                   /* B still full: B is older */
            else
                c &= (uint16_t)~RBBA;
            bank[i][CSR] = (uint8_t)(c >> 8);
            bank[i][CSR + 1] = (uint8_t)c;
            update_irq();
        }
    }
}

void ags_csce_default_mac(int slot, uint8_t mac[6])
{
    memset(mac, 0, 6);
    mac[0] = 0x02;          /* locally administered */
    mac[4] = (uint8_t)slot; /* the penultimate byte counts the slot */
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