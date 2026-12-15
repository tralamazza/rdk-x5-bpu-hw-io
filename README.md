# rdk-x5-bpu-hw-io — open BPU hardware-I/O module for the RDK X5

A clean-room GPL-2.0 kernel module that replaces the vendor's proprietary
`bpu_hw_io_x5` hardware-I/O driver on the RDK X5. It plugs into the
unmodified vendor framework modules (`bpu_framework` + `bpu_cores`, shipped
by the stock `hobot-boot` deb) exactly where the proprietary object sat,
keeps the vendor hw-io ABI, and adds one thing the vendor object does not
have: `/dev/bpu_ring`, a lean submission ring for direct task control
(`src/bpu_lean_abi.h`).

This repository is the module, its build and its gates. It is **not** an
inference runtime: no `.bmodel` reader, no CPU-side model math, no toolchain.

**Why keeping the vendor ABI matters:** the closed vendor userspace
(`hbrt_bayes`, `libdnn`, `hrt_model_exec`) runs unmodified on this driver, so
the driver can be measured against its proprietary twin on one board at one
set of clocks on the same `.bin`: `hrt_model_exec perf` measured
**11.639 / 11.662 ms on our module against 11.637 ms on the vendor module**.
The run-to-run spread on one module is larger than the difference between
modules - the kernel side is worth under 0.2 %. What the open module buys is
the things a blob does not allow (see below).

## Requirements

- A stock RDK X5 running the vendor Ubuntu image (jammy), kernel `6.1.83`.
  The release `.ko` carries vermagic `6.1.83 ...`; on any other kernel,
  rebuild it (`make module` takes minutes).
- The vendor `bpu_framework` and `bpu_cores` modules loaded - stock boards do
  this at boot. Our module's undefined symbols (`bpu_hw_io_register`,
  `bpu_core_push_done_id`, `bpu_core_hw_io_resource_alloc/_free`) resolve
  against them, and that link is checked by `insmod` at install time, not by
  the compiler.
- To build off-board: podman or docker on arm64 Linux (the container is
  `--platform=linux/arm64`; the module is an aarch64 binary).

## Build

```sh
make fetch      # MD5-verified stock kernel headers (one 26 MB deb) -> .cache/
make module     # build/module/bpu_hw_io_x5.ko
make sparse     # sparse: types, address spaces, lock context
make check      # build + sparse + atomic-context scan + ring-owner compile
                # + module identity + personal-path hygiene scan
```

The stock headers deb ships the tree **without kbuild's own host tools**
(`fixdep`, `modpost`), and `make -C <headers> M=... modules` does not build
them; `make fetch` does it once with `modules_prepare`. That step is slow on
this tree (tens of minutes: the deb's `modules_prepare` walks every kbuild
directory), so the cache matters - delete `.cache/` and you pay it again.

CI builds the same container and attaches the `.ko` as a release asset on
`v*` tags (`.github/workflows/build.yml`).

Without a container, on any arm64 box with the stock headers installed
(`dpkg -l hobot-kernel-headers`):

```sh
make -C /usr/src/linux-headers-6 ARCH=arm64 modules_prepare   # once, if it lacks fixdep/modpost
make -C /usr/src/linux-headers-6 M=$PWD ARCH=arm64 modules
```

Plausible - the stock image ships gcc and the full header tree with
`Module.symvers` - but **not yet verified**; the container build is the
supported path.

## Install / verify / revert

```sh
./scripts/install-module.sh --host root@<board-ip>            # install + gates
./scripts/install-module.sh --host root@<board-ip> --verify   # read-only check
./scripts/install-module.sh --host root@<board-ip> --revert   # back to vendor
```

The mechanism: the `.ko` goes to `/lib/modules/$(uname -r)/updates/` and
`depmod -a` is rerun. depmod's search order puts `updates/` ahead of the
vendor copy in `extra/`, and the enabled `hobot-modules-load.service` runs
`/etc/init.d/S70loadko`, which does `modprobe bpu_hw_io_x5` **by name** - so
our file wins at boot and the vendor file (owned by the deb) is never
touched. Revert is the exact inverse, in order: remove the file, rerun
depmod, reload - a plain `rmmod` + `modprobe` while our file is still present
just loads ours again, which is why `--revert` refuses to claim success
without a srcversion that is not ours.

The install runs gates and prints a table (vermagic vs board kernel, vendor
modules loaded, verified upload, install + depmod, sha256 vs build, modprobe
resolution, boot loader, live reload, ring-owner). A full run and the
manual checks are in `docs/try-it-out.md`.

## How to prove it works

```sh
lsmod | grep bpu_hw_io_x5                  # ours is loaded (122880 B)
cat /sys/module/bpu_hw_io_x5/srcversion    # equals the build's
dmesg | grep 'hw-io (open)'                # the module announces itself
ls -l /dev/bpu_ring                        # the lean ring node (mode 664)
```

`tests/ring_owner.c` is the behavioural gate: it attaches to the lean ring
and asserts the session-ownership contract, one check per hole. It needs one
live BPU session (run any inference first) and exits 2 (skip) when there is
nothing to attach to. The installer stages, builds and runs it on the board
as the `ring-owner` gate.

Optional end-to-end proof that vendor userspace rides this driver, opt-in
because model paths differ per image - list `/opt/hobot/model/x5/basic/` and
use a model your board has:

