/*
 * Hitachi HD64570 SCA on the Cisco 2500 ("network C", serial ports).
 *
 *  Bus: the SCA's registers are bytes; IOS accesses them as 16-bit pairs
 *  (e.g. "isr1_isr0" with ISR1 in the high byte) and as bytes at odd
 *  addresses (ISR0 at base+17). So CPU byte address A is chip register A^1, and a word
 *  read at even A is chip[A+1] << 8 | chip[A].
 *
 *  DMA (chained-block mode, DMR = NF|TMOD): descriptors in I/O memory at
 *  CPB<<16 | CDA:
 *    +0 chain_ptr (16)  +2 buf_ptr (32, low 24 bits used)
 *    +6 data_len (16)   +8 status (16, value in the low byte: EOM 0x80)
 *  The chip works from CDA up to (not including) EDA, then stops with EOT.
 *  Every completed frame sets DSR.EOM. IOS acknowledges by writing
 *  DSR = EOM|EOT|DWE (write 1 to clear, DWE protects DE).
 *
 *  Interrupts: ISR1 bit 2n = DMIA of DMA channel n (BOF/COF), bit 2n+1 =
 *  DMIB (EOM/EOT), gated by DIR. Channels: 0 = serial 0 rx, 1 = serial 0
 *  tx, 2 = serial 1 rx, 3 = serial 1 tx. The chip output is level 4,
 *  reported as bit 0x0004 of system control reg3.
 *
 *  Serial device registers: cable id in bits
 *  10:9 plus the SCA's ST3 CTS pin as id bit 2 (Cancun), DTE 0x0100, DCD
 *  0x0001, DSR 0x0004, CTS 0x0010 inputs, DTR 0x0002, RTS 0x0008 outputs,
 *  INT_ENB 0x0040, INT_CLR 0x8000 = modem-change interrupt pending
 *  (level 3, reg3 bit 0x0400).
 *
 * Emulated line: a connected backend is a V.35 DTE cable with DCD, DSR
 * and CTS up; no backend is "no cable". Frames are whole HDLC frames
 * (address, control, data; no flags, no FCS), one per backend datagram.
 * Not modelled: the MSCI FIFOs and character-level status, timers (only
 * used for half duplex), bisync, DCE clocking.
 */
#include <string.h>
#include "hd64570.h"
#include "../intc.h"
#include "../state.h"
#include "cookie.h"

#define NCHAN 2

/* chip register offsets (chip addresses) */
#define R_DMER   0x09
#define R_ISR0   0x10
#define R_ISR1   0x11
#define R_ISR2   0x12
#define R_IER0   0x14
#define R_IER1   0x15
#define R_IER2   0x16
#define MSCI(c)  (0x20u + 0x20u * (unsigned)(c))
#define M_ST0    0x02
#define M_ST1    0x03
#define M_ST2    0x04
#define M_ST3    0x05
#define M_CMD    0x0c
#define M_MD2    0x10
#define DMAC(n)  (0x80u + 0x20u * (unsigned)(n))
#define D_CPB    0x06
#define D_CDA    0x08
#define D_EDA    0x0a
#define D_BFL    0x0c
#define D_DSR    0x10
#define D_DMR    0x11
#define D_DIR    0x14
#define D_DCR    0x15

#define DSR_DWE  0x01
#define DSR_DE   0x02
#define DSR_COF  0x10
#define DSR_BOF  0x20
#define DSR_EOM  0x40
#define DSR_EOT  0x80
#define DIR_COFE 0x10
#define DIR_BOFE 0x20
#define DIR_EOME 0x40
#define DIR_EOTE 0x80
#define DCR_ABORT 0x01
#define DMER_DME 0x80

#define BD_EOM   0x80

/* serial device register */
#define DEV_INT_CLR 0x8000
#define DEV_CABLE   0x0600    /* bits 10:9 */
#define DEV_DTE     0x0100
#define DEV_TXC_INV 0x0080
#define DEV_INT_ENB 0x0040
#define DEV_LTST    0x0020
#define DEV_CTS     0x0010
#define DEV_RTS     0x0008
#define DEV_DSR     0x0004
#define DEV_DTR     0x0002
#define DEV_DCD     0x0001
#define DEV_OUTPUTS (DEV_TXC_INV | DEV_INT_ENB | DEV_LTST | DEV_RTS | DEV_DTR)

#define MAX_FRAME 4500

static struct {
    uint8_t  reg[256];               /* chip register file */
    bool     tx_en[NCHAN], rx_en[NCHAN];
    uint16_t dev_out[NCHAN];         /* CPU-written device register bits */
    bool     modem_pending[NCHAN];
    uint32_t tx_frames[NCHAN], rx_frames[NCHAN], rx_dropped[NCHAN];
} s;

