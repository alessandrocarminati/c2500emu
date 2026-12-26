/*
 * Configuration EEPROM: Xicor X28C256 (32K x 8) at 0x02000000.
 *
 * The chip accepts a 64-location page load before polling for completion;
 * the boot ROM writes the configuration register the same way.
 *
 * Chip behaviour modelled:
 *  - Byte/page write: a write latches the byte into the page buffer of its
 *    64-byte page and opens the byte-load window. Further writes to the same
 *    page within tBLC (100 us) extend it. When the window closes, or the
 *    host reads the chip, the internal write cycle starts and lasts tWC
 *    (5 ms). IOS waits for a timer tick, writes up to 64 bytes in a tight
 *    loop, then polls the last one.
 *  - During the write cycle reads return DATA polling status: I/O7 is the
 *    complement of the last byte written and I/O6 toggles on every read.
 *    Writes are ignored.
 *  - A write to another page while bytes are loaded is out of spec; it is
 *    logged and the loaded bytes are programmed at once.
 *  - Software data protection (AA/55/A0) is not modelled: neither the ROM
 *    nor IOS uses it.
 *
 * The chip is non-volatile: with a backing file, each completed write
 * cycle is written to the file at once, so the file is always the chip's
 * contents. A new file starts erased (0xFF).
 *
 * Layout used by the boot ROM and IOS:
 *   0x0000  0x1315 configuration register magic
 *   0x0002  configuration register (virtual 16-bit)
 *   0x0004  0xF0A5 configuration magic
 *   0x0006  IOS nvtype header (magic 0xABCD, version, checksum, ...)
 */
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "nvram.h"
#include "../state.h"

#define PAGE        64u
#define CONFREG_MAGIC 0x1315
#define CONFIG_MAGIC  0xF0A5
#define NV_MAGIC      0xABCD

enum { IDLE, LOADING, PROGRAMMING };

typedef struct nvram_img {
    uint8_t  mem[NVRAM_SIZE_MAX];  /* 128 KB array; nvram_size bytes are active */
    uint8_t  buf[PAGE];       /* page buffer */
    uint64_t loaded;          /* bit i: buf[i] holds a byte to program */
    uint32_t page;            /* page base offset */
    int      st;
    uint64_t last_write;      /* cycle of the last byte load */
    uint64_t done_at;         /* end of the write cycle */
    uint8_t  last_byte;       /* for DATA polling */
    uint8_t  toggle;
    uint64_t pages_written;
} nvram_img_t;

static nvram_img_t e;
/* Active chip size: the 2500/AGS X28C256 is 32 KB; the 4000 raises it to
 * 128 KB via nvram_set_immediate(). The region size, the backing-file size
 * and the 16-bit wraps all follow it. */
static uint32_t nvram_size = NVRAM_SIZE;

static uint64_t (*now)(void);
static uint64_t t_blc, t_wc;  /* in CPU cycles */
static FILE    *file;
static const char *file_path;
/* The 4000's NVRAM driver stores configuration bytes with plain stores and
 * reads them back without polling for write completion (sys/src-68-c4000/
 * xx_nv.c), so the X28C256 write-cycle model below would return the
 * data-polling status of a byte the firmware has just written.  With
 * immediate mode (4000 only) a write lands in the array and the file at once
 * and a read always returns stored data.  A fixed property of the platform,
 * not device state: kept out of the snapshotted struct e. */
static bool immediate;

static void persist(uint32_t off, uint32_t len)
{
    if (!file)
        return;
    if (fseek(file, (long)off, SEEK_SET) != 0 ||
        fwrite(&e.mem[off], 1, len, file) != len || fflush(file) != 0) {
        LOGE("nvram", "%s: write failed; further changes stay in memory", file_path);
        fclose(file);
        file = NULL;
    }
}

static void commit(void)
{
    for (unsigned i = 0; i < PAGE; i++)
        if (e.loaded >> i & 1)
            e.mem[e.page + i] = e.buf[i];
    persist(e.page, PAGE);
    e.loaded = 0;
    e.st = IDLE;
    e.pages_written++;
}

