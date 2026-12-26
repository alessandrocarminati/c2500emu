/* c4000_eim_unit: the 4000 EIM Ethernet card. Drives the card's
 * registers and the level-3 vector provider directly (the way the bus does for
 * the registers, and by calling the provider the intc would call at ack). Only
 * the device's own dependencies are stubbed: the interrupt controller (the
 * line state and the registered vector provider are captured), the snapshot
 * describer, the platform query, the CPU time slice, the bus's io registration
 * and the LANCE DMA path (forwarded to the real shared-memory window).
 *
 * The LANCE unit and the shared memory are the real ones, so the irq-vector
 * test brings a LANCE up through its own init and checks the provider returns
 * the vector IOS wrote to xx_csr1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/c4000_eim.h"
#include "dev/lance.h"
#include "dev/c4000_sysctl.h"
#include "intc.h"
#include "state.h"
#include "cpu/musashi/m68k.h"

/* ---- stubs ---------------------------------------------------------------- */

void state_field(state *s, const char *tag, void *p, size_t len)
{
    (void)s; (void)tag; (void)p; (void)len;
}

/* log.c's log_msg asks whether the console is raw (for its CRLF). */
bool console_is_raw(void) { return false; }

/* c4000_eim_state() and lance_state() are platform-guarded; this test links
 * both device objects, so supply the platform query they reference. */
enum emu_platform machine_platform(void) { return PLATFORM_C4000; }

/* Interrupt controller stub: record the last level line and the registered
 * vector provider (the AGS SCC test does the same). */
static int             stub_level;
static enum irq_source stub_src;
static bool            stub_asserted;
static intc_vector_fn  vector_provider;

void intc_set_line(int level, enum irq_source src, bool asserted)
{
    stub_level = level;
    stub_src = src;
    stub_asserted = asserted;
}

void intc_set_vector_provider(int level, intc_vector_fn fn)
{
    (void)level;
    vector_provider = fn;
}

/* c4000_sysctl.c ends the time slice on a shared-memory parity error; the test
 * never triggers one, but the symbol must resolve. */
void m68k_end_timeslice(void) { }

/* The bus's LANCE DMA path, forwarded to the real shared-memory window the way
 * bus.c routes it on the c4000 (a 16-bit access is two big-endian bytes). */
uint8_t bus_dma_read8(uint32_t a) { return c4000_shmem_dma_read8(a); }
void bus_dma_write8(uint32_t a, uint8_t v) { c4000_shmem_dma_write8(a, v); }
uint16_t bus_dma_read16(uint32_t a)
{
    return (uint16_t)(c4000_shmem_dma_read8(a) << 8 |
                      c4000_shmem_dma_read8(a + 1));
}
void bus_dma_write16(uint32_t a, uint16_t v)
{
    c4000_shmem_dma_write8(a, (uint8_t)(v >> 8));
    c4000_shmem_dma_write8(a + 1, (uint8_t)v);
}

/* The card registers and the LANCE are reached through their io_regions, which
 * the bus would normally register; the test calls the regions directly, so the
 * registration is a no-op. */
void bus_add_io(const io_region *r) { (void)r; }

/* Network backend stub: the test fits its card with eth=none, so the backend
 * behaves exactly like the real "none" netdev -- not connected, no frames.
 * netdev is opaque, and every function below ignores the pointer, so net_open
 * returns a non-NULL token from static storage (the real net_open calloc's one
 * per call, which the test would otherwise leak across its four setups). */
static char stub_netdev[16];

netdev *net_open(const char *spec)
{
    (void)spec;
    return (netdev *)(void *)stub_netdev;
}
void net_close(netdev *n) { (void)n; }
bool net_connected(const netdev *n) { (void)n; return false; }
void net_send(netdev *n, const uint8_t *frame, size_t len)
{
    (void)n; (void)frame; (void)len;
}
ssize_t net_recv(netdev *n, uint8_t *buf, size_t max)
{
    (void)n; (void)buf; (void)max;
    return -1;
}
const char *net_describe(const netdev *n) { (void)n; return "not connected"; }

/* ---- helpers -------------------------------------------------------------- */

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); \
        return false; \
    } \
} while (0)

static uint16_t rd16(const io_region *r, uint32_t off)
{
    return r->read16(r->opaque, off);
}

static void wr16(const io_region *r, uint32_t off, uint16_t v)
{
    r->write16(r->opaque, off, v);
}

/* Fit one EIM in slot 0 (no cable) and return its two regions. */
static const io_region *eim0, *lance2;

static void setup(void)
{
    const char *nim[C4000_EIM_SLOTS] = { "none", NULL, NULL };
    stub_level = stub_src = -1;
    stub_asserted = false;
    vector_provider = NULL;
    if (c4000_eim_init(nim) != 0)
        exit(1);
    eim0 = c4000_eim_region(0);
    lance2 = lance_region(2);
}

/* Bring LANCE unit 2 up to a pending enabled interrupt (IDON + INEA) the way
 * the IOS driver does: point CSR1/2 at an init block (shared memory reads as
 * zero, which is enough for do_init), then CSR0 INIT, then INEA. */
static void lance_up(void)
{
    wr16(lance2, 2, 2);            /* RAP = CSR2 */
    wr16(lance2, 0, 0);            /* CSR2 = init block high */
    wr16(lance2, 2, 1);            /* RAP = CSR1 */
    wr16(lance2, 0, 0);            /* CSR1 = init block low */
    wr16(lance2, 2, 3);            /* RAP = CSR3 */
    wr16(lance2, 0, 4);            /* CSR3 = BSWP (68k order) */
    wr16(lance2, 2, 0);            /* RAP = CSR0 */
    wr16(lance2, 0, 0x001);        /* CSR0 = INIT -> do_init sets IDON */
    wr16(lance2, 0, 0x040);        /* CSR0 = INEA -> the line goes up */
}

