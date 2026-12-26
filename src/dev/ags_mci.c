/* AGS CSC-MCI serial and Ethernet controller: one 0x40-byte register
 * file per Multibus I/O unit (0x0210C000 + unit*0x40),
 * command/argument protocol over cmdreg/argreg.
 *
 * Identification: the presence probe (a read of offset 0),
 * MCI_CMD_VERSION identity (the high byte of the hardware version must be
 * MCI_HARDWARE=1 or 2 for an SCI card), MCI_CMD_RESET,
 * MCI_CMD_MEMSIZE, MCI_CMD_SELECT channel enumeration (MCI_TYPE_SERIAL=1) and
 * MCI_CMD_CAPABILITY.
 *
 * Data path: the controller carves memd into buffer slots of
 * (overhead + buffersize) words -- RX_ALLOCATE per channel
 * (arg = the word offset inside the slot where a received frame is placed, 48
 * for serial HDLC) and TX_ALLOCATE for the rest. Reception: a backend frame
 * lands in the channel's next free slot and RX_SETUP (cmd 8) pops it,
 * returning the interface index (-1 = queue empty) and setting rxstatus/
 * rxlength/rxtype; IOS reads the frame through RX_SELECT (cmd 5) + readreg and
 * releases the slot with RX_FLUSH (cmd 13). Transmission: TX0_RESERVE (cmd 14)
 * reserves a slot as the TX0 window, TX0_SELECT (cmd 6) + write0reg fill it,
 * TX0_START (cmd 39, arg = byte count) hands the frame to the backend and
 * posts TX-done; TX1_* (cmds 7/15/40, write1reg) is the interrupt-level
 * window. ASR (cmd 9) / CONDITIONS (cmd 10) report per-channel TX-done counts,
 * DCD changes and errors; CARRIER (cmd 37) reads DCD. Frames are whole Cisco
 * HDLC packets minus flags and FCS -- address, control, type, payload -- one
 * per backend datagram, the HD64570 contract. Commands beyond this set are
 * logged and answered MCI_RSP_ERR_CMD rather than faked.
 *
 *
 * Ethernet channels: MCI_CMD_SELECT answers MCI_TYPE_ETHER, MCI_CMD_STATION
 * reads the station address, and the AF_* commands fill the address filter,
 * one word per value of each destination address byte.
 * Frames are whole Ethernet frames without FCS, one per backend datagram, the
 * CSC-E contract. TX_START's argument carries flags above the byte count;
 * MCI_TX_HEARSELF returns the keepalive to the sender, without which IOS 11.2
 * takes the line protocol down.
 *
 * Register layout, byte offsets:
 *   0x00 cmdreg  0x02 argreg  0x04 readreg  0x08 write0reg  0x0C write1reg
 *   0x10 rxstatus 0x12 rxlength 0x14 rxtype 0x16 rxsrbinfo  0x18 memxreg
 *   0x1C asr 0x20 largreg 0x24 rw_key 0x26 rw_cache 0x28 asr0 0x2C.. reg22-31
 * readreg/write0reg/write1reg are 4-byte data ports: a 32-bit access is two
 * 16-bit ones at off and off+2 (bus.c), each transferring one memd word with
 * auto-increment. RX, TX0 and TX1 have independent cursors; MEMD_SELECT sets
 * both the readreg and write0reg cursors for the controller memory test.
 * Command flow: write argreg, write cmdreg (runs the command), read
 * argreg (result) and/or cmdreg (response code).
 *
 * memxreg (0x18-0x1B, the applique memory data port) reports no NVRAM: every
 * access size reads all ones and writes are dropped, so IOS's NVRAM probe --
 * write TESTPATTERN, read it back -- does not mistake the card for an NVRAM
 * applique and uses the real NVRAM card. */
#include <string.h>
#include "ags_mci.h"
#include "../common.h"
#include "../intc.h"
#include "../host/net.h"

enum { R_CMDREG = 0x00, R_ARGREG = 0x02, R_READREG = 0x04, R_WRITE0 = 0x08,
       R_WRITE1 = 0x0C, R_RXSTATUS = 0x10, R_RXLENGTH = 0x12, R_RXTYPE = 0x14,
       R_RXSRBINFO = 0x16, R_MEMX = 0x18, R_ASR = 0x1C, R_LARGREG = 0x20,
       R_RW_KEY = 0x24, R_RW_CACHE = 0x26, R_ASR0 = 0x28 };

/* Command codes. */
enum { MCI_CMD_VERSION = 0, MCI_CMD_RESET = 1, MCI_CMD_MEMSIZE = 2,
       MCI_CMD_SELECT = 3, MCI_CMD_MEMD_SELECT = 4, MCI_CMD_RX_SELECT = 5,
       MCI_CMD_TX0_SELECT = 6, MCI_CMD_TX1_SELECT = 7, MCI_CMD_RX_SETUP = 8,
       MCI_CMD_ASR = 9, MCI_CMD_CONDITIONS = 10, MCI_CMD_RX_MOVE = 11,
       MCI_CMD_INTERRUPT = 12, MCI_CMD_RX_FLUSH = 13, MCI_CMD_TX0_RESERVE = 14,
       MCI_CMD_TX1_RESERVE = 15, MCI_CMD_RX_CHECK = 16, MCI_CMD_CAPABILITY = 17,
       MCI_CMD_MEMA_READ = 18, MCI_CMD_MEMA_WRITE = 19,
       MCI_CMD_MEMA_SELECT = 20, MCI_CMD_OVERHEAD = 21, MCI_CMD_BUFFERSIZE = 22,
       MCI_CMD_TX_ALLOCATE = 23, MCI_CMD_LIGHTS = 24, MCI_CMD_STATUS = 32,
       MCI_CMD_STATION = 33, MCI_CMD_AF_SELECT = 34, MCI_CMD_AF_READ = 35,
       MCI_CMD_AF_WRITE = 36,
       MCI_CMD_CARRIER = 37, MCI_CMD_ERRORS = 38, MCI_CMD_TX0_START = 39,
       MCI_CMD_TX1_START = 40, MCI_CMD_RX_ALLOCATE = 41, MCI_CMD_APPLIQUE = 42,
       MCI_CMD_CLOCKRATE = 43, MCI_CMD_CLOCKTYPE = 44, MCI_CMD_DELAY = 45,
       MCI_CMD_QUEUE = 46, MCI_CMD_SLIMIT = 47, FCI_CMD_CTRLR_SELECT = 0x8000,
       FCI_CTRLR_CMD = 0x8002, FCI_CTRLR_ARGUMENT = 0x8003 };
/* VERSION / MEMSIZE arguments and the response codes. */
enum { MCI_SW_VERSION = 0, MCI_HW_VERSION = 1, MCI_MEMSIZE_MEMA = 0,
       MCI_MEMSIZE_MEMD = 1 };
