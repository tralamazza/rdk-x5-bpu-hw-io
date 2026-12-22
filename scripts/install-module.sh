#!/usr/bin/env bash
# Swap the open bpu_hw_io_x5 module into a stock RDK X5 board and back out.
#
# What survives a power cycle, and what restores it:
#
#   /lib/modules/$(uname -r)/updates/bpu_hw_io_x5.ko
#       hobot-modules-load.service (enabled, oneshot) runs /etc/init.d/S70loadko,
#       which does `modprobe bpu_hw_io_x5` - by name, never by path. depmod's
#       search order puts updates/ ahead of the vendor's extra/ copy, so
#       installing there replaces the driver at boot and leaves the vendor file
#       (owned by the hobot-boot deb) untouched.
#
# --verify is read-only for the install state and answers "is the board what
# this build would install".
#
# Reverting is NOT a plain rmmod + modprobe: while our file is the one modprobe
# resolves, a reload just loads ours again. The file has to go, then depmod has
# to be retold, and only then can the vendor build load - this script does it in
# that order and proves the result by srcversion.
#
# A warm `reboot` from Linux does not come back into the same rootfs on a board
# whose boot path is managed through miniboot, so the persistence proof there is
# a cold power cycle; --verify after one says whether the boot path did its job.
#
# usage: scripts/install-module.sh --host root@<board-ip> [--module F]
#        [--download] [--release TAG] [--verify] [--revert]
#        [--smoke-cmd 'CMD']
#
#   --host       ssh target, e.g. root@192.0.2.10 (required; no default)
#   --module     the .ko to install (default build/module/bpu_hw_io_x5.ko)
#   --download   fetch the prebuilt .ko + SHA256SUMS from GitHub Releases
#                instead of using a local build (use --release TAG to pin a tag)
#   --release    release tag to fetch with --download (default: latest)
#   --verify     read-only: loaded module, modprobe resolution, boot loader,
#                vendor modules, installed sha256 vs build, ring-owner test
#   --revert     remove our module and load the vendor's again. Our module and
#                the vendor userspace interoperate (see README); what cannot run
#                on the vendor module is this repo's ring test (no /dev/bpu_ring).
#   --smoke-cmd  opt-in: run CMD as root on the board after the reload
set -uo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd) || exit 1
[ -n "$ROOT" ] || exit 1
cd "$ROOT" || exit 1

BOARD=${BOARD:-}
MOD=$ROOT/build/module/bpu_hw_io_x5.ko
MODE=install
SMOKE_CMD=${SMOKE_CMD:-}
DOWNLOAD=0
RELEASE_TAG=${RELEASE_TAG:-latest}
GITHUB_REPO=${GITHUB_REPO:-tralamazza/rdk-x5-bpu-hw-io}

usage() {
	awk 'NR > 1 { if ($0 !~ /^#/) exit; sub(/^# ?/, ""); print }' "$0"
	exit 2
}

while [ $# -gt 0 ]; do
	case "$1" in
	--host) BOARD=${2:-}; shift 2 ;;
	--module) MOD=${2:-}; shift 2 ;;
	--download) DOWNLOAD=1; shift ;;
	--release) RELEASE_TAG=${2:-}; shift 2 ;;
	--verify) MODE=verify; shift ;;
	--revert) MODE=revert; shift ;;
	--smoke-cmd) SMOKE_CMD=${2:-}; shift 2 ;;
	-h|--help) usage ;;
	*) echo "install-module: unknown argument $1" >&2; usage ;;
	esac
done
if [ -z "$BOARD" ]; then
	echo "install-module: --host root@<board-ip> is required (no default address on purpose)" >&2
	usage
fi

STAMP=$(date +%Y%m%d-%H%M%S)
LOGDIR=$ROOT/build/logs
LOG=$LOGDIR/install-module-$STAMP.log
mkdir -p "$LOGDIR"
: >"$LOG"

NAMES=()
STATES=()
NOTES=()
FAILED=0

say() { printf '%s\n' "$*"; printf '%s\n' "$*" >>"$LOG"; }

