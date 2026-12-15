#!/usr/bin/env bash
# Check the module with sparse: type and address-space correctness, and lock
# context (a spinlock acquired on one path and released on another, or a helper
# called without the lock it declares it needs). This is the only check in the
# repo that can see a lock discipline mistake without running the code.
#
# Runs inside the dev container (make sparse / make check); `C=2` asks kbuild to
# check every source of the module, not just what it rebuilds.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
KDIR=${KDIR:-$ROOT/.cache/stock/linux-headers-6.1.83}
OUT=$ROOT/build/sparse.txt

if [ ! -d "$KDIR" ]; then
    echo "error: kernel headers not found at $KDIR (run scripts/fetch-stock.sh)" >&2
    exit 1
fi
mkdir -p "$ROOT/build"

echo "== sparse against $KDIR"
rc=0
make -C "$KDIR" M="$ROOT" ARCH=arm64 C=2 CHECK=sparse modules >"$OUT" 2>&1 || rc=$?

# kbuild writes its objects into the source tree; keep the tree as tracked.
rm -f "$ROOT"/Module.symvers "$ROOT"/modules.order \
      "$ROOT"/.Module.symvers.cmd "$ROOT"/.modules.order.cmd
find "$ROOT/src" -maxdepth 1 -type f \
     \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' \
        -o -name '.*.cmd' \) -delete

# What is left after two known-noise classes:
#  - "unreplaced symbol": the header-only kernel package ships the
#    asm-generic/bitop templates without the cpp substitutions kbuild normally
#    generates for them, so sparse parses them literally. Nothing to do with this
#    module (none of the lines is in src/).
#  - "compiler differs": a gcc patch release apart from the one that built the
#    stock kernel; the same compiler family, and kbuild only warns.
grep -v "unreplaced symbol\|the compiler differs" "$OUT" |
    grep -E "error|warning:" >"$OUT.found" || true

if [ -s "$OUT.found" ]; then
    cat "$OUT.found"
    echo "SPARSE: FAIL ($(wc -l <"$OUT.found" | tr -d ' ') finding(s); full output $OUT)"
    exit 1
fi
if [ "$rc" != 0 ]; then
    tail -20 "$OUT"
    echo "SPARSE: FAIL (make exited $rc)"
    exit 1
fi
echo "SPARSE: PASS (types and lock context clean; $OUT)"
