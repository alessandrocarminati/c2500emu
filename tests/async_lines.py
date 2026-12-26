#!/usr/bin/env python3
"""The 2511's 16 async lines, end to end with a real boot ROM and IOS.

Boots --board 2511 with --lines, configures it over a telnet console and runs
the named checks, in this order:
  detect   "show version" counts 16 terminal lines
  exec     a TCP client on lines 1 and 16 gets an EXEC prompt and "show users"
           lists the line; long output arrives complete
  hangup   leaving the EXEC on a "modem inout" line disconnects the client
  reverse  "telnet 10.1.1.1 2003" on the console reaches a client on line 3,
           both ways, and disconnecting closes the client
  dial     line 4 is connected with --line to the telnet console of a second
           emulator in its boot monitor; "telnet 10.1.1.1 2004" reaches it

Usage: async_lines.py EMULATOR ROM IOS CHECK[,CHECK...] [emulator options...]
"""
import os
import random
import re
import socket
import subprocess
import sys
import tempfile
import time

CONFIG = [
    "interface ethernet0", "ip address 10.1.1.1 255.255.255.0", "no keepalive",
    "no shutdown", "exit", "no ip domain-lookup",
    "line vty 0 4", "no login", "exit",
    "line 1 16", "no login", "exec-timeout 0 0", "transport input all", "exit",
    "line 2", "modem inout", "exit",
    "line 3", "no exec", "modem inout", "exit",
    "line 4", "no exec", "end",
]


class Peer:
    def __init__(self, port, tries=1):
        self.buf = b""
        for i in range(tries):
            try:
                self.sock = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                if i == tries - 1:
                    raise
                time.sleep(0.1)
        self.sock.settimeout(0.2)
        self.closed = False

    def read(self, until, t):
        """Collect input until a text (or one of several) appears."""
        texts = until if isinstance(until, tuple) else (until,)
        end = time.time() + t
        while time.time() < end and not self.closed:
            if any(x in self.buf for x in texts):
                return True
            try:
                data = self.sock.recv(65536)
                self.closed = not data
                self.buf += data
            except socket.timeout:
                pass
            except OSError:
                self.closed = True
        return any(x in self.buf for x in texts)

    def cmd(self, line, until=b"#", t=30):
        self.buf = b""
        self.sock.sendall(line.encode() + b"\r")
        self.read(until, t)
        return self.buf.decode("latin1").replace("\r", "")

    def eof(self, t):
        self.read(b"\0never\0", t)
        return self.closed


def free_base():
    """A base with 16 free ports after it, below the ephemeral range."""
    for _ in range(200):
        base = random.randrange(12000, 32000, 20)
        try:
            for n in range(1, 17):
                with socket.socket() as s:
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    s.bind(("127.0.0.1", base + n))
            return base
        except OSError:
            pass
    raise RuntimeError("no free ports")


def detect(con, base):
    return "16 terminal line" in con.cmd("show version")


def exec_(con, base):
    for n in (1, 16):
        peer = Peer(base + n)
        for _ in range(5):                  # RETURN starts the EXEC
            peer.sock.sendall(b"\r")
            if peer.read(b">", 5):
                break
        else:
            return False
        if not re.search(r"\*\s*%d tty %d" % (n, n), peer.cmd("show users", b"Router>")):
            return False
        peer.cmd("terminal length 0", b">")
        text = peer.cmd("show line", b"Router>", 60)
        if len(re.findall(r"^[* ]\s+\d+ TTY", text, re.M)) != 16:
            return False
        peer.sock.close()
        con.cmd("clear line %d" % n, b"[confirm]")
        con.cmd("")
    return True


def hangup(con, base):
    peer = Peer(base + 2)
    for _ in range(5):
        peer.sock.sendall(b"\r")
        if peer.read(b">", 5):
            break
    else:
        return False
    peer.sock.sendall(b"exit\r")
    return peer.eof(30)


def reverse(con, base):
    peer = Peer(base + 3)
    out = con.cmd("telnet 10.1.1.1 2003", b"Open", 30)
    if "Open" not in out:
        return False
    for _ in range(5):                      # IOS drops keys typed while it opens
        con.sock.sendall(b"to-the-line\r")
        if peer.read(b"to-the-line", 3):
            break
    else:
        return False
    data = b"".join(b"<%05d>" % i for i in range(1000))
    peer.sock.sendall(data + b"END")
    if not con.read(b"END", 60) or data not in con.buf:
        return False
    con.sock.sendall(b"\x1ex")              # escape to the router's prompt
    con.read(b"#", 10)
    con.cmd("disconnect", b"[confirm]")
    con.cmd("")
    return peer.eof(15)


def dial(con, base):
    if "Open" not in con.cmd("telnet 10.1.1.1 2004", b"Open", 30):
        return False
    for _ in range(5):
        con.sock.sendall(b"\r")
        if con.read(b"\n>", 3):
            break
    else:
        return False
    out = con.cmd("?", b"\n>", 10)          # the boot monitor's help
    con.sock.sendall(b"\x1ex")
    con.read(b"#", 10)
    con.cmd("disconnect", b"[confirm]")
    con.cmd("")
    return "Load and execute system image" in out and "\xff" not in out


CHECKS = {"detect": detect, "exec": exec_, "hangup": hangup, "reverse": reverse, "dial": dial}


def main():
    emu, rom, ios, names = sys.argv[1:5]
    checks = names.split(",")
    base = free_base()
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        tcp = s.getsockname()[1]
    ok = True
    with tempfile.TemporaryDirectory(prefix="async-lines-") as tmp:
        nvram = os.path.join(tmp, "nv.bin")
        with open(nvram, "wb") as f:        # empty, configuration register 0x2102
            f.write(bytes.fromhex("13152102f0a5") + bytes(32768 - 6))
        argv = [emu, "-q", "--board", "2511", "-r", rom, "-n", nvram, "-f", ios,
                "-m", "16", "--telnet", str(tcp), "--telnet-wait"]
        if checks != ["detect"]:
            argv += ["--lines", "tcp:%d" % base]
        procs = []
        if "dial" in checks:
            with socket.socket() as s:
                s.bind(("127.0.0.1", 0))
                far = s.getsockname()[1]
            argv += ["--line", "4=127.0.0.1:%d" % far]
            procs.append(subprocess.Popen(
                [emu, "-q", "-r", rom, "--confreg", "0x2100", "--telnet", str(far)],
                stdin=subprocess.DEVNULL))
        procs.append(subprocess.Popen(argv + sys.argv[5:], stdin=subprocess.DEVNULL))
        try:
            con = Peer(tcp, 100)
            if not con.read(b"initial configuration dialog?", 200):
                print("FAIL: no setup dialog")
                return 1
            if "autoinstall?" in con.cmd("no", (b"Press RETURN", b"autoinstall?"), 60):
                con.cmd("yes", b"Press RETURN", 60)
            con.cmd("", b">")
            for line in ["enable", "terminal length 0"]:
                con.cmd(line)
            if checks != ["detect"]:
                for line in ["configure terminal"] + CONFIG:
                    con.cmd(line)
                con.read(b"Configured from console", 10)
            for name in checks:
                good = CHECKS[name](con, base)
                print("%s: %s" % (name, "ok" if good else "FAILED"))
                if not good:
                    print("console: %r" % con.buf[-2000:])
                ok = ok and good
        finally:
            for proc in procs:
                proc.terminate()
                proc.wait(10)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
