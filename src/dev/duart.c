/*
 * SCN2681 DUART. Registers are on consecutive byte addresses (as mapped by
 * legacy/uart.pas):
 *
 *        read             write
 *   0    MR1A/MR2A        MR1A/MR2A
 *   1    SRA              CSRA
 *   2    (BRG test) FF    CRA
 *   3    RHRA             THRA
 *   4    IPCR             ACR
 *   5    ISR              IMR
 *   6    CTU              CTUR
 *   7    CTL              CTLR
 *   8-B  same for channel B
 *   C    (reserved) FF    (reserved)
 *   D    input port       OPCR
 *   E    start counter    set output bits
 *   F    stop counter     reset output bits
 *
 * Differences from the original:
 *  - the ISR reflects the real status (TxRDY, RxRDY/FFULL, break change,
 *    counter ready) instead of being cleared on every instruction;
 *  - the interrupt (level 5) is level-sensitive: asserted while ISR & IMR;
 *  - TxRDY follows the transmitter enable; output goes straight to the host;
 *  - the counter/timer runs from the 3.6864 MHz crystal (X1/16 by default)
 *    instead of one count per 256 instructions.
 * Channel B (aux port) is accepted but not connected to anything.
 */
#include <string.h>
#include "duart.h"
#include "../intc.h"
#include "../state.h"
#include "../host/console.h"

#define SR_RXRDY  0x01
#define SR_FFULL  0x02
#define SR_TXRDY  0x04
#define SR_TXEMT  0x08
#define SR_RB     0x80

#define ISR_TXRDYA   0x01
#define ISR_RXRDYA   0x02
#define ISR_BREAKA   0x04
#define ISR_CTR      0x08
#define ISR_TXRDYB   0x10
#define ISR_RXRDYB   0x20
#define ISR_BREAKB   0x40
#define ISR_IPC      0x80

#define XTAL_HZ 3686400u

struct channel {
    uint8_t mr1, mr2, mr_ptr;
    uint8_t sr, csr;
    bool    tx_en, rx_en;
    uint8_t fifo[3];
    int     fifo_n;
    bool    break_change;
};

static struct {
    struct channel ch[2];
    uint8_t  acr, imr, ipcr, opcr, opr;
    uint16_t ctr_preset, ctr;
    bool     ctr_running, ctr_ready;
    uint32_t cpu_hz;
    uint64_t ctr_acc;     /* fixed-point accumulator, units of XTAL/cpu */
} d;

static uint8_t isr_value(void)
{
    uint8_t isr = 0;
    struct channel *a = &d.ch[0], *b = &d.ch[1];

    if (a->sr & SR_TXRDY) isr |= ISR_TXRDYA;
    if (a->sr & ((a->mr1 & 0x40) ? SR_FFULL : SR_RXRDY)) isr |= ISR_RXRDYA;
    if (a->break_change) isr |= ISR_BREAKA;
    if (d.ctr_ready) isr |= ISR_CTR;
    if (b->sr & SR_TXRDY) isr |= ISR_TXRDYB;
    if (b->sr & ((b->mr1 & 0x40) ? SR_FFULL : SR_RXRDY)) isr |= ISR_RXRDYB;
    if (b->break_change) isr |= ISR_BREAKB;
    if (d.ipcr & 0xf0) isr |= ISR_IPC;
    return isr;
}

static void update_irq(void)
{
    intc_set_line(IRQ_LEVEL_DUART, IRQ_SRC_DUART, (isr_value() & d.imr) != 0);
}

static void update_rx_status(struct channel *c)
{
    c->sr &= (uint8_t)~(SR_RXRDY | SR_FFULL);
    if (c->fifo_n)
        c->sr |= SR_RXRDY;
    if (c->fifo_n == 3)
        c->sr |= SR_FFULL;
}

static void rx_push(struct channel *c, uint8_t v)
{
    if (c->fifo_n < 3)
        c->fifo[c->fifo_n++] = v;
    update_rx_status(c);
}

static uint8_t rx_pop(struct channel *c)
{
    uint8_t v = c->fifo[0];
    if (c->fifo_n) {
        memmove(c->fifo, c->fifo + 1, 2);
        c->fifo_n--;
    }
    if (!c->fifo_n)
        c->sr &= (uint8_t)~SR_RB;
    update_rx_status(c);
    return v;
}

static void command(struct channel *c, uint8_t v)
{
    if (v & 0x01) c->rx_en = true;
    if (v & 0x02) c->rx_en = false;
    if (v & 0x04) c->tx_en = true;
    if (v & 0x08) c->tx_en = false;
    if (c->tx_en)
        c->sr |= SR_TXRDY | SR_TXEMT;
    else
        c->sr &= (uint8_t)~(SR_TXRDY | SR_TXEMT);

    switch (v & 0x70) {
    case 0x10: c->mr_ptr = 0; break;                              /* reset MR pointer */
    case 0x20: c->rx_en = false; c->fifo_n = 0; update_rx_status(c); break; /* reset Rx */
    case 0x30: c->tx_en = false; c->sr &= (uint8_t)~(SR_TXRDY | SR_TXEMT); break; /* reset Tx */
    case 0x40: c->sr &= 0x0f; break;                              /* reset error status */
    case 0x50: c->break_change = false; break;                    /* reset break change int */
    default: break;                                               /* start/stop break: ignored */
    }
}