enum { MCI_RSP_OKAY = 0x0000, MCI_RSP_ERR_ILR = 0x8001, MCI_RSP_ERR_UNIT = 0x8003,
       MCI_RSP_ERR_FNV = 0x8005, MCI_RSP_ERR_IVO = 0x8006,
       MCI_RSP_ERR_NBF = 0x8007, MCI_RSP_ERR_CMD = 0x8008 };
enum { MCI_TYPE_ETHER = 0, MCI_TYPE_SERIAL = 1 };
enum { MCI_HARDWARE = 1, MCI_CAP_SPEED = 0x40 };
/* Per-buffer encapsulation overhead, words. The
 * OVERHEAD command provides it; the buffer pool is the buffer memory
 * divided by (overhead + buffersize). */
enum { MCI_OVERHEAD_WORDS = 50 };
/* MCI_CMD_STATUS arguments: an interface-control operation
 * in the low byte, possibly OR'd with MCI_SDLC_ON_MASK. The controller's
 * reset enables the selected channel with MCI_IF_ENABLE and fails the reset unless it
 * comes back Okay -- the "failed to reset properly,
 * code 0x8008" the unimplemented command used to produce. */
enum { MCI_IF_ENABLE = 0, MCI_IF_DISABLE = 1, MCI_IF_LOOPBACK = 2,
       MCI_IF_NOLOOPBACK = 3, MCI_IF_DCE = 5, MCI_IF_HDX = 6,
       MCI_IF_READ_STATUS_REG = 7, MCI_SDLC_ON_MASK = 0x8000 };
/* MCI_CMD_CONDITIONS response bits. */
enum { MCI_COND_ERROR = 0x8000, MCI_COND_DCD = 0x4000, MCI_COND_MASK = 0x00FF };
/* Data-path sizing: about 15 RX buffers per channel at the
 * 1520-byte default buffer size; the frame cap matches the
 * 2500's HD64570. */
#define AGS_MCI_MAX_RX    32
#define AGS_MCI_MAX_TX    32
#define AGS_MCI_RXQ       64
#define AGS_MCI_MAX_FRAME 4500
/* Ethernet: the filter address is (byte number << 8) | byte value, of which
 * the driver uses 0x7FF words; the FSM bits that
 * matched are the high byte of rxstatus. */
#define AGS_MCI_AF_WORDS  0x800
#define AGS_MCI_AF_MASK   0xFF00
#define ETH_HDR   14
#define ETH_MIN   60                    /* without FCS */
#define ETH_MAX   1514
/* TX_START flags, Ethernet only. */
enum { MCI_TX_HEARSELF = 0x8000, MCI_TX_ODDALIGN = 0x4000, MCI_TX_LEN = 0x3FFF };

/* One RX buffer per channel: the slots RX_ALLOCATE assigned, and the word
 * offset inside a slot where a received frame is placed (48 for serial HDLC). */
struct mci_rxchan {
    int      n;
    int      off;
    int      slot[AGS_MCI_MAX_RX];
    bool     busy[AGS_MCI_MAX_RX];  /* queued for RX_SETUP or RX_SETUP-current */
};

/* One frame waiting for RX_SETUP. */
struct mci_rxq_ent { uint8_t ch; uint8_t slot; uint16_t len; };

struct ags_mci_unit {
    bool     fitted;
    int      n_serial;          /* synchronous serial channels (CSC-2T: 2) */
    int      n_ether;           /* Ethernet channels, after the serial ones */
    uint8_t  mac[AGS_MCI_MAX_CHAN][6];
    uint16_t af[AGS_MCI_MAX_CHAN][AGS_MCI_AF_WORDS]; /* address filters */
    uint16_t af_ptr;            /* address set by AF_SELECT */
    uint8_t  regs[AGS_MCI_STRIDE];
    uint16_t hw_version, sw_version, capability, mema_size, memd_size;
    /* Controller buffer memory (checked by the memory test): memd is
     * the main buffer memory reached through the write0reg/readreg data ports
     * after MEMD_SELECT, mema the cache reached through the MEMA_* commands. */
    uint16_t memd[AGS_MCI_MEMD_WORDS];
    uint16_t mema[AGS_MCI_MEMA_WORDS];
    uint16_t mema_ptr;          /* address set by MEMA_SELECT */
    /* RX interrupts must not disturb a process-level TX0 copy, or TX1. */
    uint16_t read_ptr, write0_ptr, write1_ptr;
    /* Buffer slots carved with RX_ALLOCATE/TX_ALLOCATE:
     * slot k lives at word k*(overhead+buffersize). */
    uint16_t overhead, buffersize;
    bool     pool_init;
    int      slot_stride;       /* overhead + buffersize (words) */
    int      next_slot;         /* next unallocated slot */
    struct mci_rxchan rx[AGS_MCI_MAX_CHAN];
    struct mci_rxq_ent rxq[AGS_MCI_RXQ];
    int      rxq_head, rxq_n;
    int      rx_cur_ch, rx_cur_slot, rx_cur_len; /* RX_SETUP-popped; slot -1 */
    int      tx_free[AGS_MCI_MAX_TX];
    int      ntfree;
    int      tx0_base, tx1_base;  /* reserved transmit windows; slot, -1 none */
    uint16_t tx0_off, tx1_off;   /* start offsets, independent of write cursors */
    int      tx_done[AGS_MCI_MAX_CHAN]; /* TX buffers posted done (CONDITIONS) */
    bool     dcd_change[AGS_MCI_MAX_CHAN];
    bool     err_flag[AGS_MCI_MAX_CHAN];
    uint16_t queue_limit, slimit;  /* QUEUE / SLIMIT per selected channel */
    uint8_t  intlevel, lights;     /* INTERRUPT / LIGHTS */
    uint16_t clockrate, clocktype, delay, applique; /* CLOCKRATE/CLOCKTYPE/
                                                       DELAY/APPLIQUE */
    /* Per-channel line state set by FCI_CMD_STATUS on the selected channel. */
    int      selected;             /* channel last SELECTed */
    int      last_cond_ch;         /* channel of the last CONDITIONS query, -1
                                      none: GS 8.0(9) reads CARRIER right after
                                      CONDITIONS(ch) without re-SELECTing, so
                                      the carrier query belongs to that channel */
    bool     chan_en[AGS_MCI_MAX_CHAN];
    bool     chan_lb[AGS_MCI_MAX_CHAN];
    netdev  *net[AGS_MCI_MAX_CHAN]; /* frame backends */
};

/* Snapshot block for the per-unit runtime control state. Packed (no padding)
 * so the record is byte-identical on save and load. The model constants
 * (hw/sw version, capability, memory sizes, overhead base, n_serial) are
 * re-derived from the card model when the unit is fitted and are not saved;
 * the pointers, pool, per-channel settings and the data-path queues are runtime
 * state and are. The frame backends (netdev) are host resources, not saved. */
