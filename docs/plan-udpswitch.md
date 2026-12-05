# Plan: `udpswitch`, an Ethernet switch for UDP links

Status: **Ethernet implemented** (`tools/udpswitch.c`): steps 1-3 and pcap.
Frame Relay implemented too (see its section). Not yet: the `tap:` port
(step 4), impairment (step 5).

## Problem

`--eth0 udp:LPORT:HOST:RPORT` carries one Ethernet frame per datagram
between exactly two endpoints. Ethernet is a shared segment: three or more
routers on one LAN need something that forwards each frame to the right
endpoints. TAP devices plus a Linux bridge do it, but they need root and
only work on one host.

## Idea

A small stand-alone program, `udpswitch`, that behaves like an Ethernet
switch whose ports are UDP endpoints. The emulator needs **no change**: its
UDP backend already sends every frame to one fixed `HOST:RPORT` and accepts
datagrams from any source on `LPORT` (`src/host/net.c`). Each emulator
points its RPORT at the switch:

    ./udpswitch --listen 127.0.0.1:4000
    ./c2500emu ... --eth0 udp:5001:127.0.0.1:4000 --mac 0000.0c00.0100
    ./c2500emu ... --eth0 udp:5002:127.0.0.1:4000 --mac 0000.0c00.0200
    ./c2500emu ... --eth0 udp:5003:127.0.0.1:4000 --eth1 udp:5004:127.0.0.1:4001

## Design

**Ports.** Two ways to define them, usable together:

- *Learned:* a datagram from a new source address (IP:port) on a listen
  socket creates a port for it. No configuration, but a router is unknown
  to the switch until it sends its first frame. IOS sends one within
  seconds of an interface coming up (Ethernet keepalives, ARP, CDP), so in
  practice this is enough.
- *Static:* `--port NAME=HOST:PORT` declares an endpoint up front, so it
  receives flooded frames before it has sent anything. It also gives ports
  stable names in logs and statistics.

A port that has been silent for `--port-timeout` (default 5 min) is
dropped, along with its MAC entries. An emulator restarted on the same
UDP port simply reappears.

**Forwarding (learning switch).**

1. Learn: source MAC → ingress port, with aging (`--age`, default 300 s,
   like a real switch). A MAC seen on a new port moves there.
2. Forward: unicast to a known MAC goes to that port only. Broadcast,
   multicast and unknown unicast are flooded to every port except the
   ingress one. A frame whose destination is on its ingress port is
   dropped.
3. `--hub` mode floods everything: useful for watching all traffic, and
   for later Token Ring experiments.

**Segments.** One process can run several independent LANs. Each
`--listen` socket is its own broadcast domain (`--listen 4000
--listen 4001` = two switches), so Ethernet0 and Ethernet1 of a 2514 can
sit on different LANs without a second process.

**VLANs** (implemented): `vlan ID LISTEN [NAME]` lines of the config file
are segments with a VLAN ID, i.e. access-port VLANs, one UDP port each,
reloadable on SIGHUP together with Frame Relay. 802.1Q tagging (trunk
ports to another switch or a host) is not done: the 2500's Ethernet
interfaces do not run dot1Q subinterfaces, so the only user would be a
trunk between switches.

**Bridging to the host (optional).** `--port host=tap:tap0` attaches a TAP
device as one more switch port. One TAP device then gives every router on
the segment a path to the Linux host. This needs the same TAP permissions
as the emulator; it reuses the TAP code from `src/host/net.c`.

**Observability.**

- `--pcap FILE`: write every frame the switch handles to a pcap file
  (Ethernet link type), readable by Wireshark or tcpdump. This is the main
  debugging aid; it also makes the IOS ↔ IOS conversation visible without
  touching the emulator.
- `SIGUSR1`, or a line on stdin, prints the port list (name, address,
  frames/bytes in and out, last seen) and the MAC table.
- `-v` logs learning, aging and port changes.

**Impairment (optional, later).** Per-port `--loss PCT` and `--delay MS`,
to test protocol timers and retransmission.

**Limits.** Frames up to 1518 bytes plus margin (drop larger ones, with a
counter). No FCS: the emulator neither sends nor expects one on the UDP
backend.

## Implementation