static void transmit(int n, uint8_t v)
{
    struct channel *c = &d.ch[n];
    if (!c->tx_en)
        return;
    if (n == 0)
        console_putc(v);
    /* the byte leaves immediately: TxRDY/TxEMT stay set */
}

static uint8_t duart_read8(void *o, uint32_t off)
{
    (void)o;
    struct channel *c = &d.ch[off >= 8 ? 1 : 0];
    uint8_t v = 0xff;

    switch (off & 15) {
    case 0x0: case 0x8:
        v = c->mr_ptr ? c->mr2 : c->mr1;
        c->mr_ptr = 1;
        break;
    case 0x1: case 0x9: v = c->sr; break;
    case 0x3: case 0xb: v = rx_pop(c); break;
    case 0x4: v = d.ipcr; d.ipcr &= 0x0f; break;
    case 0x5: v = isr_value(); break;
    case 0x6: v = (uint8_t)(d.ctr >> 8); break;
    case 0x7: v = (uint8_t)d.ctr; break;
    case 0xd: v = 0xff; break;                      /* input port: nothing driven */
    case 0xe:
        d.ctr_running = true;
        d.ctr = d.ctr_preset;
        break;
    case 0xf:
        d.ctr_ready = false;
        if (!(d.acr & 0x40))                        /* counter mode stops; timer keeps going */
            d.ctr_running = false;
        break;
    default: break;
    }
    update_irq();
    return v;
}

static void duart_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    struct channel *c = &d.ch[off >= 8 ? 1 : 0];

    switch (off & 15) {
    case 0x0: case 0x8:
        if (c->mr_ptr) c->mr2 = v; else c->mr1 = v;
        c->mr_ptr = 1;
        break;
    case 0x1: case 0x9: c->csr = v; break;
    case 0x2: case 0xa: command(c, v); break;
    case 0x3: transmit(0, v); break;
    case 0xb: transmit(1, v); break;
    case 0x4: d.acr = v; break;
    case 0x5: d.imr = v; break;
    case 0x6: d.ctr_preset = (uint16_t)((d.ctr_preset & 0x00ff) | v << 8); break;
    case 0x7: d.ctr_preset = (uint16_t)((d.ctr_preset & 0xff00) | v); break;
    case 0xd: d.opcr = v; break;
    case 0xe: d.opr |= v; break;
    case 0xf: d.opr &= (uint8_t)~v; break;
    default: break;
    }
    update_irq();
}

static void counter_advance(uint64_t cycles)
{
    if (!d.ctr_running || !d.cpu_hz)
        return;
    /* clock source from ACR[6:4]: only the crystal options are modelled */
    uint32_t div = (d.acr & 0x10) ? 1 : 16;
    d.ctr_acc += cycles * XTAL_HZ;
    uint64_t per_count = (uint64_t)d.cpu_hz * div;
    uint64_t counts = d.ctr_acc / per_count;
    d.ctr_acc -= counts * per_count;

    while (counts) {
        uint64_t step = counts < d.ctr ? counts : d.ctr;
        if (step == 0)
            step = 1;
        d.ctr = (uint16_t)(d.ctr - step);
        counts -= step;
        if (d.ctr == 0) {
            d.ctr_ready = true;
            if (d.acr & 0x40) {                   /* timer mode: reload */
                d.ctr = d.ctr_preset;
                if (!d.ctr)
                    break;
            } else {
                d.ctr_running = false;
                break;
            }
        }
    }
}

void duart_advance(uint64_t cycles)
{
    struct channel *a = &d.ch[0];
    int ch;

    counter_advance(cycles);
    /* feed the console FIFO without overrunning it; input waits in the host
     * buffer while the receiver is disabled */
    while (a->rx_en && a->fifo_n < 3 && (ch = console_getc()) >= 0)
        rx_push(a, (uint8_t)ch);
    update_irq();
}

bool duart_timed_event(void)
{
    return d.ctr_running && (d.imr & ISR_CTR);
}

void duart_send_break(void)
{
    struct channel *a = &d.ch[0];
    a->break_change = true;
    if (a->rx_en) {
        rx_push(a, 0);
        a->sr |= SR_RB;
    }
    update_irq();
}

void duart_reset(void)
{
    uint32_t hz = d.cpu_hz;
    memset(&d, 0, sizeof d);
    d.cpu_hz = hz;
    update_irq();
}

static const io_region region = {
    .name = "duart", .base = 0x02120100, .size = 0x10,
    .read8 = duart_read8, .write8 = duart_write8,
};

void duart_init(uint32_t cpu_hz)
{
    d.cpu_hz = cpu_hz;
    duart_reset();
}

const io_region *duart_region(void) { return &region; }

void duart_state(state *s)
{
    state_field(s, "duart", &d, sizeof d);
}

void duart_info(FILE *fp)
{
    for (int i = 0; i < 2; i++) {
        struct channel *c = &d.ch[i];
        fprintf(fp, "duart %c: SR=%02x MR1=%02x MR2=%02x CSR=%02x rx%s tx%s fifo=%d\n", 'A' + i,
                c->sr, c->mr1, c->mr2, c->csr, c->rx_en ? "+" : "-", c->tx_en ? "+" : "-",
                c->fifo_n);
    }
    fprintf(fp, "duart: ISR=%02x IMR=%02x ACR=%02x counter=%u/%u%s\n", isr_value(), d.imr, d.acr,
            d.ctr, d.ctr_preset, d.ctr_running ? " running" : "");
}
