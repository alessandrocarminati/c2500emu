/*
 * System flash: one or two flash SIMMs ("banks"), each four Intel 28F008SA /
 * 28F016SA chips interleaved on the byte lanes (lane = address & 3, chip
 * address = offset within the SIMM >> 2). The second SIMM follows the first
 * (size = SIMM size, doubled when the second SIMM is present; 8 MB SIMMs,
 * so 16 MB maximum).
 * The installed SIMMs are reported in the Cancun ASIC register, see
 * flash_asic_bits().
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
#define MAX_SIMMS   2
#define FHDR_MAGIC  0xbad00b1e
#define FHDR_SIZE   0x40      /* flash_fhdr_t: magic len cksum flags addr name[48] */
#define BLOCK_SIZE  KB(64)     /* per chip */

#define SR_READY    0x80
#define SR_ERASE_ERR 0x20
#define SR_PROG_ERR 0x10

enum chip_mode { M_ARRAY, M_ID, M_STATUS, M_ERASE_SETUP, M_PROGRAM_SETUP };

struct chip {
    enum chip_mode mode;
    uint8_t status;
};

static uint8_t    *mem;           /* interleaved contents of all SIMMs */
static uint32_t    bank_size;     /* bytes, all SIMMs */
static uint32_t    simm_size;     /* bytes per SIMM (four chips) */
static int         nsimms;
static uint8_t     device_id;
static struct chip chips[MAX_SIMMS * LANES];
static bool        dirty;
static unsigned    warned;

int flash_init(uint32_t size_mb)
{
    switch (size_mb) {
    case 4:  device_id = 0xa2; nsimms = 1; break;   /* 28F008SA, 1 MB per chip */
    case 8:  device_id = 0xa0; nsimms = 1; break;   /* 28F016SA, 2 MB per chip */
    case 16: device_id = 0xa0; nsimms = 2; break;   /* two 8 MB SIMMs */
    default:
        LOGE("flash", "flash size must be 4, 8 or 16 MB");
        return -1;
    }
    bank_size = MB(size_mb);
    simm_size = bank_size / (uint32_t)nsimms;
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
    for (int i = 0; i < MAX_SIMMS * LANES; i++) {
        chips[i].mode = M_ARRAY;
        chips[i].status = SR_READY;
    }
}

bool flash_dirty(void) { return dirty; }

/* A raw run-from-flash image (68020 a.out, magic 0407) without a flash
 * file system header, as distributed by Cisco. */
static bool is_raw_aout(const uint8_t *p, size_t n)
{
    return n >= 0x20 && p[0] == 0x00 && p[1] == 0x02 && p[2] == 0x01 && p[3] == 0x07;
}

long flash_image_need(const char *path)
{
    uint8_t hdr[4];
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(hdr, 1, sizeof hdr, f);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    if (n == sizeof hdr && is_raw_aout(hdr, 0x20))
        size += FHDR_SIZE;
    return size;
}

/* Flash file system checksum: 16-bit
 * big-endian words summed with end-around carry; the header stores its
 * complement. */
