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
/* Board type: first byte of the cookie (0x14 = dual Ethernet board). */
uint8_t cookie_board_type(void);
/* Override the interfaces (byte 0) and processor (byte 8) fields. */
void cookie_set_board(uint8_t interfaces, uint8_t processor);

#endif
