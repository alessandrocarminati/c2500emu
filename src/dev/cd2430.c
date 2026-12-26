/*
 * Cirrus CD2430 quad UARTs of the Cisco 2511: 4 chips at 0x02100000 + 0x100*n,
 * 4 channels each, and the LSS register that says they are fitted.
 *
 * Only what the async driver uses, always DMA:
 *  - The guest arms receive buffers A and B. The chip fills them in turn and
 *    raises a receive exception when one is full (RISR_EOB) or when no
 *    character came for RTPR ticks (RISR_TO). REOIR_TERM ends the buffer after
 *    a timeout; without it the chip goes on filling, and the driver writes GT1
 *    to be asked again. Reception stands still while an exception is pending:
 *    the driver computes the length from RCBADR.
 *  - The guest arms transmit buffer A or B (DMABSTS_NTBUF says which); the end
 *    of a buffer raises TISR_EOB. IER_TXMPTY interrupts an idle transmitter
 *    and is how the driver starts output.
 *  - Modem changes interrupt with IER_MDM.
 *  - Interrupts are vectored: LIVR with the type in bits 1:0. RPILR, TPILR and
 *    MPILR hold the level (receive 2, transmit 1, modem 3). Taking one selects
 *    its channel, whatever CAR says, until the write to REOIR/TEOIR/MEOIR.
 *
 * Not modelled: PPP and sync modes, parity and framing errors, sending or
 * receiving a break, XON/XOFF obeyed by the chip itself.
 *
 * DTR and RTS are swapped on the board: MSVR_RTS is the connector's DTR.
 */
#include <string.h>
#include "cd2430.h"
#include "common.h"
#include "intc.h"
#include "machine.h"
#include "state.h"
#include "host/lines.h"

#define CHIPS    4
#define CHANS    4
#define CLOCK_HZ 20000000u               /* LSS_CLK20; the CPU runs at the same rate */
#define LSS_VALUE 0x001c                 /* 16 lines (LSS_DAUGHTER clear), CD2430, 20 MHz */
/* Below 0x1f: later IOS may use the chip's PPP mode from that version on
 * (cd2430_async_allow_pppmode). */
#define GFRCR    0x12

enum {                                   /* register offsets */
    R_LIVR = 0x09, R_IER = 0x11, R_STCR = 0x12, R_CCR = 0x13, R_COR5 = 0x14, R_COR4 = 0x15,
    R_COR2 = 0x17, R_DMABSTS = 0x19, R_CSR = 0x1a, R_CMR = 0x1b, R_SCHR1 = 0x1f,
    R_RTPR = 0x24, R_LICR = 0x26, R_GT1 = 0x2a,
    R_TCBADR = 0x38, R_RCBADR = 0x3c, R_ARBADR = 0x40, R_ARBCNT = 0x4a, R_ARBSTS = 0x4f,
    R_ATBADR = 0x50, R_ATBCNT = 0x5a, R_ATBSTS = 0x5f,
    R_GFRCR = 0x81, R_REOIR = 0x84, R_TEOIR = 0x85, R_MEOIR = 0x86, R_RISR = 0x88,
    R_TISR = 0x8a, R_MISR = 0x8b, R_TCOR = 0xc0, R_TBPR = 0xc3, R_RCOR = 0xc8, R_RBPR = 0xcb,
    R_TPR = 0xda, R_MSVR_RTS = 0xde, R_MSVR_DTR = 0xdf, R_TPILR = 0xe0, R_RPILR = 0xe1,
    R_STK = 0xe2, R_MPILR = 0xe3, R_CAR = 0xee,
};
/* Buffer B: address +4, count -2, status -1 */
#define ADDR(r, b)  ((r) + 4 * (b))
#define COUNT(r, b) ((r) - 2 * (b))
#define STS(r, b)   ((r) - (b))

