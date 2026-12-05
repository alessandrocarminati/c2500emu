/* ROM / flash image loading. */
#include <stdio.h>
#include <stdlib.h>
#include "loader.h"
#include "bus.h"

uint8_t *load_file(const char *path, uint32_t *size, uint32_t max_size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    rewind(f);
    if (len <= 0 || (unsigned long)len > max_size) {
        LOGE("loader", "%s: size %ld out of range (max %u)", path, len, max_size);
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (uint32_t)len;
    return buf;
}

static void unscramble(uint8_t *p, uint32_t n)
{
    uint8_t key = 0xa7;
    for (uint32_t i = 0; i < n; i++) {
        p[i] ^= key;
        key = (uint8_t)(key + 0x77);
    }
}

/* Reset vectors look sane: even SSP inside DRAM, even PC inside this ROM. */
static bool vectors_ok(const uint8_t *p, uint32_t size)
{
    uint32_t ssp = be32(p), pc = be32(p + 4);
    return !(ssp & 1) && ssp < 0x01000000u &&
           !(pc & 1) && pc >= ROM_BASE && pc < ROM_BASE + size;
}

int rom_prepare(uint8_t *rom, uint32_t size, int mode, const char *path)
{
    if (size < 8)
        return -1;
    if (mode < 0) {
        uint8_t head[8];
        for (int i = 0; i < 8; i++)
            head[i] = rom[i];
        unscramble(head, 8);
        if (vectors_ok(rom, size))
            mode = 0;
        else if (vectors_ok(head, size))
            mode = 1;
        else {
            LOGE("loader", "%s: no valid reset vectors, plain or scrambled", path);
            return -1;
        }
    }
    if (mode == 1)
        unscramble(rom, size);
    LOGI("loader", "boot ROM %s: %u bytes, %s, SSP=%08x PC=%08x", path, size,
         mode ? "unscrambled" : "plain", be32(rom), be32(rom + 4));
    return 0;
}
