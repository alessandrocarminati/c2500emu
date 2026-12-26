/*
 * AMD Am7990 LANCE, as wired on the Cisco 2500.
 *
 * Registers (16-bit): +0 RDP (data port for the CSR selected by RAP),
 * +2 RAP. CSR1/CSR2 hold the init block address, CSR3 the bus mode
 * (IOS sets BSWP: buffers in 68k byte order).
 *
 * Board wiring (observed in IOS 10.3(9) and 12.1(18)):
 *  - both chips interrupt on level 4; the handler reads system control reg3
 *    (0x02110006) and dispatches on its bits, looping until they read 0.
 *    IOS picks the handler by board type (cookie byte 0), see
 *    lance_irq_bit(). The second LANCE (0x02130040) always answers (the
 *    boot ROM probes it unguarded) but its interrupt is only wired with
 *    --eth1: with the c2511 ROM and this cookie the firmware has no handler
 *    for it (the original stub never interrupted either);
 *  - DMA addresses are 24-bit addresses into I/O memory (bus_dma_*).
 *
 * Modelled: init block, receive and transmit descriptor rings with chained
 * buffers, address filter (physical, broadcast, LADRF multicast hash,
 * promiscuous), FCS appended on receive, internal loopback, CSR0 interrupt
 * bits and write-one-to-clear semantics. Without a backend ("none") a
 * transmit completes with loss of carrier, like an unplugged cable.
 * Not modelled: collisions, retries, timing of the wire.
 */
#include <string.h>
#include "lance.h"
#include "../intc.h"
#include "cookie.h"
#include "../state.h"
#include "../machine.h"

/* CSR0 */
#define C0_INIT 0x0001
#define C0_STRT 0x0002
#define C0_STOP 0x0004
#define C0_TDMD 0x0008
#define C0_TXON 0x0010
#define C0_RXON 0x0020
#define C0_INEA 0x0040
#define C0_INTR 0x0080
#define C0_IDON 0x0100
#define C0_TINT 0x0200
#define C0_RINT 0x0400
#define C0_MERR 0x0800
#define C0_MISS 0x1000
#define C0_CERR 0x2000
#define C0_BABL 0x4000
#define C0_ERR  0x8000
#define C0_W1C  (C0_BABL | C0_CERR | C0_MISS | C0_MERR | C0_RINT | C0_TINT | C0_IDON)
#define C0_IRQ  (C0_BABL | C0_MISS | C0_MERR | C0_RINT | C0_TINT | C0_IDON)

/* MODE */
#define M_DRX  0x0001
#define M_DTX  0x0002
#define M_LOOP 0x0004
#define M_DTCR 0x0008
#define M_PROM 0x8000

/* descriptor word 1 */
#define D_OWN  0x8000
#define D_ERR  0x4000
#define D_STP  0x0200
#define D_ENP  0x0100
#define RD_BUFF 0x0400
/* transmit descriptor word 3 */
#define TD3_LCAR 0x0800

#define MAX_FRAME 1518
#define MIN_FRAME 60

struct lance {
    uint16_t csr0, csr1, csr2, csr3;
    uint16_t rap;
    /* from the init block */
    uint16_t mode;
    uint8_t  mac[6];
    uint16_t ladrf[4];
    uint32_t rdra, tdra;
    unsigned rlen, tlen;     /* ring sizes (entries) */
    unsigned rx_idx, tx_idx;
    /* statistics */
    uint32_t tx_frames, rx_frames, rx_missed, rx_filtered;
};

/* Units 0/1 are the 2500's Ethernet at 0x02130000/0x02130040; units 2-5 are
 * the 4000's EIM LANCE units, placed by lance_set_base() from the EIM card. */
static struct lance units[6];
static netdev *nets[6];
static bool irq_wired[6] = { true, true };   /* 2-5 wired when their card is */

/* ---- helpers ------------------------------------------------------------- */

/* The irq_source values are bit positions in the intc lines[] mask, and
 * LANCE2-5 were appended after the existing sources, so the mapping is
 * not linear: units 0/1 -> LANCE0/1, units 2-5 -> LANCE2-5. */