enum { IER_MDM = 0x80, IER_RET = 0x20, IER_TXMPTY = 0x02, IER_TXD = 0x01 };
enum { OWN = 0x01, STS_EOB = 0x20, STS_EOF = 0x40 };
enum { RISR_TO = 0x0080, RISR_BUFB = 0x0800, RISR_EOB = 0x2000 };
enum { TISR_EOF = 0x40, TISR_EOB = 0x20, TISR_BUFB = 0x08, TISR_MPTY = 0x02 };
enum { MS_DSR = 0x80, MS_CTS = 0x20, MS_DTR = 0x02, MS_RTS = 0x01 };
enum { CSR_RXEN = 0x80, CSR_RXFLOFF = 0x40, CSR_TXEN = 0x08 };
enum { COR2_ETC = 0x20, REOIR_TERM = 0x80 };
enum { T_MODEM = 1, T_TX = 2, T_RX = 3 };

typedef struct {
    uint8_t  reg[256];
    uint8_t  csr, msvr;
    /* receive: buffer rx_buf is being filled while rx_on */
    uint8_t  rx_on, rx_buf, rx_reported;
    uint16_t rx_size, rx_count, risr;    /* risr != 0: exception pending */
    uint32_t rx_addr;
    uint64_t rx_credit, rx_idle, gt1;    /* CPU cycles; gt1 0 = stopped */
    /* transmit */
    uint8_t  tx_on, tx_buf, tisr, etc;   /* tisr != 0: a buffer is done */
    uint16_t tx_left;
    uint32_t tx_addr;
    uint64_t tx_credit;
    uint8_t  tx_service;                 /* the transmit interrupt is being served */
    uint8_t  misr, misr_service;         /* changes pending; those being served */
    uint32_t rx_total, tx_total;
} channel;

typedef struct {
    channel ch[CHANS];
    uint8_t reg[256];                    /* the global registers */
    uint8_t depth, type[4], chan[4];     /* interrupts in service, innermost last */
    uint8_t next;                        /* round robin */
} chip;

static chip chips[CHIPS];

static uint16_t get16(const uint8_t *r, unsigned a) { return (uint16_t)(r[a] << 8 | r[a + 1]); }
static void put16(uint8_t *r, unsigned a, uint32_t v)
{
    r[a] = (uint8_t)(v >> 8);
    r[a + 1] = (uint8_t)v;
}
/* Addresses are two words, upper word first. */
static uint32_t get_addr(const uint8_t *r, unsigned a)
{
    return (uint32_t)get16(r, a) << 16 | get16(r, a + 2);
}

/* ---- interrupts ---------------------------------------------------------- */

static bool pending(const channel *c, int type)
{
    uint8_t ier = c->reg[R_IER];
    switch (type) {
    case T_RX:    return c->risr && (ier & IER_RET);
    case T_MODEM: return c->misr && (ier & IER_MDM);
    default:
        if (c->tisr)
            return (ier & (IER_TXD | IER_TXMPTY)) != 0;
        return (ier & IER_TXMPTY) && (c->csr & CSR_TXEN) && !c->tx_on;
    }
}

static int level_of(const chip *k, int type)
{
    static const uint8_t pilr[4] = { 0, R_MPILR, R_TPILR, R_RPILR };
    return (k->reg[pilr[type]] >> 1) & 7;
}

static bool in_service(const chip *k, int type)
{
    for (int i = 0; i < k->depth; i++)
        if (k->type[i] == type)
            return true;
    return false;
}

static void update_irq(void)
{
    bool want[8] = { false };
    for (int i = 0; i < CHIPS; i++)
        for (int t = T_MODEM; t <= T_RX; t++)
            for (int c = 0; c < CHANS && !in_service(&chips[i], t); c++)
                if (pending(&chips[i].ch[c], t))
                    want[level_of(&chips[i], t)] = true;
    for (int l = 1; l <= 3; l++)
        intc_set_line(l, IRQ_SRC_CD2430, want[l]);
}

