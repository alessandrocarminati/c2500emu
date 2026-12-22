#!/usr/bin/env python3
"""End-to-end Ethernet test for the AGS CSC-E card.

Boots GS 8.0(9) with Ethernet 0 (csc-e@0) on a UDP backend and a preconfigured
NVRAM (ags_nvram(): Ethernet 0 = 172.16.1.1/24, Serial 0/1 addressed so GS does
not stop at its bootstrap prompt), then plays an IPv4 host (172.16.1.9, MAC
02:00:00:aa:bb:01) on the other end of the UDP "wire":

  - it ARP-resolves 172.16.1.1 and records the router's MAC,
  - pings it three times with a 56-byte echo and once with a 1400-byte echo,
    each answered by the router (four echo replies),
  - pings a foreign MAC and gets no answer: the card's address filter
    drops a unicast that is not its own station address.

Usage: ags_ethernet.py EMULATOR AGS_ROM AGS_IOS
Exit status 0 when ARP resolves, all four pings answer and the foreign ping
does not. Only scratch NVRAM files are written; no console transcripts saved.
"""
import os
import re
import select
import socket
import struct
import subprocess
import sys
import time

ROUTER_IP = bytes([172, 16, 1, 1])
PEER_IP = bytes([172, 16, 1, 9])
PEER_MAC = bytes.fromhex("020000aabb01")
FOREIGN_MAC = bytes.fromhex("020000000099")   # unicast, not the router's

# Reuse the AGS NVRAM image and the IOS prompt patterns from the serial-pair
# test so the two harnesses cannot drift apart.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ags_serialpair import ags_nvram, PROMPT, PRIV_PROMPT

PROMPT_RE = re.compile(PROMPT, re.M | re.I)
PRIV_RE = re.compile(PRIV_PROMPT, re.M | re.I)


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
    """A tiny IPv4 host on the UDP wire: ARP client and ICMP echo client."""

    def __init__(self, sock, emu_addr):
        self.sock = sock
        self.emu = emu_addr
        self.router_mac = None
        self.echo_replies = 0

    def send(self, frame):
        if len(frame) < 60:                 # the recipe pads to the Ethernet minimum
            frame += b"\0" * (60 - len(frame))
        self.sock.sendto(frame, self.emu)

    def ip_packet(self, proto, payload, ident):
        hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), ident,
                          0, 64, proto, 0, PEER_IP, ROUTER_IP)
        hdr = hdr[:10] + struct.pack("!H", csum(hdr)) + hdr[12:]
        return hdr + payload

    def arp_request(self):
        arp = struct.pack("!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, 1, PEER_MAC,
                          PEER_IP, b"\0" * 6, ROUTER_IP)
        self.send(b"\xff" * 6 + PEER_MAC + b"\x08\x06" + arp)

    def echo_request(self, dst_mac, data_len, ident):
        icmp = struct.pack("!BBHHH", 8, 0, 0, ident, 0) + bytes(data_len)
        icmp = icmp[:2] + struct.pack("!H", csum(icmp)) + icmp[4:]
        self.send(dst_mac + PEER_MAC + b"\x08\x00" +
                  self.ip_packet(1, icmp, ident))

    def handle(self, f):
        if len(f) < 14:
            return
        etype = struct.unpack("!H", f[12:14])[0]
        if etype == 0x0806 and len(f) >= 42:
            op = struct.unpack("!H", f[20:22])[0]
            sha, spa = f[22:28], f[28:32]
            if op == 2 and spa == ROUTER_IP:      # ARP reply from the router
                self.router_mac = sha
        elif etype == 0x0800 and len(f) >= 34:
            ip = f[14:]
            ihl = (ip[0] & 15) * 4
            total = struct.unpack("!H", ip[2:4])[0]
            if ip[9] != 1 or len(ip) < total:
                return
            icmp = ip[ihl:total]
            if icmp[0] == 0:                      # echo reply to our ping
                self.echo_replies += 1

    def pump(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.sock], [], [], 0.05)
            if r:
                self.handle(self.sock.recv(2048))

    def resolve(self, seconds=8):
        end = time.time() + seconds
        while time.time() < end and self.router_mac is None:
            self.arp_request()
            self.pump(0.3)
        return self.router_mac is not None

    def ping(self, dst_mac, data_len, ident, seconds=3):
        before = self.echo_replies
        self.echo_request(dst_mac, data_len, ident)
        self.pump(seconds)
        return self.echo_replies > before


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

    def read(self, peer, seconds, pattern):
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
            if pattern.search(self.buf):
                return True
        return False

    def cmd(self, peer, line, pattern, seconds=30):
        self.buf = b""
        self.s.sendall(line.encode() + b"\r")
        return self.read(peer, seconds, pattern)


