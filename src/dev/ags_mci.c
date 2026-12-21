/* AGS CSC-MCI synchronous serial controller: one 0x40-byte register
 * file per Multibus I/O unit, command/argument protocol over cmdreg/argreg.
 *
 * Modelled here (identification level only): the presence probe (a read of
 * offset 0), MCI_CMD_VERSION identity (the high byte of the hardware
 * version must be MCI_HARDWARE=1 or 2 for an SCI card),
 * MCI_CMD_RESET, MCI_CMD_MEMSIZE, MCI_CMD_SELECT channel enumeration
 * (MCI_TYPE_SERIAL=1) and MCI_CMD_CAPABILITY. The RX/TX data path, buffer
 * ownership and interrupts are a later stage; commands
 * beyond this set are logged and answered MCI_RSP_ERR_CMD rather than faked.
 *
 * Register layout, byte offsets:
 *   0x00 cmdreg  0x02 argreg  0x04 readreg  0x08 write0reg  0x0C write1reg
 *   0x10 rxstatus 0x12 rxlength 0x14 rxtype 0x16 rxsrbinfo  0x18 memxreg
 *   0x1C asr 0x20 largreg 0x24 rw_key 0x26 rw_cache 0x28 asr0 0x2C.. reg22-31
 * Command flow: write argreg, write cmdreg (runs the command), read
 * argreg (result) and/or cmdreg (response code). */
#include <string.h>
#include "ags_mci.h"
#include "../common.h"

enum { R_CMDREG = 0x00, R_ARGREG = 0x02, R_READREG = 0x04, R_WRITE0 = 0x08,
       R_WRITE1 = 0x0C, R_RXSTATUS = 0x10, R_RXLENGTH = 0x12, R_RXTYPE = 0x14,
       R_RXSRBINFO = 0x16, R_MEMX = 0x18, R_ASR = 0x1C, R_LARGREG = 0x20,
       R_RW_KEY = 0x24, R_RW_CACHE = 0x26, R_ASR0 = 0x28 };

/* Command codes. */
enum { MCI_CMD_VERSION = 0, MCI_CMD_RESET = 1, MCI_CMD_MEMSIZE = 2,
       MCI_CMD_SELECT = 3, MCI_CMD_MEMD_SELECT = 4, MCI_CMD_INTERRUPT = 12,
       MCI_CMD_CAPABILITY = 17, MCI_CMD_MEMA_READ = 18, MCI_CMD_MEMA_WRITE = 19,
       MCI_CMD_MEMA_SELECT = 20, MCI_CMD_OVERHEAD = 21, MCI_CMD_BUFFERSIZE = 22,
       MCI_CMD_TX_ALLOCATE = 23, MCI_CMD_LIGHTS = 24, MCI_CMD_STATUS = 32,
       MCI_CMD_RX_ALLOCATE = 41, MCI_CMD_QUEUE = 46, MCI_CMD_SLIMIT = 47,
       FCI_CMD_CTRLR_SELECT = 0x8000 };
/* VERSION / MEMSIZE arguments and the response codes. */
enum { MCI_SW_VERSION = 0, MCI_HW_VERSION = 1, MCI_MEMSIZE_MEMA = 0,
       MCI_MEMSIZE_MEMD = 1 };
enum { MCI_RSP_OKAY = 0x0000, MCI_RSP_ERR_ILR = 0x8001, MCI_RSP_ERR_UNIT = 0x8003,
       MCI_RSP_ERR_FNV = 0x8005, MCI_RSP_ERR_NBF = 0x8007, MCI_RSP_ERR_CMD = 0x8008 };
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
#define AGS_MCI_MAX_CHAN 8   /* per-channel line state; a csc-mci uses 2 */

struct ags_mci_unit {
    bool     fitted;
    int      n_serial;          /* synchronous serial channels (CSC-2T: 2) */
    uint8_t  regs[AGS_MCI_STRIDE];
    uint16_t hw_version, sw_version, capability, mema_size, memd_size;
    /* Controller buffer memory (checked by the memory test): memd is
     * the main buffer memory reached through the write0reg/readreg data ports
     * after MEMD_SELECT, mema the cache reached through the MEMA_* commands. */
    uint16_t memd[AGS_MCI_MEMD_WORDS];
    uint16_t mema[AGS_MCI_MEMA_WORDS];
    uint16_t memd_ptr, mema_ptr;   /* address set by MEMD_SELECT/MEMA_SELECT */
    /* Buffer pool carved with RX_ALLOCATE/TX_ALLOCATE:
     * overhead + buffersize words per buffer, free_buffers left in memd. */
    uint16_t overhead, buffersize;
    int      free_buffers;
    bool     pool_init;
    uint16_t queue_limit, slimit;  /* QUEUE / SLIMIT per selected channel */
    uint8_t  intlevel, lights;     /* INTERRUPT / LIGHTS */
    /* Per-channel line state set by FCI_CMD_STATUS on the selected channel. */
    int      selected;             /* channel last SELECTed */
    bool     chan_en[AGS_MCI_MAX_CHAN];
    bool     chan_lb[AGS_MCI_MAX_CHAN];
};

