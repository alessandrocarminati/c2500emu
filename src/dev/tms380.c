/*
 * TMS380C16 Token Ring controller running Madge "Fastmac Plus" firmware,
 * modelled at the host interface: the adapter's own processor is not
 * emulated. IOS downloads its firmware into adapter RAM and reads it back;
 * the model keeps the bytes and ignores them. Everything after that follows
 * the driver: hard reset, init, open, transmit, frame input and the SIF
 * interrupt handler.
 *
 * SIF registers, 16 bits each:
 *   +0 data   +2 data, address += 2   +6 interrupt   +8 control (SIFACL)
 *   +A address, low 16 bits   +C address, high bits ("chapter")
 *
 * Bring-up: control with HALT set, then clear -> self test passes (INIT);
 * EXECUTE with the init block at 1:0A00 -> SCB/SSB magic written by DMA,
 * INIT cleared, pointer tables published; then SRB commands (open, ...).
 */
#include <string.h>
#include "tms380.h"
#include "../intc.h"
#include "../state.h"

#define UNITS     2
#define RAM_SIZE  0x20000u        /* 128 KB: chapters 0 and 1, then wraps */
#define MAX_FRAME 18000

enum { ACL_RESET = 0x0080, ACL_HALT = 0x0040, ACL_SINTEN = 0x0008 };
enum { INT_EXECUTE = 0x1000, INT_SRB_CMD = 0x2000, INT_SOFTRESET = 0xff00,
       INT_CLR_SRB = 0x0200, INT_CLR_ARB = 0x0100,
       STS_SYSINT = 0x0080, STS_INIT = 0x0040, STS_SRB_FREE = 0x0002,
       STS_ARB_REQ = 0x0001 };
enum { SRB_OPEN = 0x03, SRB_CLOSE = 0x04 };
enum { PH_HALTED, PH_TESTED, PH_RUNNING };

/* Adapter addresses, all in chapter 1. The driver learns every one of them
 * from the tables at 0A00 and 1000, so the values are ours to choose. */
#define C1        0x10000u
#define INITBLK   0x0a00u         /* 22 bytes TI, 30 MAC, 62 Fastmac */
#define TBL_TI    0x0a00u
#define TBL_MADGE 0x1000u
#define A_SSB     0x1100u
#define A_SRB     0x1140u
#define A_ARB     0x1200u
#define A_IPB     0x1280u
#define A_STB     0x1300u         /* Fastmac status block */
#define A_BIA     0x1400u
#define A_SWLEV   0x1410u
#define A_ADDRS   0x1440u
#define A_PARMS   0x1480u
#define A_MACBUF  0x1500u
#define A_LLC     0x1580u
#define A_SPEED   0x1600u
#define A_RAMKB   0x1610u
#define A_RXSLOTS 0x2000u
#define A_TXSLOTS 0x3000u
#define SLOT_SIZE 32u

static struct tr_unit {
    uint8_t  ram[RAM_SIZE];
    uint16_t adr, adrx, actl, sts;
    uint8_t  phase, open;
    uint8_t  node[6];
    uint16_t rx_slot, tx_slot;    /* next slot the adapter will use */
    uint32_t tx, rx, dropped;
} tr[UNITS];
static netdev *nets[UNITS];

static uint16_t get(const struct tr_unit *u, uint32_t a)
{
    a &= RAM_SIZE - 2;
    return (uint16_t)(u->ram[a] << 8 | u->ram[a + 1]);
}

static void put(struct tr_unit *u, uint32_t a, uint16_t v)
{
    a &= RAM_SIZE - 2;
    u->ram[a] = (uint8_t)(v >> 8);
    u->ram[a + 1] = (uint8_t)v;
}

static uint32_t get_addr(const struct tr_unit *u, uint32_t a)
{
    return ((uint32_t)get(u, a) << 16 | get(u, a + 2)) & 0xffffff;
}

static bool irq(int n)
{
    return (tr[n].sts & STS_SYSINT) && (tr[n].actl & ACL_SINTEN);
}

static void update_irq(int n)
{
    intc_set_line(IRQ_LEVEL_LANCE, n ? IRQ_SRC_TOKEN1 : IRQ_SRC_TOKEN0, irq(n));
}

/* Ring 0 is network A (bit 0), ring 1 of a 2R2T board
 * is network F (bit 5). The reset lines in reg2 use the same bits. */
static const uint16_t unit_bit[UNITS] = { 0x0001, 0x0020 };

unsigned tms380_irq_status(void)
{
    unsigned v = 0;
    for (int n = 0; n < UNITS; n++)
        if (irq(n))
            v |= unit_bit[n];
    return v;
}

