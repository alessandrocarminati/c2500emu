#!/usr/bin/env python3
"""udpswitch VLAN unit test: Ethernet VLANs and Frame Relay in one process.

Python UDP sockets stand in for routers. Checks that each VLAN of the
config file is its own broadcast domain on its own UDP port, next to a
--listen segment; that vlan-port entries receive floods before sending;
that Frame Relay (LMI and a PVC) runs alongside and never sees Ethernet
frames; that a listen address used twice is refused; and that SIGHUP adds
and removes VLANs, hands a removed VLAN's UDP port to a new Frame Relay
port, and keeps the running configuration when the file is bad.

Usage: udpswitch_vlan_unit.py UDPSWITCH
"""
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time

BCAST = b"\xff" * 6
fails = []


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


class Host:
    def __init__(self, n, sw_port, local=None):
        self.mac = bytes([0, 0, 0x0c, 0, 0, n])
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", local or 0))
        self.port = self.s.getsockname()[1]
        self.sw = ("127.0.0.1", sw_port)

    def send(self, dst, tag):
        self.s.sendto(dst + self.mac + b"\x08\x00" + tag.encode().ljust(46, b"."), self.sw)

    def got(self, t=0.3):
        self.s.settimeout(t)
        out = []
        try:
            while True:
                out.append(self.s.recv(2048)[14:].rstrip(b".").decode("latin1"))
                self.s.settimeout(0.05)
        except (socket.timeout, ConnectionRefusedError):
            return out


def q922(dlci):
    return bytes([(dlci >> 4) << 2, (dlci & 15) << 4 | 1])


class FR:
    def __init__(self, sw_port):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", 0))
        self.sw = ("127.0.0.1", sw_port)
        self.seq = 0
        self.seen = 0

    def poll(self):
        """Cisco LMI full status enquiry; the reply's PVC DLCIs, or None."""
        self.seq = self.seq % 255 + 1
        self.s.sendto(q922(1023) + bytes([3, 9, 0, 0x75, 1, 1, 0, 3, 2, self.seq, self.seen]),
                      self.sw)
        r = self.recv()
        if r is None or r[:6] != q922(1023) + bytes([3, 9, 0, 0x7d]):
            return None
        self.seen = r[11]
        return {r[i + 2] << 8 | r[i + 3]: r[i + 4] for i in range(13, len(r), 8)}

    def recv(self, t=0.5):
        self.s.settimeout(t)
        try:
            return self.s.recv(4096)
        except (socket.timeout, ConnectionRefusedError):
            return None


