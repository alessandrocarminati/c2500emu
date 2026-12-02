/*
 * System flash: four Intel 28F008SA / 28F016SA chips interleaved on the byte
 * lanes (lane = address & 3, chip address = offset >> 2).
 *
 * IOS identifies the chips by writing READ IDENTIFIER (0x90) and reading the
 * manufacturer code at chip address 0 (bus offset +0) and the device code at
 * chip address 1 (bus offset +4); see "%Error: System flash bank 0 chip N
 * unknown, chip id 0x...." when this is missing.
 *
 * Command set (28F008SA compatible):
 *   0xFF read array            0x90 read identifier     0x70 read status
 *   0x50 clear status          0x20,0xD0 block erase     0x40/0x10,data program
 *   0xB0 erase suspend         0xD0 erase resume
 * Operations complete instantly; the status register reads 0x80 (ready).
 * Vpp is not modelled: programming and erasing always succeed.
 *
 * The chips' data lines are wired bit-reversed (D0..D7 of the chip on
 * D7..D0 of the CPU lane). Observed: IOS writes 0x09 for READ IDENTIFIER
 * (0x90), and 0x55/0xAA/0x09/0x0F for the AMD autoselect sequence
 * AA/55/90/F0, and prints both the raw and the "reversed" chip id. Array
 * data goes through the same wiring both ways, so it is stored as the CPU
 * sees it; commands, status and ID codes are bit-reversed here.
 *
 * The AMD unlock cycles (AA, 55) and reset (F0) are accepted and ignored,
 * which is what an Intel part does with unknown commands.
 *
 * The 16 MB window past the bank reads as erased (0xFF), writes ignored.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flash.h"
#include "../state.h"
#include "cpu/musashi/m68k.h"

#define LANES       4
#define BLOCK_SIZE  KB(64)     /* per chip */

#define SR_READY    0x80
#define SR_ERASE_ERR 0x20
#define SR_PROG_ERR 0x10

enum chip_mode { M_ARRAY, M_ID, M_STATUS, M_ERASE_SETUP, M_PROGRAM_SETUP };

struct chip {
    enum chip_mode mode;
    uint8_t status;
};

static uint8_t    *mem;           /* interleaved bank contents */
static uint32_t    bank_size;     /* bytes, all four chips */
static uint8_t     device_id;
static struct chip chips[LANES];
static bool        dirty;
static unsigned    warned;

int flash_init(uint32_t size_mb)
{
    switch (size_mb) {
    case 4: device_id = 0xa2; break;   /* 28F008SA, 1 MB per chip */
    case 8: device_id = 0xa0; break;   /* 28F016SA, 2 MB per chip */
    default:
        LOGE("flash", "flash size must be 4 or 8 MB");
        return -1;
    }
    bank_size = MB(size_mb);
    mem = malloc(bank_size);
    if (!mem)
        return -1;
    memset(mem, 0xff, bank_size);
    dirty = false;
    flash_reset();
    return 0;
}

void flash_free(void)
{
    free(mem);
    mem = NULL;
}

void flash_reset(void)
{
    for (int i = 0; i < LANES; i++) {
        chips[i].mode = M_ARRAY;
        chips[i].status = SR_READY;
    }
}

bool flash_dirty(void) { return dirty; }

int flash_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(mem, 1, bank_size, f);
    int extra = fgetc(f);
    fclose(f);
    if (extra != EOF) {
        LOGE("flash", "%s is larger than the %u MB flash bank", path, bank_size >> 20);
        return -1;
    }
    LOGI("flash", "%s: %zu bytes in a %u MB bank%s", path, n, bank_size >> 20,
         n >= 4 && be32(mem) == 0xbad00b1e ? " (flash file header found)" : "");
    return 0;
}

int flash_save(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t n = fwrite(mem, 1, bank_size, f);
    if (fclose(f) != 0 || n != bank_size)
        return -1;
    dirty = false;
    return 0;
}

static uint8_t rev8(uint8_t v)
{
    v = (uint8_t)((v & 0xf0) >> 4 | (v & 0x0f) << 4);
    v = (uint8_t)((v & 0xcc) >> 2 | (v & 0x33) << 2);
    return (uint8_t)((v & 0xaa) >> 1 | (v & 0x55) << 1);
}

