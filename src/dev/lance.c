/*
 * LANCE register stub, ported from legacy/Am79C90.pas. Just enough for the
 * firmware to see the chips; no DMA, no frames, no interrupts. A real model
 * is phase 5 of the port.
 *
 *   +0 RDP  register data port (CSR selected by RAP)
 *   +2 RAP  register address port
 *
 * CSR0 writes OR into the register (the original did not implement
 * write-one-to-clear). Setting INIT sets IDON at once; IDON is dropped again
 * after 50 steps. STOP clears INIT and STOP; TDMD sets TXON|RXON.
 */
#include <string.h>
#include "lance.h"
#include "../state.h"

struct lance {
    uint16_t csr[4];
    uint16_t rap;
    uint16_t init_count;
};

static struct lance units[2];

static uint16_t lance_read16(void *o, uint32_t off)
{
    struct lance *l = o;
    if (off == 2)
        return l->rap;
    if (off == 0)
        return l->csr[l->rap & 3];
    return 0;
}

static void lance_write16(void *o, uint32_t off, uint16_t v)
{
    struct lance *l = o;
    if (off == 2) {
        l->rap = v;
    } else if (off == 0) {
        unsigned r = l->rap & 3;
        if (r == 0) {
            l->csr[0] |= v;
            if (v & 1) {
                l->csr[0] |= 0x0100;
                l->init_count = 50;
            }
        } else {
            l->csr[r] = v;
        }
    }
}

void lance_step(void)
{
    for (int i = 0; i < 2; i++) {
        struct lance *l = &units[i];
        if (l->csr[0] & 0x0004)
            l->csr[0] &= 0xfffa;
        if (l->csr[0] & 0x0008)
            l->csr[0] = (uint16_t)((l->csr[0] | 0x0030) & 0xfff7);
        if (l->init_count && --l->init_count == 0)
            l->csr[0] &= 0xfeff;
    }
}

static const io_region regions[2] = {
    { .name = "lance0", .base = 0x02130000, .size = 6, .opaque = &units[0],
      .read16 = lance_read16, .write16 = lance_write16 },
    { .name = "lance1", .base = 0x02130040, .size = 6, .opaque = &units[1],
      .read16 = lance_read16, .write16 = lance_write16 },
};

void lance_reset(void) { memset(units, 0, sizeof units); }
void lance_init(void)  { lance_reset(); }
const io_region *lance_region(int unit) { return &regions[unit]; }

void lance_state(state *s)
{
    state_field(s, "lance", units, sizeof units);
}

void lance_info(FILE *fp)
{
    for (int i = 0; i < 2; i++)
        fprintf(fp, "lance%d: RAP=%u CSR0=%04x CSR1=%04x CSR2=%04x CSR3=%04x (stub)\n", i,
                units[i].rap, units[i].csr[0], units[i].csr[1], units[i].csr[2], units[i].csr[3]);
}