static void start_cycle(uint64_t t)
{
    e.st = PROGRAMMING;
    e.done_at = t + t_wc;
}

static void advance(uint64_t t)
{
    if (e.st == LOADING && t - e.last_write >= t_blc)
        start_cycle(e.last_write + t_blc);
    if (e.st == PROGRAMMING && t >= e.done_at)
        commit();
}

static uint8_t nv_read8(void *o, uint32_t off)
{
    (void)o;
    if (immediate)                  /* no write cycle: stored data is final */
        return e.mem[off];
    uint64_t t = now();
    advance(t);
    if (e.st == LOADING)          /* a read ends the byte-load window */
        start_cycle(t);
    if (e.st == PROGRAMMING) {
        e.toggle ^= 0x40;
        return (uint8_t)((~e.last_byte & 0x80) | e.toggle | (e.mem[off] & 0x3f));
    }
    return e.mem[off];
}

static void nv_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    if (immediate) {                /* no page buffer, no write cycle */
        e.mem[off] = v;
        persist(off, 1);
        return;
    }
    uint64_t t = now();
    advance(t);
    if (e.st == PROGRAMMING) {
        LOGD("nvram", "write %04x <- %02x during the write cycle: ignored", off, v);
        return;
    }
    uint32_t page = off & ~(PAGE - 1);
    if (e.st == LOADING && page != e.page) {
        LOGW("nvram", "write %04x crosses from page %04x while loading: programming it now",
             off, e.page);
        commit();
    }
    if (e.st == IDLE) {
        e.st = LOADING;
        e.page = page;
        e.loaded = 0;
    }
    e.buf[off - page] = v;
    e.loaded |= 1ull << (off - page);
    e.last_write = t;
    e.last_byte = v;
}

/* 16-bit accesses: the 68030 splits them into two byte cycles (8-bit port) */
static uint16_t nv_read16(void *o, uint32_t off)
{
    uint8_t hi = nv_read8(o, off);
    return (uint16_t)(hi << 8 | nv_read8(o, (off + 1) % nvram_size));
}

static void nv_write16(void *o, uint32_t off, uint16_t v)
{
    nv_write8(o, off, (uint8_t)(v >> 8));
    nv_write8(o, (off + 1) % nvram_size, (uint8_t)v);
}

static io_region region = {
    .name = "nvram", .base = NVRAM_BASE, .size = NVRAM_SIZE,
    .read8 = nv_read8, .write8 = nv_write8,
    .read16 = nv_read16, .write16 = nv_write16,
    .peek_mem = e.mem,
};

void nvram_init(uint64_t (*clock)(void), uint32_t cpu_hz)
{
    memset(&e, 0, sizeof e);
    memset(e.mem, 0xff, sizeof e.mem);   /* erased */
    now = clock;
    t_blc = cpu_hz / 10000;               /* 100 us */
    t_wc = cpu_hz / 200;                  /* 5 ms */
}

/* The 4000's configuration NVRAM (see the comment on `immediate`): writes take
 * effect immediately, and the chip is 128 KB rather than the 2500/AGS 32 KB.
 * The 2500 keeps the polled 32 KB X28C256 model; only the 4000 calls this. */
void nvram_set_immediate(void)
{
    immediate = true;
    nvram_size = NVRAM_SIZE_MAX;   /* the 4000's chip is 128 KB */
    region.size = NVRAM_SIZE_MAX;
}

const io_region *nvram_region(void) { return &region; }

int nvram_open(const char *path, bool readonly)
{
    FILE *f = fopen(path, readonly ? "rb" : "r+b");
    bool created = false;
    if (!f && !readonly) {
        f = fopen(path, "w+b");
        created = true;
    }
    if (!f)
        return -1;
    size_t n = created ? 0 : fread(e.mem, 1, nvram_size, f);
    if (!created && n < nvram_size)
        LOGW("nvram", "%s is %zu bytes, expected %u; the rest reads as erased (ff)",
             path, n, nvram_size);
    file_path = path;
    if (readonly) {
        fclose(f);
        LOGI("nvram", "%s: read-only, EEPROM writes are not saved", path);
        return 0;
    }
    file = f;
    if (created || n < nvram_size)
        persist(0, nvram_size);
    LOGI("nvram", "%s: %s, EEPROM writes are saved as they complete",
         path, created ? "created (erased)" : "loaded");
    return 0;
}

