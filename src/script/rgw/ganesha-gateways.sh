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
#   sudo GANESHA_BUILD=DIR ../src/script/rgw/ganesha-gateways.sh xattr-access [LOGDIR]
#   sudo GANESHA_BUILD=DIR ../src/script/rgw/ganesha-gateways.sh access-restriction [LOGDIR]
#
#   reliable   both exports FSIO_Delivery = reliable:  each change shows on
#              the other gateway once the call that made it returns
#   relaxed    both relaxed:  each shows within a bounded retry
#   conflict   one gateway, a reliable export of "/" and a relaxed one:
#              librgw's conflicting-exports rule fails the second
#   xattr-access  FSAL_RGW's xattr permission checks (FSIO design §4.6,
#              A.8):  the owner's set and another user's denied LISTXATTR
#              through the kernel client (noac), the denial found in the
#              gateway's log;  then ganesha's gtest test_xattr_access in
#              process, from GANESHA_BUILD (see below)
#   access-restriction  MDCACHE's access restriction (FSIO design §4.6,
#              the overwrite access check), ganesha's gtest
#              test_access_restriction in process, from GANESHA_BUILD
#
# Gateway A is ganesha-vstart.sh's instance 0 (port 2049), B instance 1
# (2050).  Client A mounts A;  client B mounts B with noac, so each of its
# checks asks its gateway.  reliable and relaxed also check the publish
# alias (design §4.6, A.6):  B's client writes and closes, and B's GETATTR
# shows the times it showed before the close -- the values the publish's
# update up-call installed in B's mdcache, B's librgw logging the alias;
# A's client sees the publish;  A's chmod drops B's alias.  LOGDIR, if given, receives both gateways' logs.
# Each pass stops its gateways before it counts, one check each that the
# gateway exits cleanly:  no crash systemd-coredump recorded for its pid
# (ganesha-vstart.sh starts it with core dumps allowed);  a crash's
# coredumpctl report and every thread's stack go to
# LOGDIR/ganesha-crash-PID.txt.  The last line is "N of M checks as
# expected".
#
# The clients mount their gateways on this host:  an NFS loopback mount,
# which can deadlock under memory pressure (the client's writeback waiting
# on a server that needs memory to answer).  Enough for these few small
# files;  not a load test.

set -uo pipefail

MODE="${1:-}"
LOGDIR="${2:-}"
case "$MODE" in
	reliable|relaxed|conflict|xattr-access|access-restriction) ;;
	*) echo "usage: $0 reliable|relaxed|conflict|xattr-access|access-restriction [LOGDIR]" >&2; exit 2 ;;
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

# exit_check PID:  a check that the gateway PID exited cleanly.
# systemd-coredump logs "Process PID (...) terminated abnormally" as it
# takes the dump, before the process is gone;  journald may hold it back,
# so the journal is synced and both it and coredumpctl are asked, for a
# few seconds.  A crash waits for its core to be stored, then its report
# and every thread's stack are saved
exit_check() {
	local pid="$1" out="${LOGDIR:-$BUILD_DIR/out}" crashed=""
	[[ -n "$pid" ]] || return 0
	checks=$((checks + 1))
	for _ in $(seq 1 20); do
		journalctl --sync 2>/dev/null
		if coredumpctl --no-pager -q list "$pid" > /dev/null 2>&1 ||
			journalctl -q --no-pager -t systemd-coredump -S "@$STARTED" 2>/dev/null |
			grep -aq "Process $pid ("; then
			crashed=1
			break
		fi
		sleep 0.25
	done
	if [[ -z "$crashed" ]]; then
		echo "ok    gateway $pid exits cleanly"
		passed=$((passed + 1))
		return
	fi
	mkdir -p "$out"
	for _ in $(seq 1 240); do
		coredumpctl --no-pager info "$pid" 2>/dev/null |
			grep -q "Storage:.*(present)" && break
		sleep 0.25
	done
	{
		coredumpctl --no-pager info "$pid"
		echo "--- every thread"
		coredumpctl --no-pager debug "$pid" \
			--debugger-arguments="-batch -ex 'thread apply all bt'" < /dev/null
	} > "$out/ganesha-crash-$pid.txt" 2>&1
	chown "${SUDO_USER:-root}" "$out/ganesha-crash-$pid.txt" 2>/dev/null || true
	echo "FAIL  gateway $pid crashed at exit:  $out/ganesha-crash-$pid.txt"
}

