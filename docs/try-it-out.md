# Try it out

The tester recipe. You need a stock RDK X5 running the vendor Ubuntu image,
ssh root access to it, and either podman/docker on your build machine or gcc
plus the stock kernel headers on the board. Everything below writes
`root@<board-ip>`; substitute the board's real address - this repo stores no
board address anywhere, on purpose.

## 0. Prebuilt (no local build)

Releases include the `.ko`, `.deb`, and `SHA256SUMS`:

```sh
./scripts/install-module.sh --host root@<board-ip> --download
# or on the board:
sudo apt install ./bpu-hw-io-x5_<version>_arm64.deb
```

The signed APT repository instructions are in README ("Prebuilt install").

## 1. Build

Off the board (container, arm64 Linux or Apple silicon):

```sh
make fetch     # downloads + MD5-verifies one 26 MB deb -> .cache/stock/...
make module    # build/module/bpu_hw_io_x5.ko
make deb       # build/deb/bpu-hw-io-x5_<version>_arm64.deb
make sparse    # types, address spaces, lock context
```

On the board itself - unverified, but plausible because the stock image ships
gcc and the full header tree (`/usr/src/linux-headers-6` with its
`Module.symvers`):

```sh
make -C /usr/src/linux-headers-6 ARCH=arm64 modules_prepare   # once, if it lacks fixdep/modpost
make -C /usr/src/linux-headers-6 M=$PWD ARCH=arm64 modules
```

## 2. Install

```sh
./scripts/install-module.sh --host root@<board-ip>
```

Gates, in order: vermagic vs the board kernel, `bpu_framework` + `bpu_cores`
loaded, content-addressed upload, install into
`/lib/modules/$(uname -r)/updates/` + `depmod`, sha256 vs build, modprobe
resolves to `updates/`, boot loader enabled, live reload (srcversion + dmesg
marker + `/dev/bpu_ring`; skipped while the module is in use), ring-owner.
Then `--verify` is the same questions, asked read-only.

## 3. Prove it works

```sh
lsmod | grep bpu_hw_io_x5                  # ours is loaded
cat /sys/module/bpu_hw_io_x5/srcversion    # equals your build's
dmesg | grep 'hw-io (open)'                # the module announces itself
ls -l /dev/bpu_ring                        # the lean ring node
```

The behavioural gate (needs one live BPU session - a process holding the BPU
core open while the test runs - or it exits 2 = skip):

```sh
gcc -O2 -Isrc tests/ring_owner.c -o ring_owner && ./ring_owner
```

Vendor userspace on our driver - list the model dir and pick one your image
has; `perf` also accepts `--input_file F --frame_count N`:

```sh
ls /opt/hobot/model/x5/basic/
/usr/sbin/hrt_model_exec perf --model_file /opt/hobot/model/x5/basic/mobilenetv2_224x224_nv12.bin
```

That command measured 11.639 / 11.662 ms on this module against 11.637 ms on
the vendor module at pinned clocks: if it runs, the driver is a drop-in.

Reset check (opens the core, issues `BPU_RESET`, then runs an inference while
the fd stays open; reset still drops any in-flight work of other processes):

```sh
gcc -O2 -Isrc tests/reset_check.c -o reset_check
./reset_check
```

## 4. Back out

```sh
./scripts/install-module.sh --host root@<board-ip> --revert
```

Do not "just" `rmmod` + `modprobe`: while our file is the one modprobe
resolves, that reloads ours. The script removes the file, reruns depmod,
reloads, and passes only when the loaded module is not ours (the vendor build
carries no `srcversion`).

## 5. Reboots

Boot persistence is the enabled `hobot-modules-load.service` ->
`/etc/init.d/S70loadko` -> `modprobe bpu_hw_io_x5` by name; depmod order
keeps `updates/` ahead of the vendor `extra/` copy. On a stock board a normal
reboot proves it. Caveat: on a board whose boot path is managed through
miniboot, a warm `reboot` from Linux does not come back into the same rootfs
- there the honest persistence proof is a cold power cycle, then
`--verify`.