```sh
./scripts/install-module.sh --host root@<board-ip> --smoke-cmd \
  'hrt_model_exec perf --model_file /opt/hobot/model/x5/basic/mobilenetv2_224x224_nv12.bin'
```

## What `/dev/bpu_ring` adds

The lean ring is one session with one owner: only the descriptor that
attached can detach it, read its completions or submit into it, so opening
the mode-664 node cannot end somebody else's run. The ABI is the header -
`src/bpu_lean_abi.h` (`BPU_LEAN_ATTACH` / `DETACH` / `SUBMIT`) - and
`tests/ring_owner.c` is that contract enforced, one check per hole a second
opener could previously poke. This file deliberately does not duplicate
either.

## What an open module buys at this layer

- **It is observable.** `x5_trace` event ring: `echo 1 >
  /sys/module/bpu_hw_io_x5/parameters/x5_trace`, then read debugfs
  `bpu_hw_io/events` (the rings exist only while that is on); plus
  `WORK_STATE` health, priority rings (`hw_prio_en`), per-open reset,
  `BPU_FC_RUN_TIME`, and the `bpu_hw_io/regs` debugfs register dump. A closed
  module can only be black-box timed.
- **Bugs here are ours to fix.** Priority-1 routing and lost completions, the
  idle-must-report-working health check, a live session that any
  `open()`+`close()` of the node could end, a `GFP_KERNEL` allocation and a
  user copy inside a spinlock in the lean submit path: each landed with a
  gate rather than a support ticket.
- **It is testable at that layer.** `tests/atomic_context.py` scans for
  sleeping calls inside lock-held paths (the board kernel has
  `DEBUG_ATOMIC_SLEEP` but nothing exercises those paths), `make sparse`
  checks address spaces and lock context (a register-window access that
  bypasses `readl`/`writel`, a return that leaves a lock held), and
  `tests/ring_owner.c` checks the session contract on the device.

## Known deviations

`docs/bpu-hw-io-spec.md` §4 lists the seven deviations from the vendor
object, each with why it exists - that section is the honesty of the project
and should not be summarised away. The one to know before writing:
**a reset on an open fd leaves later submissions timing out** (deviation 2) -
close and reopen the core before submitting, and do not reset a shared core
while other processes are active.

There is no public protocol spec: the register protocol is a reverse-engineered
finding (that same doc), and the risk of a silicon revision changing it sits
here rather than in a support queue. The module also carries no compile-time
ABI guards (no `BUILD_BUG_ON` on the mirrored layouts): building against a
non-matching kernel does not catch an ABI mismatch at compile time; `insmod`
or later is where it surfaces.

## Why the module is bigger than the vendor's

The module loads as 122,880 B against their 24,576. It used to be 1,040,384 B,
and that was never code: `.bss` held 984,192 B in one `x5_cores[X5_MAX_CORES]`
array - 8 slots, each a 2,048-event `x5_trace` ring (114,688 B) plus the
pending-completion bookkeeping (8,192 B) - so the module carried a trace
buffer for eight cores on a one-core SoC whether or not anyone was tracing.
The rings are now allocated while `x5_trace` is on and released when it goes
off, which is 917,504 B the kernel no longer has to give the module at load:
`.bss` is 66,784 B and the loaded size 122,880 B, on `.text` 9,680 and
`.data` 33,128. (A stripped `.ko` is 66,736 B; the rest of the file is
`.debug_*`, which the board kernel's `CONFIG_DEBUG_INFO=y` asks for and which
never loads.) Nothing measured moved: a soak that flipped `x5_trace` through
1-0-1-0 during a 2000-iteration submission bench finished with the same
timings and no dmesg fault.

## Layout

```
src/      kernel module: hw-io layer, framework ABI mirror, register map,
          lean-ring ABI (bpu_lean_abi.h)
tests/    ring_owner.c (board session gate), atomic_context.py (lock scan)
scripts/  fetch-stock, build-module, check-sparse, container, check, install-module
docs/     bpu-hw-io-spec.md, provenance.md, try-it-out.md
Kbuild    out-of-tree build: obj-m := src/bpu_hw_io_x5.o
```

## Docs

- `docs/bpu-hw-io-spec.md` - the recovered register-level protocol: framework
  structures with offsets verified against the vendor build, the register
  window, every operation, and §4, the seven deviations.
- `docs/provenance.md` - exactly what external inputs went in: the public GPL
  kernel sources behind the ABI mirror, the proprietary `bpu_hw_io_x5.o_shipped`
  (SHA-256 `b990bdd8…ace25`) used **only as an executable specification**, and
  the pinned stock deb.
- `docs/try-it-out.md` - the tester recipe: build, install, prove, smoke,
  revert, persistence caveat.

## License

GPL-2.0 only (`LICENSE`); every source carries the matching SPDX id. `NOTICE`
records the origin of the vendored ABI mirror and the status of the
proprietary vendor object. This project is not affiliated with D-Robotics.

Maintenance note: the files under `src/`, `Kbuild`, and both `tests/` are kept
byte-identical to the reference build of this module in its parent project, so
a `.ko` built here is comparable with the one built there (same `srcversion`,
same bytes). Do not add per-file `Copyright` lines to `src/` in this repo:
they would change `srcversion` and break that check.
