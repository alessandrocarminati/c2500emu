/* CSC-E Ethernet card, one instance per Multibus I/O slot: the five
 * 3COM slots at 0x02102000 + slot*0x2000. */
#ifndef C2500_AGS_CSCE_H
#define C2500_AGS_CSCE_H

#include "../bus.h"
#include "../state.h"
#include "../ags_cards.h"
#include "../host/net.h"

#define AGS_CSCE_BASE  0x02102000u   /* Multibus I/O window, 3COM slot 0 */
#define AGS_CSCE_SIZE  0x2000u       /* register/buffer bank per slot */
#define AGS_CSCE_SLOTS AGS_CSC_E_SLOTS

/* Fit the card in `slot` (0..AGS_CSCE_SLOTS-1) with MAC `mac`; NULL if the
 * slot is out of range. */
const io_region *ags_csce_region(int slot, const uint8_t mac[6]);
/* Default MAC of CSC-E unit `u`: 02:00:00:00:00:01 for unit 0, the
 * penultimate byte counting the unit. */
void ags_csce_default_mac(int slot, uint8_t mac[6]);
void ags_csce_reset(void);
/* Attach a packet backend to fitted slot `slot`, or detach it with NULL. The
 * backend carries frames the card transmits; ags_csce_poll delivers received
 * frames to the RX buffers. */
void ags_csce_attach(int slot, netdev *n);
/* Poll the backends of all fitted slots and deliver received frames to the
 * RX buffers. Called from the machine loop once it is wired up. */
void ags_csce_poll(void);
void ags_csce_state(state *s);

#endif