if [ "$DOWNLOAD" = 1 ] && [ "$MODE" != revert ]; then
	if ! command -v curl >/dev/null 2>&1; then
		say "install-module: --download needs curl"
		exit 2
	fi
	DL_DIR=$ROOT/build/download
	DL_NAME=bpu_hw_io_x5-6.1.83.ko
	if [ "$RELEASE_TAG" = latest ]; then
		DL_BASE=https://github.com/$GITHUB_REPO/releases/latest/download
	else
		DL_BASE=https://github.com/$GITHUB_REPO/releases/download/$RELEASE_TAG
	fi
	mkdir -p "$DL_DIR"
	say "== download $DL_BASE/$DL_NAME ($RELEASE_TAG)"
	if ! curl -fsSL --retry 3 -o "$DL_DIR/$DL_NAME.part" "$DL_BASE/$DL_NAME" ||
	   ! curl -fsSL --retry 3 -o "$DL_DIR/SHA256SUMS" "$DL_BASE/SHA256SUMS"; then
		rm -f "$DL_DIR/$DL_NAME.part"
		say "install-module: release download failed"
		exit 2
	fi
	mv "$DL_DIR/$DL_NAME.part" "$DL_DIR/$DL_NAME"
	if ! awk -v f="$DL_NAME" '$2 == f { print }' "$DL_DIR/SHA256SUMS" 	     > "$DL_DIR/$DL_NAME.sha256" ||
	   [ ! -s "$DL_DIR/$DL_NAME.sha256" ] ||
	   ! ( cd "$DL_DIR" && shasum -a 256 -c "$DL_NAME.sha256" >/dev/null ); then
		say "install-module: SHA256SUMS verification failed for $DL_NAME"
		exit 2
	fi
	MOD=$DL_DIR/$DL_NAME
	say "  $DL_NAME downloaded and sha256 verified"
fi

gate() { # gate NAME PASS|FAIL|SKIP NOTE
	NAMES+=("$1"); STATES+=("$2"); NOTES+=("$3")
	printf '%-15s %-4s %s\n' "$1" "$2" "$3" | tee -a "$LOG"
	[ "$2" = "FAIL" ] && FAILED=$((FAILED + 1))
	return 0
}

rsh() { ssh -o BatchMode=yes -o ConnectTimeout=10 "$BOARD" "$1" 2>&1; }

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }

remote_sha() { rsh "sha256sum $1 2>/dev/null | cut -d' ' -f1"; }

put() { # put LOCAL REMOTE: content-addressed, verified after the copy
	local want have
	want=$(sha "$1")
	have=$(remote_sha "$2")
	if [ "$have" = "$want" ]; then
		say "  ${2##*/} unchanged"
		return 0
	fi
	scp -q "$1" "$BOARD:$2" || return 1
	have=$(remote_sha "$2")
	if [ "$have" != "$want" ]; then
		say "  ${2##*/} transfer corrupted"
		return 1
	fi
	say "  ${2##*/} sent ${want:0:12}"
}

short() { printf '%s' "${1:0:12}"; }

report() {
	say ""
	say "== $MODE summary (log: ${LOG#$ROOT/})"
	local i=0
	while [ "$i" -lt "${#NAMES[@]}" ]; do
		printf '%-15s %-4s %s\n' "${NAMES[$i]}" "${STATES[$i]}" "${NOTES[$i]}"
		i=$((i + 1))
	done
	if [ "$FAILED" = 0 ]; then
		say "INSTALL-MODULE: $MODE ok"
	else
		say "INSTALL-MODULE: $MODE FAILED ($FAILED)"
		exit 1
	fi
	exit 0
}

# ------------------------------------------------------------ board state
KERN=$(rsh "uname -r")
case "$KERN" in
6.*) ;;
*)
	say "install-module: cannot read the board kernel from $BOARD: $KERN"
	exit 2
	;;
esac
UPDATES=/lib/modules/$KERN/updates/bpu_hw_io_x5.ko

say "board: $BOARD   kernel: $KERN   mode: $MODE   log: ${LOG#$ROOT/}"

# Identity, not size, is the discriminator: /sys/module/.../srcversion is the
# build's own stamp, while the loaded size moves with the code and with module
# parameters (the event rings are allocated only while x5_trace is on). The
# refcount and user list decide whether reloading is safe at all.
MODINFO_STATE=$(rsh "lsmod | awk '\$1==\"bpu_hw_io_x5\"{print \$2, \$3, \$4}'")
read -r MODSZ MODREF MODUSED <<EOF
$MODINFO_STATE
EOF
MODSRC=""
[ -f "$MOD" ] && MODSRC=$(strings "$MOD" | sed -n 's/^srcversion=//p' | head -1)
LOADSRC=$(rsh "cat /sys/module/bpu_hw_io_x5/srcversion 2>/dev/null")
DMARK=$(rsh "dmesg | grep -c 'hw-io (open)' || true")
RESOLVED=$(rsh "modinfo -n bpu_hw_io_x5 2>/dev/null")
LOADER=$(rsh "systemctl is-enabled hobot-modules-load.service 2>&1 | tail -1")

if [ "$MODE" != "revert" ] && [ ! -f "$MOD" ]; then
	say "install-module: missing $MOD (run: make module)"
	exit 2