struct mci_ctl {
    uint16_t read_ptr, write0_ptr, write1_ptr, mema_ptr;
    uint16_t tx0_off, tx1_off;
    uint16_t buffersize;
    uint8_t  pool_init;
    uint16_t next_slot;
    uint16_t queue_limit, slimit;
    uint8_t  intlevel, lights;
    uint16_t clockrate, clocktype, delay, applique;
    int32_t  selected;
    int8_t   last_cond_ch;         /* -1 = none */
    uint8_t  chan_en[AGS_MCI_MAX_CHAN];
    uint8_t  chan_lb[AGS_MCI_MAX_CHAN];
    int32_t  rx_cur_ch, rx_cur_slot;   /* -1 = none */
    uint16_t rx_cur_len;
    uint16_t rxq_head;
    uint8_t  rxq_n;
    struct mci_rxq_ent rxq[AGS_MCI_RXQ];
    uint8_t  rx_n[AGS_MCI_MAX_CHAN];
    uint16_t rx_off[AGS_MCI_MAX_CHAN];
    uint8_t  rx_slot[AGS_MCI_MAX_CHAN][AGS_MCI_MAX_RX];
    uint8_t  rx_busy[AGS_MCI_MAX_CHAN][AGS_MCI_MAX_RX];
    uint8_t  tx_nfree;
    uint8_t  tx_slot[AGS_MCI_MAX_TX];
    int8_t   tx0_base, tx1_base;       /* -1 = none */
    uint16_t tx_done[AGS_MCI_MAX_CHAN];
    uint8_t  dcd_change[AGS_MCI_MAX_CHAN];
    uint8_t  err_flag[AGS_MCI_MAX_CHAN];
} __attribute__((packed));

static void mci_ctl_save(struct mci_ctl *c, const struct ags_mci_unit *u)
{
    memset(c, 0, sizeof *c);
    c->read_ptr = u->read_ptr;
    c->write0_ptr = u->write0_ptr;
    c->write1_ptr = u->write1_ptr;
    c->tx0_off = u->tx0_off;
    c->tx1_off = u->tx1_off;
    c->mema_ptr = u->mema_ptr;
    c->buffersize = u->buffersize;
    c->pool_init = u->pool_init ? 1 : 0;
    c->next_slot = (uint16_t)u->next_slot;
    c->queue_limit = u->queue_limit;
    c->slimit = u->slimit;
    c->intlevel = u->intlevel;
    c->lights = u->lights;
    c->clockrate = u->clockrate;
    c->clocktype = u->clocktype;
    c->delay = u->delay;
    c->applique = u->applique;
    c->selected = u->selected;
    c->last_cond_ch = (int8_t)u->last_cond_ch;
    for (int i = 0; i < AGS_MCI_MAX_CHAN; i++) {
        c->chan_en[i] = u->chan_en[i] ? 1 : 0;
        c->chan_lb[i] = u->chan_lb[i] ? 1 : 0;
        c->rx_n[i] = (uint8_t)u->rx[i].n;
        c->rx_off[i] = (uint16_t)u->rx[i].off;
        c->tx_done[i] = (uint16_t)u->tx_done[i];
        c->dcd_change[i] = u->dcd_change[i] ? 1 : 0;
        c->err_flag[i] = u->err_flag[i] ? 1 : 0;
        for (int j = 0; j < AGS_MCI_MAX_RX; j++) {
            c->rx_slot[i][j] = (uint8_t)u->rx[i].slot[j];
            c->rx_busy[i][j] = u->rx[i].busy[j] ? 1 : 0;
        }
    }
    c->rx_cur_ch = u->rx_cur_ch;
    c->rx_cur_slot = u->rx_cur_slot;
    c->rx_cur_len = (uint16_t)u->rx_cur_len;
    c->rxq_head = (uint16_t)u->rxq_head;
    c->rxq_n = (uint8_t)u->rxq_n;
    memcpy(c->rxq, u->rxq, sizeof c->rxq);
    c->tx_nfree = (uint8_t)u->ntfree;
    for (int j = 0; j < AGS_MCI_MAX_TX; j++)
        c->tx_slot[j] = (uint8_t)u->tx_free[j];
    c->tx0_base = (int8_t)u->tx0_base;
    c->tx1_base = (int8_t)u->tx1_base;
}

static void mci_ctl_load(struct ags_mci_unit *u, const struct mci_ctl *c)
{
    u->read_ptr = c->read_ptr;
    u->write0_ptr = c->write0_ptr;
    u->write1_ptr = c->write1_ptr;
    u->tx0_off = c->tx0_off;
    u->tx1_off = c->tx1_off;
    u->mema_ptr = c->mema_ptr;
    u->buffersize = c->buffersize;
    u->pool_init = c->pool_init != 0;
    u->slot_stride = (int)u->overhead + (int)u->buffersize;
    u->next_slot = c->next_slot;
    u->queue_limit = c->queue_limit;
    u->slimit = c->slimit;
    u->intlevel = c->intlevel;
    u->lights = c->lights;
    u->clockrate = c->clockrate;
    u->clocktype = c->clocktype;
    u->delay = c->delay;
    u->applique = c->applique;
    u->selected = c->selected;
    u->last_cond_ch = c->last_cond_ch;
    for (int i = 0; i < AGS_MCI_MAX_CHAN; i++) {
        u->chan_en[i] = c->chan_en[i] != 0;
        u->chan_lb[i] = c->chan_lb[i] != 0;
        u->rx[i].n = c->rx_n[i];
        u->rx[i].off = c->rx_off[i];
        u->tx_done[i] = c->tx_done[i];
        u->dcd_change[i] = c->dcd_change[i] != 0;
        u->err_flag[i] = c->err_flag[i] != 0;
        for (int j = 0; j < AGS_MCI_MAX_RX; j++) {
            u->rx[i].slot[j] = c->rx_slot[i][j];
            u->rx[i].busy[j] = c->rx_busy[i][j] != 0;
        }
    }
    u->rx_cur_ch = c->rx_cur_ch;
    u->rx_cur_slot = c->rx_cur_slot;
    u->rx_cur_len = c->rx_cur_len;
    u->rxq_head = c->rxq_head;
    u->rxq_n = c->rxq_n;
    memcpy(u->rxq, c->rxq, sizeof u->rxq);
    u->ntfree = c->tx_nfree;
    for (int j = 0; j < AGS_MCI_MAX_TX; j++)
        u->tx_free[j] = c->tx_slot[j];
    u->tx0_base = c->tx0_base;
    u->tx1_base = c->tx1_base;
}

static struct ags_mci_unit units[AGS_MCI_UNITS];
static io_region regions[AGS_MCI_UNITS];
static bool regions_inited;

static int mci_n_chan(const struct ags_mci_unit *u)
{
    return u->n_serial + u->n_ether;
}

