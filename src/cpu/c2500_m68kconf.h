/*
 * Musashi configuration for the Cisco 2500 emulator.
 * Selected with -DMUSASHI_CNF='"c2500_m68kconf.h"'. Anything not set here
 * falls back to the defaults in musashi/m68kconf.h.
 */
#ifndef C2500_M68KCONF_H
#define C2500_M68KCONF_H

/* Immediate / PC-relative reads go through separate callbacks so a bus error
 * during an instruction fetch can be told apart from a data access. */
#define M68K_SEPARATE_READS         M68K_OPT_ON

/* Interrupts are autovectored; the ack callback clears edge-latched sources. */
#define M68K_EMULATE_INT_ACK        M68K_OPT_SPECIFY_HANDLER
#define M68K_INT_ACK_CALLBACK(A)    c2500_int_ack(A)

/* Log illegal/unimplemented opcodes (the exception still happens). */
#define M68K_ILLG_HAS_CALLBACK      M68K_OPT_SPECIFY_HANDLER
#define M68K_ILLG_CALLBACK(opcode)  c2500_illegal_instr(opcode)

/* Per-instruction hook: tracing, breakpoints, instruction counting. */
#define M68K_INSTRUCTION_HOOK       M68K_OPT_SPECIFY_HANDLER
#define M68K_INSTRUCTION_CALLBACK(pc) c2500_instr_hook(pc)

/* The RESET instruction resets the on-board peripherals. */
#define M68K_EMULATE_RESET          M68K_OPT_SPECIFY_HANDLER
#define M68K_RESET_CALLBACK()       c2500_reset_instr()

#define M68K_EMULATE_TRACE          M68K_OPT_ON

/* No PMMU on either board (2500: 68EC030, AGS: 68020); the CPU type itself is
 * selected per platform in cpu.c. */
#define M68K_EMULATE_PMMU           M68K_OPT_OFF

int  c2500_int_ack(int level);
int  c2500_illegal_instr(int opcode);
void c2500_instr_hook(unsigned int pc);
void c2500_reset_instr(void);

#include "musashi/m68kconf.h"

#endif