- `tools/udpswitch.c`, plain C11 and POSIX, no dependencies, single
  `poll()` loop; built by `make` next to `c2500emu`. Estimated 400–500
  lines: sockets and port table, MAC table with aging, pcap writer, stats.
- Shares nothing with the emulator except, optionally, the TAP-opening
  helper (`src/host/net.c`). The switch must not grow emulator
  dependencies.
- Data structures: a small fixed array of ports (e.g. 64) and an
  open-addressing hash of MAC → (port, last seen). The scale is a handful
  of routers.
- Endianness and alignment: frames are passed through untouched; only
  bytes 0–11 (destination and source MAC) are read.

## Compatibility

One raw Ethernet frame per UDP datagram is, I believe, also the format of
dynamips/GNS3 UDP NIO links. If so, the switch could connect c2500emu
routers with those emulators too. *Verify before relying on it.*

## Tests

- `tests/switch3.py`: three emulated routers on one `udpswitch`, each
  configured over its telnet console. Every router pings the other two, so
  broadcast flooding (ARP) and learned unicast are both exercised.
- A unit-style test with Python UDP sockets standing in for the routers:
  flooding of broadcast and unknown unicast, learning, no reflection to the
  ingress port, MAC move, aging (with a short `--age`), and pcap output
  that `tcpdump -r` can read.
- Added to `make test` (skipped with `QUICK=1`).

## Steps

1. Core: one listen socket, learned ports, learning/flooding, stats on
   `SIGUSR1`. Test with three routers.
2. `--pcap`.
3. Several `--listen` segments; static `--port` entries; port timeout.
4. `tap:` port.
5. Impairment options, if wanted.

HDLC and PPP serial links stay point-to-point, on a direct `udp:` pair.
Frame Relay is the exception, see below.

---

# Frame Relay switching

Status: **implemented** in `tools/udpswitch.c` (steps 1-3 below and the
pcap part of step 4; congestion/CIR not done). Usage is in the README.
Differences from this plan: `auto` answers every enquiry in its own type
instead of locking onto the first one (IOS autosense sends all three in
one burst, and keeps the type whose reply carries its latest sequence
number), and a PVC status change makes the next STATUS a full report, as
IOS's DCE does. Tested by `tests/udpswitch_fr_unit.py` (byte level) and
`tests/framerelay.py` (three IOS routers, Cisco/ANSI/Q.933, cable pull).

The constants follow the Cisco/ANSI/Q.933 LMI formats; the DCE
behaviour mirrors an IOS Frame Relay switch.

## Goal

Several emulated routers with `encapsulation frame-relay` on their serial
ports, connected to `udpswitch` acting as the Frame Relay network (the
DCE side). It provides:

- LMI, so `show frame-relay lmi` and `show frame-relay pvc` work;
- PVCs between (port, DLCI) pairs: point-to-point, hub-and-spoke or full
  mesh;
- transparent forwarding of everything else (Inverse ARP, IP, Cisco or
  IETF encapsulation).

## What arrives on the wire

The emulator's serial backend already sends one frame per datagram:
address, control and data, without flags or FCS (`src/dev/hd64570.c`).
With `encapsulation frame-relay` that frame starts with the 2-byte Q.922
address:

    byte 0: DLCI[9:4] << 2 | C/R << 1 | EA=0
    byte 1: DLCI[3:0] << 4 | FECN << 3 | BECN << 2 | DE << 1 | EA=1

(IOS supports only the 10-bit DLCI form, `Q922NOV90_DLCI`.) So the
emulator needs **no change** for Frame Relay either.

## Ports

Frame Relay ports are **static and per interface**. DLCIs are local to
each interface, and the switch must know which router a frame came from
before it has sent anything. Each Frame Relay port is its own UDP socket,
and the router's serial port points at it:

    ./udpswitch --fr-config fr.conf
    ./c2500emu ... --serial0 udp:6001:127.0.0.1:7001     # router R1
    ./c2500emu ... --serial0 udp:6002:127.0.0.1:7002     # router R2

The serial cable is already "up" (V.35 DTE, DCD/DSR/CTS) when a backend is
attached; the switch is the DCE. Clocking is not modelled.

## Configuration

