#!/usr/bin/env python3
"""Configuration EEPROM persistence: IOS writes, the file keeps it.

Boot 1 starts from a new (erased) EEPROM file with --confreg 0x2102, skips
the setup dialog, sets a hostname, "config-register 0x2142" and "write
memory". Boot 2 uses the same file without --confreg: "show version" must
report 0x2142 (which makes IOS skip the saved configuration, so the setup
dialog appears again) and "show startup-config" the saved hostname.

Usage: nvrampersist.py EMULATOR ROM COOKIE IOS
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Router:
    def __init__(self, emu, args):
        port = free_port()
        self.p = subprocess.Popen([emu, "-q", "--telnet", str(port), "--telnet-wait"] + args,
                                  stdin=subprocess.DEVNULL)
        for _ in range(100):
            try:
                self.s = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(0.2)
        self.buf = b""

    def read(self, until, t):
        end = time.time() + t
        while time.time() < end:
            try:
                self.buf += self.s.recv(4096)
            except socket.timeout:
                pass
            if any(u in self.buf for u in until):
                return True
        return False

    def cmd(self, line, until=(b"#",), t=30):
        self.buf = b""
        self.s.sendall(line.encode() + b"\r")
        self.read(until, t)
        if os.environ.get("NVTEST_DEBUG"):
            print("  >", line, "|", self.buf.decode("latin1").replace("\r", "")[-200:])
        return self.buf.decode("latin1").replace("\r", "")

    def stop(self):
        self.p.terminate()
        self.p.wait(10)


def main():
    emu, rom, cookie, ios = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="nvpersist-")
    nv = os.path.join(tmp, "nvram.bin")       # does not exist yet
    base = ["-r", rom, "-c", cookie, "--board", "2501", "-f", ios, "-n", nv]
    ok = False
    try:
        r = Router(emu, base + ["--confreg", "0x2102"])
        if not r.read((b"dialog? [yes",), 200):
            print("FAIL: boot 1 did not reach the setup dialog")
            return 1
        r.cmd("no", (b"Press RETURN", b"terminate autoinstall?"), 60)
        if b"terminate autoinstall?" in r.buf:
            r.cmd("yes", (b"Press RETURN",), 60)
        r.cmd("", (b">",), 10)
        r.cmd("enable")
        for l in ("configure terminal", "hostname EEPROMTEST", "config-register 0x2142", "end"):
            r.cmd(l)
        out = r.cmd("write memory", (b"[OK]", b"rror"), 60)
        r.read((b"#",), 10)
        print("boot 1: write memory ->", "[OK]" if "[OK]" in out else out.strip()[-80:])
        r.stop()

        r = Router(emu, base)
        if not r.read((b"dialog? [yes", b"Press RETURN"), 200):
            print("FAIL: boot 2 did not come up")
            return 1
        if b"dialog? [yes" in r.buf:   # 0x2142: saved config ignored
            r.cmd("no", (b"Press RETURN", b"terminate autoinstall?"), 60)
            if b"terminate autoinstall?" in r.buf:
                r.cmd("yes", (b"Press RETURN",), 60)
        r.cmd("", (b">",), 10)
        r.cmd("enable")
        r.cmd("terminal length 0")
        ver = r.cmd("show version", (b"Configuration register is",), 20)
        r.read((b"#",), 5)
        cfg = r.cmd("show startup-config", (b"\nend",), 20)
        reg = [l.strip() for l in (ver + r.buf.decode("latin1")).splitlines()
               if "Configuration register" in l]
        host = [l.strip() for l in cfg.splitlines() if l.startswith("hostname")]
        print("boot 2:", reg[0] if reg else "no register line", "|",
              host[0] if host else "no hostname in startup-config")
        r.stop()
        ok = bool(reg) and "0x2142" in reg[0] and host == ["hostname EEPROMTEST"]
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