/* ---- tests ---------------------------------------------------------------- */

/* id_prom[0]/[1] report the card type and version, the low byte of each word. */
static bool test_id_prom(void)
{
    setup();
    REQUIRE(rd16(eim0, 0x000) == C4000_EIM_TYPE);    /* 0x08 = single Ethernet */
    REQUIRE(rd16(eim0, 0x002) == C4000_EIM_VERSION);
    /* id_prom is ROM: a write does not change it. */
    wr16(eim0, 0x000, 0xffff);
    REQUIRE(rd16(eim0, 0x000) == C4000_EIM_TYPE);
    return true;
}

/* xx_csr1 holds the interrupt vector IOS writes; it reads back exactly. */
static bool test_csr1_vector(void)
{
    setup();
    REQUIRE(rd16(eim0, 0x202) == 0);                /* reset: no vector yet */
    wr16(eim0, 0x202, 0x0040);                      /* slot 0's vector */
    REQUIRE(rd16(eim0, 0x202) == 0x0040);
    wr16(eim0, 0x202, 0x0050);
    REQUIRE(rd16(eim0, 0x202) == 0x0050);
    return true;
}

/* A LANCE interrupt raises level 3, and the provider returns the csr1 of the
 * slot whose LANCE is interrupting; clearing the LANCE drops both. */
static bool test_irq_vector(void)
{
    setup();
    wr16(eim0, 0x202, 0x0040);                      /* IOS writes the vector */
    REQUIRE(!stub_asserted);                        /* nothing pends yet */
    REQUIRE(vector_provider != NULL);
    REQUIRE(vector_provider() == 0);                /* no interrupt -> no vector */

    lance_up();                                     /* IDON + INEA */
    REQUIRE(stub_asserted);
    REQUIRE(stub_level == IRQ_LEVEL_EIM);           /* 3, not the 2500's 4 */
    REQUIRE(stub_src == IRQ_SRC_LANCE2);
    REQUIRE(vector_provider() == 0x0040);           /* the slot's csr1 */

    /* Clearing IDON (write-1-to-clear, INEA kept) drops the interrupt. */
    wr16(lance2, 0, 0x140);
    REQUIRE(!stub_asserted);
    REQUIRE(vector_provider() == 0);
    return true;
}

/* The csr0 reset bit resets the LANCE; a machine reset clears csr0/csr1 and
 * the LANCE but keeps the (ROM) id_prom and the fitted slot. */
static bool test_reset(void)
{
    setup();
    wr16(eim0, 0x202, 0x0040);
    wr16(eim0, 0x200, 0x006);                       /* MEDIA | SQUELCH */
    lance_up();
    REQUIRE(stub_asserted);

    /* csr0 bit 0 (EIM_RESET): resets the LANCE, drops the interrupt. */
    wr16(eim0, 0x200, 0x001);
    REQUIRE(!stub_asserted);
    REQUIRE(vector_provider() == 0);
    /* The media/squelch configuration is not stored in the reset pulse. */
    REQUIRE(rd16(eim0, 0x200) == 0x001);

    /* Machine reset: registers and LANCE clear, the card stays fitted. */
    wr16(eim0, 0x200, 0x006);
    c4000_eim_reset();
    REQUIRE(rd16(eim0, 0x200) == 0);
    REQUIRE(rd16(eim0, 0x202) == 0);
    REQUIRE(rd16(eim0, 0x000) == C4000_EIM_TYPE);   /* id_prom survives */
    REQUIRE(!stub_asserted);
    /* The slot is still usable. */
    wr16(eim0, 0x202, 0x0050);
    REQUIRE(rd16(eim0, 0x202) == 0x0050);
    return true;
}

/* --nim parsing: an explicit eim@SLOT takes that slot; a bare eim (no @SLOT)
 * takes the lowest slot still free -- the AGS --card rule. (main.c fits the
 * @SLOT cards first, so a bare eim here sees the slots already taken.) */
static bool test_parse_nim(void)
{
    const char *nim[C4000_EIM_SLOTS] = { NULL, NULL, NULL };
    char eim[] = "eim";
    /* bare eim -> the lowest free slot, 0 */
    REQUIRE(c4000_parse_nim(eim, nim) == 0);
    REQUIRE(nim[0] != NULL);
    REQUIRE(nim[1] == NULL && nim[2] == NULL);
    /* an explicit slot is honoured even with a lower slot free */
    char e2[] = "eim@2";
    REQUIRE(c4000_parse_nim(e2, nim) == 0);
    REQUIRE(nim[2] != NULL && nim[1] == NULL);
    /* bare eim -> the next free slot, 1 */
    char eim2[] = "eim";
    REQUIRE(c4000_parse_nim(eim2, nim) == 0);
    REQUIRE(nim[1] != NULL);
    /* all three slots are taken: a further bare eim is refused */
    char eim3[] = "eim";
    REQUIRE(c4000_parse_nim(eim3, nim) == -1);
    return true;
}

int main(void)
{
    log_verbosity = LOG_ERROR;   /* the card's init log is not test output */
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "id-prom", test_id_prom },
        { "csr1-vector", test_csr1_vector },
        { "irq-vector", test_irq_vector },
        { "reset", test_reset },
        { "parse-nim", test_parse_nim },
    };
    unsigned passed = 0, failed = 0;
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        bool okay = tests[i].run();
        printf("%s c4000-eim-unit:%s\n", okay ? "PASS" : "FAIL", tests[i].name);
        if (okay) passed++; else failed++;
    }
    printf("c4000_eim_unit: %u passed, %u failed, 0 skipped\n", passed, failed);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}