A small text file, read at start-up and on `SIGHUP`:

    # name  listen-address   peer (router) address  LMI type
    port R1 127.0.0.1:7001   127.0.0.1:6001         auto
    port R2 127.0.0.1:7002   127.0.0.1:6002         ansi
    port R3 127.0.0.1:7003   127.0.0.1:6003         cisco

    # PVCs: port DLCI <-> port DLCI
    pvc R1 102  R2 201
    pvc R1 103  R3 301
    pvc R2 203  R3 302

The peer address may be omitted. The switch then learns it from the first
datagram (the router polls LMI every 10 s, so that happens quickly).

## LMI (switch = DCE, answering the router's polls)

Three variants, all on UI frames (control `0x03`):

| Type | DLCI | Protocol discriminator | Report / keepalive / PVC IEs |
|---|---|---|---|
| Cisco ("gang of four") | 1023 | `0x09` | `0x01` / `0x03` / `0x07` (PVC IE 6 bytes: DLCI, status, bandwidth) |
| ANSI T1.617 Annex D | 0 | `0x08`, then locking shift `0x95` | `0x01` / `0x03` / `0x07` (PVC IE 3 bytes) |
| ITU Q.933 Annex A | 0 | `0x08` | `0x51` / `0x53` / `0x57` (PVC IE 3 bytes) |

Message types: STATUS ENQUIRY `0x75` (router → switch), STATUS `0x7D`
(reply); call reference `0x00`.

Behaviour:

1. On every STATUS ENQUIRY, answer with a STATUS: same report type,
   keepalive IE = (our send sequence, last received sequence). Sequence
   numbers count 1..255 and skip 0.
2. Report type **full status** (every N391 = 6th poll by default; the
   router asks) adds one PVC IE per configured DLCI of that port. The
   status byte carries the **new** bit (PVC added since the last full
   report) and the **active** bit.
3. A PVC is **active** when the far port's LMI is up (it polled within
   N393 × T392, T392 = 15 s), so pulling one router's cable (`link
   serial0 none` in its monitor) makes the PVC inactive at the other end,
   as on a real network.
4. `auto`: detect the type from the first enquiry (DLCI 1023 → Cisco;
   DLCI 0 with locking shift → ANSI; DLCI 0 without → Q.933). IOS
   autosenses as well (11.2 and later) and probes the types in turn.
5. Asynchronous update STATUS (`0x7B`, Cisco) is optional; full status
   polling is enough.
6. Bit-layout details of the PVC IEs (DLCI split, new/active bits) are to
   be checked against the LMI specification while implementing.

## Data forwarding

- Look up (ingress port, DLCI). If the PVC exists and is active, rewrite
  the address bytes to the egress DLCI (keep C/R, FECN, BECN, DE) and send
  the frame to the egress port's router. Otherwise drop it and count it.
- Payload is not parsed: Cisco and IETF (RFC 1490/2427) encapsulations,
  Inverse ARP and routing protocols pass through unchanged. Both ends of a
  PVC must agree on the encapsulation, as on a real network.
- Q.922 TEST frames and SVC signalling (`fr_svc*.c`) are not supported.

## Optional, later

- Congestion: per-PVC CIR with a token bucket; above CIR, set DE, then
  FECN/BECN, then drop. Lets `frame-relay traffic-shaping` react.
- pcap with link type Frame Relay (DLT 107) for Wireshark, next to the
  Ethernet capture.
- Multicast DLCI (Cisco LMI multicast IE `0x05`): not needed for normal
  configurations.

## Tests

- Unit-style: Python sends STATUS ENQUIRY frames in each LMI type and
  checks the replies byte by byte: sequence numbers, full status every
  6th poll, PVC IEs, the new bit on first report.
- `tests/framerelay.py`: three 2501s in a triangle (one PVC per pair),
  `encapsulation frame-relay`, LMI autosense. Checks `show frame-relay
  lmi` (no errors), `show frame-relay pvc` (ACTIVE), Inverse ARP maps,
  and pings across each PVC. Then one router's cable is pulled via the
  monitor, and the other two must see the PVC go INACTIVE.

## Steps

1. Frame Relay ports and the config file; static PVC forwarding without
   LMI (routers with `no keepalive`).
2. LMI: Cisco first (IOS default), then ANSI and Q.933, then autosense.
3. PVC active/inactive from port liveness; reload on `SIGHUP`.
4. Optional congestion and pcap.

Frame Relay and Ethernet segments can run in the same `udpswitch` process:
they are just different kinds of port.
