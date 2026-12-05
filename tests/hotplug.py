#!/usr/bin/env python3
"""Cable hot-plug from the debug monitor.

Router A (telnet console) has Serial0 on a UDP link from the start. Router
B runs on a pseudo-terminal (stdio console, as a user would) with Serial0
unplugged. Both get an empty configuration and an IP address on Serial0.
Then the script presses Ctrl-] d on B, runs "link serial0 udp:..." in the
monitor and continues: B's Serial0 must come up and both routers must
ping each other over HDLC.

Usage: hotplug.py EMULATOR ROM COOKIE IOS
"""
import os
import pty
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Con:
    """A console: telnet socket or pty master fd."""

    def __init__(self, rd, wr):
        self.rd, self.wr, self.buf = rd, wr, b""

    def read(self, until, t):
        end = time.time() + t
        while time.time() < end:
            r, _, _ = select.select([self.rd], [], [], 0.2)
            if r:
                try:
                    d = os.read(self.rd, 4096)
                except OSError:
                    return False
                if not d:
                    return False
                self.buf += d
            if any(u in self.buf for u in until):
                return True
        return False

    def send(self, data):
        os.write(self.wr, data)

    def cmd(self, line, until=(b"#",), t=30):
        self.buf = b""
        self.send(line.encode() + b"\r")
        self.read(until, t)
        out = self.buf.decode("latin1").replace("\r", "")
        if os.environ.get("HOTPLUG_DEBUG"):
            print("  >", repr(line), "|", out.strip()[-160:])
        return out


def setup(c, ip):
    if not c.read((b"dialog? [yes",), 200):
        return False
    c.cmd("no", (b"Press RETURN", b"terminate autoinstall?"), 60)
    if b"terminate autoinstall?" in c.buf:
        c.cmd("yes", (b"Press RETURN",), 60)
    c.cmd("", (b">",), 10)
    c.cmd("enable")
    c.cmd("terminal length 0")
    for l in ("configure terminal", "line con 0", "exec-timeout 0 0",
              "interface serial0", "ip address %s 255.255.255.0" % ip, "no shutdown", "end"):
        c.cmd(l)
    return True


def main():
    emu, rom, cookie, ios = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="hotplug-")
    nv = bytes.fromhex("13152102") + bytes(32768 - 4)
    ua, ub, tport = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_DGRAM), \
        free_port(socket.SOCK_STREAM)
    for n in "AB":
        with open(os.path.join(tmp, "nv%s.bin" % n), "wb") as f:
            f.write(nv)
    shutil.copy(cookie, os.path.join(tmp, "cB.bin"))
    with open(os.path.join(tmp, "cB.bin"), "r+b") as f:
        f.seek(7)
        f.write(b"\x99")
    common = ["-q", "--board", "2501", "-r", rom, "-f", ios]
    pa = subprocess.Popen([emu] + common + ["-c", cookie, "-n", os.path.join(tmp, "nvA.bin"),
                          "--telnet", str(tport), "--telnet-wait",
                          "--serial0", "udp:%d:127.0.0.1:%d" % (ua, ub)],
                          stdin=subprocess.DEVNULL)
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(emu, [emu] + common + ["-c", os.path.join(tmp, "cB.bin"),
                                        "-n", os.path.join(tmp, "nvB.bin")])
    ok = False
    try:
        for _ in range(100):
            try:
                sa = socket.create_connection(("127.0.0.1", tport))
                break
            except OSError:
                time.sleep(0.1)
        a, b = Con(sa.fileno(), sa.fileno()), Con(fd, fd)
        if not (setup(a, "10.3.3.1") and setup(b, "10.3.3.2")):
            print("FAIL: setup")
            return 1
        time.sleep(15)
        before = [l.strip() for l in b.cmd("show interface serial0", (b"#",), 10).splitlines()
                  if "line protocol" in l]
        print("B before:", before[0] if before else "?")

        b.buf = b""
        b.send(b"\x1dd")                      # Ctrl-] d: debug monitor
        b.read((b"(c2500) ",), 10)
        b.buf = b""
        b.send(b"link serial0 udp:%d:127.0.0.1:%d\n" % (ub, ua))
        b.read((b"(c2500) ",), 10)
        print("monitor:", " | ".join(l.strip() for l in b.buf.decode("latin1").splitlines()
                                     if "Serial0" in l))
        b.send(b"c\n")
        time.sleep(30)                        # carrier change + HDLC keepalives
        after = [l.strip() for l in b.cmd("show interface serial0", (b"#",), 10).splitlines()
                 if "line protocol" in l]
        print("B after: ", after[0] if after else "?")
        r1 = [l.strip() for l in b.cmd("ping 10.3.3.1", (b"Success rate",), 40).splitlines()
              if "Success" in l]
        r2 = [l.strip() for l in a.cmd("ping 10.3.3.2", (b"Success rate",), 40).splitlines()
              if "Success" in l]
        print("B -> A:", r1[0] if r1 else "no result")
        print("A -> B:", r2[0] if r2 else "no result")
        good = lambda r: bool(r) and ("100 percent" in r[0] or "80 percent" in r[0])
        ok = bool(before) and "down" in before[0] and bool(after) and \
            "line protocol is up" in after[0] and good(r1) and good(r2)
    finally:
        pa.terminate()
        pa.wait(10)
        try:
            os.kill(pid, 15)
            os.waitpid(pid, 0)
        except OSError:
            pass
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
