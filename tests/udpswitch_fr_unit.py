#!/usr/bin/env python3
"""udpswitch Frame Relay unit test: Python UDP sockets stand in for routers.

Sends LMI STATUS ENQUIRY frames in each LMI flavour and checks the STATUS
replies byte by byte (header, report type, keepalive sequence numbers, PVC
IEs with NEW/ACTIVE bits, DLCI order), LMI autodetection, PVC forwarding
with DLCI rewriting, PVCs going inactive when the far router stops polling,
ports without LMI, config reload on SIGHUP and the pcap file.

Usage: udpswitch_fr_unit.py UDPSWITCH
"""
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

fails = []
TIMEOUT = 2            # --fr-timeout for the test


def check(name, cond, detail=""):
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  " + str(detail)))
    if not cond:
        fails.append(name)


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def q922(dlci, cr=0, fecn=0, becn=0, de=0):
    return bytes([(dlci >> 4) << 2 | cr << 1, (dlci & 15) << 4 | fecn << 3 | becn << 2 | de << 1 | 1])


def dlci_of(f):
    return (f[0] >> 2) << 4 | f[1] >> 4


def ansi_dlci(d):
    return struct.pack(">H", ((d & 0x3f0) << 4) | ((d & 0x0f) << 3) | 0x80)


class Router:
    """One router serial port: its own UDP socket, talking to a switch port."""

    def __init__(self, sw_port, local=None):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", local or 0))
        self.port = self.s.getsockname()[1]
        self.sw = ("127.0.0.1", sw_port)
        self.myseq = 0        # our (DTE) sequence number
        self.seen = 0         # last switch sequence number seen

    def enquiry(self, kind, full):
        self.myseq = self.myseq % 255 + 1
        rpt = 0 if full else 1
        if kind == "cisco":
            f = q922(1023) + bytes([3, 0x09, 0, 0x75, 1, 1, rpt, 3, 2, self.myseq, self.seen])
        elif kind == "ansi":
            f = q922(0) + bytes([3, 0x08, 0, 0x75, 0x95, 1, 1, rpt, 3, 2, self.myseq, self.seen])
        else:
            f = q922(0) + bytes([3, 0x08, 0, 0x75, 0x51, 1, rpt, 0x53, 2, self.myseq, self.seen])
        self.s.sendto(f, self.sw)

    def recv(self, t=0.5):
        self.s.settimeout(t)
        try:
            return self.s.recv(8192)
        except socket.timeout:
            return None

    def drain(self):
        while self.recv(0.05) is not None:
            pass

    def poll(self, kind, full):
        """Enquiry and reply; returns (header ok, report type, pvcs {dlci: status})."""
        self.drain()
        self.enquiry(kind, full)
        r = self.recv()
        if r is None:
            return None
        return self.parse(kind, r)

    def parse(self, kind, r):
        if kind == "cisco":
            hdr = q922(1023) + bytes([3, 0x09, 0, 0x7d])
            o = 6
        elif kind == "ansi":
            hdr = q922(0) + bytes([3, 0x08, 0, 0x7d, 0x95])
            o = 7
        else:
            hdr = q922(0) + bytes([3, 0x08, 0, 0x7d])
            o = 6
        rid, kid, pid = (0x51, 0x53, 0x57) if kind == "q933" else (1, 3, 7)
        ok = r[:o] == hdr and r[o] == rid and r[o + 1] == 1 and r[o + 3] == kid and r[o + 4] == 2
        report = r[o + 2]
        cur, seen = r[o + 5], r[o + 6]
        ok = ok and seen == self.myseq and cur != 0
        self.seen = cur
        pvcs, order, i = {}, [], o + 7
        while i < len(r):
            if r[i] != pid:
                ok = False
                break
            if kind == "cisco":
                ok = ok and r[i + 1] == 6
                d = struct.unpack(">H", r[i + 2:i + 4])[0]
                pvcs[d] = r[i + 4]
                i += 8
            else:
                ok = ok and r[i + 1] == 3
                q = r[i + 2:i + 4]
                d = ((q[0] & 0x3f) << 4) | ((q[1] & 0x78) >> 3)
                ok = ok and q == ansi_dlci(d) and (r[i + 4] & 0x80)
                pvcs[d] = r[i + 4] & 0x7f
                i += 5
            order.append(d)
        ok = ok and order == sorted(order)
        return ok, report, pvcs


