/*
 * Host side of the router console.
 *
 * stdio backend (default): stdin/stdout. When stdin is a terminal it is put
 * in raw mode and Ctrl-] is the escape key:
 *   Ctrl-] q   quit          Ctrl-] b   send BREAK
 *   Ctrl-] r   dump CPU registers    Ctrl-] d   enter the debug monitor
 *   Ctrl-] Ctrl-]  send a literal Ctrl-]
 *
 * telnet backend (--telnet PORT): one client at a time on 127.0.0.1:PORT,
 * character mode with server echo. A telnet BREAK (IAC BRK) sends a BREAK.
 * Output while nobody is connected is dropped. The emulator's own terminal
 * still takes the Ctrl-] commands (other keys are ignored).
 */
#ifndef C2500_CONSOLE_H
#define C2500_CONSOLE_H

#include <stdbool.h>
#include <stdint.h>

enum console_event { CONS_NONE, CONS_QUIT, CONS_BREAK, CONS_REGS, CONS_MONITOR };

/* telnet_port 0 = stdio. wait: block until a telnet client connects.
 * Returns 0 on success. */
int  console_init(int telnet_port, bool wait);
void console_shutdown(void);
bool console_is_raw(void);

/* The debug monitor borrows the terminal: suspend restores line mode,
 * resume goes back to raw mode. */
void console_suspend(void);
void console_resume(void);
/* false: stdin is not guest input (the monitor reads commands from it). */
void console_stdin_is_guest(bool on);

void console_putc(uint8_t c);     /* guest output */
void console_flush(void);
int  console_getc(void);          /* next buffered input byte, -1 if none */
enum console_event console_poll(void);   /* read host input, no blocking */

/* Stop condition for scripted runs: becomes true once the guest output
 * contains the given string. The watch is one-shot: console_watch_matched()
 * reports a match until console_watch_consume() disarms it, so a resumed run
 * (the debug monitor's continue) does not stop again on the same string. */
void console_set_watch(const char *s);
bool console_watch_matched(void);
void console_watch_consume(void);

#endif