static unsigned acknowledge(int level)
{
    for (int i = 0; i < CHIPS; i++) {
        chip *k = &chips[i];
        for (int t = T_RX; t >= T_MODEM; t--) {
            if (level_of(k, t) != level || in_service(k, t))
                continue;
            for (int j = 0; j < CHANS; j++) {
                int c = (k->next + j) % CHANS;
                if (!pending(&k->ch[c], t))
                    continue;
                k->next = (uint8_t)((c + 1) % CHANS);
                if (t == T_TX) {
                    k->ch[c].tx_service = 1;
                } else if (t == T_MODEM) {
                    k->ch[c].misr_service = k->ch[c].misr;
                    k->ch[c].misr = 0;
                }
                k->type[k->depth] = (uint8_t)t;
                k->chan[k->depth++] = (uint8_t)c;
                update_irq();
                /* receive exceptions are type 0, "good data" 3 is unused */
                return (k->ch[c].reg[R_LIVR] & 0xfcu) | (t == T_RX ? 0u : (unsigned)t);
            }
        }
    }
    return 0;
}
static unsigned ack1(void) { return acknowledge(1); }
static unsigned ack2(void) { return acknowledge(2); }
static unsigned ack3(void) { return acknowledge(3); }

/* The nesting code: innermost interrupt in bits 7 and 0, the next one out in
 * 6 and 1, then 5 and 2. */
static uint8_t stk(const chip *k)
{
    uint8_t v = 0;
    for (int i = 0; i < k->depth && i < 3; i++) {
        int t = k->type[k->depth - 1 - i];
        if (t == T_TX || t == T_RX)
            v |= (uint8_t)(0x80 >> i);
        if (t == T_MODEM || t == T_RX)
            v |= (uint8_t)(1 << i);
    }
    return v;
}

/* The channel the per-channel registers belong to now */
static channel *current(chip *k)
{
    return &k->ch[k->depth ? k->chan[k->depth - 1] : k->reg[R_CAR] & 3];
}

/* ---- commands ------------------------------------------------------------ */

static void clear_rx(channel *c)
{
    c->rx_on = c->rx_buf = c->rx_reported = 0;
    c->risr = c->rx_count = 0;
    c->rx_idle = c->gt1 = 0;
    c->reg[STS(R_ARBSTS, 0)] = c->reg[STS(R_ARBSTS, 1)] = 0;
}

static void clear_tx(channel *c)
{
    c->tx_on = c->tx_buf = c->tisr = c->etc = 0;
    c->reg[STS(R_ATBSTS, 0)] = c->reg[STS(R_ATBSTS, 1)] = 0;
}

static void reset_chip(chip *k)
{
    memset(k, 0, sizeof *k);
    k->reg[R_GFRCR] = GFRCR;
}

static void command(chip *k, channel *c, uint8_t v)
{
    if (v & 0x80) {                      /* CCR_SET1 */
        if (v & 0x10)
            clear_rx(c);
        if (v & 0x08)
            clear_tx(c);
        return;
    }
    if (v & 0x10) {
        reset_chip(k);
        return;
    }
    if (v & 0x40) {
        clear_rx(c);
        clear_tx(c);
        c->csr = 0;
    }
    if (v & 0x08) c->csr |= CSR_TXEN;
    if (v & 0x04) c->csr &= (uint8_t)~CSR_TXEN;
    if (v & 0x02) c->csr |= CSR_RXEN;
    if (v & 0x01) c->csr &= (uint8_t)~CSR_RXEN;
}

static void end_of_interrupt(chip *k, uint32_t off, uint8_t v)
{
    channel *c = current(k);
    int type = off == R_REOIR ? T_RX : off == R_TEOIR ? T_TX : T_MODEM;
    if (!k->depth || k->type[k->depth - 1] != type)
        return;
    k->depth--;
    if (type == T_MODEM) {
        c->misr_service = 0;
    } else if (type == T_TX) {
        c->tisr = c->tx_service = 0;
    } else {
        /* The driver has already re-armed this slot, so its status stays. */
        if (v & REOIR_TERM || c->risr & RISR_EOB) {
            c->rx_on = 0;
            c->rx_buf ^= 1;
        }
        c->risr = 0;
    }
}

