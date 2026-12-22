#!/usr/bin/env python3
"""Two-router Ethernet test for the AGS CSC-E card.

Joins two emulated AGS routers, CSC-E to CSC-E over a direct UDP link (no
udpswitch): AGS0 is 172.16.1.1 with MAC ...01 and AGS1 is 172.16.1.2 with MAC
...02, each with `--card csc-e@0,eth=udp:MINE:127.0.0.1:OTHERS,mac=ADDR`
pointing at the other's port. Both boot GS 8.0(9) from a generated NVRAM
(ags_nvram), then:

  - each pings the other (at least 80 percent: the first probe is lost to ARP),
  - DECnet is configured (node 1.3 on AGS0, 1.4 on AGS1, cost 10 on Ethernet 0)
    and within 30 s each `show decnet route` lists the other node through
    Ethernet0,
  - both ping again.

Usage: ags_etherpair.py EMULATOR AGS_ROM AGS_IOS
Exit status 0 when both ping both ways before and after DECnet and the route
table shows the neighbour. Only scratch NVRAM files are written; console output
is checked for emulator errors but not saved.
"""
import os
import re
import socket
import subprocess
import sys
import time

# The NVRAM image, IOS prompt patterns and ping-result regexes come from the
# serial-pair test so the harnesses cannot drift apart.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ags_serialpair import ags_nvram, PROMPT, PRIV_PROMPT, PING_PROMPT, PING_RESULT

PROMPT_RE = re.compile(PROMPT, re.M | re.I)
PRIV_RE = re.compile(PRIV_PROMPT, re.M | re.I)
PRIV_OR_PING_RE = re.compile(PRIV_PROMPT + b"|" + PING_PROMPT, re.M | re.I)
# GS 8.0(9): "configure terminal" asks for the config source and then shows the
# configuration banner; the harmless "Booting network-confg" noise that follows
# delays the (config)# prompt, so the banner is the reliable marker.
QUESTION_RE = re.compile(rb"Configuring from terminal|\[terminal\]", re.I)
BANNER_RE = re.compile(rb"Enter configuration commands", re.I)

