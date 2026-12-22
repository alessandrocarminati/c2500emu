/* AGS Multibus card cage: parsing and validation of the explicit card
 * options (--card/--ethernet/--serial/--mac), see ags_cards.h. Errors go to
 * stderr like the other command-line errors; this runs before the log is
 * opened. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "ags_cards.h"

/* The models the cage can hold. n_ports is the number of ports per card and
 * port_kind their type; the CSC-E's Ethernet port is unit 0. port_names gives
 * each port the name --card KEY=VALUE uses for it. */
struct ags_model {
    const char *name;             /* canonical, lowercase */
    int n_slots;                  /* valid slots 0 .. n_slots-1 */
    int n_ports;
    enum ags_port_kind port_kind;
    const char *const *port_names; /* per-port names, NULL when n_ports is 0 */
};

/* The port names --card spells: the csc-e Ethernet port is "eth", the two
 * csc-mci serial channels are "s0" and "s1". */
static const char *const csc_e_port_names[] = { "eth" };
static const char *const csc_mci_port_names[] = { "s0", "s1" };

static const struct ags_model ags_models[] = {
    /* CSC-E Ethernet: the 3COM slots 0-4 of the Multibus I/O window
     * (offsets 0x2000-0xA000). */
    { "csc-e", AGS_CSC_E_SLOTS, 1, AGS_PORT_ETHERNET, csc_e_port_names },
    /* Multibus NVRAM card: the single NVRAM slot of the memory window
     * (0x020B0000). No ports. */
    { "nvram", 1, 0, AGS_PORT_ETHERNET, NULL },
    /* CSC-MCI synchronous serial controller: Multibus I/O units 0-7
     * (0x0210C000 + unit*0x40). The CSC-2T profile carries 2
     * high-speed serial channels; the data path is a later stage. */
    { "csc-mci", AGS_CSC_MCI_SLOTS, 2, AGS_PORT_SERIAL, csc_mci_port_names },
};

static const struct ags_model *ags_model_find(const char *name)
{
    for (size_t i = 0; i < sizeof ags_models / sizeof ags_models[0]; i++)
        if (!strcasecmp(ags_models[i].name, name))
            return &ags_models[i];
    return NULL;
}

ags_card *ags_card_find(ags_hw *hw, const char *model, unsigned slot)
{
    for (int i = 0; i < hw->n_cards; i++)
        if (hw->cards[i].slot == (int)slot &&
            !strcasecmp(hw->cards[i].model, model))
            return &hw->cards[i];
    return NULL;
}

int ags_card_n_ports(const ags_card *card)
{
    const struct ags_model *m = ags_model_find(card->model);
    return m ? m->n_ports : 0;
}

const char *ags_port_name(const ags_card *card, int port)
{
    const struct ags_model *m = ags_model_find(card->model);
    if (!m || port < 0 || port >= m->n_ports)
        return NULL;
    return m->port_names[port];
}

/* ---- selectors ------------------------------------------------------------- */

/* Copy the model name (up to '@') into buf, lowercased (ASCII); -1 when empty
 * or when it holds a character that cannot be part of a model name. */
