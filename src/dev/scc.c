/*
 * Signetics/Philips SCN68562 DUSCC ("S68562") at 0x02120100: the AGS
 * console UART. Two channels 32 bytes apart (layout per the SCN68562
 * datasheet):
 *
 *   +0x00 cmr1  channel mode 1 (async, parity)   +0x10 txfifo[4] (write)
 *   +0x01 cmr2  channel mode 2 (polled, loop)    +0x14 rxfifo[4] (read [0])
 *   +0x02 s1r   SYN1 / secondary address 1       +0x18 rsr   receiver status
 *   +0x03 s2r   SYN2 / secondary address 2       +0x19 trsr  tx/rx status
 *   +0x04 tpr   transmitter parameter            +0x1a ictsr input status
 *   +0x05 ttr   transmitter timing               +0x1b gsr   general status
 *   +0x06 rpr   receiver parameter               +0x1c ier   interrupt enable
 *   +0x07 rtr   receiver timing                  +0x1d fill1 unused
 *   +0x08 ctprh counter/timer preset high        +0x1e ivr   interrupt vector
 *   +0x09 ctprl counter/timer preset low         +0x1f icr   interrupt control
 *   +0x0a ctcr  counter/timer control
 *   +0x0b omr   output and misc (DTR/RTS)
 *   +0x0c cth   counter/timer high
 *   +0x0d ctl   counter/timer low
 *   +0x0e pcr   pin configuration
 *   +0x0f ccr   channel command (write)
 *
 * Channel B starts at +0x20. gsr is shared: both channel offsets read the
 * same four status bits (GSR_A_TXRDY/RXRDY, GSR_B_TXRDY/RXRDY). rsr, trsr
 * (BREAK_ACK) and ictsr change bits are write-1-to-clear, as the console
 * driver's status/spurious handlers expect.
 *
 * Differences from the real chip:
 *  - no baud-rate timing: characters move instantly (as in duart.c), so the
 *    BRG and the channel counter/timers are stored but not run;
 *  - channel A is the console (host stdio/telnet); channel B is the AUX
 *    line, wired to the --aux TCP byte stream: TX leaves via
 *    auxline_putc and RX drains auxline_getc, both dropped with no client.
 *    Channel B's DCD follows the client and dropping DTR (omr bit 1) hangs
 *    the client up;
 *  - interrupts are delivered: the AGS takes them vectored (vector from ivr,
 *    the UART IRQ vectors 1-8 = 0x40-0x47). scc.c drives an IPL-5 level
 *    source and registers a vector provider with the intc, so c2500_int_ack
 *    returns the S68562 vector instead of the IPL autovector. The boot ROM
 *    console is polled (CMR2_POLLED), so no interrupts are needed for the
 *    ROM banner.
 *  - the receive line is clean: characters arrive with CHAR_CMP set, no
 *    parity/framing errors; CTS reads asserted. DCD follows the AUX client on
 *    channel B with --aux; channel A, and B without --aux, keep the
 *    constant DCD the model always reported;
 *  - the boot ROM's init "dance": CCR=TBREAK sets
 *    TRSR_BREAK_ACK, which the ROM polls for (up to 10^6 times, else it
 *    hangs at "jmp lights"); it clears on a write-1 to trsr or on the
 *    next TCMD|RESET command.
 */
#include <string.h>
#include "scc.h"
#include "../state.h"
#include "../intc.h"
#include "../host/auxline.h"
#include "../host/console.h"

#define CMR2_LOOP   0x80

#define CCR_RCMD    0x40

#define RSR_CHAR_CMP  0x80
#define RSR_OVERRUN   0x20
#define RSR_BRK_END   0x08
#define RSR_BRK_START 0x04
#define RSR_FRAME     0x02

#define TRSR_TX_EMPTY   0x80
#define TRSR_BREAK_ACK  0x10

#define ICTSR_DDCD 0x20
#define ICTSR_DCD 0x08
#define ICTSR_CTS 0x04

#define GSR_B_TXRDY 0x20
#define GSR_B_RXRDY 0x10
#define GSR_A_TXRDY 0x02
#define GSR_A_RXRDY 0x01

/* Interrupt enable register (per channel). The IER_RSR_*
 * bits gate the matching RSR bit pairs: _76=bits7:6, _54=5:4, _32=3:2, _10=1:0. */
#define IER_DCD_CTS   0x80
#define IER_TX_RDY    0x40
#define IER_TRSR_73   0x20
#define IER_RX_RDY    0x10
#define IER_RSR_76    0x08
#define IER_RSR_54    0x04
#define IER_RSR_32    0x02
#define IER_RSR_10    0x01

