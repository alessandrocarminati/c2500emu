/*
 * Placeholder regions for the AGS on-board devices that are not implemented
 * yet. Each maps the address range of a real device but does nothing: reads
 * return 0, writes are logged at debug level and dropped. The real devices
 * replace these one by one, keeping the same base/size:
 *
 *   ags-ctl      0x02110000  control + MBLBASE/MBMBASE/MBSIZE
 *   ags-status   0x02110100  status: confreg + version
 *   ags-8254     0x02120000  8254 counters
 *   ags-tcontrol 0x02120040  timer control
 *   ags-scc      0x02120100  S68562 SCC console
 *
 * The sizes are placeholders too: generous enough to cover the documented
 * register blocks, tightened when the real device lands.
 */
#include "ags_stub.h"
#include "../common.h"

struct stub {
    const char *name;
};

static struct stub stubs[5] = {
    { "ags-ctl" }, { "ags-status" }, { "ags-8254" }, { "ags-tcontrol" },
    { "ags-scc" },
};

static uint8_t stub_read8(void *opaque, uint32_t off)
{
    (void)opaque;
    (void)off;
    return 0;
}

static void stub_write8(void *opaque, uint32_t off, uint8_t val)
{
    const struct stub *s = opaque;
    LOGD("ags", "%s: placeholder write +%x = %02x ignored", s->name, off, val);
}

static const io_region regions[5] = {
    { .name = "ags-ctl",      .base = 0x02110000, .size = 0x100,
      .opaque = &stubs[0], .read8 = stub_read8, .write8 = stub_write8 },
    { .name = "ags-status",   .base = 0x02110100, .size = 0x100,
      .opaque = &stubs[1], .read8 = stub_read8, .write8 = stub_write8 },
    { .name = "ags-8254",     .base = 0x02120000, .size = 0x40,
      .opaque = &stubs[2], .read8 = stub_read8, .write8 = stub_write8 },
    { .name = "ags-tcontrol", .base = 0x02120040, .size = 0x40,
      .opaque = &stubs[3], .read8 = stub_read8, .write8 = stub_write8 },
    { .name = "ags-scc",      .base = 0x02120100, .size = 0x40,
      .opaque = &stubs[4], .read8 = stub_read8, .write8 = stub_write8 },
};

const io_region *ags_ctl_region(void)      { return &regions[0]; }
const io_region *ags_status_region(void)   { return &regions[1]; }
const io_region *ags_8254_region(void)     { return &regions[2]; }
const io_region *ags_tcontrol_region(void) { return &regions[3]; }
const io_region *ags_scc_region(void)      { return &regions[4]; }