/* Snapshot block for the per-unit runtime control state. Packed (no padding)
 * so the record is byte-identical on save and load. The model constants
 * (hw/sw version, capability, memory sizes, overhead base, n_serial) are
 * re-derived from the card model when the unit is fitted and are not saved;
 * the pointers, pool and per-channel settings are runtime state and are. */
struct mci_ctl {
    uint16_t memd_ptr, mema_ptr;
    uint16_t buffersize;
    uint32_t free_buffers;
    uint8_t  pool_init;
    uint16_t queue_limit, slimit;
    uint8_t  intlevel, lights;
    int32_t  selected;
    uint8_t  chan_en[AGS_MCI_MAX_CHAN];
    uint8_t  chan_lb[AGS_MCI_MAX_CHAN];
} __attribute__((packed));

static void mci_ctl_save(struct mci_ctl *c, const struct ags_mci_unit *u)
{
    c->memd_ptr = u->memd_ptr;
    c->mema_ptr = u->mema_ptr;
    c->buffersize = u->buffersize;
    c->free_buffers = (uint32_t)u->free_buffers;
    c->pool_init = u->pool_init ? 1 : 0;
    c->queue_limit = u->queue_limit;
    c->slimit = u->slimit;
    c->intlevel = u->intlevel;
    c->lights = u->lights;
    c->selected = u->selected;
    for (int i = 0; i < AGS_MCI_MAX_CHAN; i++) {
        c->chan_en[i] = u->chan_en[i] ? 1 : 0;
        c->chan_lb[i] = u->chan_lb[i] ? 1 : 0;
    }
}

static void mci_ctl_load(struct ags_mci_unit *u, const struct mci_ctl *c)
{
    u->memd_ptr = c->memd_ptr;
    u->mema_ptr = c->mema_ptr;
    u->buffersize = c->buffersize;
    u->free_buffers = (int)c->free_buffers;
    u->pool_init = c->pool_init != 0;
    u->queue_limit = c->queue_limit;
    u->slimit = c->slimit;
    u->intlevel = c->intlevel;
    u->lights = c->lights;
    u->selected = c->selected;
    for (int i = 0; i < AGS_MCI_MAX_CHAN; i++) {
        u->chan_en[i] = c->chan_en[i] != 0;
        u->chan_lb[i] = c->chan_lb[i] != 0;
    }
}

static struct ags_mci_unit units[AGS_MCI_UNITS];
static io_region regions[AGS_MCI_UNITS];
static bool regions_inited;

static void mci_reset_unit(struct ags_mci_unit *u)
{
    memset(u->regs, 0, sizeof u->regs);
    u->memd_ptr = u->mema_ptr = 0;
    u->pool_init = false;
    u->free_buffers = 0;
    u->buffersize = 0;
    u->queue_limit = u->slimit = 0;
    u->intlevel = u->lights = 0;
    u->selected = 0;
    memset(u->chan_en, 0, sizeof u->chan_en);
    memset(u->chan_lb, 0, sizeof u->chan_lb);
}

/* Size the buffer pool: memd words divided by the
 * per-buffer (overhead + buffersize), so the RX/TX allocations
 * all succeed. Computed
 * lazily, once BUFFERSIZE has been set; RESET clears pool_init to redo it. */
