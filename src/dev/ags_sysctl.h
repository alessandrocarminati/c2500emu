/* AGS system control + Multibus base registers (0x02110000) and system
 * status register (0x02110100). See the .c for the register model. */
#ifndef C2500_AGS_SYSCTL_H
#define C2500_AGS_SYSCTL_H

#include <stdio.h>
#include "../bus.h"

/* AGS control register (0x02110000) bit layout.
 * The high byte is hardware status: error events set it, and reading the
 * register returns it and then clears it (all eight bits after a snapshot
 * read). The low bits are software-writable and round-trip exactly through
 * the ROM's read-modify-writes. */
#define AGS_CTL_PARITY0   0x8000u  /* parity of RAM byte lane 0 */
#define AGS_CTL_PARITY1   0x4000u  /* parity of RAM byte lane 1 */
#define AGS_CTL_PARITY2   0x2000u  /* parity of RAM byte lane 2 */
#define AGS_CTL_PARITY3   0x1000u  /* parity of RAM byte lane 3 */
#define AGS_CTL_PARITY    0x0800u  /* a parity error occurred */
#define AGS_CTL_MBCOL     0x0400u  /* Multibus collision */
#define AGS_CTL_MBTO      0x0200u  /* Multibus timeout */
#define AGS_CTL_LOCTO     0x0100u  /* local transaction timeout */
#define AGS_CTL_SLAVEPAR  0x0080u  /* slave transaction parity */
#define AGS_CTL_MASTER    0x0040u  /* master mode */
#define AGS_CTL_RUNLAMP   0x0010u  /* run light */
#define AGS_CTL_EVENPAR   0x0008u  /* 1 = even parity generation/check, 0 = odd */
#define AGS_CTL_LAMP      0x0004u  /* lights */
#define AGS_CTL_MBRESET   0x0002u  /* Multibus reset */
#define AGS_CTL_BOOT      0x0001u  /* boot state */

/* the eight hardware status bits: a read returns them, then clears them.
 * SLAVEPAR is a ninth status bit but is left software-writable for now
 * (no model sets it yet); the Multibus cards fold it in with the sources. */
#define AGS_CTL_STATUS    (AGS_CTL_PARITY0 | AGS_CTL_PARITY1 | AGS_CTL_PARITY2 | \
                           AGS_CTL_PARITY3 | AGS_CTL_PARITY | AGS_CTL_MBCOL | \
                           AGS_CTL_MBTO | AGS_CTL_LOCTO)

/* confreg: the IOS-style configuration register the guest should see, -1 for
 * the default (0xffff: bootfile 0xf, no autoboot, straight
 * to the monitor prompt). The device stores its inverse: the ROM computes
 * conf = ~config. version: the board variant's
 * status-register version field (0 = CSC1/CSC2, 1 = CSC3, 2 = CSC4). */
void ags_sysctl_init(int confreg, uint8_t version);
void ags_sysctl_reset(void);
/* The --confreg value this machine started with (0 when none was given, i.e.
 * confreg 0xffff: no autoboot). Used by idle detection to tell the AGS boot
 * ROM monitor (boot field 0) from the PROM1 system image (field 1+). */
uint16_t ags_sysctl_confreg(void);
const io_region *ags_ctl_region(void);
const io_region *ags_status_region(void);
void ags_sysctl_info(FILE *fp);

/* Memory parity model, called from the bus RAM path on the AGS:
 * ags_sysctl_evenpar() reads the AGS_CTL_EVENPAR mode without disturbing the
 * register (no read-clear); ags_sysctl_parity_error() latches AGS_CTL_PARITY
 * plus the PARITY0-3 lane bits of the failing bytes (lane_mask bit i = lane i,
 * i.e. address bits A1-A0) for the bus-error handler to decode. */
bool ags_sysctl_evenpar(void);
void ags_sysctl_parity_error(uint32_t lane_mask);

#endif