static int take_model(const char **pp, char *buf, size_t modelsz)
{
    const char *p = *pp;
    size_t n = 0;

    for (; *p && *p != '@' && *p != '/'; p++) {
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_')
            return -1;
        if (n + 1 >= modelsz)
            return -1;
        buf[n++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    }
    buf[n] = '\0';
    if (!n || *p != '@')
        return -1;
    *pp = p + 1;
    return 0;
}

/* A decimal number with no sign, no leading zeros needed and an overflow
 * bound; *pp advances past the digits. -1 when there are none. */
static int take_uint(const char **pp, unsigned *out)
{
    const char *p = *pp;
    unsigned v = 0;

    if (!isdigit((unsigned char)*p))
        return -1;
    for (; isdigit((unsigned char)*p); p++) {
        if (v > 999999u)
            return -1;
        v = v * 10u + (unsigned)(*p - '0');
    }
    *pp = p;
    *out = v;
    return 0;
}

int ags_parse_card_sel(const char *sel, char *out_model, size_t modelsz,
                       unsigned *slot)
{
    const char *p = sel;

    if (take_model(&p, out_model, modelsz) != 0 ||
        take_uint(&p, slot) != 0 || *p != '\0')
        return -1;
    return 0;
}

int ags_parse_port_sel(const char *sel, char *out_model, size_t modelsz,
                       unsigned *slot, unsigned *port, const char **spec)
{
    const char *p = sel;

    *spec = NULL;
    if (take_model(&p, out_model, modelsz) != 0 ||
        take_uint(&p, slot) != 0)
        return -1;
    if (*p != '/')                    /* the port is part of the selector */
        return -1;
    p++;
    if (take_uint(&p, port) != 0)
        return -1;
    if (*p == '=')
        *spec = p + 1;                /* runs to the end of the string */
    else if (*p != '\0')
        return -1;
    return 0;
}

int ags_parse_mac(const char *s, uint8_t mac[6])
{
    char hex[13];
    int n = 0;

    for (; *s; s++) {
        if (*s == '.' || *s == ':' || *s == '-')
            continue;
        if (!isxdigit((unsigned char)*s) || n == 12)
            return -1;
        hex[n++] = *s;
    }
    if (n != 12)
        return -1;
    for (int i = 0; i < 6; i++) {
        char b[3] = { hex[2 * i], hex[2 * i + 1], 0 };
        mac[i] = (uint8_t)strtoul(b, NULL, 16);
    }
    return 0;
}

/* ---- declarations ------------------------------------------------------------ */

/* Fit a card of `model` in `slot` unless it is already fitted; return it, or
 * NULL with a message (unknown model, slot outside the model's range, cage
 * full). `opt` names the option for the messages. */
static ags_card *ags_card_fit(ags_hw *hw, const char *model, unsigned slot,
                              const char *opt)
{
    ags_card *c = ags_card_find(hw, model, slot);
    if (c)
        return c;
    const struct ags_model *m = ags_model_find(model);
    if (!m) {
        fprintf(stderr, "%s: unknown model '%s' (csc-e, csc-mci, nvram)\n", opt, model);
        return NULL;
    }
    if (slot >= (unsigned)m->n_slots) {
        fprintf(stderr, "%s: %s has %d slot%s (0-%d), got %u\n", opt, m->name,
                m->n_slots, m->n_slots == 1 ? "" : "s", m->n_slots - 1, slot);
        return NULL;
    }
    if (hw->n_cards == AGS_CARDS_MAX) {
        fprintf(stderr, "%s: too many cards (at most %d)\n", opt, AGS_CARDS_MAX);
        return NULL;
    }
    c = &hw->cards[hw->n_cards++];
    memset(c, 0, sizeof *c);
    c->model = m->name;
    c->slot = (int)slot;
    return c;
}

/* Comma-separated list of the KEY names a model accepts in --card: its port
 * names, plus "mac" when it has an Ethernet port. Used by the unknown-key
 * error so the message can name what is valid. */
static void ags_model_keys(const struct ags_model *m, char *buf, size_t bufsz)
{
    size_t n = 0;
    buf[0] = '\0';
    for (int i = 0; i < m->n_ports && n + 1 < bufsz; i++) {
        int w = snprintf(buf + n, bufsz - n, "%s%s", n ? ", " : "",
                         m->port_names[i]);
        if (w <= 0)
            break;
        n += (size_t)w;
    }
    if (m->port_kind == AGS_PORT_ETHERNET && m->n_ports > 0 && n + 1 < bufsz) {
        int w = snprintf(buf + n, bufsz - n, "%smac", n ? ", " : "");
        if (w > 0)
            n += (size_t)w;
    }
}

int ags_declare_card(ags_hw *hw, char *arg)
{
    char model[32];
    unsigned slot = 0;
    bool have_slot = false;

    /* The first comma-separated part is MODEL[@SLOT]; split it in place so
     * the KEY=VALUE values below still point into argv (machine.c reads them
     * after the option loop, as it did for the old --ethernet/--serial). */
    char *comma = strchr(arg, ',');
    if (comma)
        *comma = '\0';
    char *first = arg;

    /* Model name: [A-Za-z0-9_-]+, lowercased as the old --card matched. */
    size_t n = 0;
    const char *cp = first;
    while (*cp && *cp != '@') {
        if (!isalnum((unsigned char)*cp) && *cp != '-' && *cp != '_') {
            fprintf(stderr, "--card %s: bad character '%c' in the model name\n",
                    first, *cp);
            return -1;
        }
        if (n + 1 >= sizeof model) {
            fprintf(stderr, "--card %s: model name too long\n", first);
            return -1;
        }
        model[n++] = (char)tolower((unsigned char)*cp);
        cp++;
    }
    model[n] = '\0';
    if (!n) {
        fprintf(stderr, "--card %s: expected MODEL[@SLOT]\n", first);
        return -1;
    }

    if (*cp == '@') {
        cp++;
        if (!isdigit((unsigned char)*cp) ||
            take_uint(&cp, &slot) != 0 || *cp != '\0') {
            fprintf(stderr, "--card %s: expected MODEL@SLOT with a decimal "
                    "slot, got '%s'\n", model, first);
            return -1;
        }
        have_slot = true;
    } else if (*cp != '\0') {
        fprintf(stderr, "--card %s: unexpected '%s' after the model name\n",
                model, cp);
        return -1;
    }

    const struct ags_model *m = ags_model_find(model);
    if (!m) {
        fprintf(stderr, "--card %s: unknown model '%s' (csc-e, csc-mci, nvram)\n",
                first, model);
        return -1;
    }
    if (!have_slot) {
        /* MODEL alone: the lowest free slot of this model. */
        while (slot < (unsigned)m->n_slots && ags_card_find(hw, model, slot))
            slot++;
        if (slot >= (unsigned)m->n_slots) {
            fprintf(stderr, "--card %s: no free %s slot (0-%d all taken)\n",
                    first, m->name, m->n_slots - 1);
            return -1;
        }
    } else if (ags_card_find(hw, model, slot)) {
        fprintf(stderr, "--card %s: %s@%u is already declared\n", first,
                model, slot);
        return -1;
    }
    ags_card *c = ags_card_fit(hw, model, slot, "--card");
    if (!c)
        return -1;                    /* ags_card_fit logged the reason */

    /* The remaining parts are KEY=VALUE, split in place at the commas. */
    bool port_given[AGS_CARD_MAX_PORTS] = { false };
    bool mac_given = false;
    for (char *part = comma ? comma + 1 : NULL; part;) {
        char *next = strchr(part, ',');
        if (next)
            *next = '\0';
        if (*part == '\0') {
            fprintf(stderr, "--card %s: empty part (expected KEY=VALUE)\n",
                    model);
            return -1;
        }
        char *eq = strchr(part, '=');
        if (!eq) {
            fprintf(stderr, "--card %s: expected KEY=VALUE, got '%s'\n",
                    model, part);
            return -1;
        }
        *eq = '\0';
        char *key = part;
        char *value = eq + 1;
        if (*value == '\0') {
            fprintf(stderr, "--card %s: empty value for key '%s'\n", model, key);
            return -1;
        }

        int port = -1;
        for (int i = 0; i < m->n_ports; i++)
            if (!strcmp(m->port_names[i], key)) {
                port = i;
                break;
            }
        if (port >= 0) {
            if (port_given[port]) {
                fprintf(stderr, "--card %s: key '%s' is repeated\n", model, key);
                return -1;
            }
            port_given[port] = true;
            ags_port *pt = &c->ports[port];
            pt->spec = value;         /* points into argv */
            pt->via_ethernet = m->port_kind == AGS_PORT_ETHERNET;
            pt->via_serial = m->port_kind == AGS_PORT_SERIAL;
        } else if (!strcmp(key, "mac") &&
                   m->port_kind == AGS_PORT_ETHERNET && m->n_ports > 0) {
            if (mac_given) {
                fprintf(stderr, "--card %s: key 'mac' is repeated\n", model);
                return -1;
            }
            uint8_t mac[6];
            if (ags_parse_mac(value, mac) != 0) {
                fprintf(stderr, "--card %s: expected 0000.0c38.897e or "
                        "00:00:0c:38:89:7e for mac, got '%s'\n", model, value);
                return -1;
            }
            mac_given = true;
            ags_port *pt = &c->ports[0];   /* the csc-e Ethernet port */
            pt->has_mac = true;
            memcpy(pt->mac, mac, sizeof mac);
        } else {
            char keys[64];
            ags_model_keys(m, keys, sizeof keys);
            fprintf(stderr, "--card %s: unknown key '%s' (valid keys: %s)\n",
                    model, key, keys[0] ? keys : "none");
            return -1;
        }
        part = next ? next + 1 : NULL;
    }
    return 0;
}

/* A port selector fits its card if it is not already fitted (main.c declares
 * the --card ones first, so the option order does not matter). */
int ags_declare_port(ags_hw *hw, const char *sel, enum ags_port_kind kind)
{
    char model[32];
    unsigned slot, port;
    const char *spec;
    const char *opt = kind == AGS_PORT_ETHERNET ? "--ethernet" : "--serial";

    if (ags_parse_port_sel(sel, model, sizeof model, &slot, &port, &spec) != 0) {
        fprintf(stderr, "%s: expected MODEL@SLOT/PORT[=SPEC], got '%s'\n",
                opt, sel);
        return -1;
    }
    ags_card *c = ags_card_find(hw, model, slot);
    if (!c)
        c = ags_card_fit(hw, model, slot, opt);
    if (!c)
        return -1;
    const struct ags_model *m = ags_model_find(c->model);
    if (!m)
        return -1;
    if (port >= (unsigned)m->n_ports) {
        fprintf(stderr, "%s: %s@%u has %s\n", opt, c->model, c->slot,
                m->n_ports ? "no such port" : "no ports");
        return -1;
    }
    if (kind != m->port_kind) {
        fprintf(stderr, "%s: port %u of %s@%u is %s, not %s\n", opt, port,
                c->model, c->slot,
                m->port_kind == AGS_PORT_ETHERNET ? "Ethernet" : "serial",
                kind == AGS_PORT_ETHERNET ? "Ethernet" : "serial");
        return -1;
    }
    ags_port *p = &c->ports[port];
    if (p->via_ethernet || p->via_serial) {
        fprintf(stderr, "%s: port %u of %s@%u is already declared\n", opt,
                port, c->model, c->slot);
        return -1;
    }
    p->via_ethernet = kind == AGS_PORT_ETHERNET;
    p->via_serial = kind == AGS_PORT_SERIAL;
    p->spec = spec && spec[0] ? spec : NULL;   /* omitted backend = none */
    return 0;
}

int ags_declare_mac(ags_hw *hw, const char *sel)
{
    char model[32];
    unsigned slot, port;
    const char *spec;

    if (ags_parse_port_sel(sel, model, sizeof model, &slot, &port, &spec) != 0 ||
        !spec) {
        fprintf(stderr, "--mac: expected MODEL@SLOT/PORT=ADDR on the AGS, "
                "got '%s'\n", sel);
        return -1;
    }
    ags_card *c = ags_card_find(hw, model, slot);
    if (!c)
        c = ags_card_fit(hw, model, slot, "--mac");
    if (!c)
        return -1;
    const struct ags_model *m = ags_model_find(c->model);
    if (!m)
        return -1;
    if (port >= (unsigned)m->n_ports) {
        fprintf(stderr, "--mac: %s@%u has %s\n", c->model, c->slot,
                m->n_ports ? "no such port" : "no ports");
        return -1;
    }
    if (m->port_kind != AGS_PORT_ETHERNET) {
        fprintf(stderr, "--mac: port %u of %s@%u is not Ethernet\n", port,
                c->model, c->slot);
        return -1;
    }
    uint8_t mac[6];
    if (ags_parse_mac(spec, mac) != 0) {
        fprintf(stderr, "--mac: expected 0000.0c38.897e or "
                "00:00:0c:38:89:7e, got '%s'\n", spec);
        return -1;
    }
    ags_port *p = &c->ports[port];
    if (p->has_mac) {
        fprintf(stderr, "--mac: the MAC of %s@%u port %u is already given\n",
                c->model, c->slot, port);
        return -1;
    }
    p->has_mac = true;
    memcpy(p->mac, mac, sizeof mac);
    return 0;
}

/* ---- validation ---------------------------------------------------------------- */

int ags_hw_validate(const ags_hw *hw)
{
    for (int i = 0; i < hw->n_cards; i++) {
        const ags_card *c = &hw->cards[i];
        const struct ags_model *m = ags_model_find(c->model);

        if (!m) {
            fprintf(stderr, "unknown card model '%s'\n", c->model);
            return -1;
        }
        if (c->slot < 0 || c->slot >= m->n_slots) {
            fprintf(stderr, "%s has %d slot%s (0-%d), got %d\n", m->name,
                    m->n_slots, m->n_slots == 1 ? "" : "s", m->n_slots - 1,
                    c->slot);
            return -1;
        }
        for (int j = 0; j < i; j++)
            if (hw->cards[j].slot == c->slot &&
                !strcasecmp(hw->cards[j].model, c->model)) {
                fprintf(stderr, "duplicate card %s@%d\n", c->model, c->slot);
                return -1;
            }
        for (int p = 0; p < AGS_CARD_MAX_PORTS; p++) {
            const ags_port *pt = &c->ports[p];

            if (p >= m->n_ports && (pt->via_ethernet || pt->via_serial ||
                                    pt->has_mac)) {
                fprintf(stderr, "%s@%d has %s\n", c->model, c->slot,
                        m->n_ports ? "no such port" : "no ports");
                return -1;
            }
            if (pt->via_ethernet) {
                if (m->port_kind != AGS_PORT_ETHERNET) {
                    fprintf(stderr, "port %d of %s@%d is %s, not Ethernet\n",
                            p, c->model, c->slot,
                            m->port_kind == AGS_PORT_ETHERNET ? "Ethernet"
                                                              : "serial");
                    return -1;
                }
                /* The CSC-E carries a UDP frame backend or none; tap: is
                 * not wired for it. */
                if (pt->spec && strcmp(pt->spec, "none") != 0 &&
                    strncmp(pt->spec, "udp:", 4) != 0) {
                    fprintf(stderr, "%s@%d port %d: use none or udp:\n",
                            c->model, c->slot, p);
                    return -1;
                }
            }
            if (pt->via_serial && m->port_kind != AGS_PORT_SERIAL) {
                fprintf(stderr, "port %d of %s@%d is %s, not serial\n", p,
                        c->model, c->slot,
                        m->port_kind == AGS_PORT_ETHERNET ? "Ethernet"
                                                          : "serial");
                return -1;
            }
            if (pt->has_mac && m->port_kind != AGS_PORT_ETHERNET) {
                fprintf(stderr, "port %d of %s@%d is not Ethernet\n", p,
                        c->model, c->slot);
                return -1;
            }
        }
    }
    /* a MAC address belongs to one port of the cage */
    for (int i = 0; i < hw->n_cards; i++)
        for (int p = 0; p < AGS_CARD_MAX_PORTS; p++)
            if (hw->cards[i].ports[p].has_mac)
                for (int j = 0; j < hw->n_cards; j++)
                    for (int q = 0; q < AGS_CARD_MAX_PORTS; q++)
                        if ((i != j || p != q) &&
                            hw->cards[j].ports[q].has_mac &&
                            !memcmp(hw->cards[i].ports[p].mac,
                                    hw->cards[j].ports[q].mac, 6)) {
                            fprintf(stderr, "duplicate MAC address on %s@%d "
                                    "port %d\n", hw->cards[i].model,
                                    hw->cards[i].slot, p);
                            return -1;
                        }
    return 0;
}