static netdev *nets[NCHAN];

/* ---- helpers ------------------------------------------------------------- */

static uint16_t reg16(unsigned a) { return (uint16_t)(s.reg[a] | s.reg[a + 1] << 8); }
static void set_reg16(unsigned a, uint16_t v)
{
    s.reg[a] = (uint8_t)v;
    s.reg[a + 1] = (uint8_t)(v >> 8);
}

static bool connected(int c) { return net_connected(nets[c]); }

static uint8_t isr1(void)
{
    uint8_t v = 0;
    for (int n = 0; n < 4; n++) {
        uint8_t dsr = s.reg[DMAC(n) + D_DSR], dir = s.reg[DMAC(n) + D_DIR];
        if (((dsr & DSR_BOF) && (dir & DIR_BOFE)) || ((dsr & DSR_COF) && (dir & DIR_COFE)))
            v |= (uint8_t)(1u << (2 * n));
        if (((dsr & DSR_EOM) && (dir & DIR_EOME)) || ((dsr & DSR_EOT) && (dir & DIR_EOTE)))
            v |= (uint8_t)(2u << (2 * n));
    }
    return v;
}

static void update_irq(void)
{
    bool chip = (isr1() & s.reg[R_IER1]) != 0;
    bool modem = false;
    for (int c = 0; c < NCHAN; c++)
        if (s.modem_pending[c] && (s.dev_out[c] & DEV_INT_ENB))
            modem = true;
    intc_set_line(IRQ_LEVEL_LANCE, IRQ_SRC_SERIAL, chip);
    intc_set_line(IRQ_LEVEL_SERIAL_MODEM, IRQ_SRC_MODEM, modem);
}

unsigned hd64570_irq_status(void)
{
    unsigned v = 0;
    if (isr1() & s.reg[R_IER1])
        v |= 0x0004;
    for (int c = 0; c < NCHAN; c++)
        if (s.modem_pending[c] && (s.dev_out[c] & DEV_INT_ENB))
            v |= 0x0400;
    return v;
}

static uint32_t bd_addr(int n, uint16_t cda)
{
    return (uint32_t)s.reg[DMAC(n) + D_CPB] << 16 | cda;
}

static bool dma_running(int n)
{
    return (s.reg[R_DMER] & DMER_DME) && (s.reg[DMAC(n) + D_DSR] & DSR_DE);
}

/* ---- receive ------------------------------------------------------------- */

static void receive(int c, const uint8_t *f, size_t len)
{
    int n = 2 * c;                        /* rx DMA channel */
    unsigned base = DMAC(n);

    if (!s.rx_en[c] || !dma_running(n)) {
        s.rx_dropped[c]++;
        return;
    }
    uint16_t cda = reg16(base + D_CDA), eda = reg16(base + D_EDA);
    uint16_t bfl = reg16(base + D_BFL);
    if (!bfl)
        bfl = 0xffff;
    size_t done = 0;
    while (done < len) {
        if (cda == eda) {                 /* ran out of buffers */
            s.reg[base + D_DSR] = (uint8_t)((s.reg[base + D_DSR] | DSR_BOF) & ~DSR_DE);
            s.rx_dropped[c]++;
            set_reg16(base + D_CDA, cda);
            update_irq();
            return;
        }
        uint32_t d = bd_addr(n, cda);
        uint32_t buf = ((uint32_t)bus_dma_read16(d + 2) << 16 | bus_dma_read16(d + 4)) & 0xffffff;
        size_t chunk = len - done < bfl ? len - done : bfl;
        for (size_t i = 0; i < chunk; i++)
            bus_dma_write8(buf + (uint32_t)i, f[done + i]);
        done += chunk;
        bus_dma_write16(d + 6, (uint16_t)chunk);
        bus_dma_write8(d + 9, done == len ? BD_EOM : 0);
        cda = bus_dma_read16(d);          /* chain pointer */
    }
    set_reg16(base + D_CDA, cda);
    /* reaching EDA only matters for the next frame (BOF, see above);
     * hd64570_DMIA_int restarts the DMA with DE after an overflow */
    s.reg[base + D_DSR] |= DSR_EOM;
    s.rx_frames[c]++;
    update_irq();
}

void hd64570_poll_rx(void)
{
    uint8_t buf[MAX_FRAME];
    for (int c = 0; c < NCHAN; c++) {
        ssize_t len;
        for (int k = 0; k < 8 && (len = net_recv(nets[c], buf, sizeof buf)) > 0; k++)
            receive(c, buf, (size_t)len);
    }
}