def main():
    exe = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="udpswitch-vlan-")
    conf = os.path.join(tmp, "sw.conf")
    p10, p20, p30, pa, pb, plain = (free_port() for _ in range(6))
    srv_port = free_port()
    base_eth = ("vlan 10 %d users\n"
                "vlan 20 127.0.0.1:%d\n"
                "vlan-port 20 server 127.0.0.1:%d\n" % (p10, p20, srv_port))
    base_fr = ("port A %d cisco\n"
               "port B %d cisco\n"
               "pvc A 100 B 200\n" % (pa, pb))
    open(conf, "w").write("# Ethernet VLANs\n" + base_eth + "# Frame Relay\n" + base_fr)

    # the same UDP port for two services is refused
    bad = os.path.join(tmp, "bad.conf")
    open(bad, "w").write("vlan 10 %d\nport A %d\n" % (p10, p10))
    r = subprocess.run([exe, "--config", bad], capture_output=True, text=True, timeout=5)
    check("VLAN and Frame Relay port on one address refused",
          r.returncode != 0 and "both listen on" in r.stderr, r.stderr)
    open(bad, "w").write("vlan 10 %d\n" % plain)
    r = subprocess.run([exe, "--listen", str(plain), "--config", bad], capture_output=True,
                       text=True, timeout=5)
    check("VLAN on a --listen address refused",
          r.returncode != 0 and "as --listen" in r.stderr, r.stderr)

    sw = subprocess.Popen([exe, "--listen", "lab=%d" % plain, "--config", conf, "-v"],
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT)
    time.sleep(0.3)
    h1, h2 = Host(1, p10), Host(2, p10)            # VLAN 10
    h3 = Host(3, p20)                              # VLAN 20
    srv = Host(9, p20, srv_port)                   # VLAN 20, declared in the config
    h5, h6 = Host(5, plain), Host(6, plain)        # --listen segment
    A, B = FR(pa), FR(pb)
    allh = (h1, h2, h3, srv, h5, h6)
    try:
        # the declared port gets the very first flood of its VLAN
        h3.send(BCAST, "h3-hello")
        check("vlan-port gets floods before it has sent", srv.got() == ["h3-hello"])
        for h in (h1, h2, h5, h6):              # ports are learned from a first frame
            h.send(h.mac, "here")
        time.sleep(0.2)
        for h in allh:
            h.got(0.05)
        for h in (h1, h2, h5, h6):
            h.send(BCAST, "hello-%d" % h.mac[5])
        got = {h.mac[5]: h.got() for h in allh}
        check("VLAN 10 broadcast stays in VLAN 10",
              got[2] == ["hello-1"] and got[1] == ["hello-2"], got)
        check("--listen segment separate from the VLANs",
              got[5] == ["hello-6"] and got[6] == ["hello-5"] and got[3] == [] and got[9] == [],
              got)
        h1.send(h2.mac, "uni")
        check("unicast within VLAN 10", h2.got() == ["uni"] and h3.got(0.2) == [])
        srv.send(h3.mac, "srv-uni")
        check("learned unicast within VLAN 20", h3.got() == ["srv-uni"])

        # Frame Relay alongside
        check("Frame Relay LMI answers next to the VLANs", A.poll() == {100: 0x08})
        B.poll()
        A.poll()
        A.s.sendto(q922(100) + b"\x03\xccfr-data", A.sw)
        f = B.recv()
        check("Frame Relay PVC forwards next to the VLANs", f == q922(200) + b"\x03\xccfr-data", f)
        A.s.sendto(BCAST + h1.mac + b"\x08\x00" + b"x" * 46, A.sw)
        check("Ethernet frame on a Frame Relay port is dropped",
              B.recv(0.3) is None and all(h.got(0.05) == [] for h in allh))

        # reload: VLAN 10 removed, its UDP port becomes Frame Relay port C;
        # VLAN 30 added; VLAN 20 kept (with its learned MACs)
        open(conf, "w").write(
            "vlan 20 127.0.0.1:%d\nvlan-port 20 server 127.0.0.1:%d\nvlan 30 %d lab30\n"
            % (p20, srv_port, p30) + base_fr + "port C %d cisco\npvc C 300 A 101\n" % p10)
        sw.send_signal(signal.SIGHUP)
        time.sleep(0.5)
        C = FR(p10)
        check("reload: a removed VLAN's UDP port serves a new Frame Relay port",
              C.poll() == {300: 0x0a}, "")
        h1.send(BCAST, "old-vlan10")
        check("reload: removed VLAN no longer switches", h2.got() == [])
        h7, h8 = Host(7, p30), Host(8, p30)
        h8.send(h8.mac, "here")
        time.sleep(0.1)
        h7.send(BCAST, "vlan30")
        check("reload: new VLAN 30 switches", h8.got() == ["vlan30"])
        srv.send(h3.mac, "kept")
        check("reload: VLAN 20 keeps ports and MAC table", h3.got() == ["kept"])
        f = A.poll()
        check("reload: Frame Relay keeps its PVC and gains the new one",
              f is not None and f.get(100) == 0x02 and 101 in f, f)

        open(conf, "w").write("vlan 99999 %d\n" % free_port())
        sw.send_signal(signal.SIGHUP)
        time.sleep(0.5)
        h7.send(BCAST, "still")
        check("bad reload keeps the running configuration",
              h8.got() == ["still"] and A.poll() is not None)
    finally:
        sw.send_signal(signal.SIGUSR1)
        time.sleep(0.3)
        sw.terminate()
        out = sw.communicate(timeout=5)[0].decode()
    check("stats show VLANs, the --listen segment and Frame Relay",
          "vlan 20 segment vlan20" in out and "vlan 30 segment lab30" in out and
          "segment lab on" in out and "frame relay ports" in out and "server" in out, out[-1500:])
    check("reload error reported", "VLAN ID 99999 out of range" in out, out[-600:])
    if fails:
        print(out)
    print("FAIL" if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
