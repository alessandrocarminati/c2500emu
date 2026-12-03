#!/usr/bin/env python3
"""udpswitch end-to-end: three emulated 2501s on one switched Ethernet.

Each router's Ethernet0 is a UDP backend pointed at one udpswitch segment;
the cookies are built from the command line with different MACs. The
script configures the routers over their telnet consoles and has every
router ping the other two, which exercises ARP broadcast flooding and
learned unicast forwarding. The switch also writes a pcap file, which must
contain ARP and ICMP frames from all three.

Usage: switch3.py EMULATOR UDPSWITCH ROM IOS
Exit status 0 when all six pings succeed.
"""
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROUTERS = "ABC"
IP = {"A": "10.4.4.1", "B": "10.4.4.2", "C": "10.4.4.3"}


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def pcap_frames(path):
    data = open(path, "rb").read()
    off, out = 24, []
    while off + 16 <= len(data):
        incl = struct.unpack("<IIII", data[off:off + 16])[2]
        out.append(data[off + 16:off + 16 + incl])
        off += 16 + incl
    return out


def main():
    emu, switch, rom, ios = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="switch3-")
    nv = bytes.fromhex("13152102f0a5") + bytes(32768 - 6)
    sport = free_port(socket.SOCK_DGRAM)
    pcap = os.path.join(tmp, "lan.pcap")
    sw = subprocess.Popen([switch, "--listen", str(sport), "--pcap", pcap, "-v"],
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT)
    tports = {n: free_port(socket.SOCK_STREAM) for n in ROUTERS}
    procs = []
    for i, n in enumerate(ROUTERS):
        nvram = os.path.join(tmp, "nv%s.bin" % n)
        with open(nvram, "wb") as f:
            f.write(nv)
        procs.append(subprocess.Popen(
            [emu, "-q", "--board", "2501", "--mac", "0000.0c00.0%d00" % (i + 1),
             "-r", rom, "-n", nvram, "-f", ios,
             "--telnet", str(tports[n]), "--telnet-wait",
             "--eth0", "udp:%d:127.0.0.1:%d" % (free_port(socket.SOCK_DGRAM), sport)],
            stdin=subprocess.DEVNULL))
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
            for l in ("configure terminal", "hostname R" + n, "line con 0", "exec-timeout 0 0",
                      "interface ethernet0", "ip address %s 255.255.255.0" % IP[n],
                      "no shutdown", "end"):
                cmd(n, l)
        time.sleep(10)
        results = []
        for n in ROUTERS:
            for m in ROUTERS:
                if m == n:
                    continue
                out = cmd(n, "ping " + IP[m], (b"Success rate",), 40)
                r = [l.strip() for l in out.splitlines() if "Success" in l]
                print("R%s -> R%s: %s" % (n, m, r[-1] if r else "no result"))
                results.append(bool(r) and ("100 percent" in r[-1] or "80 percent" in r[-1]))
        frames = pcap_frames(pcap)
        arp = {f[6:12] for f in frames if f[12:14] == b"\x08\x06"}
        icmp = sum(1 for f in frames if f[12:14] == b"\x08\x00" and len(f) > 23 and f[23] == 1)
        print("pcap: %d frames, ARP from %d stations, %d ICMP" % (len(frames), len(arp), icmp))
        ok = all(results) and len(arp) >= 3 and icmp >= 30
    finally:
        for p in procs:
            p.terminate()
            p.wait(10)
        sw.terminate()
        out = sw.communicate(timeout=5)[0].decode()
        print("\n".join(l for l in out.splitlines() if l.startswith(("segment", "  "))))
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
