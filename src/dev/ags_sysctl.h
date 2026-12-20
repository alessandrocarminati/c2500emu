/* AGS system control + Multibus base registers (0x02110000) and system
 * status register (0x02110100). See the .c for the register model. */
#ifndef C2500_AGS_SYSCTL_H
#define C2500_AGS_SYSCTL_H

#include <stdio.h>
#include "../bus.h"

/* confreg: the IOS-style configuration register the guest should see, -1 for
 * the default (0xffff: bootfile 0xf, no autoboot, straight
 * to the monitor prompt). The device stores its inverse: the ROM computes
 * conf = ~config. version: the board variant's
 * status-register version field (0 = CSC1/CSC2, 1 = CSC3, 2 = CSC4). */
void ags_sysctl_init(int confreg, uint8_t version);
void ags_sysctl_reset(void);
const io_region *ags_ctl_region(void);
const io_region *ags_status_region(void);
void ags_sysctl_info(FILE *fp);

#endif