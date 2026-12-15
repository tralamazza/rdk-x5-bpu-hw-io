# Provenance

This repository contains an independently written GPL-2.0 implementation of
the RDK X5 BPU hardware-I/O layer. The following external inputs were used; none of the
proprietary binaries or debs are committed.

## Public GPL kernel sources (reference and ABI)

- Repository: <https://github.com/D-Robotics/x5-kernel>, branch `main`
  (`Makefile`: VERSION 6, PATCHLEVEL 1, SUBLEVEL 83).
- Files consulted:
  - `drivers/soc/hobot/bpu/bpu.h`
  - `drivers/soc/hobot/bpu/bpu_core.h`
  - `drivers/soc/hobot/bpu/bpu_core.c`
  - `drivers/soc/hobot/bpu/bpu_drv.c`
  - `drivers/soc/hobot/bpu/bpu_ctrl.c`
  - `include/uapi/hobot/bpu.h`
  - `include/uapi/ion.h`
  - `drivers/staging/android/ion/hobot_ion.c`
- `src/bpu_framework_abi.h` reproduces the layout of the public GPL
  structures above (GPL-2.0). It is not derived from the proprietary object.

## Vendor hardware-I/O object (specification only)

- URL:
  `https://raw.githubusercontent.com/D-Robotics/x5-hobot-drivers/main/bpu-hw_io/bpu_hw_io_x5.o_shipped`
- SHA-256: `b990bdd864bfef306116bc9af32d261340b4a84a733527610ea9e1f2fb3ace25`
- Size: 367,288 bytes; ELF64 relocatable aarch64, with DWARF,
  `license=Proprietary`.
- Used only as an executable specification: it was disassembled by hand
  (`objdump -d`, `readelf` for the `bpu_hw_io_t` initializer) to recover
  function boundaries, register offsets, ring arithmetic and that initializer.
  No source code or object code from it is copied, linked or redistributed.

## Stock packages (2025-12-19 build set)

Archive root: `http://archive.d-robotics.cc/ubuntu-rdk-x5`, index
`dists/jammy/main/binary-arm64/Packages`. `scripts/fetch-stock.sh` downloads
and MD5-verifies `hobot-kernel-headers`, the only package this repository
builds against; `hobot-boot` is the deb whose `bpu_framework.ko` and
`bpu_cores.ko` the module links against at runtime (both are present on a
stock board). The set is pinned to a single build date so the header tree and
the vendor modules seen on the board come from one generation.

| Package | Version | Size | MD5 |
|---|---|---|---|
| hobot-boot | 3.0.10-20251219112904 | 41,033,614 | f631ddec51dc0ab1bdb844937a9fea8d |
| hobot-kernel-headers | 3.0.3-20251219115258 | 26,417,898 | d5258fbb4e75bcc1a4243ba37ad55b66 |