def main():
    emu, ags_rom, ags_img = sys.argv[1:4]
    tport = free_port(socket.SOCK_STREAM)
    uemu, upeer = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_DGRAM)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", upeer))
    peer = Peer(sock, ("127.0.0.1", uemu))

    nvram = "/tmp/ags-ethernet-nvram-%d.bin" % os.getpid()
    with open(nvram, "wb") as f:
        f.write(ags_nvram())

    problems = []
    proc = subprocess.Popen(
        [emu, "-q", "--platform", "csc2", "-r", ags_rom, "--ags-image", ags_img,
         "--confreg", "0x2101", "--card", "nvram@0", "--card", "csc-mci@0",
         "--card", "csc-e@0", "--ethernet", "csc-e@0/0=udp:%d:127.0.0.1:%d" % (uemu, upeer),
         "--nvram", nvram, "--telnet", str(tport), "--telnet-wait"],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL)
    ok = False
    try:
        con = Console(tport)
        if not con.read(peer, 200, re.compile(b"Press RETURN", re.I)):
            problems.append("AGS did not reach the Press RETURN prompt")
        elif not con.cmd(peer, "", PROMPT_RE, seconds=90):
            problems.append("no IOS prompt after RETURN")
        elif not con.cmd(peer, "enable", PRIV_RE, seconds=15):
            problems.append("enable did not reach the privileged prompt")
        elif not con.cmd(peer, "terminal length 0", PRIV_RE, seconds=15):
            problems.append("terminal length 0 failed")
        else:
            if not peer.resolve():
                problems.append("ARP for 172.16.1.1 got no answer")
            elif peer.router_mac == FOREIGN_MAC:
                problems.append("foreign MAC collides with the router's MAC")
            else:
                for i in range(3):
                    if not peer.ping(peer.router_mac, 56, 0x100 + i):
                        problems.append("56-byte ping %d got no answer" % (i + 1))
                if not peer.ping(peer.router_mac, 1400, 0x200):
                    problems.append("1400-byte ping got no answer")
                if peer.echo_replies != 4:
                    problems.append("expected 4 echo replies, got %d" % peer.echo_replies)
                before = peer.echo_replies
                peer.ping(FOREIGN_MAC, 56, 0x300, seconds=3)
                if peer.echo_replies != before:
                    problems.append("foreign-MAC ping was answered (%d extra)"
                                    % (peer.echo_replies - before))
                print("router MAC: %s; echo replies: %d (foreign answered: %s)"
                      % (peer.router_mac.hex() if peer.router_mac else "none",
                         peer.echo_replies, peer.echo_replies != before), flush=True)
        ok = not problems
    finally:
        proc.terminate()
        try:
            proc.wait(10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(10)
        os.unlink(nvram)
    if problems:
        print("FAIL: " + "; ".join(problems))
        return 1
    print("PASS: AGS CSC-E ARP, 56/1400-byte ping answered, foreign MAC dropped")
    return 0


if __name__ == "__main__":
    sys.exit(main())