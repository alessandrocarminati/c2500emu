/*
 * MC68302 with a TP3420 ISDN S/T transceiver ("SID"), as BRI0 of the
 * 2503/2504. Only what the IOS driver uses is modelled: init, the
 * interrupt, the SID write/read path, the register layout and the
 * transceiver commands.
 *
 *   SCC1 = B1, SCC2 = B2, SCC3 = D channel; HDLC frames, no CRC on the wire.
 *   Timers 1 and 2 drive activation (2 ms, then the 8 s T3 supervision).
 *   The SID is reached over the SCP: one command byte out, one status byte
 *   back, selected by PA12 low. Its interrupt is PB11.
 *
 * Line activation: power up, wait 2 ms, activation request (03) -> status
 * 0C "activation indication" and a PB11 interrupt, if a line is connected.
 *
 * Host side: one HDLC frame per UDP datagram after a channel byte, 1 = B1,
 * 2 = B2, 3 = D.
 */
#include <string.h>
#include "mc68302.h"
#include "../intc.h"
#include "../state.h"

#define SCC_COUNT 3
#define MAX_FRAME 2100
#define CLOCK_HZ  15384500.0      /* TIMER_2MS = 30769 undivided ticks */
#define CPU_CLOCK 20000000.0

#define R_SCP_BD  0x67a
#define R_IPR     0x814
#define R_IMR     0x816
#define R_ISR     0x818
#define R_PADAT   0x822
#define R_TMR(t)  (0x840u + 0x10u * (unsigned)(t))
#define R_TER(t)  (0x849u + 0x10u * (unsigned)(t))
#define R_CR      0x860
#define R_SCM(c)  (0x884u + 0x10u * (unsigned)(c))
#define R_SCCE(c) (0x888u + 0x10u * (unsigned)(c))
#define R_SCCM(c) (0x88au + 0x10u * (unsigned)(c))
#define R_SPMODE  0x8b0
#define RX_BD(c)  (0x400u + 0x100u * (unsigned)(c))
#define TX_BD(c)  (0x440u + 0x100u * (unsigned)(c))

enum { IPR_PB11 = 0x8000, IPR_T1 = 0x0200, IPR_T2 = 0x0040 };
enum { SCM_ENR = 0x0008, SCM_ENT = 0x0004 };
enum { SCCE_RXF = 0x08, SCCE_TXB = 0x02 };
enum { BD_READY = 0x8000, BD_WRAP = 0x2000, BD_INT = 0x1000, BD_LAST_FIRST = 0x0c00 };
enum { SID_PDN = 0x00, SID_DR = 0x01, SID_AR = 0x03, SID_ENST = 0x92,
       SID_DISST = 0x93, SID_NOP = 0xff,
       SID_IND_AI = 0x0c, SID_STATE_F3 = 0xa0, SID_STATE_F7 = 0xe0 };

static struct {
    uint8_t  mem[0x1000];         /* dual-port RAM and registers */
    uint16_t bar[4];
    uint8_t  rx_bd[SCC_COUNT], tx_bd[SCC_COUNT];
    uint8_t  sid_status, active, pb11;
    double   ticks[2];
    uint32_t tx[SCC_COUNT], rx[SCC_COUNT], dropped[SCC_COUNT];
} m;
static netdev *net;

static uint16_t get(unsigned a) { return (uint16_t)(m.mem[a] << 8 | m.mem[a + 1]); }
static void put(unsigned a, uint16_t v)
{
    m.mem[a] = (uint8_t)(v >> 8);
    m.mem[a + 1] = (uint8_t)v;
}
static uint32_t get_addr(unsigned a)
{
    return ((uint32_t)get(a) << 16 | get(a + 2)) & 0xffffff;
}

/* Pending bits follow their event registers, so clearing the event clears
 * them; only the PB11 edge is latched. */
static uint16_t pending(void)
{
    static const uint16_t scc[SCC_COUNT] = { 0x2000, 0x0400, 0x0100 };
    uint16_t v = m.pb11 ? IPR_PB11 : 0;
    for (int c = 0; c < SCC_COUNT; c++)
        if (m.mem[R_SCCE(c)] & m.mem[R_SCCM(c)])
            v |= scc[c];
    if ((m.mem[R_TER(0)] & 2) && (get(R_TMR(0)) & 0x10))
        v |= IPR_T1;
    if ((m.mem[R_TER(1)] & 2) && (get(R_TMR(1)) & 0x10))
        v |= IPR_T2;
    return v;
}

