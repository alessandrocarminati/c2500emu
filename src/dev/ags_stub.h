/* Placeholder regions for AGS hardware not yet implemented (see .c). */
#ifndef C2500_AGS_STUB_H
#define C2500_AGS_STUB_H

#include "../bus.h"

/* System control register + Multibus base/size registers at 0x02110000
 * (dev/ags_sysctl.c). */
const io_region *ags_ctl_region(void);
/* System status register (confreg + version) at 0x02110100. */
const io_region *ags_status_region(void);
#endif