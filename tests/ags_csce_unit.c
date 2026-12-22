/* Firmware-free regressions through the real CSC-E register file: the
 * right-justified transmit path, the CSR-driven interrupt line, the
 * unconnected-backend case and the CSR reset. Only the card's own
 * dependencies (the packet backend, the interrupt line, the snapshot
 * describer and the console logging hook) are replaced; the register file,
 * buffer bank and CSR logic are the device's own. Received frames (the RX
 * buffers) are injected through the net_recv stub below. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/ags_csce.h"
#include "host/net.h"
#include "intc.h"
#include "state.h"

/* Register/buffer offsets and CSR bits, as the guest sees them. */
enum { CSR = 0, ARAM = 0x600, TX = 0x800, RXA = 0x1000, RXB = 0x1800 };
enum { RBBA = 0x0400, RESET = 0x0100, JAM = 0x1000, ADDRESS = 0x0800,
       TRANSMIT = 0x2000, RECEIVE_A = 0x4000, RECEIVE_B = 0x8000,
       BINT = 0x0080, AINT = 0x0040, TINT = 0x0020, JINT = 0x0010 };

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

/* RX injection: frames the test hands to net_recv, standing in for the host
 * backend queue that ags_csce_poll drains. */
#define RXQ 8
static uint8_t rxq[RXQ][2048];
static size_t rxq_len[RXQ];
static int rxq_head, rxq_n;

static bool rx_inject(const uint8_t *frame, size_t len)
{
    if (rxq_n >= RXQ || len > sizeof rxq[0])
        return false;
    int idx = (rxq_head + rxq_n) % RXQ;
    memcpy(rxq[idx], frame, len);
    rxq_len[idx] = len;
    rxq_n++;
    return true;
}