/* EXECUTE after the self test: init380() */
static void initialize(int n)
{
    static const uint16_t scb_ssb[8] = { 0x0000, 0xc1e2, 0xd48b, 0,
                                         0xffff, 0xd1d7, 0xc5d9, 0xc3d4 };
    static const uint16_t ti[8] = { A_BIA, A_SWLEV, A_ADDRS, A_PARMS,
                                    A_MACBUF, A_LLC, A_SPEED, A_RAMKB };
    static const uint16_t madge[5] = { A_SSB, A_SRB, A_ARB, A_STB, A_IPB };
    struct tr_unit *u = &tr[n];
    uint32_t scb = get_addr(u, C1 + INITBLK + 14);
    uint32_t fastmac = C1 + INITBLK + 22 + 30;
    uint8_t bia[6];

    for (unsigned i = 0; i < 6; i++) {
        bia[i] = u->ram[C1 + INITBLK + 22 + 10 + i];
        u->node[i] = u->ram[fastmac + 14 + i];
    }
    unsigned rx_slots = get(u, fastmac + 56), tx_slots = get(u, fastmac + 58);
    if (!rx_slots || rx_slots > 64)
        rx_slots = 32;
    if (!tx_slots || tx_slots > 64)
        tx_slots = 16;

    for (unsigned i = 0; i < 8; i++)
        if (i != 3)
            bus_dma_write16(scb + 2 * i, scb_ssb[i]);
    for (unsigned i = 0; i < 8; i++)
        put(u, C1 + TBL_TI + 2 * i, ti[i]);
    for (unsigned i = 0; i < 5; i++)
        put(u, C1 + TBL_MADGE + 2 * i, madge[i]);
    memset(&u->ram[C1 + A_SSB], 0, A_TXSLOTS + 64 * SLOT_SIZE - A_SSB);
    memcpy(&u->ram[C1 + A_BIA], bia, 6);
    memcpy(&u->ram[C1 + A_ADDRS], u->node, 6);
    put(u, C1 + A_SPEED, 0xffff);            /* 16 Mbit/s */
    put(u, C1 + A_RAMKB, RAM_SIZE / 1024);

    /* circular lists of slots: next pointer at +10 (rx) and +14 (tx) */
    for (unsigned i = 0; i < rx_slots; i++)
        put(u, C1 + A_RXSLOTS + SLOT_SIZE * i + 10,
            (uint16_t)(A_RXSLOTS + SLOT_SIZE * ((i + 1) % rx_slots)));
    for (unsigned i = 0; i < tx_slots; i++)
        put(u, C1 + A_TXSLOTS + SLOT_SIZE * i + 14,
            (uint16_t)(A_TXSLOTS + SLOT_SIZE * ((i + 1) % tx_slots)));
    put(u, C1 + A_STB + 50, A_RXSLOTS);
    put(u, C1 + A_STB + 52, A_TXSLOTS);
    u->rx_slot = A_RXSLOTS;
    u->tx_slot = A_TXSLOTS;
    u->sts = 0;
    u->phase = PH_RUNNING;
    u->open = 0;
    LOGD("tms380", "ring %d initialized: %u rx, %u tx slots", n, rx_slots, tx_slots);
}

/* Every command succeeds at once: return code 0 at SRB+2. */
static void srb_command(int n)
{
    struct tr_unit *u = &tr[n];
    uint8_t func = u->ram[C1 + A_SRB];

    LOGD("tms380", "ring %d: SRB command %02x", n, func);
    if (func == SRB_OPEN) {
        for (unsigned i = 0; i < 6; i++)
            u->node[i] = u->ram[C1 + A_SRB + 10 + i];
        put(u, C1 + A_SRB + 6, 0);           /* open error */
        u->open = 1;
    } else if (func == SRB_CLOSE) {
        u->open = 0;
    }
    u->ram[C1 + A_SRB + 2] = 0;
    u->sts |= STS_SYSINT | STS_SRB_FREE;
}

static uint16_t tms380_read16(void *o, uint32_t off)
{
    struct tr_unit *u = o;
    uint32_t a = (uint32_t)u->adrx << 16 | u->adr;
    uint16_t v;

    switch (off & ~1u) {
    case 0x0: return get(u, a);
    case 0x2: v = get(u, a); u->adr = (uint16_t)(u->adr + 2); return v;
    case 0x6: return u->sts;
    case 0x8: return u->actl;
    case 0xa: return u->adr;
    case 0xc: return u->adrx;
    default:  return 0;
    }
}

static void write_actl(struct tr_unit *u, uint16_t v)
{
    uint16_t old = u->actl;
    u->actl = v;
    if (v & (ACL_RESET | ACL_HALT)) {
        u->phase = PH_HALTED;
        u->sts = 0;
        u->open = 0;
    } else if (old & ACL_HALT) {             /* released: self test passes */
        u->phase = PH_TESTED;
        u->sts = STS_INIT;
    }
}

static void write_int(int n, uint16_t v)
{
    struct tr_unit *u = &tr[n];
    if (v == INT_SOFTRESET) {
        u->phase = PH_TESTED;
        u->sts = STS_INIT;
        u->open = 0;
        return;
    }
    if (u->phase == PH_TESTED) {
        if (v & INT_EXECUTE)
            initialize(n);
        return;
    }
    if (!(v & STS_SYSINT))
        u->sts &= (uint16_t)~STS_SYSINT;
    if (v & INT_CLR_SRB)
        u->sts &= (uint16_t)~STS_SRB_FREE;
    if (v & INT_CLR_ARB)
        u->sts &= (uint16_t)~STS_ARB_REQ;
    if ((v & INT_SRB_CMD) && u->phase == PH_RUNNING)
        srb_command(n);
}