/* Interrupt control register - shared, lives in channel A's slot (channel B's
 * icr is "Not used"). Drives vectoring, channel priority and
 * which channels may interrupt at all. */
#define ICR_INTERLEAVE_B 0xC0
#define ICR_INTERLEAVE_A 0x80
#define ICR_PRIORITY_B   0x40
#define ICR_PRIORITY_A   0x00
#define ICR_VSTATUS      0x04
#define ICR_A_ENABLE     0x02
#define ICR_B_ENABLE     0x01

#define FIFO_DEPTH 4

struct channel {
    uint8_t cmr1, cmr2, s1r, s2r, tpr, ttr, rpr, rtr;
    uint8_t ctprh, ctprl, ctcr, omr, cth, ctl, pcr;
    uint8_t ier, ivr, icr;
    uint8_t rsr;
    bool    tx_en, rx_en;
    bool    break_ack;
    bool    dcd;      /* carrier state reported in ictsr (channel B) */
    bool    ddcd;     /* change-in-DCD latch, ictsr bit 5, write-1-to-clear */
    uint8_t fifo[FIFO_DEPTH];
    int     fifo_n;
};

static struct {
    struct channel ch[2];
} d;

static uint8_t gsr_value(void)
{
    uint8_t v = 0;
    if (d.ch[0].tx_en) v |= GSR_A_TXRDY;
    if (d.ch[0].fifo_n) v |= GSR_A_RXRDY;
    if (d.ch[1].tx_en) v |= GSR_B_TXRDY;
    if (d.ch[1].fifo_n) v |= GSR_B_RXRDY;
    return v;
}

static uint8_t trsr_value(const struct channel *c)
{
    uint8_t v = 0;
    if (c->tx_en)
        v |= TRSR_TX_EMPTY;   /* instant drain: empty whenever enabled */
    if (c->break_ack)
        v |= TRSR_BREAK_ACK;
    return v;
}

/*
 * The DCD a channel's ictsr reports. With --aux, channel B follows the AUX
 * TCP client: dcd is the client's connection state, updated in
 * scc_advance. Channel A, and B without --aux, keep the constant carrier
 * the model always reported (the ictsr reads DCD|CTS asserted).
 */
static bool ch_dcd(const struct channel *c)
{
    if (c == &d.ch[1] && auxline_enabled())
        return c->dcd;
    return true;
}

/*
 * Highest-priority pending interrupt type for a channel:
 *   0 = receiver ready, 1 = transmitter ready, 2 = receiver status change.
 * Returns -1 when nothing is pending. The counter/timer (type 3) is not
 * modelled (no baud-rate timing), so it never pends. IER_DCD_CTS pends
 * type 2 while ddcd is latched (a DCD change on channel B);
 * IER_TRSR_73 stays inert: TRSR only carries TX_EMPTY/BREAK_ACK.
 */
static int ch_pending_type(const struct channel *c)
{
    uint8_t rsr_mask = 0;

    if (c->ier & IER_RSR_76) rsr_mask |= 0xC0;
    if (c->ier & IER_RSR_54) rsr_mask |= 0x30;
    if (c->ier & IER_RSR_32) rsr_mask |= 0x0C;
    if (c->ier & IER_RSR_10) rsr_mask |= 0x03;

    if ((c->ier & IER_RX_RDY) && c->fifo_n)
        return 0;
    if ((c->ier & IER_TX_RDY) && c->tx_en)
        return 1;
    if (c->rsr & rsr_mask)
        return 2;
    if ((c->ier & IER_DCD_CTS) && c->ddcd)
        return 2;
    return -1;
}

/*
 * Vector for the highest-priority pending SCC interrupt, or 0 if none.
 * The source occupies vector bits 2:0 when ICR_VSTATUS is set:
 * source = (channel << 2) | type, i.e. the UART IRQ vectors 1-8 = 0x40-0x47
 * for ivr = 0x40. Channel order follows ICR_PRIORITY (bit 6:
 * B first); within a channel RX beats TX beats status. The shared ICR and
 * the base IVR live in channel A's slot.
 */
