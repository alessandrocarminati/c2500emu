#!/bin/sh
# Boot regression tests. Each test boots until a console string appears or a
# cycle limit is hit. Tests whose images are missing are skipped.
# QUICK=1 skips the slower IOS boots.
cd "$(dirname "$0")/.." || exit 1

EMU=./c2500emu
ROM=software/2500/bl/BL.c2511.bin
COOKIE=software/NVRAM.cookie.bin
# The 2500 IOS test images: the same blobs the old top-level ios10.3.9 and
# ios12.1.18 aliases referred to.
IOS103=software/2500/os/c2500-i-l.103-9.bin
IOS121=software/2500/os/c2500-i-lx.121-18.bin
# The 9.14(5) image for the --uptime test: its clock words are 610,388.
IOS914=software/2500/igs-bfpx.914-5
# An 11.2 image for the --board model tests: it lists the Token Ring
# and ISDN BRI interfaces the board cookie advertises.
IOS112=software/2500/os/c2500-i-l.112-8.bin
# The 2511 IOS for the --board 2511 test: it counts the sixteen
# async lines the CD2430 UARTs provide.
IOS2511=software/2500/os/c2511-i-l.120-17.bin
# The EEPROM file is written as the router writes it: each run gets a fresh
# copy of the repo image, so tests neither change it nor affect each other.
NVRAM_SRC=nvram.bin
TMPDIR_T=$(mktemp -d)
trap 'rm -rf "$TMPDIR_T"' EXIT
NVRAM=$TMPDIR_T/nvram.bin
fresh_nvram() { [ -e "$NVRAM_SRC" ] && cp "$NVRAM_SRC" "$NVRAM"; }
fresh_nvram
pass=0 fail=0 skip=0

