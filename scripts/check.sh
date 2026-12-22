#!/usr/bin/env bash
# The whole host/container gate for this repository, in one command
# (`make check`). No board needed: everything here is static or compiles.
#
#  1. module build against the stock 6.1.83 header tree
#  2. sparse: address spaces and lock context (the only check that can see a
#     lock-discipline mistake without running the code)
#  3. the atomic-context scan over the module source
#  4. the ring-owner session gate still compiles against the ABI header
#  5. the module identity a release asset would carry (vermagic, depends,
#     srcversion)
#  6. a hygiene scan: no personal or machine-local path may ever be committed
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

./scripts/build-module.sh
./scripts/check-sparse.sh
python3 tests/atomic_context.py
python3 tests/test_atomic_context.py

mkdir -p build
gcc -O2 -Wall -Isrc tests/ring_owner.c -o build/ring-owner
echo "RING-OWNER: PASS (compiles against src/bpu_lean_abi.h)"
gcc -O2 -Wall -Isrc tests/reset_check.c -o build/reset-check
echo "RESET-CHECK: PASS (compiles)"

echo "== module identity"
modinfo build/module/bpu_hw_io_x5.ko |
	sed -n '/^filename\|^vermagic\|^depends\|^srcversion/p'

echo "== personal-path scan"
# Anything matching here is a developer's local board address, serial device,
# scratch directory or home path that must never ship. The bracketed letters
# keep the patterns from matching this script's own source; do not "simplify"
# them away or the scan fails on itself forever.
# The project's own public GitHub repo/Pages URLs are allowed; other user
# names or machine-local paths are not.
if grep -rnE "192\.168|cu\.usbserial|/root/b[i]p|/[U]sers/|tralama[z]za" \
	--exclude-dir=.git --exclude-dir=build --exclude-dir=.cache . |
	grep -vE "github\.com/tralamazza/rdk-x5-bpu-hw-io|tralamazza\.github\.io/rdk-x5-bpu-hw-io|GITHUB_REPO:-tralamazza/rdk-x5-bpu-hw-io"; then
	echo "CHECK: FAIL (a personal or machine-local path is committed above)"
	exit 1
fi

echo "CHECK: PASS"
