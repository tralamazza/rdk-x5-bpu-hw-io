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
rm -rf "$CACHE/linux-headers-6.1.83"
cp -a "$CACHE/root-hobot-kernel-headers/usr/src/linux-headers-6.1.83" \
      "$CACHE/linux-headers-6.1.83"

# The stock deb ships the header tree without kbuild's own host tools (no
# fixdep, no modpost), and `make -C <tree> M=<module> modules` does not build
# them by itself. Build them once at extraction time - the same set the
# reference build environment has - or the module build dies on
# "scripts/basic/fixdep: not found". This walk over the whole tree is slow
# (tens of minutes on four cores); it is why the .cache/ tree is kept.
# -j here is safe on its own (peak a few hundred MB per cc1) but do NOT run
# other kernel compiles concurrently on a <=4 GiB VM - that is how cc1 gets
# OOM-killed.
echo "== preparing kbuild tools (modules_prepare)"
make -C "$CACHE/linux-headers-6.1.83" ARCH=arm64 -j"$(nproc)" modules_prepare >/dev/null

echo "== extracted"
du -sh "$CACHE/linux-headers-6.1.83"
