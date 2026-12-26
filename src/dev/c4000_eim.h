/* Cisco 4000 EIM Ethernet card: a single-port LANCE Ethernet NIM.
 *
 * The 4000's three NIM slots sit at 0x08000000 + slot * 0x100000 and bus-error
 * when empty (bus.c). A fitted EIM decodes the card registers below and places
 * a LANCE unit (lance.c) at +0x400 for its CSR/RAP pair. The LANCE
 * interrupts on level 3 and takes its vector from the card's xx_csr1, so this
 * module also registers the level-3 vector provider. */
#ifndef C2500_C4000_EIM_H
#define C2500_C4000_EIM_H

#include <stdio.h>
#include <stdbool.h>
#include "../bus.h"
#include "../host/net.h"

#define C4000_EIM_SLOTS   3       /* == C4000_NIM_MAX (machine.h) */
#define C4000_SLOT_BASE   0x08000000u
#define C4000_SLOT_SEP    0x00100000u

/* Card type / version, the low byte of id_prom[0] / id_prom[1]
 * (0x08 = single Ethernet). */
#define C4000_EIM_TYPE    0x08
#define C4000_EIM_VERSION 0x01

/* xx_csr0 bits. */
#define C4000_EIM_RESET   0x0001  /* write: reset the LANCE */
#define C4000_EIM_MEDIA   0x0002  /* 1 = 10BaseT, 0 = AUI */
#define C4000_EIM_SQUELCH 0x0004
#define C4000_EIM_LINK    0x0008  /* read-only: 10BaseT link up */

/* Fit the cards named by nim_eth (one backend spec per slot, NULL = empty):
 * open each backend, place its LANCE unit in the slot and wire the level-3
 * vector provider. 0 on success, -1 (logged) on a bad backend spec. */
int  c4000_eim_init(const char *const *nim_eth);
/* --nim eim[@SLOT][,eth=SPEC]: parse one option into nim_eth; a bare eim (no
 * @SLOT) takes the lowest slot still free (see the .c). 0 on success, -1
 * (message on stderr) otherwise. */
int  c4000_parse_nim(char *arg, const char **nim_eth);
void c4000_eim_reset(void);
const io_region *c4000_eim_region(int slot);
void c4000_eim_info(FILE *fp);

#endif