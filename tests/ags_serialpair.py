#!/usr/bin/env python3
"""Real IOS HDLC interoperability: C2501 HD64570 <-> CSC2 CSC-MCI Serial0.

Usage: ags_serialpair.py EMULATOR C2500_ROM COOKIE C2500_IOS AGS_ROM AGS_IOS
Both peers must reach up/up with default keepalives and ping at 100 percent.
Only scratch NVRAM/cookie files are writable; no console transcripts are saved.
"""
import argparse
import os
import re
import selectors
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time


# IOS can emit asynchronous line-state messages after printing a prompt.
PROMPT = rb"(?:^|[\r\n])[A-Za-z0-9_-]+(?:\([A-Za-z0-9_-]+\))?[#>]"
PRIV_PROMPT = rb"(?:^|[\r\n])[A-Za-z0-9_-]+(?:\([A-Za-z0-9_-]+\))?#"
CLI_ERROR = re.compile(
    rb"(?:^|[\r\n])[ \t]*%[ \t]*(?:Invalid|Unrecognized|Unknown|Ambiguous|"
    rb"Incomplete|Bad|Error|Failed|Cannot|Unable)\b", re.I)
PING_RESULT = re.compile(rb"Success rate is (\d+) percent(?: \((\d+)/(\d+)\))?", re.I)
PING_PROMPT = rb"(?:Repeat count|Datagram size|Packet size|Timeout in seconds|Extended commands)[^\r\n]*:"


def port_pair(kind):
    with socket.socket(socket.AF_INET, kind) as first, \
            socket.socket(socket.AF_INET, kind) as second:
        first.bind(("127.0.0.1", 0))
        second.bind(("127.0.0.1", 0))
        return first.getsockname()[1], second.getsockname()[1]


