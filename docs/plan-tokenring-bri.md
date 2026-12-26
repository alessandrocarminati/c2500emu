# Plan: Token Ring and ISDN BRI

Status: both halves are **implemented** -- Token Ring (`src/dev/tms380.c`,
`--token0`/`--token1`) and ISDN BRI (`src/dev/mc68302.c`, `--bri0`,
leased lines; dialled calls do not work yet). Anything marked *verify* has
not been checked against a running image yet.

## Where they plug in

Both are selected by the cookie's interface byte, so the first step for
either is a `--board` model that names them:

| Model | Cookie type | Interfaces | Needs |
|---|---|---|---|
| 2502 | `0x08` 1R2T | TokenRing0, Serial0/1 | Token Ring |
| 2503 | `0x0B` 1E2T1B | Ethernet0, Serial0/1, BRI0 | BRI |
| 2504 | `0x0C` 1R2T1B | TokenRing0, Serial0/1, BRI0 | both |
| 2513 | `0x12` 1R2T1E | TokenRing0, Ethernet0, Serial0/1 | Token Ring |
| 2515 | `0x13` 2R2T | TokenRing0/1, Serial0/1 | Token Ring |

All are Cancun (processor 6). Each needs its own reg3 bit layout, picked
the way the emulator's IRQ dispatch follows the board type:

- Cristal boards (1R2T, 1E2T1B, 1R2T1B): mask `0x000F`; Token Ring bit 0,
  Ethernet bit 1, then bits 3 and 2. The board type calls C "serial" and
  D "bri", but the wrapper's comments swap them.
  *Verify* from the interrupt array order in the image before wiring BRI.
- 1R2T1E boards (2513): mask `0x0015`; Token Ring bit 0,
  Ethernet bit 4, serial bit 2.
- 2R2T boards (2515): mask `0x0025`; Token Ring 0 bit 0, Token
  Ring 1 bit 5, serial bit 2.

Cross-cutting work, before either device:

1. Turn `lance_irq_bit()` into a per-board table of interrupt bits, reset
   bits and device presence. Then `machine.c` wires devices from one place.
2. Extend `--board` with the models above. Until a model's device exists,
   refuse it with a clear message, or allow it behind `--experimental`, so
   that IOS's probes can be watched.
3. Check what IOS does when a device on the board is missing (bus error vs
   reads of 0). The LSS block at `0x02134000` already bus-errors on
   purpose.

## Token Ring (TMS380 + Madge Fastmac)

**Hardware.** TI TMS380 chipset, accessed through its SIF registers (data,
data auto-increment, address, command/status, ACL, address extension):

- first Token Ring on Cristal/Campeche boards: `0x02131000`,
  reset on reg2 bit 0;
- second on a 2R2T: `0x02133000`, its own reset line;
- map registers at `+0x10/+0x12`: ring
  speed jumper read-back. Ring speed 4/16 is set via reg2 bits 15/14.

**The hard part.** The host never uses TI's standard adapter commands.
IOS downloads **Madge "Fastmac Plus" firmware** into the
TMS380's local memory through SIF. IOS then talks to that firmware through
Madge-defined blocks in adapter memory (SSB/SRB/ARB/STB/IPB pointers,
receive/transmit "slots" read via `adrx/adr/data`). Running the downloaded firmware would mean emulating
the TMS380's internal processor, which is undocumented. Not realistic.

**Approach: high-level emulation of the Fastmac interface.**