# Firmware-free MCI/UDP regressions, built with the emulator's compiler flags.
out=$(timeout 30 ./build/ags_mci_unit 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    echo "PASS ags-mci-unit"
    pass=$((pass + 1))
else
    echo "FAIL ags-mci-unit (exit $rc):"
    printf '%s\n' "$out" | sed 's/^/    /'
    fail=$((fail + 1))
fi

# Firmware-free AGS 8254 regressions (per-counter byte state, latch release,
# split loads), built with the emulator's compiler flags.
out=$(timeout 30 ./build/ags_timer_unit 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    echo "PASS ags-timer-unit"
    pass=$((pass + 1))
else
    echo "FAIL ags-timer-unit (exit $rc):"
    printf '%s\n' "$out" | sed 's/^/    /'
    fail=$((fail + 1))
fi

# Firmware-free CSC-E regressions (right-justified transmit, the CSR-driven
# interrupt line, the unconnected-backend case and the CSR reset), built with
# the emulator's compiler flags.
out=$(timeout 30 ./build/ags_csce_unit 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    echo "PASS ags-csce-unit"
    pass=$((pass + 1))
else
    echo "FAIL ags-csce-unit (exit $rc):"
    printf '%s\n' "$out" | sed 's/^/    /'
    fail=$((fail + 1))
fi

# Firmware-free S68562 AUX carrier regressions (DCD follows the AUX
# client, the DDCD latch and its interrupt, the DTR hang-up), built with the
# emulator's compiler flags.
out=$(timeout 30 ./build/ags_scc_unit 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    echo "PASS ags-scc-unit"
    pass=$((pass + 1))
else
    echo "FAIL ags-scc-unit (exit $rc):"
    printf '%s\n' "$out" | sed 's/^/    /'
    fail=$((fail + 1))
fi

# Firmware-free Cisco 4000 sysctl regressions (control/status registers read
# back what was written, reset to zero, the 1 MB shmem window wraps), built
# with the emulator's compiler flags.
out=$(timeout 30 ./build/c4000_sysctl_unit 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    echo "PASS c4000-sysctl-unit"
    pass=$((pass + 1))
else
    echo "FAIL c4000-sysctl-unit (exit $rc):"
    printf '%s\n' "$out" | sed 's/^/    /'
    fail=$((fail + 1))
fi

# Firmware-free Cisco 4000 EIM card regressions: the id-prom card type
# and version, the xx_csr1 interrupt vector, the level-3 vector provider
# returning that vector for a LANCE brought up through its own init, and reset.
out=$(timeout 30 ./build/c4000_eim_unit 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    echo "PASS c4000-eim-unit"
    pass=$((pass + 1))
else
    echo "FAIL c4000-eim-unit (exit $rc):"
    printf '%s\n' "$out" | sed 's/^/    /'
    fail=$((fail + 1))
fi

# run NAME MAX_CYCLES EXPECTED [extra emulator args...]
run() {
    name=$1 cycles=$2 expect=$3
    shift 3
    prev=-r
    for f in "$ROM" "$@"; do
        opt=$prev
        prev=$f
        case $opt in -r|-c|-n|-f) ;; *) continue ;; esac
        if [ ! -e "$f" ]; then
            echo "SKIP $name (missing $f)"
            skip=$((skip + 1))
            return
        fi
    done
    fresh_nvram
    start=$(date +%s)
    out=$($EMU -q -r "$ROM" --max-cycles "$cycles" --until "$expect" "$@" </dev/null 2>&1)
    rc=$?
    secs=$(( $(date +%s) - start ))
    if [ $rc -eq 0 ]; then
        echo "PASS $name (${secs}s)"
        pass=$((pass + 1))
    else
        echo "FAIL $name (exit $rc, ${secs}s); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
}

run rom-banner   50000000   "System Bootstrap, Version 4.14(9.1)"
run rom-memsize  100000000  "2500 processor with 6144 Kbytes of main memory" -c "$COOKIE" -n "$NVRAM"
run rom-16mb     500000000  "2500 processor with 16384 Kbytes of main memory" -m 16 -c "$COOKIE" -n "$NVRAM"
# The Cisco 3000: --c3000 sets the cookie's processor byte to 5; the ROM
# prints "3000 processor with" once the byte-wide 8254 at 0x02120000 answers
# and the separate 2 MB I/O memory at 0x04000000 is fitted (whatever -m).
run c3000-rom    100000000  "3000 processor with" --c3000 -m 8
run rxboot-prompt 3000000000 "Press RETURN to get started!" -c "$COOKIE" -n "$NVRAM"
run rxboot-flash-rw 3000000000 "8192K bytes of processor board System flash (Read/Write)" -c "$COOKIE" -n "$NVRAM"
run confreg-rommon 200000000 "$(printf 'main memory\r\n>')" --confreg 2100 -c "$COOKIE" -n "$NVRAM"
run ios-flash-id 2000000000 "8192K bytes of processor board System flash (Read ONLY)" \
    -c "$COOKIE" -n "$NVRAM" -f "$IOS103"
if [ -z "$QUICK" ]; then
    run ios-10.3.9   4000000000 "Press RETURN to get started!" \
        -c "$COOKIE" -n "$NVRAM" -f "$IOS103"
    # a fast timer makes Ethernet0 interrupt early: hung when its reg3 bit was wrong
    run ios-12.1-2514 8000000000 "initial configuration dialog?" --board 2514 -m 16 \
        --timer-div 1 --confreg 0x2142 -c "$COOKIE" -f "$IOS121"
    # no --cookie: built from the command line
    run cookie-from-cmdline 4000000000 "Processor board serial number 87654321" \
        --mac 0000.0c44.5566 --serial-number 87654321 --confreg 2102 -n "$NVRAM" -f "$IOS103"
    # raw Cisco image (no flash file header) needing two 8 MB flash SIMMs
    run ios-12.2-16mb-flash 10000000000 "16384K bytes of processor board System flash" \
        --board 2514 -m 16 --confreg 0x2102 -c "$COOKIE" -f software/2500/os/c2500-js-l.122-32.bin
    run confreg-ignore-config 4000000000 "initial configuration dialog?" \
        --confreg 0x2142 -c "$COOKIE" -n "$NVRAM" -f "$IOS103"
    # --board model tests: the cookie advertises a Token Ring (2502) or
    # BRI (2503) board and IOS lists the interfaces from it. No --cookie: the
    # board type comes from --board. Both chips are emulated;
    # without --token0/--bri0 the interfaces have no line and stay down.
    run board-2502 4000000000 "1 Token Ring/IEEE 802.5 interface" \
        --board 2502 -m 16 --confreg 0x2142 -n "$NVRAM" -f "$IOS112"
    run board-2503 4000000000 "1 ISDN Basic Rate interface" \
        --board 2503 -m 16 --confreg 0x2142 -n "$NVRAM" -f "$IOS112"
fi

# AGS: the 8.0(9) boot ROM prints its banner through the SCN68562 SCC console
AGS_ROM=software/ags/bl/ags-rom.bin
if [ -z "$QUICK" ] && [ -e "$AGS_ROM" ]; then
    out=$($EMU --platform ags -q -r "$AGS_ROM" --max-cycles 50000000 \
        --until "System Bootstrap, Version 4.1(4)" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS ags-banner"
        pass=$((pass + 1))
    else
        echo "FAIL ags-banner (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # --confreg reaches the ROM through the status register, which holds
    # the true confreg (the ROM inverts the halfword on read). The
    # diag bit (15) gates the memory-test progress messages, so confreg 0xA100
    # (diag=1) makes init print "Setting memory to all ones..."
    out=$($EMU --platform ags -q -r "$AGS_ROM" --confreg 0xA100 --max-cycles 50000000 \
        --until "Setting memory to all ones" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS ags-confreg"
        pass=$((pass + 1))
    else
        echo "FAIL ags-confreg (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # --ags-image maps a cdata system image at 0x01080000; the 8.0(9)
    # ROM's find_system probes that bank first, sees the 0xC0BE magic,
    # uncompresses the image into RAM and reports the load. confreg 0x2101
    # triggers the monitor's autoboot. The image is the
    # reconstructed odd EPROM half of the 8.0(9) GS2-S set (cdata archive,
    # compressed); the ROM's uncompress path is slow: the load report
    # appears after ~150M cycles.
    AGS_IMG=software/ags/os/ags-iz-l-80-9.bin
    if [ -e "$AGS_IMG" ]; then
        out=$($EMU --platform ags -q -r "$AGS_ROM" --ags-image "$AGS_IMG" --confreg 0x2101 \
            --max-cycles 300000000 --until "F1:" </dev/null 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-image"
            pass=$((pass + 1))
        else
            echo "FAIL ags-image (exit $rc); last output:"
            printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
    # The CSC-E Ethernet card is declared and configured with --card
    # (the AGS fits only declared cards). With an
    # NVRAM configuration holding an interface address, Boot Load finds a
    # usable interface, completes and clears its gate; network boot times out
    # and the ROM falls back to the PROM1 image, which reaches the IOS prompt.
    AGS_BOOT_ROM=software/ags/bl/bl.4.1-4.bin
    AGS_NVRAM_SRC=ags-nvram.bin
    if [ -e "$AGS_BOOT_ROM" ] && [ -e "$AGS_IMG" ] && [ -e "$AGS_NVRAM_SRC" ]; then
        AGS_NVRAM="$TMPDIR_T/ags_boot_nvram.bin"
        cp "$AGS_NVRAM_SRC" "$AGS_NVRAM"
        out=$($EMU --platform csc2 -q -r "$AGS_BOOT_ROM" --ags-image "$AGS_IMG" \
            --card nvram@0 --card csc-e@0,eth=none \
            --confreg 0x2104 --nvram "$AGS_NVRAM" --max-cycles 8000000000 \
            --until "Press RETURN to get started!" </dev/null 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-csce-boot"
            pass=$((pass + 1))
        else
            echo "FAIL ags-csce-boot (exit $rc); last output:"
            printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
    # The CSC-MCI controller passes its memory test and the interface reset
    # creates the serial interfaces, which GS 8.0(9) reports in the
    # startup banner ("1 MCI controller."; "2 Serial network interface.").
    # The reset runs at the end of controller init; it
    # enables the channel with MCI_CMD_STATUS/MCI_IF_ENABLE and logs
    # "failed to reset properly, code 0x8008" when the command is not
    # implemented, so the banner run must stay
    # free of that message. The data path is a later stage; with the
    # new unconfigured interfaces GS then prompts "For interface Serial 0 /
    # Enter Internet address", so the run stops at the banner rather than the
    # IOS prompt.
    if [ -e "$AGS_BOOT_ROM" ] && [ -e "$AGS_IMG" ] && [ -e "$AGS_NVRAM_SRC" ]; then
        AGS_NVRAM="$TMPDIR_T/ags_mci_nvram.bin"
        cp "$AGS_NVRAM_SRC" "$AGS_NVRAM"
        out=$($EMU --platform csc2 -q -r "$AGS_BOOT_ROM" --ags-image "$AGS_IMG" \
            --card nvram@0 --card csc-e@0,eth=none --card csc-mci@0 \
            --confreg 0x2104 --nvram "$AGS_NVRAM" --max-cycles 8000000000 \
            --until "2 Serial network interface" </dev/null 2>&1)
        rc=$?
        if [ $rc -eq 0 ] && printf '%s\n' "$out" | grep -q "1 MCI controller" \
            && ! printf '%s\n' "$out" | grep -q "failed to reset"; then
            echo "PASS ags-mci"
            pass=$((pass + 1))
        else
            echo "FAIL ags-mci (exit $rc); last output:"
            printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
    # board variant: csc4 (68EC040) runs the CSC2 ROM to the banner -- 68020
    # code is a subset of the 68040 instruction set and the ROM never enables
    # the cache (cacr stays 0)
    out=$($EMU --platform csc4 -q -r "$AGS_ROM" --max-cycles 50000000 \
        --until "System Bootstrap, Version 4.1(4)" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS ags-csc4-banner"
        pass=$((pass + 1))
    else
        echo "FAIL ags-csc4-banner (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # AGS memory parity, driven through the debug monitor: reproduce
    # the ROM self-test 'P' sequence. Write 0x55 to 0x2100 under even parity,
    # switch the control register to odd, read it back -- the stored parity
    # disagrees, so the read bus-errors and latches AGS_CTL_PARITY plus the
    # failing byte's AGS_CTL_PARITY0 lane bit (0x8800) in the control register. The
    # injected handler (bus-error vector 0x008 -> 0x2300) reads the control
    # register twice: D2 = the snapshot (0x8800, set), D3 = 0 (the read
    # cleared the status bits). Encodings:
    # movea.l #$2110000,A0 = 207c 0211 0000; move.w (A0),D2 = 3410;
    # move.w (A0),D3 = 3610; bra self = 60fe; move.b (A0),D0 = 1010.
    out=$(printf '%s\n' \
        'poke 0x2300 0x207c w' 'poke 0x2302 0x0211 w' 'poke 0x2304 0x0000 w' \
        'poke 0x2306 0x3410 w' 'poke 0x2308 0x3610 w' 'poke 0x230a 0x60fe w' \
        'poke 0x008 0x00002300 l' 'poke 0x2200 0x1010 w' \
        'poke 0x02110000 0x0008 w' 'poke 0x2100 0x55 b' \
        'poke 0x02110000 0x0000 w' \
        'set a0 0x2100' 'set pc 0x2200' 'b 230a' 'c' 'r' 'q' |
        $EMU --platform ags -d -v -r "$AGS_ROM" --max-cycles 100000 2>&1)
    parity_fail=0
    for pat in "parity error lanes 1 -> control 8800" \
               "bus error: read8 00002100" \
               "breakpoint at 0000230a" \
               "D2=00008800" "D3=00000000"; do
        printf '%s\n' "$out" | grep -q -- "$pat" || parity_fail=1
    done
    if [ $parity_fail -eq 0 ]; then
        echo "PASS ags-parity"
        pass=$((pass + 1))
    else
        echo "FAIL ags-parity; last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # A bus error while musashi writes the exception frame is a double
    # bus fault. The CPU must halt (exit 3, "CPU halted (double bus fault)"),
    # not recurse into a SIGSEGV. Ordinary bus-error delivery is unchanged
    # (ags-parity above still passes).
    out=$(printf 'poke 0x2200 0x1010 w\npoke 0x008 0x00002300 l\nset a0 0x02001000\nset a7 0x02002000\nset pc 0x2200\nc\nq\n' |
        $EMU --platform ags -d -r "$AGS_ROM" --max-cycles 100000 2>&1)
    rc=$?
    if [ $rc -eq 3 ] && printf '%s\n' "$out" | grep -q "CPU halted (double bus fault)"; then
        echo "PASS ags-berr-nested"
        pass=$((pass + 1))
    else
        echo "FAIL ags-berr-nested (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # On the AGS the idle search waits for the PROM1 system image when
    # the confreg boot field is 1 or above, and treats the ROM monitor as the
    # final system when the boot field is 0 (no --confreg means confreg
    # 0xffff, no autoboot). The search never runs here (--max-cycles 1, -d),
    # so "info" reports the state idle_reset prepared from the confreg.
    out=$(printf 'info\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --idle on --max-cycles 1 \
            --confreg 0x2101 2>&1)
    idle_fail=0
    printf '%s\n' "$out" | grep -q "for the system image to start" || idle_fail=1
    out=$(printf 'info\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --idle on --max-cycles 1 \
            --confreg 0x2100 2>&1)
    printf '%s\n' "$out" | grep -q "for the system image to start" && idle_fail=1
    if [ $idle_fail -eq 0 ]; then
        echo "PASS ags-idle-confreg"
        pass=$((pass + 1))
    else
        echo "FAIL ags-idle-confreg; last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # Search ends for every range and rejects a malformed pattern.
    # The old loop bound (a + patlen <= end) wrapped at the top of the
    # address space and never ended; "abc" took one digit but stepped two,
    # past the string's end. The match at 0x2200 is also the range's last
    # start address (2202 - 2), so the bound must include it.
    out=$(printf '%s\n' \
        'poke 0x2200 0xabcd w' \
        'search 2200 2202 abcd' \
        'search fffffff0 ffffffff abcd' \
        'search 0 1000 abc' \
        'q' |
        timeout -k 2 20 $EMU --platform ags -q -d -r "$AGS_ROM" \
            --max-cycles 100000 2>&1)
    rc=$?
    search_fail=0
    [ $rc -eq 0 ] || search_fail=1
    [ "$(printf '%s\n' "$out" | grep -c '1 hit in')" -eq 1 ] || search_fail=1
    [ "$(printf '%s\n' "$out" | grep -c '0 hits in')" -eq 1 ] || search_fail=1
    [ "$(printf '%s\n' "$out" | grep -c 'bad pattern')" -eq 1 ] || search_fail=1
    if [ $search_fail -eq 0 ]; then
        echo "PASS ags-monitor-search"
        pass=$((pass + 1))
    else
        echo "FAIL ags-monitor-search; last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # AGS Multibus NVRAM card (declared with --card nvram@0):
    # it responds at 0x020B0000 and, backed by --nvram, its contents survive a
    # restart. (During an IOS boot the card is the one Multibus memory slot
    # that does *not* bus-error -- the empty slots 0x0200/0800/0900/0a00 do --
    # so the IOS sizes it; the end-to-end "IOS config survives" check is gated
    # on the IOS booting.) Here the card + file persistence
    # are exercised through the debug monitor.
    NVF="$TMPDIR_T/ags_nvram.bin"
    rm -f "$NVF"
    printf 'poke 0x020B0000 0xBEEF w\npoke 0x020B0002 0xCAFE w\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --card nvram@0 \
            --nvram "$NVF" --max-cycles 1 >/dev/null 2>&1
    out=$(printf 'x 0x020B0000 4\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --card nvram@0 \
            --nvram "$NVF" --max-cycles 1 2>&1)
    if printf '%s\n' "$out" | grep -q "beefcafe"; then
        echo "PASS ags-nvram"
        pass=$((pass + 1))
    else
        echo "FAIL ags-nvram; NVRAM contents did not persist:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
fi

# Cisco 4000: the monitor ROM passes the main-memory parity
# test (the bus RAM path models it) and the shared-memory one (the shmem
# window models it), then prints "No system proms present" -- no system
# image is fitted yet. That message is the acceptance criterion. The
# monitor then retries the bootfile and restarts itself; the test stops at
# the first message. Note the monitor's system-image scan covers the whole
# 16 MB EPROM window and the part past the ROM reads as zero, so the
# message takes ~670M cycles to reach. SKIP without ROM.
C4000_ROM=software/4000/rom.bin
if [ -e "$C4000_ROM" ]; then
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" --max-cycles 750000000 \
        --until "No system proms present" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS c4000-boot"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-boot (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-boot (missing $C4000_ROM)"
    skip=$((skip + 1))
fi

# Cisco 4000 warm reset: a watchdog reset keeps RAM and the parity
# bits -- odd after the first boot's writes -- but CONTROL resets to even,
# and musashi's reset vector fetch reads address 0/4 from that RAM. The
# fetch must bypass the parity model (the real machine fetches vectors from
# the boot EPROM), or the stale odd bits latch PERR lanes and the next boot
# fails the reset check (error 3). The --until console watch stops the first
# time the ROM prints "No system proms present" -- after both parity tests
# of the first boot -- and is one-shot, so the monitor can resume past it;
# reload 8254 counter 0 (watchdog, 4 ticks) there so the reset fires as the
# ROM restarts itself. The message prints twice per boot (the EXC_RESET case
# and the failed bootfile attempt), so one full boot cycle after the reset
# shows two messages after the watchdog-expiry warning (the reset -- the
# ROM's own restarts do not expire the timer, so exactly one warning). The
# stop is the console watch, not a ROM address, so the test survives a ROM
# rebuild. The budget covers two boot scans (~750M each, as c4000-boot);
# the second message of a boot lands below 1.4B, leaving margin at 1.5B.
# Without the bypass the next boot dies at error 3 and no message follows
# the reset. Exit 2 = the cycle limit, the designed stop.
if [ -e "$C4000_ROM" ]; then
    out=$(printf 'c\npoke 02120000 04 b\npoke 02120000 00 b\nc\n' |
        $EMU --platform c4000 --watchdog -d -r "$C4000_ROM" \
            --until "No system proms present" --max-cycles 1500000000 2>&1)
    rc=$?
    n_wd=$(printf '%s\n' "$out" | grep -c "watchdog expired")
    n_after=$(printf '%s\n' "$out" | sed -n '/watchdog expired/,$p' | grep -c "No system proms present")
    if [ $rc -eq 2 ] && [ "$n_wd" -eq 1 ] && [ "$n_after" -ge 2 ]; then
        echo "PASS c4000-warm-reset"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-warm-reset (exit $rc, watchdog $n_wd, msgs after reset $n_after); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-warm-reset (missing $C4000_ROM)"
    skip=$((skip + 1))
fi

# Cisco 4000 system image: --c4000-image fabricates a PROM1 EPROM block
# at 0x01020000 -- a relocation header (magic 0xB0EE, load address 0x12000), a
# cdata/cload pair (magic 0xABCD, one load structure) and the file -- so the
# monitor's system-image scan finds it and the boot loader unpacks
# it to the image's load address. The monitor then prints the image's F3
# text/data/bss sizes, read from the file header, and the stub starts.
# confreg 0x0101 selects "boot default system software". The expected sizes
# are the ones in the header of software/4000/c4000-i-mz.112-9.2. The
# block's cdata checksum is the monitor's sum over the file, so boot no
# longer prints "Checksum mismatch: calculated ..., stored 0x0"; PASS also
# requires that message to be absent. SKIP when the ROM or the image is
# missing.
C4000_IMG=software/4000/c4000-i-mz.112-9.2
if [ -e "$C4000_ROM" ] && [ -e "$C4000_IMG" ]; then
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" --c4000-image "$C4000_IMG" \
        --confreg 0x0101 --max-cycles 750000000 \
        --until "F3: 8852+2011034+165008 at 0x12000" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ] && ! printf '%s' "$out" | grep -q "Checksum mismatch"; then
        echo "PASS c4000-image-load"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-image-load (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-image-load (missing $C4000_ROM or $C4000_IMG)"
    skip=$((skip + 1))
fi

# Cisco 4000 IOS boot: with the board cookie at 0x02110040 and the flash
# window reading 0, IOS 11.2 decompresses, initialises and reaches the system
# configuration dialog. The dialog only triggers by itself when the config
# register's no-config bit is set (0x0040), so this uses confreg
# 0x0141 -- the 0x0101 image boot stops at "Press RETURN to get
# started!". Reaching the dialog takes ~1.3B cycles (the self-decompression
# alone is ~1B), hence the large budget. A fresh scratch NVRAM keeps the config
# empty so the dialog is offered. SKIP when the ROM or the image is missing.
if [ -e "$C4000_ROM" ] && [ -e "$C4000_IMG" ]; then
    NVF="$TMPDIR_T/c4000-ios-nvram.bin"
    rm -f "$NVF"
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" --c4000-image "$C4000_IMG" \
        --confreg 0x0141 -n "$NVF" --max-cycles 2500000000 \
        --until "initial configuration dialog" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS c4000-ios-boot"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-ios-boot (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-ios-boot (missing $C4000_ROM or $C4000_IMG)"
    skip=$((skip + 1))
fi

# Cisco 4000 EIM Ethernet card: --nim eim@0,eth=none fits a single-port
# LANCE card in slot 0. Its id-prom reports the single-Ethernet type (0x08), so
# the interface scan creates one Ethernet interface and the boot banner
# counts it. eth=none is enough: the interface is enumerated at init, before any
# carrier is needed. SKIP without the ROM or the image.
if [ -e "$C4000_ROM" ] && [ -e "$C4000_IMG" ]; then
    NVF="$TMPDIR_T/c4000-eim-nvram.bin"
    rm -f "$NVF"
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" --c4000-image "$C4000_IMG" \
        --confreg 0x0141 -n "$NVF" --nim eim@0,eth=none --max-cycles 2500000000 \
        --until "1 Ethernet/IEEE 802.3 interface" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ] && printf '%s' "$out" |
       grep -q "1 Ethernet/IEEE 802.3 interface"; then
        echo "PASS c4000-ios-eim"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-ios-eim (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-ios-eim (missing $C4000_ROM or $C4000_IMG)"
    skip=$((skip + 1))
fi

# Cisco 4000 IOS 12.1 normal boot (confreg 0x2102, -m 32): the 4000's NVRAM
# driver stores configuration bytes and reads them back without polling for
# write completion, so the X28C256 write-cycle model would hand IOS the
# data-polling status of the header it just wrote and the boot crashed
# in a bcopy. With immediate NVRAM writes (c4000 only) the 12.1 image
# decompresses and normal-boots to "Press RETURN to get started!". (The setup
# dialog itself needs the no-config bit 0x40, which the 0x2102 normal-boot
# path -- the one that crashed -- does not set; the 11.2 test above uses 0x0141
# to reach it.) The image needs -m 32 and its self-decompression alone exceeds
# 2B cycles, hence the large budget. The boot banner must also report the
# 4000's 128 KB configuration NVRAM ("128K bytes of non-volatile configuration
# memory."): the 4000 sizes the region by bus error, so a 32 KB part is
# mis-reported as "33K" and IOS faults writing the configuration past 0x8000.
# The sizing line is printed before "Press RETURN", so this costs no extra
# cycles. SKIP without ROM or image.
C4000_IMG121=software/4000/c4000-js56i-mz.121-9.bin
if [ -e "$C4000_ROM" ] && [ -e "$C4000_IMG121" ]; then
    NVF="$TMPDIR_T/c4000-ios-121-nvram.bin"
    rm -f "$NVF"
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" --c4000-image "$C4000_IMG121" \
        --confreg 0x2102 -m 32 -n "$NVF" --max-cycles 16000000000 \
        --until "Press RETURN to get started!" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ] && printf '%s' "$out" |
       grep -q "128K bytes of non-volatile configuration memory"; then
        echo "PASS c4000-ios-121-boot"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-ios-121-boot (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-ios-121-boot (missing $C4000_ROM or $C4000_IMG121)"
    skip=$((skip + 1))
fi

# Cisco 4000 NVRAM 128 KB (bus path): the configuration chip is 128 KB,
# 0x02000000-0x0201FFFF (c4000-ios-121-boot asserts the size IOS reports).
# IOS's own "write memory" cannot be scripted here: both the 11.2 and 12.1
# images stall just before the interactive prompt in the emulator (a
# pre-existing boot limitation -- no test in this suite gets IOS past the
# banner), unrelated to the NVRAM. So the bus path is exercised directly:
# the monitor's poke goes through bus_write, and a byte at the offset a 32 KB
# part faulted on (0x83fe, where 12.1's write memory crashed) plus the chip's
# last byte must write, read back and -- the -n file is the chip -- survive a
# restart. A short (old 32 KB) file loads with the rest erased; nvram_open
# warns and pads the file to 128 KB. SKIP without the ROM.
if [ -e "$C4000_ROM" ]; then
    NVF="$TMPDIR_T/c4000-nvram128.bin"
    rm -f "$NVF"
    out=$(printf 'poke 0x020083fe 0x5a b\npoke 0x0201ffff 0xa5 b\nx 0x020083fe 1\nx 0x0201ffff 1\nq\n' |
        $EMU --platform c4000 -q -d -r "$C4000_ROM" -n "$NVF" 2>&1)
    nv128_ok=1
    printf '%s\n' "$out" | grep -q "bus error" && nv128_ok=0
    printf '%s\n' "$out" | grep -q "020083fe  5a" || nv128_ok=0
    printf '%s\n' "$out" | grep -q "0201ffff  a5" || nv128_ok=0
    [ "$(wc -c < "$NVF")" -eq 131072 ] || nv128_ok=0
    # restart: reload the file; the bytes must still be there
    out=$(printf 'x 0x020083fe 1\nx 0x0201ffff 1\nq\n' |
        $EMU --platform c4000 -q -d -r "$C4000_ROM" -n "$NVF" 2>&1)
    printf '%s\n' "$out" | grep -q "020083fe  5a" || nv128_ok=0
    printf '%s\n' "$out" | grep -q "0201ffff  a5" || nv128_ok=0
    if [ $nv128_ok -eq 1 ]; then
        echo "PASS c4000-nvram-128k"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-nvram-128k; last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -10 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-nvram-128k (missing $C4000_ROM)"
    skip=$((skip + 1))
fi

# Cisco 4000 32 MB (-m 32): main RAM plus the 16 MB expansion bank at
# 0x05000000 (rev-2 hardware). The monitor's sizing probe writes and reads
# the expansion window and must report 0x2000000 bytes;
# with the default 16 MB the same line reads 0x1000000. The sizing line is
# only printed with the diagnostic confreg bit (0xA102) and appears within
# the first million cycles, so a small budget suffices. SKIP without ROM.
if [ -e "$C4000_ROM" ]; then
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" -m 32 --confreg 0xA102 \
        --max-cycles 30000000 \
        --until "Sizing memory...0x2000000 bytes" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS c4000-ram-32"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-ram-32 (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-ram-32 (missing $C4000_ROM)"
    skip=$((skip + 1))
fi

# Cisco 4000 system flash: the 2500's flash model is fitted at
# 0x03000000, so IOS identifies the chip -- no "chip id 0x0 unknown" -- and
# sizes the bank to the fitted 4 MB (4096K, not the whole 16 MB window:
# bus.c faults past flash_size() so the sizing probe stops), Read/Write
# (the chip is known and the VPP bit echoes). Boot the 11.2 image and stop at
# the flash line. SKIP without ROM or image.
if [ -e "$C4000_ROM" ] && [ -e "$C4000_IMG" ]; then
    NVF="$TMPDIR_T/c4000-flash-nvram.bin"
    rm -f "$NVF"
    out=$($EMU --platform c4000 -q -r "$C4000_ROM" --c4000-image "$C4000_IMG" \
        --confreg 0x0141 -n "$NVF" --max-cycles 2500000000 \
        --until "System flash (Read/Write)" </dev/null 2>&1)
    rc=$?
    if [ $rc -eq 0 ] && printf '%s' "$out" |
       grep -q "4096K bytes of processor board System flash (Read/Write)"; then
        echo "PASS c4000-flash"
        pass=$((pass + 1))
    else
        echo "FAIL c4000-flash (exit $rc); last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
else
    echo "SKIP c4000-flash (missing $C4000_ROM or $C4000_IMG)"
    skip=$((skip + 1))
fi

# Cisco 4000 Ethernet end-to-end: two c4000 routers with an EIM each,
# joined EIM-to-EIM over a direct UDP link (no udpswitch). Each boots the 11.2
# image from a fresh NVRAM with confreg 0x0141, a distinct --mac (the board
# cookie's Ethernet address, so the two do not collide), declines the setup
# dialog over its telnet console, configures Ethernet0 and pings the peer; the
# test passes when both ping both ways at 80 percent or better (the first probe
# is lost to ARP). Slow -- two full IOS boots -- so a long timeout. SKIP
# without the ROM or the image, or python3.
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP c4000-etherpair (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$C4000_ROM" ] || [ ! -e "$C4000_IMG" ]; then
        echo "SKIP c4000-etherpair (missing $C4000_ROM or $C4000_IMG)"
        skip=$((skip + 1))
    else
        out=$(timeout -k 10s 1100s python3 tests/c4000_etherpair.py \
            "$EMU" "$C4000_ROM" "$C4000_IMG" 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS c4000-etherpair"
            pass=$((pass + 1))
        else
            echo "FAIL c4000-etherpair (exit $rc); last output:"
            printf '%s\n' "$out" | tr -d '\r' | tail -15 | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
fi

# AGS board version through a bitfield read: the AGS ROM reads the board
# version with bfextu on byte 0x02110103 -- the version:2 bitfield of the
# board status register -- and Musashi issues that as a 32-bit read at an
# odd address.
# bus_read splits such a read into bytes; bytes past the end of the region
# read as zero. The image below does exactly that read, stores d0 at 0x100
# and loops; its reset vectors are SSP 0x1000 and PC 0x01000008. csc2, csc3
# and csc4 must report version 0, 1 and 2. No firmware is needed, so this
# runs even under QUICK.
BF_IMAGE="$TMPDIR_T/ags-bitfield.bin"
{
    printf '\000\000\020\000\001\000\000\010\351\371\001\102\002\021\001\003\043\300\000\000\001\000\140\376'
    head -c 4072 /dev/zero
} > "$BF_IMAGE"
bf_fail=0
for spec in csc2:00000000 csc3:00000001 csc4:00000002; do
    board=${spec%%:*} want=${spec#*:}
    out=$($EMU --platform "$board" -r "$BF_IMAGE" --rom-scrambled no \
        --max-cycles 100000 --dump 0x100:4 </dev/null 2>&1)
    got=$(printf '%s\n' "$out" | sed -n 's/^00000100  \([0-9a-f]\{8\}\).*/\1/p')
    if [ "$got" != "$want" ]; then
        echo "  ags-status-bitfield: $board read ${got:-<nothing>}, want $want"
        bf_fail=1
    fi
done
if [ $bf_fail -eq 0 ]; then
    echo "PASS ags-status-bitfield"
    pass=$((pass + 1))
else
    echo "FAIL ags-status-bitfield (see above)"
    fail=$((fail + 1))
fi

# Mixed serial controllers: real C2501 HD64570 <-> CSC/2 CSC-MCI HDLC/IP.
# Use the current image layout, not only the legacy aliases used below.
if [ -z "$QUICK" ]; then
    AGS_SERIAL_IOS=software/2500/os/c2500-i-l-10.3-9.bin
    AGS_SERIAL_ROM=software/ags/bl/bl.4.1-4.bin
    AGS_SERIAL_IMG=software/ags/os/ags-iz-l-80-9.bin
    missing=
    for image in "$ROM" "$COOKIE" "$AGS_SERIAL_IOS" "$AGS_SERIAL_ROM" "$AGS_SERIAL_IMG"; do
        if [ ! -e "$image" ]; then
            missing=$image
            break
        fi
    done
    if ! command -v python3 >/dev/null; then
        echo "SKIP ags-serial-pair (missing python3)"
        skip=$((skip + 1))
    elif [ -n "$missing" ]; then
        echo "SKIP ags-serial-pair (missing $missing)"
        skip=$((skip + 1))
    else
        out=$(timeout -k 10s 650s python3 -I tests/ags_serialpair.py "$EMU" \
            "$ROM" "$COOKIE" "$AGS_SERIAL_IOS" "$AGS_SERIAL_ROM" "$AGS_SERIAL_IMG" 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-serial-pair"
            pass=$((pass + 1))
        else
            echo "FAIL ags-serial-pair (exit $rc):"
            printf '%s\n' "$out" | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
fi

# AGS AUX data path: GS 8.0(9) line 1 (AUX, SCC channel B) carries
# bytes both ways with a --aux TCP client. The console opens the reverse
# connection (telnet 172.16.1.1 2001, which GS maps to line 1), then a
# FROMAUX marker (console -> client) and a TOAUX marker (client -> console)
# must each arrive at the other end. Slow (full GS boot), so QUICK skips it.
if [ -z "$QUICK" ]; then
    AGS_AUX_ROM=software/ags/bl/bl.4.1-4.bin
    AGS_AUX_IMG=software/ags/os/ags-iz-l-80-9.bin
    missing=
    for image in "$AGS_AUX_ROM" "$AGS_AUX_IMG"; do
        if [ ! -e "$image" ]; then
            missing=$image
            break
        fi
    done
    if ! command -v python3 >/dev/null; then
        echo "SKIP ags-aux (missing python3)"
        skip=$((skip + 1))
    elif [ -n "$missing" ]; then
        echo "SKIP ags-aux (missing $missing)"
        skip=$((skip + 1))
    else
        out=$(timeout -k 10s 500s python3 -I tests/ags_aux.py "$EMU" \
            "$AGS_AUX_ROM" "$AGS_AUX_IMG" 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-aux"
            pass=$((pass + 1))
        else
            echo "FAIL ags-aux (exit $rc):"
            printf '%s\n' "$out" | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
fi

# AGS CSC-E Ethernet end-to-end: GS 8.0(9) with Ethernet 0 on a
# UDP backend; a host peer ARP-resolves it and pings it (56 and 1400 bytes), a
# ping to a foreign MAC is dropped by the card's address filter, and --decnet
# additionally checks multicast reception and the DECnet station-address change.
# Slow (full GS boot), so QUICK skips them.
if [ -z "$QUICK" ]; then
    AGS_ETHER_ROM=software/ags/bl/bl.4.1-4.bin
    AGS_ETHER_IMG=software/ags/os/ags-iz-l-80-9.bin
    missing=
    for image in "$AGS_ETHER_ROM" "$AGS_ETHER_IMG"; do
        if [ ! -e "$image" ]; then
            missing=$image
            break
        fi
    done
    if ! command -v python3 >/dev/null; then
        echo "SKIP ags-ethernet (missing python3)"
        skip=$((skip + 1))
        echo "SKIP ags-ethernet-decnet (missing python3)"
        skip=$((skip + 1))
    elif [ -n "$missing" ]; then
        echo "SKIP ags-ethernet (missing $missing)"
        skip=$((skip + 1))
        echo "SKIP ags-ethernet-decnet (missing $missing)"
        skip=$((skip + 1))
    else
        out=$(timeout -k 10s 400s python3 -I tests/ags_ethernet.py "$EMU" \
            "$AGS_ETHER_ROM" "$AGS_ETHER_IMG" 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-ethernet"
            pass=$((pass + 1))
        else
            echo "FAIL ags-ethernet (exit $rc):"
            printf '%s\n' "$out" | sed 's/^/    /'
            fail=$((fail + 1))
        fi
        out=$(timeout -k 10s 400s python3 -I tests/ags_ethernet.py "$EMU" \
            "$AGS_ETHER_ROM" "$AGS_ETHER_IMG" --decnet 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-ethernet-decnet"
            pass=$((pass + 1))
        else
            echo "FAIL ags-ethernet-decnet (exit $rc):"
            printf '%s\n' "$out" | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
fi

# The same test on Ethernet port e0 of a CSC-MCI: GS 8.0(9) on the CSC/2, and
# IOS 11.2 built from source on the CSC/3 and CSC/4 (it has no CSC-E driver).
# CISCO_IOS_BUILD is the build directory of the cisco-ios repository.
if [ -z "$QUICK" ]; then
    CISCO_IOS_BUILD=${CISCO_IOS_BUILD:-$HOME/src/cisco-ios/build}
    for spec in "ags-mci-ethernet|software/ags/bl/bl.4.1-4.bin|software/ags/os/ags-iz-l-80-9.bin|--decnet" \
        "ags-mci-ethernet-csc3|$CISCO_IOS_BUILD/roms/CSC3/rom.bin|$CISCO_IOS_BUILD/roms/AGS-ios/rom.bin|--platform csc3 --warm-up" \
        "ags-mci-ethernet-csc4|$CISCO_IOS_BUILD/roms/CSC4/rom.bin|$CISCO_IOS_BUILD/roms/AGS-ios/rom.bin|--platform csc4 --warm-up"; do
        IFS='|' read -r name rom img opts <<EOF
$spec
EOF
        if ! command -v python3 >/dev/null; then
            echo "SKIP $name (missing python3)"
            skip=$((skip + 1))
        elif [ ! -e "$rom" ] || [ ! -e "$img" ]; then
            echo "SKIP $name (missing $rom or $img)"
            skip=$((skip + 1))
        else
            # shellcheck disable=SC2086 # opts is a word list
            out=$(timeout -k 10s 400s python3 -I tests/ags_ethernet.py "$EMU" \
                "$rom" "$img" --mci $opts 2>&1)
            rc=$?
            if [ $rc -eq 0 ]; then
                echo "PASS $name"
                pass=$((pass + 1))
            else
                echo "FAIL $name (exit $rc):"
                printf '%s\n' "$out" | sed 's/^/    /'
                fail=$((fail + 1))
            fi
        fi
    done
fi

# AGS CSC-E two-router Ethernet pair: two emulated AGS routers, each
# with a CSC-E card, joined CSC-E-to-CSC-E over a direct UDP link (no
# udpswitch). Both boot GS 8.0(9), ping each other both ways before and after
# DECnet is configured (nodes 1.3 and 1.4), and each `show decnet route` must
# list the neighbour through Ethernet0. Slow (two full GS boots), so QUICK
# skips it.
if [ -z "$QUICK" ]; then
    AGS_ETHER_ROM=software/ags/bl/bl.4.1-4.bin
    AGS_ETHER_IMG=software/ags/os/ags-iz-l-80-9.bin
    missing=
    for image in "$AGS_ETHER_ROM" "$AGS_ETHER_IMG"; do
        if [ ! -e "$image" ]; then
            missing=$image
            break
        fi
    done
    if ! command -v python3 >/dev/null; then
        echo "SKIP ags-ethernet-pair (missing python3)"
        skip=$((skip + 1))
    elif [ -n "$missing" ]; then
        echo "SKIP ags-ethernet-pair (missing $missing)"
        skip=$((skip + 1))
    else
        out=$(timeout -k 10s 600s python3 -I tests/ags_etherpair.py "$EMU" \
            "$AGS_ETHER_ROM" "$AGS_ETHER_IMG" 2>&1)
        rc=$?
        if [ $rc -eq 0 ]; then
            echo "PASS ags-ethernet-pair"
            pass=$((pass + 1))
        else
            echo "FAIL ags-ethernet-pair (exit $rc):"
            printf '%s\n' "$out" | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    fi
fi

# The modular AGS command line. Invalid forms must be rejected (exit 1)
# before the machine starts; valid forms boot; an empty cage bus-errors the
# card slots and fitted cards answer there. Fast enough to run without QUICK.
if [ -e "$AGS_ROM" ]; then
    cli_fail=0
    cli_bad() {   # the whole command line must be rejected with exit 1
        $EMU -q -r "$AGS_ROM" --max-cycles 1 "$@" </dev/null >/dev/null 2>&1
        rc=$?
        if [ $rc -ne 1 ]; then
            echo "  ags-card-cli: not rejected (exit $rc): $*"
            cli_fail=1
        fi
    }
    cli_good() {  # the whole command line must start and stop cleanly
        $EMU -q -r "$AGS_ROM" --max-cycles 1 "$@" </dev/null >/dev/null 2>&1
        rc=$?
        if [ $rc -ne 0 ]; then
            echo "  ags-card-cli: not accepted (exit $rc): $*"
            cli_fail=1
        fi
    }
    cli_bad --platform csc1                               # 68000, not supported yet
    cli_bad --platform ags --card csc-e@5                      # slot out of range
    cli_bad --platform ags --card csc-e@-1                     # not decimal
    cli_bad --platform ags --card nvram@1                      # nvram has one slot
    cli_bad --platform ags --card foo@0                        # unknown model
    cli_bad --platform ags --card csc-e@0 --card csc-e@0       # duplicate card
    cli_bad --platform ags --card ,eth=none                    # model required
    cli_good --platform ags --card csc-e@0 --nvram "$TMPDIR_T/cli-nvram.bin"  # --nvram fits the card
    cli_bad --platform ags --card csc-e@0,eth=tap:tap0         # CSC-E: none or udp: only
    cli_bad --platform ags --card nvram@0,eth=none             # nvram has no ports
    cli_bad --platform ags --card nvram@0,mac=02:00:00:00:00:02  # nvram has no ports
    cli_bad --platform ags --mac 02:00:00:00:00:02             # bare --mac on the AGS
    cli_bad --platform ags --card csc-e@0,mac=02:00:00:00:00:02,mac=02:00:00:00:00:03  # mac repeated
    cli_bad --platform ags --card csc-e@0,mac=02:00:00:00:00:02 \
        --card csc-e@1,mac=02:00:00:00:00:02                   # duplicate MAC address
    cli_bad --platform ags --eth0 none                             # fixed port
    cli_bad --platform ags --serial0 udp:1:2:3                     # fixed port
    cli_bad --platform c2500 --card csc-e@0                        # AGS-only option
    cli_bad --platform c2500 --mac csc-e@0/0=02:00:00:00:00:02     # qualified --mac
    cli_good --platform ags --card nvram@0 --card csc-e@0,eth=none
    cli_good --platform ags --card csc-e@0,eth=none                # fits and configures
    cli_good --platform ags --card csc-e@0,mac=02:00:00:00:00:05
    cli_good --platform ags --card CSC-E@0                         # names case-insensitive
    cli_good --platform ags --card csc-e@3,mac=02:00:00:00:03:07
    # csc-mci Ethernet ports: e0/e1, with mac= for e0 and the next address for e1
    cli_good --platform ags --card csc-mci@0,e0=none
    cli_good --platform ags --card csc-mci@7,s0=none,mac=02:00:00:00:00:05,e1=none
    cli_bad --platform ags --card csc-mci@0,e2=none
    cli_bad --platform ags --card csc-mci@0,e0=tap:tap0
    cli_bad --platform ags --card csc-mci@0,mac=02:00:00:00:00:05  # no Ethernet port
    cli_bad --platform ags --card csc-mci@0,e0=none,mac=02:00:00:00:00:01 \
        --card csc-e@0,mac=02:00:00:00:00:02                   # duplicate of e1
    # --aux tcp:PORT is the AGS AUX listener. tcp:0 starts (the kernel
    # picks the port); a bad spec or the 2500 platform is rejected (exit 1).
    cli_good --platform ags --aux tcp:0
    cli_bad --platform ags --aux tcp:x
    cli_bad --platform ags --aux udp:1:h:2
    cli_bad --platform c2500 --aux tcp:0
    # --ethernet and --serial are removed and a qualified --mac is gone;
    # each must be rejected with exit 1 and point at --card.
    for opt in "--ethernet csc-e@0/0=none" "--serial csc-mci@0/0=none" \
               "--mac csc-e@0/0=02:00:00:00:00:02"; do
        out=$($EMU -q -r "$AGS_ROM" --max-cycles 1 --platform ags $opt \
            </dev/null 2>&1)
        rc=$?
        [ $rc -eq 1 ] || { echo "  ags-card-cli: not rejected (exit $rc): $opt"; cli_fail=1; }
        printf '%s\n' "$out" | grep -q -- "--card" ||
            { echo "  ags-card-cli: rejection does not name --card: $opt"; cli_fail=1; }
    done
    # A full cage fits at once -- 5 CSC-E + 8 CSC-MCI + NVRAM = 14 cards.
    cli_good --platform ags --card nvram@0 \
        --card csc-e@0 --card csc-e@1 --card csc-e@2 --card csc-e@3 --card csc-e@4 \
        --card csc-mci@0 --card csc-mci@1 --card csc-mci@2 --card csc-mci@3 \
        --card csc-mci@4 --card csc-mci@5 --card csc-mci@6 --card csc-mci@7
    # an empty cage bus-errors the card slots; fitted cards answer there
    out=$(printf 'poke 0x02102000 0x34 w\npoke 0x020B0000 0xbeef w\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --max-cycles 1 2>&1)
    printf '%s\n' "$out" | grep -q "bus error at 02102000" || cli_fail=1
    printf '%s\n' "$out" | grep -q "bus error at 020b0000" || cli_fail=1
    out=$(printf 'poke 0x02102000 0x34 w\npoke 0x020B0000 0xbeef w\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --max-cycles 1 \
            --card nvram@0 --card csc-e@0 2>&1)
    printf '%s\n' "$out" | grep -q "bus error" && cli_fail=1
    if [ $cli_fail -eq 0 ]; then
        echo "PASS ags-card-cli"
        pass=$((pass + 1))
    else
        echo "FAIL ags-card-cli (see above)"
        fail=$((fail + 1))
    fi
    # The monitor link command changes a fitted AGS card's cable while
    # the machine runs; a successful link prints the port list. A slot that is
    # not fitted, a port name the card does not have, and tap: are all refused.
    link_fail=0
    out=$(printf 'link csc-mci@0/s1 udp:0:127.0.0.1:9\nlink csc-mci@0/s1 none\nlink csc-mci@5/s0 none\nlink csc-mci@0/eth none\nlink csc-e@0/eth tap:x\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --max-cycles 100000 \
            --card csc-mci@0 --card csc-e@0 2>&1)
    printf '%s\n' "$out" | grep -q 'csc-mci@0/s1.*CSC-MCI: udp' ||
        { echo "  ags-link: udp backend not shown for csc-mci@0/s1"; link_fail=1; }
    printf '%s\n' "$out" | grep -q 'csc-mci@0/s1.*CSC-MCI: not connected' ||
        { echo "  ags-link: none backend not shown for csc-mci@0/s1"; link_fail=1; }
    printf '%s\n' "$out" | grep -q "no such port 'csc-mci@5/s0'" ||
        { echo "  ags-link: unfitted slot not refused"; link_fail=1; }
    printf '%s\n' "$out" | grep -q "no such port 'csc-mci@0/eth'" ||
        { echo "  ags-link: wrong port name not refused"; link_fail=1; }
    printf '%s\n' "$out" | grep -q 'not tap:' ||
        { echo "  ags-link: tap: not refused"; link_fail=1; }
    if [ $link_fail -eq 0 ]; then
        echo "PASS ags-link"
        pass=$((pass + 1))
    else
        echo "FAIL ags-link (see above)"
        fail=$((fail + 1))
    fi
    # --card MODEL[@SLOT][,KEY=VALUE]... fits a card and configures it in
    # one option. SLOT may be omitted, taking the lowest free slot of that
    # model; each KEY=VALUE part sets a port's backend (a port name: eth for
    # csc-e, s0/s1 for csc-mci) or a csc-e's mac. The malformed forms and a
    # sixth csc-e (no free slot) are refused. cli_bad/cli_good above name
    # ags-card-cli, so this test carries its own helpers.
    keys_fail=0
    keys_good() {  # the whole command line must start and stop cleanly
        $EMU -q -r "$AGS_ROM" --max-cycles 1 "$@" </dev/null >/dev/null 2>&1
        rc=$?
        if [ $rc -ne 0 ]; then
            echo "  ags-card-keys: not accepted (exit $rc): $*"
            keys_fail=1
        fi
    }
    keys_bad() {   # the whole command line must be rejected with exit 1
        $EMU -q -r "$AGS_ROM" --max-cycles 1 "$@" </dev/null >/dev/null 2>&1
        rc=$?
        if [ $rc -ne 1 ]; then
            echo "  ags-card-keys: not rejected (exit $rc): $*"
            keys_fail=1
        fi
    }
    keys_good --platform ags --card nvram
    keys_good --platform ags --card csc-e,eth=none,mac=02:00:00:00:00:0a
    keys_good --platform ags --card csc-mci@3,s1=none
    # a bare MODEL takes the lowest free slot: csc-e@0 plus a bare csc-e give
    # slots 0 and 1, which the link table must list
    out=$(printf 'link\nq\n' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --max-cycles 100000 \
            --card csc-e --card csc-e@0 2>&1)
    printf '%s\n' "$out" | grep -q 'csc-e@0/eth' || keys_fail=1
    printf '%s\n' "$out" | grep -q 'csc-e@1/eth' || keys_fail=1
    keys_bad --platform ags --card csc-e,eth=                       # empty value
    keys_bad --platform ags --card csc-e,s0=none                    # not a csc-e port
    keys_bad --platform ags --card csc-mci,mac=02:00:00:00:00:0a    # mac is csc-e only
    keys_bad --platform ags --card csc-e,eth=none,eth=none          # repeated key
    keys_bad --platform ags --card csc-e,,eth=none                  # empty part
    keys_bad --platform ags --card csc-e@                           # MODEL@ with no slot
    keys_bad --platform ags --card csc-e --card csc-e --card csc-e \
        --card csc-e --card csc-e --card csc-e                      # a sixth csc-e
    if [ $keys_fail -eq 0 ]; then
        echo "PASS ags-card-keys"
        pass=$((pass + 1))
    else
        echo "FAIL ags-card-keys (see above)"
        fail=$((fail + 1))
    fi
    # Every CSC-E gets its own default MAC (02:00:00:00:SS:01, SS =
    # slot) so two cards are distinguishable, and the messages name ports
    # with their command-line selector. csc-e@0 and csc-e@1 must differ;
    # the link table names csc-e@1/eth and csc-mci@1/s1. The MACs sit at the
    # CSC-E address ROM (+0x400): slot 0 at 0x02102400, slot 1 at 0x02104400.
    out=$(printf '%s\n' \
        'x 2102400 8' \
        'x 2104400 8' \
        'link' \
        'q' |
        $EMU --platform ags -q -d -r "$AGS_ROM" --max-cycles 100000 \
            --card csc-e@0 --card csc-e@1 --card csc-mci@1 2>&1)
    rc=$?
    ident_nospace=$(printf '%s\n' "$out" | tr -d ' ')
    ident_fail=0
    [ $rc -eq 0 ] || ident_fail=1
    for pat in 020000000001 020000000101 'csc-e@1/eth' 'csc-mci@1/s1'; do
        case "$ident_nospace" in
            *"$pat"*) ;;
            *) echo "  ags-card-identity: missing $pat"; ident_fail=1 ;;
        esac
    done
    if [ $ident_fail -eq 0 ]; then
        echo "PASS ags-card-identity"
        pass=$((pass + 1))
    else
        echo "FAIL ags-card-identity; last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # --nvram alone fits the NVRAM card, and the start-up log names every
    # fitted card and port as --card spells them, so a forgotten cable is
    # visible at start-up. Run without -q so the LOGI lines reach stderr.
    list_fail=0
    list_nvram="$TMPDIR_T/list-nvram.bin"
    rm -f "$list_nvram"
    out=$($EMU --platform ags -r "$AGS_ROM" --max-cycles 1 \
        --nvram "$list_nvram" --card csc-mci,s0=udp:0:127.0.0.1:9 2>&1 </dev/null)
    rc=$?
    [ $rc -eq 0 ] || { echo "  ags-card-list: exit $rc with --nvram + csc-mci"; list_fail=1; }
    printf '%s\n' "$out" | grep -q 'nvram@0: ' ||
        { echo "  ags-card-list: no nvram@0 line"; list_fail=1; }
    printf '%s\n' "$out" | grep -q 'csc-mci@0/s0: ' ||
        { echo "  ags-card-list: no csc-mci@0/s0 line"; list_fail=1; }
    printf '%s\n' "$out" | grep -q 'csc-mci@0/s1: not connected' ||
        { echo "  ags-card-list: no csc-mci@0/s1: not connected line"; list_fail=1; }
    # no cards at all: the log says so
    out=$($EMU --platform ags -r "$AGS_ROM" --max-cycles 1 2>&1 </dev/null)
    rc=$?
    [ $rc -eq 0 ] || { echo "  ags-card-list: exit $rc with no cards"; list_fail=1; }
    printf '%s\n' "$out" | grep -q 'no cards fitted' ||
        { echo "  ags-card-list: no 'no cards fitted' line"; list_fail=1; }
    # --nvram with --card nvram fits ONE card, not two (no duplicate error)
    out=$($EMU --platform ags -r "$AGS_ROM" --max-cycles 1 \
        --nvram "$list_nvram" --card nvram 2>&1 </dev/null)
    rc=$?
    [ $rc -eq 0 ] || { echo "  ags-card-list: exit $rc with --nvram --card nvram"; list_fail=1; }
    n=$(printf '%s\n' "$out" | grep -c 'nvram@0: ')
    [ "$n" -eq 1 ] || { echo "  ags-card-list: $n nvram@0 lines (want 1)"; list_fail=1; }
    if [ $list_fail -eq 0 ]; then
        echo "PASS ags-card-list"
        pass=$((pass + 1))
    else
        echo "FAIL ags-card-list (see above)"
        fail=$((fail + 1))
    fi
    # A snapshot records the machine identity (platform, AGS variant and
    # the fitted Multibus card set as bit masks), so loading it on a different
    # platform, board or card set is refused. Saved from csc2 with two MCI
    # cards: the same set loads in either declaration order (the identity is a
    # mask, not a list), while csc3 (a different board) and no cards at all (a
    # different card set) are refused with the "different machine" message.
    IDSNAP="$TMPDIR_T/card-identity.snap"
    snap_fail=0
    printf 'save %s\nq\n' "$IDSNAP" |
        $EMU --platform csc2 -q -d -r "$AGS_ROM" --max-cycles 1 \
            --card csc-mci@0 --card csc-mci@1 >/dev/null 2>&1
    [ -e "$IDSNAP" ] || snap_fail=1
    out=$(printf 'load %s\nq\n' "$IDSNAP" |
        $EMU --platform csc2 -q -d -r "$AGS_ROM" --max-cycles 1 \
            --card csc-mci@0 --card csc-mci@1 2>&1)
    printf '%s\n' "$out" | grep -q "loaded" || snap_fail=1
    out=$(printf 'load %s\nq\n' "$IDSNAP" |
        $EMU --platform csc2 -q -d -r "$AGS_ROM" --max-cycles 1 \
            --card csc-mci@1 --card csc-mci@0 2>&1)
    printf '%s\n' "$out" | grep -q "loaded" || snap_fail=1
    out=$(printf 'load %s\nq\n' "$IDSNAP" |
        $EMU --platform csc3 -q -d -r "$AGS_ROM" --max-cycles 1 \
            --card csc-mci@0 --card csc-mci@1 2>&1)
    printf '%s\n' "$out" | grep -q "different machine" || snap_fail=1
    out=$(printf 'load %s\nq\n' "$IDSNAP" |
        $EMU --platform csc2 -q -d -r "$AGS_ROM" --max-cycles 1 2>&1)
    printf '%s\n' "$out" | grep -q "different machine" || snap_fail=1
    if [ $snap_fail -eq 0 ]; then
        echo "PASS ags-snapshot-identity"
        pass=$((pass + 1))
    else
        echo "FAIL ags-snapshot-identity; last output:"
        printf '%s\n' "$out" | tr -d '\r' | tail -8 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
fi

# monitor: breakpoint, watchpoint and snapshot round trip
check() {
    name=$1 expect=$2
    shift 2
    if printf '%s\n' "$out" | grep -q -- "$expect"; then
        echo "PASS $name"
        pass=$((pass + 1))
    else
        echo "FAIL $name: no '$expect' in:"
        printf '%s\n' "$out" | tail -10 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
}
if [ -e "$ROM" ] && [ -e "$COOKIE" ]; then
    snap=$(mktemp)
    fresh_nvram
    out=$(printf 'b 10089ee\nc\nw 2110000:2 w\nd 1\nc\nsave %s\nq\n' "$snap" |
          $EMU -q -d -r "$ROM" -c "$COOKIE" -n "$NVRAM" 2>&1)
    check monitor-break "breakpoint at 010089ee"
    check monitor-watch "watchpoint 1: write16 02110000 <- 000c at pc 010089ee"
    out=$($EMU -q -r "$ROM" -c "$COOKIE" -n "$NVRAM" --load-state "$snap" \
          --until "2500 processor with 6144 Kbytes" --max-cycles 200000000 </dev/null 2>&1)
    check snapshot-resume "2500 processor with 6144 Kbytes"
    rm -f "$snap"
fi

# Ethernet: ping both ways through the UDP backend (needs python3)
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP ethernet-ping (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS103" ]; then
        echo "SKIP ethernet-ping (missing $IOS103)"
        skip=$((skip + 1))
    elif python3 -I tests/netpeer.py "$EMU" "$ROM" "$COOKIE" "$IOS103" >/dev/null 2>&1; then
        echo "PASS ethernet-ping"
        pass=$((pass + 1))
    else
        echo "FAIL ethernet-ping (run tests/netpeer.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# 2514 Ethernet1 (reg3 bit 4, 2E2T level-4 wrapper)
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP ethernet1-ping-2514 (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS121" ]; then
        echo "SKIP ethernet1-ping-2514 (missing $IOS121)"
        skip=$((skip + 1))
    elif python3 -I tests/netpeer.py "$EMU" "$ROM" "$COOKIE" "$IOS121" 1 --board 2514 >/dev/null 2>&1; then
        echo "PASS ethernet1-ping-2514"
        pass=$((pass + 1))
    else
        echo "FAIL ethernet1-ping-2514 (run tests/netpeer.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# Configuration EEPROM: write memory / config-register survive a restart
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP nvram-persist (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS103" ]; then
        echo "SKIP nvram-persist (missing $IOS103)"
        skip=$((skip + 1))
    elif python3 -I tests/nvrampersist.py "$EMU" "$ROM" "$COOKIE" "$IOS103" >/dev/null 2>&1; then
        echo "PASS nvram-persist"
        pass=$((pass + 1))
    else
        echo "FAIL nvram-persist (run tests/nvrampersist.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# --uptime: a 2500 starts as if IOS had been up that long
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP uptime (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS914" ]; then
        echo "SKIP uptime (missing $IOS914)"
        skip=$((skip + 1))
    elif python3 -I tests/uptime.py "$EMU" "$ROM" "$IOS914" >/dev/null 2>&1; then
        echo "PASS uptime"
        pass=$((pass + 1))
    else
        echo "FAIL uptime (run tests/uptime.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# udpswitch: frame forwarding with Python stand-ins, then three routers on it
if command -v python3 >/dev/null && [ -x ./udpswitch ]; then
    if python3 -I tests/udpswitch_unit.py ./udpswitch >/dev/null 2>&1; then
        echo "PASS udpswitch-unit"
        pass=$((pass + 1))
    else
        echo "FAIL udpswitch-unit (run tests/udpswitch_unit.py by hand for details)"
        fail=$((fail + 1))
    fi
    if python3 -I tests/udpswitch_fr_unit.py ./udpswitch >/dev/null 2>&1; then
        echo "PASS udpswitch-fr-unit"
        pass=$((pass + 1))
    else
        echo "FAIL udpswitch-fr-unit (run tests/udpswitch_fr_unit.py by hand for details)"
        fail=$((fail + 1))
    fi
    if python3 -I tests/udpswitch_vlan_unit.py ./udpswitch >/dev/null 2>&1; then
        echo "PASS udpswitch-vlan-unit"
        pass=$((pass + 1))
    else
        echo "FAIL udpswitch-vlan-unit (run tests/udpswitch_vlan_unit.py by hand for details)"
        fail=$((fail + 1))
    fi
    if [ -z "$QUICK" ]; then
        if [ ! -e "$IOS103" ]; then
            for name in switch3 framerelay vlanfr; do
                echo "SKIP $name (missing $IOS103)"
                skip=$((skip + 1))
            done
        else
            if python3 -I tests/switch3.py "$EMU" ./udpswitch "$ROM" "$IOS103" >/dev/null 2>&1; then
                echo "PASS switch3"
                pass=$((pass + 1))
            else
                echo "FAIL switch3 (run tests/switch3.py by hand for details)"
                fail=$((fail + 1))
            fi
            if python3 -I tests/framerelay.py "$EMU" ./udpswitch "$ROM" "$IOS103" >/dev/null 2>&1; then
                echo "PASS framerelay"
                pass=$((pass + 1))
            else
                echo "FAIL framerelay (run tests/framerelay.py by hand for details)"
                fail=$((fail + 1))
            fi
            if python3 -I tests/vlanfr.py "$EMU" ./udpswitch "$ROM" "$IOS103" >/dev/null 2>&1; then
                echo "PASS vlanfr"
                pass=$((pass + 1))
            else
                echo "FAIL vlanfr (run tests/vlanfr.py by hand for details)"
                fail=$((fail + 1))
            fi
        fi
    fi
fi

# mibgen: generated MIB files against the reference files and a real image
MIB_SYS=software/src/IOS-11.2-8/sys
MIB_IMG=software/2500/os/c2500-i-l.112-8.bin
if ! command -v python3 >/dev/null || [ ! -d "$MIB_SYS" ] || [ ! -f "$MIB_IMG" ]; then
    echo "SKIP mibgen (missing python3, IOS source or image)"
    skip=$((skip + 1))
elif python3 -I tests/mibgen_test.py "$MIB_SYS" "$MIB_IMG" >/dev/null 2>&1; then
    echo "PASS mibgen"
    pass=$((pass + 1))
else
    echo "FAIL mibgen (run tests/mibgen_test.py by hand for details)"
    fail=$((fail + 1))
fi

# Cable hot-plug from the monitor (Ctrl-] d, link serial0 ...)
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP hotplug (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS103" ]; then
        echo "SKIP hotplug (missing $IOS103)"
        skip=$((skip + 1))
    elif python3 -I tests/hotplug.py "$EMU" "$ROM" "$COOKIE" "$IOS103" >/dev/null 2>&1; then
        echo "PASS hotplug"
        pass=$((pass + 1))
    else
        echo "FAIL hotplug (run tests/hotplug.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# Serial: two 2501s back to back over HDLC (needs python3)
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP serial-pair (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS103" ]; then
        echo "SKIP serial-pair (missing $IOS103)"
        skip=$((skip + 1))
    elif python3 -I tests/serialpair.py "$EMU" "$ROM" "$COOKIE" "$IOS103" >/dev/null 2>&1; then
        echo "PASS serial-pair"
        pass=$((pass + 1))
    else
        echo "FAIL serial-pair (run tests/serialpair.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# Token Ring: two 2502s back to back over a UDP ring (needs python3)
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP token-pair (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS112" ]; then
        echo "SKIP token-pair (missing $IOS112)"
        skip=$((skip + 1))
    elif python3 -I tests/ifpair.py "$EMU" "$ROM" "$IOS112" token >/dev/null 2>&1; then
        echo "PASS token-pair"
        pass=$((pass + 1))
    else
        echo "FAIL token-pair (run tests/ifpair.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# ISDN BRI: two 2503s back to back over a UDP line, both leased B
# channels (needs python3)
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP bri-pair (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS112" ]; then
        echo "SKIP bri-pair (missing $IOS112)"
        skip=$((skip + 1))
    elif python3 -I tests/ifpair.py "$EMU" "$ROM" "$IOS112" bri >/dev/null 2>&1; then
        echo "PASS bri-pair"
        pass=$((pass + 1))
    else
        echo "FAIL bri-pair (run tests/ifpair.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

# The 2511's sixteen async lines: --board 2511 fits the CD2430
# UARTs, --lines tcp:BASE serves them and --line wires one to another
# console; IOS counts them ("16 terminal line(s)"), a TCP client gets an
# EXEC, hangup and reverse telnet work, and dialing reaches a second
# emulator's monitor. SKIP without python3 or the image.
if [ -z "$QUICK" ]; then
    if ! command -v python3 >/dev/null; then
        echo "SKIP c2511-lines (missing python3)"
        skip=$((skip + 1))
    elif [ ! -e "$IOS2511" ]; then
        echo "SKIP c2511-lines (missing $IOS2511)"
        skip=$((skip + 1))
    elif python3 -I tests/async_lines.py "$EMU" "$ROM" "$IOS2511" \
        detect,exec,hangup,reverse,dial >/dev/null 2>&1; then
        echo "PASS c2511-lines"
        pass=$((pass + 1))
    else
        echo "FAIL c2511-lines (run tests/async_lines.py by hand for details)"
        fail=$((fail + 1))
    fi
fi

echo "passed $pass, failed $fail, skipped $skip"
[ $fail -eq 0 ]
