# bpu_hw_io_x5 — open BPU hardware-I/O module for the RDK X5

A GPL-2.0 kernel module that replaces the vendor `bpu_hw_io_x5` driver on a
stock RDK X5. It loads on the unmodified vendor framework modules
(`bpu_framework`, `bpu_cores`) and adds `/dev/bpu_ring`, a lean submission
ring with single-owner sessions (`src/bpu_lean_abi.h`). It is a driver, not
an inference runtime.

## Requirements

- A stock RDK X5 (vendor Ubuntu jammy) on kernel `6.1.83`. Prebuilt `.ko` and
  `.deb` artifacts carry that vermagic; on any other kernel, rebuild.
- `bpu_framework` and `bpu_cores` loaded — stock boards do this at boot.
  Without them `insmod` fails with unresolved symbols.
- To build: podman or docker on arm64 Linux, or gcc/make with the stock
  kernel header tree.

## Install prebuilt

Each `v*` tag publishes `bpu_hw_io_x5-6.1.83.ko`, a Debian package
`bpu-hw-io-x5_<version>_arm64.deb`, and `SHA256SUMS` on
[GitHub Releases](https://github.com/tralamazza/rdk-x5-bpu-hw-io/releases).

Without building anything, fetch and verify the release module remotely:

```sh
./scripts/install-module.sh --host root@<board-ip> --download
# pin a release tag:
./scripts/install-module.sh --host root@<board-ip> --download --release v0.1.6
```

Or install the Debian package directly on the board:

```sh
sudo apt install ./bpu-hw-io-x5_<version>_arm64.deb
```

### APT repository

A signed APT repository is published to GitHub Pages from the `gh-pages`
branch:

```sh
sudo install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://tralamazza.github.io/rdk-x5-bpu-hw-io/bpu-hw-io-x5.gpg |
  sudo tee /etc/apt/keyrings/bpu-hw-io-x5.gpg >/dev/null
echo "deb [signed-by=/etc/apt/keyrings/bpu-hw-io-x5.gpg] https://tralamazza.github.io/rdk-x5-bpu-hw-io jammy main" |
  sudo tee /etc/apt/sources.list.d/bpu-hw-io-x5.list
sudo apt update && sudo apt install bpu-hw-io-x5
```

`postinst` runs `depmod` and reloads the module when it is not in use;
`apt remove bpu-hw-io-x5` removes the update module and reloads the vendor
driver.

## Build

```sh
make fetch      # download + MD5-verify stock headers deb, prepare kbuild tools
make module     # build/module/bpu_hw_io_x5.ko
make deb        # build/deb/bpu-hw-io-x5_<version>_arm64.deb
make check      # build + sparse + static scans, in the container
```

`make fetch` downloads the pinned stock `hobot-kernel-headers` deb into
`.cache/`, extracts it, restores the top-level `Kbuild` missing from the deb
(needed by `prepare0`), and builds the kbuild host tools (`fixdep`, `modpost`,
...). The prepared tree is kept in `.cache/` and cached in CI, so repeat runs
skip this work.

No container? On an arm64 Linux box with the stock header tree and kbuild host
tools already built (the stock X5 image has them under
`/usr/src/linux-headers-6.1.83`):

```sh
make -C /usr/src/linux-headers-6.1.83 ARCH=arm64 M=$PWD modules
```

The container path (`make fetch` / `make module`) is what CI verifies.

## Install from a local build / verify / revert

```sh
./scripts/install-module.sh --host root@<board-ip>            # install + gates
./scripts/install-module.sh --host root@<board-ip> --verify   # read-only recheck
./scripts/install-module.sh --host root@<board-ip> --revert   # back to vendor
```

The `.ko` goes to `/lib/modules/$(uname -r)/updates/` (depmod order beats
the vendor copy in `extra/`) and is loaded at boot by the vendor
`hobot-modules-load.service`. `--revert` removes the file, reruns depmod, and
reloads: a plain `rmmod` + `modprobe` is **not** a revert — while our file is
there it just loads ours again. `docs/try-it-out.md` is the full recipe.

## Prove it works

```sh
lsmod | grep bpu_hw_io_x5                  # ours loaded
cat /sys/module/bpu_hw_io_x5/srcversion    # equals your build's
dmesg | grep 'hw-io (open)'                # the module registered
ls -l /dev/bpu_ring                        # the lean ring node
```

- `tests/ring_owner.c` checks the ring's session-ownership contract on the
  live device: build it on the board (`gcc -O2 -Isrc tests/ring_owner.c -o
  ring_owner`) and run it while a BPU session is held open. Exit 2 means no
  BPU session is live yet.
- `tests/reset_check.c` issues `BPU_RESET` on an open core and runs an
  inference on that same fd (`gcc -O2 -Isrc tests/reset_check.c -o reset_check
  && ./reset_check`).
- `tests/extra_ops_test.c` is a small kernel module that registers
  `bpu_extra_ops` callbacks to verify `init`/`post_init`/`deinit`/`report`.

The installer compiles and runs the `ring_owner` gate either way.

## Caveats

- Prebuilt binaries target arm64 kernel `6.1.83` only; rebuild for other
  kernels.
- `BPU_RESET` runs the framework's disable/enable/reset-line fallback and
  recovers the core on the same fd; it drops in-flight tasks of other active
  processes.
- Some vendor edge paths are not mirrored (`fc->bind` / `task_buf_limit`
  sentinel handling and exact `cmd` health semantics); see
  `docs/bpu-hw-io-spec.md` §4.
- `/dev/bpu_ring` is single-owner; `BPU_LEAN_SUBMIT` returns `EAGAIN` when the
  ring or completion queue has no room.

## When something is wrong

| symptom | meaning |
|---|---|
| `insmod`: unknown symbol | `bpu_framework` / `bpu_cores` are not loaded |
| vermagic gate FAIL | the `.ko` is for another kernel: rebuild |
| `loaded ... is not this build` | vendor module or stale install: run the installer again |
| `ring_owner ... SKIP exit 2` | normal when nothing holds a session yet |
| module absent after reboot | `systemctl is-enabled hobot-modules-load.service` must be `enabled`; `--verify` re-checks everything |

Trace without printk: `echo 1 > /sys/module/bpu_hw_io_x5/parameters/x5_trace`
then read `/sys/kernel/debug/bpu_hw_io/events`; the last-seen register window
is at `/sys/kernel/debug/bpu_hw_io/regs`. The `x5_dbg` parameter gates verbose
`x5dbg` printk lines (budget taken at load).

## Layout and docs

```
src/      module source: hw-io layer, ABI mirrors, register map
tests/    ring_owner.c, reset_check.c, extra_ops_test.c (device checks),
          atomic_context.py (static scan)
scripts/  fetch-stock, build-module, build-deb, update-apt-repo,
          check-sparse, check, install-module
packaging/deb/  Debian maintainer scripts (postinst, prerm)
docs/     bpu-hw-io-spec.md, provenance.md, try-it-out.md
```

`docs/bpu-hw-io-spec.md` is the recovered register-level protocol; its §4
lists the eight documented deviations from the vendor object — read it
before reporting a behaviour difference. `docs/provenance.md` records the
reference inputs; licensing is GPL-2.0 (`LICENSE`, `NOTICE`).

## Releasing (maintainers)

Pushing a `v*` tag runs CI to build the module and `.deb`, creates a GitHub
Release with both assets plus `SHA256SUMS`, and publishes the signed APT repo
to `gh-pages`. One-time setup: store an armored signing key in the
`APT_GPG_PRIVATE_KEY` repository secret (optional `APT_GPG_PASSPHRASE`) and
enable GitHub Pages from the `gh-pages` branch root.
