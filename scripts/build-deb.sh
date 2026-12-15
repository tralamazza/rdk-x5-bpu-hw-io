#!/usr/bin/env bash
# Build the Debian package from the already-built module (build/module/).
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

KO=${KO:-$ROOT/build/module/bpu_hw_io_x5.ko}
KERN=6.1.83
PKG=bpu-hw-io-x5
ARCH=arm64

if [ ! -f "$KO" ]; then
	echo "error: missing $KO (run: make module)" >&2
	exit 1
fi

VERSION=$(modinfo -F version "$KO" | head -1)
if [ -z "$VERSION" ]; then
	echo "error: cannot read module version from $KO" >&2
	exit 1
fi
DEB_VERSION=${DEB_VERSION:-${VERSION}-1}

OUT=$ROOT/build/deb
STAGE=$OUT/stage
DEB=$OUT/${PKG}_${DEB_VERSION}_${ARCH}.deb

rm -rf "$STAGE"
install -d "$STAGE/DEBIAN" \
	   "$STAGE/lib/modules/$KERN/updates" \
	   "$STAGE/usr/share/doc/$PKG"

install -m 0644 "$KO" "$STAGE/lib/modules/$KERN/updates/bpu_hw_io_x5.ko"
install -m 0644 LICENSE NOTICE README.md "$STAGE/usr/share/doc/$PKG/"
install -m 0644 LICENSE "$STAGE/usr/share/doc/$PKG/copyright"
install -m 0755 packaging/deb/postinst packaging/deb/prerm "$STAGE/DEBIAN/"

cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: $PKG
Version: $DEB_VERSION
Architecture: $ARCH
Maintainer: RDK X5 BPU hw-io maintainers <noreply@github.com>
Section: kernel
Priority: optional
Depends: kmod
Recommends: hobot-boot
Description: Open BPU hardware-I/O kernel module for the RDK X5
 GPL-2.0 replacement for the vendor bpu_hw_io_x5 driver on a stock RDK X5
 running the vendor Ubuntu image on kernel $KERN.  Loads on the stock
 bpu_framework/bpu_cores modules and adds /dev/bpu_ring, a lean single-owner
 submission ring.
CONTROL

# control md5sums for dpkg cleanliness
( cd "$STAGE" && find . -path ./DEBIAN -prune -o -type f -printf '%P\0' | \
	xargs -0 md5sum > DEBIAN/md5sums )

dpkg-deb --root-owner-group --build "$STAGE" "$DEB" >/dev/null
echo "$DEB"