static bool mci_is_ether(const struct ags_mci_unit *u, int ch)
{
    return ch >= u->n_serial && ch < mci_n_chan(u);
}

/* The filter's FSM bits that every destination address byte has set; 0 when
 * the channel does not accept the address. */
static uint16_t mci_af_match(const struct ags_mci_unit *u, int ch,
                             const uint8_t dst[6])
{
    uint16_t match = AGS_MCI_AF_MASK;
    for (int i = 0; i < 6; i++)
        match &= u->af[ch][i << 8 | dst[i]];
    return match;
}

static void mci_reset_unit(struct ags_mci_unit *u)
{
    memset(u->af, 0, sizeof u->af);
    u->af_ptr = 0;
    memset(u->regs, 0, sizeof u->regs);
    u->mema_ptr = 0;
    u->read_ptr = u->write0_ptr = u->write1_ptr = 0;
    u->tx0_off = u->tx1_off = 0;
    u->pool_init = false;
    u->slot_stride = 0;
    u->next_slot = 0;
    u->buffersize = 0;
    for (int c = 0; c < AGS_MCI_MAX_CHAN; c++) {
        u->rx[c].n = 0;
        u->rx[c].off = 0;
        memset(u->rx[c].busy, 0, sizeof u->rx[c].busy);
        u->tx_done[c] = 0;
        u->dcd_change[c] = false;
        u->err_flag[c] = false;
    }
    u->rxq_head = u->rxq_n = 0;
    u->rx_cur_ch = -1;
    u->rx_cur_slot = -1;
    u->rx_cur_len = 0;
    u->ntfree = 0;
    u->tx0_base = u->tx1_base = -1;
    u->queue_limit = u->slimit = 0;
    u->intlevel = u->lights = 0;
    u->clockrate = u->clocktype = u->delay = u->applique = 0;
    u->selected = 0;
    u->last_cond_ch = -1;
    memset(u->chan_en, 0, sizeof u->chan_en);
    memset(u->chan_lb, 0, sizeof u->chan_lb);
    /* the frame backends stay attached across a controller reset */
}

/* Size the buffer pool: memd words divided by the
 * per-buffer (overhead + buffersize). Slots are handed out by
 * RX_ALLOCATE/TX_ALLOCATE from next_slot up; computed lazily once BUFFERSIZE
 * has been set, RESET clears pool_init to redo it. */
static void mci_pool_init(struct ags_mci_unit *u)
{
    if (u->pool_init)
        return;
    u->pool_init = true;
    u->slot_stride = (int)u->overhead + (int)u->buffersize;
    u->next_slot = 0;
}

static int mci_n_slots(const struct ags_mci_unit *u)
{
    return u->slot_stride > 0 ? (int)u->memd_size / u->slot_stride : 0;
}

/* Raise the controller interrupt at the level MCI_CMD_INTERRUPT defined
 * (level 3); pulses latch until the CPU acks. */
static void mci_raise_irq(struct ags_mci_unit *u)
{
    if (u->intlevel >= 1 && u->intlevel <= 7)
        intc_pulse(u->intlevel);
}

/* Place a received frame in the channel's next free RX buffer at the offset
 * RX_ALLOCATE gave (word 48 for serial HDLC, 43 for Ethernet), queue it for
 * RX_SETUP and raise the interrupt. An Ethernet channel first drops frames of
 * illegal size and those its address filter rejects. Drops silently when there is no buffer or the queue is full
 * (a receiver overrun on real hardware). */
static void mci_rx_deliver(struct ags_mci_unit *u, int ch,
                           const uint8_t *f, int len)
{
    if (ch < 0 || ch >= mci_n_chan(u) || ch >= AGS_MCI_MAX_CHAN ||
        !u->chan_en[ch] || u->slot_stride <= 0)
        return;
    uint8_t padded[ETH_MIN] = { 0 };
    if (mci_is_ether(u, ch)) {
        if (len < ETH_HDR || len > ETH_MAX || !mci_af_match(u, ch, f))
            return;
        if (len < ETH_MIN) {            /* a host backend may not pad */
            memcpy(padded, f, (size_t)len);
            f = padded;
            len = ETH_MIN;
        }
    }
    struct mci_rxchan *r = &u->rx[ch];
    /* The HDLC header occupies the last two overhead words, so a default
     * slot has room for 1524 bytes, not just its 1520-byte data area. */
    if (r->n == 0 || len <= 0 || len > AGS_MCI_MAX_FRAME ||
        len > (u->slot_stride - r->off) * 2 || u->rxq_n >= AGS_MCI_RXQ)
        return;
    int idx = -1;
    for (int i = 0; i < r->n; i++)
        if (!r->busy[i]) { idx = i; break; }
    if (idx < 0)
        return;
    int slot = r->slot[idx];
    int base = slot * u->slot_stride + r->off;
    for (int i = 0; i < (len + 1) / 2; i++) {
        uint16_t w = (uint16_t)(f[2 * i] << 8);
        if (2 * i + 1 < len)
            w |= f[2 * i + 1];
        u->memd[(base + i) & (AGS_MCI_MEMD_WORDS - 1)] = w;
    }
    r->busy[idx] = true;
    int tail = (u->rxq_head + u->rxq_n) % AGS_MCI_RXQ;
    u->rxq[tail].ch = (uint8_t)ch;
    u->rxq[tail].slot = (uint8_t)slot;
    u->rxq[tail].len = (uint16_t)len;
    u->rxq_n++;
    mci_raise_irq(u);
}

/* Transmit the reserved window: hand the frame to the channel's backend (or
 * loop it back in loopback mode) and post TX-done through ASR/CONDITIONS.
 * Without a backend nothing completes -- IOS's transmit timer then resets the
 * interface, as on real hardware. The window slot returns to the TX pool.
 * `arg` is the byte count; on Ethernet its top bits are the MCI_TX_* flags. */