static enum irq_source lance_irq_src(int unit)
{
    return unit < 2 ? (enum irq_source)(IRQ_SRC_LANCE0 + unit)
                    : (enum irq_source)(IRQ_SRC_LANCE2 + unit - 2);
}

static void update_irq(int unit)
{
    struct lance *l = &units[unit];
    /* Units 0/1 are the 2500's Ethernet on level 4. Units 2-5 are the 4000's
     * EIM LANCEs, which interrupt on level 3 there
     * and take their vector from the card's vector register,
     * not the IPL autovector. */
    int level = unit < 2 ? IRQ_LEVEL_LANCE : IRQ_LEVEL_EIM;
    intc_set_line(level, lance_irq_src(unit),
                  irq_wired[unit] && (l->csr0 & C0_IRQ) && (l->csr0 & C0_INEA));
}

/* True when a unit has a pending enabled interrupt: its level line is up. The
 * 4000 EIM's vector provider uses this to find the interrupting slot. */
bool lance_irq_active(int unit)
{
    const struct lance *l = &units[unit];
    return irq_wired[unit] && (l->csr0 & C0_IRQ) && (l->csr0 & C0_INEA);
}

/* Interface interrupt status bit of a unit: Ethernet0 is the network B
 * interrupt (bit 1) on every Cancun board; Ethernet1 of a 2E2T board is
 * the network C interrupt (bit 4), as the 2E2T level-4 handler dispatches
 * it (mask 0x16, serial on bit 2). */
unsigned lance_irq_bit(int unit)
{
    return unit ? 0x10u : 0x02u;
}

unsigned lance_irq_status(void)
{
    unsigned s = 0;
    for (int i = 0; i < 2; i++)
        if (irq_wired[i] && (units[i].csr0 & C0_INEA) && (units[i].csr0 & C0_IRQ))
            s |= lance_irq_bit(i);
    return s;
}

static uint16_t csr0_read(const struct lance *l)
{
    uint16_t v = l->csr0;
    if (v & (C0_BABL | C0_CERR | C0_MISS | C0_MERR))
        v |= C0_ERR;
    if (v & C0_IRQ)
        v |= C0_INTR;
    return v;
}

/* buffer bytes: BSWP=1 keeps 68k order, BSWP=0 swaps bytes within words */
static inline uint32_t baddr(const struct lance *l, uint32_t a)
{
    return (l->csr3 & 4) ? a : a ^ 1;
}

static uint32_t crc32_le(const uint8_t *p, size_t n)
{
    uint32_t crc = 0xffffffff;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    return crc;
}

static void do_init(int unit)
{
    struct lance *l = &units[unit];
    uint32_t ib = ((uint32_t)(l->csr2 & 0xff) << 16 | l->csr1) & 0xfffffe;
    uint16_t w[12];

    for (int i = 0; i < 12; i++)
        w[i] = bus_dma_read16(ib + 2u * (unsigned)i);
    l->mode = w[0];
    /* PADR: first byte on the wire in bits 7:0 of each word */
    for (int i = 0; i < 3; i++) {
        l->mac[2 * i] = (uint8_t)w[1 + i];
        l->mac[2 * i + 1] = (uint8_t)(w[1 + i] >> 8);
    }
    for (int i = 0; i < 4; i++)
        l->ladrf[i] = w[4 + i];
    l->rdra = ((uint32_t)(w[9] & 0xff) << 16 | w[8]) & 0xfffff8;
    l->rlen = 1u << ((w[9] >> 13) & 7);
    l->tdra = ((uint32_t)(w[11] & 0xff) << 16 | w[10]) & 0xfffff8;
    l->tlen = 1u << ((w[11] >> 13) & 7);
    l->rx_idx = l->tx_idx = 0;
    l->csr0 |= C0_IDON;
    LOGD("lance", "%d: init block %06x mode %04x mac %02x:%02x:%02x:%02x:%02x:%02x rx %u@%06x tx %u@%06x",
         unit, ib, l->mode, l->mac[0], l->mac[1], l->mac[2], l->mac[3], l->mac[4], l->mac[5],
         l->rlen, l->rdra, l->tlen, l->tdra);
}