/* ---- transmit ------------------------------------------------------------ */

static void transmit(int c)
{
    int n = 2 * c + 1;                    /* tx DMA channel */
    unsigned base = DMAC(n);
    uint8_t frame[MAX_FRAME];
    size_t len = 0;

    if (!s.tx_en[c] || !dma_running(n))
        return;
    uint16_t cda = reg16(base + D_CDA), eda = reg16(base + D_EDA);
    /* hd64570_tx_start() sets DE on every call, also with nothing queued:
     * that must not end in EOT (and an interrupt), or IOS loops forever */
    if (cda == eda)
        return;
    for (unsigned guard = 0; cda != eda && guard < 256; guard++) {
        uint32_t d = bd_addr(n, cda);
        uint32_t buf = ((uint32_t)bus_dma_read16(d + 2) << 16 | bus_dma_read16(d + 4)) & 0xffffff;
        uint16_t dl = bus_dma_read16(d + 6);
        uint8_t st = bus_dma_read8(d + 9);
        for (uint16_t i = 0; i < dl && len < sizeof frame; i++)
            frame[len++] = bus_dma_read8(buf + i);
        cda = bus_dma_read16(d);
        set_reg16(base + D_CDA, cda);
        if (st & BD_EOM) {
            if ((s.reg[MSCI(c) + M_MD2] & 0x03) == 0x03)
                receive(c, frame, len);   /* local loopback */
            else if (connected(c))
                net_send(nets[c], frame, len);
            s.tx_frames[c]++;
            len = 0;
            s.reg[base + D_DSR] |= DSR_EOM;
        }
    }
    s.reg[base + D_DSR] = (uint8_t)((s.reg[base + D_DSR] | DSR_EOT) & ~DSR_DE);
    update_irq();
}

void hd64570_step(void)
{
    for (int c = 0; c < NCHAN; c++)
        transmit(c);
}

/* ---- registers ------------------------------------------------------------ */

static uint8_t chip_read(unsigned a)
{
    switch (a) {
    case R_ISR0: return 0;               /* MSCI interrupts not modelled */
    case R_ISR1: return isr1();
    case R_ISR2: return 0;
    default: break;
    }
    for (int c = 0; c < NCHAN; c++) {
        unsigned m = MSCI(c);
        if (a == m + M_ST0)
            return s.tx_en[c] ? 0x02 : 0x00;          /* TXRDY */
        if (a == m + M_ST1)
            return 0x40;                              /* TX idle */
        if (a == m + M_ST2)
            return 0;
        if (a == m + M_ST3)                           /* CTS pin = cable id 2 */
            return (uint8_t)((s.rx_en[c] ? 0x01 : 0) | (s.tx_en[c] ? 0x02 : 0) |
                             (connected(c) ? 0x04 : 0) | 0x08);
    }
    return s.reg[a];
}

static void msci_command(int c, uint8_t cmd)
{
    switch (cmd) {
    case 0x01: case 0x03: s.tx_en[c] = false; break;   /* TX reset / disable */
    case 0x02: s.tx_en[c] = true; break;
    case 0x11: case 0x13: s.rx_en[c] = false; break;   /* RX reset / disable */
    case 0x12: s.rx_en[c] = true; break;
    case 0x21: s.tx_en[c] = s.rx_en[c] = false; break; /* channel reset */
    default: break;
    }
}

static void chip_write(unsigned a, uint8_t v)
{
    if (a >= DMAC(0)) {
        unsigned n = (a - DMAC(0)) / 0x20, r = (a - DMAC(0)) % 0x20;
        unsigned base = DMAC(n);
        if (r == D_DSR) {
            uint8_t dsr = s.reg[base + D_DSR];
            dsr &= (uint8_t)~(v & (DSR_EOT | DSR_EOM | DSR_BOF | DSR_COF));
            if (!(v & DSR_DWE))
                dsr = (uint8_t)((dsr & ~DSR_DE) | (v & DSR_DE));
            s.reg[base + D_DSR] = dsr;
            update_irq();
            return;
        }
        if (r == D_DCR) {
            if (v & DCR_ABORT)
                s.reg[base + D_DSR] &= (uint8_t)~DSR_DE;
            return;
        }
        s.reg[a] = v;
        if (r == D_DIR)
            update_irq();
        return;
    }
    for (int c = 0; c < NCHAN; c++) {
        if (a == MSCI(c) + M_CMD) {
            msci_command(c, v);
            return;
        }
    }
    s.reg[a] = v;
    if (a == R_IER0 || a == R_IER1 || a == R_IER2)
        update_irq();
}