static uint16_t mci_tx_start(struct ags_mci_unit *u, bool tx1, int arg)
{
    bool ether = mci_is_ether(u, u->selected);
    int bytes = ether ? arg & MCI_TX_LEN : arg;
    /* ODDALIGN: the frame starts in the low byte of the window's first word. */
    int odd = ether && (arg & MCI_TX_ODDALIGN) ? 1 : 0;
    int *basep = tx1 ? &u->tx1_base : &u->tx0_base;
    int offset = tx1 ? u->tx1_off : u->tx0_off;
    if (*basep < 0 || bytes <= 0 || bytes > AGS_MCI_MAX_FRAME ||
        offset >= u->slot_stride || bytes + odd > (u->slot_stride - offset) * 2)
        return MCI_RSP_ERR_IVO;
    int base = *basep;
    int ch = u->selected;
    if (ch < 0 || ch >= mci_n_chan(u) || ch >= AGS_MCI_MAX_CHAN)
        return MCI_RSP_ERR_UNIT;
    if (!u->chan_en[ch])
        return MCI_RSP_ERR_FNV;
    uint8_t frame[AGS_MCI_MAX_FRAME];
    for (int i = 0; i < bytes; i++) {
        int b = i + odd;
        uint16_t w = u->memd[(base * u->slot_stride + offset + b / 2) &
                             (AGS_MCI_MEMD_WORDS - 1)];
        frame[i] = (uint8_t)(b & 1 ? w : w >> 8);
    }
    if (ether && bytes < ETH_MIN) {
        memset(frame + bytes, 0, (size_t)(ETH_MIN - bytes));
        bytes = ETH_MIN;
    }
    *basep = -1;
    if (u->ntfree < AGS_MCI_MAX_TX)
        u->tx_free[u->ntfree++] = base;
    if (u->chan_lb[ch]) {
        mci_rx_deliver(u, ch, frame, bytes);   /* local loopback */
    } else if (net_connected(u->net[ch])) {
        net_send(u->net[ch], frame, (size_t)bytes);
        if (ether && (arg & MCI_TX_HEARSELF))
            mci_rx_deliver(u, ch, frame, bytes);
    }
    if (u->chan_lb[ch] || net_connected(u->net[ch])) {
        if (u->tx_done[ch] < 0xFFFF)
            u->tx_done[ch]++;
        mci_raise_irq(u);
    }
    return MCI_RSP_OKAY;
}

/* Run the command just written to cmdreg; the result goes to argreg and the
 * response code to cmdreg (the controller reads cmdreg for SELECT's OK/err). */
