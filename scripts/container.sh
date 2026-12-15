#!/usr/bin/env bash
# Run a command inside the arm64 Linux dev container with the repo mounted.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
PODMAN=${PODMAN:-podman}
# Bump the tag when Dockerfile.dev changes: the image is only built when the name
# is missing, so a stale tag silently keeps the old package set.
IMAGE=${IMAGE:-rdk-x5-hw-io-dev:v2}

if ! $PODMAN info >/dev/null 2>&1; then
    echo "== starting podman machine" >&2
    $PODMAN machine start >&2
fi

if ! $PODMAN image exists "$IMAGE"; then
    echo "== building $IMAGE" >&2
    # Pin the arch: a cached ubuntu:22.04 pulled for another tool may be amd64, and
    # an amd64 container silently gives an x86 gcc that cannot build aarch64 code.
    $PODMAN build --platform=linux/arm64 -t "$IMAGE" -f "$ROOT/Dockerfile.dev" "$ROOT" >&2
fi

exec $PODMAN run --rm -i \
    -v "$ROOT:/work" -w /work \
    -e CACHE="${CACHE:-/work/.cache/stock}" \
    "$IMAGE" "$@"