# stop_checked GDIR [ARGS]:  stop_gateway, then exit_check
stop_checked() {
	local pid
	pid="$(cat "$1/ganesha.pid" 2>/dev/null || true)"
	stop_gateway "$@"
	exit_check "$pid"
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
STARTED=$(date +%s)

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
	umount "$A" 2>/dev/null
	stop_checked "$BUILD_DIR/out/ganesha"
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

# run_gtest NAME WHAT:  ganesha's gtest NAME from GANESHA_BUILD, in process
# against a gateway ganesha-vstart.sh starts for it, one check;  killed by
# a signal, run again under gdb for its stacks
run_gtest() {
	local name="$1" what="$2" gtest out rc
	gtest="${GANESHA_BUILD:+$GANESHA_BUILD/gtest/fsal_api/$name}"
	out="${LOGDIR:-$BUILD_DIR/out}"
	checks=$((checks + 1))
	if [[ -z "$gtest" || ! -x "$gtest" ]]; then
		echo "FAIL  $what:  no ${gtest:-GANESHA_BUILD given}"
		return
	fi
	mkdir -p "$out"
	"$VSTART" --log rgw --debug-rgw 10 --gtest "$gtest" > "$out/$name.out" 2>&1
	rc=$?
	cp -f "$BUILD_DIR/out/ganesha.log" "$out/$name-ganesha.log" 2>/dev/null
	if [[ $rc -eq 0 ]]; then
		echo "ok    $what ($name)"
		passed=$((passed + 1))
	else
		echo "FAIL  $what (status $rc):  see $out/$name.out"
		grep -a "FAILED\\|Failure" "$out/$name.out" | head -20
		if [[ $rc -gt 128 ]]; then
			"$VSTART" --log rgw --debug-rgw 10 --gtest "$gtest" --gdb \
				> "$out/$name-gdb.txt" 2>&1
			echo "      its stacks:  $out/$name-gdb.txt"
		fi
	fi
	chown -R "${SUDO_USER:-root}" "$out" 2>/dev/null || true
}

# access-restriction:  MDCACHE's intersection, in process
if [[ "$MODE" == access-restriction ]]; then
	run_gtest test_access_restriction "MDCACHE's access restriction in process"
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

# xattr-access:  through the kernel client, only what reaches the gateway:
# in our runs (2026-12-07) the Linux client asked ACCESS and refused a
# denied SETXATTR, REMOVEXATTR or GETXATTR itself, sending only
# LISTXATTR, so the owner's set and another user's LISTXATTR,
# its denial found in the gateway's log;  then FSAL_RGW's checks driven in
# process by ganesha's gtest test_xattr_access, from GANESHA_BUILD (the
# nfs-ganesha build directory, configured with USE_GTEST=ON)
if [[ "$MODE" == xattr-access ]]; then
	LOG="$BUILD_DIR/out/ganesha.log"
	: > "$LOG"
	"$VSTART" --log rgw --debug-rgw 10 --fsio-delivery reliable --daemon \
		> /dev/null || { echo "error: the gateway did not start" >&2; exit 1; }
	mkdir -p "$A"
	mount -t nfs -o vers=4.2,noac localhost:/ "$A" ||
		{ echo "error: the mount failed" >&2; exit 1; }
	BKT="ganesha-xattr-$$"
	mkdir "$A/$BKT" || { echo "error: mkdir of the bucket failed" >&2; exit 1; }
	FA="$A/$BKT/f"
	OWNER=1001
	OTHER=1002
	as() { local u="$1"; shift; setpriv --reuid="$u" --regid="$u" --clear-groups "$@"; }
	printf hello > "$FA"
	chown "$OWNER:$OWNER" "$FA"
	chmod 600 "$FA"
	checks=$((checks + 1))
	if out="$(as "$OWNER" setfattr -n user.k -v v "$FA" 2>&1)"; then
		echo "ok    the owner sets an xattr"
		passed=$((passed + 1))
	else
		echo "FAIL  the owner sets an xattr:  '$out'"
	fi
	checks=$((checks + 1))
	before=$(wc -l < "$LOG")
	if out="$(as "$OTHER" getfattr -d "$FA" 2>&1)"; then
		echo "FAIL  another user's list, mode 600:  succeeded"
	elif ! tail -n +"$((before + 1))" "$LOG" | grep -aq "LISTXATTR of an xattr denied"; then
		echo "FAIL  another user's list, mode 600:  '$out', but no denial in the gateway's log"
	else
		echo "ok    another user's list, mode 600, denied by the gateway"
		passed=$((passed + 1))
	fi
	rm -f "$FA"
	rmdir "$A/$BKT" 2>/dev/null
	umount "$A"
	stop_checked "$BUILD_DIR/out/ganesha"
	copy_logs
	run_gtest test_xattr_access "FSAL_RGW's xattr checks in process"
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

# expect_later WHAT OLD CMD...:  CMD's output, a time in ns (stat's %.9Y
# or %.9Z), is later than OLD;  relaxed retries as expect does
expect_later() {
	local what="$1" old="$2" got tries=1
	shift 2
	[[ "$MODE" == relaxed ]] && tries=50
	checks=$((checks + 1))
	for ((i = 0; i < tries; i++)); do
		got="$("$@" 2>&1)"
		if [[ "$got" =~ ^[0-9]+\.[0-9]{9}$ ]] &&
			((10#${got/./} > 10#${old/./})); then
			echo "ok    $what"
			passed=$((passed + 1))
			return
		fi
		sleep 0.1
	done
	echo "FAIL  $what:  still '$got'"
}

# the publish alias (§4.6, A.6):  an existing file, so the session's head
# is one B's gateway observed;  B's client writes through an open it then
# closes, its GETATTRs before and after the close asking its gateway
# (noac).  The close's publish sends mdcache the attributes librgw now
# reports (librgw's update up-call):  with the alias the times the client
# saw, without it the publish's, which fail the check;  B's librgw log
# must record the alias too
NAME="alias-$$"
FA2="$A/$BKT/$NAME"
FB2="$B/$BKT/$NAME"
LIBRGW_B="$BUILD_DIR/out/ganesha-1-librgw.log"
printf old > "$FB2"
stat "$FB2" > /dev/null
exec 3>> "$FB2"
printf new >&3
before="$(stat -c '%.9Y %.9Z' "$FB2")"
logged=$(wc -l < "$LIBRGW_B")
exec 3>&-
after="$(stat -c '%.9Y %.9Z' "$FB2")"
checks=$((checks + 1))
if [[ "$after" != "$before" ]]; then
	echo "FAIL  B's own publish:  B's times moved, '$before' to '$after'"
elif ! tail -n +"$((logged + 1))" "$LIBRGW_B" | grep -aq "$NAME's alias recorded"; then
	echo "FAIL  B's own publish:  B's times kept, but B's librgw logged no alias"
else
	echo "ok    B's own publish:  B's times kept, its alias recorded"
	passed=$((passed + 1))
fi
expect_later "B's publish:  A's client sees the publish's later mtime" \
	"${before%% *}" stat -c %.9Y "$FA2"
chmod 640 "$FA2"
expect_later "A's chmod:  B's alias dropped, B's ctime later" \
	"${after#* }" stat -c %.9Z "$FB2"
rm -f "$FA2"

rm -f "$FA"
rmdir "$A/$BKT" 2>/dev/null
umount "$A" 2>/dev/null
umount "$B" 2>/dev/null
stop_checked "$BUILD_DIR/out/ganesha"
stop_checked "$BUILD_DIR/out/ganesha-1" --instance 1

echo "$passed of $checks checks as expected"
[[ $passed -eq $checks ]]
