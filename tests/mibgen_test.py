#!/usr/bin/env python3
"""mibgen test: the sr_ifmib files equal tests/mibgen/golden, the model equals
the object tables of the 11.2(8) image, and an altered image is refused.

Usage: mibgen_test.py SYSROOT IMAGE
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, '..', 'tools', 'mibgen.py')
sysroot, image = sys.argv[1:]
fails = []


def check(name, ok, detail=''):
    print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else ' ' + detail))
    if not ok:
        fails.append(name)


def tool(*args):
    return subprocess.run([sys.executable, '-I', TOOL, '--sysroot', sysroot, *args],
                          capture_output=True, text=True)


with tempfile.TemporaryDirectory() as tmp:
    r = tool('--stamp', 'snmp/ifmib', '--out', tmp + '/out')
    golden = sorted(os.listdir(HERE + '/mibgen/golden'))
    check('five files', r.returncode == 0 and len(golden) == 5
          and sorted(os.listdir(tmp + '/out')) == golden, r.stderr)
    for name in golden:
        want = open(f'{HERE}/mibgen/golden/{name}').read().splitlines()
        got = open(f'{tmp}/out/{name}').read().splitlines()
        line = next((i for i, (a, b) in enumerate(zip(want, got), 1) if a != b), len(want))
        check(name, want == got, f'differs at line {line}')

    r = tool('--check-image', '--image', image)
    check('image', r.returncode == 0 and '1499 objects matched, 0 differ, 0 missing, 0 extra'
          in r.stdout, r.stdout[-300:])
    data = bytearray(open(image, 'rb').read())
    data[0x31fbb30 - 0x3000040 + 8] ^= 1        # type byte of the first object
    open(tmp + '/altered.bin', 'wb').write(data)
    r = tool('--check-image', '--image', tmp + '/altered.bin')
    check('altered image', r.returncode == 1 and 'dot3StatsIndex' in r.stdout)

sys.exit(1 if fails else 0)
