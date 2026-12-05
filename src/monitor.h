/* Interactive debug monitor. */
#ifndef C2500_MONITOR_H
#define C2500_MONITOR_H

#include "machine.h"

/*
 * Run a monitor session after the machine stopped for `why` (breakpoint,
 * watchpoint, user request, halt, or STOP_MONITOR at start-up). Commands are
 * read from stdin. Returns the reason the session ended: STOP_QUIT, or a
 * terminal stop of a run started from the monitor (cycle limit, --until).
 */
enum stop_reason monitor_session(enum stop_reason why);

#endif