/* ---- guest registers ----------------------------------------------------- */

static bool is_global(uint32_t off)
{
    return (off >= 0x80 && off <= 0x8f) || off == R_TPR || (off >= 0xe0 && off <= 0xf7);
}

static uint8_t cd2430_read8(void *o, uint32_t off)
{
    (void)o;
    if (off >= CHIPS * 0x100)
        return 0;
    chip *k = &chips[off >> 8];
    channel *c = current(k);
    off &= 0xff;
    switch (off) {
    case R_CCR: case R_STCR: return 0;   /* commands complete at once */
    case R_CSR:       return c->csr;
    case R_MSVR_RTS: case R_MSVR_DTR: return c->msvr;
    case R_LICR:                         /* bits 3:2 give the channel */
        return (uint8_t)((c->reg[R_LICR] & 0xf3) | (int)(c - k->ch) << 2);
    case R_DMABSTS:                      /* NTBUF, TBUSY, NRBUF, RBUSY */
        return (uint8_t)((c->tx_buf ^ c->tx_on) << 3 | c->tx_on << 2 |
                         (c->rx_buf ^ c->rx_on) << 1 | c->rx_on);
    case R_STK:       return stk(k);
    case R_RISR:      return (uint8_t)(c->risr >> 8);
    case R_RISR + 1:  return (uint8_t)c->risr;
    case R_TISR:      return c->tisr ? c->tisr : c->tx_on ? 0 : TISR_MPTY;
    case R_MISR:      return c->misr_service;
    default:          return is_global(off) ? k->reg[off] : c->reg[off];
    }
}

static void cd2430_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    if (off >= CHIPS * 0x100)
        return;
    chip *k = &chips[off >> 8];
    channel *c = current(k);
    int line = (int)(off >> 8) * CHANS + (int)(c - k->ch);
    off &= 0xff;
    switch (off) {
    case R_CCR:
        command(k, c, v);
        break;
    case R_STCR:                         /* send special character: 1 XON, 2 XOFF */
        if ((v & 0x08) && (v & 7) >= 1 && (v & 7) <= 4) {
            lines_putc(line, c->reg[R_SCHR1 - ((v & 7) - 1)]);
            c->csr = (uint8_t)((c->csr & ~CSR_RXFLOFF) | ((v & 7) == 2 ? CSR_RXFLOFF : 0));
        }
        break;
    case R_REOIR: case R_TEOIR: case R_MEOIR:
        end_of_interrupt(k, off, v);
        break;
    case R_MSVR_RTS:                     /* the connector's DTR */
        if ((c->msvr & MS_RTS) && !(v & MS_RTS))
            lines_hangup(line);
        c->msvr = (uint8_t)((c->msvr & ~MS_RTS) | (v & MS_RTS));
        break;
    case R_MSVR_DTR:
        c->msvr = (uint8_t)((c->msvr & ~MS_DTR) | (v & MS_DTR));
        break;
    case R_CMR:
        if ((v & 7) != 2)
            LOGW("cd2430", "line %d: channel mode %02x is not modelled", line + 1, v);
        c->reg[off] = v;
        break;
    case R_GFRCR: case R_STK: case R_CSR: case R_DMABSTS:
        break;                           /* read only */
    default:
        if (is_global(off))
            k->reg[off] = v;
        else
            c->reg[off] = v;
        if (off == R_GT1 + 1)            /* ticks of 2048 clocks * TPR */
            c->gt1 = (uint64_t)get16(c->reg, R_GT1) * 2048 * k->reg[R_TPR];
        break;
    }
    update_irq();
}

