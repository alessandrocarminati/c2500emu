# Cisco 2500 emulator

Emulates a Cisco 2500 series router (68EC030, 2681 DUART, X24C44 cookie,
NVRAM, flash) well enough to run the boot ROM and IOS from the console.

This is a C port of a Delphi emulator written around 2005. The original
sources, notes and debugging logs are in `legacy/`. The C version uses the
[Musashi](https://github.com/kstenerud/Musashi) 680x0 core.

## Build

    make            # builds ./c2500emu (C11, no dependencies)
    make test       # boot regression tests (QUICK=1 skips the IOS boot)

## Images

The boot ROM and IOS images are Cisco's and are not distributed here: put
your own copies in `IOS/` (names in [IOS/README.md](IOS/README.md)). Tests
whose images are missing are skipped.

Contributors: run `scripts/install-hooks.sh` once per clone. Its pre-push
hook refuses to publish Cisco images (`make check-ios` runs the same scan).

## Run

    cp nvram.bin my-nvram.bin        # the router writes to its NVRAM file
    ./c2500emu --rom IOS/BL.c2511.bin --cookie IOS/NVRAM.cookie.bin \
               --board 2501 --nvram my-nvram.bin --flash IOS/ios10.3.9.bin

For an AGS/CSC, the Multibus layout has an SCC console, and the cards are
declared explicitly (only the declared ones are fitted): the 64 KB NVRAM card
is fitted by `--nvram FILE` (or `--card nvram@0`; `--card nvram` alone fits it
with no file); a CSC-E Ethernet card (`csc-e@0`..`csc-e@4`) is fitted
by `--card`, whose `eth=` key carries one Ethernet frame per `udp:`
datagram (as `--eth0` on the 2500) or `eth=none`. A
CSC-MCI controller (`csc-mci@0`..`csc-mci@7`) is fitted by `--card csc-mci@0`:
2 serial ports, `s0` and `s1` (one HDLC frame per `udp:` datagram), plus 2
Ethernet ports, `e0` and `e1`, when `--card` names one of them. `mac=` sets the
address of `e0`, and `e1` gets the next one. GS 8.0(9) drives both the CSC-E and
the CSC-MCI; IOS 11.2 has no CSC-E driver, so give it a CSC-MCI, for example
`--platform csc3 --card csc-mci@0,e0=udp:7000:127.0.0.1:7001`. The CSC1 board variant
(`--platform csc1`, a 68000) is not supported yet: its 24 address bits cannot
reach the AGS ROM and I/O addresses.
`ags-nvram.bin` holds a configuration with Ethernet0 at `172.16.1.1/24`; use
`--confreg 0x2104` to try network boot and fall back to the PROM1 system image:

    cp ags-nvram.bin my-ags-nvram.bin
    ./c2500emu --platform csc2 --rom software/ags/bl/bl.4.1-4.bin \
               --ags-image software/ags/os/ags-iz-l-80-9.bin \
               --card csc-e@0,eth=none \
               --nvram my-ags-nvram.bin --confreg 0x2104

The AGS AUX line is exposed with `--aux tcp:PORT`: a raw TCP byte stream on
`127.0.0.1:PORT` (`PORT` 0 lets the kernel choose), one client at a time, no
telnet negotiation. AGS-only.

The Cisco 4000 (`--platform c4000`) has no PROM1 socket; `--c4000-image FILE`
serves an IOS image to the monitor as a fabricated EPROM block at 0x01020000,
which the monitor finds, copies to RAM and starts:

    ./c2500emu --platform c4000 --rom software/4000/rom.bin \
               --c4000-image software/4000/c4000-i-mz.112-9.2 --confreg 0x0101

Main memory is selected with `-m MB` and is platform-specific: the 2500 takes
4, 8 or 16 (default 8); the Cisco 4000 takes 8, 16 (the default) or 32, where
32 fits the rev-2 expansion bank -- a further 16 MB at 0x05000000 -- which
large images such as 12.1 need in order to boot; the AGS RAM is fixed at
8 MB and rejects `-m`.

The Cisco 4000 also fits the 2500's system flash at 0x03000000, so IOS
identifies the chips instead of logging "chip id 0x0 unknown":
`--flash-size MB` picks the size (default 4 MB on the 4000, 8 on the 2500)
and `--flash FILE` / `--save-flash` load and save its contents.

The Cisco 4000's Ethernet is a NIM card, fitted with `--nim eim@N,eth=SPEC`
(N = slot 0-2). `SPEC` is the same backend as `--eth0` (`none`, `tap:NAME` or
`udp:LPORT:HOST:RPORT`); `eth` is optional and a card fitted without it has no
cable. IOS then lists an Ethernet interface:

    ./c2500emu --platform c4000 --rom software/4000/rom.bin \
               --c4000-image software/4000/c4000-i-mz.112-9.2 \
               --nim eim@0,eth=udp:5001:127.0.0.1:4000 --confreg 0x0141

Only the single-port Ethernet card (EIM) is modelled; empty slots bus-error, as
on the real backplane. The EIM's Ethernet address comes from the board cookie
and defaults to `00:00:0c:00:00:01`; give two 4000s on one link different
`--mac ADDR` values so they do not collide.

The 4000's environmental controls are exposed two ways: the monitor command
`env temp [normal|hot]` sets the overtemperature status bit, and
`--env-tcp tcp:PORT` serves a line protocol on 127.0.0.1:PORT (`temp` reads
it, `temp normal` / `temp hot` set it) for changing the temperature while
the router runs. The 2500 and the AGS have no such controls.

The router console is on stdin/stdout. On a terminal, `Ctrl-]` then `q`
quits, `b` sends a BREAK, `r` dumps the CPU registers. Alternatively
`--telnet 2001` serves the console on `telnet 127.0.0.1 2001` (add
`--telnet-wait` to start only once a client connects); stop the emulator
with Ctrl-C. `--realtime` keeps emulated time in step with the wall clock;
otherwise the emulator runs as fast as it can (about 15x real time) and
uses a whole host core.

With `--realtime` the emulator also skips the time IOS spends idle. IOS
has no halt instruction: an idle router loops in its scheduler. A few
seconds after boot the emulator finds that loop by itself, logs "IOS idle
loop found at ...", and then lets emulated time jump to the next timer
interrupt whenever the loop has nothing to do. IOS's clock is unaffected,
and an idle router drops from about 12% of a host core to about 2%.
`--idle off` disables this; `--idle on` also enables it without
`--realtime`. Then idle routers race ahead of busy ones, which breaks
keepalives between linked emulators.

The search knows the boot has two phases: the boot ROM (System Bootstrap
and RXBOOT, a small IOS with its own idle loop) first, then the system
image it starts. When the configuration register boots an image (boot
field 2-F), the search waits until the image runs and ignores ROM
addresses; with boot field 0 or 1 the ROM is the final system and its
loop is used.

The loop's address (the "idle PC") is a plain number per IOS image, and
the log line that reports it gives the `--idle-pc` option to reuse it. Once
known, `--idle-pc 0x0328088a` uses it directly, with no search (it is still
checked before use). In the monitor (`Ctrl-] d`):

    (c2500) idle                 state, PC in use or last found, % skipped
    (c2500) idle find            survey on continue; logs "survey: idle PC is 0x..."
    (c2500) idle pc 0328088a     use this PC
    (c2500) idle on / idle off   skip idle time or not

`idle find` also works with skipping off: run it while the router sits at
a prompt, and note the PC for later runs of that image.

`--uptime SECONDS --uptime-words CLOCK,WRAPS` makes the router start as if
IOS had been up that long: `show version` reports that uptime. The jump is
applied once, as soon as IOS runs from flash. The two words are the RAM
addresses where the image keeps its 32-bit millisecond clock and its
clock-wrap count, and they are image specific (IOS 9.14(5):
`--uptime-words 610,388`). The jump is kept below the range scheduled
timers tolerate, so for very long uptimes the shown uptime can be up to
about 25 days short. It cannot be combined with `--load-state`: a
snapshot keeps its own uptime.

## Networking

    --eth0 tap:tap0                 Linux TAP device (create it once with
                                    `ip tuntap add dev tap0 mode tap user $USER`)
    --eth0 udp:5000:127.0.0.1:5001  one frame per UDP datagram; run a second
                                    emulator with udp:5001:127.0.0.1:5000 to
                                    put both routers on the same segment
    --token0 udp:6000:127.0.0.1:6001  Token Ring (TMS380) on the 2502/2504/
                                    2513/2515 boards: one frame per UDP
                                    datagram, as Ethernet; point two
                                    emulators at each other to join their
                                    rings (`--token1` is the second ring of
                                    a 2515)
    --bri0 udp:7000:127.0.0.1:7001  ISDN BRI (MC68302) on the 2503/2504:
                                    one HDLC frame per UDP datagram after a
                                    channel byte (1=B1, 2=B2, 3=D); leased
                                    lines only -- configure with
                                    "interface bri0 / no shutdown" and
                                    "isdn leased-line BRI0". Dialled calls
                                    are not supported yet
    --lines tcp:2000           the 2511's sixteen async lines (--board 2511):
                                    raw TCP byte streams on 127.0.0.1, port
                                    BASE+N for line N (1-16) -- the numbers
                                    IOS uses for reverse telnet. One client
                                    per line, no telnet negotiation; the
                                    client raises DSR and CTS, and the router
                                    drops it when it drops DTR (modem inout
                                    lines)
    --line 4=127.0.0.1:3004    the 2511's line 4 connected to HOST:PORT (for
                                    example the --telnet console of another
                                    emulator); it retries every 2 s and drops
                                    telnet negotiation. Repeatable, up to 16,
                                    with or without --lines. The line needs
                                    "transport input all" and "no exec"