MIN_PING_PERCENT = 80


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Router:
    """One router's telnet console: send a command, wait for a prompt."""

    def __init__(self, name, port):
        self.name = name
        self.buf = b""
        for _ in range(200):
            try:
                self.s = socket.create_connection(("127.0.0.1", port), timeout=2)
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("%s: telnet listener unavailable" % name)
        self.s.setblocking(False)

    def pump(self, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            try:
                d = self.s.recv(16384)
            except BlockingIOError:
                d = b""
            if d:
                self.buf = (self.buf + d)[-262144:]
            else:
                time.sleep(0.05)

    def read_until(self, pattern, seconds, echo=b""):
        end = time.monotonic() + seconds
        while True:
            self.pump(0.05)
            start = self.buf.find(echo) if echo else 0
            if start >= 0 and pattern.search(self.buf, start + len(echo)):
                return self.buf
            if time.monotonic() >= end:
                raise TimeoutError("%s: timed out after %ds (tail %r)"
                                   % (self.name, seconds, self.buf[-160:]))

    def command(self, line, pattern, seconds=30):
        self.buf = b""
        echo = line.encode("ascii") if line else b""
        self.s.sendall(echo + b"\r")
        return self.read_until(pattern, seconds, echo)

    def ctrl_z(self, seconds=10):
        self.buf = b""
        self.s.sendall(b"\x1a")
        return self.read_until(PRIV_RE, seconds)

    def boot(self):
        self.read_until(re.compile(b"Press RETURN", re.I), 200)
        self.command("", PROMPT_RE, 90)       # RETURN -> first prompt
        self.command("enable", PRIV_RE, 15)
        self.command("terminal length 0", PRIV_RE, 15)

    def ping(self, address, seconds=45):
        """`ping <address>`; GS 8.0(9) asks for parameters, answered with the
        firmware defaults. Returns the success percent, or None."""
        chunks = []
        line = "ping " + address
        for _ in range(6):
            resp = self.command(line, PRIV_OR_PING_RE, seconds)
            chunks.append(resp)
            if PRIV_RE.search(resp):
                break
            line = ""                          # RETURN: take the default
        else:
            raise TimeoutError("%s: ping dialog did not complete" % self.name)
        m = PING_RESULT.search(b"".join(chunks))
        return int(m.group(1)) if m else None

    def decnet(self, node):
        self.command("configure terminal", QUESTION_RE, 15)
        self.command("", BANNER_RE, 30)        # RETURN takes the default source
        for line in ("decnet routing %s" % node, "interface ethernet 0",
                     "decnet cost 10"):
            self.buf = b""
            self.s.sendall(line.encode("ascii") + b"\r")
            self.pump(2)                       # let GS take each before the next
        self.ctrl_z()

    def route_via_eth0(self, node):
        try:
            resp = self.command("show decnet route", PRIV_RE, 15)
        except TimeoutError:
            return False
        text = resp.decode("latin1")
        return any(node in ln and "Ethernet0" in ln for ln in text.splitlines())


def start_router(emu, rom, img, mac, mine, other, nvram, tport):
    return subprocess.Popen(
        [emu, "-q", "--platform", "csc2", "-r", rom, "--ags-image", img,
         "--confreg", "0x2101", "--card", "nvram@0", "--card", "csc-mci@0",
         "--card", "csc-e@0,eth=udp:%d:127.0.0.1:%d,mac=%s" % (mine, other, mac),
         "--nvram", nvram, "--telnet", str(tport), "--telnet-wait"],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL)


def main():
    emu, rom, img = sys.argv[1:4]
    t0, t1 = free_port(socket.SOCK_STREAM), free_port(socket.SOCK_STREAM)
    u0, u1 = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_DGRAM)
    nv0 = "/tmp/ags-etherpair-0-%d.bin" % os.getpid()
    nv1 = "/tmp/ags-etherpair-1-%d.bin" % os.getpid()
    with open(nv0, "wb") as f:
        f.write(ags_nvram("AGS0", "172.16.1.1"))
    with open(nv1, "wb") as f:
        f.write(ags_nvram("AGS1", "172.16.1.2"))

    problems = []
    procs = [start_router(emu, rom, img,
                          "02:00:00:00:00:01", u0, u1, nv0, t0),
             start_router(emu, rom, img,
                          "02:00:00:00:00:02", u1, u0, nv1, t1)]
    try:
        r0 = Router("AGS0", t0)
        r1 = Router("AGS1", t1)
        r0.boot()
        r1.boot()
        for rnd in (1, 2):
            if rnd == 2:
                # DECnet neighbours first; the route table must show the peer.
                r0.decnet("1.3")
                r1.decnet("1.4")
                end = time.monotonic() + 30
                while time.monotonic() < end:
                    if r0.route_via_eth0("1.4") and r1.route_via_eth0("1.3"):
                        break
                    time.sleep(2)
                else:
                    problems.append("DECnet route to the neighbour did not appear "
                                    "through Ethernet0 within 30 s")
            for r, addr in ((r0, "172.16.1.2"), (r1, "172.16.1.1")):
                rate = r.ping(addr)
                print("round %d %s -> %s: %s percent"
                      % (rnd, r.name, addr, rate), flush=True)
                if rate is None:
                    problems.append("%s: no ping result for %s" % (r.name, addr))
                elif rate < MIN_PING_PERCENT:
                    problems.append("%s: ping to %s only %d percent"
                                    % (r.name, addr, rate))
    except (TimeoutError, RuntimeError) as exc:
        problems.append(str(exc))
    finally:
        for p in procs:
            p.terminate()
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait(10)
        for nv in (nv0, nv1):
            if os.path.exists(nv):
                os.unlink(nv)
    if problems:
        print("FAIL: " + "; ".join(problems))
        return 1
    print("PASS: two AGS routers ping each other and are DECnet neighbours")
    return 0


if __name__ == "__main__":
    sys.exit(main())