#!/usr/bin/env python3
"""The AGS AUX line (SCC channel B) carries bytes both ways.

GS 8.0(9) line 1 is the AUX port (SCC channel B, 0x02120120). The emulator
wires channel B to a raw TCP byte stream (`--aux tcp:PORT`). GS starts its
AUX receiver but takes input on AUX and starts no EXEC there -- so the test
drives the line with the "reverse connection": `telnet 172.16.1.1 2001` on
the console. GS 8.0(9) maps that port to line 1 and opens it (the reference
saw DTR set), which bridges the console telnet session onto channel B.

With the session open, bytes flow both ways between an AUX TCP client and
line 1, proving the wiring:
  FROMAUX  console -> GS telnet session -> channel B tx -> auxline -> client
  TOAUX    client -> --aux -> channel B rx -> GS telnet session -> console

Leaving the session with `disconnect` clears DTR on line 1, and the
emulator must hang up the AUX TCP client. The test escapes the telnet session
(CTRL-^ then 'x'), runs `disconnect`, confirms with RETURN, and requires the
client socket to see EOF.

Usage: ags_aux.py EMULATOR AGS_ROM AGS_IMG
Only a scratch NVRAM is writable; no console transcripts are saved.
"""
import argparse
import os
import re
import selectors
import signal
import socket
import subprocess
import sys
import tempfile
import time

# run.sh invokes this with python3 -I, which does not put the script's
# directory on sys.path; ags_nvram lives in the sibling serial-pair test.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ags_serialpair import ags_nvram  # noqa: E402