1. Model SIF registers plus a flat adapter memory (the chip's local RAM)
   that the host reads and writes through `adr/adrx/data`, with
   auto-increment.
2. Accept the firmware download into that memory and ignore its content.
   Then emulate the bring-up results the driver checks: the BUD
   (bring-up diagnostics) status codes, initialisation block
   handshake, and the Fastmac signature/version.
3. Implement the Fastmac host protocol the driver uses: SRB commands (open,
   close, set functional/group address, read counters), ARB/SSB events,
   and the RX/TX slot rings with the status registers.
   The Fastmac driver structure is the reference; work it out fully and
   write the structures down in `docs/hardware.md`.
4. MAC address: from the cookie (same scheme as
   Ethernet, bit-swapped for Token Ring *verify*).
5. Ring model: "open" succeeds immediately as a single-station ring, with
   no MAC-layer protocol (no beaconing, monitor contention or ring purge).
   A frame transmitted goes to the backend; frames from the backend are
   delivered if the destination matches the station, functional or group
   address. Routing information field (source routing) is just passed
   through.
6. Backend: reuse `src/host/net.c` UDP (one 802.5 frame per datagram) for
   emulator-to-emulator rings. TAP cannot carry 802.5. Bridging to
   Ethernet is out of scope.

**Verification:** IOS lists "1 Token Ring/IEEE 802.5 interface", `show
interface tokenring0` reports "up/up" at 16 Mbit/s, two 2502s on a UDP
"ring" ping each other, and source-route bridging commands are accepted.

**Risk:** high. The Fastmac interface is known only through the driver
source, and bring-up checks may test firmware behaviour in detail. Do a
time-boxed spike first: steps 1–2 only, aiming for "IOS finishes bring-up
without RESETFAIL".

## ISDN BRI (MC68302 + TP3420)

**Hardware** (MC68302 and TP3420):

- **Motorola MC68302** integrated multiprotocol processor, used purely as
  a communications controller:
  - system registers BAR at `0x021000F2` and SCR at `0x021000F4`
    (IOS writes `BAR = 0xB001`);
  - dual-port RAM and internal registers at `0x02101000`:
    buffer descriptor rings for SCC1–3 at `+0x400`,
    `+0x500` and `+0x600`;
  - SMC descriptors at `+0x666…`, SCP descriptor `+0x67A`, command
    register `+0x860`.
- The three SCCs run HDLC for the D channel and the two B channels.
  Interrupts go through the '302's own controller (IPR/IMR/ISR, vector
  generation enabled by SCR.VGE) to the board's level 4, status bit per
  the cristal table above. Reset is on reg2 bit 3.
- **National TP3420** S/T interface transceiver ("SID"), programmed over
  the '302's SCP serial port (SCP descriptor plus
  PA12 chip select). Commands power it down or
  up. Activation (INFO states, layer 1 up) is reported back as SID status.

**Approach.**

1. MC68302 subset: BAR/SCR decode, the DPRAM, the interrupt controller,
   the CP command register, the SCC registers and HDLC buffer descriptors
   (same descriptor model as the HD64570 work), and SMC/SCP enough for
   the SID exchange. No 68000 core: IOS uses the '302 only as a
   peripheral.
2. TP3420 model: a small state machine that answers SCP commands. Power
   up, then "activation" completes when a backend is connected, giving
   layer 1 up.
3. D channel needs a **switch**. IOS runs LAPD (Q.921) and Q.931 itself
   and expects a network side. Two options:
   - a built-in minimal switch (in C, or as an external helper like
     `tests/*.py`): answers TEI assignment, SABME/UA, SETUP → CALL
     PROCEEDING/CONNECT, and routes calls between emulators by called
     number. Start with `isdn switch-type basic-net3` or `basic-5ess`.
   - "leased-line" mode (`isdn leased-line`): B
     channels as fixed HDLC pipes, no D-channel signalling. Much simpler,
     and a good first milestone.
4. B channels: HDLC frames over UDP, exactly like the serial backend, so
   PPP/HDLC between two emulators works the same way.
5. CLI: `--bri0 udp:LPORT:HOST:RPORT[,leased]` or `--bri0 switch:HOST:PORT`.

**Verification:** IOS lists "1 ISDN Basic Rate interface", `show isdn
status` shows layer 1 ACTIVE. Then two 2503s ping over a leased-line B
channel. Then, with the switch helper, `show isdn status` shows layer 2
MULTIPLE_FRAME_ESTABLISHED and a dial-on-demand call connects and pings.

**Risk:** medium. The MC68302 is fully documented (Motorola user's manual)
and the driver source shows exactly which features are used. The switch is
the largest piece, and leased-line mode lets it come last.

## Suggested order

1. Per-board wiring table, `--board 2503/2502/...` behind a flag (small).
2. BRI leased-line on a 2503 (MC68302 + TP3420 + SCC HDLC over UDP).
3. Token Ring spike (SIF + firmware download + bring-up status).
4. BRI D channel with a minimal switch.
5. Token Ring Fastmac data path, then 2504/2513/2515 combinations.
