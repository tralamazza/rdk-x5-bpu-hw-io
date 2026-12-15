#!/usr/bin/env bash
# Add/refresh .deb(s) in a static Debian/Ubuntu APT repository directory and
# optionally sign it.  Usage:
#   scripts/update-apt-repo.sh REPO_DIR DEB [DEB...]
# Signing (optional):
#   APT_GPG_PRIVATE_KEY="$(cat key.asc)" [APT_GPG_PASSPHRASE=...]
#   or APT_GPG_KEY_FILE=/path/to/key.asc
set -euo pipefail

REPO=${1:?usage: $0 REPO_DIR DEB [DEB...]}
shift
[ "$#" -ge 1 ] || { echo "usage: $0 REPO_DIR DEB [DEB...]" >&2; exit 2; }

SUITE=${APT_SUITE:-jammy}
COMPONENT=${APT_COMPONENT:-main}
ARCH=arm64
POOL_REL=pool/$COMPONENT/b/bpu-hw-io-x5

command -v dpkg-scanpackages >/dev/null 2>&1 || {
	echo "error: dpkg-scanpackages not found (install dpkg-dev)" >&2
	exit 1
}
command -v python3 >/dev/null 2>&1 || {
	echo "error: python3 not found" >&2
	exit 1
}

mkdir -p "$REPO/$POOL_REL" "$REPO/dists/$SUITE/$COMPONENT/binary-$ARCH"
for deb in "$@"; do
	[ -f "$deb" ] || { echo "error: missing $deb" >&2; exit 1; }
	cp -f "$deb" "$REPO/$POOL_REL/"
done

cd "$REPO"
BIN_REL=$COMPONENT/binary-$ARCH
dpkg-scanpackages -m pool > "dists/$SUITE/$BIN_REL/Packages"
gzip -9 -n -c "dists/$SUITE/$BIN_REL/Packages" > "dists/$SUITE/$BIN_REL/Packages.gz"

python3 - "$SUITE" "$COMPONENT" "$ARCH" <<'PY'
import hashlib
import os
import sys
from email.utils import formatdate

suite, comp, arch = sys.argv[1:4]
date = formatdate(usegmt=True)


def digest(path, algo):
    h = hashlib.new(algo)
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest(), os.path.getsize(path)


def write_release(path, entries, top):
    lines = [
        "Origin: bpu-hw-io-x5",
        "Label: bpu-hw-io-x5",
        "Suite: %s" % suite,
        "Codename: %s" % suite,
        "Date: %s" % date,
        "Architectures: %s" % arch,
        "Components: %s" % comp,
    ]
    if top:
        lines.append("Description: Open BPU hardware-I/O module for the RDK X5")
    for algo, label in (("md5", "MD5Sum"), ("sha1", "SHA1"), ("sha256", "SHA256")):
        lines.append("%s:" % label)
        for rel in entries:
            d, size = digest(rel, algo)
            lines.append(" %s %d %s" % (d, size, os.path.relpath(rel, "dists/" + suite)))
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


binrel = "dists/%s/%s/binary-%s" % (suite, comp, arch)
# The component Release is written first so the top-level Release can hash it.
write_release(
    binrel + "/Release",
    [binrel + "/Packages", binrel + "/Packages.gz"],
    False,
)
write_release(
    "dists/%s/Release" % suite,
    [
        "dists/%s/%s/Packages" % (suite, comp + "/binary-" + arch),
        "dists/%s/%s/Packages.gz" % (suite, comp + "/binary-" + arch),
        "dists/%s/%s/Release" % (suite, comp + "/binary-" + arch),
    ],
    True,
)
PY

KEY=${APT_GPG_PRIVATE_KEY:-}
if [ -z "$KEY" ] && [ -n "${APT_GPG_KEY_FILE:-}" ]; then
	KEY=$(cat "$APT_GPG_KEY_FILE")
fi
if [ -n "$KEY" ]; then
	command -v gpg >/dev/null 2>&1 || {
		echo "error: gpg not found (install gnupg)" >&2
		exit 1
	}
	export GNUPGHOME=$(mktemp -d)
	trap 'gpgconf --kill gpg-agent 2>/dev/null || true; rm -rf "$GNUPGHOME"' EXIT
	printf '%s\n' "$KEY" | gpg --batch --quiet --import
	KEYID=$(gpg --batch --with-colons --list-secret-keys | \
		awk -F: '$1 == "sec" { print $5; exit }')
	[ -n "$KEYID" ] || { echo "error: no secret key after import" >&2; exit 1; }
	PASS_ARGS=()
	if [ -n "${APT_GPG_PASSPHRASE:-}" ]; then
		PASS_ARGS=(--pinentry-mode loopback --passphrase "$APT_GPG_PASSPHRASE")
	fi
	gpg --batch --yes "${PASS_ARGS[@]}" --local-user "$KEYID" \
		--clearsign -o "dists/$SUITE/InRelease" "dists/$SUITE/Release"
	gpg --batch --yes "${PASS_ARGS[@]}" --local-user "$KEYID" \
		-abs -o "dists/$SUITE/Release.gpg" "dists/$SUITE/Release"
	gpg --batch --export --armor "$KEYID" > bpu-hw-io-x5.asc
	gpg --batch --export "$KEYID" > bpu-hw-io-x5.gpg
	echo "signed APT repo with key $KEYID"
else
	rm -f "dists/$SUITE/InRelease" "dists/$SUITE/Release.gpg" bpu-hw-io-x5.asc bpu-hw-io-x5.gpg
	echo "warning: APT_GPG_PRIVATE_KEY not set; repository left unsigned" >&2
fi

echo "== APT repository updated: $REPO"
find dists -type f | sort
