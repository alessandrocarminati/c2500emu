# Cisco 2500 hardware as modelled

This collects what the original Delphi emulator (now in `legacy/`) worked out
about the Cisco 2500 board, plus what the C port adds or changes. Every entry
says where the knowledge comes from:

- **legacy**: taken from the Pascal sources, behaviour not checked against
  real hardware;
- **observed**: confirmed by running the boot ROM or IOS in the C port;
- **assumed**: chosen by the C port without a firm source.

## CPU

Motorola 68EC030 (68030 without MMU) at 20 MHz. All interrupts are
autovectored (vector 24 + level). *(legacy; the IOS banner says "68030".)*

The C port uses the Musashi core (`src/cpu/musashi`, local patches listed in
`PATCHES.md` there).

## Reset

The original did not model a boot-ROM overlay at address 0. The initial SSP
and PC are read from the first two longwords of the boot ROM
(`0x01000000`, `0x01000004`), with SR = 0x2700. VBR starts at 0; the ROM
sets it later. *(legacy; observed: the ROM boots this way)*

## Address map

| Range | Device | Notes |
|---|---|---|
| `00000000-00FFFFFF` | DRAM | Aliased modulo the installed size (4/8/16 MB). At or above the window programmed in system control reg 1, accesses bus-error: that is how the ROM sizes memory. *(legacy: write aliasing only; C port: reads alias too)* |
| `01000000-01FFFFFF` | Boot ROM | Read-only; **writes bus-error**. Reads beyond the image return 0. *(observed: with 16 MB the ROM's sizing probe walks on in 16 MB steps, and only a fault at `010002b4` stops it before it writes into NVRAM. The original ignored ROM writes.)* |
| `02000000-02007FFF` | NVRAM: Xicor X28C256 EEPROM, 32 KB, 64-byte pages, 5 ms write cycle with DATA polling *(observed: the ROM and IOS 10.3/12.1 write and poll it)* | Virtual configuration register: magic `0x1315` at offset 0, value at offset 2; the ROM uses `DEFAULT_CONFIG` = `0x0101` (RXBOOT) without the magic *(observed with `--confreg`)*. |
| `02008000-0200FFFF` | — | Bus error. *(observed: the ROM probes `02008000` and expects a fault)* |
| `02010000-023FFFFF` | On-board I/O | Registered devices below; other addresses read 0, writes ignored. |
| `02400000-02FFFFFF` | — | Bus error. |
| `03000000-03FFFFFF` | System flash | One bank of four flash chips, see below. Holds the IOS image (starts with the `0xBAD00B1E` flash file header). Past the bank reads 0xFF. The original treated it as plain RAM, so IOS's chip probes overwrote the image. |
| `04000000-04FFFFFF` | On-board I/O memory | 2 MB (aliased), present only when 16 MB of DRAM is installed; otherwise bus error. *(observed, ROM code at `01007f94`: with less than 16 MB the ROM carves 1–2 MB of I/O memory out of main memory. With 16 MB it installs a bus-error handler and tests `04000000`. If that faults, it falls back to carving 2 MB from main memory; if not, it uses it as separate I/O memory. Result: "16384K/2048K", the 2500's 18 MB maximum.)* |
| `05000000-FFFFFFFF` | — | Reads 0, writes ignored. |

Access widths: the C port builds 32-bit device accesses from two 16-bit ones.
It builds 16-bit accesses on byte-only devices from two byte accesses, and
byte accesses on word-only devices from the matching half of a word.
The original did none of this. 32-bit accesses never reached a device, and
other mismatched widths fell through to empty memory.

### On-board I/O

| Base | Size | Device | Widths |
|---|---|---|---|
| `02110000` | `0x0C` | System control registers | 16-bit (byte writes ignored) |
| `02110040` | `0x21` | X24C44 "cookie" serial NOVRAM | 8-bit, control at `02110060` |
| `02120040` | `0x40` | System timer / watchdog | 8-bit control, 16-bit counters |
| `02120100` | `0x10` | SCN2681 DUART (console + aux) | 8-bit |
| `02130000` | `0x06` | LANCE #0 (Ethernet0) | 16-bit |
| `02130040` | `0x06` | LANCE #1 (Ethernet1) | 16-bit |

## System flash (`03000000`)

One or two flash SIMMs of four chips each; the second follows the first.
IOS sizes them from the Cancun ASIC register (`0x0211000A`, system control
reg5): bit `0x1000` low = SIMM 1 present, bit `0x0800` low = SIMM 2
present, bits 10:9 = SIMM size (0..3 = 1, 2, 4, 8 MB). The emulator's
`0x6F48` meant one 8 MB SIMM; the bits now follow `--flash-size`.

Flash file header (64 bytes): magic
`0xBAD00B1E`, length, checksum, flags (`0xFFFF`; bit 0 cleared =
deleted), header address, 48-byte name. The checksum is the complement of
the 16-bit big-endian sum with end-around carry over the file data.

*(observed in IOS 10.3(9) and the boot ROM)*

- **Layout:** four 8-bit chips, one per byte lane of the 32-bit bus
  (`lane = addr & 3`, chip address `= offset >> 2`). IOS reports "bank 0
  chip 0..3".
- **Bit-reversed data lines:** each chip's data lines are wired to the CPU
  lane in reverse order. IOS writes `0x09` for READ IDENTIFIER (`0x90`), and
  `0x55/0xAA/0x09/0x0F` for the AMD sequence `AA/55/90/F0`. Its error
  message prints both the raw and the "reversed" ID.
- **Probe sequence:** IOS writes `0xC3` (the same reversed or not) and reads
  it back, apparently to check for RAM. It then tries the Intel per-chip ID
  (`FF FF 90`, manufacturer at `+0`, device at `+4`), then the AMD
  autoselect at chip addresses `5555/2AAA`.
- **Chip model:** the emulator models Intel 28F016SA chips (`89 A0`, 2 MB
  each, 8 MB bank, the size IOS reports). `--flash-size 4` gives 28F008SA
  chips (`89 A2`) instead. Both are in the chip table of every IOS image
  here. The Intel command set is implemented. Programming and erasing are
  instant and Vpp is not modelled. `--save-flash` writes changes back.
- **Probe runs from RAM:** IOS copies its probe routine into RAM before
  running it. Between the ID command and the read it waits a delay
  calibrated against timer counter 1. With wrong timer semantics that delay
  came out at 30 ms, and the 4 ms timer NMI (whose handler is in flash)
  arrived while a chip was in ID mode.
- **reg1 bit 7:** system control reg1 bit `0x80` is set by both the ROM and
  IOS around flash command sequences. It is probably Vpp/write enable. It is
  not an NMI mask: the ROM waits for timer ticks while it is set.

## Interrupt levels

| Level | Source | Kind |
|---|---|---|
| 7 (NMI) | system timer counters 1 and 2 | pulse *(legacy)* |
| 5 | DUART | level: `ISR & IMR` *(legacy level; C port makes it level-sensitive)* |
| 4 | LANCEs (both), status in system control reg3 | level: `INTR && INEA` *(observed, see LANCE below)* |

The original had a single pending-interrupt slot, so a new request overwrote
the previous one. The C port tracks each level separately.

## System control registers (`02110000`)

| Off | Reg | Behaviour |
|---|---|---|
| 0 | reg0 | Bit `0x0100` set on a bus error, and the register masked to `0x01FF`. A word read clears the high byte. Writing a value with bits `0x000C` both set loads `0xC200` and raises a bus error. *(legacy; observed: the boot ROM self-test does exactly this and checks for `0xC200`, see below)* |
| 2 | reg1 | High byte always reads `0x03`. Bits `0x30` select the DRAM window: `00`=16 MB, `10`=4 MB, `20`=2 MB, `30`=8 MB. *(observed: the ROM writes `0x0035` for 8 MB)* |
| 4 | reg2 | Interface reset lines, one bit per interface slot, numbered like reg3. *(observed: the ROM pulses `000F`→`0000` just before starting IOS, which stops the LANCEs RXBOOT left running; IOS 12.1 pulses `0002` before initialising Ethernet0)* |
| 6 | reg3 | Interface interrupt status, bits 0–3, read by the level 4 handler until it reads 0. *(observed)* |
| 8 | reg4 | Unknown. |
| A | reg5 | `0x6F48` after reset. |

A byte read at an even offset returns the high byte, at an odd offset the low
byte, as on any 68k bus. *(observed: the boot ROM's IOS sets the flash Vpp bit,
`0x80` of reg1, and tests it with a byte read at offset 3; the original had the
bytes swapped, so IOS reported the flash as `Device not programmable`)* Only a
word read clears the high byte of reg0.

Boot ROM self-test (observed): the ROM does `ori.w #4,0x02110000` with bit
`0x08` already set. It expects a bus error, then reads reg0 and compares it
(masked) with `0xC200`. It prints "failed, SCR read … expected 0x0000C200"
otherwise. The fault must therefore **not** set the bus-error status bit.

## System timer (`02120040`)

Three 16-bit **down**-counters at 1 MHz, behaving like Intel 8254 counters.

| Off | Width | Function |
|---|---|---|
| `0x00` | byte | Control. Bit `0x40` enables the watchdog. *(legacy)* |
| `0x10` | word | Counter 0: watchdog, one-shot (8254 mode 0). IOS loads `1000 × ms`, the ROM 16000. |
| `0x20` | word | Counter 1: free-running down-counter for delays and calibration (8254 mode 4). No interrupt. |
| `0x30` | word | Counter 2: rate generator (8254 mode 2), level 7 NMI on every reload. 4000 = 4 ms system tick. |

Writing a counter loads it; reading returns the current count, exact to the
CPU cycle. *(observed in IOS 10.3(9) at `0x0311756c-0x0311780c`.)* IOS has
two timer drivers, picked by a board-type variable. One uses these word
registers. The other drives an 8254 at `0x02120000-3` with the same values
(control words `0x30`, `0x78`, `0xB4`; latch `0x48`/`0x84`). To measure
time, IOS loads counter 1 with `0x4000`, waits, and computes
`0x4000 − count`. The tick residual is counter 2's current count.

The original model counted *up* and also pulsed the NMI from counter 1.
That made IOS's calibrated delays about 10,000 times too long and caused
`%SYS-3-BADRESID`.

Kept from the original: a counter 2 value of 1 stops the NMI (the boot ROM
writes 1 while it reconfigures). The ROM leaves the 4 ms NMI running when it
jumps to IOS; its own handler refreshes the watchdog.

IOS 11.0(22a) still prints "%SYS-3-BADRESID: Clock hardware returned bad
residual 0" once. The tick handler (`0x03103d60`) runs while IOS is still
clearing BSS, before the reload variable is set. The Delphi version's log
shows the same message, so it is probably a real race in that image, not an
emulator bug.

**Clock:** 1 MHz, one tick every 20 CPU cycles *(observed: IOS programs
4000 for its 4 ms tick, and its reported uptime then matches emulated time.
The original advanced counters by a count of memory accesses.)*

The watchdog only logs by default; `--watchdog` makes it reset the board.

## SCN2681 DUART (`02120100`)

The registers are on consecutive byte addresses 0–15, in the standard
SCN2681 order (MR, SR/CSR, CR, RHR/THR, IPCR/ACR, ISR/IMR, CTU, CTL for
channel A; the same at 8–B for channel B; then input port/OPCR and the
start/stop counter commands). Channel A is the console, channel B the
auxiliary port (not connected yet).

The C port models a 3-byte receive FIFO and TxRDY following the transmitter
enable. The ISR is computed from the live status, with a level-5 interrupt
while `ISR & IMR`. The counter/timer runs from the 3.6864 MHz crystal.
The original cleared the ISR on every instruction and only set TxRDY when
the GUI thread fetched the byte.

## X24C44 cookie (`02110040`)

16 × 16-bit serial NOVRAM: board type, serial number, MAC address.
`IOS/NVRAM.cookie.bin` is a 32-byte big-endian image.

- `+0x00..0x1F` read `0xFF`.
- `+0x20` control: bit 3 CE, bit 2 SK, bit 1 DI, bit 0 DO.
- Commands are clocked in LSB-first, 8 bits. After masking with `0xE1`:
  `0x81` STO, `0xA1` RCL, `0xC1` WRITE, `0xE1` READ. The address is
  `(cmd >> 1) & 15`.
- READ puts bit 0 on DO at once, then bits 1–15 on the following rising
  edges.

*(legacy; observed: IOS prints the serial number 01459324 and two Ethernet
interfaces from this image)*

## LANCE (`02130000`, `02130040`)

AMD Am7990: RDP at +0, RAP at +2. The chip model in `src/dev/lance.c`
implements the init block, the receive and transmit descriptor rings
(chained buffers), the address filter (physical, broadcast, LADRF hash,
promiscuous), FCS on receive, internal loopback, and the CSR0 semantics.
CSR0's INIT/STRT only act when they are not already set: drivers write CSR0
back to acknowledge interrupts.

Board wiring *(observed in the c2511 boot ROM and IOS 10.3(9)/12.1(18))*:

- **DMA:** 24-bit addresses into I/O memory: plain DRAM addresses when I/O
  memory is carved from main memory (the init block sits at `0x602390`
  with 8 MB). With the separate 16 MB-board I/O memory the same 24-bit
  addresses land in `0x04000000`; IOS then writes `0x04` into CSR2's upper
  byte, which the chip ignores. CSR3 = `0x0004` (BSWP: buffers in 68k byte
  order).
- **Station address:** the PADR words carry the first byte in bits 7:0.
  The resulting MAC is cookie bytes 2–7 for Ethernet0 (`0000.0c38.897e`)
  and +1 for Ethernet1, matching IOS's "bia".
- **Interrupts:** both chips are on level 4, and system control reg3 tells
  them apart. IOS installs its level 4 wrapper by board type: a 2E2T wrapper
  (mask `0x16`) for type `0x14`, a cristal wrapper (bits 0–3) for the
  others. Ethernet0 is always bit 1, the second Ethernet of a 2E2T board
  bit 4, serial bit 2. The c2511
  ROM's handler for bit 1 is hard-wired to the chip at `0x02130000`.
  *(The C port first put a 2514's Ethernets on bits 0/1, misread from IOS
  10.3(9) code. Ethernet0's interrupt then never cleared and IOS hung in
  the handler as soon as Ethernet0 interrupted.)*
- **Second LANCE:** it must answer on the bus, because the ROM probes
  `0x02130040` without a bus-error guard. Its interrupt, however, has no
  handler with this ROM/cookie pair (RXBOOT sends a frame on it). It is
  therefore only wired up with `--eth1`. IOS still lists "2 Ethernet
  interfaces". With a type-`0x14` cookie (`--board 2514`) it is always
  wired, and IOS 10.3(9) and 12.1(18) ping through both Ethernets.
- **Reset lines:** reg2 holds per-interface reset lines (see the system
  control registers). Without them RXBOOT's still-running LANCE keeps
  polling a descriptor ring that IOS later reuses as heap, and IOS 12.x
  dies with `%SYS-3-BADFREEMAGIC`.
- **No cable:** with the `none` backend a transmit completes with LCAR (loss
  of carrier).

## 68030 instruction cache

The emulator models the 256-byte I-cache (16 lines × 4 longwords, CACR
EI/FI/CEI/CI/IBE), because code may rely on it. In practice the ROM and IOS
keep it mostly disabled. The data cache is not modelled.

## Images

- `IOS/BL.c2511.bin`: boot ROM 4.14(9.1) with RXBOOT 9.14(9), 1 MB + 16
  bytes, **scrambled**: XOR with a key starting at `0xA7` and increasing by
  `0x77` per byte. Detected automatically from the reset vectors.
- `IOS/BL.c2514.bin`, `IOS/BL.Cusrom.bin`: plain ROM images (not tested yet).
- `IOS/ios*.bin`: run-from-flash IOS images with the `0xBAD00B1E` header,
  loaded at `0x03000000`.
- `IOS/uclinux.c2500.bin`: uClinux, same header format (not tested yet).
- `nvram.bin`: 32 KB NVRAM with a saved configuration (hostname `cisco1`).

## Ground truth

The observations below confirm or correct the notes above:

- **Cookie:** byte 0 = interfaces (2 = 2E, 7 = 1E2T, 0x14 = 2E2T); byte 8 =
  processor (6 = Cancun). The repo cookie (2E on Cancun) is an inconsistent
  pair. `--board 2501|2514` rewrites both fields.
- **System registers:** reg0 = Control (0x0100 bus timeout, 0xC200 parity
  bits), reg1 = hardware revision / Control2 (0x80 VPPEN, 0x30 memory size),
  reg2 = Reset, reg3 = Interrupt status (bit 2 serial "network C", bit 10
  serial modem change, level 3).
- **HD64570:** chip at `0x02132000` (CPU byte address = chip register ^ 1),
  device registers at `0x02132100/02`. See `src/dev/hd64570.c` for the
  model, including the chained-block DMA layout.
- **LSS block:** `0x02134000` bus-errors, so IOS's probe reads see a
  2501 rather than a 2511.
