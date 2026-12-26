/* Shared types and helpers for the Cisco 2500 emulator. */
#ifndef C2500_COMMON_H
#define C2500_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define KB(x) ((uint32_t)(x) << 10)
#define MB(x) ((uint32_t)(x) << 20)

/* Emulated machine, selected with --platform. */
enum emu_platform { PLATFORM_C2500 = 0, PLATFORM_AGS, PLATFORM_C4000 };

/* AGS board variants, selected with --platform csc1..csc4;
 * they differ in CPU, PROM1 bank and the status register version field.
 * CSC2 is the variant the 8.0(9) ROM we have is for ("ags" = csc2). */
enum emu_ags { AGS_CSC1 = 0, AGS_CSC2, AGS_CSC3, AGS_CSC4 };

static inline uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* ---- logging (log.c) ---------------------------------------------------- */
enum log_level { LOG_ERROR, LOG_WARN, LOG_INFO, LOG_DEBUG };

extern int log_verbosity;   /* messages above this level are dropped */

void log_open(const char *path);   /* NULL = stderr */
void log_close(void);
void log_msg(enum log_level lvl, const char *subsys, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define LOGE(s, ...) log_msg(LOG_ERROR, s, __VA_ARGS__)
#define LOGW(s, ...) log_msg(LOG_WARN,  s, __VA_ARGS__)
#define LOGI(s, ...) log_msg(LOG_INFO,  s, __VA_ARGS__)
#define LOGD(s, ...) do { if (log_verbosity >= LOG_DEBUG) log_msg(LOG_DEBUG, s, __VA_ARGS__); } while (0)

#endif
