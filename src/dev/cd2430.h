/* Cirrus CD2430 quad UARTs of the Cisco 2511 (4 chips, 16 lines), see cd2430.c. */
#ifndef C2500_CD2430_H
#define C2500_CD2430_H

#include <stdio.h>
#include "bus.h"

void cd2430_init(void);                      /* also installs the vector providers */
void cd2430_reset(void);
void cd2430_advance(uint64_t cpu_cycles);    /* characters and timeouts, every slice */
void cd2430_poll(void);                      /* host sockets and modem signals */
const io_region *cd2430_region(void);        /* the chips, 0x02100000 */
const io_region *cd2430_lss_region(void);    /* LSS register, 0x02134000 */
void cd2430_info(FILE *fp);

#endif
