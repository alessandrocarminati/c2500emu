/*
 * Cisco 4000 EIM Ethernet card. See c4000_eim.h.
 *
 * Register map:
 *   +0x000 id_prom[0]  card type, low byte (0x08 = single Ethernet)  ROM
 *   +0x002 id_prom[1]  card version, low byte                         ROM
 *   +0x200 xx_csr0     1 reset, 2 media, 4 squelch, 8 link (status)
 *   +0x202 xx_csr1     interrupt vector, written by IOS
 *   +0x400/+0x402      LANCE CSR/RAP -- a lance.c unit
 *
 * The monitor's NIM scan reads id_prom[0] & 0xff to identify the card and
 * creates one Ethernet interface for the single-Ethernet type.
 *
 * Interrupt: the LANCE raises level 3 and lance.c's update_irq() asserts the
 * line. The vector the CPU takes is the xx_csr1 value IOS wrote during
 * interface init, so the level-3 provider below returns the
 * csr1 of the slot whose LANCE is interrupting -- the AGS SCC's provider
 * (dev/scc.c) is the pattern. Returning 0 leaves the IPL autovector to the
 * intc, which is correct before IOS has written a vector.
 */
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include "c4000_eim.h"
#include "lance.h"
#include "../common.h"
#include "../intc.h"
#include "../machine.h"
#include "../state.h"

/* Per-slot card registers. Only csr0/csr1 are guest state and are snapshotted;
 * whether a slot is fitted, its LANCE unit and its backend come from --nim at
 * init and are not part of the snapshot. */
struct eim {
    uint16_t csr0;
    uint16_t csr1;
};

static struct eim eim[C4000_EIM_SLOTS];
static bool       fitted[C4000_EIM_SLOTS];
static int        unit_of[C4000_EIM_SLOTS];  /* LANCE unit, 2 + slot */
static netdev    *net_of[C4000_EIM_SLOTS];

static uint16_t eim_read16(void *o, uint32_t off)
{
    struct eim *e = o;
    int slot = (int)(e - eim);
    switch (off) {
    case 0x000: return C4000_EIM_TYPE;       /* id_prom[0]: card type */
    case 0x002: return C4000_EIM_VERSION;    /* id_prom[1]: version */
    case 0x200:                               /* xx_csr0: link is status */
        return (uint16_t)(e->csr0 |
            (net_of[slot] && net_connected(net_of[slot]) ? C4000_EIM_LINK : 0));
    case 0x202: return e->csr1;              /* xx_csr1: interrupt vector */
    default:    return 0;
    }
}

static void eim_write16(void *o, uint32_t off, uint16_t v)
{
    struct eim *e = o;
    int slot = (int)(e - eim);
    switch (off) {
    case 0x200:
        /* Bit 0 is the reset pulse (the driver sets then clears
         * it): it resets the LANCE. The other bits are the card's media and
         * squelch configuration; the link bit is status, never stored. */
        if (v & C4000_EIM_RESET)
            lance_reset_unit(unit_of[slot]);
        e->csr0 = (uint16_t)(v & ~C4000_EIM_LINK);
        break;
    case 0x202:
        e->csr1 = v;                         /* interrupt vector */
        break;
    default:
        break;                               /* id_prom is ROM: read-only */
    }
}

/* The card register window: id_prom and csr0/csr1. It stops at 0x400 so the
 * LANCE's CSR/RAP pair (+0x400, a separate lance.c region) does not overlap. */
static io_region regions[C4000_EIM_SLOTS] = {
    { .name = "eim0", .base = 0, .size = 0x400, .opaque = &eim[0],
      .read16 = eim_read16, .write16 = eim_write16 },
    { .name = "eim1", .base = 0, .size = 0x400, .opaque = &eim[1],
      .read16 = eim_read16, .write16 = eim_write16 },
    { .name = "eim2", .base = 0, .size = 0x400, .opaque = &eim[2],
      .read16 = eim_read16, .write16 = eim_write16 },
};

/* Level-3 vector: the xx_csr1 of the slot whose LANCE is interrupting, or 0.
 * IOS writes csr1 during interface init, before the LANCE can raise an
 * interrupt condition, so an active LANCE always has a vector by then. */
static unsigned int eim_vector(void)
{
    for (int slot = 0; slot < C4000_EIM_SLOTS; slot++)
        if (fitted[slot] && lance_irq_active(unit_of[slot]))
            return eim[slot].csr1;
    return 0;
}

/* --nim eim[@SLOT][,eth=SPEC]: fit a single-port Ethernet card. SLOT (0-2)
 * picks the slot; omitted, the card takes the lowest slot still free -- the
 * same rule the AGS --card MODEL uses (main.c fits the @SLOT cards first so a
 * bare eim sees which slots are taken). SPEC uses the same backend syntax as
 * --eth0 and is optional (without it the card has no cable). Splits `arg` in
 * place at the commas so SPEC keeps pointing into argv; the '@' is left in
 * place (see below). 0 on success, -1 (message on stderr) otherwise. */
