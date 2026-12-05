#!/usr/bin/env python3
"""Frame Relay end-to-end: three emulated 2501s on udpswitch's Frame Relay.

Each router's Serial0 is a UDP backend pointed at its own Frame Relay port
of the switch; the PVCs form a triangle. The routers run three different
LMI types (cisco, ansi, q933a) and the switch ports are all "auto". The
script configures the routers over their telnet consoles and checks
"show frame-relay pvc" (all ACTIVE), the Inverse ARP maps, and pings across
every PVC. Then it pulls router C's cable from its debug monitor ("link
serial0 none"): A and B must see their PVC to C go INACTIVE.

Usage: framerelay.py EMULATOR UDPSWITCH ROM IOS
Exit status 0 when everything checks out.
"""
import os
import pty
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROUTERS = "ABC"
IP = {"A": "10.5.5.1", "B": "10.5.5.2", "C": "10.5.5.3"}
LMI = {"A": None, "B": "ansi", "C": "q933a"}     # A: IOS default (cisco)
# PVCs: (router, dlci) <-> (router, dlci); DLCI = 100 + 10*local + remote
PVCS = [("A", 112, "B", 121), ("A", 113, "C", 131), ("B", 123, "C", 132)]
FR_TIMEOUT = 15


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def main():
    emu, switch, rom, ios = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="framerelay-")
    nv = bytes.fromhex("13152102f0a5") + bytes(32768 - 6)
    swport = {n: free_port(socket.SOCK_DGRAM) for n in ROUTERS}
    rport = {n: free_port(socket.SOCK_DGRAM) for n in ROUTERS}
    conf = os.path.join(tmp, "fr.conf")
    with open(conf, "w") as f:
        for n in ROUTERS:
            f.write("port %s %d auto\n" % (n, swport[n]))
        for a, da, b, db in PVCS:
            f.write("pvc %s %d %s %d\n" % (a, da, b, db))
    sw = subprocess.Popen([switch, "--fr-config", conf, "--fr-timeout", str(FR_TIMEOUT), "-v"],
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT)
    tports = {n: free_port(socket.SOCK_STREAM) for n in ROUTERS}
    procs, pty_pid, pty_fd = [], None, None
    for i, n in enumerate(ROUTERS):
        nvram = os.path.join(tmp, "nv%s.bin" % n)
        with open(nvram, "wb") as f:
            f.write(nv)
        argv = [emu, "-q", "--board", "2501", "--mac", "0000.0c00.0%d00" % (i + 1),
                "-r", rom, "-n", nvram, "-f", ios,
                "--telnet", str(tports[n]), "--telnet-wait",
                "--serial0", "udp:%d:127.0.0.1:%d" % (rport[n], swport[n])]
        if n == "C":                      # on a terminal: its monitor pulls the cable
            pty_pid, pty_fd = pty.fork()
            if pty_pid == 0:
                os.execv(emu, argv)
        else:
            procs.append(subprocess.Popen(argv, stdin=subprocess.DEVNULL))
    term = [b""]

    def drain_pty():
        while True:
            try:
                d = os.read(pty_fd, 4096)
            except OSError:
                return
            if not d:
                return
            term[0] += d
    threading.Thread(target=drain_pty, daemon=True).start()

    cons = {}
    for n in ROUTERS:
        for _ in range(100):
            try:
                s = socket.create_connection(("127.0.0.1", tports[n]))
                break
            except OSError:
                time.sleep(0.1)
        s.settimeout(0.2)
        cons[n] = [s, b""]

    def read(n, until, t):
        end = time.time() + t
        while time.time() < end:
            try:
                cons[n][1] += cons[n][0].recv(4096)
            except socket.timeout:
                pass
            if any(u in cons[n][1] for u in until):
                return True
        return False

    def cmd(n, line, until=(b"#",), t=20):
        cons[n][1] = b""
        cons[n][0].sendall(line.encode() + b"\r")
        read(n, until, t)
        return cons[n][1].decode("latin1").replace("\r", "")

    def pvc_states(n):
        out = cmd(n, "show frame-relay pvc", (b"#",), 20)
        return dict((int(d), s) for d, s in
                    re.findall(r"DLCI = (\d+), DLCI USAGE = \w+, PVC STATUS = (\w+)", out))

    ok = False
    try:
        for n in ROUTERS:
            if not read(n, (b"dialog? [yes",), 200):
                print("FAIL: router %s did not reach the setup dialog" % n)
                return 1
        for n in ROUTERS:
            cmd(n, "no", (b"autoinstall? [yes", b"Press RETURN"), 60)
            if b"autoinstall?" in cons[n][1]:
                cmd(n, "yes", (b"Press RETURN",), 60)
            cmd(n, "", (b">",), 10)
            cmd(n, "enable")
            cmd(n, "terminal length 0")
            lines = ["configure terminal", "hostname R" + n, "line con 0", "exec-timeout 0 0",
                     "interface serial0", "ip address %s 255.255.255.0" % IP[n],
                     "encapsulation frame-relay"]
            if LMI[n]:
                lines.append("frame-relay lmi-type " + LMI[n])
            for l in lines + ["no shutdown", "end"]:
                out = cmd(n, l)
                if "Invalid input" in out or "% " in out:
                    print("R%s: %s -> %s" % (n, l, out.strip()))
        # LMI comes up within a poll or two; Inverse ARP follows the PVCs
        expect = {n: {} for n in ROUTERS}
        for a, da, b, db in PVCS:
            expect[a][da] = expect[b][db] = "ACTIVE"
        t0 = time.time()
        while time.time() < t0 + 90:
            states = {n: pvc_states(n) for n in ROUTERS}
            if states == expect:
                break
            time.sleep(5)
        print("PVCs up after %.0f s" % (time.time() - t0))
        for n in ROUTERS:
            print("R%s PVCs: %s" % (n, states[n]))
        pvcs_ok = states == expect
        for n in ROUTERS:
            lmi = cmd(n, "show frame-relay lmi", (b"#",), 20)
            m = re.search(r"Num Status msgs Rcvd (\d+)", lmi)
            t = re.search(r"Num Status Timeouts (\d+)", lmi)
            print("R%s LMI: status rcvd %s, timeouts %s, type %s" % (
                n, m.group(1) if m else "?", t.group(1) if t else "?",
                (re.search(r"LMI TYPE = (\S+)", lmi) or re.search(r"(CISCO|ANSI|CCITT)", lmi)
                 or [None, "?"])[1]))
        time.sleep(10)
        maps_ok = True
        for n in ROUTERS:
            out = cmd(n, "show frame-relay map", (b"#",), 20)
            got = set(re.findall(r"ip (10\.5\.5\.\d+) dlci (\d+)", out))
            want = set()
            for a, da, b, db in PVCS:
                if a == n:
                    want.add((IP[b], str(da)))
                if b == n:
                    want.add((IP[a], str(db)))
            print("R%s maps: %s" % (n, sorted(got)))
            maps_ok = maps_ok and want <= got
        results = []
        for n in ROUTERS:
            for m in ROUTERS:
                if m == n:
                    continue
                out = cmd(n, "ping " + IP[m], (b"Success rate",), 40)
                r = [l.strip() for l in out.splitlines() if "Success" in l]
                print("R%s -> R%s: %s" % (n, m, r[-1] if r else "no result"))
                results.append(bool(r) and ("100 percent" in r[-1] or "80 percent" in r[-1]))

        # pull C's cable: A and B must see their PVC to C go inactive
        term[0] = b""
        os.write(pty_fd, b"\x1dd")
        time.sleep(1)
        os.write(pty_fd, b"link serial0 none\n")
        time.sleep(1)
        os.write(pty_fd, b"c\n")
        time.sleep(1)
        print("monitor:", " | ".join(l.strip() for l in term[0].decode("latin1").splitlines()
                                     if "erial0" in l))
        want_after = {"A": {112: "ACTIVE", 113: "INACTIVE"},
                      "B": {121: "ACTIVE", 123: "INACTIVE"}}
        end = time.time() + FR_TIMEOUT + 60
        while time.time() < end:
            after = {n: pvc_states(n) for n in "AB"}
            if after == want_after:
                break
            time.sleep(5)
        print("after pulling C's cable: %s" % after)
        pull_ok = after == want_after
        ok = pvcs_ok and maps_ok and all(results) and pull_ok
        if not ok:
            print("pvcs %s maps %s pings %s pull %s" % (pvcs_ok, maps_ok, results, pull_ok))
    finally:
        for p in procs:
            p.terminate()
            p.wait(10)
        try:
            os.kill(pty_pid, 15)
            os.waitpid(pty_pid, 0)
        except OSError:
            pass
        sw.send_signal(10)                    # SIGUSR1: statistics
        time.sleep(0.3)
        sw.terminate()
        out = sw.communicate(timeout=5)[0].decode()
        print("\n".join(l for l in out.splitlines()
                        if l.startswith(("frame relay", "  ", "fr: port")) and "router at" not in l))
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
