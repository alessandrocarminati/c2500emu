# IOS/ — image library

The emulator needs a Cisco 2500 boot ROM and, to run IOS, an IOS image.
Both are copyrighted by Cisco and are **not distributed** with this
repository. Put your own copies here; the tests and the examples in the
top-level README expect these names:

| File                   | What                                    |
|------------------------|-----------------------------------------|
| `BL.c2511.bin`         | boot ROM 4.14(9.1) (2501-2511)          |
| `BL.c2514.bin`         | boot ROM 11.0(10c)                      |
| `ios10.3.9.bin`, ...   | IOS images (`c2500-*-l.*.bin` also fine) |

Files in this directory that **are** published (free to redistribute):

- `BL.Cusrom.bin` — small custom test ROM
- `NVRAM.cookie.bin` — 32-byte board cookie (2 Ethernet)
- `uclinux.c2500.bin` — uClinux for the 2500 (GPL)

Everything else in `IOS/` is ignored by git (`.gitignore`).

## Maintainers: the downstream branch

The Cisco images are tracked only on the private `downstream` branch,
which is pushed to the private remote and never to GitHub:

    master      public; no Cisco images (pushed to GitHub)
    downstream  master + the image library in IOS/ (private remote only)

Work on `master`, then bring it into downstream with
`git checkout downstream && git merge master`. Never merge downstream into
master.

`scripts/install-hooks.sh` installs a pre-push hook that refuses, on any
public remote, both the downstream branch and any commit containing a
Cisco image (`scripts/ios-guard.py`; known images are listed by blob id in
`scripts/ios-denylist.txt`). A GitHub Actions workflow runs the same scan.
Run it by hand with `make check-ios`.
