#!/usr/bin/env python3
"""End-to-end Ethernet test for the AGS CSC-E and CSC-MCI cards.

Boots GS 8.0(9) with Ethernet 0 (csc-e@0) on a UDP backend and a preconfigured
NVRAM (ags_nvram(): Ethernet 0 = 172.16.1.1/24, Serial 0/1 addressed so GS does
not stop at its bootstrap prompt), then plays an IPv4 host (172.16.1.9, MAC
02:00:00:aa:bb:01) on the other end of the UDP "wire":

  - it ARP-resolves 172.16.1.1 and records the router's MAC,
  - pings it three times with a 56-byte echo and once with a 1400-byte echo,
    each answered by the router (four echo replies),
  - pings a foreign MAC and gets no answer: the card's address filter
    drops a unicast that is not its own station address.

With --decnet it continues: a frame to the DECnet hello group
AB00.0003.0000 is counted as input but not as a broadcast; DECnet node 1.3 then
rewrites the station address to AA00.0400.0304, the new address answers ARP and
ping, the old one is dropped, and a hello to AB00.0003.0000 arrives.

--mci tests port e0 of a CSC-MCI (csc-mci@0) instead of the CSC-E.
--platform NAME picks the CPU board (default csc2). --warm-up sends one ping
that does not count: IOS 11.2 drops the first packet to a host whose address it
still has to ask for by ARP.

Usage: ags_ethernet.py EMULATOR AGS_ROM AGS_IOS [--decnet] [--mci] [--warm-up]
                       [--platform NAME]
Exit status 0 when ARP resolves, all four pings answer, the foreign ping does
not, and (with --decnet) the address change and hello are seen. Only scratch
NVRAM files are written; no console transcripts saved.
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
# DECnet (node 1.3): every DECnet Ethernet takes AA00.0400.0304 and sends
# hellos to the AB00.0003.0000 group with Ethernet type 0x6003.
DECNET_MAC = bytes.fromhex("aa0004000304")
DECNET_HELLO_DST = bytes.fromhex("ab0000030000")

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
        self.hello_seen = False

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
            elif op == 1 and f[38:42] == PEER_IP:  # the router asks for us
                self.send(sha + PEER_MAC + b"\x08\x06" + struct.pack(
                    "!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, 2, PEER_MAC, PEER_IP,
                    sha, spa))
        elif etype == 0x0800 and len(f) >= 34:
            ip = f[14:]
            ihl = (ip[0] & 15) * 4
            total = struct.unpack("!H", ip[2:4])[0]
            if ip[9] != 1 or len(ip) < total:
                return
            icmp = ip[ihl:total]
            if icmp[0] == 0:                      # echo reply to our ping
                self.echo_replies += 1
        elif etype == 0x6003 and f[:6] == DECNET_HELLO_DST \
                and f[6:12] == DECNET_MAC:        # DECnet hello from the router
            self.hello_seen = True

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
        end = time.time() + seconds
        while time.time() < end:
            self.pump(0.1)
            if self.echo_replies > before:
                return True
        return False

    def send_decnet_multicast(self):
        # A frame to the DECnet hello group: the card accepts it (group bit
        # set) and the interface counts it as input without counting a
        # broadcast (AB00.0003.0000 is not ff:ff:ff:ff:ff:ff).
        self.send(DECNET_HELLO_DST + PEER_MAC + b"\x60\x03" + bytes(range(16)))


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

    def ctrl_z(self, peer, seconds=10):
        self.buf = b""
        self.s.sendall(b"\x1a")          # CTRL-Z: leave configuration mode
        return self.read(peer, seconds, PRIV_RE)


def eth0_stats(peer, con):
    """Run `show interfaces ethernet 0`; return (packets input, broadcasts)."""
    if not con.cmd(peer, "show interfaces ethernet 0", PRIV_RE, seconds=10):
        return None
    pin = re.search(rb"(\d+) packets input", con.buf)
    bc = re.search(rb"Received (\d+) broadcasts", con.buf)
    if not pin or not bc:
        return None
    return int(pin.group(1)), int(bc.group(1))


def multicast_burst(peer, con):
    """Packets input gained from ten DECnet multicasts. The CSC-MCI hears its
    own keepalives (one every 10 s), so a single frame would prove nothing."""
    before = eth0_stats(peer, con)
    for _ in range(10):
        peer.send_decnet_multicast()
        peer.pump(0.2)              # the channel has only a few RX buffers
    peer.pump(1)
    after = eth0_stats(peer, con)
    return after[0] - before[0] if before and after else None


def decnet_steps(peer, con, old_mac, problems, mci):
    """Multicast reception and the DECnet MAC change, run after the
    plain ping. `old_mac` is the address the router answered with before the
    change (02:00:00:00:00:01 for csc-e slot 0)."""
    # The CSC-MCI drops the group until DECnet programs its address filter.
    if mci:
        gained = multicast_burst(peer, con)
        if gained is None or gained >= 10:
            problems.append("multicast accepted before DECnet (%s)" % gained)
    # A frame to AB00.0003.0000 (type 0x6003) is counted as input but not as
    # a broadcast: the card's filter accepts the group address.
    s1 = eth0_stats(peer, con)
    peer.send_decnet_multicast()
    peer.pump(1.5)
    s2 = eth0_stats(peer, con)
    if mci:
        pass
    elif not s1 or not s2:
        problems.append("show interfaces ethernet 0 reported no stats")
    elif s2[0] <= s1[0]:
        problems.append("multicast frame not counted (packets input %d -> %d)"
                        % (s1[0], s2[0]))
    elif s2[1] != s1[1]:
        problems.append("broadcast count moved on a multicast (%d -> %d)"
                        % (s1[1], s2[1]))
    # The DECnet recipe: routing node 1.3, then a cost on Ethernet 0, which
    # rewrites the card's station address. GS 8.0(9) asks "Configuring from
    # terminal, memory, or network [terminal]?"; the RETURN takes the default
    # and the configuration banner follows. The "Booting network-confg" noise
    # after it is harmless but delays the (config)# prompt, so the three
    # commands are sent once the banner is up
    # and the change is verified through ARP rather than per-command prompts.
    question = re.compile(rb"Configuring from terminal|\[terminal\]", re.I)
    banner = re.compile(rb"Enter configuration commands", re.I)
    if not con.cmd(peer, "configure terminal", question, seconds=15):
        problems.append("configure terminal did not ask for a config source")
        return
    if not con.cmd(peer, "", banner, seconds=30):
        problems.append("no configuration banner after RETURN")
        return
    for line in ("decnet routing 1.3", "interface ethernet 0", "decnet cost 10"):
        con.buf = b""
        con.s.sendall(line.encode() + b"\r")
        peer.pump(2)                   # let GS take each command before the next
    if not con.ctrl_z(peer):
        problems.append("CTRL-Z did not return the privileged prompt")
        return
    peer.pump(3)                       # ~3 s for the address change to land
    peer.router_mac = None
    if not peer.resolve():
        problems.append("no ARP answer after the DECnet address change")
        return
    if peer.router_mac != DECNET_MAC:
        problems.append("MAC did not change to AA00.0400.0304 (got %s)"
                        % peer.router_mac.hex())
        return
    if not peer.ping(peer.router_mac, 56, 0x400):
        problems.append("ping to the new MAC AA00.0400.0304 got no answer")
    before = peer.echo_replies
    peer.ping(old_mac, 56, 0x500, seconds=3)
    if peer.echo_replies != before:
        problems.append("ping to the old MAC %s was answered" % old_mac.hex())
    end = time.time() + 20               # hellos go to AB00.0003.0000
    while time.time() < end and not peer.hello_seen:
        peer.pump(0.2)
    if not peer.hello_seen:
        problems.append("no DECnet hello to AB00.0003.0000 within 20 s")
    if mci:
        gained = multicast_burst(peer, con)
        if gained is None or gained < 10:
            problems.append("multicast not received after DECnet (%s of 10)"
                            % gained)
    print("DECnet: MAC %s, input %s->%s broadcasts %s->%s, hello %s"
          % (peer.router_mac.hex(),
             s1[0] if s1 else "?", s2[0] if s2 else "?",
             s1[1] if s1 else "?", s2[1] if s2 else "?",
             peer.hello_seen), flush=True)


def main():
    emu, ags_rom, ags_img = sys.argv[1:4]
    options = sys.argv[4:]
    decnet, mci = "--decnet" in options, "--mci" in options
    platform = (options[options.index("--platform") + 1]
                if "--platform" in options else "csc2")
    tport = free_port(socket.SOCK_STREAM)
    uemu, upeer = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_DGRAM)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", upeer))
    peer = Peer(sock, ("127.0.0.1", uemu))

    nvram = "/tmp/ags-ethernet-nvram-%d.bin" % os.getpid()
    with open(nvram, "wb") as f:
        # The CSC-MCI has a second Ethernet port; without an address for it GS
        # 8.0(9) stops at its bootstrap prompt.
        f.write(ags_nvram(eth_ip="172.16.1.1 255.255.255.0\ninterface Ethernet 1"
                                 "\n ip address 172.17.1.1") if mci
                else ags_nvram())
    wire = "udp:%d:127.0.0.1:%d" % (uemu, upeer)
    cards = (["--card", "csc-mci@0,e0=" + wire] if mci else
             ["--card", "csc-mci@0", "--card", "csc-e@0,eth=" + wire])

    problems = []
    proc = subprocess.Popen(
        [emu, "-q", "--platform", platform, "-r", ags_rom, "--ags-image", ags_img,
         "--confreg", "0x2101", "--card", "nvram@0", *cards,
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
                old_mac = peer.router_mac
                if "--warm-up" in options:
                    peer.ping(peer.router_mac, 56, 0xF0)
                    peer.echo_replies = 0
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
                if decnet and not problems:
                    decnet_steps(peer, con, old_mac, problems, mci)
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
    print("PASS: AGS %s ARP, 56/1400-byte ping answered, foreign MAC dropped"
          % ("CSC-MCI" if mci else "CSC-E"))
    return 0


if __name__ == "__main__":
    sys.exit(main())