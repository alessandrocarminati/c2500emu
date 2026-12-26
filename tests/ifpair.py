#!/usr/bin/env python3
"""Two emulated routers back to back over Token Ring, BRI or Ethernet.

Both get the interface under test on the UDP backend pointing at each other
and an empty configuration. The script configures them over telnet consoles
and pings from A to B.

Usage: ifpair.py EMULATOR ROM IOS MODE [extra emulator options...]
  token    Token Ring 0
  token1   Token Ring 1 of a 2R2T board (pass --board 2515)
  bri      both B channels of a leased-line BRI0, one subnet each
  ethernet Ethernet 0
Exit status 0 when every ping succeeds (4 of 5 is enough: the first one may
be lost to ARP).
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

LEASED = ["interface bri0", "no shutdown", "exit", "isdn leased-line BRI0"]
MODES = {   # mode: (option, board, set-up lines, interfaces)
    "token": ("--token0", "2502", [], ["tokenring0"]),
    "token1": ("--token1", "2515", [], ["tokenring1"]),
    "bri": ("--bri0", "2503", LEASED, ["bri0:1", "bri0:2"]),
    "ethernet": ("--eth0", "2501", [], ["ethernet0"]),
}


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Router:
    def __init__(self, argv, port):
        self.proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL)
        self.buf = b""
        for _ in range(100):
            try:
                self.sock = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("no console")
        self.sock.settimeout(0.2)

    def read(self, until, t):
        """Collect console output until a text (or one of several) appears."""
        texts = until if isinstance(until, tuple) else (until,)
        end = time.time() + t
        while time.time() < end:
            if any(x in self.buf for x in texts):
                return True
            try:
                self.buf += self.sock.recv(4096)
            except socket.timeout:
                pass
        return False

    def cmd(self, line, until=b"#", t=20):
        self.buf = b""
        self.sock.sendall(line.encode() + b"\r")
        self.read(until, t)
        return self.buf.decode("latin1").replace("\r", "")


def main():
    emu, rom, ios, mode = sys.argv[1:5]
    option, board, setup, ports = MODES[mode]
    tmp = tempfile.mkdtemp(prefix="ifpair-")
    udp = [free_port(socket.SOCK_DGRAM) for _ in range(2)]
    routers = []
    ok = True
    try:
        for i in range(2):
            nvram = os.path.join(tmp, "nv%d.bin" % i)
            with open(nvram, "wb") as f:
                f.write(bytes.fromhex("13152102f0a5") + bytes(32768 - 6))
            tcp = free_port(socket.SOCK_STREAM)
            routers.append(Router(
                [emu, "-q", "--board", board, "-r", rom, "-n", nvram, "-f", ios,
                 "-m", "16", "--mac", "0000.0c00.000%d" % (i + 1),
                 "--telnet", str(tcp), "--telnet-wait",
                 option, "udp:%d:127.0.0.1:%d" % (udp[i], udp[1 - i])]
                + sys.argv[5:], tcp))
        for i, r in enumerate(routers):
            if not r.read(b"initial configuration dialog?", 200):
                print("FAIL: router %d did not reach the setup dialog" % i)
                return 1
            # with no saved configuration IOS may also offer AutoInstall
            if "autoinstall?" in r.cmd("no", (b"Press RETURN", b"autoinstall?"), 60):
                r.cmd("yes", b"Press RETURN", 60)
            r.cmd("", b">", 20)
            for line in ["enable", "terminal length 0", "configure terminal"] + setup:
                r.cmd(line)
            for k, port in enumerate(ports):
                r.cmd("interface " + port)
                if port.startswith("token"):
                    r.cmd("ring-speed 16")
                r.cmd("ip address 10.%d.0.%d 255.255.0.0" % (k + 1, i + 1))
                r.cmd("no shutdown")
            r.cmd("end")
        for k, port in enumerate(ports):
            for _ in range(6):
                out = routers[0].cmd("ping 10.%d.0.2" % (k + 1), b"round-trip", 15)
                good = "100 percent" in out or "80 percent" in out
                if good:
                    break
            print("%s: %s" % (port, "ping ok" if good else "no answer"))
            ok = ok and good
    finally:
        for r in routers:
            r.proc.terminate()
            r.proc.wait(10)
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