static void tms380_write16(void *o, uint32_t off, uint16_t v)
{
    struct tr_unit *u = o;
    uint32_t a = (uint32_t)u->adrx << 16 | u->adr;

    switch (off & ~1u) {
    case 0x0: put(u, a, v); break;
    case 0x2: put(u, a, v); u->adr = (uint16_t)(u->adr + 2); break;
    case 0x6: write_int((int)(u - tr), v); break;
    case 0x8: write_actl(u, v); break;
    case 0xa: u->adr = v; break;
    case 0xc: u->adrx = v; break;
    default:  break;
    }
    update_irq((int)(u - tr));
}

/* ---- frames ---------------------------------------------------------------
 * AC FC DA(6) SA(6) data, no FCS on the wire; the adapter passes four FCS
 * bytes to the host, which strips them. */

static void receive(int n, const uint8_t *f, size_t len)
{
    struct tr_unit *u = &tr[n];
    uint32_t slot = C1 + u->rx_slot;

    if (len < 14 || !u->open)
        return;
    if (!(f[2] & 0x80) && memcmp(f + 2, u->node, 6))
        return;                              /* unicast for another station */
    if (get(u, slot)) {                      /* slot not emptied yet */
        u->dropped++;
        return;
    }
    uint32_t buf = get_addr(u, slot + 4);
    for (size_t i = 0; i < len + 4; i++)
        bus_dma_write8(buf + (uint32_t)i, i < len ? f[i] : 0);
    put(u, slot + 8, 0x0001);                /* status: address matched */
    put(u, slot, (uint16_t)(len + 4));
    u->rx_slot = get(u, slot + 10);
    u->rx++;
    u->sts |= STS_SYSINT;
    update_irq(n);
}

void tms380_poll_rx(void)
{
    static uint8_t buf[MAX_FRAME];
    for (int n = 0; n < UNITS; n++) {
        ssize_t len;
        if (!nets[n])
            continue;
        for (int k = 0; k < 8 && (len = net_recv(nets[n], buf, sizeof buf)) > 0; k++)
            receive(n, buf, (size_t)len);
    }
}

/* A slot is ready when the small-buffer length is written, last: a length,
 * or 0x8000 for "large buffer only". Zero lengths give the slot back; the
 * driver collects finished slots itself, without an interrupt. */
static void transmit(int n)
{
    static uint8_t f[MAX_FRAME];
    struct tr_unit *u = &tr[n];

    for (int k = 0; k < 32 && u->open; k++) {
        uint32_t slot = C1 + u->tx_slot;
        uint16_t small = get(u, slot + 2);
        if (!small)
            return;
        bool large = (small & 0x8000) != 0;
        size_t len = large ? get(u, slot + 4) : small;
        uint32_t buf = get_addr(u, slot + (large ? 16 : 10));
        if (len > sizeof f)
            len = sizeof f;
        for (size_t i = 0; i < len; i++)
            f[i] = bus_dma_read8(buf + (uint32_t)i);
        if (nets[n])
            net_send(nets[n], f, len);
        u->tx++;
        put(u, slot + 2, 0);
        put(u, slot + 4, 0);
        u->tx_slot = get(u, slot + 14);
    }
}

void tms380_step(void)
{
    for (int n = 0; n < UNITS; n++)
        transmit(n);
}

/* ---- set-up --------------------------------------------------------------- */

static void reset_unit(int n)
{
    struct tr_unit *u = &tr[n];
    u->actl = ACL_RESET | ACL_HALT;
    u->sts = 0;
    u->phase = PH_HALTED;
    u->open = 0;
    update_irq(n);
}

void tms380_reset_lines(uint16_t mask)
{
    for (int n = 0; n < UNITS; n++)
        if (mask & unit_bit[n])
            reset_unit(n);
}

void tms380_reset(void) { tms380_reset_lines(0xffff); }
void tms380_init(void) { memset(tr, 0, sizeof tr); tms380_reset(); }
void tms380_attach(int unit, netdev *n) { nets[unit] = n; }

static const io_region regions[UNITS] = {
    { .name = "tms380-0", .base = 0x02131000, .size = 0x10, .opaque = &tr[0],
      .read16 = tms380_read16, .write16 = tms380_write16 },
    { .name = "tms380-1", .base = 0x02133000, .size = 0x10, .opaque = &tr[1],
      .read16 = tms380_read16, .write16 = tms380_write16 },
};
const io_region *tms380_region(int unit) { return &regions[unit]; }

void tms380_state(state *s) { state_field(s, "tms380", tr, sizeof tr); }

void tms380_info(FILE *fp)
{
    static const char *const phase[] = { "halted", "tested", "running" };
    for (int n = 0; n < UNITS; n++)
        fprintf(fp, "tms380 %d: %s, ring %s, status %04x, %u tx, %u rx, %u dropped\n",
                n, phase[tr[n].phase], tr[n].open ? "open" : "closed", tr[n].sts,
                tr[n].tx, tr[n].rx, tr[n].dropped);
}
