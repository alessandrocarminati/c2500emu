/*
 * Hitachi HD64570 "SCA" serial controller (Serial0/Serial1) at 0x02132000,
 * plus the two serial device registers at 0x02132100/0x02132102.
 */
#ifndef C2500_HD64570_H
#define C2500_HD64570_H

#include <stdio.h>
#include "../bus.h"
#include "../host/net.h"

void hd64570_init(void);
void hd64570_reset(void);
void hd64570_attach(int chan, netdev *n);   /* NULL = no cable */
/* After attaching another backend at run time: raise the modem-change
 * interrupt so IOS sees the new line state. */
void hd64570_cable_changed(int chan);
void hd64570_step(void);                    /* transmit DMA, every slice */
void hd64570_poll_rx(void);                 /* host -> receive DMA */
/* Bits for system control reg3: 0x0004 (network C, level 4) and
 * 0x0400 (serial modem-control change, level 3). */
unsigned hd64570_irq_status(void);
const io_region *hd64570_region(void);
const io_region *hd64570_devreg_region(void);
void hd64570_info(FILE *fp);

#endif
