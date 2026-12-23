/*
 * udpswitch - an Ethernet learning switch whose ports are UDP endpoints.
 *
 * c2500emu's "--eth0 udp:LPORT:HOST:RPORT" backend sends every Ethernet
 * frame (no FCS) as one datagram to HOST:RPORT and accepts frames from
 * anyone on LPORT. Pointing several emulators' RPORT at this program puts
 * them on one LAN:
 *
 *     udpswitch --listen 4000
 *     c2500emu ... --eth0 udp:5001:127.0.0.1:4000 --mac 0000.0c00.0100
 *     c2500emu ... --eth0 udp:5002:127.0.0.1:4000 --mac 0000.0c00.0200
 *
 * Each --listen socket is a separate segment (broadcast domain). A port is
 * one peer address (IP:port) on a segment: learned from the first datagram
 * it sends, or declared with --port so that it receives floods before it
 * has sent anything. The switch learns source MACs and forwards known
 * unicast to one port; broadcast, multicast and unknown unicast go to every
 * other port of the segment. --hub floods everything.
 *
 * With --fr-config it is also a Frame Relay switch (the DCE side) for
 * serial ports running "encapsulation frame-relay": LMI and PVCs between
 * (port, DLCI) pairs, see the Frame Relay section below.
 *
 * See docs/plan-udpswitch.md. Plain C11 + POSIX, no dependencies.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define MAX_SEGS    16
#define MAX_PORTS   128
#define MAX_MACS    4096
#define MAX_FRAME   1536          /* 1518 + VLAN tag, rounded up; larger are dropped */
#define MIN_FRAME   14

struct seg {
    bool     used;
    bool     from_config;     /* a "vlan" line of the config file (else --listen) */
    int      vlan;            /* VLAN ID, 0 for --listen segments */
    char     name[32];
    char     addr_text[64];
    int      fd;
    uint64_t dropped;         /* runts, oversize, unknown-port-full */
};

struct port {
    bool     used, is_static, from_config;
    int      seg;
    char     name[32];
    struct sockaddr_storage addr;
    socklen_t alen;
    double   last_rx;
    uint64_t rx_frames, rx_bytes, tx_frames, tx_bytes;
};

/* The scale is a handful of routers: a linear table is plenty. */
struct mac {
    bool     used;
    int      seg, port;
    uint8_t  mac[6];
    double   seen;
};

static struct seg  segs[MAX_SEGS];
static int         n_segs;          /* slots in use or once used; check .used */
static struct port ports[MAX_PORTS];
static struct mac  macs[MAX_MACS];

