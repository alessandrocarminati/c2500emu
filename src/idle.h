#ifndef IDLE_H
#define IDLE_H
/*
 * Idle detection: find IOS's scheduler loop and, while it spins with
 * nothing to run, let emulated time jump to the next interrupt. See idle.c.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Read by the CPU hooks on every instruction / data access: keep cheap. */
extern bool     idle_profiling;     /* call idle_profile() for every instruction */
extern uint32_t idle_watch_pc;      /* call idle_hit() when executing this PC */
extern bool     idle_mem_watch;     /* call idle_mem() for data accesses */
extern bool     idle_skip_pending;  /* a skip was requested; slice has ended */

/* pc: a known idle PC (--idle-pc), 0 = find it automatically. */
void idle_init(bool enabled, uint32_t pc, uint64_t (*clock)(void), uint32_t cpu_hz);
void idle_reset(void);          /* new boot / restored snapshot: forget the loop */
void idle_poll(void);           /* from the run loop, every few slices */
void idle_survey(void);         /* search now and log the PC found */
void idle_set_pc(uint32_t pc);  /* use this PC, no search */
void idle_enable(bool on);

void idle_profile(uint32_t pc);
void idle_hit(void);
void idle_mem(uint32_t addr);

/* Account for a skip actually taken (cycles may be 0 if refused). */
void idle_skipped(uint64_t cycles);
void idle_info(FILE *fp);

#endif