static void mci_run_command(int unit)
{
    struct ags_mci_unit *u = &units[unit];
    uint16_t cmd = (uint16_t)(u->regs[R_CMDREG] << 8 | u->regs[R_CMDREG + 1]);
    uint16_t arg = (uint16_t)(u->regs[R_ARGREG] << 8 | u->regs[R_ARGREG + 1]);
    uint16_t rsp = MCI_RSP_OKAY, result = 0;
    bool have_result = false;

    switch (cmd) {
    case MCI_CMD_VERSION:
        if (arg == MCI_HW_VERSION)      { result = u->hw_version; have_result = true; }
        else if (arg == MCI_SW_VERSION) { result = u->sw_version; have_result = true; }
        else rsp = MCI_RSP_ERR_ILR;
        break;
    case MCI_CMD_RESET:
        LOGD("mci", "unit %d: reset", unit);
        mci_reset_unit(u);
        break;
    case MCI_CMD_MEMSIZE:
        if (arg == MCI_MEMSIZE_MEMA)    { result = u->mema_size; have_result = true; }
        else if (arg == MCI_MEMSIZE_MEMD) { result = u->memd_size; have_result = true; }
        else rsp = MCI_RSP_ERR_FNV;
        break;
    case MCI_CMD_SELECT:
        u->last_cond_ch = -1;                /* a new selection is a new context */
        if ((int)arg < mci_n_chan(u)) {
            u->selected = (int)arg;           /* STATUS/QUEUE etc. act on it */
            result = mci_is_ether(u, (int)arg) ? MCI_TYPE_ETHER : MCI_TYPE_SERIAL;
            have_result = true;
        } else rsp = MCI_RSP_ERR_UNIT;        /* channel beyond the card */
        break;
    /* Ethernet station address (arg = byte number) and address filter; the
     * filter address advances with every access (the driver's reset clears
     * the filter with one AF_SELECT). */
    case MCI_CMD_STATION:
        if (!mci_is_ether(u, u->selected) || arg >= 6) {
            rsp = MCI_RSP_ERR_FNV;
            break;
        }
        result = u->mac[u->selected][arg]; have_result = true;
        break;
    case MCI_CMD_AF_SELECT:
    case MCI_CMD_AF_READ:
    case MCI_CMD_AF_WRITE:
        if (!mci_is_ether(u, u->selected)) {
            rsp = MCI_RSP_ERR_FNV;
            break;
        }
        if (cmd == MCI_CMD_AF_SELECT) {
            u->af_ptr = arg & (AGS_MCI_AF_WORDS - 1);
            break;
        }
        if (cmd == MCI_CMD_AF_READ) {
            result = u->af[u->selected][u->af_ptr]; have_result = true;
        } else {
            u->af[u->selected][u->af_ptr] = arg;
        }
        u->af_ptr = (u->af_ptr + 1) & (AGS_MCI_AF_WORDS - 1);
        break;
    case MCI_CMD_CAPABILITY:
        result = u->capability; have_result = true;
        break;
    /* Buffer memory access (the memory test). MEMD_SELECT points the
     * write0reg/readreg data ports at memd; the MEMA_* commands move mema
     * through argreg. Pointers are masked so a stray address cannot run off
     * the array. */
    case MCI_CMD_MEMD_SELECT:
        u->read_ptr = u->write0_ptr = (uint16_t)(arg & (AGS_MCI_MEMD_WORDS - 1));
        break;
    case MCI_CMD_MEMA_SELECT:
        u->mema_ptr = (uint16_t)(arg & (AGS_MCI_MEMA_WORDS - 1));
        break;
    case MCI_CMD_MEMA_WRITE:
        u->mema[u->mema_ptr] = arg;
        u->mema_ptr = (uint16_t)((u->mema_ptr + 1) & (AGS_MCI_MEMA_WORDS - 1));
        break;
    case MCI_CMD_MEMA_READ:
        result = u->mema[u->mema_ptr]; have_result = true;
        u->mema_ptr = (uint16_t)((u->mema_ptr + 1) & (AGS_MCI_MEMA_WORDS - 1));
        break;
    /* Data path. RX_SELECT points the readreg data port at the offset inside
     * the buffer RX_SETUP popped. */
    case MCI_CMD_RX_SELECT:
        if (u->rx_cur_slot < 0 || arg >= u->slot_stride) {
            rsp = MCI_RSP_ERR_IVO;
            break;
        }
        u->read_ptr = (uint16_t)(u->rx_cur_slot * u->slot_stride + arg);
        break;
    case MCI_CMD_TX0_SELECT:
    case MCI_CMD_TX1_SELECT: {
        int base = (cmd == MCI_CMD_TX0_SELECT) ? u->tx0_base : u->tx1_base;
        if (base < 0 || arg >= u->slot_stride) {
            rsp = MCI_RSP_ERR_IVO;
            break;
        }
        if (cmd == MCI_CMD_TX0_SELECT) {
            u->tx0_off = arg;
            u->write0_ptr = (uint16_t)(base * u->slot_stride + arg);
        } else {
            u->tx1_off = arg;
            u->write1_ptr = (uint16_t)(base * u->slot_stride + arg);
        }
        break;
    }
    /* RX_SETUP pops the next received frame: argreg = the interface index that
     * received it, (short)-1 when the queue is empty; it also clears the
     * interrupt request and sets rxstatus/rxlength/rxtype for the frame.
     * rxstatus 0 = good frame; on Ethernet its high byte tells which filter
     * bits matched (broadcast count). rxtype 0 = unknown frame type, so IOS
     * process-switches it. */
    case MCI_CMD_RX_SETUP:
        if (u->rxq_n == 0) {
            result = 0xFFFF;                  /* (short)usindex == -1 */
            have_result = true;
        } else {
            struct mci_rxq_ent e = u->rxq[u->rxq_head];
            u->rxq_head = (u->rxq_head + 1) % AGS_MCI_RXQ;
            u->rxq_n--;
            u->rx_cur_ch = e.ch;
            u->rx_cur_slot = e.slot;
            u->rx_cur_len = e.len;
            uint16_t match = 0;
            if (mci_is_ether(u, e.ch)) {
                const uint16_t *w = &u->memd[e.slot * u->slot_stride +
                                             u->rx[e.ch].off];
                const uint8_t dst[6] = {
                    (uint8_t)(w[0] >> 8), (uint8_t)w[0], (uint8_t)(w[1] >> 8),
                    (uint8_t)w[1], (uint8_t)(w[2] >> 8), (uint8_t)w[2] };
                match = mci_af_match(u, e.ch, dst);
            }
            u->regs[R_RXSTATUS] = (uint8_t)(match >> 8);
            u->regs[R_RXSTATUS + 1] = 0;
            u->regs[R_RXLENGTH] = (uint8_t)(e.len >> 8);
            u->regs[R_RXLENGTH + 1] = (uint8_t)e.len;
            u->regs[R_RXTYPE] = u->regs[R_RXTYPE + 1] = 0;
            u->regs[R_RXSRBINFO] = u->regs[R_RXSRBINFO + 1] = 0;
            result = e.ch;
            have_result = true;
        }
        break;
    /* ASR: per-channel attention bits (a channel has a CONDITIONS report);
     * CONDITIONS: the report itself -- TX buffers posted done (low byte),
     * DCD change (0x4000) and error counters (0x8000) -- in argreg, cleared
     * on read. */
    case MCI_CMD_ASR: {
        uint16_t summary = 0;
        for (int c = 0; c < AGS_MCI_MAX_CHAN; c++)
            if (u->tx_done[c] || u->dcd_change[c] || u->err_flag[c])
                summary |= (uint16_t)(1u << c);
        result = summary; have_result = true;
        break;
    }
    case MCI_CMD_CONDITIONS: {
        int c = (int)arg;
        if (c >= AGS_MCI_MAX_CHAN) {
            rsp = MCI_RSP_ERR_UNIT;
            break;
        }
        u->last_cond_ch = c;                 /* CARRIER that follows belongs
                                                to this channel (8.0(9) does
                                                not re-SELECT before it) */
        uint16_t word = (uint16_t)(u->tx_done[c] & MCI_COND_MASK);
        if (u->dcd_change[c]) word |= MCI_COND_DCD;
        if (u->err_flag[c])   word |= MCI_COND_ERROR;
        u->tx_done[c] = 0;
        u->dcd_change[c] = false;
        u->err_flag[c] = false;
        result = word; have_result = true;
        break;
    }
    case MCI_CMD_RX_MOVE:
        /* No zero-copy forwarding yet. Failure leaves RX ownership intact
         * and lets IOS fall back instead of selecting a nonexistent TX1. */
        rsp = MCI_RSP_ERR_CMD;
        break;
    case MCI_CMD_RX_CHECK:                     /* validate special RX packet */
        break;
    /* RX_FLUSH releases the buffer RX_SETUP popped back to the channel's free
     * list. */
    case MCI_CMD_RX_FLUSH:
        if (u->rx_cur_slot >= 0 && u->rx_cur_ch >= 0 &&
            u->rx_cur_ch < AGS_MCI_MAX_CHAN) {
            struct mci_rxchan *r = &u->rx[u->rx_cur_ch];
            for (int i = 0; i < r->n; i++)
                if (r->slot[i] == u->rx_cur_slot) { r->busy[i] = false; break; }
        }
        u->rx_cur_ch = u->rx_cur_slot = -1;
        u->rx_cur_len = 0;
        break;
    /* TX0_RESERVE/TX1_RESERVE take a slot from the TX pool as the transmit
     * window (argreg is the buffer-pool number for a plain MCI and unused).
     * TX0_START/TX1_START send it. */
    case MCI_CMD_TX0_RESERVE:
    case MCI_CMD_TX1_RESERVE: {
        mci_pool_init(u);
        int *basep = (cmd == MCI_CMD_TX0_RESERVE) ? &u->tx0_base : &u->tx1_base;
        if (*basep >= 0 && u->ntfree < AGS_MCI_MAX_TX)
            u->tx_free[u->ntfree++] = *basep;  /* re-reserve: give it back */
        if (u->ntfree == 0) {
            *basep = -1;
            rsp = MCI_RSP_ERR_NBF;
            break;
        }
        *basep = u->tx_free[--u->ntfree];
        if (cmd == MCI_CMD_TX0_RESERVE)
            u->tx0_off = 0;
        else
            u->tx1_off = 0;
        break;
    }
    case MCI_CMD_TX0_START:
        rsp = mci_tx_start(u, false, (int)arg);
        break;
    case MCI_CMD_TX1_START:
        rsp = mci_tx_start(u, true, (int)arg);
        break;
    case MCI_CMD_CARRIER: {
        /* DCD of the channel GS is asking about: the CONDITIONS context when
         * one is set (8.0(9) queries CARRIER right after CONDITIONS(ch) with
         * no SELECT between), else the selected channel. A connected backend
         * is a cable with carrier up. */
        int ch = u->last_cond_ch >= 0 ? u->last_cond_ch : u->selected;
        result = (ch >= 0 && ch < AGS_MCI_MAX_CHAN &&
                  u->net[ch] && net_connected(u->net[ch])) ? 1 : 0;
        have_result = true;
        break;
    }
    case MCI_CMD_ERRORS:                       /* error counters: none */
        result = 0; have_result = true;
        break;
    /* Buffer setup. RX_ALLOCATE's arg is the word
     * offset inside the slot where the channel's frames are placed (48 for
     * serial HDLC); TX_ALLOCATE takes the remaining slots. */
    case MCI_CMD_OVERHEAD:
        result = u->overhead; have_result = true;
        break;
    case MCI_CMD_BUFFERSIZE:
        u->buffersize = arg;
        u->pool_init = false;          /* pool size depends on it; redo lazily */
        break;
    case MCI_CMD_RX_ALLOCATE: {
        mci_pool_init(u);
        if (arg >= u->slot_stride) {
            rsp = MCI_RSP_ERR_IVO;
            break;
        }
        int ch = u->selected;
        struct mci_rxchan *r = (ch >= 0 && ch < AGS_MCI_MAX_CHAN) ? &u->rx[ch] : NULL;
        if (!r || r->n >= AGS_MCI_MAX_RX || u->next_slot >= mci_n_slots(u)) {
            rsp = MCI_RSP_ERR_NBF;     /* no available buffers */
            break;
        }
        r->slot[r->n++] = u->next_slot++;
        r->off = (int)arg;             /* frame placement offset, words */
        break;
    }
    case MCI_CMD_TX_ALLOCATE:
        mci_pool_init(u);
        if (u->ntfree >= AGS_MCI_MAX_TX || u->next_slot >= mci_n_slots(u)) {
            rsp = MCI_RSP_ERR_NBF;     /* no available buffers */
            break;
        }
        u->tx_free[u->ntfree++] = u->next_slot++;
        break;
    case MCI_CMD_QUEUE:
        u->queue_limit = arg;
        break;
    case MCI_CMD_SLIMIT:
        u->slimit = arg;
        break;
    case MCI_CMD_INTERRUPT:
        u->intlevel = (uint8_t)arg;
        /* Re-raise any DCD change that predates the handler's registration
         * (e.g. the carrier that came up with the cable at boot). */
        for (int c = 0; c < AGS_MCI_MAX_CHAN; c++)
            if (u->dcd_change[c])
                mci_raise_irq(u);
        break;
    case MCI_CMD_LIGHTS:
        u->lights = (uint8_t)arg;
        break;
    /* Serial applique/clock configuration: stored, and
     * APPLIQUE reads its value back. The FCI controller-level commands
     * (write FCI_CTRLR_ARGUMENT then FCI_CTRLR_CMD) have
     * nothing to switch on a single-controller MCI. */
    case MCI_CMD_APPLIQUE:
        u->applique = arg;
        result = u->applique; have_result = true;
        break;
    case MCI_CMD_CLOCKRATE:
        u->clockrate = arg;
        break;
    case MCI_CMD_CLOCKTYPE:
        u->clocktype = arg;
        break;
    case MCI_CMD_DELAY:
        u->delay = arg;
        break;
    case FCI_CTRLR_CMD:
    case FCI_CTRLR_ARGUMENT:
    case FCI_CMD_CTRLR_SELECT:
        break;                                /* controller level: no switch */
    /* Interface control. The controller's reset enables the selected channel
     * with MCI_CMD_STATUS/MCI_IF_ENABLE and fails the reset unless it comes
     * back Okay; enabling asserts DCD when the
     * cable is there, which is what brings the line protocol up. */
    case MCI_CMD_STATUS: {
        int sel = u->selected;
        bool valid = (sel >= 0 && sel < AGS_MCI_MAX_CHAN);
        switch (arg & 0xFF) {                 /* low byte = operation code */
        case MCI_IF_ENABLE:
            if (valid) {
                u->chan_en[sel] = true;
                if (u->net[sel] && net_connected(u->net[sel])) {
                    u->dcd_change[sel] = true;
                    mci_raise_irq(u);
                }
            }
            break;
        case MCI_IF_DISABLE:    if (valid) u->chan_en[sel] = false; break;
        case MCI_IF_LOOPBACK:   if (valid) u->chan_lb[sel] = true;  break;
        case MCI_IF_NOLOOPBACK: if (valid) u->chan_lb[sel] = false; break;
        default: break;                       /* HDX/DCE/BURST/read-status: accept */
        }
        break;                                /* rsp stays MCI_RSP_OKAY */
    }
    default:
        rsp = MCI_RSP_ERR_CMD;
        break;
    }
    u->regs[R_CMDREG] = (uint8_t)(rsp >> 8);
    u->regs[R_CMDREG + 1] = (uint8_t)rsp;
    if (have_result) {
        u->regs[R_ARGREG] = (uint8_t)(result >> 8);
        u->regs[R_ARGREG + 1] = (uint8_t)result;
    }
    if (have_result)
        LOGD("mci", "unit %d: cmd %u arg %u -> rsp %u result %u",
             unit, cmd, arg, rsp, result);
    else
        LOGD("mci", "unit %d: cmd %u arg %u -> rsp %u", unit, cmd, arg, rsp);
}

