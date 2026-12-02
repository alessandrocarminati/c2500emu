/*
 * X24C44 serial NOVRAM ("cookie": board type, serial number, MAC address)
 * bit-banged through a register at 0x02110060.
 */
#ifndef C2500_COOKIE_H
#define C2500_COOKIE_H

#include "../bus.h"

void cookie_init(void);
void cookie_reset(void);
int  cookie_load(const char *path);   /* 32-byte image, 0 on success */
const io_region *cookie_region(void);

#endif
