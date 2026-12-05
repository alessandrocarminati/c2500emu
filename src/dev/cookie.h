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
int  cookie_save(const char *path);   /* write the current EEPROM image */
/* Field setters (byte offsets). They change
 * the EEPROM contents and the RAM copy, as if the PROM had been programmed. */
void cookie_set_byte(int off, uint8_t v);
void cookie_set_mac(const uint8_t mac[6]);           /* bytes 2-7 */
void cookie_set_serial_number(uint32_t bcd);         /* bytes 16-19 */
const io_region *cookie_region(void);
/* Board type: first byte of the cookie (0x14 = dual Ethernet board). */
uint8_t cookie_board_type(void);
/* Override the interfaces (byte 0) and processor (byte 8) fields. */
void cookie_set_board(uint8_t interfaces, uint8_t processor);
/* Number of serial (HD64570) ports the cookie's board type has. */
int  cookie_serial_ports(void);
/* Log the decoded cookie (board, processor, MAC, serial number). */
void cookie_describe(void);

#endif
