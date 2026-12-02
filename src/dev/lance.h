/* Am7990/Am79C90 LANCE Ethernet controllers at 0x02130000 and 0x02130040. */
#ifndef C2500_LANCE_H
#define C2500_LANCE_H

#include <stdio.h>
#include "../bus.h"

void lance_init(void);
void lance_reset(void);
void lance_step(void);
const io_region *lance_region(int unit);
void lance_info(FILE *fp);

#endif
