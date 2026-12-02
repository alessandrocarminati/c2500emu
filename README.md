# Cisco 2500 emulator

Emulates a Cisco 2500 series router (68EC030, 2681 DUART, X24C44 cookie,
NVRAM, flash) well enough to run the boot ROM and IOS from the console.

This is a C port of a Delphi emulator written around 2005. The original
sources, notes and debugging logs are in `legacy/`. The C version uses the
[Musashi](https://github.com/kstenerud/Musashi) 680x0 core.

## Build

    make            # builds ./c2500emu (C11, no dependencies)
    make test       # boot regression tests (QUICK=1 skips the IOS boot)

## Run

    ./c2500emu --rom IOS/BL.c2511.bin --cookie IOS/NVRAM.cookie.bin \
               --nvram nvram.bin --flash IOS/ios10.3.9.bin

The router console is on stdin/stdout. On a terminal, `Ctrl-]` then `q`
quits, `b` sends a BREAK, `r` dumps the CPU registers. Alternatively
`--telnet 2001` serves the console on `telnet 127.0.0.1 2001` (add
`--telnet-wait` to start only once a client connects); stop the emulator
with Ctrl-C. `--realtime` keeps emulated time in step with the wall clock;
otherwise the emulator runs as fast as it can (about 15x real time).

## Networking

    --eth0 tap:tap0                 Linux TAP device (create it once with
                                    `ip tuntap add dev tap0 mode tap user $USER`)
    --eth0 udp:5000:127.0.0.1:5001  one frame per UDP datagram; run a second
                                    emulator with udp:5001:127.0.0.1:5000 to
                                    put both routers on the same segment

Without `--eth0` the port has no cable. Give each instance its own cookie if
they share a segment: the MAC address comes from cookie bytes 2-7.
`tests/netpeer.py` is an end-to-end example (configures the router over a
telnet console and pings both ways through the UDP backend).

## Debugging

`Ctrl-] d` (or `--debug` at start-up, or hitting a breakpoint/watchpoint on a
terminal) enters a gdb-like monitor:

    (c2500) b 30f4f6c           breakpoint
    (c2500) w 7c58:24 w         stop on writes to a range (add "log" to only log)
    (c2500) c / s [N] / n       continue, step, step over BSR/JSR
    (c2500) r / set d0 1        registers
    (c2500) x a6+8 32 / dis     memory dump, disassembly (register expressions)
    (c2500) bt / hist           A6 frame backtrace, last executed instructions
    (c2500) info                device state (interrupts, timer, DUART, flash...)
    (c2500) save f / load f     whole-machine snapshot (also --load-state f)

`help` lists everything; an empty line repeats step/next/x/dis. Memory views
never touch device registers (they read as `ff`).

Non-interactive helpers: `--break ADDR` (stop and report), `--watch
ADDR[:LEN]` (log accesses with the PC), `--trace FILE`, and `--disasm` /
`--dump` (printed after the run stops, e.g. at a breakpoint). With `--debug`
and stdin not a terminal, monitor commands are read from stdin, which makes
debugging sessions scriptable. Run `./c2500emu --help`
for all options (cycle limits, `--until` for scripting, breakpoints,
instruction trace).

NVRAM changes are not written back unless `--save-nvram` is given.

## Status

- Boot ROM 4.14(9.1) passes its self-tests and boots its built-in RXBOOT.
- IOS 10.3(9) boots from flash to a working `cisco1>` prompt.
- IOS 11.0(9), 11.0(22a), 11.1(24), 11.2(16), 11.2(18), 11.3(1), 12.0(5) and
  12.1(18) all boot to "Press RETURN to get started!" with 8 MB RAM.
  11.0(22a) prints `%SYS-3-BADRESID` once, a startup race in that image
  (see docs/hardware.md).
- RAM: `-m 4`, `8` (default) or `16` MB; with 16 MB the board also has the
  separate 2 MB I/O memory (18 MB total, "16384K/2048K"). 12.x images do not
  boot in 4 MB.
- Ethernet0 is a working LANCE: IOS 10.3 to 12.1 answer pings and ARP
  through a TAP device or the UDP backend, and two emulators can be wired
  together. Ethernet1 answers but is only wired up with `--eth1`
  (unverified). Serial0/1 (HD64570) work with `--board 2501`
  (or 2514) and `--serial0 udp:LPORT:HOST:RPORT`: two emulators back to back
  bring up Cisco HDLC and ping (IOS 10.3 and 12.1 tested).
- Flash is four bit-reversed Intel 28F016SA chips; IOS identifies them and
  reports "8192K bytes of processor board System flash (Read ONLY)".

`docs/hardware.md` describes the hardware as modelled, and where each piece
of knowledge comes from.

## Layout

    src/            emulator sources
      cpu/musashi/  vendored Musashi core (local patches in PATCHES.md)
      dev/          board devices
      host/         host console
    docs/           hardware notes
    tests/          boot regression tests
    legacy/         original Delphi emulator and notes
    IOS/            ROM, cookie and IOS images
