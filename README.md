# bpu_hw_io_x5 — open BPU hardware-I/O module for the RDK X5

A GPL-2.0 kernel module that replaces the vendor `bpu_hw_io_x5` driver on a
stock RDK X5. It loads on the unmodified vendor framework modules
(`bpu_framework`, `bpu_cores`) and adds one thing the vendor object does not
have: `/dev/bpu_ring`, a lean submission ring with single-owner sessions
(`src/bpu_lean_abi.h`). It is a driver, not an inference runtime.

## Requirements

- A stock RDK X5 (vendor Ubuntu jammy) on kernel `6.1.83`. The release `.ko`
  carries that vermagic; on any other kernel, rebuild it.
- `bpu_framework` and `bpu_cores` loaded — stock boards do this at boot.
  Without them `insmod` fails with unresolved symbols.
- To build: podman or docker on arm64 Linux.

## Prebuilt install

Each `v*` tag publishes `bpu_hw_io_x5-6.1.83.ko`, a Debian package
`bpu-hw-io-x5_<version>_arm64.deb`, and `SHA256SUMS` on GitHub Releases.

Without building anything:

```sh
./scripts/install-module.sh --host root@<board-ip> --download
# pin a release tag:
./scripts/install-module.sh --host root@<board-ip> --download --release v0.1.5
```

Or install the Debian package directly on the board:

```sh
sudo apt install ./bpu-hw-io-x5_<version>_arm64.deb
```

A signed APT repository is published from the `gh-pages` branch at
`https://tralamazza.github.io/rdk-x5-bpu-hw-io` (maintainer setup: store an
armored private key in the `APT_GPG_PRIVATE_KEY` repository secret, optional
`APT_GPG_PASSPHRASE`, and enable GitHub Pages for `gh-pages` root):

```sh
sudo install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://tralamazza.github.io/rdk-x5-bpu-hw-io/bpu-hw-io-x5.gpg |
  sudo tee /etc/apt/keyrings/bpu-hw-io-x5.gpg >/dev/null
echo "deb [signed-by=/etc/apt/keyrings/bpu-hw-io-x5.gpg] https://tralamazza.github.io/rdk-x5-bpu-hw-io jammy main" |
  sudo tee /etc/apt/sources.list.d/bpu-hw-io-x5.list
sudo apt update && sudo apt install bpu-hw-io-x5
```

## Build

```sh
make fetch      # one MD5-verified stock headers deb -> .cache/
make module     # build/module/bpu_hw_io_x5.ko
make deb        # build/deb/bpu-hw-io-x5_<version>_arm64.deb
make check      # build + sparse + static scans, in the container
```

`make fetch` prepares the header tree once (`modules_prepare`): that walks
the whole kernel tree and takes tens of minutes on a small container, so
keep `.cache/` and you pay it once. CI publishes the built `.ko` as the
release asset on each `v*` tag.

No container? On an arm64 box with the stock headers:
`make -C /usr/src/linux-headers-6 ARCH=arm64 modules_prepare && make -C /usr/src/linux-headers-6 M=$PWD ARCH=arm64 modules`
(works in principle; the container path is what CI verifies).

## Install / verify / revert

```sh
./scripts/install-module.sh --host root@<board-ip>            # install + gates
./scripts/install-module.sh --host root@<board-ip> --verify   # read-only recheck
./scripts/install-module.sh --host root@<board-ip> --revert   # back to vendor
```

The `.ko` goes to `/lib/modules/$(uname -r)/updates/` (depmod order beats
the vendor copy in `extra/`) and is loaded at boot by the vendor
`hobot-modules-load.service`. `--revert` removes the file, reruns depmod,
reloads: a plain `rmmod` + `modprobe` is **not** a revert — while our file is
there it just loads ours again. `docs/try-it-out.md` is the full recipe.

## Prove it works

```sh
lsmod | grep bpu_hw_io_x5                  # ours loaded
cat /sys/module/bpu_hw_io_x5/srcversion    # equals your build's
dmesg | grep 'hw-io (open)'                # the module registered
ls -l /dev/bpu_ring                        # the lean ring node
```

`tests/ring_owner.c` checks the ring's session-ownership contract on the
live device: build it on the board (`gcc -O2 -Isrc tests/ring_owner.c -o
ring_owner`) and run it while a BPU session is held open. Exit 2 just means
no BPU session is live yet. The installer compiles and runs it as the
`ring_owner` gate either way. `tests/reset_check.c` issues `BPU_RESET` on an
open core and runs an inference on that same fd to check the reset path.

## When something is wrong

| symptom | meaning |
|---|---|
| `insmod`: unknown symbol | `bpu_framework` / `bpu_cores` are not loaded |
| vermagic gate FAIL | the `.ko` is for another kernel: rebuild |
| `loaded ... is not this build` | vendor module or stale install: run the installer again |
| `ring_owner ... SKIP exit 2` | normal when nothing holds a session yet |
| reset while another process is active | in-flight tasks are dropped by the reset, but the core recovers and later submissions work; no reboot needed |
| module absent after reboot | `systemctl is-enabled hobot-modules-load.service` must be `enabled`; `--verify` re-checks everything |

Trace without printk: `echo 1 > /sys/module/bpu_hw_io_x5/parameters/x5_trace`
then read `/sys/kernel/debug/bpu_hw_io/events`; the last-seen register window
is at `/sys/kernel/debug/bpu_hw_io/regs`.

## Layout and docs

```
src/      module source: hw-io layer, ABI mirrors, register map
tests/    ring_owner.c, reset_check.c, extra_ops_test.c (device checks), atomic_context.py (static scan)
scripts/  fetch-stock, build-module, build-deb, update-apt-repo,
          check-sparse, check, install-module
packaging/deb/  Debian maintainer scripts (postinst, prerm)
docs/     bpu-hw-io-spec.md, provenance.md, try-it-out.md
```

`docs/bpu-hw-io-spec.md` is the recovered register-level protocol; its §4
lists the eight documented deviations from the vendor object — read it
before reporting a behaviour difference. `docs/provenance.md` records the
reference inputs; licensing is GPL-2.0 (`LICENSE`, `NOTICE`).