ssize_t net_recv(netdev *n, uint8_t *buf, size_t max)
{
    (void)n;
    if (rxq_n == 0)
        return -1;
    size_t len = rxq_len[rxq_head];
    if (len > max)
        return -1;                /* oversized datagram: discarded, as net.c */
    memcpy(buf, rxq[rxq_head], len);
    rxq_head = (rxq_head + 1) % RXQ;
    rxq_n--;
    return (ssize_t)len;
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

/* Prepare the card to receive: a connected backend, the station address in
 * ARAM, and the receiver running (AMSW) with both RX buffers handed to the
 * card. The CSR is the driver's post-reset value. */
static void rx_setup(const uint8_t mac[6])
{
    setup();
    ags_csce_attach(0, stub_net);
    stub_connected = true;
    for (int i = 0; i < 6; i++)
        r->write8(r->opaque, ARAM + i, mac[i]);
    csr_write(ADDRESS | RECEIVE_A | RECEIVE_B | BINT | AINT | 3);   /* 0xc8c3 */
    rxq_head = rxq_n = 0;
}

/* The status word at the head of RX buffer b (0 = A, 1 = B). */
static uint16_t rx_status(int b)
{
    uint32_t off = b ? RXB : RXA;
    return (uint16_t)((r->read8(r->opaque, off) << 8) |
                      r->read8(r->opaque, off + 1));
}

/* Whether RX buffer b holds `frame` right after its 2-byte status word. */
static bool rx_has(int b, const uint8_t *frame, size_t len)
{
    uint32_t off = (b ? RXB : RXA) + 2;
    for (size_t i = 0; i < len; i++)
        if (r->read8(r->opaque, off + i) != frame[i])
            return false;
    return true;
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

/* A broadcast frame is accepted (group bit) with status 0x4000 clear. */
static bool test_rx_broadcast(void)
{
    static const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    rx_setup(mac);
    uint8_t frame[60];
    memset(frame, 0xa5, sizeof frame);
    memset(frame, 0xff, 6);                  /* broadcast destination */
    REQUIRE(rx_inject(frame, sizeof frame));
    ags_csce_poll();
    REQUIRE((csr_read() & RECEIVE_A) == 0);  /* delivered into A */
    REQUIRE((csr_read() & RECEIVE_B) != 0);  /* B still free */
    REQUIRE((rx_status(0) & 0x4000) == 0);   /* broadcast: 0x4000 clear */
    REQUIRE((rx_status(0) & 0x7ff) == 66);   /* 60 + 6 */
    REQUIRE(rx_has(0, frame, sizeof frame));
    return true;
}

/* A multicast frame is accepted (group bit) with status 0x4000 set. */
static bool test_rx_multicast(void)
{
    static const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    rx_setup(mac);
    uint8_t frame[60];
    memset(frame, 0x5c, sizeof frame);
    frame[0] = 0x01; frame[1] = 0x00; frame[2] = 0x5e; frame[5] = 0x07;
    REQUIRE(rx_inject(frame, sizeof frame));
    ags_csce_poll();
    REQUIRE((csr_read() & RECEIVE_A) == 0);
    REQUIRE((rx_status(0) & 0x4000) != 0);   /* not broadcast: 0x4000 set */
    REQUIRE((rx_status(0) & 0x7ff) == 66);
    REQUIRE(rx_has(0, frame, sizeof frame));
    return true;
}

/* A foreign unicast (group bit clear, not ARAM) is dropped. */
static bool test_rx_filter(void)
{
    static const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    rx_setup(mac);
    uint8_t frame[60];
    memset(frame, 0x3b, sizeof frame);
    frame[0] = 0x02;                         /* unicast, group bit clear */
    frame[1] = 0x99; frame[2] = 0x99; frame[3] = 0x99;
    frame[4] = 0x99; frame[5] = 0x99;        /* not our ARAM */
    REQUIRE(rx_inject(frame, sizeof frame));
    ags_csce_poll();
    /* A delivered frame clears its buffer's ownership bit; both staying set
     * proves the foreign unicast was dropped. (The buffer contents are not
     * checked: RESET clears the CSR, not the 0x800-byte RX buffers, so they
     * may hold an earlier test's frame.) */
    REQUIRE((csr_read() & RECEIVE_A) != 0);
    REQUIRE((csr_read() & RECEIVE_B) != 0);
    return true;
}

/* DECnet rewrites the station address: after RESET and a new ARAM the new
 * address is accepted and the old one dropped. AROM is never used. */
static bool test_rx_address_change(void)
{
    static const uint8_t oldmac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    rx_setup(oldmac);
    csr_write(RESET);
    static const uint8_t newmac[6] = { 0xaa, 0x00, 0x04, 0x00, 0x03, 0x04 };
    for (int i = 0; i < 6; i++)
        r->write8(r->opaque, ARAM + i, newmac[i]);
    csr_write(ADDRESS | RECEIVE_A | RECEIVE_B | BINT | AINT | 3);
    rxq_head = rxq_n = 0;

    uint8_t f[60];
    memset(f, 0x77, sizeof f);
    memcpy(f, newmac, 6);
    REQUIRE(rx_inject(f, sizeof f));
    ags_csce_poll();
    REQUIRE((csr_read() & RECEIVE_A) == 0);  /* new address accepted into A */
    REQUIRE(rx_has(0, f, sizeof f));

    uint8_t g[60];
    memset(g, 0x88, sizeof g);
    memcpy(g, oldmac, 6);
    REQUIRE(rx_inject(g, sizeof g));
    ags_csce_poll();
    REQUIRE((csr_read() & RECEIVE_B) != 0);  /* old address dropped: B free */
    return true;
}

/* With both buffers full RBBA names the older one; refilling A makes B the
 * older. */
static bool test_rx_buffer_order(void)
{
    static const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    rx_setup(mac);
    uint8_t f[3][60];
    for (int i = 0; i < 3; i++) {
        memset(f[i], (uint8_t)(0x11 + i), sizeof f[i]);
        memset(f[i], 0xff, 6);               /* broadcast: always accepted */
    }
    /* Frame 1 -> A, frame 2 -> B: both full, A older (RBBA clear). */
    REQUIRE(rx_inject(f[0], sizeof f[0]));
    ags_csce_poll();
    REQUIRE(rx_has(0, f[0], sizeof f[0]));
    REQUIRE(rx_inject(f[1], sizeof f[1]));
    ags_csce_poll();
    REQUIRE(rx_has(1, f[1], sizeof f[1]));
    uint16_t csr = csr_read();
    REQUIRE((csr & RECEIVE_A) == 0);
    REQUIRE((csr & RECEIVE_B) == 0);         /* both full */
    REQUIRE((csr & RBBA) == 0);              /* A is older */
    /* Free A, keep B full, deliver frame 3: A refilled, B now the older. */
    csr_write(ADDRESS | RECEIVE_A | BINT | AINT | 3);
    REQUIRE(rx_inject(f[2], sizeof f[2]));
    ags_csce_poll();
    REQUIRE(rx_has(0, f[2], sizeof f[2]));   /* A holds the newer frame */
    REQUIRE(rx_has(1, f[1], sizeof f[1]));   /* B still holds frame 2 */
    REQUIRE((csr_read() & RBBA) != 0);       /* B is older */
    return true;
}

int main(void)
{
    const struct { const char *name; bool (*run)(void); } tests[] = {
        { "tx-right-justified", test_tx_right_justified },
        { "tx-irq", test_tx_irq },
        { "tx-unconnected", test_tx_unconnected },
        { "reset", test_reset },
        { "rx-broadcast", test_rx_broadcast },
        { "rx-multicast", test_rx_multicast },
        { "rx-filter", test_rx_filter },
        { "rx-address-change", test_rx_address_change },
        { "rx-buffer-order", test_rx_buffer_order }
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