static bool irq(void) { return (pending() & get(R_IMR)) != 0; }
static void update_irq(void) { intc_set_line(IRQ_LEVEL_LANCE, IRQ_SRC_BRI, irq()); }

/* BRI is bit 3 of the interrupt status (the 2501's
 * serial controller is bit 2). */
unsigned mc68302_irq_status(void) { return irq() ? 0x0008u : 0; }

static uint8_t sid_exchange(uint8_t cmd)
{
    uint8_t status = m.sid_status;

    LOGD("bri", "SID command %02x, status %02x", cmd, status);
    switch (cmd) {
    case SID_NOP:
        m.sid_status = 0;
        break;
    case SID_AR:
        if (net_connected(net) && !m.active) {
            m.active = 1;
            m.sid_status = SID_IND_AI;
            m.pb11 = 1;
        }
        break;
    case SID_PDN: case SID_DR:
        m.active = 0;
        m.sid_status = 0;
        break;
    case SID_DISST:                          /* answer to ENST: line state */
        return m.active ? SID_STATE_F7 : SID_STATE_F3;
    default:                                 /* ENST, modes, loopbacks */
        break;
    }
    return status;
}

/* Side effects after a register write */
static void written(unsigned a)
{
    if (a == R_SPMODE && (get(R_SPMODE) & 0x8100) == 0x8100) {   /* start, enable */
        uint8_t cmd = m.mem[R_SCP_BD + 1];
        put(R_SCP_BD, (get(R_PADAT) & 0x1000) ? 0 : sid_exchange(cmd));
        put(R_SPMODE, get(R_SPMODE) & 0x7fff);
    } else if (a == R_TMR(0)) {
        m.ticks[0] = 0;
    } else if (a == R_TMR(1)) {
        m.ticks[1] = 0;
    } else if (a == R_CR) {                  /* commands complete at once */
        m.mem[R_CR] &= 0xfe;
    }
}

static uint16_t mc68302_read16(void *o, uint32_t off)
{
    (void)o;
    return off == R_IPR ? pending() : get(off & 0xffe);
}

static uint8_t mc68302_read8(void *o, uint32_t off)
{
    uint16_t w = mc68302_read16(o, off & ~1u);
    return (off & 1) ? (uint8_t)w : (uint8_t)(w >> 8);
}

static void mc68302_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    unsigned a = off & 0xffe;
    if (a == R_IPR) {                        /* write 1 to clear */
        if (v & IPR_PB11)
            m.pb11 = 0;
    } else if (a != R_ISR) {
        put(a, v);
        written(a);
    }
    update_irq();
}

static void mc68302_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    unsigned a = off & 0xfff;
    bool event = a == R_TER(0) || a == R_TER(1);
    for (int c = 0; c < SCC_COUNT; c++)
        event |= a == R_SCCE(c);
    if (event) {
        m.mem[a] &= (uint8_t)~v;             /* write 1 to clear */
    } else {
        m.mem[a] = v;
        written(a & ~1u);
    }
    update_irq();
}

static void receive(int c, const uint8_t *f, size_t len)
{
    unsigned bd = RX_BD(c) + 8u * m.rx_bd[c];
    uint16_t st = get(bd);

    if (!m.active || !(get(R_SCM(c)) & SCM_ENR) || !(st & BD_READY)) {
        m.dropped[c]++;
        return;
    }
    uint32_t buf = get_addr(bd + 4);
    for (size_t i = 0; i < len; i++)
        bus_dma_write8(buf + (uint32_t)i, f[i]);
    put(bd + 2, (uint16_t)(len + 2));        /* the driver subtracts the CRC */
    put(bd, (uint16_t)((st & 0x7000) | BD_LAST_FIRST));
    m.rx_bd[c] = (st & BD_WRAP) ? 0 : (uint8_t)((m.rx_bd[c] + 1) & 7);
    m.rx[c]++;
    m.mem[R_SCCE(c)] |= SCCE_RXF;
    update_irq();
}