static unsigned int scc_vector(void)
{
    uint8_t icr = d.ch[0].icr;
    int order[2] = { 0, 1 };
    int i;

    if (!(icr & (ICR_A_ENABLE | ICR_B_ENABLE)))
        return 0;
    if (icr & ICR_PRIORITY_B) {
        order[0] = 1;
        order[1] = 0;
    }
    for (i = 0; i < 2; i++) {
        int ch = order[i];
        struct channel *c = &d.ch[ch];
        int enabled = (ch == 0) ? (icr & ICR_A_ENABLE) : (icr & ICR_B_ENABLE);
        int type;

        if (!enabled)
            continue;
        type = ch_pending_type(c);
        if (type < 0)
            continue;
        if (icr & ICR_VSTATUS)
            return (d.ch[0].ivr & 0xF8) | (unsigned int)(ch << 2) |
                   (unsigned int)type;
        return d.ch[0].ivr;
    }
    return 0;
}

/* Level source to the intc: asserted while the SCC has a pending enabled
 * interrupt. Also the vector provider registered for IPL 5 (AGS only). */
static void update_irq(void)
{
    intc_set_line(IRQ_LEVEL_SCC, IRQ_SRC_SCC, scc_vector() != 0);
}

static void rx_push(struct channel *c, uint8_t v)
{
    if (c->fifo_n == FIFO_DEPTH) {
        c->rsr |= RSR_OVERRUN;
        return;
    }
    c->fifo[c->fifo_n++] = v;
    c->rsr |= RSR_CHAR_CMP;
}

static uint8_t rx_pop(struct channel *c)
{
    if (!c->fifo_n)
        return 0;
    uint8_t v = c->fifo[0];
    memmove(c->fifo, c->fifo + 1, (size_t)c->fifo_n - 1);
    c->fifo_n--;
    return v;
}

static void tx_write(struct channel *c, uint8_t v)
{
    if (!c->tx_en)
        return;
    if (c->cmr2 & CMR2_LOOP) {
        rx_push(c, v);               /* loopback: the TX output feeds the RX */
        return;
    }
    if (c == &d.ch[0])
        console_putc(v);             /* channel A = console; leaves at once */
    else
        auxline_putc(v);             /* channel B = AUX line */
}

static void ccr_write(struct channel *c, uint8_t v)
{
    bool rcmd = (v & CCR_RCMD) != 0;

    switch (v & 0x07) {
    case 0x0:                                       /* RESET: cease, clear */
        if (rcmd) {
            c->rx_en = false;
            c->fifo_n = 0;
            c->rsr = 0;
        } else {
            c->tx_en = false;
            c->break_ack = false;
        }
        break;
    case 0x2:                                       /* ENABLE */
        if (rcmd) c->rx_en = true; else c->tx_en = true;
        break;
    case 0x3:                                       /* DISABLE, FIFO pending */
        if (rcmd) c->rx_en = false; else c->tx_en = false;
        break;
    case 0x7:                                       /* TBREAK: needs reset */
        if (!rcmd)
            c->break_ack = true;
        break;
    default:
        break;
    }
}

static uint8_t scc_read8(void *o, uint32_t off)
{
    (void)o;
    struct channel *c = &d.ch[off >= 32 ? 1 : 0];

    switch (off & 31) {
    case 0x00: return c->cmr1;
    case 0x01: return c->cmr2;
    case 0x02: return c->s1r;
    case 0x03: return c->s2r;
    case 0x04: return c->tpr;
    case 0x05: return c->ttr;
    case 0x06: return c->rpr;
    case 0x07: return c->rtr;
    case 0x08: return c->ctprh;
    case 0x09: return c->ctprl;
    case 0x0a: return c->ctcr;
    case 0x0b: return c->omr;
    case 0x0c: return c->cth;
    case 0x0d: return c->ctl;
    case 0x0e: return c->pcr;
    case 0x14: {
        uint8_t v = rx_pop(c);
        update_irq();
        return v;
    }
    case 0x18: return c->rsr;
    case 0x19: return trsr_value(c);
    case 0x1a: {
        uint8_t v = ICTSR_CTS;
        if (ch_dcd(c))
            v |= ICTSR_DCD;
        if (c->ddcd)
            v |= ICTSR_DDCD;
        return v;
    }
    case 0x1b: return gsr_value();
    case 0x1c: return c->ier;
    case 0x1e: return c->ivr;
    case 0x1f: return c->icr;
    default:   return 0;   /* ccr, tx/rxfifo[1..3], fill1: unused on read */
    }
}

