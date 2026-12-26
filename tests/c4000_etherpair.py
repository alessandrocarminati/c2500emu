#!/usr/bin/env python3
"""Two-router Ethernet test for the Cisco 4000 EIM.

Joins two emulated c4000 routers, EIM to EIM over a direct UDP link (no
udpswitch): router A is 172.16.1.1 with MAC ...01 and router B is 172.16.1.2
with MAC ...02, each fitted with `--nim eim@0,eth=udp:MINE:127.0.0.1:OTHERS`
and a distinct `--mac` (the board cookie's Ethernet address). Both boot
the 11.2 image from a fresh NVRAM with confreg 0x0141, decline the setup
dialog over their telnet consoles, configure Ethernet0, and ping each other.

The 4000 has the 2500's NVRAM layout and console, so this follows
serialpair.py; the Router/ping harness and the 80 percent rule (the first
probe is lost to ARP) come from ags_etherpair.py.

Usage: c4000_etherpair.py EMULATOR ROM IMAGE
Exit status 0 when both routers ping both ways at 80 percent or better.
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

# The prompt patterns and ping-result regex come from the serial-pair test so
# the harnesses cannot drift apart.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ags_serialpair import PROMPT, PRIV_PROMPT, PING_PROMPT, PING_RESULT

PROMPT_RE = re.compile(PROMPT, re.M | re.I)
PRIV_RE = re.compile(PRIV_PROMPT, re.M | re.I)
PRIV_OR_PING_RE = re.compile(PRIV_PROMPT + b"|" + PING_PROMPT, re.M | re.I)
DIALOG_RE = re.compile(rb"dialog\? \[yes", re.I)
RETURN_RE = re.compile(rb"Press RETURN", re.I)
LINEPROTO_UP_RE = re.compile(rb"line protocol is up", re.I)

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
        for _ in range(300):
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
                                   % (self.name, seconds, self.buf[-200:]))

    def command(self, line, pattern, seconds=30):
        self.buf = b""
        echo = line.encode("ascii") if line else b""
        self.s.sendall(echo + b"\r")
        return self.read_until(pattern, seconds, echo)

    def boot(self):
        """confreg 0x0141 -> the setup dialog: decline it, press RETURN, then
        enable. The 4000 image is slow to self-decompress, so be generous."""
        self.read_until(DIALOG_RE, 300)
        self.command("no", RETURN_RE, 180)
        self.command("", PROMPT_RE, 180)        # RETURN -> first prompt
        self.command("enable", PRIV_RE, 20)
        self.command("terminal length 0", PRIV_RE, 20)

    def configure_eth(self, ip):
        self.command("configure terminal", PRIV_RE, 20)
        self.command("interface ethernet0", PRIV_RE, 20)
        self.command("ip address %s 255.255.255.0" % ip, PRIV_RE, 20)
        self.command("no shutdown", PRIV_RE, 20)
        self.command("end", PRIV_RE, 20)

    def wait_lineproto_up(self, seconds=90):
        """Poll `show interface ethernet0` until the line protocol is up."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            out = self.command("show interface ethernet0", PRIV_RE, 20)
            if LINEPROTO_UP_RE.search(out):
                return True
            time.sleep(2)
        return False

    def ping(self, address, seconds=45):
        """`ping <address>`; some IOS versions ask for parameters, answered
        with the firmware defaults. Returns the success percent, or None."""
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


def start_router(emu, rom, img, mac, mine, other, nvram, tport):
    return subprocess.Popen(
        [emu, "--platform", "c4000", "-q", "-r", rom, "--c4000-image", img,
         "--confreg", "0x0141", "--mac", mac,
         "--nim", "eim@0,eth=udp:%d:127.0.0.1:%d" % (mine, other),
         "-n", nvram, "--telnet", str(tport), "--telnet-wait"],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL)


def main():
    emu, rom, img = sys.argv[1:4]
    tmp = tempfile.mkdtemp(prefix="c4000-etherpair-")
    tports = {"A": free_port(socket.SOCK_STREAM),
              "B": free_port(socket.SOCK_STREAM)}
    uports = {"A": free_port(socket.SOCK_DGRAM),
              "B": free_port(socket.SOCK_DGRAM)}
    procs = []
    for n, peer, ip, mac in (("A", "B", "172.16.1.1", "02:00:00:00:00:01"),
                             ("B", "A", "172.16.1.2", "02:00:00:00:00:02")):
        nvram = os.path.join(tmp, "nv%s.bin" % n)
        open(nvram, "wb").close()              # fresh; --confreg sets the rest
        procs.append(start_router(emu, rom, img, mac,
                                  uports[n], uports[peer], nvram, tports[n]))

    problems = []
    try:
        rA = Router("A", tports["A"])
        rB = Router("B", tports["B"])
        rA.boot()
        rB.boot()
        rA.configure_eth("172.16.1.1")
        rB.configure_eth("172.16.1.2")
        for r in (rA, rB):
            if not r.wait_lineproto_up():
                problems.append("%s: Ethernet0 line protocol did not come up"
                                % r.name)
        for r, addr in ((rA, "172.16.1.2"), (rB, "172.16.1.1")):
            rate = r.ping(addr)
            print("%s -> %s: %s percent" % (r.name, addr, rate), flush=True)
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
        for n in "AB":
            nv = os.path.join(tmp, "nv%s.bin" % n)
            if os.path.exists(nv):
                os.unlink(nv)
        os.rmdir(tmp)
    if problems:
        print("FAIL: " + "; ".join(problems))
        return 1
    print("PASS: two c4000 routers ping each other over the EIM link")
    return 0


if __name__ == "__main__":
    sys.exit(main())