static void mci_pool_init(struct ags_mci_unit *u)
{
    if (u->pool_init)
        return;
    u->pool_init = true;
    int denom = (int)u->overhead + (int)u->buffersize;
    u->free_buffers = denom > 0 ? (int)(u->memd_size / (uint16_t)denom) : 0;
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
        if ((int)arg < u->n_serial) {
            u->selected = (int)arg;           /* STATUS/QUEUE etc. act on it */
            result = MCI_TYPE_SERIAL; have_result = true;
        } else rsp = MCI_RSP_ERR_UNIT;        /* channel beyond the card */
        break;
    case MCI_CMD_CAPABILITY:
        result = u->capability; have_result = true;
        break;
    /* Buffer memory access (the memory test). MEMD_SELECT points the
     * write0reg/readreg data ports at memd; the MEMA_* commands move mema
     * through argreg. Pointers are masked so a stray address cannot run off
     * the array. */
    case MCI_CMD_MEMD_SELECT:
        u->memd_ptr = (uint16_t)(arg & (AGS_MCI_MEMD_WORDS - 1));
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
    /* Buffer setup. */
    case MCI_CMD_OVERHEAD:
        result = u->overhead; have_result = true;
        break;
    case MCI_CMD_BUFFERSIZE:
        u->buffersize = arg;
        u->pool_init = false;          /* pool size depends on it; redo lazily */
        break;
    case MCI_CMD_RX_ALLOCATE:
    case MCI_CMD_TX_ALLOCATE:
        mci_pool_init(u);
        if (u->free_buffers > 0)
            u->free_buffers--;
        else
            rsp = MCI_RSP_ERR_NBF;     /* no available buffers */
        break;
    case MCI_CMD_QUEUE:
        u->queue_limit = arg;
        break;
    case MCI_CMD_SLIMIT:
        u->slimit = arg;
        break;
    case MCI_CMD_INTERRUPT:
        u->intlevel = (uint8_t)arg;
        break;
    case MCI_CMD_LIGHTS:
        u->lights = (uint8_t)arg;
        break;
    /* Interface control + controller select. The controller's reset enables the
     * selected channel with MCI_CMD_STATUS/MCI_IF_ENABLE and fails the reset
     * unless it comes back Okay; the interface grab needs
     * FCI_CMD_CTRLR_SELECT to be Okay before it grabs the interface. */
    case FCI_CMD_CTRLR_SELECT:
        break;                                /* single-controller MCI: no switch */
    case MCI_CMD_STATUS: {
        int sel = u->selected;
        bool valid = (sel >= 0 && sel < AGS_MCI_MAX_CHAN);
        switch (arg & 0xFF) {                 /* low byte = operation code */
        case MCI_IF_ENABLE:     if (valid) u->chan_en[sel] = true;  break;
        case MCI_IF_DISABLE:    if (valid) u->chan_en[sel] = false; break;
        case MCI_IF_LOOPBACK:   if (valid) u->chan_lb[sel] = true;  break;
        case MCI_IF_NOLOOPBACK: if (valid) u->chan_lb[sel] = false; break;
        default: break;                       /* HDX/DCE/BURST/read-status: accept */
        }
        break;                                /* rsp stays MCI_RSP_OKAY */
    }
    default:
        LOGD("mci", "unit %d: unimplemented command %u (arg %u)", unit, cmd, arg);
        rsp = MCI_RSP_ERR_CMD;
        break;
    }
    u->regs[R_CMDREG] = (uint8_t)(rsp >> 8);
    u->regs[R_CMDREG + 1] = (uint8_t)rsp;
    if (have_result) {
        u->regs[R_ARGREG] = (uint8_t)(result >> 8);
        u->regs[R_ARGREG + 1] = (uint8_t)result;
    }
}

static uint8_t mci_read8(void *opaque, uint32_t off);

static uint16_t mci_read16(void *opaque, uint32_t off)
{
    struct ags_mci_unit *u = &units[(intptr_t)opaque];
    if (off == R_READREG) {                       /* memd data port: read + advance */
        uint16_t v = u->memd[u->memd_ptr];
        u->memd_ptr = (uint16_t)((u->memd_ptr + 1) & (AGS_MCI_MEMD_WORDS - 1));
        return v;
    }
    if (off + 1 >= AGS_MCI_STRIDE)
        return off < AGS_MCI_STRIDE ? (uint16_t)(mci_read8(opaque, off) << 8 | 0xff) : 0xffff;
    return (uint16_t)(u->regs[off] << 8 | u->regs[off + 1]);
}

static uint8_t mci_read8(void *opaque, uint32_t off)
{
    return off < AGS_MCI_STRIDE ? units[(intptr_t)opaque].regs[off] : 0xff;
}

static void mci_write8(void *opaque, uint32_t off, uint8_t v)
{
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
    if (off == R_WRITE0) {                        /* memd data port: write + advance */
        u->memd[u->memd_ptr] = v;
        u->memd_ptr = (uint16_t)((u->memd_ptr + 1) & (AGS_MCI_MEMD_WORDS - 1));
        return;
    }
    if (off + 1 >= AGS_MCI_STRIDE)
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

void ags_mci_reset(void)
{
    for (int i = 0; i < AGS_MCI_UNITS; i++)
        if (units[i].fitted)
            mci_reset_unit(&units[i]);
}

void ags_mci_state(state *s)
{
    for (int i = 0; i < AGS_MCI_UNITS; i++)
        if (units[i].fitted) {
            char tag[16];
            struct mci_ctl ctl;
            snprintf(tag, sizeof tag, "agsmci%d", i);
            state_field(s, tag, units[i].regs, sizeof units[i].regs);
            snprintf(tag, sizeof tag, "agsmcid%d", i);
            state_field(s, tag, units[i].memd, sizeof units[i].memd);
            snprintf(tag, sizeof tag, "agsmcia%d", i);
            state_field(s, tag, units[i].mema, sizeof units[i].mema);
            mci_ctl_save(&ctl, &units[i]);
            snprintf(tag, sizeof tag, "agsmcic%d", i);
            state_field(s, tag, &ctl, sizeof ctl);
            if (state_loading(s))     /* check pass leaves the unit untouched */
                mci_ctl_load(&units[i], &ctl);
        }
}

void ags_mci_info(FILE *fp)
{
    for (int i = 0; i < AGS_MCI_UNITS; i++)
        if (units[i].fitted)
            fprintf(fp, "ags-mci: unit %d at %08x, %d serial channels, "
                    "hw %04x sw %04x\n", i,
                    (int)(AGS_MCI_BASE + (uint32_t)i * AGS_MCI_STRIDE),
                    units[i].n_serial, units[i].hw_version, units[i].sw_version);
}