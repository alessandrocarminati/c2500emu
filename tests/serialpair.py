#!/usr/bin/env python3
"""Serial (HD64570) end-to-end test: two emulated 2501s back to back.

Both routers get Serial0 on the UDP backend pointing at each other, an empty
configuration (only the config register kept in NVRAM), and the second one a
cookie copy with a different MAC. The script configures them over their
telnet consoles, waits for Cisco HDLC keepalives to bring the line protocol
up, and pings both ways.

Usage: serialpair.py EMULATOR ROM COOKIE IOS
Exit status 0 when both pings succeed.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def main():
    emu, rom, cookie, ios = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="serialpair-")
    nv = bytes.fromhex("13152102f0a5") + bytes(32768 - 6)
    cookies = {"A": cookie, "B": os.path.join(tmp, "cookieB.bin")}
    shutil.copy(cookie, cookies["B"])
    with open(cookies["B"], "r+b") as f:
        f.seek(7)
        f.write(b"\x99")
    tports = {n: free_port(socket.SOCK_STREAM) for n in "AB"}
    uports = {n: free_port(socket.SOCK_DGRAM) for n in "AB"}
    procs = []
    for n, peer in (("A", "B"), ("B", "A")):
        nvram = os.path.join(tmp, "nv%s.bin" % n)
        with open(nvram, "wb") as f:
            f.write(nv)
        procs.append(subprocess.Popen(
            [emu, "-q", "--board", "2501", "-r", rom, "-c", cookies[n], "-n", nvram, "-f", ios,
             "--telnet", str(tports[n]), "--telnet-wait",
             "--serial0", "udp:%d:127.0.0.1:%d" % (uports[n], uports[peer])],
            stdin=subprocess.DEVNULL))
    cons = {}
    for n in "AB":
        for _ in range(100):
            try:
                s = socket.create_connection(("127.0.0.1", tports[n]))
                break
            except OSError:
                time.sleep(0.1)
        s.settimeout(0.2)
        cons[n] = [s, b""]

    def read(n, until, t):
        s = cons[n][0]
        end = time.time() + t
        while time.time() < end:
            try:
                cons[n][1] += s.recv(4096)
            except socket.timeout:
                pass
            if until in cons[n][1]:
                return True
        return False

    def cmd(n, line, until=b"#", t=20):
        cons[n][1] = b""
        cons[n][0].sendall(line.encode() + b"\r")
        read(n, until, t)
        return cons[n][1].decode("latin1").replace("\r", "")

    ok = False
    try:
        for n in "AB":
            if not read(n, b"dialog? [yes", 200):
                print("FAIL: router %s did not reach the setup dialog" % n)
                return 1
        for n, ip in (("A", "10.2.2.1"), ("B", "10.2.2.2")):
            cmd(n, "no", b"autoinstall? [yes", 60)
            cmd(n, "yes", b"Press RETURN", 60)
            cmd(n, "", b">", 10)
            cmd(n, "enable")
            cmd(n, "terminal length 0")
            for l in ("configure terminal", "hostname R" + n, "line con 0", "exec-timeout 0 0",
                      "interface serial0", "ip address %s 255.255.255.0" % ip, "no shutdown", "end"):
                cmd(n, l)
        time.sleep(25)          # HDLC keepalives bring the line protocol up
        for n in "AB":
            out = cmd(n, "show interface serial0", b"#", 10)
            print(n + ":", " | ".join(l.strip() for l in out.splitlines()
                                      if "line protocol" in l or "packets input" in l))
        rates = []
        for n, ip in (("A", "10.2.2.2"), ("B", "10.2.2.1")):
            out = cmd(n, "ping " + ip, b"Success rate", 40)
            r = [l.strip() for l in out.splitlines() if "Success" in l]
            print("R%s -> %s: %s" % (n, ip, r[-1] if r else "no result"))
            rates.append(bool(r) and ("100 percent" in r[-1] or "80 percent" in r[-1]))
        ok = all(rates)
    finally:
        for p in procs:
            p.terminate()
            p.wait(10)
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