/* ---- receive ------------------------------------------------------------- */

static bool accept(const struct lance *l, const uint8_t *f)
{
    if (l->mode & M_PROM)
        return true;
    if (!memcmp(f, l->mac, 6))
        return true;
    if (!(f[0] & 1))
        return false;
    if (!memcmp(f, "\xff\xff\xff\xff\xff\xff", 6))
        return true;
    /* multicast: top 6 bits of the CRC of the destination index LADRF */
    unsigned h = crc32_le(f, 6) >> 26;
    return (l->ladrf[h >> 4] >> (h & 15)) & 1;
}

/* Deliver a frame (without FCS unless with_fcs) into the receive ring. */
static void receive(int unit, const uint8_t *frame, size_t len, bool with_fcs)
{
    struct lance *l = &units[unit];
    uint8_t buf[MAX_FRAME + 4];
    unsigned used[128];
    unsigned n_used = 0;

    if (!(l->csr0 & C0_RXON) || len > MAX_FRAME + (with_fcs ? 4 : 0))
        return;
    memcpy(buf, frame, len);
    if (!with_fcs) {
        if (len < MIN_FRAME) {              /* a real wire pads short frames */
            memset(buf + len, 0, MIN_FRAME - len);
            len = MIN_FRAME;
        }
        uint32_t fcs = ~crc32_le(buf, len);
        for (int i = 0; i < 4; i++)
            buf[len++] = (uint8_t)(fcs >> (8 * i));
    }
    if (!(l->mode & M_LOOP) && !accept(l, buf)) {
        l->rx_filtered++;
        return;
    }

    /* fill buffers from the current descriptor on */
    unsigned idx = l->rx_idx;
    size_t done = 0;
    bool lost = false;
    while (done < len) {
        uint32_t d = l->rdra + 8 * idx;
        uint16_t rmd1 = bus_dma_read16(d + 2);
        if (!(rmd1 & D_OWN) || n_used == l->rlen || n_used == 128) {
            lost = true;
            break;
        }
        uint32_t addr = (uint32_t)(rmd1 & 0xff) << 16 | bus_dma_read16(d);
        uint32_t size = (uint16_t)-(int16_t)bus_dma_read16(d + 4) & 0xfff;
        if (!size)
            size = 4096;
        size_t n = len - done < size ? len - done : size;
        for (size_t i = 0; i < n; i++)
            bus_dma_write8(baddr(l, addr + (uint32_t)i), buf[done + i]);
        done += n;
        used[n_used++] = idx;
        idx = (idx + 1) % l->rlen;
    }

    if (!n_used) {                          /* no buffer at all: missed */
        l->csr0 |= C0_MISS;
        l->rx_missed++;
        update_irq(unit);
        return;
    }
    /* hand the descriptors back, the first one last as the chip does */
    for (unsigned k = n_used; k-- > 0;) {
        uint32_t d = l->rdra + 8 * used[k];
        uint16_t flags = (uint16_t)(bus_dma_read16(d + 2) & 0xff);
        if (k == 0)
            flags |= D_STP;
        if (k == n_used - 1) {
            if (lost) {
                flags |= D_ERR | RD_BUFF;
            } else {
                flags |= D_ENP;
                bus_dma_write16(d + 6, (uint16_t)len);   /* MCNT, includes FCS */
            }
        }
        bus_dma_write16(d + 2, flags);
    }
    l->rx_idx = idx;
    if (lost)
        l->rx_missed++;
    else
        l->rx_frames++;
    l->csr0 |= C0_RINT | (lost ? C0_MISS : 0);
    update_irq(unit);
}

void lance_poll_rx(void)
{
    uint8_t buf[2048];
    for (int u = 0; u < 6; u++) {
        ssize_t n;
        /* a few frames per poll; the rest wait in the host queue */
        for (int k = 0; k < 8 && (n = net_recv(nets[u], buf, sizeof buf)) > 0; k++) {
            if (n >= 14)
                receive(u, buf, (size_t)n, false);
        }
    }
}

/* ---- transmit ------------------------------------------------------------ */

