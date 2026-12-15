#!/usr/bin/env bash
# Build the out-of-tree bpu_hw_io_x5 module against the stock header tree.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
KDIR=${KDIR:-$ROOT/.cache/stock/linux-headers-6.1.83}

if [ ! -d "$KDIR" ]; then
    echo "error: kernel headers not found at $KDIR (run scripts/fetch-stock.sh)" >&2
    exit 1
fi

echo "== module build against $KDIR"
make -C "$KDIR" M="$ROOT" ARCH=arm64 V=0 modules

mkdir -p "$ROOT/build/module"
cp "$ROOT/src/bpu_hw_io_x5.ko" "$ROOT/build/module/"

# kbuild writes its objects into the source tree (M=$ROOT). Drop them once the
# module is copied so the tree stays exactly the tracked layout.
rm -f "$ROOT"/Module.symvers "$ROOT"/modules.order \
      "$ROOT"/.Module.symvers.cmd "$ROOT"/.modules.order.cmd
find "$ROOT/src" -maxdepth 1 -type f \
     \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' \
        -o -name '.*.cmd' \) -delete

modinfo "$ROOT/build/module/bpu_hw_io_x5.ko" | sed -n '1,12p'
