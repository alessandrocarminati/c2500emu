#!/bin/sh
# Boot regression tests. Each test boots until a console string appears or a
# cycle limit is hit. Tests whose images are missing are skipped.
# QUICK=1 skips the slower IOS boots.
cd "$(dirname "$0")/.." || exit 1

EMU=./c2500emu
ROM=IOS/BL.c2511.bin
COOKIE=IOS/NVRAM.cookie.bin
NVRAM=nvram.bin
pass=0 fail=0 skip=0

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
run rxboot-prompt 3000000000 "Press RETURN to get started!" -c "$COOKIE" -n "$NVRAM"
run ios-flash-id 2000000000 "8192K bytes of processor board System flash (Read ONLY)" \
    -c "$COOKIE" -n "$NVRAM" -f IOS/ios10.3.9.bin
if [ -z "$QUICK" ]; then
    run ios-10.3.9   4000000000 "Press RETURN to get started!" \
        -c "$COOKIE" -n "$NVRAM" -f IOS/ios10.3.9.bin
fi

echo "passed $pass, failed $fail, skipped $skip"
[ $fail -eq 0 ]