def main():
    exe = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="udpswitch-fr-")
    conf = os.path.join(tmp, "fr.conf")
    pcap = os.path.join(tmp, "fr.pcap")
    sp = {n: free_port() for n in "ABCDE"}
    e_router = free_port()
    base = (
        "# test network\n"
        "port A %d cisco\n"
        "port B 127.0.0.1:%d - ansi\n"
        "port C %d q933\n"
        "port D %d               # auto\n"
        "port E %d 127.0.0.1:%d none\n"
        "pvc A 102 B 201\n"
        "pvc A 103 C 301\n"
        "pvc B 203 C 302\n"
        "pvc D 104 A 401\n"
        "pvc E 500 A 106\n" % (sp["A"], sp["B"], sp["C"], sp["D"], sp["E"], sp["E"] and e_router))
    open(conf, "w").write(base)

    # config errors are reported with file and line
    bad = os.path.join(tmp, "bad.conf")
    open(bad, "w").write("port A %d\npvc A 15 A 20\n" % free_port())
    r = subprocess.run([exe, "--fr-config", bad], capture_output=True, text=True, timeout=5)
    check("bad DLCI rejected with file:line", r.returncode != 0 and "bad.conf:2" in r.stderr, r.stderr)

    sw = subprocess.Popen([exe, "--fr-config", conf, "--fr-timeout", str(TIMEOUT),
                           "--fr-pcap", pcap, "-vv"],
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(0.3)
    A, B, C, D = (Router(sp[n]) for n in "ABCD")
    E = Router(sp["E"], e_router)
    try:
        # --- Cisco LMI, first poll: A alone is up, so its PVCs are NEW, inactive
        # A's first poll brings PVC 106 up (E has no LMI and a static router
        # address), so even a keepalive-only enquiry gets a full report
        r = A.poll("cisco", False)
        check("cisco full status: NEW bits, ascending DLCIs",
              r is not None and r[0] and r[1] == 0 and
              r[2] == {102: 0x08, 103: 0x08, 106: 0x0a, 401: 0x08}, r)
        r = A.poll("cisco", True)
        check("NEW bit cleared once the router acknowledged",
              r is not None and r[2] == {102: 0, 103: 0, 106: 0x02, 401: 0}, r)
        r = A.poll("cisco", False)
        check("cisco keepalive-only STATUS", r is not None and r[0] and r[1] == 1 and not r[2], r)

        # --- ANSI: B comes up, its PVC with A is active at once
        r = B.poll("ansi", True)
        check("ansi full status (locking shift, Q.933 DLCI octets)",
              r is not None and r[0] and r[1] == 0 and r[2] == {201: 0x0a, 203: 0x08}, r)
        # A was told nothing yet, but its next reply is a full one (PVC changed)
        r = A.poll("cisco", False)
        check("status change forces a full report",
              r is not None and r[1] == 0 and r[2].get(102) == 0x02, r)

        # --- Q.933 Annex A
        r = C.poll("q933", True)
        check("q933 full status (IEs 0x51/0x53/0x57)",
              r is not None and r[0] and r[2] == {301: 0x0a, 302: 0x0a}, r)

        # --- wrong flavour on a fixed port: no answer
        A.drain()
        A.enquiry("ansi", True)
        check("ansi enquiry on a cisco port is ignored", A.recv(0.3) is None)
        A.myseq -= 1

        # --- auto: every enquiry is answered in its own type (IOS autosense)
        r = D.poll("ansi", True)
        check("auto port answers ansi",
              r is not None and r[0] and r[2] == {104: 0x0a}, r)
        r = D.poll("cisco", True)
        check("auto port then answers cisco", r is not None and r[0] and 104 in r[2], r)
        D.drain()
        for kind in ("ansi", "q933", "cisco"):    # an autosense burst
            D.enquiry(kind, True)
        got = [D.recv() for _ in range(3)]
        check("autosense burst: three replies, one per type",
              all(g is not None for g in got) and [g[3] for g in got] == [8, 8, 9] and
              got[0][6] == 0x95 and got[1][6] == 0x51 and got[2][:2] == q922(1023), got)
        D.seen = got[2][11]

        # --- data forwarding with DLCI rewrite; C/R, FECN, BECN, DE kept
        for R in (A, B, C, D):
            R.drain()
        payload = b"\x03\xcc" + b"hello-pvc"
        A.s.sendto(q922(102, cr=1, fecn=1, de=1) + payload, A.sw)
        f = B.recv()
        check("A dlci 102 arrives at B on dlci 201, bits kept",
              f == q922(201, cr=1, fecn=1, de=1) + payload, f)
        C.s.sendto(q922(302, becn=1) + payload, C.sw)
        f = B.recv()
        check("C dlci 302 arrives at B on dlci 203", f == q922(203, becn=1) + payload, f)
        A.s.sendto(q922(999) + payload, A.sw)
        check("unknown DLCI dropped", all(R.recv(0.2) is None for R in (B, C, D)))

        # --- port without LMI: static router address, frames both ways
        A.s.sendto(q922(106) + payload, A.sw)
        f = E.recv()
        check("lmi none: frame to E's static address before E sent anything",
              f == q922(500) + payload, f)
        E.s.sendto(q922(500) + b"back", E.sw)
        f = A.recv()
        check("lmi none: E dlci 500 arrives at A on 106", f == q922(106) + b"back", f)
        E.s.sendto(q922(1023) + bytes([3, 9, 0, 0x75, 1, 1, 0, 3, 2, 1, 0]), E.sw)
        check("lmi none: no LMI answer", E.recv(0.3) is None)

        # --- sequence numbers wrap 255 -> 1, never 0
        seqs = []
        for _ in range(260):
            r = A.poll("cisco", False)
            seqs.append(A.seen)
        check("switch sequence wraps to 1, never 0",
              0 not in seqs and 255 in seqs and seqs[seqs.index(255) + 1] == 1, seqs[-5:])

        # --- C stops polling: its PVCs go inactive, traffic on them is dropped
        t_end = time.time() + TIMEOUT + 1.5
        pushed = []
        while time.time() < t_end:            # keep A and B alive meanwhile
            r = A.poll("cisco", False)
            if r is not None and r[1] == 0:
                pushed.append(r[2])
            B.poll("ansi", False)
            time.sleep(0.3)
        check("far end silent: unasked full report, PVC inactive",
              any(p.get(103) == 0 and p.get(102) == 0x02 for p in pushed), pushed)
        r = A.poll("cisco", True)
        check("far end silent: still inactive in the next full status",
              r is not None and r[2].get(103) == 0, r)
        B.drain()
        A.s.sendto(q922(103) + payload, A.sw)
        check("inactive PVC: frame dropped", C.recv(0.3) is None)
        r = C.poll("q933", True)
        check("router back: PVC active again", r is not None and r[2].get(301) == 0x02, r)

        # --- SIGHUP: a new PVC appears with the NEW bit, old ones keep state
        open(conf, "w").write(base + "pvc A 105 B 205\n")
        sw.send_signal(signal.SIGHUP)
        time.sleep(0.5)
        B.poll("ansi", False)
        r = A.poll("cisco", False)
        check("reload: new PVC reported NEW and active, others unchanged",
              r is not None and r[1] == 0 and r[2].get(105) == 0x0a and r[2].get(102) == 0x02, r)
        open(conf, "w").write(base + "pvc A 105 Z 205\n")
        sw.send_signal(signal.SIGHUP)
        time.sleep(0.5)
        r = A.poll("cisco", True)
        check("bad reload keeps the running configuration",
              r is not None and 105 in r[2], r)
    finally:
        sw.send_signal(signal.SIGUSR1)
        time.sleep(0.3)
        sw.terminate()
        out = sw.communicate(timeout=5)[0].decode()

    check("stats list ports and PVCs",
          "frame relay ports" in out and "A dlci 102" in out and "ACTIVE" in out, out[-800:])
    check("reload error reported", "reload failed" in out and "unknown port Z" in out)
    data = open(pcap, "rb").read()
    hdr = struct.unpack("<IHHiIII", data[:24])
    n, off = 0, 24
    while off + 16 <= len(data):
        n += 1
        off += 16 + struct.unpack("<IIII", data[off:off + 16])[2]
    check("pcap: link type 107 (Frame Relay), frames recorded",
          hdr[0] == 0xa1b2c3d4 and hdr[6] == 107 and n > 500 and off == len(data), (hdr, n))

    # --- A PVC may have both ends on one port, so a port carrying many
    # same-port PVCs has more status entries than MAX_PVCS. 496 same-port
    # PVCs (992 entries) must still yield one reply of at most a full frame,
    # and the switch must survive it (the old reply buffer overflowed).
    lp, rp = free_port(), free_port()
    conf2 = os.path.join(tmp, "fr496.conf")
    with open(conf2, "w") as f:
        f.write("port A %d 127.0.0.1:%d cisco\n" % (lp, rp))
        for i in range(496):
            f.write("pvc A %d A %d\n" % (16 + 2 * i, 17 + 2 * i))
    sw2 = subprocess.Popen([exe, "--fr-config", conf2, "--fr-timeout", str(TIMEOUT),
                            "-vv"], stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(0.3)
    A2 = Router(lp, local=rp)
    new_ok = False
    try:
        A2.drain()
        A2.enquiry("cisco", True)           # full status enquiry
        r2 = A2.recv(2.0)
        alive2 = sw2.poll() is None
        new_ok = r2 is not None and len(r2) <= 4608 and alive2
        check("full status with 496 same-port PVCs", new_ok,
              "reply=%s alive=%s" % (None if r2 is None else len(r2), alive2))
    finally:
        if sw2.poll() is None:
            sw2.send_signal(signal.SIGUSR1)
            time.sleep(0.3)
        sw2.terminate()
        out2 = sw2.communicate(timeout=5)[0].decode()
    if not new_ok:
        print(out2[-2000:])
    if fails:
        print(out)
    print("FAIL" if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
