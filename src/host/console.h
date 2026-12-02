/*
 * Host side of the router console: stdin/stdout.
 * When stdin is a terminal it is put in raw mode; Ctrl-] is the escape key:
 *   Ctrl-] q   quit          Ctrl-] b   send BREAK
 *   Ctrl-] r   dump CPU registers
 *   Ctrl-] Ctrl-]  send a literal Ctrl-]
 */
#ifndef C2500_CONSOLE_H
#define C2500_CONSOLE_H

#include <stdbool.h>
#include <stdint.h>

enum console_event { CONS_NONE, CONS_QUIT, CONS_BREAK, CONS_REGS };

void console_init(void);
void console_shutdown(void);
bool console_is_raw(void);

void console_putc(uint8_t c);     /* guest output */
void console_flush(void);
int  console_getc(void);          /* next buffered input byte, -1 if none */
enum console_event console_poll(void);   /* read host input, no blocking */

/* Stop condition for scripted runs: becomes true once the guest output
 * contains the given string. */
void console_set_watch(const char *s);
bool console_watch_matched(void);

#endif
