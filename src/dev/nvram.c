/*
 * Configuration NVRAM, ported from legacy/nvram.pas. Plain byte-addressed
 * memory; the configuration register is stored at offset 2.
 *
 * The original write-protected the NVRAM again on every RESET instruction;
 * that is not reproduced here.
 */
#include <stdio.h>
#include <string.h>
#include "nvram.h"
#include "../state.h"

static uint8_t mem[NVRAM_SIZE];
static bool dirty;

static uint8_t nv_read8(void *o, uint32_t off)  { (void)o; return mem[off]; }
static uint16_t nv_read16(void *o, uint32_t off)
{
    (void)o;
    return (uint16_t)(mem[off] << 8 | mem[(off + 1) % NVRAM_SIZE]);
}
static void nv_write8(void *o, uint32_t off, uint8_t v)
{
    (void)o;
    if (mem[off] != v)
        dirty = true;
    mem[off] = v;
}
static void nv_write16(void *o, uint32_t off, uint16_t v)
{
    nv_write8(o, off, (uint8_t)(v >> 8));
    nv_write8(o, (off + 1) % NVRAM_SIZE, (uint8_t)v);
}

static const io_region region = {
    .name = "nvram", .base = NVRAM_BASE, .size = NVRAM_SIZE,
    .read8 = nv_read8, .write8 = nv_write8,
    .read16 = nv_read16, .write16 = nv_write16,
    .peek_mem = mem,
};

void nvram_init(void) { memset(mem, 0, sizeof mem); dirty = false; }
const io_region *nvram_region(void) { return &region; }
bool nvram_dirty(void) { return dirty; }

int nvram_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(mem, 1, sizeof mem, f);
    fclose(f);
    if (n < sizeof mem)
        LOGW("nvram", "%s is %zu bytes, expected %u; rest is zero", path, n, NVRAM_SIZE);
    dirty = false;
    return 0;
}

int nvram_save(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t n = fwrite(mem, 1, sizeof mem, f);
    if (fclose(f) != 0 || n != sizeof mem)
        return -1;
    dirty = false;
    return 0;
}

void nvram_state(state *s)
{
    state_field(s, "nvram", mem, sizeof mem);
}