# GS 8.0(9) prints network-boot timeouts and banners on the console at any
# time, so markers carry a random suffix and a match is never a boot message.
PROMPT = re.compile(rb"[A-Za-z0-9_.-]+(?:\([A-Za-z0-9_.-]+\))?\s*[#>]\s*$")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def marker(prefix):
    return "%s-%04x" % (prefix, int.from_bytes(os.urandom(2), "big"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for argument in ("EMULATOR", "AGS_ROM", "AGS_IMG"):
        parser.add_argument(argument)
    args = parser.parse_args()
    emulator = os.path.abspath(args.EMULATOR)

    problems = []
    stage = "scratch setup"
    complete = False
    proc = None
    diag = None
    consoles = {}

    def interrupted(_signum, _frame):
        raise KeyboardInterrupt

    old_sigterm = signal.signal(signal.SIGTERM, interrupted)
    try:
        with tempfile.TemporaryDirectory(prefix="ags-aux-") as scratch, \
                selectors.DefaultSelector() as selector:
            nvram_path = os.path.join(scratch, "ags.nvram")
            with open(nvram_path, "wb") as output:
                output.write(ags_nvram())
            diag = open(os.path.join(scratch, "gs.stderr"), "w+b")
            aux_port, con_port = free_port(), free_port()

            stage = "AGS launch"
            # confreg 0x2104: network boot times out, then the PROM1 image
            # (ags-iz-l-80-9.bin) runs -- the same path ags-csce-boot uses.
            # csc-e is fitted (eth=none) only so Ethernet0 has its 172.16.1.1
            # address for the reverse connection; csc-mci supplies the Serial
            # interfaces the NVRAM addresses, so GS does not stall at
            # "Enter Internet address".
            cmd = [emulator, "-q", "--platform", "csc2",
                   "-r", os.path.abspath(args.AGS_ROM),
                   "--ags-image", os.path.abspath(args.AGS_IMG),
                   "--confreg", "0x2104",
                   "--card", "nvram@0", "--card", "csc-e@0,eth=none",
                   "--card", "csc-mci@0", "--nvram", nvram_path,
                   "--aux", "tcp:%d" % aux_port,
                   "--telnet", str(con_port), "--telnet-wait"]
            proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                    stdout=subprocess.DEVNULL, stderr=diag)

            buffers = {"con": bytearray(), "aux": bytearray()}
            aux_hung_up = [False]   # set when the DTR hang-up closes the client

            def check_processes():
                status = proc.poll()
                if status is not None:
                    raise RuntimeError("emulator exited (status %d)" % status)

            def pump(seconds):
                check_processes()
                end = time.monotonic() + seconds
                while True:
                    for key, _ in selector.select(max(0.0, min(0.25, end - time.monotonic()))):
                        try:
                            data = key.fileobj.recv(65536)
                        except BlockingIOError:
                            continue
                        if not data:
                            if key.data == "aux":
                                # The DTR hang-up closes the client:
                                # that is the signal, not an error.
                                aux_hung_up[0] = True
                                selector.unregister(key.fileobj)
                                continue
                            raise RuntimeError("%s console closed" % key.data)
                        buffers[key.data].extend(data)
                    if time.monotonic() >= end:
                        return

            def send(name, data):
                sock = consoles[name]
                sock.setblocking(True)
                sock.sendall(data)
                sock.setblocking(False)

            def wait_for(predicate, seconds):
                end = time.monotonic() + seconds
                while time.monotonic() < end:
                    if predicate():
                        return True
                    pump(0.2)
                return predicate()

            stage = "console connect"
            end = time.monotonic() + 30
            while "con" not in consoles:
                check_processes()
                try:
                    sock = socket.create_connection(("127.0.0.1", con_port), timeout=1)
                except OSError:
                    if time.monotonic() >= end:
                        raise RuntimeError("telnet listener unavailable")
                    time.sleep(0.1)
                    continue
                sock.setblocking(False)
                consoles["con"] = sock
                selector.register(sock, selectors.EVENT_READ, "con")

            stage = "AGS boot"
            boot_end = time.monotonic() + 300
            sent_return = False
            answered_setup = False
            while time.monotonic() < boot_end:
                pump(0.3)
                tail = bytes(buffers["con"][-3000:])
                if b"Press RETURN" in tail and not sent_return:
                    send("con", b"\r")
                    sent_return = True
                if b"initial configuration dialog" in tail and not answered_setup:
                    send("con", b"no\r")
                    answered_setup = True
                if PROMPT.search(bytes(buffers["con"][-160:])):
                    break
            else:
                raise TimeoutError("AGS did not reach a prompt")

            stage = "AGS enable"
            send("con", b"enable\r")
            pump(1.0)
            send("con", b"terminal length 0\r")
            pump(1.0)

            stage = "AUX client connect"
            aux = socket.create_connection(("127.0.0.1", aux_port), timeout=5)
            aux.setblocking(False)
            consoles["aux"] = aux
            selector.register(aux, selectors.EVENT_READ, "aux")

            stage = "reverse connection"
            # GS 8.0(9) opens line 1 (AUX) for this telnet; wait for "Open".
            send("con", b"telnet 172.16.1.1 2001\r")
            if not wait_for(lambda: b"Open" in bytes(buffers["con"][-500:]), 30):
                tail = bytes(buffers["con"][-600:]).decode("ascii", "replace")
                raise RuntimeError(
                    "reverse connection did not open (console tail: %r)" % tail)
            pump(1.0)

            stage = "FROMAUX (console -> AUX client)"
            m_from = marker("FROMAUX")
            send("con", (m_from + "\r\n").encode("ascii"))
            from_ok = wait_for(lambda: m_from.encode("ascii") in buffers["aux"], 20)

            stage = "TOAUX (AUX client -> console)"
            m_to = marker("TOAUX")
            send("aux", (m_to + "\r\n").encode("ascii"))
            to_ok = wait_for(lambda: m_to.encode("ascii") in buffers["con"], 20)

            # `disconnect` clears DTR on line 1 and must hang up the
            # AUX client. Leave the session: escape (CTRL-^ then 'x'),
            # `disconnect`, RETURN. The escape's second character must be
            # 'x'. `disconnect` then asks "[confirm]", answered with RETURN.
            stage = "DTR hang-up (disconnect)"
            send("con", b"\x1e")            # telnet escape, first character
            pump(0.5)
            send("con", b"x")               # ...second character: exit session
            pump(1.5)                       # let it suspend; the EXEC takes over
            mark = len(buffers["con"])
            send("con", b"disconnect\r")
            if not wait_for(lambda: b"[confirm]" in bytes(buffers["con"][mark:]), 15):
                problems.append("disconnect did not ask to confirm (tail: %r)"
                                % bytes(buffers["con"][-200:]).decode("ascii", "replace"))
            send("con", b"\r")              # RETURN confirms
            if not wait_for(lambda: aux_hung_up[0], 20):
                problems.append("AUX client was not hung up after disconnect")

            if not from_ok:
                problems.append("FROMAUX marker %s did not reach the AUX client" % m_from)
            if not to_ok:
                problems.append("TOAUX marker %s did not reach the console" % m_to)
            check_processes()
            complete = True

        # Cleanup runs with scratch still alive (diag is read below).
        for name, sock in consoles.items():
            try:
                sock.close()
            except OSError:
                problems.append("%s console cleanup failed" % name)
        if proc is not None:
            if proc.poll() is None:
                try:
                    proc.terminate()
                except OSError:
                    problems.append("emulator termination failed")
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                problems.append("emulator required forced termination")
                try:
                    proc.kill()
                    proc.wait(timeout=10)
                except (OSError, subprocess.TimeoutExpired):
                    problems.append("emulator could not be reaped")
            except OSError:
                problems.append("emulator wait failed")
        if diag is not None:
            diagnostic_error = False
            try:
                diag.seek(0)
                for line in diag:
                    if b"ERROR:" in line or b"runtime error:" in line or line.startswith(b"[error]"):
                        diagnostic_error = True
                        print("AGS stderr: " + line.decode("ascii", "replace").strip(), flush=True)
            except OSError:
                problems.append("diagnostics could not be read")
            finally:
                diag.close()
            if diagnostic_error:
                problems.append("emulator reported error diagnostics")
    except KeyboardInterrupt:
        problems.insert(0, stage + ": interrupted")
    except (TimeoutError, RuntimeError) as exc:
        problems.insert(0, stage + ": " + str(exc))
    except OSError as exc:
        problems.insert(0, stage + ": " + (exc.strerror or type(exc).__name__))
    finally:
        signal.signal(signal.SIGTERM, old_sigterm)

    if not complete or problems:
        print("FAIL: " + "; ".join(dict.fromkeys(problems)), flush=True)
        return 1
    print("PASS: AUX bytes flow both ways and the DTR hang-up closes the client", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())