fi

framework_gate() { # our links resolve only if the vendor modules are loaded
	local fw m miss=0
	fw=$(rsh "lsmod | awk '\$1==\"bpu_framework\"||\$1==\"bpu_cores\"{print \$1}' | tr '\n' ' '")
	for m in bpu_framework bpu_cores; do
		case " $fw " in
		*" $m "*) ;;
		*) miss=1 ;;
		esac
	done
	if [ "$miss" = 0 ]; then
		gate framework PASS "vendor modules loaded: ${fw% }"
	else
		gate framework FAIL "insmod cannot resolve without bpu_framework and bpu_cores (deb hobot-boot): saw '${fw:-none}'"
	fi
}

loaded_gate() {
	if [ -n "$MODSRC" ] && [ "$LOADSRC" = "$MODSRC" ]; then
		gate loaded PASS "our module in memory (srcversion $LOADSRC, $MODSZ B, refcount ${MODREF:-?}${MODUSED:+, $MODUSED})"
	elif [ -z "$MODSZ" ]; then
		gate loaded FAIL "bpu_hw_io_x5 is not loaded at all"
	else
		gate loaded FAIL "loaded srcversion '${LOADSRC:-none}' is not this build '$MODSRC' ($MODSZ B): vendor module or a stale install"
	fi
}

