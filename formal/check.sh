#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

WARPSPEC_BIN=${WARPSPEC_BIN:-warpspec}
WARPSPEC_BACKEND=${WARPSPEC_BACKEND:-interp}
WARPSPEC_THREADS=${WARPSPEC_THREADS:-1}

"$WARPSPEC_BIN" check \
  --cpu \
  --cpu-backend "$WARPSPEC_BACKEND" \
  --threads "$WARPSPEC_THREADS" \
  formal/LeanRing.tla formal/LeanRing.cfg
