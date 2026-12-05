#!/usr/bin/env python3
"""ios-guard: refuse commits that would publish Cisco boot ROM or IOS images.

Cisco boot ROMs and IOS images are copyrighted and must never reach the
public repository. They live only on the private `downstream` branch (see
IOS/README.md). This script scans every blob that the given commits add or
change and fails if any of them looks like Cisco software.

Usage:
    scripts/ios-guard.py [REV-LIST ARGS...]

The arguments select commits as for `git log`; the default is HEAD, i.e. the
whole history of the current branch. Examples:

    scripts/ios-guard.py                         # all of HEAD's history
    scripts/ios-guard.py master --not --remotes=github   # what a push adds

A blob is refused when
  1. its id is in scripts/ios-denylist.txt (known Cisco images, any name);
  2. its path is under IOS/ and the (id, path) pair is not allowlisted;
  3. its file name looks like a Cisco image (c2500-js-l.122-32.bin,
     ios11.2.16.bin, BL.c2514.bin, igs-..., rsp-...);
  4. it is binary and contains a Cisco banner or copyright string;
  5. it is binary, 256 KiB or more, and not allowlisted.
Allowlisted pairs (scripts/ios-allowlist.txt) skip rules 4 and 5 only.

Exit status: 0 clean, 1 refused, 2 usage or git error.
"""

import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ALLOWLIST = os.path.join(HERE, "ios-allowlist.txt")
DENYLIST = os.path.join(HERE, "ios-denylist.txt")

LIBRARY_DIR = "ios/"            # compared lower-case: the IOS/ library
BIG_BINARY = 256 * 1024
NAME_RE = re.compile(
    r"^(c[0-9]{4}[a-z0-9]*-[a-z0-9]+-[a-z0-9]+[._-]"   # c2500-js-l.122-32.bin
    r"|ios[0-9]"                                       # ios11.2.16.bin
    r"|bl\.c[0-9]"                                     # BL.c2514.bin
    r"|igs-|rsp-)", re.I)
SIGNATURE_RE = re.compile(
    rb"cisco internetwork operating system"
    rb"|system bootstrap, version"
    rb"|copyright \(c\) [0-9-]+ by cisco"
    rb"|cisco systems, inc"
    rb"|ios \(tm\)", re.I)


def git(*args, data=None):
    try:
        return subprocess.run(("git",) + args, input=data, check=True,
                              stdout=subprocess.PIPE).stdout
    except (OSError, subprocess.CalledProcessError) as e:
        sys.exit("ios-guard: git %s failed: %s" % (args[0], e))


def read_list(path):
    entries = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if line:
                entries.append(line)
    return entries


def load_allowlist():
    allowed = {}                    # path -> set of blob ids ("*" = any)
    for line in read_list(ALLOWLIST):
        oid, _, path = line.partition(" ")
        allowed.setdefault(path.strip(), set()).add(oid.lower())
    return allowed


def changed_blobs(revs):
    """(blob id, path, commit) for each blob the selected commits add/change."""
    out = git("log", "--raw", "--no-abbrev", "--no-renames", "--root",
              "--diff-merges=separate", "--format=commit %H", *revs)
    seen, commit = set(), None
    for line in out.decode("utf-8", "surrogateescape").splitlines():
        if line.startswith("commit "):
            commit = line[7:]
        elif line.startswith(":"):
            meta, _, path = line.partition("\t")
            fields = meta.split()
            mode, oid, status = fields[1], fields[3], fields[4]
            if status == "D" or mode == "160000" or not oid.strip("0"):
                continue
            if (oid, path) not in seen:
                seen.add((oid, path))
                yield oid, path, commit


def blob_contents(oids):
    """Yield (oid, bytes) for each blob, read through one cat-file process."""
    proc = subprocess.Popen(["git", "cat-file", "--batch"],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        for oid in oids:
            proc.stdin.write(oid.encode() + b"\n")
            proc.stdin.flush()
            header = proc.stdout.readline().split()
            size = int(header[2])
            data = proc.stdout.read(size)
            proc.stdout.read(1)     # trailing newline
            yield oid, data
    finally:
        proc.stdin.close()
        proc.wait()


def main(argv):
    if any(a in ("-h", "--help") for a in argv):
        print(__doc__)
        return 0
    revs = argv or ["HEAD"]
    allowed = load_allowlist()
    denied = {line.split()[0].lower() for line in read_list(DENYLIST)}

    blobs = list(changed_blobs(revs))
    problems = []
    need_content = []
    for oid, path, commit in blobs:
        ok_ids = allowed.get(path, set())
        is_allowed = oid in ok_ids or "*" in ok_ids
        name = path.rsplit("/", 1)[-1]
        if oid in denied:
            problems.append((commit, path, "known Cisco image (denylist)"))
        elif path.lower().startswith(LIBRARY_DIR) and not is_allowed:
            problems.append((commit, path,
                             "IOS/ holds only allowlisted free files on public "
                             "branches; Cisco images belong on downstream"))
        elif NAME_RE.match(name) and not is_allowed:
            problems.append((commit, path, "file name looks like a Cisco image"))
        elif not is_allowed:
            need_content.append((oid, path, commit))

    where = {}
    for oid, path, commit in need_content:
        where.setdefault(oid, []).append((path, commit))
    for oid, data in blob_contents(list(where)):
        if b"\0" not in data[:8000]:
            continue                # text: banners in logs/docs are fine
        reason = None
        if SIGNATURE_RE.search(data):
            reason = "binary contains a Cisco banner or copyright"
        elif len(data) >= BIG_BINARY:
            reason = ("binary of %d KiB is not in scripts/ios-allowlist.txt"
                      % (len(data) // 1024))
        if reason:
            for path, commit in where[oid]:
                problems.append((commit, path, reason))

    if problems:
        print("ios-guard: REFUSED, Cisco material must not be published:",
              file=sys.stderr)
        for commit, path, reason in problems:
            print("  %s %s: %s" % (commit[:12], path, reason), file=sys.stderr)
        print("Remove these files from the commits (they belong on the "
              "downstream branch).\nIf a file is your own and free to "
              "publish, add '<blob id> <path>' to scripts/ios-allowlist.txt "
              "(blob id: git hash-object FILE).", file=sys.stderr)
        return 1
    print("ios-guard: %d blobs checked, no Cisco images" % len(blobs))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