resolves_gate() {
	case "$RESOLVED" in
	*/updates/*) gate resolves PASS "modprobe resolves to $RESOLVED" ;;
	*) gate resolves FAIL "modprobe resolves to '${RESOLVED:-nothing}' (depmod order, or no file)" ;;
	esac
}

loader_gate() {
	if [ "$LOADER" = enabled ]; then
		gate loader PASS "hobot-modules-load.service enabled: modprobe bpu_hw_io_x5 at boot"
	else
		gate loader FAIL "hobot-modules-load.service is '$LOADER': nothing loads it at boot"
	fi
}

reload_gate() {
	if [ "${MODREF:-0}" != "0" ]; then
		gate reload SKIP "module in use (refcount ${MODREF:-?}${MODUSED:+, $MODUSED}): installed file is correct; reload deferred to whoever releases it or to the next boot"
		return
	fi
	local before now_src now_mark have_ring
	before=$DMARK
	rsh "rmmod bpu_hw_io_x5 2>&1; systemctl restart hobot-modules-load.service 2>&1 || modprobe bpu_hw_io_x5 2>&1; true" >>"$LOG" 2>&1
	now_src=$(rsh "cat /sys/module/bpu_hw_io_x5/srcversion 2>/dev/null")
	now_mark=$(rsh "dmesg | grep -c 'hw-io (open)' || true")
	have_ring=$(rsh "ls /dev/bpu_ring 2>/dev/null")
	if [ "$now_src" = "$MODSRC" ] && [ "$now_mark" -gt "$before" ] && [ -n "$have_ring" ]; then
		gate reload PASS "our module live: srcversion $now_src, dmesg marker $before->$now_mark, /dev/bpu_ring present"
	else
		# never leave the board driverless: whatever happened, put a module back
		rsh "modprobe bpu_hw_io_x5 2>&1; true" >>"$LOG" 2>&1
		gate reload FAIL "after reload srcversion '${now_src:-none}' (want $MODSRC), dmesg marker $before->$now_mark, ring '${have_ring:-absent}'; modprobe re-run so the board is not left driverless"
	fi
}

ring_owner_gate() { # stage the gate, build it on the board, run it
	local rc out
	rsh "mkdir -p /tmp/bpu-hw-io-check" >/dev/null
	if ! put tests/ring_owner.c /tmp/bpu-hw-io-check/ring_owner.c ||
		! put src/bpu_lean_abi.h /tmp/bpu-hw-io-check/bpu_lean_abi.h; then
		gate ring_owner FAIL "could not stage tests/ring_owner.c on the board"
		return
	fi
	out=$(rsh "command -v gcc >/dev/null 2>&1 || exit 3
	gcc -O2 -Wall -I/tmp/bpu-hw-io-check /tmp/bpu-hw-io-check/ring_owner.c -o /tmp/bpu-hw-io-check/ring_owner \
		&& /tmp/bpu-hw-io-check/ring_owner")
	rc=$?
	case "$rc" in
	0) gate ring_owner PASS "session-owner checks passed against the live ring" ;;
	2) gate ring_owner SKIP "exit 2 = no live BPU session (hold the core open while running the test)" ;;
	3) gate ring_owner SKIP "no gcc on the board: build tests/ring_owner.c yourself (gcc -O2 -Isrc)" ;;
	*) gate ring_owner FAIL "ring_owner exit $rc: $(printf '%s\n' "$out" | tail -1)" ;;
	esac
}

smoke_gate() { # opt-in vendor-userspace round trip, run as root on the board
	local out
	[ -n "$SMOKE_CMD" ] || return
	out=$(rsh "$SMOKE_CMD")
	if [ $? -eq 0 ]; then
		gate smoke PASS "'$SMOKE_CMD' exit 0: $(printf '%s\n' "$out" | tail -1)"
	else
		gate smoke FAIL "'$SMOKE_CMD': $(printf '%s\n' "$out" | tail -1)"
	fi
}

# ------------------------------------------------------------------ revert
if [ "$MODE" = "revert" ]; then
	if [ "${MODREF:-0}" != "0" ]; then
		gate revert FAIL "bpu_hw_io_x5 is in use (refcount ${MODREF:-?}${MODUSED:+, $MODUSED}): stop whatever holds /dev/bpu_ring"
		report
	fi
	# modprobe on its own is a no-op while ours is still the file it resolves:
	# the file has to go, then depmod, then the loaded one, before the vendor
	# build can load.
	rsh "rm -f $UPDATES && depmod -a $KERN && { rmmod bpu_hw_io_x5 2>&1; true; } && modprobe bpu_hw_io_x5" >>"$LOG" 2>&1
	sz=$(rsh "lsmod | awk '\$1==\"bpu_hw_io_x5\"{print \$2}'")
	vsrc=$(rsh "cat /sys/module/bpu_hw_io_x5/srcversion 2>/dev/null")
	if [ -n "$sz" ] && [ "${vsrc:-none}" != "${MODSRC:-}" ]; then
		gate revert PASS "vendor module loaded ($sz B, srcversion ${vsrc:-none}); it has no /dev/bpu_ring, so this repo's ring test cannot run on it (vendor userspace does)"
	else
		gate revert FAIL "after removing ours, lsmod shows '${sz:-nothing}' with srcversion '${vsrc:-none}' - expected a build that is not ours (${MODSRC:-unknown})"
	fi
	report
fi

# ------------------------------------------------------------------ verify
if [ "$MODE" = "verify" ]; then
	loaded_gate
	resolves_gate
	loader_gate
	framework_gate
	want=$(sha "$MOD"); have=$(remote_sha "$UPDATES")
	[ "$have" = "$want" ] &&
		gate module PASS "$UPDATES $(short "$want") == build" ||
		gate module FAIL "$UPDATES '$(short "$have")' != build $(short "$want")"
	ring_owner_gate
	report
fi

# ----------------------------------------------------------------- install
VERMAGIC=$(strings "$MOD" | sed -n 's/^vermagic=//p' | head -1)
case "$VERMAGIC" in
"$KERN "*) gate vermagic PASS "vermagic '$VERMAGIC' matches the board" ;;
*)
	gate vermagic FAIL "$MOD is for '$VERMAGIC', the board runs $KERN: rebuild for this kernel"
	report
	;;
esac
framework_gate

say "== upload (content-addressed)"
TMP=/tmp/bpu-hw-io-install
BK=/root/bpu-hw-io-backup/$STAMP
rsh "mkdir -p $TMP $BK" >/dev/null
if ! put "$MOD" "$TMP/bpu_hw_io_x5.ko"; then
	gate upload FAIL "transfer failed or corrupted; nothing installed"
	report
fi
gate upload PASS "module in $TMP, sha256 verified"

# Back up what is about to be replaced. The vendor .ko in extra/ is never
# touched, so --revert always has something to fall back to.
rsh "cp -a $UPDATES $BK/ 2>/dev/null; true" >/dev/null
say "== install (previous copy in $BK)"
out=$(rsh "set -e
	mkdir -p /lib/modules/$KERN/updates
	install -m 644 $TMP/bpu_hw_io_x5.ko $UPDATES
	depmod -a $KERN")
if [ $? -ne 0 ]; then
	gate install FAIL "$out"
	report
fi
gate install PASS "module into $UPDATES (+depmod)"

want=$(sha "$MOD"); have=$(remote_sha "$UPDATES")
[ "$have" = "$want" ] &&
	gate module PASS "installed module $(short "$want") == build" ||
	gate module FAIL "installed module '$(short "$have")' != build"
RESOLVED=$(rsh "modinfo -n bpu_hw_io_x5 2>/dev/null")
resolves_gate
loader_gate

# ------------------------------------------------------------------ reload
reload_gate

# ------------------------------------------------------- ring + smoke test
ring_owner_gate
smoke_gate
rsh "rm -rf $TMP" >/dev/null
report
