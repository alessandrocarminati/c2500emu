/* Diagnostic logging. Goes to stderr (or a file), never to the guest console. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "common.h"
#include "host/console.h"

int log_verbosity = LOG_INFO;
static FILE *log_fp;

void log_open(const char *path)
{
    if (path) {
        log_fp = fopen(path, "w");
        if (!log_fp) {
            fprintf(stderr, "cannot open log file %s, using stderr\n", path);
        }
    }
}

void log_close(void)
{
    if (log_fp) {
        fclose(log_fp);
        log_fp = NULL;
    }
}

void log_msg(enum log_level lvl, const char *subsys, const char *fmt, ...)
{
    static const char *names[] = { "error", "warn", "info", "debug" };
    FILE *fp = log_fp ? log_fp : stderr;
    va_list ap;

    if ((int)lvl > log_verbosity)
        return;
    /* stderr shares the terminal with the raw-mode console: use CR LF */
    fprintf(fp, "[%s] %s: ", names[lvl], subsys);
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fputs(fp == stderr && console_is_raw() ? "\r\n" : "\n", fp);
    fflush(fp);
}
