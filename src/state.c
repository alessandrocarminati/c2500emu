/* Machine snapshots, see state.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "state.h"

#define MAGIC   "C2500SNAP"
#define VERSION 2u
#define TAGLEN  16

enum mode { S_SAVE, S_CHECK, S_LOAD };

struct state {
    enum mode mode;
    FILE     *fp;          /* save */
    uint8_t  *buf;         /* check/load: whole file */
    size_t    size;
    bool      error;
};

static void (*const modules[])(state *) = {
    machine_state, bus_state, cpu_state, intc_state, sysctl_state, nvram_state,
    cookie_state, timer_state, duart_state, scc_state, ags_sysctl_state,
    ags_nvram_state, c4000_sysctl_state, lance_state, c4000_eim_state,
    flash_state, hd64570_state, tms380_state, mc68302_state, cd2430_state,
};

/* Find a record by tag in a loaded file. */
static uint8_t *find(state *s, const char *tag, uint32_t *len)
{
    size_t off = sizeof MAGIC - 1 + 4;
    while (off + TAGLEN + 4 <= s->size) {
        const uint8_t *rec = s->buf + off;
        uint32_t l;
        memcpy(&l, rec + TAGLEN, 4);
        if (off + TAGLEN + 4 + l > s->size)
            break;
        if (!strncmp((const char *)rec, tag, TAGLEN)) {
            *len = l;
            return s->buf + off + TAGLEN + 4;
        }
        off += TAGLEN + 4 + l;
    }
    return NULL;
}

void state_field(state *s, const char *tag, void *p, size_t len)
{
    if (s->error)
        return;
    if (s->mode == S_SAVE) {
        char t[TAGLEN] = { 0 };
        uint32_t l = (uint32_t)len;
        memcpy(t, tag, strnlen(tag, TAGLEN));
        if (fwrite(t, TAGLEN, 1, s->fp) != 1 || fwrite(&l, 4, 1, s->fp) != 1 ||
            (len && fwrite(p, len, 1, s->fp) != 1))
            s->error = true;
        return;
    }
    uint32_t l;
    uint8_t *data = find(s, tag, &l);
    if (!data || l != len) {
        LOGE("state", "snapshot field '%s' %s", tag, data ? "has a different size" : "is missing");
        s->error = true;
        return;
    }
    /* an empty record (len 0, e.g. the 2500's NULL iomem/rampar) has nothing
     * to copy; memcpy's dst is nonnull, so skip it rather than pass NULL */
    if (s->mode == S_LOAD && len)
        memcpy(p, data, len);
}

void state_match(state *s, const char *tag, const void *p, size_t len)
{
    if (s->error)
        return;
    if (s->mode == S_SAVE) {
        char t[TAGLEN] = { 0 };
        uint32_t l = (uint32_t)len;
        memcpy(t, tag, strnlen(tag, TAGLEN));
        if (fwrite(t, TAGLEN, 1, s->fp) != 1 || fwrite(&l, 4, 1, s->fp) != 1 ||
            (len && fwrite(p, len, 1, s->fp) != 1))
            s->error = true;
        return;
    }
    if (s->mode == S_LOAD)
        return;             /* matched during the check pass; nothing to copy */
    uint32_t l;
    uint8_t *data = find(s, tag, &l);
    if (!data || l != len || memcmp(data, p, len) != 0) {
        LOGE("state", "snapshot is from a different machine configuration");
        s->error = true;
    }
}

bool state_loading(state *s) { return s->mode == S_LOAD; }

static void run_modules(state *s)
{
    for (size_t i = 0; i < sizeof modules / sizeof modules[0] && !s->error; i++)
        modules[i](s);
}

int state_save(const char *path)
{
    state s = { .mode = S_SAVE };
    uint32_t v = VERSION;

    s.fp = fopen(path, "wb");
    if (!s.fp)
        return -1;
    if (fwrite(MAGIC, sizeof MAGIC - 1, 1, s.fp) != 1 || fwrite(&v, 4, 1, s.fp) != 1)
        s.error = true;
    run_modules(&s);
    if (fclose(s.fp) != 0)
        s.error = true;
    return s.error ? -1 : 0;
}

int state_load(const char *path)
{
    state s = { .mode = S_CHECK };
    FILE *fp = fopen(path, "rb");
    uint32_t v;

    if (!fp)
        return -1;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    rewind(fp);
    if (n < (long)(sizeof MAGIC - 1 + 4)) {
        fclose(fp);
        return -1;
    }
    s.size = (size_t)n;
    s.buf = malloc(s.size);
    if (!s.buf || fread(s.buf, 1, s.size, fp) != s.size) {
        free(s.buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    memcpy(&v, s.buf + sizeof MAGIC - 1, 4);
    if (memcmp(s.buf, MAGIC, sizeof MAGIC - 1) != 0 || v != VERSION) {
        LOGE("state", "%s is not a version %u snapshot", path, VERSION);
        free(s.buf);
        return -1;
    }
    /* validate every field first, so a bad file leaves the machine alone */
    run_modules(&s);
    if (!s.error) {
        s.mode = S_LOAD;
        run_modules(&s);
    }
    free(s.buf);
    return s.error ? -1 : 0;
}