static uint8_t mci_read8(void *opaque, uint32_t off);

/* Data-port transfer: one memd word with auto-increment. A 32-bit access
 * arrives as two 16-bit ones at off and off+2 (bus.c), so both halves of
 * readreg/write0reg/write1reg are data-port offsets. */
static uint16_t mci_data_read(struct ags_mci_unit *u)
{
    uint16_t v = u->memd[u->read_ptr & (AGS_MCI_MEMD_WORDS - 1)];
    u->read_ptr = (uint16_t)((u->read_ptr + 1) & (AGS_MCI_MEMD_WORDS - 1));
    return v;
}

static void mci_data_write(struct ags_mci_unit *u, uint16_t *ptr, uint16_t v)
{
    u->memd[*ptr & (AGS_MCI_MEMD_WORDS - 1)] = v;
    *ptr = (uint16_t)((*ptr + 1) & (AGS_MCI_MEMD_WORDS - 1));
}

static uint16_t mci_read16(void *opaque, uint32_t off)
{
    struct ags_mci_unit *u = &units[(intptr_t)opaque];
    if (off == R_READREG || off == R_READREG + 2) /* data port: read + advance */
        return mci_data_read(u);
    if (off >= R_MEMX && off + 1 <= R_MEMX + 3)   /* memxreg: no applique NVRAM */
        return 0xffff;
    if (off + 1 >= AGS_MCI_STRIDE)
        return off < AGS_MCI_STRIDE ? (uint16_t)(mci_read8(opaque, off) << 8 | 0xff) : 0xffff;
    return (uint16_t)(u->regs[off] << 8 | u->regs[off + 1]);
}

static uint8_t mci_read8(void *opaque, uint32_t off)
{
    if (off >= R_MEMX && off < R_MEMX + 4)        /* memxreg: no applique NVRAM */
        return 0xff;
    return off < AGS_MCI_STRIDE ? units[(intptr_t)opaque].regs[off] : 0xff;
}

static void mci_write8(void *opaque, uint32_t off, uint8_t v)
{
    if (off >= R_MEMX && off < R_MEMX + 4)        /* memxreg: no applique NVRAM */
        return;
    if (off < AGS_MCI_STRIDE)
        units[(intptr_t)opaque].regs[off] = v;
}

static void mci_write16(void *opaque, uint32_t off, uint16_t v)
{
    int unit = (intptr_t)opaque;
    struct ags_mci_unit *u = &units[unit];
    if (off == R_CMDREG) {                        /* the command fires here */
        u->regs[off] = (uint8_t)(v >> 8);
        u->regs[off + 1] = (uint8_t)v;
        mci_run_command(unit);
        return;
    }
    if (off == R_WRITE0 || off == R_WRITE0 + 2) {
        mci_data_write(u, &u->write0_ptr, v);
        return;
    }
    if (off == R_WRITE1 || off == R_WRITE1 + 2) {
        mci_data_write(u, &u->write1_ptr, v);
        return;
    }
    if (off + 1 >= AGS_MCI_STRIDE)
        return;
    if (off >= R_MEMX && off + 1 <= R_MEMX + 3)   /* memxreg: no applique NVRAM */
        return;
    u->regs[off] = (uint8_t)(v >> 8);
    u->regs[off + 1] = (uint8_t)v;
}