void nvram_step(void)
{
    if (e.st != IDLE)
        advance(now());
}

bool nvram_busy(void) { return e.st != IDLE; }

void nvram_close(void)
{
    if (e.st != IDLE)     /* power off mid-cycle: let the cycle finish */
        commit();
    if (file)
        fclose(file);
    file = NULL;
}

int nvram_confreg(void)
{
    if ((e.mem[0] << 8 | e.mem[1]) != CONFREG_MAGIC)
        return -1;
    return e.mem[2] << 8 | e.mem[3];
}

void nvram_set_confreg(uint16_t value)
{
    e.mem[0] = CONFREG_MAGIC >> 8;
    e.mem[1] = CONFREG_MAGIC & 0xff;
    e.mem[2] = (uint8_t)(value >> 8);
    e.mem[3] = (uint8_t)value;
    persist(0, 4);
}

void nvram_info(FILE *fp)
{
    static const char *st[] = { "idle", "loading page", "write cycle" };
    int cr = nvram_confreg();
    fprintf(fp, "nvram: X28C256, %s%s, %s",
            file ? file_path : "no file", file ? "" : " (changes lost on exit)", st[e.st]);
    if (e.st != IDLE)
        fprintf(fp, " %04x", e.page);
    fprintf(fp, ", %llu pages written\n", (unsigned long long)e.pages_written);
    if (cr >= 0)
        fprintf(fp, "       confreg 0x%04x", cr);
    else
        fprintf(fp, "       confreg not set (ROM default 0x0101)");
    uint16_t cm = (uint16_t)(e.mem[4] << 8 | e.mem[5]);
    uint16_t nm = (uint16_t)(e.mem[6] << 8 | e.mem[7]);
    if (cm == CONFIG_MAGIC && nm == NV_MAGIC) {
        /* nvtype at 6: magic, version, checksum, system_version, textbase,
         * textptr, textsize (at 0x16) */
        uint32_t size = (uint32_t)e.mem[22] << 24 | e.mem[23] << 16 | e.mem[24] << 8 | e.mem[25];
        fprintf(fp, ", configuration %u bytes (version %u, written by IOS %u.%u)\n", size,
                e.mem[8] << 8 | e.mem[9], e.mem[12], e.mem[13]);
    } else {
        fprintf(fp, ", no saved configuration\n");
    }
}

void nvram_state(state *s)
{
    if (nvram_size == NVRAM_SIZE_MAX) {
        /* the 4000: the whole 128 KB chip plus the control state */
        state_field(s, "nvram", &e, sizeof e);
    } else {
        /* 2500/AGS: keep the historical record -- the 32 KB chip followed by
         * the control state -- so snapshots saved before the 4000 grew to
         * 128 KB still load (a size mismatch on load is fatal). The record
         * lives in a separate blob; on load, split it back into the device
         * (state_field restores through the pointer it is given). */
        enum { CTRL = sizeof e - offsetof(nvram_img_t, buf) };
        static uint8_t blob[NVRAM_SIZE + CTRL];
        if (state_loading(s)) {
            state_field(s, "nvram", blob, NVRAM_SIZE + CTRL);  /* record -> blob */
            memcpy(e.mem, blob, NVRAM_SIZE);
            memcpy((uint8_t *)&e + offsetof(nvram_img_t, buf), blob + NVRAM_SIZE,
                   CTRL);
        } else {
            /* save (or check): blob is the record, so fill it before */
            memcpy(blob, e.mem, NVRAM_SIZE);
            memcpy(blob + NVRAM_SIZE, (const uint8_t *)&e + offsetof(nvram_img_t, buf),
                   CTRL);
            state_field(s, "nvram", blob, NVRAM_SIZE + CTRL);
        }
    }
    /* the file is the chip: keep it equal to the (possibly restored) array */
    persist(0, nvram_size);
}
