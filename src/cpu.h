/* Glue between Musashi and the board. */
#ifndef C2500_CPU_H
#define C2500_CPU_H

#include <stdio.h>
#include "common.h"

void cpu_init(void);
void cpu_reset(void);
int  cpu_run(int cycles);             /* returns cycles actually executed */
int  cpu_slice_cycles(void);          /* cycles run so far in the current slice */

/* A device asks for a bus error on the access in progress (raised once the
 * device handler returns). */
void cpu_signal_bus_error(uint32_t addr);

/* Tracing and breakpoints (checked before each instruction). */
void cpu_set_trace(FILE *fp, uint64_t start_insn);
void cpu_add_breakpoint(uint32_t pc);
/* Log every CPU data access overlapping [addr, addr+len) with its PC. */
void cpu_add_watch(uint32_t addr, uint32_t len);
bool cpu_breakpoint_hit(uint32_t *pc);   /* true once after a hit */

/* Breakpoints and watchpoints with ids, for the monitor. */
int  cpu_bp_add(uint32_t pc);            /* returns id, -1 if full */
bool cpu_bp_del(int id);
void cpu_bp_list(FILE *fp);
void cpu_bp_enable(bool on);             /* disabled while single-stepping */
int  cpu_bp_find(uint32_t pc);           /* id, 0 if none */
void cpu_bp_resume(void);                /* call before continuing from a stop */

#define WATCH_R    1u
#define WATCH_W    2u
#define WATCH_STOP 4u                    /* stop after the access, else log */
int  cpu_watch_add(uint32_t addr, uint32_t len, unsigned flags);
bool cpu_watch_del(int id);
void cpu_watch_list(FILE *fp);
bool cpu_watch_hit(char *desc, size_t len);   /* true once after a stop */

int  cpu_history(uint32_t *out, int max);     /* last executed PCs, oldest first */
bool cpu_get_reg_by_name(const char *name, uint32_t *val);
bool cpu_set_reg_by_name(const char *name, uint32_t val);

uint64_t cpu_instructions(void);
uint64_t cpu_bus_errors(void);
bool     cpu_halted(void);

void cpu_dump_regs(FILE *fp, const char *eol);
int  cpu_disasm(uint32_t pc, char *buf, size_t len);   /* returns size */

#endif