static uint16_t lss_read16(void *o, uint32_t off)
{
    (void)o;
    return off < 2 ? LSS_VALUE : 0;
}
static void lss_write16(void *o, uint32_t off, uint16_t v) { (void)o; (void)off; (void)v; }

/* ---- the lines ------------------------------------------------------------ */

/* CPU cycles for a character of 10 bits */
static uint64_t char_cycles(uint8_t clock_select, uint8_t period)
{
    return 10ull * (8u << (2 * (clock_select & 7))) * (period + 1u);
}

static void receive(const chip *k, channel *c, int line, uint64_t cycles)
{
    uint64_t t = char_cycles(c->reg[R_RCOR], c->reg[R_RBPR]);

    if (c->gt1 && !c->risr) {
        c->gt1 = c->gt1 > cycles ? c->gt1 - cycles : 0;
        if (!c->gt1)
            c->rx_reported = 0;
    }
    c->rx_credit += cycles;
    c->rx_idle += cycles;
    while (!c->risr && (c->csr & CSR_RXEN) && c->rx_credit >= t) {
        int b = c->rx_buf;
        if (!c->rx_on) {
            if (!(c->reg[STS(R_ARBSTS, b)] & OWN))
                break;                   /* no buffer: the host keeps the data */
            c->rx_on = 1;
            c->rx_reported = 0;
            c->rx_count = 0;
            c->rx_addr = get_addr(c->reg, ADDR(R_ARBADR, b));
            c->rx_size = get16(c->reg, COUNT(R_ARBCNT, b));
            put16(c->reg, R_RCBADR, c->rx_addr >> 16);
            put16(c->reg, R_RCBADR + 2, c->rx_addr);
        }
        int ch = lines_getc(line);
        if (ch < 0)
            break;
        c->rx_credit -= t;
        c->rx_idle = 0;
        c->rx_reported = 0;
        c->gt1 = 0;
        c->rx_total++;
        bus_dma_write8(c->rx_addr++, (uint8_t)ch);
        put16(c->reg, R_RCBADR, c->rx_addr >> 16);
        put16(c->reg, R_RCBADR + 2, c->rx_addr);
        if (++c->rx_count >= c->rx_size) {
            c->reg[STS(R_ARBSTS, b)] = STS_EOB;
            put16(c->reg, COUNT(R_ARBCNT, b), c->rx_count);
            c->risr = (uint16_t)(RISR_EOB | (b ? RISR_BUFB : 0));
        }
    }
    if (c->rx_credit > t)
        c->rx_credit = t;                /* an idle line saves up no time */
    if (!c->risr && c->rx_on && c->rx_count && !c->rx_reported &&
        c->rx_idle >= (uint64_t)get16(c->reg, R_RTPR) * 2048 * k->reg[R_TPR]) {
        c->risr = (uint16_t)(RISR_TO | (c->rx_buf ? RISR_BUFB : 0));
        c->rx_reported = 1;
    }
}

/* One transmitted byte. With COR2_ETC a zero starts an embedded command (send
 * break, delay n, stop break): TCP has no break, so these send nothing. */
static void transmit_byte(channel *c, int line, uint8_t v)
{
    if (c->reg[R_COR2] & COR2_ETC) {
        if (c->etc == 0 && v == 0) {
            c->etc = 1;
            return;
        }
        if (c->etc) {
            c->etc = c->etc == 1 && v == 0x82 ? 2 : 0;
            return;
        }
    }
    c->tx_total++;
    lines_putc(line, v);
}

