/* Firmware-free regressions through the real CSC-E register file: the
 * right-justified transmit path, the CSR-driven interrupt line, the
 * unconnected-backend case and the CSR reset. Only the card's own
 * dependencies (the packet backend, the interrupt line, the snapshot
 * describer and the console logging hook) are replaced; the register file,
 * buffer bank and CSR logic are the device's own. Received frames (the RX
 * buffers) are not modelled yet, so nothing is delivered here. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/ags_csce.h"
#include "host/net.h"
#include "intc.h"
#include "state.h"

/* Register/buffer offsets and CSR bits, as the guest sees them. */
enum { CSR = 0, TX = 0x800 };
enum { RESET = 0x0100, JAM = 0x1000, ADDRESS = 0x0800, TRANSMIT = 0x2000,
       RECEIVE_A = 0x4000, RECEIVE_B = 0x8000, BINT = 0x0080, AINT = 0x0040,
       TINT = 0x0020, JINT = 0x0010 };

bool console_is_raw(void) { return false; }

/* Packet backend stubs. The card is handed a pointer to a dummy object as a
 * "connected" or "none" backend; the stubs never dereference it. */
static int netdev_stub_obj;
static netdev *const stub_net = (netdev *)&netdev_stub_obj;
static bool stub_connected;
static uint8_t sent[0x800];
static size_t sent_len;
static int sent_count;

void net_send(netdev *n, const uint8_t *frame, size_t len)
{
    (void)n;
    sent_count++;
    if (len > sizeof sent)
        len = sizeof sent;
    sent_len = len;
    memcpy(sent, frame, len);
}

ssize_t net_recv(netdev *n, uint8_t *buf, size_t max)
{
    (void)n; (void)buf; (void)max;
    return -1;                    /* the device models no receive path */
}

bool net_connected(const netdev *n) { return n != NULL && stub_connected; }

/* Interrupt controller stub: record the last line state. */
static int irq_level, irq_src;
static bool irq_asserted;

void intc_set_line(int level, enum irq_source src, bool asserted)
{
    irq_level = level;
    irq_src = src;
    irq_asserted = asserted;
}

/* Snapshot stub: the card's state describer is not exercised here. */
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

static uint16_t csr_read(void)
{
    return (uint16_t)((r->read8(r->opaque, CSR) << 8) |
                      r->read8(r->opaque, CSR + 1));
}

static void csr_write(uint16_t v) { r->write16(r->opaque, CSR, v); }

/* A clean card: no backend, CSR cleared. The capture state is reset after the
 * reset write so each case starts from a known line state. */
static void setup(void)
{
    ags_csce_attach(0, NULL);
    csr_write(RESET);
    sent_count = 0;
    sent_len = 0;
    memset(sent, 0, sizeof sent);
    stub_connected = false;
    irq_level = irq_src = -1;
    irq_asserted = false;
}

/* The driver right-justifies the frame in the TX buffer and puts its start
 * offset, 0x800 - length, in the first word; TBSW then sends it. A 60-byte
 * frame at offset 0x7C4 must arrive unchanged and clear TBSW. */
static bool test_tx_right_justified(void)
{
    setup();
    ags_csce_attach(0, stub_net);
    stub_connected = true;
    const size_t len = 60;
    const uint16_t off = (uint16_t)(0x800u - len);    /* 0x7C4 */
    uint8_t frame[60];
    for (size_t i = 0; i < len; i++)
        frame[i] = (uint8_t)(i * 7 + 3);
    r->write16(r->opaque, TX, off);
    for (size_t i = 0; i < len; i++)
        r->write8(r->opaque, TX + off + i, frame[i]);
    csr_write(TRANSMIT);
    REQUIRE(sent_count == 1);
    REQUIRE(sent_len == len);
    REQUIRE(memcmp(sent, frame, len) == 0);
    REQUIRE((csr_read() & TRANSMIT) == 0);   /* send completed: TBSW clear */
    return true;
}

/* The line follows the CSR at all times: TINT set with TBSW clear raises it,
 * clearing TINT drops it. */
static bool test_tx_irq(void)
{
    setup();
    csr_write(TINT);
    REQUIRE(irq_level == IRQ_LEVEL_LANCE);
    REQUIRE(irq_src == IRQ_SRC_CSCE);
    REQUIRE(irq_asserted == true);
    csr_write(0);
    REQUIRE(irq_asserted == false);
    return true;
}

/* With no connected backend the card stays busy: TBSW is never cleared and
 * nothing leaves the card, even with a valid right-justified frame. */
static bool test_tx_unconnected(void)
{
    setup();
    ags_csce_attach(0, stub_net);
    stub_connected = false;      /* a "none" backend: present but not linked */
    const size_t len = 60;
    const uint16_t off = (uint16_t)(0x800u - len);
    r->write16(r->opaque, TX, off);
    for (size_t i = 0; i < len; i++)
        r->write8(r->opaque, TX + off + i, (uint8_t)(i * 5 + 1));
    csr_write(TRANSMIT);
    REQUIRE(sent_count == 0);
    REQUIRE((csr_read() & TRANSMIT) != 0);   /* TBSW stays set */
    return true;
}

/* The CSR RESET bit clears the CSR and drops the line. */
static bool test_reset(void)
{
    setup();
    csr_write(TINT);             /* raise the line */
    REQUIRE(irq_asserted == true);
    csr_write(RESET);
    REQUIRE(csr_read() == 0);
    REQUIRE(irq_asserted == false);
    return true;
}

int main(void)
{
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "tx-right-justified", test_tx_right_justified },
        { "tx-irq", test_tx_irq },
        { "tx-unconnected", test_tx_unconnected },
        { "reset", test_reset }
    };
    unsigned passed = 0, failed = 0;
    log_verbosity = LOG_ERROR;
    uint8_t mac[6];
    ags_csce_default_mac(0, mac);
    r = ags_csce_region(0, mac);
    if (!r) {
        fprintf(stderr, "FAIL ags-csce-unit:fixture\n");
        failed++;
    } else {
        for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
            bool okay = tests[i].run();
            printf("%s ags-csce-unit:%s\n", okay ? "PASS" : "FAIL", tests[i].name);
            if (okay) passed++; else failed++;
        }
    }
    printf("ags_csce_unit: %u passed, %u failed, 0 skipped\n", passed, failed);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}