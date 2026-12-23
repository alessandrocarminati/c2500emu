/* Firmware-free regressions for the S68562 AUX carrier and DTR: the
 * DCD a channel's ictsr reports, the DDCD change latch and its interrupt, and
 * the DTR hang-up. Only the device's own dependencies are replaced (the host
 * console, the AUX line, the interrupt line and the snapshot describer); the
 * register file, the FIFOs and the interrupt logic are the device's own. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/scc.h"
#include "host/auxline.h"
#include "host/console.h"
#include "intc.h"
#include "state.h"

/* Register offsets and bits, as the guest sees them.
 * Channel B starts at +0x20; the shared ICR and IVR live in channel A. */
enum { OMRA = 0x0b, ICTSRA = 0x1a, IVRA = 0x1e, ICRA = 0x1f,
       OMRB = 0x20 + 0x0b, ICTSRB = 0x20 + 0x1a, IERB = 0x20 + 0x1c };
enum { OMR_DTR = 0x02, ICTSR_DDCD = 0x20, ICTSR_DCD = 0x08, ICTSR_CTS = 0x04,
       IER_DCD_CTS = 0x80, ICR_VSTATUS = 0x04, ICR_B_ENABLE = 0x01 };

/* Host console stub: channel A input is never injected, output is captured
 * only to keep the link whole. */
static uint8_t con_out[64];
static size_t con_out_len;

int console_getc(void) { return -1; }

void console_putc(uint8_t c)
{
    if (con_out_len < sizeof con_out)
        con_out[con_out_len++] = c;
}

/* AUX line stub: --aux on/off, client up/down, one pending input byte, and a
 * hang-up counter. */
static bool aux_enabled, aux_connected;
static int  aux_in = -1;
static int  aux_hangups;

bool auxline_enabled(void) { return aux_enabled; }

bool auxline_connected(void) { return aux_connected; }

int auxline_getc(void)
{
    int v = aux_in;
    aux_in = -1;
    return v;
}

void auxline_putc(uint8_t c) { (void)c; }

void auxline_hangup(void) { aux_hangups++; }

/* Interrupt controller stub: record the last line state and the registered
 * vector provider. */
static int irq_level, irq_src;
static bool irq_asserted;
static intc_vector_fn vector_provider;

void intc_set_line(int level, enum irq_source src, bool asserted)
{
    irq_level = level;
    irq_src = src;
    irq_asserted = asserted;
}

void intc_set_vector_provider(int level, intc_vector_fn fn)
{
    (void)level;
    vector_provider = fn;
}

/* Snapshot stub: the device's state describer is not exercised here. */
void state_field(state *s, const char *tag, void *p, size_t len)
{
    (void)s; (void)tag; (void)p; (void)len;
}

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); \
        return false; \
    } \
} while (0)

static const io_region *r;

static uint8_t rd(uint32_t off) { return r->read8(r->opaque, off); }
static void wr(uint32_t off, uint8_t v) { r->write8(r->opaque, off, v); }

/* A clean SCC, no AUX client. */
static void setup(void)
{
    aux_enabled = false;
    aux_connected = false;
    aux_in = -1;
    aux_hangups = 0;
    con_out_len = 0;
    irq_level = irq_src = -1;
    irq_asserted = false;
    vector_provider = NULL;
    scc_init();
}

/* Channel B's DCD follows the AUX client; the change latch and the constant
 * carriers behave as specified. */
static bool test_dcd_follows(void)
{
    setup();
    /* Channel A, and B without --aux: constant DCD|CTS. */
    REQUIRE(rd(ICTSRA) == (ICTSR_DCD | ICTSR_CTS));
    REQUIRE(rd(ICTSRB) == (ICTSR_DCD | ICTSR_CTS));

    /* Without --aux the carrier does not follow anything: even a "connected"
     * client leaves B reading the constant. */
    aux_connected = true;
    scc_advance(0);
    REQUIRE(rd(ICTSRB) == (ICTSR_DCD | ICTSR_CTS));

    /* With --aux and no client: no carrier. */
    aux_enabled = true;
    aux_connected = false;
    scc_advance(0);
    REQUIRE(rd(ICTSRB) == ICTSR_CTS);

    /* Client up: DCD asserts and the change latches. */
    aux_connected = true;
    scc_advance(0);
    REQUIRE(rd(ICTSRB) == (ICTSR_DCD | ICTSR_CTS | ICTSR_DDCD));
    /* No further change: the latch stays where the guest left it. */
    scc_advance(0);
    REQUIRE(rd(ICTSRB) == (ICTSR_DCD | ICTSR_CTS | ICTSR_DDCD));

    /* Write-1-to-clear drops the latch, not the carrier. */
    wr(ICTSRB, ICTSR_DDCD);
    REQUIRE(rd(ICTSRB) == (ICTSR_DCD | ICTSR_CTS));
    wr(ICTSRB, 0);
    REQUIRE(rd(ICTSRB) == (ICTSR_DCD | ICTSR_CTS));

    /* Client down: DCD drops and the change latches again. */
    aux_connected = false;
    scc_advance(0);
    REQUIRE(rd(ICTSRB) == (ICTSR_CTS | ICTSR_DDCD));

    /* Channel A never moved. */
    REQUIRE(rd(ICTSRA) == (ICTSR_DCD | ICTSR_CTS));
    return true;
}

