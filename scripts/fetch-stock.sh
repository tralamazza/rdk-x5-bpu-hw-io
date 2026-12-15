#!/usr/bin/env bash
# Download and verify the pinned stock kernel-headers deb, then extract the
# header tree this module builds against (the build needs its Module.symvers:
# the undefined symbols of bpu_hw_io_x5.ko - bpu_hw_io_register,
# bpu_core_push_done_id, bpu_core_hw_io_resource_alloc/_free - are exported by
# the vendor bpu_framework/bpu_cores modules, which only the stock headers
# package knows about).
#
# Runs inside the dev container (needs dpkg-deb, md5sum, python3).
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
CACHE=${CACHE:-$ROOT/.cache/stock}
ARCHIVE=${ARCHIVE:-https://archive.d-robotics.cc/ubuntu-rdk-x5}
INDEX_URL=$ARCHIVE/dists/jammy/main/binary-arm64/Packages

# pinned to the 2025-12-19 build set
# name version md5 (the md5 is pinned here, not taken from the downloaded index)
PINNED=(
  "hobot-kernel-headers 3.0.3-20251219115258 d5258fbb4e75bcc1a4243ba37ad55b66"
)

HDRS="$CACHE/linux-headers-6.1.83"
PREPARED_MARKER="$CACHE/.prepared-6.1.83"

# Cache fast path: the prepared header tree plus host tools are all the
# module build needs.  Skip download/extract/prepare when present.
if [ -f "$PREPARED_MARKER" ] && [ -x "$HDRS/scripts/basic/fixdep" ] && \
   [ -x "$HDRS/scripts/mod/modpost" ] && [ -f "$HDRS/Kbuild" ]; then
  echo "== prepared header tree already present"
  du -sh "$HDRS"
  exit 0
fi

mkdir -p "$CACHE"
echo "== fetching package index"
curl -fsSL --retry 3 "$INDEX_URL" -o "$CACHE/Packages.new"
mv "$CACHE/Packages.new" "$CACHE/Packages"

readarray -t RECORDS < <(python3 - "$CACHE/Packages" "${PINNED[@]}" <<'PY'
import sys
index = sys.argv[1]
want = {}
for spec in sys.argv[2:]:
    name, version, md5 = spec.split()
    want[(name, version)] = md5
records = {}
cur = {}
with open(index, encoding="utf-8", errors="replace") as f:
    for line in f:
        line = line.rstrip("\n")
        if not line:
            pkg = cur.get("Package")
            ver = cur.get("Version")
            if pkg and ver and (pkg, ver) in want:
                records[(pkg, ver)] = dict(cur)
            cur = {}
            continue
        if line.startswith(" "):
            continue
        key, _, value = line.partition(":")
        cur[key] = value.strip()
if cur:
    pkg = cur.get("Package")
    ver = cur.get("Version")
    if pkg and ver and (pkg, ver) in want:
        records[(pkg, ver)] = dict(cur)
for spec in sys.argv[2:]:
    name, version, md5 = spec.split()
    rec = records.get((name, version))
    if not rec:
        sys.exit("package not in index: %s %s" % (name, version))
    if rec.get("MD5sum") != md5:
        sys.exit("index MD5 mismatch for %s %s: index %s != pinned %s"
                 % (name, version, rec.get("MD5sum"), md5))
    print("%s\t%s\t%s\t%s\t%s" % (name, version, rec["Filename"],
                                  md5, rec["Size"]))
PY
)

if [ "${#RECORDS[@]}" -ne "${#PINNED[@]}" ]; then
  echo "error: expected ${#PINNED[@]} records, got ${#RECORDS[@]}" >&2
  exit 1
fi

for rec in "${RECORDS[@]}"; do
  IFS=$'\t' read -r name version filename md5 size <<<"$rec"
  deb="$CACHE/$(basename "$filename")"
  echo "== $name $version"
  if [ ! -f "$deb" ] || ! echo "$md5  $deb" | md5sum -c --status 2>/dev/null; then
    curl -fsSL --retry 3 -o "$deb.part" "$ARCHIVE/$filename"
    mv "$deb.part" "$deb"
  fi
  echo "$md5  $deb" | md5sum -c
  actual=$(stat -c %s "$deb")
  if [ "$actual" != "$size" ]; then
    echo "error: $deb size $actual != index $size" >&2
    exit 1
  fi
  root="$CACHE/root-$name"
  rm -rf "$root"
  mkdir -p "$root"
  dpkg-deb -x "$deb" "$root"
done

echo "== extracting kernel headers"
rm -rf "$HDRS"
cp -a "$CACHE/root-hobot-kernel-headers/usr/src/linux-headers-6.1.83" "$HDRS"
rm -rf "$CACHE"/root-*

# The stock deb ships full source Makefiles plus pre-generated headers, but
# omits the top-level Kbuild.  Without it, prepare0's
# `make -f scripts/Makefile.build obj=. prepare` includes the top-level
# Makefile instead of Kbuild and recurses forever.  The generated headers are
# already shipped, so a no-op prepare target is enough.
cat > "$HDRS/Kbuild" <<'EOF'
# SPDX-License-Identifier: GPL-2.0
PHONY += prepare
prepare:
	@:
EOF

# The stock deb ships the header tree without kbuild's own host tools (no
# fixdep, no modpost), and `make -C <tree> M=<module> modules` does not build
# them by itself. Build them once at extraction time with prepare0 (not
# modules_prepare: arm64's prepare also tries to rebuild the prebuilt vDSO
# and the header package omits its sources). The prepared tree is kept in
# .cache/ and restored from the GitHub Actions cache.
echo "== preparing kbuild tools (prepare0)"
make -C "$HDRS" ARCH=arm64 -j"$(nproc)" prepare0 >/dev/null
touch "$PREPARED_MARKER"

echo "== extracted"
du -sh "$HDRS"
