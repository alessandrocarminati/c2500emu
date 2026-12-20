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
 *  - channel A is the console (host stdio/telnet); channel B's registers
 *    work but nothing is wired to it (like the 2500 DUART's aux port);
 *  - interrupts are register-modelled (ier/ivr/icr) but not delivered: the
 *    AGS takes them vectored (vector from ivr, the UART IRQ vectors 1-8 = 0x40-0x47),
 *    which the 2500's IPL autovector intc does not model. The boot ROM
 *    console is polled (CMR2_POLLED), so no interrupts are needed for the
 *    ROM banner; interrupt delivery is a later task.
 *  - the receive line is clean: characters arrive with CHAR_CMP set, no
 *    parity/framing errors; DCD/CTS read asserted and never change;
 *  - the boot ROM's init "dance": CCR=TBREAK sets
 *    TRSR_BREAK_ACK, which the ROM polls for (up to 10^6 times, else it
 *    hangs at "jmp lights"); it clears on a write-1 to trsr or on the
 *    next TCMD|RESET command.
 */
#include <string.h>
#include "scc.h"
#include "../state.h"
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

#define ICTSR_DCD 0x08
#define ICTSR_CTS 0x04

#define GSR_B_TXRDY 0x20
#define GSR_B_RXRDY 0x10
#define GSR_A_TXRDY 0x02
#define GSR_A_RXRDY 0x01

#define FIFO_DEPTH 4

struct channel {
    uint8_t cmr1, cmr2, s1r, s2r, tpr, ttr, rpr, rtr;
    uint8_t ctprh, ctprl, ctcr, omr, cth, ctl, pcr;
    uint8_t ier, ivr, icr;
    uint8_t rsr;
    bool    tx_en, rx_en;
    bool    break_ack;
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
    case 0x14: return rx_pop(c);
    case 0x18: return c->rsr;
    case 0x19: return trsr_value(c);
    case 0x1a: return ICTSR_DCD | ICTSR_CTS;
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
    case 0x0b: c->omr = v; break;
    case 0x0c: c->cth = v; break;
    case 0x0d: c->ctl = v; break;
    case 0x0e: c->pcr = v; break;
    case 0x0f: ccr_write(c, v); break;
    case 0x10: case 0x11: case 0x12: case 0x13:
        tx_write(c, v); break;
    case 0x18: c->rsr &= (uint8_t)~v; break;               /* write-1-clear */
    case 0x19: if (v & TRSR_BREAK_ACK) c->break_ack = false; break;
    case 0x1c: c->ier = v; break;
    case 0x1e: c->ivr = v; break;
    case 0x1f: c->icr = v; break;
    default: break;                                        /* rxfifo, ictsr, fill1 */
    }
}

void scc_advance(uint64_t cycles)
{
    struct channel *a = &d.ch[0];
    int ch;

    (void)cycles;   /* no baud-rate timing: input moves when the guest reads */
    while (a->rx_en && a->fifo_n < FIFO_DEPTH && (ch = console_getc()) >= 0)
        rx_push(a, (uint8_t)ch);
}

void scc_send_break(void)
{
    struct channel *a = &d.ch[0];

    if (a->rx_en) {
        rx_push(a, 0);
        a->rsr |= RSR_BRK_START | RSR_BRK_END | RSR_FRAME;
    }
}

void scc_reset(void)
{
    memset(&d, 0, sizeof d);
}

void scc_init(void)
{
    scc_reset();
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
                "gsr=%02x trsr=%02x rsr=%02x rx%s tx%s fifo=%d "
                "ivr=%02x ier=%02x icr=%02x\n",
                'A' + i, c->cmr1, c->cmr2, c->tpr, c->rpr, gsr_value(),
                trsr_value(c), c->rsr, c->rx_en ? "+" : "-",
                c->tx_en ? "+" : "-", c->fifo_n, c->ivr, c->ier, c->icr);
    }
}