int c4000_parse_nim(char *arg, const char **nim_eth)
{
    char *comma = strchr(arg, ',');
    if (comma)
        *comma = '\0';                       /* sel = arg, rest = comma + 1 */
    const char *rest = comma ? comma + 1 : NULL;

    /* The model name is arg up to the '@' (or to the end for a bare eim).
     * The '@' is deliberately left in place: main.c fits the eim@SLOT cards
     * before the bare ones and tells them apart with sel_has_slot() after
     * parsing, which needs the '@' to survive -- the same invariant
     * ags_declare_card keeps. */
    char *at = strchr(arg, '@');
    size_t mlen = at ? (size_t)(at - arg) : strlen(arg);
    if (mlen != 3 || strncasecmp(arg, "eim", 3) != 0) {
        fprintf(stderr, "--nim: unknown card '%.*s' (only eim)\n", (int)mlen, arg);
        return -1;
    }

    unsigned long slot;
    if (at) {                                /* eim@SLOT: the slot named */
        char *end;
        slot = strtoul(at + 1, &end, 10);
        if (!*(at + 1) || *end || slot >= C4000_EIM_SLOTS) {
            fprintf(stderr, "--nim: slot must be 0-%d\n", C4000_EIM_SLOTS - 1);
            return -1;
        }
        if (nim_eth[slot]) {
            fprintf(stderr, "--nim: slot %lu is already fitted\n", slot);
            return -1;
        }
    } else {                                 /* bare eim: the lowest slot free */
        slot = C4000_EIM_SLOTS;
        for (unsigned long s = 0; s < C4000_EIM_SLOTS; s++)
            if (!nim_eth[s]) {
                slot = s;
                break;
            }
        if (slot >= C4000_EIM_SLOTS) {
            fprintf(stderr, "--nim: no free eim slot (0-%d all taken)\n",
                    C4000_EIM_SLOTS - 1);
            return -1;
        }
    }

    const char *spec = "none";               /* no eth= key: no cable */
    if (rest) {
        if (strncmp(rest, "eth=", 4) != 0) {
            fprintf(stderr, "--nim: unknown key '%.12s' (only eth=)\n", rest);
            return -1;
        }
        spec = rest + 4;
        if (!*spec) {
            fprintf(stderr, "--nim: eth= needs a backend spec\n");
            return -1;
        }
    }
    nim_eth[slot] = spec;
    return 0;
}

int c4000_eim_init(const char *const *nim_eth)
{
    for (int slot = 0; slot < C4000_EIM_SLOTS; slot++) {
        eim[slot].csr0 = eim[slot].csr1 = 0;
        fitted[slot] = false;
        unit_of[slot] = -1;
        net_of[slot] = NULL;
    }
    intc_set_vector_provider(IRQ_LEVEL_EIM, eim_vector);

    for (int slot = 0; slot < C4000_EIM_SLOTS; slot++) {
        const char *spec = nim_eth[slot];
        if (!spec)
            continue;
        netdev *n = net_open(spec);
        if (!n) {
            LOGE("c4000-eim", "slot %d: cannot open network backend '%s'",
                 slot, spec);
            return -1;
        }
        int unit = 2 + slot;                 /* single-port: one LANCE per slot */
        uint32_t base = C4000_SLOT_BASE + (uint32_t)slot * C4000_SLOT_SEP;
        fitted[slot] = true;
        unit_of[slot] = unit;
        net_of[slot] = n;
        lance_set_base(unit, base + 0x400);  /* the LANCE's CSR/RAP pair */
        lance_reset_unit(unit);
        lance_attach(unit, n);
        lance_irq_enable(unit, true);
        regions[slot].base = base;
        bus_add_io(lance_region(unit));      /* copies: base must be set first */
        bus_add_io(&regions[slot]);
        LOGI("c4000-eim", "slot %d: EIM Ethernet, LANCE%d, %s",
             slot, unit, net_describe(n));
    }
    return 0;
}

void c4000_eim_reset(void)
{
    for (int slot = 0; slot < C4000_EIM_SLOTS; slot++) {
        eim[slot].csr0 = 0;
        eim[slot].csr1 = 0;
        if (fitted[slot])
            lance_reset_unit(unit_of[slot]);
    }
}

const io_region *c4000_eim_region(int slot)
{
    return (slot >= 0 && slot < C4000_EIM_SLOTS) ? &regions[slot] : NULL;
}

void c4000_eim_info(FILE *fp)
{
    for (int slot = 0; slot < C4000_EIM_SLOTS; slot++) {
        if (!fitted[slot])
            continue;
        fprintf(fp, "eim%d (slot %d, LANCE%d): csr0=%04x csr1=%04x %s\n",
                slot, slot, unit_of[slot], eim[slot].csr0, eim[slot].csr1,
                net_describe(net_of[slot]));
    }
}

void c4000_eim_state(state *st)
{
    /* The c4000 records exist only on a c4000 machine (as c4000_sysctl_state
     * does), keeping version-2 2500/AGS snapshots -- which predate them --
     * loadable: on those machines this module writes and reads nothing. */
    if (machine_platform() != PLATFORM_C4000)
        return;
    state_field(st, "c4000_eim", eim, sizeof eim);
}