static uint8_t lane_read(uint32_t off)
{
    struct chip *c = &chips[off & 3];
    uint32_t caddr = off >> 2;

    switch (c->mode) {
    case M_ARRAY:
        return mem[off];
    case M_ID:
        /* manufacturer, device; other addresses read 0 (block status) */
        return rev8(caddr == 0 ? 0x89 : caddr == 1 ? device_id : 0x00);
    default:
        return rev8(c->status);
    }
}

static void erase_block(int lane, uint32_t caddr)
{
    uint32_t start = caddr & ~(BLOCK_SIZE - 1);
    for (uint32_t a = start; a < start + BLOCK_SIZE; a++)
        mem[a * LANES + (uint32_t)lane] = 0xff;
    dirty = true;
}

static void lane_write(uint32_t off, uint8_t data)
{
    uint8_t v = rev8(data);   /* what the chip sees */
    int lane = (int)(off & 3);
    struct chip *c = &chips[lane];
    uint32_t caddr = off >> 2;

    LOGD("flash", "chip %d: command %02x at chip addr %06x (mode %d) pc %08x", lane, v, caddr,
         c->mode, m68k_get_reg(NULL, M68K_REG_PPC));

    switch (c->mode) {
    case M_ERASE_SETUP:
        if (v == 0xd0) {
            erase_block(lane, caddr);
            LOGD("flash", "chip %d: erased block at %06x", lane, caddr & ~(BLOCK_SIZE - 1));
        } else {
            c->status |= SR_ERASE_ERR | SR_PROG_ERR;   /* command sequence error */
        }
        c->mode = M_STATUS;
        return;
    case M_PROGRAM_SETUP:
        mem[off] &= data;   /* programming can only clear bits */
        if (mem[off] != data)
            c->status |= SR_PROG_ERR;
        dirty = true;
        c->mode = M_STATUS;
        return;
    default:
        break;
    }

    switch (v) {
    case 0xff: case 0xf0: c->mode = M_ARRAY; break;
    case 0xaa: case 0x55: case 0xc3: break;   /* AMD unlock cycles, RAM probe */
    case 0x90: c->mode = M_ID; break;
    case 0x70: c->mode = M_STATUS; break;
    case 0x50: c->status = SR_READY; break;
    case 0x20: c->mode = M_ERASE_SETUP; break;
    case 0x40: case 0x10: c->mode = M_PROGRAM_SETUP; break;
    case 0xb0: c->mode = M_STATUS; break;   /* suspend: erase already done */
    case 0xd0: c->mode = M_STATUS; break;   /* resume */
    default:
        if (warned < 16) {
            warned++;
            LOGW("flash", "chip %d: unknown command %02x at %06x", lane, v, caddr);
        }
        break;
    }
}

uint32_t flash_read(uint32_t off, int size)
{
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        uint32_t o = off + (uint32_t)i;
        v = v << 8 | (o < bank_size ? lane_read(o) : 0xff);
    }
    return v;
}

void flash_write(uint32_t off, int size, uint32_t val)
{
    for (int i = 0; i < size; i++) {
        uint32_t o = off + (uint32_t)i;
        if (o < bank_size)
            lane_write(o, (uint8_t)(val >> (8 * (size - 1 - i))));
    }
}

uint8_t flash_peek8(uint32_t off)
{
    return off < bank_size ? mem[off] : 0xff;
}

void flash_state(state *s)
{
    state_field(s, "flash", mem, bank_size);
    state_field(s, "flash_chips", chips, sizeof chips);
}

void flash_info(FILE *fp)
{
    static const char *modes[] = { "array", "id", "status", "erase-setup", "program-setup" };
    fprintf(fp, "flash: %u MB bank,", bank_size >> 20);
    for (int i = 0; i < LANES; i++)
        fprintf(fp, " chip%d=%s/%02x", i, modes[chips[i].mode], chips[i].status);
    fprintf(fp, "%s\n", dirty ? " (modified)" : "");
}