static bool   hub;
static int    verbose;
static double age_s = 300, port_timeout_s = 300;
static FILE  *pcap;
static volatile sig_atomic_t want_stats, want_quit, want_reload;
static uint64_t learned_ports;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void logv(int level, const char *fmt, ...)
{
    if (verbose < level)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("udpswitch: ", stderr);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static const char *addr_str(const struct sockaddr_storage *a)
{
    static char buf[4][80];
    static int k;
    char *b = buf[k++ % 4], host[64], serv[16];
    if (getnameinfo((const struct sockaddr *)a, sizeof *a, host, sizeof host, serv, sizeof serv,
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0)
        snprintf(b, 80, "?");
    else
        snprintf(b, 80, a->ss_family == AF_INET6 ? "[%s]:%s" : "%s:%s", host, serv);
    return b;
}

static const char *mac_str(const uint8_t *m)
{
    static char buf[4][20];
    static int k;
    char *b = buf[k++ % 4];
    snprintf(b, 20, "%02x%02x.%02x%02x.%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

static bool same_addr(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
    if (a->ss_family != b->ss_family)
        return false;
    if (a->ss_family == AF_INET) {
        const struct sockaddr_in *x = (const void *)a, *y = (const void *)b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const struct sockaddr_in6 *x = (const void *)a, *y = (const void *)b;
    return x->sin6_port == y->sin6_port && !memcmp(&x->sin6_addr, &y->sin6_addr, 16);
}

/* "HOST:PORT", "[V6]:PORT" or "PORT" (host defaults to 127.0.0.1).
 * Returns false with a message in err (config reload must not exit). */
static bool resolve_try(const char *spec, struct sockaddr_storage *out, socklen_t *len,
                        bool passive, char *err, size_t errlen)
{
    char host[128] = "127.0.0.1", serv[16];
    const char *colon = strrchr(spec, ':');
    if (!colon) {
        snprintf(serv, sizeof serv, "%s", spec);
    } else {
        size_t hl = (size_t)(colon - spec);
        if (hl >= sizeof host) {
            snprintf(err, errlen, "address too long: %s", spec);
            return false;
        }
        memcpy(host, spec, hl);
        host[hl] = 0;
        if (host[0] == '[' && hl > 1 && host[hl - 1] == ']') {
            memmove(host, host + 1, hl - 2);
            host[hl - 2] = 0;
        }
        snprintf(serv, sizeof serv, "%s", colon + 1);
    }
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM,
                              .ai_flags = passive ? AI_PASSIVE : 0 }, *res;
    int r = getaddrinfo(host, serv, &hints, &res);
    if (r != 0) {
        snprintf(err, errlen, "cannot resolve %s: %s", spec, gai_strerror(r));
        return false;
    }
    memcpy(out, res->ai_addr, res->ai_addrlen);
    *len = res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

static void resolve(const char *spec, struct sockaddr_storage *out, socklen_t *len, bool passive)
{
    char err[200];
    if (!resolve_try(spec, out, len, passive, err, sizeof err))
        die("%s", err);
}

/* ---- segments and ports ---------------------------------------------------- */

static void add_segment(const char *arg)
{
    if (n_segs == MAX_SEGS)
        die("too many segments (max %d)", MAX_SEGS);
    struct seg *s = &segs[n_segs];
    const char *eq = strchr(arg, '=');
    if (eq) {
        snprintf(s->name, sizeof s->name, "%.*s", (int)(eq - arg), arg);
        arg = eq + 1;
    } else {
        snprintf(s->name, sizeof s->name, "seg%d", n_segs);
    }
    for (int i = 0; i < n_segs; i++)
        if (segs[i].used && !strcmp(segs[i].name, s->name))
            die("segment name %s used twice", s->name);
    struct sockaddr_storage a;
    socklen_t alen;
    resolve(arg, &a, &alen, true);
    s->fd = socket(a.ss_family, SOCK_DGRAM, 0);
    if (s->fd < 0 || bind(s->fd, (struct sockaddr *)&a, alen) < 0)
        die("cannot listen on %s: %s", arg, strerror(errno));
    snprintf(s->addr_text, sizeof s->addr_text, "%s", addr_str(&a));
    s->used = true;
    n_segs++;
}

static int find_segment(const char *name)
{
    for (int i = 0; i < n_segs; i++)
        if (segs[i].used && !strcmp(segs[i].name, name))
            return i;
    die("unknown segment %s (define it with --listen %s=...)", name, name);
    return -1;
}

static int new_port(int seg, const struct sockaddr_storage *a, socklen_t alen,
                    const char *name, bool is_static)
{
    for (int i = 0; i < MAX_PORTS; i++) {
        struct port *p = &ports[i];
        if (p->used)
            continue;
        memset(p, 0, sizeof *p);
        p->used = true;
        p->is_static = is_static;
        p->seg = seg;
        p->addr = *a;
        p->alen = alen;
        p->last_rx = now_s();
        if (name)
            snprintf(p->name, sizeof p->name, "%s", name);
        else
            snprintf(p->name, sizeof p->name, "p%llu", (unsigned long long)++learned_ports);
        return i;
    }
    return -1;
}

/* --port [SEG/]NAME=HOST:PORT */
static void add_static_port(const char *arg)
{
    char buf[256];
    snprintf(buf, sizeof buf, "%s", arg);
    char *eq = strchr(buf, '=');
    if (!eq)
        die("--port expects [SEGMENT/]NAME=HOST:PORT, got %s", arg);
    *eq = 0;
    char *name = buf, *slash = strchr(buf, '/');
    int seg = 0;
    if (slash) {
        *slash = 0;
        seg = find_segment(buf);
        name = slash + 1;
    }
    if (!n_segs)
        die("--port needs a --listen before it");
    struct sockaddr_storage a;
    socklen_t alen;
    resolve(eq + 1, &a, &alen, false);
    if (new_port(seg, &a, alen, name, true) < 0)
        die("too many ports");
}

static void drop_port(int i, const char *why)
{
    logv(1, "port %s (%s) on %s removed: %s", ports[i].name, addr_str(&ports[i].addr),
         segs[ports[i].seg].name, why);
    for (int m = 0; m < MAX_MACS; m++)
        if (macs[m].used && macs[m].port == i)
            macs[m].used = false;
    ports[i].used = false;
}

/* ---- MAC table ---------------------------------------------------------------- */

static int lookup_mac(int seg, const uint8_t *mac, double now)
{
    for (int i = 0; i < MAX_MACS; i++)
        if (macs[i].used && macs[i].seg == seg && !memcmp(macs[i].mac, mac, 6)) {
            if (now - macs[i].seen > age_s) {
                macs[i].used = false;
                return -1;
            }
            return macs[i].port;
        }
    return -1;
}

static void learn(int seg, const uint8_t *mac, int port, double now)
{
    int free_slot = -1, oldest = 0;
    for (int i = 0; i < MAX_MACS; i++) {
        struct mac *m = &macs[i];
        if (!m->used) {
            if (free_slot < 0)
                free_slot = i;
            continue;
        }
        if (m->seg == seg && !memcmp(m->mac, mac, 6)) {
            if (m->port != port)
                logv(1, "%s: %s moved from port %s to %s", segs[seg].name, mac_str(mac),
                     ports[m->port].name, ports[port].name);
            m->port = port;
            m->seen = now;
            return;
        }
        if (m->seen < macs[oldest].seen)
            oldest = i;
    }
    int i = free_slot >= 0 ? free_slot : oldest;    /* full: evict the stalest */
    macs[i] = (struct mac){ .used = true, .seg = seg, .port = port, .seen = now };
    memcpy(macs[i].mac, mac, 6);
    logv(2, "%s: learned %s on port %s", segs[seg].name, mac_str(mac), ports[port].name);
}

/* ---- pcap --------------------------------------------------------------------- */

/* classic pcap, microsecond timestamps; link type 1 Ethernet, 107 Frame Relay */
static FILE *pcap_open(const char *path, uint32_t linktype)
{
    FILE *fp = fopen(path, "wb");
    if (!fp)
        die("cannot create %s: %s", path, strerror(errno));
    uint32_t hdr[6] = { 0xa1b2c3d4, 0x00040002, 0, 0, 65535, linktype };
    fwrite(hdr, sizeof hdr, 1, fp);
    fflush(fp);
    return fp;
}

static void pcap_write(FILE *fp, const uint8_t *f, size_t len)
{
    if (!fp)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t rec[4] = { (uint32_t)ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000),
                        (uint32_t)len, (uint32_t)len };
    fwrite(rec, sizeof rec, 1, fp);
    fwrite(f, 1, len, fp);
    fflush(fp);                       /* readable while running (tcpdump -r, wireshark) */
}

/* ---- forwarding --------------------------------------------------------------- */

static void send_to(int pi, const uint8_t *f, size_t len)
{
    struct port *p = &ports[pi];
    if (sendto(segs[p->seg].fd, f, len, 0, (struct sockaddr *)&p->addr, p->alen) < 0) {
        logv(2, "send to %s failed: %s", p->name, strerror(errno));
        return;
    }
    p->tx_frames++;
    p->tx_bytes += len;
}

static void receive(int seg)
{
    uint8_t f[MAX_FRAME + 1];
    struct sockaddr_storage from;
    socklen_t flen = sizeof from;
    ssize_t n = recvfrom(segs[seg].fd, f, sizeof f, 0, (struct sockaddr *)&from, &flen);
    if (n < 0)
        return;
    double now = now_s();

    int in = -1;
    for (int i = 0; i < MAX_PORTS; i++)
        if (ports[i].used && ports[i].seg == seg && same_addr(&ports[i].addr, &from)) {
            in = i;
            break;
        }
    if (in < 0) {
        in = new_port(seg, &from, flen, NULL, false);
        if (in < 0) {
            segs[seg].dropped++;
            return;
        }
        logv(1, "%s: new port %s at %s", segs[seg].name, ports[in].name, addr_str(&from));
    }
    struct port *p = &ports[in];
    p->last_rx = now;
    p->rx_frames++;
    p->rx_bytes += (uint64_t)n;
    if (n < MIN_FRAME || n > MAX_FRAME) {
        segs[seg].dropped++;
        logv(2, "%s: dropped a %zd-byte frame from %s", segs[seg].name, n, p->name);
        return;
    }
    pcap_write(pcap, f, (size_t)n);

    const uint8_t *dst = f, *src = f + 6;
    if (!(src[0] & 1))
        learn(seg, src, in, now);
    int out = (hub || (dst[0] & 1)) ? -1 : lookup_mac(seg, dst, now);
    if (out == in)
        return;                       /* destination is on the port it came from */
    if (out >= 0) {
        send_to(out, f, (size_t)n);
        return;
    }
    for (int i = 0; i < MAX_PORTS; i++)
        if (ports[i].used && ports[i].seg == seg && i != in)
            send_to(i, f, (size_t)n);
}

/* ---- Frame Relay ----------------------------------------------------------------
 *
 * The switch is the Frame Relay network (DCE) for routers whose serial port
 * runs "encapsulation frame-relay". The emulator's serial backend sends one
 * HDLC frame per datagram, without flags or FCS, so every datagram starts
 * with the 2-byte Q.922 address:
 *
 *     byte 0: DLCI[9:4] << 2 | C/R << 1 | EA=0
 *     byte 1: DLCI[3:0] << 4 | FECN << 3 | BECN << 2 | DE << 1 | EA=1
 *
 * DLCIs are local to an interface, so each Frame Relay port is its own UDP
 * socket (one router serial port). Ports and PVCs come from a config file
 * (--fr-config), re-read on SIGHUP.
 *
 * LMI: the switch answers STATUS ENQUIRY with STATUS, as IOS's own Frame
 * Relay switch does. A PVC is active while the ports at both ends
 * are up, i.e. their router polled LMI within --fr-timeout seconds (ports
 * with "lmi none" count as up once their router is known).
 */

#define MAX_FR_PORTS  64
#define MAX_PVCS      512
#define FR_MAX_FRAME  4608
#define FR_MIN_DLCI   16
#define FR_MAX_DLCI   1007

enum { LMI_NONE, LMI_AUTO, LMI_CISCO, LMI_ANSI, LMI_Q933 };
static const char *const lmi_names[] = { "none", "auto", "cisco", "ansi", "q933" };

/* LMI constants */
#define LMI_UI            0x03
#define LMI_PD_CISCO      0x09
#define LMI_PD_Q933       0x08     /* ANSI and Q.933 */
#define LMI_LOCK_SHIFT    0x95     /* ANSI only */
#define LMI_STATUS_ENQ    0x75
#define LMI_STATUS        0x7d
#define LMI_REPORT_FULL   0x00
#define LMI_REPORT_KA     0x01
#define PVC_ACTIVE_BIT    0x02
#define PVC_NEW_BIT       0x08

struct frport {
    bool     used;
    char     name[32], listen_text[64];
    int      fd;
    struct sockaddr_storage peer;
    socklen_t plen;
    bool     peer_known, peer_static;
    int      lmi_cfg, lmi;        /* configured; in use (auto: LMI_AUTO until detected) */
    uint8_t  myseq, yoursseen;    /* DCE keepalive sequence numbers */
    bool     full_req;            /* a PVC changed: next STATUS is a full report */
    double   last_enq;            /* last valid STATUS ENQUIRY; < 0: never */
    uint64_t rx_frames, rx_bytes, tx_frames, tx_bytes;
    uint64_t enq, status_sent, full_sent, lmi_errors, dropped;
};

struct pvc {
    bool     used;
    int      port[2], dlci[2];
    bool     isnew[2];            /* NEW bit for the router at end i */
    bool     reported[2];         /* reported with NEW in a full status */
    bool     active;              /* as last computed */
    uint64_t frames[2], bytes[2]; /* forwarded from end i */
    uint64_t dropped;             /* arrived while inactive */
};

static struct frport frports[MAX_FR_PORTS];
static struct pvc    pvcs[MAX_PVCS];
static const char   *fr_config_path;
static double        fr_timeout_s = 30;   /* N393 x T392 = 2 x 15 s, IOS DCE defaults */
static FILE         *fr_pcap;

static int  fr_q922_dlci(const uint8_t *f) { return (f[0] >> 2) << 4 | f[1] >> 4; }

static void fr_set_dlci(uint8_t *f, int dlci)
{
    f[0] = (uint8_t)((dlci >> 4) << 2 | (f[0] & 0x03));
    f[1] = (uint8_t)((dlci & 0x0f) << 4 | (f[1] & 0x0f));
}

static bool fr_port_up(const struct frport *p, double now)
{
    if (!p->peer_known)
        return false;
    if (p->lmi_cfg == LMI_NONE)
        return true;
    return p->last_enq >= 0 && now - p->last_enq <= fr_timeout_s;
}

static void fr_send(int pi, const uint8_t *f, size_t len)
{
    struct frport *p = &frports[pi];
    if (!p->peer_known)
        return;
    if (sendto(p->fd, f, len, 0, (struct sockaddr *)&p->peer, p->plen) < 0) {
        logv(2, "fr: send to %s failed: %s", p->name, strerror(errno));
        return;
    }
    p->tx_frames++;
    p->tx_bytes += len;
}

/* the PVC end on (port, dlci): index into pvcs, end in *side; -1 if none */
static int fr_find_pvc(int port, int dlci, int *side)
{
    for (int i = 0; i < MAX_PVCS; i++)
        for (int e = 0; e < 2; e++)
            if (pvcs[i].used && pvcs[i].port[e] == port && pvcs[i].dlci[e] == dlci) {
                *side = e;
                return i;
            }
    return -1;
}

static void fr_update_pvcs(double now);

/* Answer a STATUS ENQUIRY: f is the whole frame, dlci its address. */
static void fr_lmi(int pi, const uint8_t *f, size_t n, int dlci, double now)
{
    struct frport *p = &frports[pi];
    int type;
    if (n < 6 || f[2] != LMI_UI || f[4] != 0)
        goto bad;
    if (dlci == 1023 && f[3] == LMI_PD_CISCO)
        type = LMI_CISCO;
    else if (dlci == 0 && f[3] == LMI_PD_Q933)
        type = n > 6 && f[6] == LMI_LOCK_SHIFT ? LMI_ANSI : LMI_Q933;
    else
        goto bad;
    if (f[5] != LMI_STATUS_ENQ)
        goto bad;
    if (p->lmi_cfg == LMI_AUTO && type != p->lmi) {
        /* auto answers every enquiry in its own type. IOS autosense sends
         * ANSI, Q.933 and Cisco enquiries in one burst and keeps the type
         * whose reply carries its latest sequence number. */
        p->lmi = type;
        logv(1, "fr: port %s: LMI type %s", p->name, lmi_names[type]);
    }
    if (type != p->lmi) {
        /* a port configured for another type: no answer, as on a real switch */
        logv(2, "fr: port %s: ignored %s enquiry (port runs %s)", p->name, lmi_names[type],
             lmi_names[p->lmi]);
        return;
    }
    size_t o = type == LMI_ANSI ? 7 : 6;
    uint8_t rid = type == LMI_Q933 ? 0x51 : 0x01, kid = type == LMI_Q933 ? 0x53 : 0x03;
    /* report type IE, then keepalive IE, nothing else */
    if (n != o + 7 || f[o] != rid || f[o + 1] != 1 ||
        (f[o + 2] != LMI_REPORT_FULL && f[o + 2] != LMI_REPORT_KA) ||
        f[o + 3] != kid || f[o + 4] != 2)
        goto bad;
    uint8_t cur = f[o + 5], seen = f[o + 6];
    bool was_up = fr_port_up(p, now);
    p->enq++;
    p->last_enq = now;
    p->yoursseen = cur;
    if (seen == p->myseq) {
        /* the router saw our last STATUS: NEW bits that went out are known */
        for (int i = 0; i < MAX_PVCS; i++)
            for (int e = 0; e < 2; e++)
                if (pvcs[i].used && pvcs[i].port[e] == pi && pvcs[i].reported[e])
                    pvcs[i].isnew[e] = pvcs[i].reported[e] = false;
    }
    if (!was_up) {
        logv(1, "fr: port %s: LMI up (%s)", p->name, lmi_names[type]);
        fr_update_pvcs(now);          /* report the PVCs active in this very reply */
    }

    bool full = f[o + 2] == LMI_REPORT_FULL || p->full_req;
    /* A PVC may have both ends on this port, so one port can carry up
     * to 2 * MAX_PVCS status entries; size the reply buffer for that worst
     * case. The loop below still cuts the report at one full frame. */
    uint8_t r[16 + 2 * MAX_PVCS * 8];
    size_t k = 0;
    if (type == LMI_CISCO) {
        r[k++] = 0xfc; r[k++] = 0xf1;                   /* DLCI 1023 */
        r[k++] = LMI_UI; r[k++] = LMI_PD_CISCO;
    } else {
        r[k++] = 0x00; r[k++] = 0x01;                   /* DLCI 0 */
        r[k++] = LMI_UI; r[k++] = LMI_PD_Q933;
    }
    r[k++] = 0;                                         /* call reference */
    r[k++] = LMI_STATUS;
    if (type == LMI_ANSI)
        r[k++] = LMI_LOCK_SHIFT;
    r[k++] = rid; r[k++] = 1; r[k++] = full ? LMI_REPORT_FULL : LMI_REPORT_KA;
    if (++p->myseq == 0)
        p->myseq = 1;                                   /* 1..255, never 0 */
    r[k++] = kid; r[k++] = 2; r[k++] = p->myseq; r[k++] = p->yoursseen;
    if (full) {
        /* one PVC IE per DLCI of this port, ascending (ANSI DTEs check) */
        int last = -1;
        bool cut = false;
        size_t need = (type == LMI_CISCO) ? 8 : 5;   /* bytes one PVC IE adds */
        for (;;) {
            int best = -1, bside = 0;
            for (int i = 0; i < MAX_PVCS; i++)
                for (int e = 0; e < 2; e++)
                    if (pvcs[i].used && pvcs[i].port[e] == pi && pvcs[i].dlci[e] > last &&
                        (best < 0 || pvcs[i].dlci[e] < pvcs[best].dlci[bside])) {
                        best = i;
                        bside = e;
                    }
            if (best < 0)
                break;
            /* A port with many same-port PVCs has more entries than one
             * frame holds; stop before an entry that would run the reply past
             * FR_MAX_FRAME rather than write past it. */
            if (k + need > FR_MAX_FRAME) {
                cut = true;
                break;
            }
            struct pvc *v = &pvcs[best];
            int d = v->dlci[bside];
            last = d;
            uint8_t st = (v->active ? PVC_ACTIVE_BIT : 0) | (v->isnew[bside] ? PVC_NEW_BIT : 0);
            if (v->isnew[bside])
                v->reported[bside] = true;
            if (type == LMI_CISCO) {
                /* id 7, length 6: DLCI (binary), status, bandwidth (3 bytes, 0) */
                r[k++] = 0x07; r[k++] = 6;
                r[k++] = (uint8_t)(d >> 8); r[k++] = (uint8_t)d;
                r[k++] = st; r[k++] = 0; r[k++] = 0; r[k++] = 0;
            } else {
                /* id 7 (ANSI) or 0x57 (Q.933), length 3: Q.933 DLCI octets, status */
                uint16_t q = (uint16_t)(((d & 0x3f0) << 4) | ((d & 0x0f) << 3) | 0x80);
                r[k++] = type == LMI_Q933 ? 0x57 : 0x07; r[k++] = 3;
                r[k++] = (uint8_t)(q >> 8); r[k++] = (uint8_t)q;
                r[k++] = st | 0x80;
            }
        }
        if (cut)
            logv(1, "fr: port %s: full status report cut at %zu bytes (limit %d)",
                 p->name, k, FR_MAX_FRAME);
        p->full_req = false;
        p->full_sent++;
    }
    p->status_sent++;
    if (fr_pcap)
        pcap_write(fr_pcap, r, k);
    fr_send(pi, r, k);
    return;
bad:
    p->lmi_errors++;
    logv(2, "fr: port %s: bad LMI frame (%zu bytes)", p->name, n);
}

static void fr_receive(int pi)
{
    struct frport *p = &frports[pi];
    uint8_t f[FR_MAX_FRAME + 1];
    struct sockaddr_storage from;
    socklen_t flen = sizeof from;
    ssize_t n = recvfrom(p->fd, f, sizeof f, 0, (struct sockaddr *)&from, &flen);
    if (n < 0)
        return;
    double now = now_s();
    if (!p->peer_known || !same_addr(&p->peer, &from)) {
        if (p->peer_static) {
            p->dropped++;
            logv(2, "fr: port %s: datagram from stranger %s", p->name, addr_str(&from));
            return;
        }
        logv(1, "fr: port %s: router at %s", p->name, addr_str(&from));
        p->peer = from;
        p->plen = flen;
        p->peer_known = true;
    }
    p->rx_frames++;
    p->rx_bytes += (uint64_t)n;
    if (n < 2 || n > FR_MAX_FRAME || (f[0] & 1) || !(f[1] & 1)) {
        p->dropped++;                 /* runt, giant or not a 2-byte Q.922 address */
        return;
    }
    if (fr_pcap)
        pcap_write(fr_pcap, f, (size_t)n);
    int dlci = fr_q922_dlci(f);
    if (dlci == 0 || dlci == 1023) {
        if (p->lmi_cfg != LMI_NONE)
            fr_lmi(pi, f, (size_t)n, dlci, now);
        else
            p->dropped++;
        return;
    }
    int side, vi = fr_find_pvc(pi, dlci, &side);
    if (vi < 0) {
        p->dropped++;
        logv(2, "fr: port %s: no PVC on DLCI %d", p->name, dlci);
        return;
    }
    struct pvc *v = &pvcs[vi];
    if (!v->active) {
        v->dropped++;
        return;
    }
    fr_set_dlci(f, v->dlci[!side]);
    v->frames[side]++;
    v->bytes[side] += (uint64_t)n;
    fr_send(v->port[!side], f, (size_t)n);
}

/* recompute PVC active flags; a change makes both routers' next STATUS a full one */
static void fr_update_pvcs(double now)
{
    for (int i = 0; i < MAX_PVCS; i++) {
        struct pvc *v = &pvcs[i];
        if (!v->used)
            continue;
        bool a = fr_port_up(&frports[v->port[0]], now) && fr_port_up(&frports[v->port[1]], now);
        if (a != v->active) {
            v->active = a;
            frports[v->port[0]].full_req = frports[v->port[1]].full_req = true;
            logv(1, "fr: PVC %s %d <-> %s %d %s", frports[v->port[0]].name, v->dlci[0],
                 frports[v->port[1]].name, v->dlci[1], a ? "active" : "inactive");
        }
    }
}

static void fr_housekeeping(double now)
{
    for (int i = 0; i < MAX_FR_PORTS; i++) {
        struct frport *p = &frports[i];
        if (p->used && p->lmi_cfg != LMI_NONE && p->last_enq >= 0 && !fr_port_up(p, now)) {
            logv(1, "fr: port %s: LMI down", p->name);
            p->last_enq = -1;
            if (p->lmi_cfg == LMI_AUTO)
                p->lmi = LMI_AUTO;
        }
    }
    fr_update_pvcs(now);
}

/* ---- config file: Ethernet VLANs and Frame Relay --------------------------------- */

/*
 *   vlan      ID [HOST:]PORT [NAME]          Ethernet VLAN: a segment on its own port
 *   vlan-port ID NAME HOST:PORT              a router declared in a VLAN up front
 *   port      NAME [HOST:]PORT [PEER-HOST:PORT] [auto|cisco|ansi|q933|none]
 *   pvc       NAME DLCI NAME DLCI            (port and pvc: Frame Relay)
 *
 * Parsed into new tables, so that a bad file at SIGHUP leaves the running
 * configuration alone. Sockets of ports whose listen address is unchanged
 * are kept, with their LMI state; PVCs that existed before keep their
 * state, new ones are reported with the NEW bit.
 */
static struct frport new_frports[MAX_FR_PORTS];
static struct pvc    new_pvcs[MAX_PVCS];

struct vlan_cfg  { int id; char name[32], listen_text[64]; };
struct vport_cfg { int vlan; char name[32]; struct sockaddr_storage addr; socklen_t alen; };
static struct vlan_cfg  new_vlans[MAX_SEGS];
static struct vport_cfg new_vports[MAX_PORTS];
static int n_new_vlans, n_new_vports;

static int lmi_by_name(const char *s)
{
    for (int i = 0; i < (int)(sizeof lmi_names / sizeof *lmi_names); i++)
        if (!strcmp(s, lmi_names[i]))
            return i;
    if (!strcmp(s, "q933a") || !strcmp(s, "ccitt"))
        return LMI_Q933;
    return -1;
}

static int new_frport_by_name(const char *name)
{
    for (int i = 0; i < MAX_FR_PORTS; i++)
        if (new_frports[i].used && !strcmp(new_frports[i].name, name))
            return i;
    return -1;
}

static bool fr_parse(const char *path, char *err, size_t errlen)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
        return false;
    }
    memset(new_frports, 0, sizeof new_frports);
    memset(new_pvcs, 0, sizeof new_pvcs);
    memset(new_vlans, 0, sizeof new_vlans);
    memset(new_vports, 0, sizeof new_vports);
    n_new_vlans = n_new_vports = 0;
    int np = 0, nv = 0, lineno = 0;
    char line[512], e[200], re[200];
    bool ok = true;
#define FAIL(...) do { snprintf(e, sizeof e, __VA_ARGS__); \
                       if (lineno) snprintf(err, errlen, "%s:%d: %s", path, lineno, e); \
                       else snprintf(err, errlen, "%s: %s", path, e); \
                       ok = false; goto out; } while (0)
    while (fgets(line, sizeof line, fp)) {
        lineno++;
        char *hash = strchr(line, '#');
        if (hash)
            *hash = 0;
        char *tok[8];
        int nt = 0;
        for (char *t = strtok(line, " \t\r\n"); t && nt < 8; t = strtok(NULL, " \t\r\n"))
            tok[nt++] = t;
        if (!nt)
            continue;
        if (!strcmp(tok[0], "vlan")) {
            if (nt < 3 || nt > 4)
                FAIL("expected: vlan ID LISTEN [NAME]");
            char *end;
            long id = strtol(tok[1], &end, 10);
            if (*end || id < 1 || id > 4094)
                FAIL("VLAN ID %s out of range (1-4094)", tok[1]);
            int n_cmdline = 0;
            for (int i = 0; i < n_segs; i++)
                n_cmdline += segs[i].used && !segs[i].from_config;
            if (n_new_vlans + n_cmdline >= MAX_SEGS)
                FAIL("too many segments and VLANs (max %d)", MAX_SEGS);
            struct vlan_cfg *v = &new_vlans[n_new_vlans];
            v->id = (int)id;
            if (nt == 4)
                snprintf(v->name, sizeof v->name, "%s", tok[3]);
            else
                snprintf(v->name, sizeof v->name, "vlan%ld", id);
            struct sockaddr_storage la;
            socklen_t llen;
            if (!resolve_try(tok[2], &la, &llen, true, re, sizeof re))
                FAIL("%s", re);
            snprintf(v->listen_text, sizeof v->listen_text, "%s", addr_str(&la));
            for (int i = 0; i < n_new_vlans; i++) {
                if (new_vlans[i].id == v->id)
                    FAIL("VLAN %d defined twice", v->id);
                if (!strcmp(new_vlans[i].name, v->name))
                    FAIL("VLAN name %s used twice", v->name);
            }
            for (int i = 0; i < n_segs; i++)
                if (segs[i].used && !segs[i].from_config && !strcmp(segs[i].name, v->name))
                    FAIL("VLAN name %s is also a --listen segment", v->name);
            n_new_vlans++;
        } else if (!strcmp(tok[0], "vlan-port")) {
            if (nt != 4)
                FAIL("expected: vlan-port VLAN-ID NAME HOST:PORT");
            if (n_new_vports == MAX_PORTS)
                FAIL("too many ports");
            struct vport_cfg *vp = &new_vports[n_new_vports];
            vp->vlan = atoi(tok[1]);
            bool found = false;
            for (int i = 0; i < n_new_vlans; i++)
                found |= new_vlans[i].id == vp->vlan;
            if (!found)
                FAIL("unknown VLAN %s (define it with a vlan line first)", tok[1]);
            snprintf(vp->name, sizeof vp->name, "%s", tok[2]);
            if (!resolve_try(tok[3], &vp->addr, &vp->alen, false, re, sizeof re))
                FAIL("%s", re);
            for (int i = 0; i < n_new_vports; i++)
                if (new_vports[i].vlan == vp->vlan && !strcmp(new_vports[i].name, vp->name))
                    FAIL("port %s defined twice in VLAN %d", vp->name, vp->vlan);
            n_new_vports++;
        } else if (!strcmp(tok[0], "port")) {
            if (nt < 3 || nt > 5)
                FAIL("expected: port NAME LISTEN [PEER] [LMI-TYPE]");
            if (np == MAX_FR_PORTS)
                FAIL("too many ports (max %d)", MAX_FR_PORTS);
            if (new_frport_by_name(tok[1]) >= 0)
                FAIL("port %s defined twice", tok[1]);
            struct frport *p = &new_frports[np];
            p->used = true;
            p->fd = -1;
            p->last_enq = -1;
            p->lmi_cfg = LMI_AUTO;
            snprintf(p->name, sizeof p->name, "%s", tok[1]);
            struct sockaddr_storage la;
            socklen_t llen;
            if (!resolve_try(tok[2], &la, &llen, true, re, sizeof re))
                FAIL("%s", re);
            snprintf(p->listen_text, sizeof p->listen_text, "%s", addr_str(&la));
            for (int i = 0; i < np; i++)
                if (!strcmp(new_frports[i].listen_text, p->listen_text))
                    FAIL("ports %s and %s both listen on %s", new_frports[i].name, p->name,
                         p->listen_text);
            for (int t = 3; t < nt; t++) {
                int l = lmi_by_name(tok[t]);
                if (l >= 0) {
                    p->lmi_cfg = l;
                } else if (t == 3 && strcmp(tok[t], "-")) {
                    if (!resolve_try(tok[t], &p->peer, &p->plen, false, re, sizeof re))
                        FAIL("%s", re);
                    p->peer_known = p->peer_static = true;
                } else if (strcmp(tok[t], "-")) {
                    FAIL("unknown LMI type %s (auto, cisco, ansi, q933 or none)", tok[t]);
                }
            }
            p->lmi = p->lmi_cfg;
            np++;
        } else if (!strcmp(tok[0], "pvc")) {
            if (nt != 5)
                FAIL("expected: pvc NAME DLCI NAME DLCI");
            if (nv == MAX_PVCS)
                FAIL("too many PVCs (max %d)", MAX_PVCS);
            struct pvc *v = &new_pvcs[nv];
            for (int s = 0; s < 2; s++) {
                const char *pn = tok[1 + 2 * s], *ds = tok[2 + 2 * s];
                char *end;
                long d = strtol(ds, &end, 10);
                if ((v->port[s] = new_frport_by_name(pn)) < 0)
                    FAIL("unknown port %s (define it with a port line first)", pn);
                if (*end || d < FR_MIN_DLCI || d > FR_MAX_DLCI)
                    FAIL("DLCI %s out of range (%d-%d)", ds, FR_MIN_DLCI, FR_MAX_DLCI);
                v->dlci[s] = (int)d;
                for (int i = 0; i < nv; i++)
                    for (int t = 0; t < 2; t++)
                        if (new_pvcs[i].port[t] == v->port[s] && new_pvcs[i].dlci[t] == d)
                            FAIL("DLCI %ld on port %s used twice", d, pn);
            }
            if (v->port[0] == v->port[1] && v->dlci[0] == v->dlci[1])
                FAIL("a PVC cannot loop to itself");
            v->used = true;
            v->isnew[0] = v->isnew[1] = true;
            nv++;
        } else {
            FAIL("unknown keyword %s (vlan, vlan-port, port or pvc)", tok[0]);
        }
    }
    /* every service needs a UDP port of its own */
    lineno = 0;
    for (int i = 0; i < n_new_vlans; i++) {
        const char *a = new_vlans[i].listen_text;
        for (int j = 0; j < MAX_FR_PORTS; j++)
            if (new_frports[j].used && !strcmp(new_frports[j].listen_text, a))
                FAIL("VLAN %d and Frame Relay port %s both listen on %s", new_vlans[i].id,
                     new_frports[j].name, a);
        for (int j = i + 1; j < n_new_vlans; j++)
            if (!strcmp(new_vlans[j].listen_text, a))
                FAIL("VLANs %d and %d both listen on %s", new_vlans[i].id, new_vlans[j].id, a);
    }
    for (int s = 0; s < n_segs; s++) {
        if (!segs[s].used || segs[s].from_config)
            continue;
        for (int i = 0; i < n_new_vlans; i++)
            if (!strcmp(new_vlans[i].listen_text, segs[s].addr_text))
                FAIL("VLAN %d listens on %s, as --listen %s does", new_vlans[i].id,
                     segs[s].addr_text, segs[s].name);
        for (int j = 0; j < MAX_FR_PORTS; j++)
            if (new_frports[j].used && !strcmp(new_frports[j].listen_text, segs[s].addr_text))
                FAIL("Frame Relay port %s listens on %s, as --listen %s does",
                     new_frports[j].name, segs[s].addr_text, segs[s].name);
    }
#undef FAIL
out:
    fclose(fp);
    return ok;
}

/* Sockets of the running configuration that the new one does not keep:
 * a listen address that moves between a VLAN and a Frame Relay port (or
 * between two Frame Relay ports) hands its socket over instead of failing
 * to bind while the old socket is still open. */
static bool fr_kept[MAX_FR_PORTS], seg_kept[MAX_SEGS], fr_taken[MAX_FR_PORTS], seg_taken[MAX_SEGS];

static int take_socket(const char *listen_text)
{
    for (int o = 0; o < MAX_FR_PORTS; o++)
        if (frports[o].used && !fr_kept[o] && !fr_taken[o] &&
            !strcmp(frports[o].listen_text, listen_text)) {
            fr_taken[o] = true;
            return frports[o].fd;
        }
    for (int s = 0; s < n_segs; s++)
        if (segs[s].used && segs[s].from_config && !seg_kept[s] && !seg_taken[s] &&
            !strcmp(segs[s].addr_text, listen_text)) {
            seg_taken[s] = true;
            return segs[s].fd;
        }
    return -1;
}

/* a socket bound to listen_text: handed over, or new (*fresh); -1 on error */
static int open_listen(const char *listen_text, bool *fresh, char *err, size_t errlen)
{
    int fd = take_socket(listen_text);
    *fresh = fd < 0;
    if (fd >= 0)
        return fd;
    struct sockaddr_storage la;
    socklen_t llen;
    if (!resolve_try(listen_text, &la, &llen, true, err, errlen))
        return -1;
    fd = socket(la.ss_family, SOCK_DGRAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&la, llen) < 0) {
        snprintf(err, errlen, "cannot listen on %s: %s", listen_text, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

/* Load (at start) or reload (SIGHUP) the config file. */
static bool config_load(bool startup)
{
    char err[300], e[200];
    if (!fr_parse(fr_config_path, err, sizeof err)) {
        if (startup)
            die("%s", err);
        fprintf(stderr, "udpswitch: reload failed, keeping the old configuration: %s\n", err);
        return false;
    }
    memset(fr_kept, 0, sizeof fr_kept);
    memset(seg_kept, 0, sizeof seg_kept);
    memset(fr_taken, 0, sizeof fr_taken);
    memset(seg_taken, 0, sizeof seg_taken);

    /* match by listen address: those keep their socket and state */
    int reuse[MAX_FR_PORTS];          /* new FR port -> old FR port */
    int vreuse[MAX_SEGS];             /* new VLAN -> old config segment */
    int vfd[MAX_SEGS];
    bool fr_fresh[MAX_FR_PORTS] = { false }, v_fresh[MAX_SEGS] = { false };
    for (int i = 0; i < MAX_FR_PORTS; i++) {
        reuse[i] = -1;
        if (!new_frports[i].used)
            continue;
        for (int o = 0; o < MAX_FR_PORTS; o++)
            if (frports[o].used && !strcmp(frports[o].listen_text, new_frports[i].listen_text)) {
                reuse[i] = o;
                fr_kept[o] = true;
            }
    }
    for (int i = 0; i < n_new_vlans; i++) {
        vreuse[i] = -1;
        vfd[i] = -1;
        for (int o = 0; o < n_segs; o++)
            if (segs[o].used && segs[o].from_config &&
                !strcmp(segs[o].addr_text, new_vlans[i].listen_text)) {
                vreuse[i] = o;
                seg_kept[o] = true;
                vfd[i] = segs[o].fd;
            }
    }
    /* sockets for the new services; on failure nothing changes */
    bool failed = false;
    for (int i = 0; i < MAX_FR_PORTS && !failed; i++) {
        struct frport *n = &new_frports[i];
        if (!n->used || reuse[i] >= 0)
            continue;
        n->fd = open_listen(n->listen_text, &fr_fresh[i], e, sizeof e);
        if (n->fd < 0) {
            snprintf(err, sizeof err, "Frame Relay port %s: %s", n->name, e);
            failed = true;
        }
    }
    for (int i = 0; i < n_new_vlans && !failed; i++) {
        if (vreuse[i] >= 0)
            continue;
        vfd[i] = open_listen(new_vlans[i].listen_text, &v_fresh[i], e, sizeof e);
        if (vfd[i] < 0) {
            snprintf(err, sizeof err, "VLAN %d: %s", new_vlans[i].id, e);
            failed = true;
        }
    }
    if (failed) {
        for (int i = 0; i < MAX_FR_PORTS; i++)
            if (fr_fresh[i] && new_frports[i].fd >= 0)
                close(new_frports[i].fd);
        for (int i = 0; i < n_new_vlans; i++)
            if (v_fresh[i] && vfd[i] >= 0)
                close(vfd[i]);
        if (startup)
            die("%s", err);
        fprintf(stderr, "udpswitch: reload failed, keeping the old configuration: %s\n", err);
        return false;
    }

    /* carry state over from the old ports */
    for (int i = 0; i < MAX_FR_PORTS; i++) {
        struct frport *n = &new_frports[i];
        if (!n->used || reuse[i] < 0)
            continue;
        const struct frport *o = &frports[reuse[i]];
        n->fd = o->fd;
        if (!n->peer_static && o->peer_known) {
            n->peer = o->peer;
            n->plen = o->plen;
            n->peer_known = true;
        }
        if (n->lmi_cfg == o->lmi_cfg || n->lmi_cfg == LMI_AUTO)
            n->lmi = o->lmi;
        if (n->lmi_cfg != LMI_AUTO && n->lmi_cfg != o->lmi)
            n->lmi = n->lmi_cfg;
        n->myseq = o->myseq;
        n->yoursseen = o->yoursseen;
        n->last_enq = n->lmi == o->lmi ? o->last_enq : -1;
        n->rx_frames = o->rx_frames; n->rx_bytes = o->rx_bytes;
        n->tx_frames = o->tx_frames; n->tx_bytes = o->tx_bytes;
        n->enq = o->enq; n->status_sent = o->status_sent; n->full_sent = o->full_sent;
        n->lmi_errors = o->lmi_errors; n->dropped = o->dropped;
        n->full_req = true;            /* PVCs may have changed: tell the router */
    }
    /* PVCs that existed before keep NEW/active state and counters */
    for (int i = 0; i < MAX_PVCS; i++) {
        struct pvc *n = &new_pvcs[i];
        if (!n->used)
            continue;
        for (int o = 0; o < MAX_PVCS; o++) {
            const struct pvc *v = &pvcs[o];
            if (!v->used)
                continue;
            for (int flip = 0; flip < 2; flip++) {
                int a = flip, b = !flip;
                if (reuse[n->port[0]] == v->port[a] && n->dlci[0] == v->dlci[a] &&
                    reuse[n->port[1]] == v->port[b] && n->dlci[1] == v->dlci[b]) {
                    n->isnew[0] = v->isnew[a]; n->isnew[1] = v->isnew[b];
                    n->reported[0] = v->reported[a]; n->reported[1] = v->reported[b];
                    n->frames[0] = v->frames[a]; n->frames[1] = v->frames[b];
                    n->bytes[0] = v->bytes[a]; n->bytes[1] = v->bytes[b];
                    n->dropped = v->dropped;
                    n->active = v->active;
                }
            }
        }
    }
    for (int o = 0; o < MAX_FR_PORTS; o++)
        if (frports[o].used && !fr_kept[o]) {
            logv(1, "fr: port %s removed", frports[o].name);
            if (!fr_taken[o])
                close(frports[o].fd);
        }
    memcpy(frports, new_frports, sizeof frports);
    memcpy(pvcs, new_pvcs, sizeof pvcs);

    /* Ethernet VLANs: removed ones lose their ports and MAC entries */
    for (int o = 0; o < n_segs; o++) {
        if (!segs[o].used || !segs[o].from_config || seg_kept[o])
            continue;
        logv(1, "vlan %d (%s) on %s removed", segs[o].vlan, segs[o].name, segs[o].addr_text);
        for (int i = 0; i < MAX_PORTS; i++)
            if (ports[i].used && ports[i].seg == o)
                drop_port(i, "VLAN removed");
        if (!seg_taken[o])
            close(segs[o].fd);
        segs[o].used = false;
    }
    int vseg[MAX_SEGS];               /* new VLAN -> its segment slot */
    for (int i = 0; i < n_new_vlans; i++) {
        int sl = vreuse[i];
        if (sl < 0) {
            for (sl = 0; sl < MAX_SEGS && segs[sl].used; sl++)
                ;
            memset(&segs[sl], 0, sizeof segs[sl]);
            if (sl >= n_segs)
                n_segs = sl + 1;
            segs[sl].used = segs[sl].from_config = true;
            segs[sl].fd = vfd[i];
            snprintf(segs[sl].addr_text, sizeof segs[sl].addr_text, "%s", new_vlans[i].listen_text);
            logv(1, "vlan %d (%s) on %s", new_vlans[i].id, new_vlans[i].name,
                 new_vlans[i].listen_text);
        }
        segs[sl].vlan = new_vlans[i].id;
        snprintf(segs[sl].name, sizeof segs[sl].name, "%s", new_vlans[i].name);
        vseg[i] = sl;
    }
    /* declared VLAN ports: keep those still listed, drop the others, add new */
    for (int i = 0; i < MAX_PORTS; i++) {
        struct port *pt = &ports[i];
        if (!pt->used || !pt->from_config)
            continue;
        bool still = false;
        for (int j = 0; j < n_new_vports; j++)
            for (int v = 0; v < n_new_vlans; v++)
                if (new_vlans[v].id == new_vports[j].vlan && vseg[v] == pt->seg &&
                    !strcmp(new_vports[j].name, pt->name) && same_addr(&new_vports[j].addr, &pt->addr))
                    still = true;
        if (!still)
            drop_port(i, "removed from the config");
    }
    for (int j = 0; j < n_new_vports; j++) {
        int sl = -1;
        for (int v = 0; v < n_new_vlans; v++)
            if (new_vlans[v].id == new_vports[j].vlan)
                sl = vseg[v];
        int have = -1;
        for (int i = 0; i < MAX_PORTS; i++)
            if (ports[i].used && ports[i].seg == sl && same_addr(&ports[i].addr, &new_vports[j].addr))
                have = i;
        if (have < 0)
            have = new_port(sl, &new_vports[j].addr, new_vports[j].alen, new_vports[j].name, true);
        if (have < 0) {
            fprintf(stderr, "udpswitch: VLAN %d: no room for port %s\n", new_vports[j].vlan,
                    new_vports[j].name);
            continue;
        }
        /* a router already learned at that address becomes the declared port */
        ports[have].is_static = ports[have].from_config = true;
        snprintf(ports[have].name, sizeof ports[have].name, "%s", new_vports[j].name);
    }

    int np = 0, nv = 0;
    for (int i = 0; i < MAX_FR_PORTS; i++)
        np += frports[i].used;
    for (int i = 0; i < MAX_PVCS; i++)
        nv += pvcs[i].used;
    fprintf(stderr, "udpswitch: %s: %d VLANs, %d Frame Relay ports, %d PVCs\n", fr_config_path,
            n_new_vlans, np, nv);
    for (int s = 0; s < n_segs; s++)
        if (segs[s].used && segs[s].from_config)
            logv(1, "vlan %d (%s) listening on %s", segs[s].vlan, segs[s].name, segs[s].addr_text);
    for (int i = 0; i < MAX_FR_PORTS; i++)
        if (frports[i].used)
            logv(1, "fr: port %s on %s, LMI %s%s%s", frports[i].name, frports[i].listen_text,
                 lmi_names[frports[i].lmi_cfg], frports[i].peer_static ? ", router at " : "",
                 frports[i].peer_static ? addr_str(&frports[i].peer) : "");
    fr_housekeeping(now_s());
    return true;
}

static void fr_print_stats(FILE *fp)
{
    double now = now_s();
    bool any = false;
    for (int i = 0; i < MAX_FR_PORTS; i++)
        any |= frports[i].used;
    if (!any)
        return;
    fprintf(fp, "frame relay ports (LMI timeout %.0f s)\n", fr_timeout_s);
    fprintf(fp, "  %-10s %-22s %-22s %-11s %-4s %7s %7s %6s %9s %9s %7s\n", "port", "listen",
            "router", "lmi", "up", "enq", "status", "full", "rx frames", "tx frames", "dropped");
    for (int i = 0; i < MAX_FR_PORTS; i++) {
        struct frport *p = &frports[i];
        if (!p->used)
            continue;
        char lmi[16];
        if (p->lmi_cfg == LMI_AUTO)
            snprintf(lmi, sizeof lmi, "auto:%s", p->lmi == LMI_AUTO ? "?" : lmi_names[p->lmi]);
        else
            snprintf(lmi, sizeof lmi, "%s", lmi_names[p->lmi_cfg]);
        fprintf(fp, "  %-10s %-22s %-22s %-11s %-4s %7llu %7llu %6llu %9llu %9llu %7llu\n",
                p->name, p->listen_text, p->peer_known ? addr_str(&p->peer) : "-", lmi,
                fr_port_up(p, now) ? "yes" : "no", (unsigned long long)p->enq,
                (unsigned long long)p->status_sent, (unsigned long long)p->full_sent,
                (unsigned long long)p->rx_frames, (unsigned long long)p->tx_frames,
                (unsigned long long)(p->dropped + p->lmi_errors));
    }
    fprintf(fp, "  %-26s %-26s %-8s %10s %10s %7s\n", "pvc end A", "pvc end B", "state",
            "A->B", "B->A", "dropped");
    for (int i = 0; i < MAX_PVCS; i++) {
        struct pvc *v = &pvcs[i];
        if (!v->used)
            continue;
        char a[48], b[48];
        snprintf(a, sizeof a, "%s dlci %d", frports[v->port[0]].name, v->dlci[0]);
        snprintf(b, sizeof b, "%s dlci %d", frports[v->port[1]].name, v->dlci[1]);
        fprintf(fp, "  %-26s %-26s %-8s %10llu %10llu %7llu\n", a, b,
                v->active ? "ACTIVE" : "INACTIVE", (unsigned long long)v->frames[0],
                (unsigned long long)v->frames[1], (unsigned long long)v->dropped);
    }
    fflush(fp);
}

static void housekeeping(double now)
{
    for (int i = 0; i < MAX_MACS; i++)
        if (macs[i].used && now - macs[i].seen > age_s) {
            logv(2, "%s: %s aged out", segs[macs[i].seg].name, mac_str(macs[i].mac));
            macs[i].used = false;
        }
    if (port_timeout_s > 0)
        for (int i = 0; i < MAX_PORTS; i++)
            if (ports[i].used && !ports[i].is_static && now - ports[i].last_rx > port_timeout_s)
                drop_port(i, "silent");
    fr_housekeeping(now);
}

static void print_stats(FILE *fp)
{
    double now = now_s();
    for (int s = 0; s < n_segs; s++) {
        if (!segs[s].used)
            continue;
        char vlan[24] = "";
        if (segs[s].vlan)
            snprintf(vlan, sizeof vlan, "vlan %d ", segs[s].vlan);
        fprintf(fp, "%ssegment %s on %s%s, %llu dropped\n", vlan, segs[s].name, segs[s].addr_text,
                hub ? " (hub)" : "", (unsigned long long)segs[s].dropped);
        fprintf(fp, "  %-10s %-22s %10s %12s %10s %12s %8s\n", "port", "address", "rx frames",
                "rx bytes", "tx frames", "tx bytes", "idle s");
        for (int i = 0; i < MAX_PORTS; i++) {
            struct port *p = &ports[i];
            if (!p->used || p->seg != s)
                continue;
            fprintf(fp, "  %-10s %-22s %10llu %12llu %10llu %12llu %8.0f%s\n", p->name,
                    addr_str(&p->addr), (unsigned long long)p->rx_frames,
                    (unsigned long long)p->rx_bytes, (unsigned long long)p->tx_frames,
                    (unsigned long long)p->tx_bytes, now - p->last_rx,
                    p->is_static ? "  static" : "");
        }
        for (int i = 0; i < MAX_MACS; i++)
            if (macs[i].used && macs[i].seg == s)
                fprintf(fp, "  mac %s on %-10s age %.0f s\n", mac_str(macs[i].mac),
                        ports[macs[i].port].name, now - macs[i].seen);
    }
    fr_print_stats(fp);
    fflush(fp);
}

static void on_signal(int sig)
{
    if (sig == SIGUSR1)
        want_stats = 1;
    else if (sig == SIGHUP)
        want_reload = 1;
    else
        want_quit = 1;
}

static void usage(FILE *fp)
{
    fputs(
"usage: udpswitch [--listen [NAME=][HOST:]PORT ...] [--config FILE] [options]\n"
"Ethernet learning switch (with VLANs) and Frame Relay switch for c2500emu's\n"
"UDP backends. Every service has a UDP port of its own: point each emulator's\n"
"--eth0 udp:LPORT:HOST:RPORT at a VLAN's or --listen address, and each\n"
"Frame Relay --serialN udp:LPORT:HOST:RPORT at a Frame Relay port.\n"
"\n"
"  -c, --config FILE                VLANs and Frame Relay, re-read on SIGHUP:\n"
"                                     vlan      ID [HOST:]PORT [NAME]\n"
"                                     vlan-port ID NAME HOST:PORT\n"
"                                     port      NAME [HOST:]PORT [ROUTER-HOST:PORT] [LMI]\n"
"                                     pvc       NAME DLCI NAME DLCI\n"
"                                   (--fr-config is the same option)\n"
"\n"
"Ethernet:\n"
"  -l, --listen [NAME=][HOST:]PORT  a segment (LAN); repeat for more, each is\n"
"                                   its own broadcast domain (host 127.0.0.1);\n"
"                                   a config file's vlan lines do the same\n"
"  -p, --port [SEG/]NAME=HOST:PORT  declare a port, so it gets floods before it\n"
"                                   has sent anything (else ports are learned)\n"
"      --hub                        flood every frame to every port\n"
"      --age SECONDS                MAC table aging (default 300)\n"
"      --port-timeout SECONDS       forget learned ports silent this long\n"
"                                   (default 300, 0 = never)\n"
"  -w, --pcap FILE                  capture every frame received (Wireshark)\n"
"\n"
"Frame Relay (port and pvc lines of the config file):\n"
"                                   LMI: auto (default), cisco, ansi, q933, none\n"
"      --fr-timeout SECONDS         a port is down when its router has not polled\n"
"                                   LMI for this long; its PVCs go inactive\n"
"                                   (default 30)\n"
"      --fr-pcap FILE               capture Frame Relay frames (link type 107)\n"
"\n"
"  -v                               log port changes; -vv also learning\n"
"\n"
"Statistics: send SIGUSR1, or press Enter when stdin is a terminal.\n", fp);
}

int main(int argc, char **argv)
{
    const char *pcap_path = NULL, *fr_pcap_path = NULL;
    /* two passes: segments first, so --port may name any of them */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV() do { if (!v) die("%s needs a value", a); i++; } while (0)
            if (!strcmp(a, "-l") || !strcmp(a, "--listen")) {
                NEEDV();
                if (pass == 0)
                    add_segment(v);
            } else if (!strcmp(a, "-p") || !strcmp(a, "--port")) {
                NEEDV();
                if (pass == 1)
                    add_static_port(v);
            } else if (!strcmp(a, "-c") || !strcmp(a, "--config") ||
                       !strcmp(a, "-f") || !strcmp(a, "--fr-config")) {
                NEEDV();
                fr_config_path = v;
            } else if (!strcmp(a, "--fr-timeout")) {
                NEEDV();
                fr_timeout_s = atof(v);
            } else if (!strcmp(a, "--fr-pcap")) {
                NEEDV();
                fr_pcap_path = v;
            } else if (!strcmp(a, "--hub")) {
                hub = true;
            } else if (!strcmp(a, "--age")) {
                NEEDV();
                age_s = atof(v);
            } else if (!strcmp(a, "--port-timeout")) {
                NEEDV();
                port_timeout_s = atof(v);
            } else if (!strcmp(a, "-w") || !strcmp(a, "--pcap")) {
                NEEDV();
                pcap_path = v;
            } else if (!strcmp(a, "-v")) {
                if (pass == 0)
                    verbose++;
            } else if (!strcmp(a, "-vv")) {
                if (pass == 0)
                    verbose += 2;
            } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
                usage(stdout);
                return 0;
            } else {
                usage(stderr);
                die("unknown option %s", a);
            }
        }
    }
    if (!n_segs && !fr_config_path) {
        usage(stderr);
        die("no --listen or --config given");
    }
    if (pcap_path)
        pcap = pcap_open(pcap_path, 1);
    if (fr_pcap_path)
        fr_pcap = pcap_open(fr_pcap_path, 107);
    if (fr_config_path)
        config_load(true);

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    for (int s = 0; s < n_segs; s++)
        if (segs[s].used && !segs[s].from_config)
            fprintf(stderr, "udpswitch: segment %s listening on %s\n", segs[s].name,
                    segs[s].addr_text);

    bool tty = isatty(STDIN_FILENO);
    struct pollfd pfd[MAX_SEGS + MAX_FR_PORTS + 1];
    int seg_of[MAX_SEGS], fr_of[MAX_FR_PORTS];
    double next_house = now_s() + 1;
    while (!want_quit) {
        int n = 0;
        int nseg = 0;
        for (int s = 0; s < n_segs; s++)
            if (segs[s].used) {
                seg_of[nseg++] = s;
                pfd[n++] = (struct pollfd){ .fd = segs[s].fd, .events = POLLIN };
            }
        int nfr = 0;
        for (int i = 0; i < MAX_FR_PORTS; i++)
            if (frports[i].used) {
                fr_of[nfr++] = i;
                pfd[n++] = (struct pollfd){ .fd = frports[i].fd, .events = POLLIN };
            }
        int tty_at = n;
        if (tty)
            pfd[n++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        int r = poll(pfd, (nfds_t)n, 1000);
        if (r < 0 && errno != EINTR)
            die("poll: %s", strerror(errno));
        if (r > 0) {
            for (int i = 0; i < nseg; i++)
                if (pfd[i].revents & POLLIN)
                    receive(seg_of[i]);
            for (int i = 0; i < nfr; i++)
                if (pfd[nseg + i].revents & POLLIN)
                    fr_receive(fr_of[i]);
            if (tty && (pfd[tty_at].revents & POLLIN)) {
                char line[64];
                if (!fgets(line, sizeof line, stdin))
                    tty = false;
                else
                    want_stats = 1;
            }
        }
        if (want_reload) {
            want_reload = 0;
            if (fr_config_path)
                config_load(false);
        }
        if (want_stats) {
            want_stats = 0;
            print_stats(stdout);
        }
        double now = now_s();
        if (now >= next_house) {
            housekeeping(now);
            next_house = now + 1;
        }
    }
    print_stats(stderr);
    if (pcap)
        fclose(pcap);
    if (fr_pcap)
        fclose(fr_pcap);
    return 0;
}