Without `--eth0` the port has no cable. Cables can also be plugged,
swapped or pulled while the router runs: `Ctrl-] d`, then for example
`link eth0 udp:5000:127.0.0.1:5001`, `link serial1 none`, and `c` to
continue. IOS sees it like a real cable change (a serial port raises its
modem-change interrupt). Give each instance its own `--mac` if
they share a segment: the MAC address comes from cookie bytes 2-7.
`tests/netpeer.py` is an end-to-end example (configures the router over a
telnet console and pings both ways through the UDP backend).

## Switched Ethernet: udpswitch

A `udp:` link joins exactly two endpoints. For a LAN of three or more
routers, `make` also builds `udpswitch`, an Ethernet learning switch whose
ports are UDP endpoints. Point every router's Ethernet at it:

    ./udpswitch --listen 4000
    ./c2500emu ... --nvram a.bin --mac 0000.0c00.0100 --eth0 udp:5001:127.0.0.1:4000
    ./c2500emu ... --nvram b.bin --mac 0000.0c00.0200 --eth0 udp:5002:127.0.0.1:4000
    ./c2500emu ... --nvram c.bin --mac 0000.0c00.0300 --eth0 udp:5003:127.0.0.1:4000

Give each router its own `--mac` (IOS uses MAC+1 for Ethernet1, so keep
them at least 2 apart) and its own NVRAM file. Ports are learned from the
first frame a router sends; `--port NAME=HOST:PORT` declares one up front.
Each `--listen [NAME=][HOST:]PORT` is a separate LAN, so one switch can
serve several segments (e.g. a 2514's Ethernet0 and Ethernet1 on different
ones). `--pcap lan.pcap` captures every frame for Wireshark or tcpdump,
`--hub` floods everything, and `kill -USR1` (or Enter on its terminal)
prints ports, counters and the MAC table. `udpswitch --help` lists the
rest. HDLC and PPP serial links stay point to point on a direct `udp:`
pair; Frame Relay goes through the switch, see below.

