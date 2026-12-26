#!/usr/bin/env python3
"""--uptime: a 2500 starts as if IOS had been up that long.

Boots IOS 9.14(5) with --uptime SECONDS --uptime-words CLOCK,WRAPS and reads
"show version": the injected uptime must appear. Two cases inject a real
uptime (hours, years); two check the option validation (no-words, load-state),
which must refuse to start.

IOS 9.14(5) keeps its 32-bit millisecond clock at RAM 0x610 and counts its
wraps at 0x388 -- the addresses --uptime-words takes.

Usage: uptime.py EMULATOR ROM IOS
Prints PASS uptime:NAME / FAIL uptime:NAME per case; exit 1 on any FAIL.
"""
import os
import subprocess
import sys

# The Router class lives in the sibling test; put our own folder first so the
# import works no matter where the script is run from.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nvrampersist import Router

WORDS = "610,388"          # IOS 9.14(5) millisecond clock, wrap count (hex)

# Each case: (name, extra emulator args, "show version" line to expect (boot
# case) or None, stderr substring for an option-validation case or None).
CASES = [
    ("hours", ["--uptime", "46800", "--uptime-words", WORDS],
     "uptime is 13 hours", None),
    ("years", ["--uptime", "946083600", "--uptime-words", WORDS],
     "uptime is 1564 weeks, 2 days", None),
    ("no-words", ["--uptime", "5"], None, "needs --uptime-words"),
    ("load-state", ["--uptime", "5", "--uptime-words", WORDS,
                    "--load-state", "x"],
     None, "cannot be used with --load-state"),
]


def check_reject(emu, rom, name, args, err):
    """Option-validation case: the emulator must refuse to start (exit 1)."""
    p = subprocess.run([emu, "-q"] + args + ["-r", rom],
                       capture_output=True, timeout=60)
    ok = p.returncode == 1 and err.encode() in p.stderr
    print(("PASS" if ok else "FAIL") + " uptime:" + name)
    if not ok:
        print("    rc=%d; stderr tail %r" % (p.returncode, p.stderr[-160:]))
    return ok


def check_uptime(emu, rom, ios, name, args, expect):
    """Boot case: run IOS past the setup dialog and read "show version"."""
    try:
        r = Router(emu, ["-r", rom, "-f", ios, "--board", "2501",
                         "--confreg", "0x2102"] + args)
    except (OSError, AttributeError) as e:
        # The emulator refused to start (bad options): Router never connected.
        print("FAIL uptime:%s (emulator did not start: %r)" % (name, e))
        return False
    try:
        if not r.read((b"dialog? [yes",), 240):
            print("FAIL uptime:%s (never reached the setup dialog)" % name)
            return False
        r.cmd("no", (b"Press RETURN", b"terminate autoinstall?"), 90)
        if b"terminate autoinstall?" in r.buf:
            r.cmd("yes", (b"Press RETURN",), 90)
        r.cmd("", (b">",), 60)             # RETURN -> Router> prompt
        r.cmd("terminal length 0")
        ver = r.cmd("show version", (b"Configuration register is",), 60)
        ok = expect in ver
        print(("PASS" if ok else "FAIL") + " uptime:" + name)
        if not ok:
            up = [l.strip() for l in ver.splitlines() if "ptime" in l]
            print("    expected %r; uptime lines: %r" % (expect, up[:3]))
        return ok
    finally:
        r.stop()


def main():
    emu, rom, ios = sys.argv[1:4]
    fails = 0
    for name, args, expect, err in CASES:
        if err is not None:
            ok = check_reject(emu, rom, name, args, err)
        else:
            ok = check_uptime(emu, rom, ios, name, args, expect)
        if not ok:
            fails += 1
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())