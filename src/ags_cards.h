/* AGS Multibus card cage: cards are fitted explicitly on the command line --
 * --card MODEL[@SLOT][,KEY=VALUE]... fits one and configures its ports; the
 * old --ethernet/--serial/--mac options are removed. Only fitted cards
 * are wired. The 2500's ports are fixed and do not use this. Model table and
 * slot ranges follow the Multibus assignment: CSC-E Ethernet occupies the
 * five 3COM slots 0-4 of the I/O window (offsets 0x2000-0xA000, absolute
 * 0x02102000 + slot*0x2000), the NVRAM card the single NVRAM slot of the
 * memory window (0x020B0000). */
#ifndef C2500_AGS_CARDS_H
#define C2500_AGS_CARDS_H

#include "common.h"

#define AGS_CSC_E_SLOTS 5   /* csc-e: 3COM slots 0-4 */
#define AGS_CSC_MCI_SLOTS 8 /* csc-mci: Multibus I/O controller units 0-7 */
#define AGS_CARDS_MAX   14  /* most cards one cage may declare: 5 CSC-E + 8
                             * CSC-MCI + the NVRAM card */

enum ags_port_kind { AGS_PORT_ETHERNET, AGS_PORT_SERIAL };

/* One port of a declared card, as configured by --card KEY=VALUE. */
typedef struct ags_port {
    bool named;              /* a --card port key named this port */
    const char *spec;        /* backend spec; NULL when the port is not named */
    bool has_mac;            /* a --card mac= key named this port */
    uint8_t mac[6];
} ags_port;

#define AGS_CARD_MAX_PORTS 4   /* csc-mci: 2 serial and 2 Ethernet */
#define AGS_MCI_SERIAL_PORTS 2 /* csc-mci ports 0-1; 2-3 are Ethernet */

typedef struct ags_card {
    const char *model;                    /* canonical model name (lowercase) */
    int slot;
    ags_port ports[AGS_CARD_MAX_PORTS];
} ags_card;

/* The whole declared cage, embedded in machine_config as .ags. */
typedef struct ags_hw {
    int n_cards;
    ags_card cards[AGS_CARDS_MAX];
} ags_hw;

/* "MODEL@SLOT": the model name is matched case-insensitively and copied to
 * out_model in lowercase; the slot is decimal. Returns 0 on success, -1 on
 * malformed input (no message). */
int ags_parse_card_sel(const char *sel, char *out_model, size_t modelsz,
                       unsigned *slot);

/* MAC address in any of the Cisco formats: 0000.0c38.897e,
 * 00:00:0c:38:89:7e or 00-00-0c-38-89-7e. 0 on success. */
int ags_parse_mac(const char *s, uint8_t mac[6]);

/* --card MODEL[@SLOT][,KEY=VALUE]...: fit a card and configure it. The first
 * part is MODEL@SLOT, or MODEL alone for the lowest free slot of that model
 * (MODEL@ with no slot is an error). Each later part is KEY=VALUE: a port name
 * (eth for csc-e; s0/s1/e0/e1 for csc-mci) sets that port's backend, mac sets
 * the address of eth or e0 (e1 gets the next one). Splits `arg` in place at the commas so the values
 * keep pointing into argv. Rejects unknown models, slots outside the model's
 * range, duplicates, a full cage, unknown or repeated keys, a missing '=', an
 * empty value and an empty part. 0 on success, -1 (message on stderr)
 * otherwise. */
int ags_declare_card(ags_hw *hw, char *arg);

/* Final check of the whole cage: card models and slots, duplicate cards, the
 * "none or udp:" backend rule for a configured port and duplicate MAC
 * addresses. 0 on success, -1 (with a message on stderr) otherwise. */
int ags_hw_validate(const ags_hw *hw);

/* Find a declared card by model@slot (model case-insensitive), or NULL. */
ags_card *ags_card_find(ags_hw *hw, const char *model, unsigned slot);

/* Number of ports the card has (csc-e: 1 Ethernet, nvram: 0). A csc-mci has 2
 * serial ports, plus 2 Ethernet ones when --card names e0 or e1. 0 for an
 * unknown model. */
int ags_card_n_ports(const ags_card *card);

/* Name of one of the card's ports as --card spells it in KEY=VALUE: "eth" for
 * the csc-e Ethernet port, "s0"/"s1" and "e0"/"e1" for the csc-mci. NULL
 * when the model is unknown or `port` is out of range. */
const char *ags_port_name(const ags_card *card, int port);

/* Find the port of a fitted card named MODEL@SLOT/NAME (NAME as --card spells
 * it: eth, s0, s1, e0, e1); *port receives the port index and the card is returned, or
 * NULL when the selector is malformed, the card is not fitted or NAME is not
 * one of the card's ports. */
ags_card *ags_find_port(ags_hw *hw, const char *sel, int *port);

#endif