#!/usr/bin/env python3
"""End-to-end Ethernet test.

Starts the emulator with Ethernet0 on the UDP backend and the console on
telnet, plays a tiny IPv4 host (10.1.1.2) on the other end of the UDP "wire"
that answers ARP and ICMP echo, configures the router over the console and
pings in both directions:

  router -> peer:  "ping 10.1.1.2" on the router console
  peer -> router:  ICMP echo requests sent from this script to 10.1.1.1

Usage: netpeer.py EMULATOR ROM COOKIE IOS [PORT [EMULATOR ARGS...]]
(runs with an empty configuration; PORT is 0 or 1 for Ethernet0/1, default 0)
Exit status 0 when both directions work.
"""
import os
import select
import socket
import struct
import subprocess
import sys
import time

ROUTER_IP = bytes([10, 1, 1, 1])
PEER_IP = bytes([10, 1, 1, 2])
PEER_MAC = bytes.fromhex("020000000002")


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def csum(data):
    if len(data) % 2:
        data += b"\0"
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    s = (s >> 16) + (s & 0xFFFF)
    s += s >> 16
    return (~s) & 0xFFFF


class Peer:
    def __init__(self, sock, emu_addr):
        self.sock = sock
        self.emu = emu_addr
        self.router_mac = None
        self.echo_replies = 0
        self.echo_requests_answered = 0

    def send(self, frame):
        if os.environ.get("NETPEER_DEBUG"):
            print("  tx", frame[:64].hex())
        self.sock.sendto(frame, self.emu)

    def ip_packet(self, proto, payload, ident=1):
        hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), ident, 0, 64,
                          proto, 0, PEER_IP, ROUTER_IP)
        hdr = hdr[:10] + struct.pack("!H", csum(hdr)) + hdr[12:]
        return hdr + payload

    def ping_router(self, seq):
        if not self.router_mac:
            self.arp_request()
            return
        icmp = struct.pack("!BBHHH", 8, 0, 0, 0x1234, seq) + b"c2500emu" * 4
        icmp = icmp[:2] + struct.pack("!H", csum(icmp)) + icmp[4:]
        self.send(self.router_mac + PEER_MAC + b"\x08\x00" + self.ip_packet(1, icmp, seq))

    def arp_request(self):
        arp = struct.pack("!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, 1, PEER_MAC, PEER_IP,
                          b"\0" * 6, ROUTER_IP)
        self.send(b"\xff" * 6 + PEER_MAC + b"\x08\x06" + arp)

    def handle(self, f):
        if os.environ.get("NETPEER_DEBUG"):
            print("  rx", f[:64].hex())
        if len(f) < 14:
            return
        dst, src, etype = f[:6], f[6:12], struct.unpack("!H", f[12:14])[0]
        if etype == 0x0806 and len(f) >= 42:
            op = struct.unpack("!H", f[20:22])[0]
            sha, spa, tpa = f[22:28], f[28:32], f[38:42]
            if spa == ROUTER_IP:
                self.router_mac = sha
            if op == 1 and tpa == PEER_IP:
                arp = struct.pack("!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, 2, PEER_MAC, PEER_IP,
                                  sha, spa)
                self.send(sha + PEER_MAC + b"\x08\x06" + arp)
        elif etype == 0x0800 and len(f) >= 34:
            ip = f[14:]
            ihl = (ip[0] & 15) * 4
            proto, dst_ip = ip[9], ip[16:20]
            if proto != 1 or dst_ip != PEER_IP:
                return
            icmp = ip[ihl:struct.unpack("!H", ip[2:4])[0]]
            if icmp[0] == 8:          # echo request from the router
                rep = b"\0\0\0\0" + icmp[4:]
                rep = rep[:2] + struct.pack("!H", csum(rep)) + rep[4:]
                self.send(src + PEER_MAC + b"\x08\x00" + self.ip_packet(1, rep))
                self.echo_requests_answered += 1
            elif icmp[0] == 0:        # echo reply to our ping
                self.echo_replies += 1

    def pump(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.sock], [], [], 0.05)
            if r:
                self.handle(self.sock.recv(2048))