static void transmit(channel *c, int line, uint64_t cycles)
{
    uint64_t t = char_cycles(c->reg[R_TCOR] >> 5, c->reg[R_TBPR]);

    c->tx_credit += cycles;
    /* The driver arms the next buffer before the TEOIR write. Its end must not
     * be reported in the interrupt being served, or that write would lose it. */
    while (!c->tx_service && (c->csr & CSR_TXEN) && !c->tisr) {
        int b = c->tx_buf;
        if (!c->tx_on) {
            if (!(c->reg[STS(R_ATBSTS, b)] & OWN))
                break;
            c->tx_on = 1;
            c->tx_addr = get_addr(c->reg, ADDR(R_ATBADR, b));
            c->tx_left = get16(c->reg, COUNT(R_ATBCNT, b));
        }
        if (c->tx_left) {
            if (c->tx_credit < t)
                break;
            c->tx_credit -= t;
            transmit_byte(c, line, bus_dma_read8(c->tx_addr++));
            c->tx_left--;
            put16(c->reg, R_TCBADR, c->tx_addr >> 16);
            put16(c->reg, R_TCBADR + 2, c->tx_addr);
        }
        if (!c->tx_left) {
            c->reg[STS(R_ATBSTS, b)] = STS_EOB | STS_EOF;
            c->tx_on = 0;
            c->tx_buf ^= 1;
            c->tisr = (uint8_t)(TISR_EOF | TISR_EOB | (b ? TISR_BUFB : 0));
        }
    }
    if (c->tx_credit > t)
        c->tx_credit = t;
}

void cd2430_advance(uint64_t cpu_cycles)
{
    for (int l = 0; l < CHIPS * CHANS; l++) {
        chip *k = &chips[l / CHANS];
        channel *c = &k->ch[l % CHANS];
        if (!(c->csr & (CSR_RXEN | CSR_TXEN)))
            continue;
        receive(k, c, l, cpu_cycles);
        transmit(c, l, cpu_cycles);
    }
    update_irq();
}

/* A client raises DSR (IOS calls it the ring or carrier signal) and CTS. */
void cd2430_poll(void)
{
    lines_poll();
    for (int l = 0; l < CHIPS * CHANS; l++) {
        channel *c = &chips[l / CHANS].ch[l % CHANS];
        uint8_t now = lines_connected(l) ? MS_DSR | MS_CTS : 0;
        uint8_t was = c->msvr & (MS_DSR | MS_CTS);
        /* COR4 enables 1->0, COR5 0->1 detection, in the MISR's bit places */
        c->misr |= (uint8_t)((was & ~now & c->reg[R_COR4]) | (now & ~was & c->reg[R_COR5]));
        c->msvr = (uint8_t)((c->msvr & ~(MS_DSR | MS_CTS)) | now);
    }
    update_irq();
}

/* ---- set-up ---------------------------------------------------------------- */

void cd2430_reset(void)
{
    for (int i = 0; i < CHIPS; i++)
        reset_chip(&chips[i]);
    update_irq();
}

void cd2430_init(void)
{
    cd2430_reset();
    intc_set_vector_provider(1, ack1);
    intc_set_vector_provider(2, ack2);
    intc_set_vector_provider(3, ack3);
}

static const io_region region = {
    .name = "cd2430", .base = 0x02100000, .size = CHIPS * 0x100,
    .read8 = cd2430_read8, .write8 = cd2430_write8,
};
static const io_region lss = {
    .name = "lss", .base = 0x02134000, .size = 0x100,
    .read16 = lss_read16, .write16 = lss_write16,
};
const io_region *cd2430_region(void) { return &region; }
const io_region *cd2430_lss_region(void) { return &lss; }

void cd2430_state(state *s) { state_field(s, "cd2430", chips, sizeof chips); }

void cd2430_info(FILE *fp)
{
    for (int l = 0; l < CHIPS * CHANS; l++) {
        const channel *c = &chips[l / CHANS].ch[l % CHANS];
        uint64_t t = char_cycles(c->reg[R_RCOR], c->reg[R_RBPR]);
        fprintf(fp, "line %2d: %s, %u baud, rx %u tx %u%s\n", l + 1,
                lines_connected(l) ? "connected" : "no client",
                (unsigned)(CLOCK_HZ * 10ull / t), c->rx_total, c->tx_total,
                c->msvr & MS_RTS ? ", DTR" : "");
    }
}