static void transmit_ring(int unit)
{
    struct lance *l = &units[unit];
    uint8_t frame[MAX_FRAME + 4];

    for (unsigned guard = 0; guard < l->tlen; guard++) {
        uint32_t d = l->tdra + 8 * l->tx_idx;
        if (!(bus_dma_read16(d + 2) & D_OWN))
            return;

        /* gather STP..ENP */
        size_t len = 0;
        unsigned idx = l->tx_idx, n = 0;
        for (;;) {
            uint32_t dd = l->tdra + 8 * idx;
            uint16_t t1 = bus_dma_read16(dd + 2);
            if (!(t1 & D_OWN))
                return;   /* frame not complete yet: wait */
            uint32_t addr = (uint32_t)(t1 & 0xff) << 16 | bus_dma_read16(dd);
            uint32_t size = (uint16_t)-(int16_t)bus_dma_read16(dd + 4) & 0xfff;
            if (!size)
                size = 4096;
            for (uint32_t i = 0; i < size && len < sizeof frame; i++)
                frame[len++] = bus_dma_read8(baddr(l, addr + i));
            n++;
            idx = (idx + 1) % l->tlen;
            if ((t1 & D_ENP) || n == l->tlen)
                break;
        }

        bool carrier = net_connected(nets[unit]) || (l->mode & M_LOOP);
        if (l->mode & M_LOOP)
            /* internal loopback: with DTCR the data already carries the FCS */
            receive(unit, frame, len, (l->mode & M_DTCR) != 0);
        else if (carrier)
            net_send(nets[unit], frame, len);
        l->tx_frames++;

        /* hand the descriptors back; status goes in the last one */
        for (unsigned i = 0, j = l->tx_idx; i < n; i++, j = (j + 1) % l->tlen) {
            uint32_t dd = l->tdra + 8 * j;
            uint16_t t1 = bus_dma_read16(dd + 2) & (uint16_t)~D_OWN;
            if (i == n - 1) {
                if (!carrier)
                    t1 |= D_ERR;
                bus_dma_write16(dd + 6, carrier ? 0 : TD3_LCAR);
            }
            bus_dma_write16(dd + 2, t1);
        }
        l->tx_idx = idx;
        l->csr0 |= C0_TINT;
        update_irq(unit);
    }
}

void lance_step(void)
{
    for (int u = 0; u < 6; u++)
        if (units[u].csr0 & C0_TXON)
            transmit_ring(u);
}

/* ---- registers ----------------------------------------------------------- */

static void csr0_write(int unit, uint16_t v)
{
    struct lance *l = &units[unit];

    if (v & C0_STOP) {
        l->csr0 = C0_STOP;
        update_irq(unit);
        return;
    }
    l->csr0 &= (uint16_t)~(v & C0_W1C);
    l->csr0 = (uint16_t)((l->csr0 & ~C0_INEA) | (v & C0_INEA));
    /* INIT and STRT only act when not already set (STOP clears them):
     * drivers write CSR0 back to acknowledge interrupts */
    if ((v & C0_INIT) && !(l->csr0 & C0_INIT)) {
        l->csr0 = (uint16_t)((l->csr0 & ~C0_STOP) | C0_INIT);
        do_init(unit);
    }
    if ((v & C0_STRT) && !(l->csr0 & C0_STRT)) {
        l->csr0 = (uint16_t)((l->csr0 & ~(C0_STOP | C0_TXON | C0_RXON)) | C0_STRT);
        if (!(l->mode & M_DTX))
            l->csr0 |= C0_TXON;
        if (!(l->mode & M_DRX))
            l->csr0 |= C0_RXON;
    }
    if ((v & C0_TDMD) && (l->csr0 & C0_TXON))
        transmit_ring(unit);
    update_irq(unit);
}

static uint16_t lance_read16(void *o, uint32_t off)
{
    struct lance *l = o;
    if (off == 2)
        return l->rap;
    if (off != 0)
        return 0;
    switch (l->rap & 3) {
    case 0: return csr0_read(l);
    case 1: return l->csr1;
    case 2: return l->csr2;
    default: return l->csr3;
    }
}

