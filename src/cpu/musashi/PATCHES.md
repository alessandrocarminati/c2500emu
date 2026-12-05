# Local modifications to Musashi

Upstream: https://github.com/kstenerud/Musashi (commit in `UPSTREAM_COMMIT`).
Only the files needed for the build were copied; `m68kops.c/h` are generated
at build time by `m68kmake`.

All changes are marked `c2500emu patch`.

1. **68020+/68030 bus error frame** (`m68k.h`, `m68kcpu.c`, `m68kcpu.h`).
   Upstream always builds the 68010 format $8 frame, which a 68030 RTE rejects
   with a format error. Bus errors on 020+ CPUs now push a format $A (short bus
   cycle fault) frame. The host describes the fault with the new
   `m68k_set_bus_fault(addr, ssw, next_pc)` before `m68k_pulse_bus_error()`.
2. **RTE of format $A/$B frames** (`m68k_in.c`). If the handler leaves any
   re-run bit (DF, RB, RC) set in the SSW, the instruction is restarted from
   the stacked PC. If it clears them, execution continues at the next
   instruction (address stored in the frame's internal-register slot at +$14).
   A real 68030 resumes mid-instruction; Musashi cannot, so this is an
   approximation.
3. **Stop before an instruction** (`m68k.h`, `m68kcpu.c`).
   `m68k_stop_before_next()`, called from the instruction hook, makes
   `m68k_execute()` return before the hooked instruction runs. Used for
   breakpoints.
4. **Stop state accessor** (`m68k.h`, `m68kcpu.c`). `m68k_get_stop_state()`
   tells the host whether the CPU is halted or sitting in STOP.
5. **CACR write hook** (`m68k.h`, `m68k_in.c`). MOVEC to CACR calls the
   host's `m68k_cacr_written(value)`, so the board can model the 68030
   instruction cache (Musashi has none).