def ags_nvram(host="AGSTEST", eth_ip="172.16.1.1"):
    # Version-1 nvtype layout with Multibus pointers. Address unused Serial1 too,
    # so GS 8.0(9) does not stop at its address-bootstrap prompt. The defaults
    # reproduce this exact image; ags_etherpair passes its own host and address.
    text = (
        "!\nhostname %s\n"
        "interface Ethernet 0\n ip address %s 255.255.255.0\n"
        "interface Serial 0\n ip address 10.2.2.2 255.255.255.0\n no shutdown\n"
        "interface Serial 1\n ip address 10.3.3.2 255.255.255.0\n shutdown\nend\n"
    ) % (host, eth_ip)
    text = text.encode("ascii")
    address = 0x020B0000 + 20
    data = bytearray(65536)
    struct.pack_into(">HHHHIII", data, 0, 0xABCD, 1, 0, 0x0800,
                     address, address + len(text), len(text))
    data[20:20 + len(text)] = text
    total = sum(struct.unpack(">32768H", data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    struct.pack_into(">H", data, 4, (~total) & 65535)
    return data


def serial_status(data):
    text = data.decode("ascii", "replace").replace("\r", "")
    state = re.search(
        r"^Serial[ \t]*0 is (up|down|administratively down), "
        r"line protocol is (up|down)\b", text, re.M | re.I)
    if state is None:
        raise RuntimeError("Serial0 state missing from IOS response")
    section = re.split(r"\n(?:Serial|Ethernet)[ \t]*\d+ is ",
                       text[state.start():], maxsplit=1, flags=re.I)[0]
    lines = ["Serial0 is %s, line protocol is %s" %
             (state[1].lower(), state[2].lower())]
    lines.extend(line.strip() for line in section.splitlines() if re.match(
        r"(?:Encapsulation\b|\d+ (?:packets input|packets output|input errors|"
        r"output errors)\b|Received \d+ broadcasts\b)", line.strip(), re.I))
    if not re.search(r"\bEncapsulation (?:is )?HDLC\b", section, re.I) or not re.search(
            r"\bkeepalive (?:is )?set \(10 sec\.?\)", section, re.I):
        raise RuntimeError("Serial0 is not using default HDLC keepalives")
    if re.search(r"\b[1-9]\d* (?:runts|giants|input errors|output errors)\b", section, re.I):
        raise RuntimeError("Serial0 reported packet errors")
    return state[1].lower() == state[2].lower() == "up", lines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for argument in ("EMULATOR", "C2500_ROM", "COOKIE", "C2500_IOS", "AGS_ROM", "AGS_IOS"):
        parser.add_argument(argument)
    args = parser.parse_args()
    names = ("C2501", "AGS")
    processes, consoles, diagnostics = {}, {}, {}
    problems = []
    complete = False
    stage = "scratch setup"

    def interrupted(_signum, _frame):
        raise KeyboardInterrupt

    old_sigterm = signal.signal(signal.SIGTERM, interrupted)
    try:
        with tempfile.TemporaryDirectory(prefix="ags-serialpair-") as scratch, \
                selectors.DefaultSelector() as selector:
            buffers = {name: b"" for name in names}
            observations = {name: set() for name in names}
            deadline = time.monotonic() + 600

            def check_processes():
                for name, process in processes.items():
                    status = process.poll()
                    if status is not None:
                        raise RuntimeError("%s emulator exited (status %d)" % (name, status))

            def pump(seconds):
                check_processes()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("overall test deadline exceeded")
                # This thread is the sole reader for both consoles, including
                # while the other router is booting or executing a command.
                for key, _ in selector.select(min(seconds, remaining, 0.25)):
                    try:
                        data = key.fileobj.recv(16384)
                    except BlockingIOError:
                        continue
                    if not data:
                        raise RuntimeError("%s console closed" % key.data)
                    buffers[key.data] = (buffers[key.data] + data)[-262144:]
                    for token, label in (
                        (b"System Bootstrap", "bootstrap-banner"),
                        (b"Version 10.3", "ios-10.3"),
                        (b"Version 8.0(9)", "gs-8.0.9"),
                        (b"Press RETURN", "press-return"),
                        (b"initial configuration dialog", "setup-dialog"),
                        (b"Reload requested", "reload-requested"),
                        (b"Booting", "booting"),
                        (b"Exception", "exception"),
                        (b"Traceback", "traceback"),
                        (b"%SYS-", "system-message"),
                        (b"%LINEPROTO-", "line-protocol-message"),
                    ):
                        if token in buffers[key.data]:
                            observations[key.data].add(label)

            def read_until(name, pattern, seconds=30, echo=b""):
                expression = re.compile(pattern, re.M | re.I)
                end = min(deadline, time.monotonic() + seconds)
                while True:
                    check_processes()
                    data = buffers[name]
                    if CLI_ERROR.search(data):
                        raise RuntimeError("%s IOS rejected a command" % name)
                    start = data.find(echo) if echo else 0
                    if start >= 0 and expression.search(data, start + len(echo)):
                        return data
                    remaining = end - time.monotonic()
                    if remaining <= 0:
                        prompt_tokens = re.findall(rb"[A-Za-z0-9_-]+(?:\([A-Za-z0-9_-]+\))?[#>]", data)
                        raise TimeoutError(
                            "%s console response timed out (states: %s; prompt tokens: %s; final byte: %s)" %
                            (name, ",".join(sorted(observations[name])),
                             ",".join(token.decode("ascii") for token in prompt_tokens[-3:]),
                             data[-1] if data else None))
                    pump(remaining)

            def command(name, line, pattern=PRIV_PROMPT, seconds=30):
                if time.monotonic() >= deadline:
                    raise TimeoutError("overall test deadline exceeded")
                buffers[name] = b""
                echo = line.encode("ascii")
                sock = consoles[name]
                try:
                    sock.settimeout(3)
                    sock.sendall(echo + b"\r")
                finally:
                    sock.setblocking(False)
                # Require the echo and the complete following prompt, not a
                # stale prompt or the beginning of a partially received reply.
                try:
                    return read_until(name, pattern, seconds, echo)
                except TimeoutError as exc:
                    data = buffers[name]
                    raise TimeoutError(
                        "%s after %s (%d bytes, command echoed: %s, prompt present: %s)" %
                        (exc, line or "RETURN", len(data), echo in data,
                         re.search(PROMPT, data, re.M | re.I) is not None)) from exc

            try:
                tcp = dict(zip(names, port_pair(socket.SOCK_STREAM)))
                udp = dict(zip(names, port_pair(socket.SOCK_DGRAM)))
                nvram = {name: os.path.join(scratch, name + ".nvram") for name in names}
                with open(nvram["C2501"], "wb") as output:
                    output.write(bytes.fromhex("13152102f0a5") + bytes(32768 - 6))
                with open(nvram["AGS"], "wb") as output:
                    output.write(ags_nvram())
                cookie = os.path.join(scratch, "cookie.bin")
                shutil.copyfile(args.COOKIE, cookie)
                # No --save-flash or --save-cookie: supplied images stay read-only.
                emulator = os.path.abspath(args.EMULATOR)
                commands = {
                    "C2501": [emulator, "-q", "--platform", "c2500", "--board", "2501",
                              "--rom", os.path.abspath(args.C2500_ROM), "--cookie", cookie,
                              "--flash", os.path.abspath(args.C2500_IOS), "--confreg", "0x2102",
                              "--serial0", "udp:%d:127.0.0.1:%d" % (udp["C2501"], udp["AGS"])],
                    "AGS": [emulator, "-q", "--platform", "csc2",
                            "--rom", os.path.abspath(args.AGS_ROM),
                            "--ags-image", os.path.abspath(args.AGS_IOS), "--confreg", "0x2101",
                            "--card", "nvram@0", "--card", "csc-e@0,eth=none",
                            "--card", "csc-mci@0,s0=udp:%d:127.0.0.1:%d"
                            % (udp["AGS"], udp["C2501"])],
                }
                for name in names:
                    stage = name + " launch"
                    diagnostics[name] = open(os.path.join(scratch, name + ".stderr"), "w+b")
                    processes[name] = subprocess.Popen(
                        commands[name] + ["--nvram", nvram[name], "--telnet", str(tcp[name]),
                                          "--telnet-wait"], stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL, stderr=diagnostics[name])

                stage = "loopback console startup"
                end = time.monotonic() + 10
                while len(consoles) != len(names):
                    check_processes()
                    for name in names:
                        if name in consoles:
                            continue
                        try:
                            sock = socket.create_connection(("127.0.0.1", tcp[name]), timeout=1)
                        except ConnectionRefusedError:
                            continue  # Listener readiness only, not a test retry.
                        consoles[name] = sock
                        sock.setblocking(False)
                        selector.register(sock, selectors.EVENT_READ, name)
                    if len(consoles) != len(names):
                        remaining = end - time.monotonic()
                        if remaining <= 0:
                            raise TimeoutError("telnet listener unavailable")
                        pump(min(0.05, remaining))

                stage = "C2501 boot/setup"
                response = read_until("C2501", rb"initial configuration dialog\?|Press RETURN", 200)
                # With a configured serial peer, autoinstall can reach the
                # console directly instead of offering the setup dialog.
                if not re.search(rb"Press RETURN", response, re.I):
                    response = command("C2501", "no", rb"autoinstall\?|Press RETURN", 60)
                    if re.search(rb"autoinstall\?", response, re.I):
                        command("C2501", "yes", rb"Press RETURN", 60)
                else:
                    print("C2501 boot: reached console without setup dialog", flush=True)
                command("C2501", "", PROMPT)
                command("C2501", "enable")
                stage = "C2501 Serial0 configuration"
                for line in ("terminal length 0", "configure terminal", "hostname C2501TEST",
                             "line con 0", "exec-timeout 0 0", "interface serial 0",
                             "ip address 10.2.2.1 255.255.255.0", "no shutdown", "end"):
                    command("C2501", line)

                stage = "AGS boot/setup"
                response = read_until("AGS", rb"Press RETURN|Enter Internet address", 200)
                if re.search(rb"Enter Internet address", response, re.I):
                    raise RuntimeError("unexpected address bootstrap prompt; clean NVRAM not accepted")
                command("AGS", "", PROMPT)
                command("AGS", "enable")
                command("AGS", "terminal length 0")

                stage = "Serial0 keepalive convergence"
                states = {}
                link_up = False
                end = min(deadline, time.monotonic() + 60)
                while time.monotonic() < end:
                    for name in names:
                        remaining = end - time.monotonic()
                        if remaining <= 0:
                            break
                        states[name] = serial_status(command(
                            name, "show interface serial 0", seconds=min(15, remaining)))
                    if len(states) == len(names) and all(state[0] for state in states.values()):
                        link_up = True
                        break
                    next_sample = min(end, time.monotonic() + 1)
                    while time.monotonic() < next_sample:
                        pump(next_sample - time.monotonic())
                for name in names:
                    if name in states:
                        print(name + " S0 before: " + " | ".join(states[name][1]), flush=True)
                if not link_up:
                    problems.append("Serial0 keepalives did not bring both peers up/up")

                # One real IOS ping per direction, even when a down line needs
                # diagnosis. Neither a failed ping nor a timeout is retried.
                unfinished = set()
                for name, address in (("C2501", "10.2.2.2"), ("AGS", "10.2.2.1")):
                    stage = name + " ping"
                    try:
                        chunks = []
                        line = "ping " + address
                        # GS 8.0(9) asks for ping parameters even with an inline
                        # destination. Keep the firmware defaults (5 probes,
                        # 100 bytes, 2 seconds); never retry a failed ping.
                        for _ in range(6):
                            response = command(name, line, PRIV_PROMPT + b"|" + PING_PROMPT, seconds=45)
                            chunks.append(response)
                            if re.search(PRIV_PROMPT, response, re.M | re.I):
                                response = b"".join(chunks)
                                break
                            line = ""
                        else:
                            raise RuntimeError(name + " ping parameter dialog did not complete")
                    except TimeoutError as exc:
                        response = buffers[name]
                        unfinished.add(name)
                        print(name + " ping wait: " + str(exc), flush=True)
                    matches = list(PING_RESULT.finditer(response))
                    success = False
                    result = "no IOS ping result"
                    if len(matches) == 1:
                        rate = int(matches[0][1])
                        if matches[0][2] is not None:
                            received, sent = int(matches[0][2]), int(matches[0][3])
                            complete_probes = True
                        else:
                            # GS 8.0(9) prints no (hits/probes) in its summary.
                            # Require the declared five probes and all five
                            # success markers, not merely a percentage string.
                            declared = re.search(rb"Sending (\d+),", response)
                            progress = b"".join(re.findall(
                                rb"(?:^|[\r\n])([!.?U&QM]+)(?=[\r\n]|\Z)", response))
                            sent = int(declared[1]) if declared else 0
                            received = progress.count(b"!")
                            complete_probes = len(progress) == sent
                        result = "Success rate is %d percent (%d/%d)" % (rate, received, sent)
                        success = rate == 100 and received == sent == 5 and complete_probes
                    if name in unfinished:
                        result += "; console response timed out"
                        progress = re.findall(rb"(?:^|[\r\n])([!.?U&QM]+)(?=[\r\n]|\Z)", response)
                        result += "; progress=" + b"".join(progress).decode("ascii")
                    print("%s -> %s: %s" % (name, address, result), flush=True)
                    if not success or name in unfinished:
                        problems.append(name + " ping did not complete at 100 percent")

                for name in names:
                    if name in unfinished:
                        continue  # Do not inject a command into an unfinished ping.
                    stage = name + " post-ping Serial0 status"
                    up, lines = serial_status(command(name, "show interface serial 0", seconds=15))
                    print(name + " S0 after: " + " | ".join(lines), flush=True)
                    if not up:
                        problems.append(name + " Serial0 was not up/up after ping")
                check_processes()
                complete = True
            finally:
                for sock in consoles.values():
                    try:
                        sock.close()
                    except OSError:
                        problems.append("console cleanup failed")
                stopping = set()
                for name, process in processes.items():
                    if process.poll() is None:
                        try:
                            process.terminate()
                            stopping.add(name)
                        except ProcessLookupError:
                            pass
                        except OSError:
                            problems.append(name + " emulator termination failed")
                    else:
                        problems.append("%s emulator exited (status %d)" % (name, process.returncode))
                for name, process in processes.items():
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        problems.append(name + " emulator required forced termination")
                        try:
                            process.kill()
                            process.wait(timeout=10)
                        except (OSError, subprocess.TimeoutExpired):
                            problems.append(name + " emulator could not be reaped")
                    except OSError:
                        problems.append(name + " emulator wait failed")
                    if name in stopping and process.returncode not in (0, -signal.SIGTERM):
                        problems.append("%s emulator exit status %s" % (name, process.returncode))
                for name, log in diagnostics.items():
                    diagnostic_error = False
                    try:
                        log.seek(0)
                        for line in log:
                            if b"ERROR:" in line or b"runtime error:" in line or line.startswith(b"[error]"):
                                diagnostic_error = True
                                print(name + " stderr: " + line.decode("ascii", "replace").strip(), flush=True)
                    except OSError:
                        problems.append(name + " diagnostics could not be read")
                    finally:
                        log.close()
                    if diagnostic_error:
                        problems.append(name + " emulator reported error diagnostics")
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
    print("PASS: mixed Serial0 HDLC up/up and 100 percent IOS ping both directions", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
