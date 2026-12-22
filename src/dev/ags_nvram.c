/*
 * AGS Multibus NVRAM card: 64 KB of non-volatile RAM at the NVRAM base
 * 0x020B0000, Multibus memory window offset 0xB0000.
 *
 * Battery-backed NV RAM, not the 2500's X28C256 EEPROM: reads and writes take
 * effect immediately -- no page-write timing, no DATA polling. The IOS sizes
 * the card by probing the base at offsets 0,2,4,... (a read that traps the bus error)
 * until an access fails, then reads and writes an nvtype configuration
 * structure (magic + checksum) there.
 *
 * The card is fitted by --card nvram@0 (the AGS fits only declared cards).
 * With a backing file (--nvram, reused from the 2500) each write is persisted
 * at once, so the configuration survives a restart; a new or missing file
 * starts erased (0xFF). Being non-volatile its contents are kept across a
 * soft reset, and a snapshot round-trips them.
 */
#include <stdio.h>
#include <string.h>
#include "ags_nvram.h"
#include "../common.h"
#include "../state.h"

static struct {
    uint8_t  mem[AGS_NVRAM_SIZE];
    uint64_t writes;
} n;

static FILE       *file;
static const char *file_path;

static void persist(uint32_t off, uint32_t len)
{
    if (!file)
        return;
    if (fseek(file, (long)off, SEEK_SET) != 0 ||
        fwrite(&n.mem[off], 1, len, file) != len || fflush(file) != 0) {
        LOGE("ags-nvram", "%s: write failed; further changes stay in memory",
             file_path);
        fclose(file);
        file = NULL;
    }
}

static uint8_t nv_read8(void *o, uint32_t off)
{
    (void)o;
    return n.mem[off];
}

static void nv_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    n.mem[off] = v;
    n.writes++;
    persist(off, 1);
}

/* big-endian, as the 68020 sees memory-mapped data. The IOS only ever touches
 * the config at the start of the card, so a word access that would index past
 * it (a debug poke at the last byte, or a longword the bus splits at the card
 * edge) is confined to what is in bounds: the missing byte reads as erased and
 * a write to it is dropped. */
static uint16_t nv_read16(void *o, uint32_t off)
{
    (void)o;
    if (off >= AGS_NVRAM_SIZE)
        return 0xffff;                              /* past the card: erased */
    if (off + 1 >= AGS_NVRAM_SIZE)
        return (uint16_t)(n.mem[off] << 8 | 0xff);  /* last byte only */
    return (uint16_t)(n.mem[off] << 8 | n.mem[off + 1]);
}

static void nv_write16(void *o, uint32_t off, uint16_t v)
{
    (void)o;
    if (off >= AGS_NVRAM_SIZE)
        return;                                     /* past the card: drop */
    n.mem[off] = (uint8_t)(v >> 8);
    if (off + 1 < AGS_NVRAM_SIZE)
        n.mem[off + 1] = (uint8_t)v;
    n.writes++;
    persist(off, off + 1 < AGS_NVRAM_SIZE ? 2u : 1u);
}

static const io_region region = {
    .name = "ags-nvram", .base = AGS_NVRAM_BASE, .size = AGS_NVRAM_SIZE,
    .read8 = nv_read8, .write8 = nv_write8,
    .read16 = nv_read16, .write16 = nv_write16,
    .peek_mem = n.mem,
};

const io_region *ags_nvram_region(void) { return &region; }

void ags_nvram_init(void)
{
    memset(&n, 0, sizeof n);
    memset(n.mem, 0xff, sizeof n.mem);   /* erased */
}

int ags_nvram_open(const char *path, bool readonly)
{
    FILE *f = fopen(path, readonly ? "rb" : "r+b");
    bool created = false;
    if (!f && !readonly) {
        f = fopen(path, "w+b");
        created = true;
    }
    if (!f)
        return -1;
    size_t got = created ? 0 : fread(n.mem, 1, sizeof n.mem, f);
    if (!created && got < sizeof n.mem)
        LOGW("ags-nvram", "%s is %zu bytes, expected %u; the rest reads as erased (ff)",
             path, got, AGS_NVRAM_SIZE);
    file_path = path;
    if (readonly) {
        fclose(f);
        LOGI("ags-nvram", "%s: read-only, card writes are not saved", path);
        return 0;
    }
    file = f;
    if (created || got < sizeof n.mem)
        persist(0, AGS_NVRAM_SIZE);
    LOGI("ags-nvram", "%s: %s, card writes are saved as they happen",
         path, created ? "created (erased)" : "loaded");
    return 0;
}

void ags_nvram_close(void)
{
    if (file) {
        fclose(file);
        file = NULL;
    }
}

void ags_nvram_info(FILE *fp)
{
    fprintf(fp, "ags-nvram: Multibus NVRAM card, %s%s, %llu writes\n",
            file ? file_path : "no file", file ? "" : " (changes lost on exit)",
            (unsigned long long)n.writes);
}

void ags_nvram_state(state *s)
{
    state_field(s, "agsnvram", &n, sizeof n);
    /* the file is the card: keep it equal to the (possibly restored) array */
    persist(0, AGS_NVRAM_SIZE);
}