static uint16_t fs_checksum(const uint8_t *p, size_t len)
{
    uint64_t s = 0;          /* 8M words of 16 bits overflow 32 bits */
    size_t i;
    for (i = 0; i + 1 < len; i += 2)
        s += (uint64_t)(p[i] << 8 | p[i + 1]);
    if (len & 1)
        s += (uint64_t)p[len - 1] << 8;
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

int flash_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(mem, 1, bank_size, f);
    int extra = fgetc(f);
    fclose(f);
    if (is_raw_aout(mem, n)) {
        /* wrap it as the only file of a flash file system, as "copy tftp
         * flash" would have written it */
        if (n + FHDR_SIZE > bank_size || extra != EOF) {
            LOGE("flash", "%s needs %zu bytes with its flash file header: more than the "
                 "%u MB of flash (--flash-size 16 for two SIMMs)",
                 path, n + FHDR_SIZE, bank_size >> 20);
            return -1;
        }
        memmove(mem + FHDR_SIZE, mem, n);
        memset(mem, 0xff, FHDR_SIZE);
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : path;
        uint16_t ck = fs_checksum(mem + FHDR_SIZE, n);
        uint8_t *h = mem;
        h[0] = 0xba; h[1] = 0xd0; h[2] = 0x0b; h[3] = 0x1e;
        h[4] = (uint8_t)(n >> 24); h[5] = (uint8_t)(n >> 16); h[6] = (uint8_t)(n >> 8); h[7] = (uint8_t)n;
        h[8] = (uint8_t)(ck >> 8); h[9] = (uint8_t)ck;
        h[10] = h[11] = 0xff;                      /* flags: not deleted */
        h[12] = h[13] = h[14] = h[15] = 0;         /* header at flash offset 0 */
        size_t nl = strlen(name);
        if (nl > 47)
            nl = 47;
        memcpy(h + 16, name, nl);
        h[16 + nl] = 0;
        LOGI("flash", "%s: raw image, %zu bytes, stored as flash file \"%.*s\" "
             "(checksum %04x) in %u MB of flash", path, n, (int)nl, name, ck, bank_size >> 20);
        return 0;
    }
    if (extra != EOF) {
        LOGE("flash", "%s is larger than the %u MB of flash%s", path, bank_size >> 20,
             bank_size < MB(16) ? " (--flash-size 16 for two SIMMs)" : "");
        return -1;
    }
    LOGI("flash", "%s: %zu bytes in %u MB of flash%s", path, n, bank_size >> 20,
         n >= 4 && be32(mem) == FHDR_MAGIC ? " (flash file header found)" : "");
    return 0;
}

uint16_t flash_asic_bits(void)
{
    /* CANCUN_FLASH_SIMM_1/_2 (0x1000/0x0800) are low when the SIMM is
     * present; CANCUN_FLASH_SIMM_SIZE (bits 10:9): 0=1 MB .. 3=8 MB */
    unsigned code = simm_size >= MB(8) ? 3 : simm_size >= MB(4) ? 2 : simm_size >= MB(2) ? 1 : 0;
    return (uint16_t)((nsimms < 2 ? 0x0800 : 0) | code << 9);
}

uint32_t flash_size(void) { return bank_size; }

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

static struct chip *chip_of(uint32_t off)
{
    return &chips[(off / simm_size) * LANES + (off & 3)];
}

static uint8_t lane_read(uint32_t off)
{
    struct chip *c = chip_of(off);
    uint32_t caddr = (off % simm_size) >> 2;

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

static void erase_block(uint32_t off, uint32_t caddr)
{
    uint32_t base = off - off % simm_size + (off & 3);   /* SIMM start + lane */
    uint32_t start = caddr & ~(BLOCK_SIZE - 1);
    for (uint32_t a = start; a < start + BLOCK_SIZE; a++)
        mem[base + a * LANES] = 0xff;
    dirty = true;
}

static void lane_write(uint32_t off, uint8_t data)
{
    uint8_t v = rev8(data);   /* what the chip sees */
    int lane = (int)(chip_of(off) - chips);   /* chip number, 0..7 */
    struct chip *c = chip_of(off);
    uint32_t caddr = (off % simm_size) >> 2;

    LOGD("flash", "chip %d: command %02x at chip addr %06x (mode %d) pc %08x", lane, v, caddr,
         c->mode, m68k_get_reg(NULL, M68K_REG_PPC));

    switch (c->mode) {
    case M_ERASE_SETUP:
        if (v == 0xd0) {
            erase_block(off, caddr);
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
    fprintf(fp, "flash: %u MB, %d SIMM%s,", bank_size >> 20, nsimms, nsimms > 1 ? "s" : "");
    for (int i = 0; i < nsimms * LANES; i++)
        fprintf(fp, " chip%d=%s/%02x", i, modes[chips[i].mode], chips[i].status);
    fprintf(fp, "%s\n", dirty ? " (modified)" : "");
}
