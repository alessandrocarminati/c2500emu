/* AGS CSC-MCI synchronous serial controller. One 0x40-byte register
 * file per Multibus I/O unit; the command
 * protocol (cmdreg/argreg). Modelled:
 * presence probe, VERSION identity, RESET, MEMSIZE, SELECT, CAPABILITY, the
 * buffer memory (memd/mema) and the RX/TX data path -- buffer allocation,
 * the RX_SETUP/RX_SELECT/RX_FLUSH receive queue, the TX0/TX1
 * reserve/select/start transmit windows, ASR/CONDITIONS, CARRIER -- with
 * frame-oriented netdev backends (one HDLC frame per datagram, the same
 * contract as the 2500's HD64570).
 */
#ifndef C2500_AGS_MCI_H
#define C2500_AGS_MCI_H

#include <stdio.h>
#include "../bus.h"
#include "../state.h"
#include "../host/net.h"

#define AGS_MCI_BASE   0x0210C000u   /* first CSC-MCI unit */
#define AGS_MCI_STRIDE 0x40u         /* one register file per unit */
#define AGS_MCI_UNITS  8             /* units 0-7 */
#define AGS_MCI_MAX_CHAN 8           /* per-channel state; a csc-mci uses 2 */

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
/* Give a fitted unit `n_ether` Ethernet channels, numbered after its serial
 * ones. The first has station address `mac`, each further one the next address
 * (last byte + 1). ags_mci_region leaves a unit without any. */
void ags_mci_set_ethernet(int unit, int n_ether, const uint8_t mac[6]);
void ags_mci_reset(void);
void ags_mci_state(state *s);
void ags_mci_info(FILE *fp);
/* Attach a frame backend to one channel of a fitted unit, or detach it with
 * NULL. Received backend frames are delivered to the channel's RX queue;
 * transmitted frames are sent to it (loopback mode echoes them locally). */
void ags_mci_attach(int unit, int chan, netdev *n);
/* Deliver pending backend frames to the RX queues; call from the main loop. */
void ags_mci_poll(void);

#endif