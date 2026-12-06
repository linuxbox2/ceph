#!/bin/bash
#
# Two nfs-ganesha gateways over a vstart cluster, checked through the
# kernel NFS client:  what one gateway's client changes, the other's
# client sees (FSIO design §4.4, §4.6) -- librgw's invalidation, FSAL_RGW's
# up-call, mdcache's attr_generation, end to end.
#
# Usage (from the build directory, as root, the cluster up and ganesha
# installed by ganesha-vstart.sh --rebuild):
#   sudo ../src/script/rgw/ganesha-gateways.sh MODE [LOGDIR]
#
#   reliable   both exports FSIO_Delivery = reliable:  each change shows on
#              the other gateway once the call that made it returns
#   relaxed    both relaxed:  each shows within a bounded retry
#   conflict   one gateway, a reliable export of "/" and a relaxed one:
#              librgw's conflicting-exports rule fails the second
#
# Gateway A is ganesha-vstart.sh's instance 0 (port 2049), B instance 1
# (2050).  Client A mounts A;  client B mounts B with noac, so each of its
# checks asks its gateway.  LOGDIR, if given, receives both gateways' logs.
# The last line is "N of M checks as expected".
#
# The clients mount their gateways on this host:  an NFS loopback mount,
# which can deadlock under memory pressure (the client's writeback waiting
# on a server that needs memory to answer).  Enough for these few small
# files;  not a load test.

set -uo pipefail

MODE="${1:-}"
LOGDIR="${2:-}"
case "$MODE" in
	reliable|relaxed|conflict) ;;
	*) echo "usage: $0 reliable|relaxed|conflict [LOGDIR]" >&2; exit 2 ;;
esac
if [[ $(id -u) -ne 0 ]]; then
	echo "error: run as root (sudo)" >&2
	exit 2
fi

BUILD_DIR="$(pwd)"
VSTART="$(dirname "$0")/ganesha-vstart.sh"
MNT="$BUILD_DIR/out/ganesha-mnt"
A="$MNT/a"
B="$MNT/b"
GANESHA_ARGS=(--log quiet --debug-rgw 10)

copy_logs() {
	[[ -n "$LOGDIR" ]] || return 0
	mkdir -p "$LOGDIR"
	cp -f "$BUILD_DIR"/out/ganesha.log "$BUILD_DIR"/out/ganesha-librgw.log \
		"$LOGDIR"/ 2>/dev/null || true
	cp -f "$BUILD_DIR"/out/ganesha-1.log "$BUILD_DIR"/out/ganesha-1-librgw.log \
		"$LOGDIR"/ 2>/dev/null || true
	chown -R "${SUDO_USER:-root}" "$LOGDIR" 2>/dev/null || true
}

# stop GDIR [ARGS]:  ganesha-vstart.sh's stop;  a gateway still running
# after it has its every thread's stack written beside the logs, then is
# killed, so the next pass can start
stop_gateway() {
	local gdir="$1" pid
	shift
	pid="$(cat "$gdir/ganesha.pid" 2>/dev/null || true)"
	"$VSTART" --stop "$@" > /dev/null 2>&1
	if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
		echo "FAIL  ganesha pid $pid did not stop;  its stacks:  ${LOGDIR:-out}/ganesha-hang-$pid.txt"
		hung=1
		mkdir -p "${LOGDIR:-$BUILD_DIR/out}"
		gdb -p "$pid" -batch -ex "thread apply all bt" \
			> "${LOGDIR:-$BUILD_DIR/out}/ganesha-hang-$pid.txt" 2>&1
		kill -9 "$pid" 2>/dev/null
		rm -f "$gdir/ganesha.pid"
	fi
}

cleanup() {
	umount "$A" 2>/dev/null || umount -f -l "$A" 2>/dev/null
	umount "$B" 2>/dev/null || umount -f -l "$B" 2>/dev/null
	stop_gateway "$BUILD_DIR/out/ganesha"
	stop_gateway "$BUILD_DIR/out/ganesha-1" --instance 1
	copy_logs
	[[ $hung -eq 0 ]] || exit 1
}
trap cleanup EXIT

checks=0
passed=0
hung=0

# conflict:  the second export's mount fails, the first serves
if [[ "$MODE" == conflict ]]; then
	: > "$BUILD_DIR/out/ganesha.log"
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable \
		--extra-export relaxed --daemon > /dev/null
	checks=$((checks + 1))
	if grep -aq "conflicting FSIO_Delivery" "$BUILD_DIR/out/ganesha.log"; then
		echo "ok    the relaxed export of / beside a reliable one fails its mount"
		passed=$((passed + 1))
	else
		echo "FAIL  no conflicting-exports failure in out/ganesha.log"
	fi
	mkdir -p "$A"
	checks=$((checks + 1))
	if mount -t nfs -o vers=4.2 localhost:/ "$A" && ls "$A" > /dev/null; then
		echo "ok    the reliable export serves"
		passed=$((passed + 1))
	else
		echo "FAIL  the reliable export does not mount"
	fi
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery "$MODE" --daemon > /dev/null ||
	{ echo "error: gateway A did not start" >&2; exit 1; }
"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery "$MODE" --instance 1 \
	--daemon > /dev/null ||
	{ echo "error: gateway B did not start" >&2; exit 1; }

mkdir -p "$A" "$B"
mount -t nfs -o vers=4.2 localhost:/ "$A" ||
	{ echo "error: client A's mount failed" >&2; exit 1; }
# the bucket before B mounts, so B's gateway has no listing of it cached
BKT="ganesha-check-$$"
mkdir "$A/$BKT" || { echo "error: mkdir of the bucket failed" >&2; exit 1; }
mount -t nfs -o vers=4.2,port=2050,noac localhost:/ "$B" ||
	{ echo "error: client B's mount failed" >&2; exit 1; }

FA="$A/$BKT/f"
FB="$B/$BKT/f"

# expect WHAT WANT CMD...:  CMD's output on B is WANT;  relaxed retries
# for up to 5 s (the coalescing window and a notify), reliable never
expect() {
	local what="$1" want="$2" got tries=1
	shift 2
	[[ "$MODE" == relaxed ]] && tries=50
	checks=$((checks + 1))
	for ((i = 0; i < tries; i++)); do
		got="$("$@" 2>&1)"
		if [[ "$got" == "$want" ]]; then
			echo "ok    $what"
			passed=$((passed + 1))
			return
		fi
		sleep 0.1
	done
	echo "FAIL  $what:  B shows '$got', expected '$want'"
}

printf hello > "$FA"
expect "a file A's client created and closed:  B reads it" hello cat "$FB"
chmod 600 "$FA"
expect "A's chmod:  B's mode" 600 stat -c %a "$FB"
setfattr -n user.k -v v "$FA"
expect "A's setxattr:  B's xattr" v getfattr --absolute-names --only-values -n user.k "$FB"
printf more >> "$FA"
expect "A's append:  B's size" 9 stat -c %s "$FB"
expect "A's append:  B reads it" hellomore cat "$FB"
truncate -s 2 "$FA"
expect "A's truncate:  B's size" 2 stat -c %s "$FB"
expect "A's truncate:  B reads it" he cat "$FB"

rm -f "$FA"
rmdir "$A/$BKT" 2>/dev/null

echo "$passed of $checks checks as expected"
[[ $passed -eq $checks ]]