static void scc_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    struct channel *c = &d.ch[off >= 32 ? 1 : 0];

    switch (off & 31) {
    case 0x00: c->cmr1 = v; break;
    case 0x01: c->cmr2 = v; break;
    case 0x02: c->s1r = v; break;
    case 0x03: c->s2r = v; break;
    case 0x04: c->tpr = v; break;
    case 0x05: c->ttr = v; break;
    case 0x06: c->rpr = v; break;
    case 0x07: c->rtr = v; break;
    case 0x08: c->ctprh = v; break;
    case 0x09: c->ctprl = v; break;
    case 0x0a: c->ctcr = v; break;
    case 0x0b: {
        /* Dropping DTR (omr bit 1) on channel B hangs up the AUX
         * client -- GS 8.0(9) clears DTR at `disconnect`. DTR low from
         * the start (the boot value is omr=0x01, RTS on) must not hang
         * up, so only a 1->0 transition acts. Channel A has no AUX
         * client. */
        bool dtr_was = (c->omr & 0x02) != 0;
        c->omr = v;
        if (c == &d.ch[1] && dtr_was && (v & 0x02) == 0)
            auxline_hangup();
        break;
    }
    case 0x0c: c->cth = v; break;
    case 0x0d: c->ctl = v; break;
    case 0x0e: c->pcr = v; break;
    case 0x0f: ccr_write(c, v); break;
    case 0x10: case 0x11: case 0x12: case 0x13:
        tx_write(c, v); break;
    case 0x18: c->rsr &= (uint8_t)~v; break;               /* write-1-clear */
    case 0x19: if (v & TRSR_BREAK_ACK) c->break_ack = false; break;
    case 0x1a: if (v & ICTSR_DDCD) c->ddcd = false; break;  /* write-1-clear */
    case 0x1c: c->ier = v; break;
    case 0x1e: c->ivr = v; break;
    case 0x1f: c->icr = v; break;
    default: break;                                        /* rxfifo, fill1 */
    }
    update_irq();
}

void scc_advance(uint64_t cycles)
{
    struct channel *a = &d.ch[0];
    struct channel *b = &d.ch[1];
    int ch;
    bool connected;
    bool changed = false;

    (void)cycles;   /* no baud-rate timing: input moves when the guest reads */
    while (a->rx_en && a->fifo_n < FIFO_DEPTH && (ch = console_getc()) >= 0) {
        rx_push(a, (uint8_t)ch);
        changed = true;
    }
    /* Channel B is the AUX line: accept a waiting client, then move
     * its bytes into channel B's FIFO. Without --aux (or without a client)
     * auxline_connected/getc are no-ops, so channel B stays empty as before. */
    connected = auxline_connected();
    while (b->rx_en && b->fifo_n < FIFO_DEPTH && (ch = auxline_getc()) >= 0) {
        rx_push(b, (uint8_t)ch);
        changed = true;
    }
    /* With --aux, channel B's DCD follows the AUX client and a change
     * latches DDCD (ictsr bit 5) so an enabled IER_DCD_CTS can report it.
     * Without --aux the carrier stays as it is and the ictsr keeps reading
     * the constant DCD|CTS. */
    if (auxline_enabled() && b->dcd != connected) {
        b->dcd = connected;
        b->ddcd = true;
        changed = true;
    }
    if (changed)
        update_irq();
}

void scc_send_break(void)
{
    struct channel *a = &d.ch[0];

    if (a->rx_en) {
        rx_push(a, 0);
        a->rsr |= RSR_BRK_START | RSR_BRK_END | RSR_FRAME;
        update_irq();
    }
}

void scc_reset(void)
{
    memset(&d, 0, sizeof d);
}

void scc_init(void)
{
    scc_reset();
    intc_set_vector_provider(IRQ_LEVEL_SCC, scc_vector);
}

static const io_region region = {
    .name = "scc", .base = 0x02120100, .size = 0x40,
    .read8 = scc_read8, .write8 = scc_write8,
};

const io_region *scc_region(void) { return &region; }

void scc_state(state *s)
{
    state_field(s, "scc", &d, sizeof d);
}

void scc_info(FILE *fp)
{
    for (int i = 0; i < 2; i++) {
        const struct channel *c = &d.ch[i];
        fprintf(fp, "scc %c: cmr1=%02x cmr2=%02x tpr=%02x rpr=%02x "
                "gsr=%02x trsr=%02x rsr=%02x rx%s tx%s dcd%s dtr%s fifo=%d "
                "ivr=%02x ier=%02x icr=%02x\n",
                'A' + i, c->cmr1, c->cmr2, c->tpr, c->rpr, gsr_value(),
                trsr_value(c), c->rsr, c->rx_en ? "+" : "-",
                c->tx_en ? "+" : "-", ch_dcd(c) ? "+" : "-",
                (c->omr & 0x02) ? "+" : "-", c->fifo_n, c->ivr, c->ier,
                c->icr);
    }
}