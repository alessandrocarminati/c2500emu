/* AGS CSC-MCI synchronous serial controller. One 0x40-byte register
 * file per Multibus I/O unit; the command protocol (cmdreg/argreg). Only
 * the register/identification level is modelled here (presence probe,
 * VERSION identity, RESET, MEMSIZE, SELECT channel enumeration,
 * CAPABILITY); the RX/TX data path and interrupts are a later stage. */
#ifndef C2500_AGS_MCI_H
#define C2500_AGS_MCI_H

#include <stdio.h>
#include "../bus.h"
#include "../state.h"

#define AGS_MCI_BASE   0x0210C000u   /* first CSC-MCI unit */
#define AGS_MCI_STRIDE 0x40u         /* one register file per unit */
#define AGS_MCI_UNITS  8             /* units 0-7 */

/* Controller buffer memory, in words (MEMSIZE reports sizes in words).
 * memd = main buffer memory the RX/TX queues are carved from, mema =
 * cache. Powers of two so address pointers can be masked. Reference values
 * (128 KiB / 4 KiB) halved to words; confirmed consistent with the
 * guest's memory-test loop bounds. */
#define AGS_MCI_MEMD_WORDS 0x8000u
#define AGS_MCI_MEMA_WORDS 0x800u

/* Fit the MCI controller for `unit` (0..AGS_MCI_UNITS-1) with `n_serial`
 * synchronous serial channels (CSC-2T profile: 2). NULL if the unit is out of
 * range. */
const io_region *ags_mci_region(int unit, int n_serial);
void ags_mci_reset(void);
void ags_mci_state(state *s);
void ags_mci_info(FILE *fp);

#endif