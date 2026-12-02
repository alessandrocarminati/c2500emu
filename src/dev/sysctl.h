/* System control registers at 0x02110000 (six 16-bit registers). */
#ifndef C2500_SYSCTL_H
#define C2500_SYSCTL_H

#include <stdio.h>
#include "../bus.h"

void sysctl_init(void);
void sysctl_reset(void);
void sysctl_note_bus_error(void);   /* called by the CPU glue on every bus error */
const io_region *sysctl_region(void);
void sysctl_info(FILE *fp);

#endif
