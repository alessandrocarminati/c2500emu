#!/usr/bin/env python3
"""udpswitch unit test: Python UDP sockets stand in for routers.

Checks broadcast and unknown-unicast flooding (never back to the sender),
learning, filtering of frames whose destination is on the ingress port, MAC
moves, aging, static ports, separate segments, hub mode and the pcap file.

Usage: udpswitch_unit.py UDPSWITCH
"""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

BCAST = b"\xff" * 6
fails = []


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def mac(n):
    return bytes([0x00, 0x00, 0x0c, 0x00, 0x00, n])


def frame(dst, src, tag):
    return dst + src + b"\x08\x00" + tag.encode().ljust(46, b".")


class Host:
    def __init__(self, n, sw_port):
        self.mac = mac(n)
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", 0))
        self.port = self.s.getsockname()[1]
        self.sw = ("127.0.0.1", sw_port)

    def send(self, dst, tag):
        self.s.sendto(frame(dst, self.mac, tag), self.sw)

    def got(self, t=0.3):
        self.s.settimeout(t)
        out = []
        try:
            while True:
                out.append(self.s.recv(2048)[14:].rstrip(b".").decode())
                self.s.settimeout(0.05)
        except socket.timeout:
            return out


def check(name, cond):
    print(("ok   " if cond else "FAIL ") + name)
    if not cond:
        fails.append(name)


def start(exe, *args):
    p = subprocess.Popen([exe, *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    time.sleep(0.3)
    return p


def stop(p):
    p.terminate()
    return p.communicate(timeout=5)[0].decode()


def main():
    exe = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="udpswitch-")
    pcap = os.path.join(tmp, "cap.pcap")

    # --- learning switch, one segment, learned ports -------------------------
    sp = free_port()
    sw = start(exe, "--listen", str(sp), "--age", "2", "--pcap", pcap)
    a, b, c = Host(1, sp), Host(2, sp), Host(3, sp)
    a.send(BCAST, "a-hello")             # A is learned; nobody else is known yet
    b.send(BCAST, "b-hello")
    c.send(BCAST, "c-hello")
    time.sleep(0.2)
    a.got(); b.got(); c.got()            # drain the hellos
    a.send(BCAST, "bc1")
    check("broadcast reaches the other ports", b.got() == ["bc1"] and c.got() == ["bc1"])
    check("broadcast not reflected to the sender", a.got(0.2) == [])
    b.send(mac(9), "unknown")
    check("unknown unicast is flooded", a.got() == ["unknown"] and c.got() == ["unknown"])
    a.send(b.mac, "a-to-b")
    check("known unicast goes to one port", b.got() == ["a-to-b"] and c.got(0.2) == [])
    # a second "router" behind A's address (same port): frame to it is filtered
    a.s.sendto(frame(BCAST, mac(7), "a2-hello"), a.sw)
    b.got(); c.got()
    a.send(mac(7), "same-port")
    check("destination on the ingress port is filtered",
          b.got(0.2) == [] and c.got(0.2) == [])
    # MAC move: B's MAC now appears from C
    c.s.sendto(frame(BCAST, b.mac, "moved"), c.sw)
    a.got(); b.got()
    a.send(b.mac, "after-move")
    check("MAC move follows the new port", c.got() == ["after-move"] and b.got(0.2) == [])
    time.sleep(3)                        # --age 2
    a.send(c.mac, "after-age")
    check("aged MAC is flooded again", b.got() == ["after-age"] and c.got() == ["after-age"])
    a.s.sendto(b"\xff" * 10, a.sw)       # shorter than an Ethernet header
    check("runt dropped", b.got(0.2) == [] and c.got(0.2) == [])
    stop(sw)
    data = open(pcap, "rb").read()
    magic, vmaj, vmin, _, _, snap, link = struct.unpack("<IHHiIII", data[:24])
    n, off = 0, 24
    while off + 16 <= len(data):
        incl = struct.unpack("<IIII", data[off:off + 16])[2]
        off += 16 + incl
        n += 1
    check("pcap header (Ethernet, v2.4)", magic == 0xa1b2c3d4 and (vmaj, vmin) == (2, 4)
          and link == 1)
    check("pcap holds the 11 valid frames (%d)" % n, n == 11 and off == len(data))

    # --- static port: receives floods before sending anything ---------------
    sp = free_port()
    d, e = Host(4, sp), Host(5, sp)
    sw = start(exe, "--listen", str(sp), "--port", "E=127.0.0.1:%d" % e.port)
    d.send(BCAST, "to-static")
    check("static port gets floods before it has sent", e.got() == ["to-static"])
    stop(sw)

    # --- two segments are separate LANs --------------------------------------
    s1, s2 = free_port(), free_port()
    sw = start(exe, "--listen", "lan1=%d" % s1, "--listen", "lan2=%d" % s2)
    f, g, h = Host(6, s1), Host(7, s1), Host(8, s2)
    g.send(BCAST, "g-hello")
    h.send(BCAST, "h-hello")
    time.sleep(0.2)
    f.send(BCAST, "lan1-only")
    check("segments are separate broadcast domains", g.got() == ["lan1-only"] and h.got(0.2) == [])
    out = stop(sw)
    check("stats on exit list both segments", "segment lan1" in out and "segment lan2" in out)

    # --- hub ----------------------------------------------------------------
    sp = free_port()
    sw = start(exe, "--listen", str(sp), "--hub")
    a, b, c = Host(1, sp), Host(2, sp), Host(3, sp)
    for x in (a, b, c):
        x.send(BCAST, "hello")
    time.sleep(0.2)
    a.got(); b.got(); c.got()
    a.send(b.mac, "hub-unicast")
    check("hub floods known unicast", b.got() == ["hub-unicast"] and c.got() == ["hub-unicast"])
    stop(sw)

    print("PASS" if not fails else "FAIL: " + ", ".join(fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