/* A DCD change pends type 2 when IER_DCD_CTS is set, and the write-1-to-clear
 * drops the interrupt. */
static bool test_ddcd_irq(void)
{
    setup();
    aux_enabled = true;
    aux_connected = false;
    scc_advance(0);                      /* dcd false, no latch yet */

    /* Arm the DCD/CTS interrupt on B; the shared ICR lets B interrupt and
     * reports the source in the vector (UARTIRQ1-8 = 0x40-0x47). */
    wr(IERB, IER_DCD_CTS);
    wr(ICRA, ICR_B_ENABLE | ICR_VSTATUS);
    wr(IVRA, 0x40);
    REQUIRE(!irq_asserted);

    aux_connected = true;
    scc_advance(0);                      /* DCD change -> ddcd -> type 2 */
    REQUIRE(irq_asserted);
    REQUIRE(irq_level == IRQ_LEVEL_SCC);
    REQUIRE(vector_provider != NULL);
    REQUIRE(vector_provider() == 0x46);  /* channel B (1<<2) | type 2, ivr 0x40 */

    /* Writing 1 to ICTSR_DDCD clears the latch and the interrupt. */
    wr(ICTSRB, ICTSR_DDCD);
    REQUIRE(!irq_asserted);

    /* With IER_DCD_CTS clear, a DCD change raises nothing. */
    wr(IERB, 0);
    aux_connected = false;
    scc_advance(0);
    REQUIRE(!irq_asserted);
    return true;
}

/* Dropping DTR (omr bit 1) on channel B hangs up the AUX client; only a
 * 1->0 transition acts, and channel A never hangs up. */
static bool test_dtr_hangup(void)
{
    setup();
    REQUIRE(aux_hangups == 0);
    wr(OMRB, OMR_DTR);                   /* 0 -> 1: no hang-up */
    REQUIRE(aux_hangups == 0);
    wr(OMRB, 0);                         /* 1 -> 0: hang up */
    REQUIRE(aux_hangups == 1);
    wr(OMRB, OMR_DTR);                   /* 0 -> 1 again */
    REQUIRE(aux_hangups == 1);
    wr(OMRB, 0);                         /* 1 -> 0: hang up again */
    REQUIRE(aux_hangups == 2);

    /* Channel A's DTR has no AUX client to hang up. */
    wr(OMRA, OMR_DTR);
    wr(OMRA, 0);
    REQUIRE(aux_hangups == 2);
    return true;
}

/* DTR low from the start must not hang up: the boot value (omr=0x01)
 * and any write that keeps DTR low are inert. */
static bool test_dtr_low_at_start(void)
{
    setup();
    REQUIRE(aux_hangups == 0);           /* reset: omr=0, DTR low */
    wr(OMRB, 0x01);                      /* boot value: RTS on, DTR low */
    REQUIRE(aux_hangups == 0);
    wr(OMRB, 0x00);                      /* DTR still low */
    REQUIRE(aux_hangups == 0);
    wr(OMRB, 0x01);
    wr(OMRB, 0x00);
    REQUIRE(aux_hangups == 0);
    return true;
}

int main(void)
{
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "dcd-follows", test_dcd_follows },
        { "ddcd-irq", test_ddcd_irq },
        { "dtr-hangup", test_dtr_hangup },
        { "dtr-low-at-start", test_dtr_low_at_start }
    };
    unsigned passed = 0, failed = 0;
    r = scc_region();
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        bool okay = tests[i].run();
        printf("%s ags-scc-unit:%s\n", okay ? "PASS" : "FAIL", tests[i].name);
        if (okay) passed++; else failed++;
    }
    printf("ags_scc_unit: %u passed, %u failed, 0 skipped\n", passed, failed);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}