#!/usr/bin/env python3
"""Ethernet VLANs and Frame Relay from one udpswitch, with three 2501s.

One config file gives the switch two Ethernet VLANs and two Frame Relay
ports (one PVC):

    A: Ethernet0 in VLAN 10 (10.10.0.1), Serial0 Frame Relay (10.20.0.1)
    B: Ethernet0 in VLAN 10 (10.10.0.2)
    C: Ethernet0 in VLAN 20 (10.10.0.3, same subnet!), Serial0 Frame Relay (10.20.0.3)

A must reach B over VLAN 10 and C over the PVC. C's Ethernet is up but in
VLAN 20, so pings from C to 10.10.0.1/.2 must fail: the VLANs are separate
broadcast domains even with addresses in one subnet.

Usage: vlanfr.py EMULATOR UDPSWITCH ROM IOS
Exit status 0 when all checks pass.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROUTERS = "ABC"
ETH = {"A": "10.10.0.1", "B": "10.10.0.2", "C": "10.10.0.3"}
SER = {"A": "10.20.0.1", "C": "10.20.0.3"}
VLAN = {"A": 10, "B": 10, "C": 20}


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def main():
    emu, switch, rom, ios = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="vlanfr-")
    nv = bytes.fromhex("13152102f0a5") + bytes(32768 - 6)
    vport = {10: free_port(socket.SOCK_DGRAM), 20: free_port(socket.SOCK_DGRAM)}
    frport = {n: free_port(socket.SOCK_DGRAM) for n in SER}
    conf = os.path.join(tmp, "switch.conf")
    with open(conf, "w") as f:
        f.write("vlan 10 %d office\nvlan 20 %d lab\n" % (vport[10], vport[20]))
        f.write("port A %d\nport C %d\npvc A 103 C 301\n" % (frport["A"], frport["C"]))
    sw = subprocess.Popen([switch, "--config", conf, "-v"], stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    tports = {n: free_port(socket.SOCK_STREAM) for n in ROUTERS}
    procs = []
    for i, n in enumerate(ROUTERS):
        nvram = os.path.join(tmp, "nv%s.bin" % n)
        with open(nvram, "wb") as f:
            f.write(nv)
        argv = [emu, "-q", "--board", "2501", "--mac", "0000.0c00.0%d00" % (i + 1),
                "-r", rom, "-n", nvram, "-f", ios, "--telnet", str(tports[n]), "--telnet-wait",
                "--eth0", "udp:%d:127.0.0.1:%d" % (free_port(socket.SOCK_DGRAM), vport[VLAN[n]])]
        if n in SER:
            argv += ["--serial0", "udp:%d:127.0.0.1:%d" % (free_port(socket.SOCK_DGRAM), frport[n])]
        procs.append(subprocess.Popen(argv, stdin=subprocess.DEVNULL))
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

    def ping(n, ip):
        out = cmd(n, "ping " + ip, (b"Success rate",), 40)
        read(n, (b"R%s#" % n.encode(),), 10)      # and the prompt after it
        out = cons[n][1].decode("latin1").replace("\r", "")
        r = [l.strip() for l in out.splitlines() if "Success" in l]
        print("R%s -> %s: %s" % (n, ip, r[-1] if r else "no result"))
        return r[-1] if r else ""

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
                     "interface ethernet0", "ip address %s 255.255.255.0" % ETH[n], "no shutdown"]
            if n in SER:
                lines += ["interface serial0", "ip address %s 255.255.255.0" % SER[n],
                          "encapsulation frame-relay", "no shutdown"]
            for l in lines + ["end"]:
                cmd(n, l)
        time.sleep(25)                      # LMI, Inverse ARP
        good = lambda r: "100 percent" in r or "80 percent" in r
        r_ab = ping("A", ETH["B"])
        r_ba = ping("B", ETH["A"])
        r_ac = ping("A", SER["C"])
        r_ca = ping("C", SER["A"])
        c_eth = [l.strip() for l in cmd("C", "show interface ethernet0",
                                        (b"line protocol",)).splitlines()
                 if "line protocol" in l]
        print("RC:", c_eth[0] if c_eth else "?")
        r_c1 = ping("C", ETH["A"])
        r_c2 = ping("C", ETH["B"])
        same_vlan = good(r_ab) and good(r_ba)
        frame_relay = good(r_ac) and good(r_ca)
        isolated = bool(c_eth) and "line protocol is up" in c_eth[0] and \
            "0 percent" in r_c1 and "0 percent" in r_c2
        print("VLAN 10 %s, Frame Relay %s, VLAN 20 isolated %s" % (same_vlan, frame_relay,
                                                                  isolated))
        ok = same_vlan and frame_relay and isolated
    finally:
        for p in procs:
            p.terminate()
            p.wait(10)
        sw.send_signal(10)
        time.sleep(0.3)
        sw.terminate()
        out = sw.communicate(timeout=5)[0].decode()
        print("\n".join(l for l in out.splitlines()
                        if l.startswith(("vlan", "frame relay", "  ")) and "mac " not in l))
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