class Console:
    def __init__(self, port):
        for _ in range(100):
            try:
                self.s = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.1)
        self.s.setblocking(False)
        self.buf = b""

    def read(self, peer, seconds, until=None):
        end = time.time() + seconds
        while time.time() < end:
            peer.pump(0.05)
            try:
                d = self.s.recv(4096)
                if not d:
                    return False
                self.buf += d
            except BlockingIOError:
                pass
            if until and any(u in self.buf for u in (until if isinstance(until, tuple) else (until,))):
                return True
        return False

    def cmd(self, peer, line, until=b"#", seconds=20):
        self.buf = b""
        self.s.sendall(line.encode() + b"\r")
        r = self.read(peer, seconds, until)
        if os.environ.get("NETPEER_DEBUG"):
            print("  console:", self.buf.decode("latin1").replace("\r", "").strip()[-300:])
        return r


def main():
    emu, rom, cookie, ios = sys.argv[1:5]
    port = int(sys.argv[5]) if len(sys.argv) > 5 else 0
    extra = sys.argv[6:]
    # NVRAM with only the config register kept (0x2102 at offset 2, guarded
    # by 0xF0A5): no saved config, no enable password -> IOS setup dialog
    nvram = "/tmp/netpeer-nvram-%d.bin" % os.getpid()
    with open(nvram, "wb") as f:
        f.write(bytes.fromhex("13152102f0a5") + bytes(32768 - 6))
    tport, uemu, upeer = free_port(socket.SOCK_STREAM), free_port(socket.SOCK_DGRAM), \
        free_port(socket.SOCK_DGRAM)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", upeer))
    peer = Peer(sock, ("127.0.0.1", uemu))

    proc = subprocess.Popen([emu, "-q", "-r", rom, "-c", cookie, "-n", nvram, "-f", ios,
                             "--telnet", str(tport), "--telnet-wait",
                             "--eth%d" % port, "udp:%d:127.0.0.1:%d" % (uemu, upeer)] + extra,
                            stdin=subprocess.DEVNULL)
    ok = False
    try:
        con = Console(tport)
        if not con.read(peer, 150, b"configuration dialog? [yes"):
            print("FAIL: router did not boot to the setup dialog")
            return 1
        con.cmd(peer, "no", until=(b"Press RETURN", b"terminate autoinstall?"), seconds=60)
        if b"terminate autoinstall?" in con.buf:    # boards with serial ports
            con.cmd(peer, "yes", until=b"Press RETURN", seconds=60)
        con.cmd(peer, "", until=b">", seconds=10)
        con.cmd(peer, "enable", until=b"#", seconds=10)
        for line in ("configure terminal", "interface ethernet%d" % port,
                     "ip address 10.1.1.1 255.255.255.0", "no shutdown", "end"):
            con.cmd(peer, line, until=b"#", seconds=10)
        con.read(peer, 8)             # let the interface come up
        con.cmd(peer, "ping 10.1.1.2", until=b"Success rate", seconds=40)
        out = con.buf.decode("latin1")
        rate = [l for l in out.splitlines() if "Success rate" in l]
        print("router -> peer:", rate[0].strip() if rate else "no result")
        for seq in range(1, 6):
            peer.ping_router(seq)
            peer.pump(0.5)
        print("peer -> router: %d/5 echo replies" % peer.echo_replies)
        con.cmd(peer, "show interface ethernet%d" % port, until=b"output buffer", seconds=10)
        for l in con.buf.decode("latin1").splitlines():
            if any(k in l for k in ("line protocol", "Hardware", "packets input", "packets output")):
                print("   ", l.strip())
        # the first echo is usually lost to ARP resolution (".!!!!"), as on
        # real routers
        ok = bool(rate) and ("100 percent" in rate[0] or "80 percent" in rate[0]) \
            and peer.echo_replies >= 4
    finally:
        proc.terminate()
        proc.wait(10)
        os.unlink(nvram)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
