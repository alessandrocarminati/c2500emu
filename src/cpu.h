/* Glue between Musashi and the board. */
#ifndef C2500_CPU_H
#define C2500_CPU_H

#include <stdio.h>
#include "common.h"

void cpu_init(void);
void cpu_reset(void);
int  cpu_run(int cycles);             /* returns cycles actually executed */

/* A device asks for a bus error on the access in progress (raised once the
 * device handler returns). */
void cpu_signal_bus_error(uint32_t addr);

/* Tracing and breakpoints (checked before each instruction). */
void cpu_set_trace(FILE *fp, uint64_t start_insn);
void cpu_add_breakpoint(uint32_t pc);
bool cpu_breakpoint_hit(uint32_t *pc);   /* true once after a hit */

uint64_t cpu_instructions(void);
uint64_t cpu_bus_errors(void);
bool     cpu_halted(void);

void cpu_dump_regs(FILE *fp, const char *eol);
int  cpu_disasm(uint32_t pc, char *buf, size_t len);   /* returns size */

#endif
