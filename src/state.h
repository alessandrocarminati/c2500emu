/*
 * Machine snapshots. Every module describes its state once, with
 * state_field(), and the same function serves saving, checking and loading.
 *
 * File format: "C2500SNAP", u32 version, then records of a 16-byte tag,
 * u32 length and the raw bytes. Snapshots are only meant to be reloaded by
 * the same build with the same configuration (RAM size, flash size).
 */
#ifndef C2500_STATE_H
#define C2500_STATE_H

#include "common.h"

typedef struct state state;

void state_field(state *s, const char *tag, void *p, size_t len);
/* Like state_field, but the record identifies the machine configuration:
 * checking requires the same size and bytes (otherwise the snapshot is from
 * a different machine), and loading copies nothing. */
void state_match(state *s, const char *tag, const void *p, size_t len);
bool state_loading(state *s);   /* true only while values are being restored */

int state_save(const char *path);   /* 0 on success */
int state_load(const char *path);   /* 0 on success; state untouched on error */

/* Per-module describers (defined next to each module's state). */
void bus_state(state *s);
void cpu_state(state *s);
void intc_state(state *s);
void sysctl_state(state *s);
void nvram_state(state *s);
void cookie_state(state *s);
void timer_state(state *s);
void duart_state(state *s);
void scc_state(state *s);
void ags_sysctl_state(state *s);
void ags_nvram_state(state *s);
void c4000_sysctl_state(state *s);
void lance_state(state *s);
void c4000_eim_state(state *s);
void flash_state(state *s);
void hd64570_state(state *s);
void tms380_state(state *s);
void mc68302_state(state *s);
void cd2430_state(state *s);
void machine_state(state *s);

#endif