void mc68302_poll_rx(void)
{
    uint8_t f[MAX_FRAME];
    ssize_t len;
    if (!net)
        return;
    for (int k = 0; k < 8 && (len = net_recv(net, f, sizeof f)) > 0; k++)
        if (len > 1 && f[0] >= 1 && f[0] <= SCC_COUNT)
            receive(f[0] - 1, f + 1, (size_t)len - 1);
}

static void transmit(int c)
{
    for (int k = 0; k < 8; k++) {
        unsigned bd = TX_BD(c) + 8u * m.tx_bd[c];
        uint16_t st = get(bd);
        uint8_t f[MAX_FRAME];
        if (!m.active || !(get(R_SCM(c)) & SCM_ENT) || !(st & BD_READY))
            return;
        size_t len = get(bd + 2);
        uint32_t buf = get_addr(bd + 4);
        if (len > sizeof f - 1)
            len = sizeof f - 1;
        f[0] = (uint8_t)(c + 1);
        for (size_t i = 0; i < len; i++)
            f[i + 1] = bus_dma_read8(buf + (uint32_t)i);
        net_send(net, f, len + 1);
        put(bd, st & 0x7fff);
        m.tx_bd[c] = (st & BD_WRAP) ? 0 : (uint8_t)((m.tx_bd[c] + 1) & 7);
        m.tx[c]++;
        if (st & BD_INT)
            m.mem[R_SCCE(c)] |= SCCE_TXB;
        update_irq();
    }
}

void mc68302_advance(uint64_t cpu_cycles)
{
    for (int t = 0; t < 2; t++) {
        uint16_t mode = get(R_TMR(t));
        if (!(mode & 1))
            continue;
        double div = ((mode >> 8) + 1) * ((mode & 6) == 4 ? 16.0 : 1.0);
        m.ticks[t] += (double)cpu_cycles * (CLOCK_HZ / CPU_CLOCK) / div;
        if (m.ticks[t] >= get(R_TMR(t) + 2)) {
            m.ticks[t] = 0;
            m.mem[R_TER(t)] |= 2;
            update_irq();
        }
    }
    for (int c = 0; c < SCC_COUNT; c++)
        transmit(c);
}

void mc68302_reset(void)
{
    memset(m.mem, 0, sizeof m.mem);
    memset(m.rx_bd, 0, sizeof m.rx_bd);
    memset(m.tx_bd, 0, sizeof m.tx_bd);
    m.sid_status = m.active = m.pb11 = 0;
    m.ticks[0] = m.ticks[1] = 0;
    update_irq();
}

void mc68302_init(void) { memset(&m, 0, sizeof m); mc68302_reset(); }
void mc68302_attach(netdev *n) { net = n; }

static uint16_t bar_read16(void *o, uint32_t off) { (void)o; return m.bar[(off >> 1) & 3]; }
static void bar_write16(void *o, uint32_t off, uint16_t v) { (void)o; m.bar[(off >> 1) & 3] = v; }

static const io_region region = {
    .name = "mc68302", .base = 0x02101000, .size = 0x1000,
    .read8 = mc68302_read8, .write8 = mc68302_write8,
    .read16 = mc68302_read16, .write16 = mc68302_write16,
};
static const io_region bar_region = {
    .name = "mc68302-bar", .base = 0x021000f0, .size = 8,
    .read16 = bar_read16, .write16 = bar_write16,
};
const io_region *mc68302_region(void) { return &region; }
const io_region *mc68302_bar_region(void) { return &bar_region; }

void mc68302_state(state *s) { state_field(s, "mc68302", &m, sizeof m); }

void mc68302_info(FILE *fp)
{
    fprintf(fp, "bri: line %s", m.active ? "active" : "down");
    for (int c = 0; c < SCC_COUNT; c++)
        fprintf(fp, ", %s %u tx %u rx %u dropped", c == 2 ? "D" : c ? "B2" : "B1",
                m.tx[c], m.rx[c], m.dropped[c]);
    fprintf(fp, "\n");
}