const io_region *ags_mci_region(int unit, int n_serial)
{
    if (unit < 0 || unit >= AGS_MCI_UNITS)
        return NULL;
    if (!regions_inited) {
        for (int i = 0; i < AGS_MCI_UNITS; i++) {
            regions[i].name = "ags-mci";
            regions[i].base = AGS_MCI_BASE + (uint32_t)i * AGS_MCI_STRIDE;
            regions[i].size = AGS_MCI_STRIDE;
            regions[i].opaque = (void *)(intptr_t)i;
            regions[i].read8 = mci_read8;
            regions[i].read16 = mci_read16;
            regions[i].write8 = mci_write8;
            regions[i].write16 = mci_write16;
            regions[i].peek_mem = units[i].regs;
        }
        regions_inited = true;
    }
    struct ags_mci_unit *u = &units[unit];
    u->fitted = true;
    u->n_serial = n_serial;
    u->n_serial = n_serial;
    u->n_ether = 0;
    /* CSC-MCI family identification (MCI_HARDWARE=1); the high byte
     * is what the controller's identification compares. Memory sizes are
     * reference values (128 KiB buffer / 4 KiB cache) in words, to be
     * confirmed against the guest's memory test. */
    u->hw_version = (MCI_HARDWARE << 8) | 0x00;
    u->sw_version = 0x0100;
    u->capability = MCI_CAP_SPEED;
    u->mema_size = AGS_MCI_MEMA_WORDS;
    u->memd_size = AGS_MCI_MEMD_WORDS;
    u->overhead = MCI_OVERHEAD_WORDS;
    mci_reset_unit(u);
    LOGI("mci", "CSC-MCI unit %d at %08x: %d serial channel%s", unit,
         (int)(AGS_MCI_BASE + (uint32_t)unit * AGS_MCI_STRIDE), n_serial,
         n_serial == 1 ? "" : "s");
    return &regions[unit];
}

void ags_mci_set_ethernet(int unit, int n_ether, const uint8_t mac[6])
{
    if (unit < 0 || unit >= AGS_MCI_UNITS || !units[unit].fitted)
        return;
    struct ags_mci_unit *u = &units[unit];
    if (n_ether < 0 || n_ether > AGS_MCI_MAX_CHAN - u->n_serial)
        return;
    u->n_ether = n_ether;
    for (int i = 0; i < n_ether; i++) {
        uint8_t *m = u->mac[u->n_serial + i];
        memcpy(m, mac, 6);
        m[5] = (uint8_t)(mac[5] + i);
        LOGI("mci", "CSC-MCI unit %d: Ethernet channel %d, address "
             "%02x:%02x:%02x:%02x:%02x:%02x", unit, u->n_serial + i,
             m[0], m[1], m[2], m[3], m[4], m[5]);
    }
}

void ags_mci_reset(void)
{
    for (int i = 0; i < AGS_MCI_UNITS; i++)
        if (units[i].fitted)
            mci_reset_unit(&units[i]);
}

void ags_mci_attach(int unit, int chan, netdev *n)
{
    if (unit < 0 || unit >= AGS_MCI_UNITS || !units[unit].fitted)
        return;
    if (chan < 0 || chan >= AGS_MCI_MAX_CHAN)
        return;
    struct ags_mci_unit *u = &units[unit];
    bool changed = net_connected(u->net[chan]) != net_connected(n);
    u->net[chan] = n;
    if (changed) {
        u->dcd_change[chan] = true;
        mci_raise_irq(u);
    }
}

void ags_mci_poll(void)
{
    for (int unit = 0; unit < AGS_MCI_UNITS; unit++) {
        struct ags_mci_unit *u = &units[unit];
        if (!u->fitted)
            continue;
        for (int ch = 0; ch < mci_n_chan(u) && ch < AGS_MCI_MAX_CHAN; ch++) {
            netdev *n = u->net[ch];
            if (!n || !net_connected(n) || u->chan_lb[ch])
                continue;                      /* loopback echoes at transmit */
            uint8_t buf[AGS_MCI_MAX_FRAME];
            for (int k = 0; k < 8; k++) {      /* drain, like hd64570_poll_rx */
                ssize_t len = net_recv(n, buf, sizeof buf);
                if (len <= 0)
                    break;
                mci_rx_deliver(u, ch, buf, (int)len);
            }
        }
    }
}

void ags_mci_state(state *s)
{
    for (unsigned i = 0; i < AGS_MCI_UNITS; i++)
        if (units[i].fitted) {
            char tag[16];
            struct mci_ctl ctl;
            snprintf(tag, sizeof tag, "agsmci%u", i);
            state_field(s, tag, units[i].regs, sizeof units[i].regs);
            snprintf(tag, sizeof tag, "agsmcid%u", i);
            state_field(s, tag, units[i].memd, sizeof units[i].memd);
            snprintf(tag, sizeof tag, "agsmcia%u", i);
            state_field(s, tag, units[i].mema, sizeof units[i].mema);
            mci_ctl_save(&ctl, &units[i]);
            snprintf(tag, sizeof tag, "agsmcic%u", i);
            state_field(s, tag, &ctl, sizeof ctl);
            if (units[i].n_ether) {   /* serial-only snapshots are unchanged */
                snprintf(tag, sizeof tag, "agsmcif%u", i);
                state_field(s, tag, units[i].af, sizeof units[i].af);
                snprintf(tag, sizeof tag, "agsmcip%u", i);
                state_field(s, tag, &units[i].af_ptr, sizeof units[i].af_ptr);
            }
            if (state_loading(s))     /* check pass leaves the unit untouched */
                mci_ctl_load(&units[i], &ctl);
        }
}

void ags_mci_info(FILE *fp)
{
    for (int i = 0; i < AGS_MCI_UNITS; i++)
        if (units[i].fitted) {
            fprintf(fp, "ags-mci: unit %d at %08x, %d serial and %d "
                    "Ethernet channels, hw %04x sw %04x\n", i,
                    (int)(AGS_MCI_BASE + (uint32_t)i * AGS_MCI_STRIDE),
                    units[i].n_serial, units[i].n_ether, units[i].hw_version, units[i].sw_version);
            for (int c = 0; c < mci_n_chan(&units[i]) && c < AGS_MCI_MAX_CHAN; c++)
                fprintf(fp, "  channel %d: %s%s\n", c,
                        net_describe(units[i].net[c]),
                        units[i].chan_lb[c] ? " (loopback)" : "");
        }
}