static uint8_t hd_read8(void *o, uint32_t off)
{
    (void)o;
    return chip_read((off ^ 1) & 0xff);
}

static void hd_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    chip_write((off ^ 1) & 0xff, v);
}

static uint16_t hd_read16(void *o, uint32_t off)
{
    (void)o;
    off &= 0xfe;
    return (uint16_t)(chip_read(off + 1) << 8 | chip_read(off));
}

static void hd_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    off &= 0xfe;
    chip_write(off + 1, (uint8_t)(v >> 8));   /* e.g. DMR before DSR */
    chip_write(off, (uint8_t)v);
}

/* ---- serial device registers ---------------------------------------------- */

static uint16_t devreg_value(int c)
{
    uint16_t v = s.dev_out[c] & DEV_OUTPUTS;
    if (s.modem_pending[c])
        v |= DEV_INT_CLR;
    if (connected(c))
        v |= DEV_DTE | DEV_DCD | DEV_DSR | DEV_CTS;   /* V.35 DTE: id bits 00 */
    else
        v |= DEV_CABLE;                               /* id 11 + CTS pin: no cable */
    return v;
}

static uint16_t dev_read16(void *o, uint32_t off)
{
    (void)o;
    return off < 4 ? devreg_value((int)(off >> 1)) : 0;
}

static void dev_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    if (off >= 4)
        return;
    int c = (int)(off >> 1);
    bool was_enabled = s.dev_out[c] & DEV_INT_ENB;
    s.dev_out[c] = v & DEV_OUTPUTS;
    if (!(v & DEV_INT_CLR))
        s.modem_pending[c] = false;
    /* Enabling the modem interrupt with the lines already up: report the
     * current state, as a cable plugged in before boot would. */
    if (!was_enabled && (v & DEV_INT_ENB) && connected(c))
        s.modem_pending[c] = true;
    update_irq();
}

static uint8_t dev_read8(void *o, uint32_t off)
{
    uint16_t w = dev_read16(o, off & ~1u);
    return (off & 1) ? (uint8_t)w : (uint8_t)(w >> 8);
}

/* ---- glue ------------------------------------------------------------------ */

static const io_region region = {
    .name = "hd64570", .base = 0x02132000, .size = 0x100,
    .read8 = hd_read8, .write8 = hd_write8,
    .read16 = hd_read16, .write16 = hd_write16,
};

static const io_region devreg = {
    .name = "serialdev", .base = 0x02132100, .size = 4,
    .read8 = dev_read8, .read16 = dev_read16, .write16 = dev_write16,
};

void hd64570_reset(void)
{
    memset(&s, 0, sizeof s);
    update_irq();
}

void hd64570_init(void) { hd64570_reset(); }
void hd64570_attach(int chan, netdev *n) { nets[chan] = n; }

void hd64570_cable_changed(int chan)
{
    /* DCD/DSR/CTS follow the cable: tell IOS with a modem-change interrupt,
     * as unplugging or plugging a real cable would */
    if (s.dev_out[chan] & DEV_INT_ENB)
        s.modem_pending[chan] = true;
    update_irq();
}
const io_region *hd64570_region(void) { return &region; }
const io_region *hd64570_devreg_region(void) { return &devreg; }

void hd64570_state(state *st)
{
    state_field(st, "hd64570", &s, sizeof s);
}

void hd64570_info(FILE *fp)
{
    fprintf(fp, "hd64570: DMER=%02x IER=%02x/%02x ISR1=%02x\n", s.reg[R_DMER], s.reg[R_IER0],
            s.reg[R_IER1], isr1());
    for (int c = 0; c < NCHAN; c++) {
        unsigned rx = DMAC(2 * c), tx = DMAC(2 * c + 1);
        fprintf(fp, "serial%d (%s): rx%s tx%s dev=%04x  rx dma cda %02x%04x eda %04x dsr %02x | "
                "tx dma cda %02x%04x eda %04x dsr %02x | tx %u rx %u dropped %u\n",
                c, net_describe(nets[c]), s.rx_en[c] ? "+" : "-", s.tx_en[c] ? "+" : "-",
                devreg_value(c), s.reg[rx + D_CPB], reg16(rx + D_CDA), reg16(rx + D_EDA),
                s.reg[rx + D_DSR], s.reg[tx + D_CPB], reg16(tx + D_CDA), reg16(tx + D_EDA),
                s.reg[tx + D_DSR], s.tx_frames[c], s.rx_frames[c], s.rx_dropped[c]);
    }
}