### VLANs, and everything in one config file

A VLAN is an Ethernet service on a UDP port of its own: routers whose
Ethernet points at that port share one broadcast domain, and nothing else
does. VLANs, Frame Relay and `--listen` segments run side by side in one
`udpswitch`, each on its own UDP port, configured in one file
(`--config`, re-read on `kill -HUP`):

    # vlan ID LISTEN [NAME]
    vlan 10 127.0.0.1:4010 office
    vlan 20 127.0.0.1:4020 lab
    # vlan-port ID NAME ROUTER-ADDRESS  (optional: gets floods before it sends)
    vlan-port 20 server 127.0.0.1:5020

    # Frame Relay
    port R1 127.0.0.1:7001
    port R3 127.0.0.1:7003
    pvc R1 103  R3 301

    ./udpswitch --config switch.conf -v
    ./c2500emu ... --eth0 udp:5001:127.0.0.1:4010 --serial0 udp:6001:127.0.0.1:7001   # R1
    ./c2500emu ... --eth0 udp:5002:127.0.0.1:4010                                     # R2
    ./c2500emu ... --eth0 udp:5003:127.0.0.1:4020 --serial0 udp:6003:127.0.0.1:7003   # R3

R1 and R2 share VLAN 10; R3 is alone in VLAN 20 and reaches R1 over the
PVC. A router changes VLAN by pointing its Ethernet at another VLAN's
port (also at run time: `link eth0 udp:...` in its monitor). VLAN IDs
(1-4094) and names show up in the statistics; frames carry no 802.1Q tag,
since every port is an access port. A reload can add, remove or re-address
VLANs and Frame Relay ports; a UDP port can even change service (a removed
VLAN's port becoming a Frame Relay port). Every listen address must be
unique across VLANs, Frame Relay ports and `--listen`.

## Frame Relay: udpswitch as the Frame Relay network

With `--config FILE` (alias `--fr-config`), `udpswitch` is also a Frame
Relay switch (the DCE, i.e. the carrier's network) for serial ports
running `encapsulation frame-relay`. It answers LMI (Cisco, ANSI Annex D, Q.933 Annex A, or
whichever the router speaks) and forwards frames over PVCs between (port,
DLCI) pairs, rewriting the DLCI. Each router serial port gets its own
switch port, i.e. its own UDP port, because DLCIs are local to an interface.

A triangle of three routers, `fr.conf`:

    # port NAME  LISTEN [ROUTER-ADDRESS] [LMI: auto|cisco|ansi|q933|none]
    port R1 127.0.0.1:7001
    port R2 127.0.0.1:7002
    port R3 127.0.0.1:7003  ansi

    # pvc NAME DLCI  NAME DLCI      (DLCI 16-1007, local to each port)
    pvc R1 102  R2 201
    pvc R1 103  R3 301
    pvc R2 203  R3 302

Start the switch, then point each router's serial port at its switch port:

    ./udpswitch --config fr.conf -v
    ./c2500emu ... --nvram r1.bin --mac 0000.0c00.0100 --serial0 udp:6001:127.0.0.1:7001
    ./c2500emu ... --nvram r2.bin --mac 0000.0c00.0200 --serial0 udp:6002:127.0.0.1:7002
    ./c2500emu ... --nvram r3.bin --mac 0000.0c00.0300 --serial0 udp:6003:127.0.0.1:7003

On each router (R1 shown), a multipoint interface with Inverse ARP is
all it takes:

    interface Serial0
     ip address 10.5.5.1 255.255.255.0
     encapsulation frame-relay
     no shutdown

The LMI type follows IOS's autosense; set it explicitly with `frame-relay
lmi-type cisco|ansi|q933a` to match a port that is not `auto`. Then
`show frame-relay lmi`, `show frame-relay pvc` (ACTIVE) and `show
frame-relay map` (dynamic entries from Inverse ARP) work as on a real
network. Point-to-point subinterfaces need nothing special from the switch
either (not covered by the tests yet):

    interface Serial0.102 point-to-point
     ip address 10.6.12.1 255.255.255.252
     frame-relay interface-dlci 102

Notes:

- The router address is learned from the first datagram; give it in the
  `port` line (`port R1 7001 127.0.0.1:6001`) to fix it, or use `-` as a
  placeholder before an LMI type.
- A PVC is ACTIVE while the routers at both ends are polling LMI. A router
  that stops (powered off, or `link serial0 none` in its monitor) makes its
  PVCs INACTIVE at the far ends after `--fr-timeout` seconds (default 30)
  plus one LMI poll. New PVCs are reported with the NEW bit.
- `lmi none` is for routers with `no keepalive`: no LMI, the PVC counts as
  up once the router is known (by its first frame, or the address given).
- `kill -HUP` re-reads the file: PVCs can be added or removed while the
  routers run. A bad file is reported and the running configuration kept.
- `kill -USR1` (or Enter) also lists Frame Relay ports (LMI type, polls,
  frames, drops) and PVCs (state, frames each way). `--fr-pcap fr.pcap`
  captures frames for Wireshark (link type Frame Relay).
- Ethernet `--listen` segments and Frame Relay can run in the same process.
- Payload is not parsed: Cisco and IETF encapsulations both pass, but both
  ends of a PVC must use the same one, as on a real network.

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
    (c2500) link                list the ports and their cables
    (c2500) link eth0 tap:tap0  plug, swap or unplug (none) a cable, then "c"

`help` lists everything; an empty line repeats step/next/x/dis. On an AGS the
ports are `MODEL@SLOT/NAME`: `link csc-e@0/eth udp:5000:127.0.0.1:5001` plugs
a cable (card ports take `none` or `udp:`, not `tap:`). Memory views never
touch device registers (they read as `ff`).

Non-interactive helpers: `--break ADDR` (stop and report), `--watch
ADDR[:LEN]` (log accesses with the PC), `--trace FILE`, and `--disasm` /
`--dump` (printed after the run stops, e.g. at a breakpoint). With `--debug`
and stdin not a terminal, monitor commands are read from stdin, which makes
debugging sessions scriptable. Run `./c2500emu --help`
for all options (cycle limits, `--until` for scripting, breakpoints,
instruction trace).

## Configuration NVRAM

The 32 KB configuration NVRAM of the 2500 is a Xicor X28C256 EEPROM, not
battery-backed RAM. The emulator models the chip, and the `--nvram` file is
its contents:

- byte and page writes (up to 64 bytes in one page), each followed by a
  5 ms internal write cycle, with DATA polling as IOS and the boot ROM
  expect it;
- every completed write cycle goes straight to the file, so `write
  memory`, `config-register` and `--confreg` survive a restart, or the
  emulator being killed;
- a missing file is created, erased (all `0xFF`): a router with an empty
  NVRAM;
- `--nvram-readonly` keeps writes in memory only. Without `--nvram` the
  chip has no file at all. `--save-nvram` is obsolete and ignored.

The monitor's `info` shows the register, whether a configuration is saved,
and any write cycle in progress.

## Board identity (cookie) and configuration register

The X24C44 cookie holds the board's identity:
interface set (byte 0), vendor (1), Ethernet0 MAC (2-7),
processor (8) and BCD serial number (16-19). Command-line options set these
fields:

    --board MODEL           2500 board model (interface set + processor):
                            2501 1E2T, 2502 1R2T, 2503 1E2T1B, 2504 1R2T1B,
                            2511 1E2T + 16 async lines, 2513 1R2T1E,
                            2514 2E2T, 2515 2R2T
    --c3000                 the board is a Cisco 3000 (processor byte 5);
                            combine with --board 2501 to 2504
    --mac 0000.0c38.897e    Ethernet0 MAC; IOS gives Ethernet1 the next one
    --serial-number N       up to 8 digits
    --save-cookie FILE      write the resulting 32-byte image

With `--cookie FILE` the options override the file's fields; the file itself
is not changed. Without `--cookie` the emulator starts from a blank cookie
and fills it from the options. Missing fields default to a 2501 with MAC
`0000.0c00.0001`, so give each instance its own `--mac` when they share a
segment. The emulator logs the decoded cookie at start-up. It warns when
`--serialN` is given on a board without that port.

The `--board` models set the cookie's interface-set byte (E = Ethernet,
R = Token Ring, B = BRI, T = serial): 2501 is 1 Ethernet + 2 serial, 2502 is
1 Token Ring + 2 serial, 2503 adds a BRI, 2504 is 1 Token Ring + 2 serial +
BRI, 2513 is 1 Token Ring + 1 Ethernet + 2 serial, 2514 is 2 Ethernet + 2
serial, 2515 is 2 Token Ring + 2 serial. 2511 is the 2501 set plus the
2511's sixteen async lines (CD2430 quad UARTs). The Token Ring (TMS380) and the BRI
(MC68302) are emulated -- `--token0`/`--token1` and `--bri0` (see
Networking). The BRI works as a leased line (`isdn leased-line BRI0`); dialled
calls are not supported yet.

`--c3000` makes the board a Cisco 3000: the cookie's processor byte is 5
instead of the 2500's 6, the ROM prints "3000 processor with", programs the
byte-wide 8254 at 0x02120000 and expects the separate 2 MB I/O memory at
0x04000000 whatever the RAM size. Combine it with `--board` 2501 to 2504 to
choose the interfaces (2511/2513/2514/2515 are refused). Booting IOS from flash
does not work yet.

The cookie shipped in `IOS/` says "2 Ethernet" (type `0x02`), a board
**without serial ports**: IOS lists no Serial interfaces and rejects
`interface Serial0` in the configuration. Use `--board 2501` or `2514` with it.

The configuration register is not in the cookie: on the 2500 it is a
"virtual" register kept in NVRAM (magic `0x1315` at offset 0, value at
offset 2), as IOS's `config-register` command sets it. `--confreg` sets it
before the ROM starts:

    --confreg 0x2100    ROM monitor (">" prompt)
    --confreg 0x2101    boot ROM's RXBOOT image
    --confreg 0x2102    boot IOS from flash
    --confreg 0x2142    boot from flash, ignore the saved configuration

An NVRAM without the magic (for example no `--nvram` at all) makes the
ROM use `0x0101`, so it boots RXBOOT, as a real 2500 with erased NVRAM
does. `--confreg` is written to the `--nvram` file like any other change.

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
  together. Ethernet1 works on a `--board 2514` (IOS 10.3 and 12.1
  tested). Serial0/1 (HD64570) work with `--board 2501`
  (or 2514) and `--serial0 udp:LPORT:HOST:RPORT`: two emulators back to back
  bring up Cisco HDLC and ping (IOS 10.3 and 12.1 tested).
- TokenRing0 (TMS380, Madge firmware) works on the Token Ring boards:
  `--token0 udp:LPORT:HOST:RPORT` joins two emulators on a ring and they
  ping (2502, 2504 and 2513 with IOS 11.2 tested; `tests/ifpair.py`).
- BRI0 (MC68302 + TP3420) works on the 2503/2504: `--bri0 udp:...` joins two
  emulators on an ISDN line and, after `isdn leased-line BRI0`, both B
  channels ping (2503 with IOS 11.2 tested; `tests/ifpair.py`). Dialled calls
  are not supported yet.
- Flash is one or two SIMMs of four bit-reversed Intel 28F016SA chips
  (`--flash-size 4|8|16`; 16 = two 8 MB SIMMs, the 2500's maximum). The
  SIMMs are reported in the Cancun ASIC register, so IOS shows "4096K",
  "8192K" or "16384K bytes of processor board System flash". The size is
  picked automatically when the image needs more than 8 MB.
- `--flash` takes either a flash image with its `0xBAD00B1E` file header or
  a raw image as Cisco distributes it (a.out); the emulator wraps a raw one
  as the only file of the flash file system, with the les file system
  checksum, as `copy tftp flash` would. IOS 12.2(32) (c2500-js-l, 16 MB)
  boots this way with `-m 16`.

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