static void lance_write16(void *o, uint32_t off, uint16_t v)
{
    struct lance *l = o;
    int unit = (int)(l - units);

    if (off == 2) {
        l->rap = v & 3;
        return;
    }
    if (off != 0)
        return;
    switch (l->rap & 3) {
    case 0:
        csr0_write(unit, v);
        break;
    case 1:   /* CSR1-3 are only writable while stopped */
        if (l->csr0 & C0_STOP)
            l->csr1 = v & 0xfffe;
        break;
    case 2:
        if (l->csr0 & C0_STOP)
            l->csr2 = v;
        break;
    default:
        if (l->csr0 & C0_STOP)
            l->csr3 = v & 7;
        break;
    }
}

/* Units 2-5 start unregistered (base 0); the EIM card calls lance_set_base()
 * then bus_add_io() for the slots it fits. */
static io_region regions[6] = {
    { .name = "lance0", .base = 0x02130000, .size = 6, .opaque = &units[0],
      .read16 = lance_read16, .write16 = lance_write16 },
    { .name = "lance1", .base = 0x02130040, .size = 6, .opaque = &units[1],
      .read16 = lance_read16, .write16 = lance_write16 },
    { .name = "lance2", .base = 0, .size = 6, .opaque = &units[2],
      .read16 = lance_read16, .write16 = lance_write16 },
    { .name = "lance3", .base = 0, .size = 6, .opaque = &units[3],
      .read16 = lance_read16, .write16 = lance_write16 },
    { .name = "lance4", .base = 0, .size = 6, .opaque = &units[4],
      .read16 = lance_read16, .write16 = lance_write16 },
    { .name = "lance5", .base = 0, .size = 6, .opaque = &units[5],
      .read16 = lance_read16, .write16 = lance_write16 },
};

static void reset_unit(int u)
{
    memset(&units[u], 0, sizeof units[u]);
    units[u].csr0 = C0_STOP;
    units[u].rlen = units[u].tlen = 1;
    update_irq(u);
}

/* System control reg2: per-interface reset lines. The boot
 * ROM pulses 0x000F before starting IOS; IOS pulses Ethernet0's bit before
 * initialising it. */
void lance_reset_lines(uint16_t mask)
{
    /* Cancun: Ethernet0's reset line is the network B interrupt,
     * Ethernet1 of a 2E2T board the network E interrupt */
    if (mask & 0x0002)
        reset_unit(0);
    if (mask & 0x0010)
        reset_unit(1);
}

void lance_reset(void)
{
    for (int u = 0; u < 6; u++)
        reset_unit(u);
}

void lance_reset_unit(int unit)
{
    if (unit >= 0 && unit < 6)
        reset_unit(unit);
}

void lance_init(void) { lance_reset(); }
void lance_attach(int unit, netdev *n) { nets[unit] = n; }
void lance_irq_enable(int unit, bool on) { irq_wired[unit] = on; update_irq(unit); }
void lance_set_base(int unit, uint32_t addr) { regions[unit].base = addr; }
const io_region *lance_region(int unit) { return &regions[unit]; }

void lance_state(state *s)
{
    /* Only the 4000 keeps all six units; the 2500/AGS snapshot stays two units
     * so snapshots saved before this change still load (a size mismatch is fatal). */
    size_t n = machine_platform() == PLATFORM_C4000 ? 6 : 2;
    state_field(s, "lance", units, n * sizeof units[0]);
}

void lance_info(FILE *fp)
{
    for (int i = 0; i < 6; i++) {
        struct lance *l = &units[i];
        fprintf(fp, "lance%d (Ethernet%d, %s): CSR0=%04x mode=%04x mac=%02x%02x.%02x%02x.%02x%02x\n"
                "        rx ring %u@%06x idx %u, tx ring %u@%06x idx %u; tx %u rx %u missed %u filtered %u\n",
                i, i, net_describe(nets[i]), csr0_read(l), l->mode, l->mac[0], l->mac[1], l->mac[2],
                l->mac[3], l->mac[4], l->mac[5], l->rlen, l->rdra, l->rx_idx, l->tlen, l->tdra,
                l->tx_idx, l->tx_frames, l->rx_frames, l->rx_missed, l->rx_filtered);
    }
}
