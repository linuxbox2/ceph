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
#   sudo GANESHA_BUILD=DIR ../src/script/rgw/ganesha-gateways.sh lock-ask [LOGDIR]
#   sudo PYNFS=DIR ../src/script/rgw/ganesha-gateways.sh locks [LOGDIR]
#   sudo PYNFS=DIR ../src/script/rgw/ganesha-gateways.sh restart [LOGDIR]
#   sudo PYNFS=DIR ../src/script/rgw/ganesha-gateways.sh failover [LOGDIR]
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
#   lock-ask   a lock that ganesha's own list has, released or taken since
#              in librgw:  asked of librgw, and, the capability
#              fso_lock_ask_always cleared, granted from the list;
#              ganesha's gtest test_lock_ask_always, from GANESHA_BUILD
#   deleg      NFSv4 delegations across gateways (FSIO_LOCKING_DESIGN.md
#              §6, §6.3, §7.4):  A grants delegations (Delegations = RW),
#              B none, both reliable.  Client A's read delegation, then
#              its write delegation on a file it holds open, each recalled
#              by an open through B:  B's open waits (NFS4ERR_DELAY) until
#              A's client returns it, and the content written under the
#              write delegation shows on B once A's client closes;  and
#              a local open, write and close under A's write delegation,
#              which reaches A's gateway with no open, is published by the
#              delegation's return, so B reads it whole;  a read
#              delegation of A's recalled by B's chmod, which lands with no
#              NFS writer, and before B's remove and rename (§6.3).  An S3 PUT through radosgw, unversioned
#              and versioned, passes a read delegation of A's:  it completes
#              well before the lease, recalls nothing, and B, which holds no
#              delegation, reads the new content.
#              vstart's radosgw is restarted first, so it reads the fsio
#              feature;  it logs to LOGDIR/deleg-radosgw.log
#   locks      byte-range locks through one gateway (FSIO_LOCKING_DESIGN.md
#              §7.2, §8):  pynfs's NFSv4.0 lock, lockt and locku tests,
#              from PYNFS, a pynfs checkout, built (its .venv/bin/python
#              if it has one, else python3), run as the user who ran sudo.
#              One check each:  PASS, but OMIT for the five that need a
#              symlink or a special file, which FSAL_RGW does not make.
#              The tests they depend on run too and are not checked:  a
#              lock test whose dependency fails is OMIT, so it fails its
#              check.  pynfs's output goes to LOGDIR/pynfs.out
#   locks-gateways  byte-range locks from both gateways on one file
#              (FSIO_LOCKING_DESIGN.md §4, L5), both reliable:  A's client
#              holds [0, 10);  B's client locks [20, 30) beside it, and
#              [0, 10) is a conflict;  B's blocking lock on [0, 10) waits,
#              and A's unlock wakes it -- A's librgw logs the WAKE to B,
#              and B's client holds the lock within 10 s;  then A's client
#              finds B's lock in its way
#   restart    lock recovery across a gateway's restart (FSIO_LOCKING_DESIGN.md
#              §9, R3):  A with a grace period (ganesha-vstart.sh --grace),
#              Grace_Period 45;  B graceless, both reliable.  A's kernel client holds
#              [0, 10);  a pynfs client (PYNFS, its v4.1 library) holds
#              [20, 30) through A, renewing its lease;  B's client finds
#              both in its way.  A is killed (-9) and started again, on its
#              node, looking up its predecessor's heads at mount (R3,
#              provisional) so the kernel client's reclaim by filehandle
#              finds them:  the kernel client reclaims its lock, the pynfs client
#              is gone and reclaims nothing.  During A's grace both ranges
#              are still in B's client's way;  once A's librgw logs its
#              predecessor swept at grace's end, [20, 30) is free and
#              [0, 10) still held.  And a third client, registered before
#              A died, reclaims its open in A's grace, sends a global
#              RECLAIM_COMPLETE, then a LOCK reclaim:  NFS4ERR_NO_GRACE
#              (RFC 8881 18.51.3).  The pynfs clients' output goes to
#              LOGDIR/restart-pynfs.out and restart-recc.out.  An NLM
#              client holds [60, 70) and reclaims it as soon as A is back,
#              while A's predecessor is still listed, as the Linux client
#              does:  sent again when unanswered, given up at any refusal
#              (nlmclnt_call()).  Reclaimed once more, then locked anew,
#              librgw must answer, not ganesha's own lock list.  It speaks
#              RPC itself, its output in
#              LOGDIR/restart-nlm.out:  a kernel NLM client on this host
#              would register its lockd with rpcbind over the gateway's
#   failover   a client's reclaim at a gateway that is not the dead one's
#              successor (FSIO_LOCKING_DESIGN.md §9, R6), both graceless
#              and reliable, FSAL_RGW handling grace:  a pynfs v4.1 client
#              (PYNFS) creates a file through B, which A never looks up,
#              and locks [0, 10) and [20, 30) by two lock owners.  B is
#              killed (-9) and not started again.  The client, by the same
#              co_ownerid, fails over to A and presents B's filehandle:
#              A's librgw finds it among the dead gateway's heads once B
#              is presumed dead (until then NFS4ERR_STALE or DELAY, which
#              it retries).  It reclaims its open and the [0, 10) lock
#              (NFS4ERR_DELAY until B's reclaim window opens), and a
#              reclaim of [40, 50), which it never held, and an open
#              reclaim by an open-owner that never opened the file, are
#              NFS4ERR_NO_GRACE from librgw.  A's kernel client then finds
#              [0, 10) and [20, 30) in its way;  once the window ends,
#              [20, 30) is free and [0, 10) still held.  Two more files it
#              had open through B:  another client's open of one, denying
#              reads, is NFS4ERR_SHARE_DENIED while the first has yet to
#              reclaim it (R6's grace);  the other, opened denying reads,
#              is reclaimed with its deny.  The client's
#              output goes to LOGDIR/failover-b.out and failover-a.out
#
# Gateway A is ganesha-vstart.sh's instance 0 (port 2049), B instance 1
# (2050).  Client A mounts A;  client B mounts B with noac, so each of its
# checks asks its gateway.  reliable and relaxed also check the publish
# alias (design §4.6, A.6):  B's client writes and closes, and B's GETATTR
# shows the times it showed before the close -- the values the publish's
# update up-call installed in B's mdcache, B's librgw logging the alias;
# A's client sees the publish;  A's chmod drops B's alias.  They also
# check the overwrite access check (design §4.6, stage 4):  user U holds a
# write open through B and writes at 0 into a mode-600 file it owns, A's
# client widens it to 755, and on A (which does not write the session)
# another user V's v4 read and v3 read fail EACCES, v3 ACCESS clears read
# and execute, U's earlier read open keeps reading (the session, which a
# reader follows);
# once U closes, V reads the published content.  The v3 checks mount
# gateway A (instance 0, rpcbind running).  LOGDIR, if given, receives
# both gateways' logs.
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
	reliable|relaxed|conflict|xattr-access|access-restriction|lock-ask|deleg|locks|locks-gateways|restart|failover) ;;
	*) echo "usage: $0 reliable|relaxed|conflict|xattr-access|access-restriction|lock-ask|deleg|locks|locks-gateways|restart|failover [LOGDIR]" >&2; exit 2 ;;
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
GANESHA_ARGS=(--attach --log quiet --debug-rgw 10)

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
	"$VSTART" --attach --stop "$@" > /dev/null 2>&1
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
	# the overwrite check's helpers, if the pass ended before releasing
	# them
	local j
	for j in $(jobs -p); do
		kill "$j" 2>/dev/null
	done
	[[ -z "${SYNC:-}" ]] || rm -rf "$SYNC"
	umount "$MNT/a3" 2>/dev/null || umount -f -l "$MNT/a3" 2>/dev/null
	umount "$MNT/a4" 2>/dev/null || umount -f -l "$MNT/a4" 2>/dev/null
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
	"$VSTART" --attach --log rgw --debug-rgw 10 --gtest "$gtest" > "$out/$name.out" 2>&1
	rc=$?
	cp -f "$BUILD_DIR/out/ganesha.log" "$out/$name-ganesha.log" 2>/dev/null
	if [[ $rc -eq 0 ]]; then
		echo "ok    $what ($name)"
		passed=$((passed + 1))
	else
		echo "FAIL  $what (status $rc):  see $out/$name.out"
		grep -a "FAILED\\|Failure" "$out/$name.out" | head -20
		if [[ $rc -gt 128 ]]; then
			"$VSTART" --attach --log rgw --debug-rgw 10 --gtest "$gtest" --gdb \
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

# lock-ask:  SAL's lock list against librgw's record, in process
if [[ "$MODE" == lock-ask ]]; then
	run_gtest test_lock_ask_always "a lock in ganesha's list asked of librgw, in process"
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
	"$VSTART" --attach --log rgw --debug-rgw 10 --fsio-delivery reliable --daemon \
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

# locks:  pynfs's lock tests.  Its exit status says nothing of its tests,
# so each result line is read, and the summary it ends with is a check:
# without it, it did not finish
if [[ "$MODE" == locks ]]; then
	if [[ -z "${PYNFS:-}" || ! -f "$PYNFS/nfs4.0/testserver.py" ]]; then
		echo "error: PYNFS must name a pynfs checkout (no nfs4.0/testserver.py in '${PYNFS:-}')" >&2
		exit 2
	fi
	PYNFS="$(realpath "$PYNFS")"
	PY="$PYNFS/.venv/bin/python"
	[[ -x "$PY" ]] || PY=python3
	OUT="${LOGDIR:-$BUILD_DIR/out}"
	mkdir -p "$OUT"
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --daemon > /dev/null ||
		{ echo "error: the gateway did not start" >&2; exit 1; }
	(cd "$PYNFS/nfs4.0" && exec runuser -u "${SUDO_USER:-root}" -- "$PY" \
		./testserver.py "localhost:/ganesha-locks-$$" --maketree --rundeps \
		--showomit lock lockt locku ganesha) > "$OUT/pynfs.out" 2>&1
	rc=$?
	checks=$((checks + 1))
	if [[ $rc -eq 0 ]] && grep -aq "^Of those:" "$OUT/pynfs.out"; then
		echo "ok    pynfs ran to its end"
		passed=$((passed + 1))
	else
		echo "FAIL  pynfs did not finish (status $rc):  see $OUT/pynfs.out"
		tail -5 "$OUT/pynfs.out" | sed 's/^/      /'
	fi
	# a symlink, block and character devices, a fifo, a socket
	NEEDS_SPECIAL=" LKT2a LKT2b LKT2c LKT2f LKT2s "
	for m in st_lock st_lockt st_locku; do
		checks=$((checks + 1))
		if grep -aq " $m\\." "$OUT/pynfs.out"; then
			echo "ok    $m's tests ran"
			passed=$((passed + 1))
		else
			echo "FAIL  no $m test in $OUT/pynfs.out"
		fi
	done
	while read -r code name _ got; do
		want=PASS
		[[ "$NEEDS_SPECIAL" == *" $code "* ]] && want=OMIT
		checks=$((checks + 1))
		if [[ "$got" == "$want" ]]; then
			echo "ok    $code $name:  $got"
			passed=$((passed + 1))
		else
			echo "FAIL  $code $name:  $got, expected $want"
			# its message, the indented lines under it
			awk -v c="$code" '$1 == c && / : / { p = 1; next }
				/^[^ ]/ { p = 0 } p' "$OUT/pynfs.out"
		fi
	done < <(grep -aE '^[A-Za-z0-9]+ +st_lock[tu]?\.[A-Za-z0-9_]+ +: ' "$OUT/pynfs.out")
	stop_checked "$BUILD_DIR/out/ganesha"
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

# locks-gateways:  both gateways' clients lock one file;  a release on A
# wakes a waiter on B.  Each lock is a python3 helper's fcntl.lockf,
# holding its fd while the test runs, released through a FIFO
if [[ "$MODE" == locks-gateways ]]; then
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --daemon > /dev/null ||
		{ echo "error: gateway A did not start" >&2; exit 1; }
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --instance 1 \
		--daemon > /dev/null ||
		{ echo "error: gateway B did not start" >&2; exit 1; }
	ALOG="$BUILD_DIR/out/ganesha-librgw.log"
	mkdir -p "$A" "$B"
	mount -t nfs -o vers=4.2 localhost:/ "$A" ||
		{ echo "error: client A's mount failed" >&2; exit 1; }
	BKT="ganesha-locks2-$$"
	mkdir "$A/$BKT" || { echo "error: mkdir of the bucket failed" >&2; exit 1; }
	mount -t nfs -o vers=4.2,port=2050,noac localhost:/ "$B" ||
		{ echo "error: client B's mount failed" >&2; exit 1; }
	printf '%064d' 0 > "$A/$BKT/f"
	SYNC="$BUILD_DIR/out/ganesha-locks2-$$"
	mkdir -p "$SYNC"

	check() {
		local what="$1"
		shift
		checks=$((checks + 1))
		if "$@"; then
			echo "ok    $what"
			passed=$((passed + 1))
		else
			echo "FAIL  $what"
		fi
	}
	# hold FILE START LEN TAG:  in the background, an exclusive lock of
	# [START, START+LEN), blocking;  "locked SECONDS" to SYNC/TAG.out once
	# held, the seconds it waited;  unlocked when SYNC/TAG is released,
	# then "unlocked";  its fd closed when SYNC/TAG.close is
	hold() {
		mkfifo "$SYNC/$4" "$SYNC/$4.close"
		python3 -c '
import fcntl, os, sys, time
f, start, n, sync = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
fd = os.open(f, os.O_RDWR)
t0 = time.monotonic()
fcntl.lockf(fd, fcntl.LOCK_EX, n, start)
open(sync + ".out", "w").write("locked %.1f\n" % (time.monotonic() - t0))
open(sync).read()
fcntl.lockf(fd, fcntl.LOCK_UN, n, start)
open(sync + ".out", "a").write("unlocked\n")
open(sync + ".close").read()
os.close(fd)
' "$1" "$2" "$3" "$SYNC/$4" 2>"$SYNC/$4.err" &
	}
	# held TAG S:  TAG's helper holds its lock within S seconds
	held() {
		for _ in $(seq $((10 * $2))); do
			grep -q '^locked' "$SYNC/$1.out" 2>/dev/null && return 0
			sleep 0.1
		done
		return 1
	}
	release() { timeout 10 sh -c "echo > '$1'" || echo "FAIL  no helper read $1"; }
	# try FILE START LEN:  a non-blocking exclusive lock, released at once:
	# "ok", or the errno's name
	try() {
		python3 -c '
import errno, fcntl, os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
try:
    fcntl.lockf(fd, fcntl.LOCK_EX | fcntl.LOCK_NB, int(sys.argv[3]), int(sys.argv[2]))
    print("ok")
except OSError as e:
    print(errno.errorcode.get(e.errno, str(e.errno)))
os.close(fd)
' "$@" 2>&1
	}

	hold "$A/$BKT/f" 0 10 a
	check "A's client locks [0, 10)" held a 10
	check "B's client locks [20, 30) beside it" \
		test "$(try "$B/$BKT/f" 20 10)" = ok
	got="$(try "$B/$BKT/f" 0 10)"
	check "B's client's lock of [0, 10):  a conflict (got $got)" test "$got" = EAGAIN
	hold "$B/$BKT/f" 0 10 b
	sleep 2
	check "B's client's blocking lock of [0, 10) waits" \
		test ! -s "$SYNC/b.out"
	woke=$(grep -ac "shrank:  waking incarnation" "$ALOG")
	release "$SYNC/a"
	check "A's unlock:  B's client holds [0, 10) within 10 s" held b 10
	check "A's librgw sent the WAKE" \
		test "$(grep -ac "shrank:  waking incarnation" "$ALOG")" -gt "$woke"
	[[ -s "$SYNC/b.out" ]] && echo "      B's client $(head -1 "$SYNC/b.out")"
	got="$(try "$A/$BKT/f" 0 10)"
	check "A's client's lock of [0, 10):  B's in its way (got $got)" test "$got" = EAGAIN
	release "$SYNC/b"
	release "$SYNC/b.close"
	release "$SYNC/a.close"
	wait
	for t in a b; do
		[[ -s "$SYNC/$t.err" ]] && sed "s/^/      $t:  /" "$SYNC/$t.err"
	done
	rm -rf "$SYNC"
	rm -f "$A/$BKT/f"
	rmdir "$A/$BKT" 2>/dev/null
	umount "$A" 2>/dev/null
	umount "$B" 2>/dev/null
	stop_checked "$BUILD_DIR/out/ganesha"
	stop_checked "$BUILD_DIR/out/ganesha-1" --instance 1
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

# restart:  A's clients' locks across A's crash and restart, with grace
if [[ "$MODE" == restart ]]; then
	if [[ -z "${PYNFS:-}" || ! -f "$PYNFS/nfs4.1/nfs4client.py" ]]; then
		echo "error: PYNFS must name a pynfs checkout (no nfs4.1/nfs4client.py in '${PYNFS:-}')" >&2
		exit 2
	fi
	PYNFS="$(realpath "$PYNFS")"
	PY="$PYNFS/.venv/bin/python"
	[[ -x "$PY" ]] || PY=python3
	OUT="${LOGDIR:-$BUILD_DIR/out}"
	mkdir -p "$OUT"
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --grace --daemon > /dev/null ||
		{ echo "error: gateway A did not start" >&2; exit 1; }
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --instance 1 \
		--daemon > /dev/null ||
		{ echo "error: gateway B did not start" >&2; exit 1; }
	ALOG="$BUILD_DIR/out/ganesha-librgw.log"
	mkdir -p "$A" "$B"
	mount -t nfs -o vers=4.2 localhost:/ "$A" ||
		{ echo "error: client A's mount failed" >&2; exit 1; }
	BKT="ganesha-restart-$$"
	# A's first grace:  the mkdir waits it out
	mkdir "$A/$BKT" || { echo "error: mkdir of the bucket failed" >&2; exit 1; }
	mount -t nfs -o vers=4.2,port=2050,noac localhost:/ "$B" ||
		{ echo "error: client B's mount failed" >&2; exit 1; }
	printf '%064d' 0 > "$A/$BKT/f"
	chmod 666 "$A/$BKT/f"		# the pynfs client's credentials
	SYNC="$BUILD_DIR/out/ganesha-restart-$$"
	mkdir -p "$SYNC"

	check() {
		local what="$1"
		shift
		checks=$((checks + 1))
		if "$@"; then
			echo "ok    $what"
			passed=$((passed + 1))
		else
			echo "FAIL  $what"
		fi
	}
	# try FILE START LEN:  a non-blocking exclusive lock, released at once:
	# "ok", or the errno's name
	try() {
		python3 -c '
import errno, fcntl, os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
try:
    fcntl.lockf(fd, fcntl.LOCK_EX | fcntl.LOCK_NB, int(sys.argv[3]), int(sys.argv[2]))
    print("ok")
except OSError as e:
    print(errno.errorcode.get(e.errno, str(e.errno)))
os.close(fd)
' "$@" 2>&1
	}
	# grep -c prints 0 itself, and fails, when nothing matches
	swept() { grep -ac "swept at grace's end" "$ALOG" 2>/dev/null || true; }

	# A's kernel client:  [0, 10), held until SYNC/a.close is written
	mkfifo "$SYNC/a.close"
	python3 -c '
import fcntl, os, sys
f, sync = sys.argv[1], sys.argv[2]
fd = os.open(f, os.O_RDWR)
fcntl.lockf(fd, fcntl.LOCK_EX, 10, 0)
open(sync + ".out", "w").write("locked\n")
open(sync + ".close").read()
fcntl.lockf(fd, fcntl.LOCK_UN, 10, 0)
os.close(fd)
' "$A/$BKT/f" "$SYNC/a" 2>"$SYNC/a.err" &
	# the pynfs client:  [20, 30) through A, its lease renewed until killed
	(cd "$PYNFS/nfs4.1" && exec runuser -u "${SUDO_USER:-root}" -- "$PY" -c '
import use_local
import sys, time
from nfs4client import NFS4Client
from rpc.security import AuthSys
from server41tests.environment import open_file, check
from xdrdef.nfs4_const import *
from xdrdef.nfs4_type import open_to_lock_owner4, lock_owner4, locker4
import nfs_ops
op = nfs_ops.NFS4ops()
bkt = sys.argv[1].encode()
c = NFS4Client(b"localhost", 2049, minorversion=1)
c.set_cred(AuthSys().init_cred(uid=0, gid=0, name=b"fsio-restart"))
s = c.new_client_session(b"fsio-restart-" + bkt)
def past_grace(f):
    # the first grace:  NFS4ERR_GRACE until it ends
    for _ in range(60):
        res = f()
        if res.status != NFS4ERR_GRACE:
            return res
        time.sleep(1)
    return res
res = past_grace(lambda: open_file(s, b"oo", path=[bkt, b"f"],
                                   access=OPEN4_SHARE_ACCESS_BOTH))
check(res)
fh = res.resarray[-1].object
stateid = res.resarray[-2].stateid
lo = locker4(open_owner=open_to_lock_owner4(0, stateid, 0,
                                            lock_owner4(0, b"lk")),
             new_lock_owner=True)
res = past_grace(lambda: s.compound([op.putfh(fh),
                                     op.lock(WRITE_LT, False, 20, 10, lo)]))
check(res)
print("locked", flush=True)
while True:
    time.sleep(3)
    s.compound([])
' "$BKT") > "$OUT/restart-pynfs.out" 2>&1 &
	PYNFS_PID=$!
	# the reclaimer (RFC 8881 18.51.3):  a v4.1 client registered with A,
	# its lease renewed until A dies, so A's restart finds it in its
	# recovery records and lets it reclaim.  By one address both times:
	# ganesha keys a recovery record by the client's address, and
	# "localhost" may be ::1 one connection and 127.0.0.1 the next
	(cd "$PYNFS/nfs4.1" && exec runuser -u "${SUDO_USER:-root}" -- "$PY" -c '
import use_local
import sys, time
from nfs4client import NFS4Client
from rpc.security import AuthSys
from server41tests.environment import open_file, check
from xdrdef.nfs4_const import *
import nfs_ops
op = nfs_ops.NFS4ops()
bkt = sys.argv[1].encode()
c = NFS4Client(b"127.0.0.1", 2049, minorversion=1)
c.set_cred(AuthSys().init_cred(uid=0, gid=0, name=b"fsio-recc"))
s = c.new_client(b"fsio-recc-" + bkt).create_session()
check(s.compound([op.reclaim_complete(FALSE)]))
for _ in range(60):
    res = open_file(s, b"ro", path=[bkt, b"f"], access=OPEN4_SHARE_ACCESS_BOTH)
    if res.status != NFS4ERR_GRACE:
        break
    time.sleep(1)
check(res)
print("registered", flush=True)
while True:
    time.sleep(3)
    s.compound([])
' "$BKT") > "$OUT/restart-recc.out" 2>&1 &
	RECC_PID=$!

	# the NLM client:  [60, 70) through A, reclaimed once SYNC/nlm.go is
	# there, unlocked once SYNC/nlm.end is
	python3 -c '
import os, socket, struct, sys, time
bkt, sync = sys.argv[1].encode(), sys.argv[2]
HOST = "127.0.0.1"
MOUNT, NFS, NLM = (100005, 3), (100003, 3), (100021, 4)
GRANTED, DENIED_GRACE_PERIOD = 0, 4
STATS = {0: "GRANTED", 1: "DENIED", 2: "DENIED_NOLOCKS", 3: "BLOCKED",
         4: "DENIED_GRACE_PERIOD", 5: "DEADLCK", 6: "ROFS", 7: "STALE_FH",
         8: "FBIG", 9: "FAILED"}
xid = [int(time.time()) & 0xffffff]
def u32(n): return struct.pack(">I", n)
def opaque(b): return u32(len(b)) + b + bytes(-len(b) % 4)
def get_opaque(b):
    n = struct.unpack(">I", b[:4])[0]
    return b[4:4 + n], b[4 + n + (-n % 4):]
CRED = opaque(u32(0) + opaque(b"fsio-nlm") + u32(0) + u32(0) + u32(0))
class Conn:
    """one TCP connection;  a call sent again keeps its xid, as RPC has it"""
    def __init__(self, port):
        self.s = socket.create_connection((HOST, port), 5)
    def read(self, n):
        b = b""
        while len(b) < n:
            c = self.s.recv(n - len(b))
            if not c:
                raise ConnectionError("closed")
            b += c
        return b
    def call(self, prog, proc, args, wait=10, resends=0):
        """the results, and how often it went unanswered;  None, never"""
        xid[0] += 1
        m = (u32(xid[0]) + u32(0) + u32(2) + u32(prog[0]) + u32(prog[1]) +
             u32(proc) + u32(1) + CRED + u32(0) + u32(0) + args)
        for silent in range(resends + 1):
            self.s.sendall(u32(0x80000000 | len(m)) + m)
            self.s.settimeout(wait)
            try:
                while True:
                    r, last = b"", False
                    while not last:
                        h = struct.unpack(">I", self.read(4))[0]
                        last = bool(h & 0x80000000)
                        r += self.read(h & 0x7fffffff)
                    if struct.unpack(">I", r[:4])[0] == xid[0]:
                        break
            except socket.timeout:
                continue
            kind, accepted = struct.unpack(">II", r[4:12])
            _, rest = get_opaque(r[16:])
            if kind != 1 or accepted != 0 or rest[:4] != u32(0):
                raise RuntimeError("the RPC was not accepted")
            return rest[4:], silent
        return None, resends + 1
def connect(prog):
    """its port from the portmapper, once it answers there"""
    for _ in range(300):
        try:
            r, _ = Conn(111).call((100000, 2), 3, u32(prog[0]) + u32(prog[1]) +
                                  u32(6) + u32(0))
            port = struct.unpack(">I", r[:4])[0]
            if port:
                c = Conn(port)
                c.call(prog, 0, b"")
                return c
        except (OSError, RuntimeError, TypeError):
            pass
        time.sleep(0.2)
    sys.exit("no port answers for program %d" % prog[0])
def ok(r, what):
    if r is None or r[:4] != u32(0):
        sys.exit("%s:  %s" % (what, r and struct.unpack(">I", r[:4])[0]))
    return get_opaque(r[4:])[0]
fh = ok(connect(MOUNT).call(MOUNT, 1, opaque(b"/"))[0], "MNT")
nfs = connect(NFS)
for name in (bkt, b"f"):
    fh = ok(nfs.call(NFS, 3, opaque(fh) + opaque(name))[0], "LOOKUP")
# caller, file, owner, svid:  as Linux names the first lock owner of a server
lock = (opaque(b"fsio-nlm") + opaque(fh) + opaque(b"0@fsio-nlm") + u32(0) +
        struct.pack(">QQ", 60, 10))
def status(r): return struct.unpack(">I", get_opaque(r)[1][:4])[0]
def nm_lock(c, reclaim, **kw):
    # NM_LOCK, LOCK not monitored:  no statd asked to watch the client
    r, silent = c.call(NLM, 22, opaque(b"c") + u32(0) + u32(1) + lock +
                       u32(reclaim) + u32(1), **kw)
    return (None if r is None else status(r)), silent
def wait_for(f):
    while not os.path.exists(sync + f):
        time.sleep(0.05)
c = connect(NLM)
st, _ = nm_lock(c, 0)
print("locked" if st == GRANTED else "lock %s" % STATS.get(st, st), flush=True)
wait_for(".go")
c = connect(NLM)
t = time.time()
st, silent = nm_lock(c, 1, wait=2, resends=60)
print("unanswered %d times, in %.0f s" % (silent, time.time() - t), flush=True)
print("reclaim %s" % STATS.get(st, st), flush=True)
# again, ganesha having it in its own lock list now
wait_for(".again")
st, _ = nm_lock(c, 1)
print("again %s" % STATS.get(st, st), flush=True)
# and as a new lock
wait_for(".relock")
st, _ = nm_lock(c, 0)
print("relock %s" % STATS.get(st, st), flush=True)
wait_for(".end")
r, _ = c.call(NLM, 4, opaque(b"c") + lock)
print("unlock %s" % STATS.get(status(r)), flush=True)
' "$BKT" "$SYNC/nlm" > "$OUT/restart-nlm.out" 2>&1 &
	NLM_PID=$!

	for _ in $(seq 900); do
		[[ -s "$SYNC/a.out" ]] && grep -aq '^locked' "$OUT/restart-pynfs.out" &&
			grep -aq '^lock' "$OUT/restart-nlm.out" &&
			grep -aq '^registered' "$OUT/restart-recc.out" && break
		sleep 0.1
	done
	check "A's kernel client holds [0, 10)" test -s "$SYNC/a.out"
	check "the pynfs client holds [20, 30)" grep -aq '^locked' "$OUT/restart-pynfs.out"
	check "the NLM client holds [60, 70)" grep -aq '^locked' "$OUT/restart-nlm.out"
	got="$(try "$B/$BKT/f" 0 10)"
	check "B's client's lock of [0, 10):  a conflict (got $got)" test "$got" = EAGAIN
	got="$(try "$B/$BKT/f" 20 10)"
	check "B's client's lock of [20, 30):  a conflict (got $got)" test "$got" = EAGAIN
	got="$(try "$B/$BKT/f" 60 10)"
	check "B's client's lock of [60, 70):  a conflict (got $got)" test "$got" = EAGAIN

	# A dies;  the pynfs client with it, never to reclaim
	before="$(swept)"
	warmed() { grep -ac "of the predecessors' .* heads looked up" "$ALOG" 2>/dev/null || true; }
	wbefore="$(warmed)"
	apid="$(cat "$BUILD_DIR/out/ganesha/ganesha.pid" 2>/dev/null || true)"
	[[ -n "$apid" ]] && kill -9 "$apid"
	pkill -9 -P "$PYNFS_PID" 2>/dev/null
	kill -9 "$PYNFS_PID" 2>/dev/null
	pkill -9 -P "$RECC_PID" 2>/dev/null
	kill -9 "$RECC_PID" 2>/dev/null
	for _ in $(seq 50); do kill -0 "$apid" 2>/dev/null || break; sleep 0.1; done
	rm -f "$BUILD_DIR/out/ganesha/ganesha.pid"
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --grace --daemon > /dev/null ||
		{ echo "error: gateway A did not start again" >&2; exit 1; }
	: > "$SYNC/nlm.go"		# the NLM client reclaims, beside what follows
	check "A's librgw looked up its predecessor's heads at mount" \
		test "$(warmed)" -gt "$wbefore"
	check "the reclaimer registered before A died" \
		grep -aq '^registered' "$OUT/restart-recc.out"
	# in A's grace:  the reclaimer reclaims its open (NFS4ERR_DELAY until
	# the watch of A's predecessor lapses), sends a global
	# RECLAIM_COMPLETE, then tries a LOCK reclaim:  NFS4ERR_NO_GRACE
	(cd "$PYNFS/nfs4.1" && exec runuser -u "${SUDO_USER:-root}" -- "$PY" -c '
import use_local
import sys, time
from nfs4client import NFS4Client
from rpc.security import AuthSys
from server41tests.environment import open_file, check
from xdrdef.nfs4_const import *
from xdrdef.nfs4_type import open_to_lock_owner4, lock_owner4, locker4
import nfs_ops
op = nfs_ops.NFS4ops()
bkt = sys.argv[1].encode()
c = NFS4Client(b"127.0.0.1", 2049, minorversion=1)
c.set_cred(AuthSys().init_cred(uid=0, gid=0, name=b"fsio-recc"))
s = c.new_client(b"fsio-recc-" + bkt).create_session()
res = s.compound([op.putrootfh(), op.lookup(bkt), op.lookup(b"f"), op.getfh()])
check(res)
fh = res.resarray[-1].object
# NFS4ERR_DELAY while the predecessor of A is still listed
seen = []
for _ in range(600):
    res = open_file(s, b"ro", path=fh, claim_type=CLAIM_PREVIOUS,
                    access=OPEN4_SHARE_ACCESS_BOTH, deny=OPEN4_SHARE_DENY_NONE,
                    deleg_type=OPEN_DELEGATE_NONE)
    st = nfsstat4[res.status]
    if not seen or seen[-1] != st:
        seen.append(st)
    if res.status != NFS4ERR_DELAY:
        break
    time.sleep(0.5)
print("open reclaim", " ".join(seen), flush=True)
check(res)
stateid = res.resarray[-2].stateid
check(s.compound([op.reclaim_complete(FALSE)]))
lo = locker4(open_owner=open_to_lock_owner4(0, stateid, 0,
                                            lock_owner4(0, b"rl")),
             new_lock_owner=True)
res = s.compound([op.putfh(fh), op.lock(WRITE_LT, True, 40, 10, lo)])
print("lock reclaim after RECLAIM_COMPLETE", nfsstat4[res.status], flush=True)
' "$BKT") >> "$OUT/restart-recc.out" 2>&1
	check "a LOCK reclaim after RECLAIM_COMPLETE:  NFS4ERR_NO_GRACE" \
		grep -aq '^lock reclaim after RECLAIM_COMPLETE NFS4ERR_NO_GRACE' \
		"$OUT/restart-recc.out"
	got="$(try "$B/$BKT/f" 20 10)"
	ingrace=$([[ "$(swept)" -eq "$before" ]] && echo yes || echo no)
	check "during A's grace (still in it:  $ingrace), [20, 30) held (got $got)" \
		test "$got" = EAGAIN -a "$ingrace" = yes
	# A's grace (45 s), after its predecessor's watch lapses
	for _ in $(seq 1200); do
		[[ "$(swept)" -gt "$before" ]] && break
		sleep 0.1
	done
	check "A's librgw swept its predecessor at grace's end" \
		test "$(swept)" -gt "$before"
	got="$(try "$B/$BKT/f" 20 10)"
	check "after A's grace, [20, 30) free:  dropped (got $got)" test "$got" = ok
	got="$(try "$B/$BKT/f" 0 10)"
	check "after A's grace, [0, 10) held:  reclaimed (got $got)" test "$got" = EAGAIN
	# the NLM reclaim:  sent while A's predecessor was listed, so it had to
	# wait;  any answer but GRANTED ends it, as Linux does
	for _ in $(seq 100); do
		grep -aq '^reclaim' "$OUT/restart-nlm.out" && break
		kill -0 "$NLM_PID" 2>/dev/null || break
		sleep 0.1
	done
	nlm="$(grep -a '^reclaim\|^unanswered' "$OUT/restart-nlm.out" | tr '\n' ' ')"
	check "the NLM client's reclaim waited unanswered (${nlm:-no reclaim})" \
		grep -aq '^unanswered [1-9]' "$OUT/restart-nlm.out"
	check "the NLM client's reclaim granted" \
		grep -aq '^reclaim GRANTED' "$OUT/restart-nlm.out"
	already() { grep -ac 'FSIO:  reclaim on .*:  reclaimed already' "$ALOG" 2>/dev/null || true; }
	abefore="$(already)"
	: > "$SYNC/nlm.again"
	for _ in $(seq 100); do
		grep -aq '^again' "$OUT/restart-nlm.out" && break
		kill -0 "$NLM_PID" 2>/dev/null || break
		sleep 0.1
	done
	check "the same reclaim again:  granted" \
		grep -aq '^again GRANTED' "$OUT/restart-nlm.out"
	# not from ganesha's own lock list (fso_lock_ask_always)
	check "the same reclaim again:  by librgw" \
		test "$(already)" -gt "$abefore"
	relocked() { grep -ac 'FSIO:  lock [^ ]* \[60, +10) .*:  0$' "$ALOG" 2>/dev/null || true; }
	rbefore="$(relocked)"
	: > "$SYNC/nlm.relock"
	for _ in $(seq 100); do
		grep -aq '^relock' "$OUT/restart-nlm.out" && break
		kill -0 "$NLM_PID" 2>/dev/null || break
		sleep 0.1
	done
	check "the same range locked anew:  granted" \
		grep -aq '^relock GRANTED' "$OUT/restart-nlm.out"
	check "the same range locked anew:  by librgw" \
		test "$(relocked)" -gt "$rbefore"
	got="$(try "$B/$BKT/f" 60 10)"
	check "after A's grace, [60, 70) held:  reclaimed by NLM (got $got)" \
		test "$got" = EAGAIN
	: > "$SYNC/nlm.end"

	timeout 10 sh -c "echo > '$SYNC/a.close'" || echo "FAIL  no helper read $SYNC/a.close"
	wait
	[[ -s "$SYNC/a.err" ]] && sed "s/^/      a:  /" "$SYNC/a.err"
	rm -rf "$SYNC"
	rm -f "$A/$BKT/f"
	rmdir "$A/$BKT" 2>/dev/null
	umount "$A" 2>/dev/null
	umount "$B" 2>/dev/null
	stop_checked "$BUILD_DIR/out/ganesha"
	stop_checked "$BUILD_DIR/out/ganesha-1" --instance 1
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

# failover:  B's client reclaims at A (R6)
if [[ "$MODE" == failover ]]; then
	if [[ -z "${PYNFS:-}" || ! -f "$PYNFS/nfs4.1/nfs4client.py" ]]; then
		echo "error: PYNFS must name a pynfs checkout (no nfs4.1/nfs4client.py in '${PYNFS:-}')" >&2
		exit 2
	fi
	PYNFS="$(realpath "$PYNFS")"
	PY="$PYNFS/.venv/bin/python"
	[[ -x "$PY" ]] || PY=python3
	OUT="${LOGDIR:-$BUILD_DIR/out}"
	mkdir -p "$OUT"
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --daemon > /dev/null ||
		{ echo "error: gateway A did not start" >&2; exit 1; }
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --instance 1 \
		--daemon > /dev/null ||
		{ echo "error: gateway B did not start" >&2; exit 1; }
	ALOG="$BUILD_DIR/out/ganesha-librgw.log"
	mkdir -p "$A"
	mount -t nfs -o vers=4.2,noac localhost:/ "$A" ||
		{ echo "error: client A's mount failed" >&2; exit 1; }
	BKT="ganesha-failover-$$"
	mkdir "$A/$BKT" || { echo "error: mkdir of the bucket failed" >&2; exit 1; }
	chmod 777 "$A/$BKT"

	check() {
		local what="$1"
		shift
		checks=$((checks + 1))
		if "$@"; then
			echo "ok    $what"
			passed=$((passed + 1))
		else
			echo "FAIL  $what"
		fi
	}
	try() {
		python3 -c '
import errno, fcntl, os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
try:
    fcntl.lockf(fd, fcntl.LOCK_EX | fcntl.LOCK_NB, int(sys.argv[3]), int(sys.argv[2]))
    print("ok")
except OSError as e:
    print(errno.errorcode.get(e.errno, str(e.errno)))
os.close(fd)
' "$@" 2>&1
	}

	# the client through B:  creates f, locks [0, 10) and [20, 30), prints
	# f's filehandle;  creates g denying reads, and h denying nothing,
	# and prints theirs;  renews its lease until killed
	(cd "$PYNFS/nfs4.1" && exec runuser -u "${SUDO_USER:-root}" -- "$PY" -c '
import use_local
import sys, time
from nfs4client import NFS4Client
from rpc.security import AuthSys
from server41tests.environment import create_file, check
from xdrdef.nfs4_const import *
from xdrdef.nfs4_type import open_to_lock_owner4, lock_owner4, locker4
import nfs_ops
op = nfs_ops.NFS4ops()
bkt = sys.argv[1].encode()
c = NFS4Client(b"127.0.0.1", 2050, minorversion=1)
c.set_cred(AuthSys().init_cred(uid=0, gid=0, name=b"fsio-failover"))
s = c.new_client(b"fsio-failover-" + bkt).create_session()
check(s.compound([op.reclaim_complete(FALSE)]))
res = create_file(s, b"oo", path=[bkt, b"f"], attrs={FATTR4_MODE: 0o666})
check(res)
fh = res.resarray[-1].object
stateid = res.resarray[-2].stateid
for lk, start in ((b"l1", 0), (b"l2", 20)):
    lo = locker4(open_owner=open_to_lock_owner4(0, stateid, 0,
                                                lock_owner4(0, lk)),
                 new_lock_owner=True)
    check(s.compound([op.putfh(fh), op.lock(WRITE_LT, False, start, 10, lo)]))
print("fh", fh.hex(), flush=True)
for name, deny in ((b"g", OPEN4_SHARE_DENY_READ), (b"h", OPEN4_SHARE_DENY_NONE)):
    res = create_file(s, b"o" + name, path=[bkt, name], deny=deny,
                      attrs={FATTR4_MODE: 0o666})
    check(res)
    print("fh-" + name.decode(), res.resarray[-1].object.hex(), flush=True)
print("locked", flush=True)
while True:
    time.sleep(3)
    s.compound([])
' "$BKT") > "$OUT/failover-b.out" 2>&1 &
	BPID=$!
	for _ in $(seq 300); do
		grep -aq '^locked' "$OUT/failover-b.out" && break
		sleep 0.1
	done
	check "the client holds [0, 10) and [20, 30) through B" \
		grep -aq '^locked' "$OUT/failover-b.out"
	FH="$(grep -a '^fh ' "$OUT/failover-b.out" | cut -d' ' -f2)"
	FHG="$(grep -a '^fh-g ' "$OUT/failover-b.out" | cut -d' ' -f2)"
	FHH="$(grep -a '^fh-h ' "$OUT/failover-b.out" | cut -d' ' -f2)"

	# B dies, with the client's connection to it
	bpid="$(cat "$BUILD_DIR/out/ganesha-1/ganesha.pid" 2>/dev/null || true)"
	[[ -n "$bpid" ]] && kill -9 "$bpid"
	pkill -9 -P "$BPID" 2>/dev/null
	kill -9 "$BPID" 2>/dev/null
	for _ in $(seq 50); do kill -0 "$bpid" 2>/dev/null || break; sleep 0.1; done
	rm -f "$BUILD_DIR/out/ganesha-1/ganesha.pid"

	# the client fails over to A:  B's filehandle, its reclaims, then its
	# lease renewed until killed.  Each status it saw, in order
	(cd "$PYNFS/nfs4.1" && exec runuser -u "${SUDO_USER:-root}" -- "$PY" -c '
import use_local
import sys, time
from nfs4client import NFS4Client
from rpc.security import AuthSys
from server41tests.environment import open_file, check
from xdrdef.nfs4_const import *
from xdrdef.nfs4_type import open_to_lock_owner4, lock_owner4, locker4
import nfs_ops
op = nfs_ops.NFS4ops()
bkt = sys.argv[1].encode()
fh = bytes.fromhex(sys.argv[2])
c = NFS4Client(b"127.0.0.1", 2049, minorversion=1)
c.set_cred(AuthSys().init_cred(uid=0, gid=0, name=b"fsio-failover"))
s = c.new_client(b"fsio-failover-" + bkt).create_session()
def retried(what, f):
    seen = []
    for _ in range(600):
        res = f()
        st = nfsstat4[res.status]
        if not seen or seen[-1] != st:
            seen.append(st)
        if res.status not in (NFS4ERR_STALE, NFS4ERR_DELAY, NFS4ERR_GRACE):
            break
        time.sleep(0.5)
    print(what, " ".join(seen), flush=True)
    return res
res = retried("open reclaim", lambda: open_file(
    s, b"oo", path=fh, claim_type=CLAIM_PREVIOUS,
    access=OPEN4_SHARE_ACCESS_BOTH, deny=OPEN4_SHARE_DENY_NONE,
    deleg_type=OPEN_DELEGATE_NONE))
check(res)
stateid = res.resarray[-2].stateid
def reclaim(lk, start):
    lo = locker4(open_owner=open_to_lock_owner4(0, stateid, 0,
                                                lock_owner4(0, lk)),
                 new_lock_owner=True)
    return s.compound([op.putfh(fh), op.lock(WRITE_LT, True, start, 10, lo)])
retried("lock reclaim", lambda: reclaim(b"l1", 0))
res = reclaim(b"l3", 40)
print("never held", nfsstat4[res.status], flush=True)
res = open_file(s, b"zz", path=fh, claim_type=CLAIM_PREVIOUS,
                access=OPEN4_SHARE_ACCESS_BOTH, deny=OPEN4_SHARE_DENY_NONE,
                deleg_type=OPEN_DELEGATE_NONE)
print("open never held", nfsstat4[res.status], flush=True)
# B, dead, has its reclaim window open, its opens expired:  another client
# may not deny reads of h, which this one has yet to reclaim
s2 = c.new_client(b"fsio-failover-other-" + bkt).create_session()
check(s2.compound([op.reclaim_complete(FALSE)]))
res = open_file(s2, b"o2", path=[bkt, b"h"], deny=OPEN4_SHARE_DENY_READ)
print("other denies h", nfsstat4[res.status], flush=True)
def reopen(owner, handle, deny):
    return open_file(s, owner, path=handle, claim_type=CLAIM_PREVIOUS,
                     access=OPEN4_SHARE_ACCESS_BOTH, deny=deny,
                     deleg_type=OPEN_DELEGATE_NONE)
retried("h reclaim", lambda: reopen(b"oh", bytes.fromhex(sys.argv[4]),
                                    OPEN4_SHARE_DENY_NONE))
retried("g reclaim", lambda: reopen(b"og", bytes.fromhex(sys.argv[3]),
                                    OPEN4_SHARE_DENY_READ))
res = open_file(s2, b"o2", path=[bkt, b"g"])
print("other reads g", nfsstat4[res.status], flush=True)
check(s.compound([op.reclaim_complete(FALSE)]))
print("reclaimed", flush=True)
while True:
    time.sleep(3)
    s.compound([])
' "$BKT" "$FH" "$FHG" "$FHH") > "$OUT/failover-a.out" 2>&1 &
	APID=$!
	for _ in $(seq 3000); do
		grep -aq '^reclaimed' "$OUT/failover-a.out" && break
		grep -aq 'Traceback' "$OUT/failover-a.out" && break
		sleep 0.1
	done
	check "B's filehandle opened by reclaim at A:  $(grep -a '^open reclaim' "$OUT/failover-a.out")" \
		grep -aq '^open reclaim.* NFS4_OK$' "$OUT/failover-a.out"
	check "A's librgw found the handle among the dead gateway's heads" \
		grep -aq 'a missed handle found in a reclaim window' "$ALOG"
	check "the [0, 10) lock reclaimed at A:  $(grep -a '^lock reclaim' "$OUT/failover-a.out")" \
		grep -aq '^lock reclaim.* NFS4_OK$' "$OUT/failover-a.out"
	check "a reclaim of [40, 50), never held:  NFS4ERR_NO_GRACE" \
		grep -aq '^never held NFS4ERR_NO_GRACE$' "$OUT/failover-a.out"
	check "an open reclaim by an open-owner that never opened it:  NFS4ERR_NO_GRACE" \
		grep -aq '^open never held NFS4ERR_NO_GRACE$' "$OUT/failover-a.out"
	check "another client denying reads of a file not yet reclaimed:  $(grep -a '^other denies h' "$OUT/failover-a.out")" \
		grep -aq '^other denies h NFS4ERR_SHARE_DENIED$' "$OUT/failover-a.out"
	check "that file reclaimed:  $(grep -a '^h reclaim' "$OUT/failover-a.out")" \
		grep -aq '^h reclaim.* NFS4_OK$' "$OUT/failover-a.out"
	check "an open denying reads reclaimed, its deny with it:  $(grep -a '^g reclaim' "$OUT/failover-a.out")" \
		grep -aq '^g reclaim.* NFS4_OK$' "$OUT/failover-a.out"
	check "another client reading it:  $(grep -a '^other reads g' "$OUT/failover-a.out")" \
		grep -aq '^other reads g NFS4ERR_SHARE_DENIED$' "$OUT/failover-a.out"
	got="$(try "$A/$BKT/f" 0 10)"
	check "A's client's lock of [0, 10):  the reclaimed lock (got $got)" test "$got" = EAGAIN
	got="$(try "$A/$BKT/f" 20 10)"
	check "A's client's lock of [20, 30):  still the dead gateway's (got $got)" \
		test "$got" = EAGAIN
	# B's reclaim window (rgw_fsio_reclaim_window, 90 s) ends
	for _ in $(seq 200); do
		[[ "$(try "$A/$BKT/f" 20 10)" == ok ]] && break
		sleep 1
	done
	got="$(try "$A/$BKT/f" 20 10)"
	check "after B's window, [20, 30) free:  dropped (got $got)" test "$got" = ok
	got="$(try "$A/$BKT/f" 0 10)"
	check "after B's window, [0, 10) held:  reclaimed (got $got)" test "$got" = EAGAIN

	pkill -9 -P "$APID" 2>/dev/null
	kill -9 "$APID" 2>/dev/null
	wait
	rm -f "$A/$BKT"/{f,g,h}
	rmdir "$A/$BKT" 2>/dev/null
	umount "$A" 2>/dev/null
	stop_checked "$BUILD_DIR/out/ganesha"
	echo "$passed of $checks checks as expected"
	[[ $passed -eq $checks ]]
	exit
fi

# deleg:  delegations granted by A, recalled by B's opens, passed by S3 PUTs
if [[ "$MODE" == deleg ]]; then
	OUT="${LOGDIR:-$BUILD_DIR/out}"
	mkdir -p "$OUT"
	RGWLOG="$OUT/deleg-radosgw.log"
	pid="$(cat "$BUILD_DIR/out/radosgw.8000.pid" 2>/dev/null || true)"
	if [[ -n "$pid" ]]; then
		kill "$pid"
		for _ in $(seq 30); do kill -0 "$pid" 2>/dev/null || break; sleep 1; done
	fi
	"$BUILD_DIR/bin/radosgw" -c "$BUILD_DIR/ceph.conf" --log-file="$RGWLOG" \
		--debug-rgw=10 --debug-ms=0 \
		--admin-socket="$BUILD_DIR/out/radosgw.8000.asok" \
		--pid-file="$BUILD_DIR/out/radosgw.8000.pid" \
		-n client.rgw.8000 '--rgw_frontends=beast port=8000' ||
		{ echo "error: radosgw did not start" >&2; exit 1; }
	for _ in $(seq 60); do curl -s -o /dev/null http://localhost:8000 && break; sleep 1; done
	# A at the rgw log preset:  its STATE and EXPORT lines (every export
	# reference taken and dropped, with its caller) are the record of
	# what it holds at shutdown
	"$VSTART" "${GANESHA_ARGS[@]}" --log rgw --fsio-delivery reliable \
		--delegations RW --daemon > /dev/null ||
		{ echo "error: gateway A did not start" >&2; exit 1; }
	"$VSTART" "${GANESHA_ARGS[@]}" --fsio-delivery reliable --instance 1 \
		--daemon > /dev/null ||
		{ echo "error: gateway B did not start" >&2; exit 1; }
	ALOG="$BUILD_DIR/out/ganesha-librgw.log"
	BLOG="$BUILD_DIR/out/ganesha-1-librgw.log"
	mkdir -p "$A" "$B"
	mount -t nfs -o vers=4.2 localhost:/ "$A" ||
		{ echo "error: client A's mount failed" >&2; exit 1; }
	BKT="ganesha-deleg-$$"
	mkdir "$A/$BKT" || { echo "error: mkdir of the bucket failed" >&2; exit 1; }
	mount -t nfs -o vers=4.2,port=2050,noac localhost:/ "$B" ||
		{ echo "error: client B's mount failed" >&2; exit 1; }

	# check WHAT COND...:  COND, a command, holds
	check() {
		local what="$1"
		shift
		checks=$((checks + 1))
		if "$@"; then
			echo "ok    $what"
			passed=$((passed + 1))
		else
			echo "FAIL  $what"
		fi
	}
	# count LOG PATTERN:  the lines of LOG matching PATTERN
	count() { grep -ac -- "$2" "$1"; }
	# granted N TYPE:  A's librgw logged more than N requests of TYPE
	# (1 read, 2 write), within 10 s;  the recall that follows shows the
	# grant held
	granted() {
		for _ in $(seq 100); do
			[[ $(count "$ALOG" "FSIO:  delegation $2 for client") -gt $1 ]] && return 0
			sleep 0.1
		done
		return 1
	}
	# returned N:  A's librgw logged more than N returns, within 10 s
	returned() {
		for _ in $(seq 100); do
			[[ $(count "$ALOG" "FSIO:  delegation 0 for client") -gt $1 ]] && return 0
			sleep 0.1
		done
		return 1
	}
	# kept N RC:  5 s on, A's librgw logged no return past N, and radosgw
	# no recall past RC
	kept() {
		sleep 5
		[[ $(count "$ALOG" "FSIO:  delegation 0 for client") -eq $1 ]] &&
			[[ $(count "$RGWLOG" "FSIO:  recalled client") -eq $2 ]]
	}
	# reads FILE CONTENT:  FILE has CONTENT, within 10 s
	reads() {
		for _ in $(seq 100); do
			[[ "$(cat "$1")" == "$2" ]] && return 0
			sleep 0.1
		done
		return 1
	}
	# within S CMD...:  CMD succeeds in under S seconds
	within() {
		local s="$1" t0 t1
		shift
		t0=$(date +%s)
		timeout "$s" "$@" || return 1
		t1=$(date +%s)
		[[ $((t1 - t0)) -lt $s ]]
	}

	# a read delegation, recalled by a write open through B
	F1="$BKT/read-deleg"
	printf hello > "$B/$F1"
	g=$(count "$ALOG" "FSIO:  delegation 1 for client")
	r=$(count "$ALOG" "FSIO:  delegation 0 for client")
	rc=$(count "$BLOG" "FSIO:  recalled client")
	cat "$A/$F1" > /dev/null
	check "A's client's read open:  A asks librgw for a read delegation" granted "$g" 1
	check "B's write open waits for the recall and completes" \
		within 60 sh -c "printf more >> '$B/$F1'"
	check "B's gateway sent the RECALL" \
		test "$(count "$BLOG" "FSIO:  recalled client")" -gt "$rc"
	check "A's client returned the read delegation" returned "$r"
	check "A reads B's append" test "$(cat "$A/$F1")" = hellomore

	# a write delegation on a file A's client holds open, recalled by a
	# read open through B
	F2="$BKT/write-deleg"
	printf x > "$B/$F2"
	g=$(count "$ALOG" "FSIO:  delegation 2 for client")
	r=$(count "$ALOG" "FSIO:  delegation 0 for client")
	exec 7>> "$A/$F2"
	printf abc >&7
	check "A's client's write open:  A asks librgw for a write delegation" granted "$g" 2
	check "B's read open waits for the recall and completes" \
		within 60 sh -c "cat '$B/$F2' > /dev/null"
	check "A's client returned the write delegation" returned "$r"
	exec 7>&-
	check "A's close publishes:  B reads what A wrote under the delegation" \
		test "$(cat "$B/$F2")" = xabc

	# a write delegation is a kind of write open:  A's client opens,
	# writes and closes, then does it again locally under the delegation,
	# whose writes reach the gateway with no open of theirs (the client's
	# close does not wait for them, under ganesha's 100 KiB space limit);
	# B's read open recalls the delegation, and its return publishes them
	F4="$BKT/write-deleg-local"
	printf x > "$B/$F4"
	g=$(count "$ALOG" "FSIO:  delegation 2 for client")
	r=$(count "$ALOG" "FSIO:  delegation 0 for client")
	printf abc >> "$A/$F4"
	check "A's client's write open:  A asks librgw for a write delegation" granted "$g" 2
	printf def >> "$A/$F4"
	check "B's read open waits for the recall and completes" \
		within 60 sh -c "cat '$B/$F4' > /dev/null"
	check "A's client returned the write delegation" returned "$r"
	check "the return published A's local writes:  B reads all of them" \
		test "$(cat "$B/$F4")" = xabcdef

	# an S3 PUT passes a read delegation of A's:  nothing recalled
	F3="$BKT/s3-deleg"
	printf old > "$B/$F3"
	info="$("$BUILD_DIR/bin/radosgw-admin" -c "$BUILD_DIR/ceph.conf" user info --uid=testid 2>/dev/null)"
	AK="$(jq -r '.keys[0].access_key' <<<"$info")"
	SK="$(jq -r '.keys[0].secret_key' <<<"$info")"
	g=$(count "$ALOG" "FSIO:  delegation 1 for client")
	r=$(count "$ALOG" "FSIO:  delegation 0 for client")
	rc=$(count "$RGWLOG" "FSIO:  recalled client")
	cat "$A/$F3" > /dev/null
	check "A's client's read open:  A asks librgw for a read delegation" granted "$g" 1
	printf new > "$OUT/deleg-put-body"
	t0=$(date +%s)
	code="$(curl -s -o /dev/null -w '%{http_code}' --aws-sigv4 "aws:amz:default:s3" \
		--user "$AK:$SK" -T "$OUT/deleg-put-body" "http://localhost:8000/$F3")"
	t1=$(date +%s)
	check "the S3 PUT completes (200, got $code)" test "$code" = 200
	check "the S3 PUT completes before the lease (took $((t1 - t0)) s)" \
		test $((t1 - t0)) -lt 15
	check "the S3 PUT recalled nothing, A's client keeps its delegation" \
		kept "$r" "$rc"
	check "B reads the S3 PUT's content" reads "$B/$F3" new

	# a read delegation holds only while the NFS view has no writer:  a
	# change by another gateway landing with none, B's chmod, recalls it
	# through the invalidation A receives
	F5="$BKT/read-deleg-attr"
	printf x > "$B/$F5"
	g=$(count "$ALOG" "FSIO:  delegation 1 for client")
	r=$(count "$ALOG" "FSIO:  delegation 0 for client")
	cat "$A/$F5" > /dev/null
	check "A's client's read open:  A asks librgw for a read delegation" granted "$g" 1
	chmod 600 "$B/$F5"
	check "B's chmod recalls A's read delegation, A's client returns it" \
		returned "$r"

	# B's remove, and its rename, recall A's read delegation first
	# (§6.3):  B's gateway sends the RECALL and the client tries again
	for op in rm mv; do
		F7="$BKT/read-deleg-$op"
		printf x > "$B/$F7"
		g=$(count "$ALOG" "FSIO:  delegation 1 for client")
		r=$(count "$ALOG" "FSIO:  delegation 0 for client")
		rc=$(count "$BLOG" "FSIO:  recalled client")
		cat "$A/$F7" > /dev/null
		check "A's client's read open:  A asks librgw for a read delegation" granted "$g" 1
		if [[ $op == rm ]]; then
			check "B's remove waits for the recall and completes" \
				within 60 rm "$B/$F7"
		else
			check "B's rename waits for the recall and completes" \
				within 60 mv "$B/$F7" "$B/$F7.new"
		fi
		check "B's gateway sent the RECALL" \
			test "$(count "$BLOG" "FSIO:  recalled client")" -gt "$rc"
		check "A's client returned the read delegation" returned "$r"
		check "the name is gone on B" test ! -e "$B/$F7"
	done
	check "the renamed file has its content" test "$(cat "$B/$F7.new")" = x
	rm -f "$B/$F7.new"

	VBKT="ganesha-deleg-v-$$"
	mkdir "$A/$VBKT" || { echo "error: mkdir of the versioned bucket failed" >&2; exit 1; }
	printf '<VersioningConfiguration xmlns="http://s3.amazonaws.com/doc/2006-03-01/"><Status>Enabled</Status></VersioningConfiguration>' \
		> "$OUT/deleg-versioning"
	code="$(curl -s -o /dev/null -w '%{http_code}' --aws-sigv4 "aws:amz:default:s3" \
		--user "$AK:$SK" -T "$OUT/deleg-versioning" "http://localhost:8000/$VBKT?versioning")"
	check "versioning enabled on the second bucket (200, got $code)" test "$code" = 200
	# a versioned S3 PUT's link passes one too
	F6="$VBKT/read-deleg-versioned"
	printf v1 > "$OUT/deleg-put-body"
	curl -s -o /dev/null --aws-sigv4 "aws:amz:default:s3" --user "$AK:$SK" \
		-T "$OUT/deleg-put-body" "http://localhost:8000/$F6"
	g=$(count "$ALOG" "FSIO:  delegation 1 for client")
	r=$(count "$ALOG" "FSIO:  delegation 0 for client")
	rc=$(count "$RGWLOG" "FSIO:  recalled client")
	cat "$A/$F6" > /dev/null
	check "A's client's read open of a version:  A asks librgw for a read delegation" \
		granted "$g" 1
	printf v2 > "$OUT/deleg-put-body"
	code="$(curl -s -o /dev/null -w '%{http_code}' --aws-sigv4 "aws:amz:default:s3" \
		--user "$AK:$SK" -T "$OUT/deleg-put-body" "http://localhost:8000/$F6")"
	check "the versioned S3 PUT completes (200, got $code)" test "$code" = 200
	check "its link recalled nothing, A's client keeps its delegation" \
		kept "$r" "$rc"
	check "B reads the new current version" reads "$B/$F6" v2

	rm -f "$OUT/deleg-put-body" "$OUT/deleg-versioning" "$A/$F1" "$A/$F2" \
		"$A/$F3" "$A/$F4" "$A/$F5"
	rmdir "$A/$BKT" 2>/dev/null
	umount "$A" 2>/dev/null
	umount "$B" 2>/dev/null
	stop_checked "$BUILD_DIR/out/ganesha"
	stop_checked "$BUILD_DIR/out/ganesha-1" --instance 1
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

# the overwrite access check (§4.6, stage 4).  expect_a WHAT WANT CMD...:
# expect's, CMD run on A's side
expect_a() {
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
	echo "FAIL  $what:  A shows '$got', expected '$want'"
}
as() { local u="$1"; shift; setpriv --reuid="$u" --regid="$u" --clear-groups "$@"; }
# the command's output, or "denied" for EACCES
denied() {
	local out
	if out="$("$@" 2>&1)"; then
		echo "$out"
	elif [[ "$out" == *"Permission denied"* ]]; then
		echo denied
	else
		echo "error: $out"
	fi
}
U=1001
V=1002
OW="ow-$$"
FA3="$A/$BKT/$OW"
FB3="$B/$BKT/$OW"
A3="$MNT/a3"
A4="$MNT/a4"
SYNC="$BUILD_DIR/out/ganesha-ow-$$"
mkdir -p "$SYNC" "$A3" "$A4"
chmod 777 "$SYNC"
mkfifo -m 666 "$SYNC/reader" "$SYNC/writer"
printf original > "$FA3"
chown "$U:$U" "$FA3"
chmod 600 "$FA3"
expect "the overwrite's file:  B's mode" 600 stat -c %a "$FB3"
# U's read open on A, before the overwrite:  it reads once released
as "$U" python3 -c '
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
open(sys.argv[3], "w").write("opened")
open(sys.argv[2]).read()
sys.stdout.write(os.pread(fd, 64, 0).decode())
' "$FA3" "$SYNC/reader" "$SYNC/opened" > "$SYNC/reader.out" 2>&1 &
reader=$!
# the reader's open before the overwrite begins:  one opened during it
# reads the session (U owns the file)
for ((i = 0; i < 100; i++)); do
	[[ -s "$SYNC/opened" ]] && break
	sleep 0.1
done
# U's write open on B:  a write at 0, synced to B's gateway, the open
# held until released
as "$U" python3 -c '
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
os.pwrite(fd, b"SECRET", 0)
os.fsync(fd)
open(sys.argv[3], "w").write("written")
open(sys.argv[2]).read()
os.close(fd)
' "$FB3" "$SYNC/writer" "$SYNC/written" > "$SYNC/writer.out" 2>&1 &
writer=$!
for ((i = 0; i < 100; i++)); do
	[[ -s "$SYNC/written" ]] && break
	sleep 0.1
done
checks=$((checks + 1))
if [[ -s "$SYNC/written" ]]; then
	echo "ok    U's write at 0 through B, its open held"
	passed=$((passed + 1))
else
	echo "FAIL  U's write at 0 through B:  '$(cat "$SYNC/writer.out")'"
fi
chmod 755 "$FA3"
expect_a "A's widening chmod during the overwrite:  A's mode" 755 stat -c %a "$FA3"
# V's checks on A through mounts of their own with noac, so each asks the
# gateway:  v4.2, and v3
mount -t nfs -o vers=4.2,noac localhost:/ "$A4" ||
	echo "FAIL  the second v4 mount of A"
checks=$((checks + 1))
if out="$(mount -t nfs -o vers=3,noac,nolock localhost:/ "$A3" 2>&1)"; then
	echo "ok    the v3 mount of A"
	passed=$((passed + 1))
else
	echo "FAIL  the v3 mount of A:  '$out'"
	rpcinfo -p localhost | sed 's/^/      /'
fi
FA3V4="$A4/$BKT/$OW"
expect_a "the overwrite:  V's v4 read on A" denied denied as "$V" cat "$FA3V4"
FA3V3="$A3/$BKT/$OW"
# ACCESS's answer;  "missing" when V cannot find the file at all
expect_a "the overwrite:  V's v3 ACCESS on A clears read" no \
	as "$V" sh -c "test -e '$FA3V3' || { echo missing; exit; }; test -r '$FA3V3' && echo yes || echo no"
expect_a "the overwrite:  V's v3 ACCESS on A clears execute" no \
	as "$V" sh -c "test -e '$FA3V3' || { echo missing; exit; }; test -x '$FA3V3' && echo yes || echo no"
expect_a "the overwrite:  V's v3 read on A" denied denied as "$V" cat "$FA3V3"
# release FIFO:  its helper reads it;  bounded, a helper that died early
# never opening it
release() { timeout 10 sh -c "echo > '$1'" || echo "FAIL  no helper read $1"; }
release "$SYNC/reader"
wait "$reader"
checks=$((checks + 1))
# a reader follows the view at its next READ (§4.7 rule 7):  the
# session's content, which the check does not refuse it
if [[ "$(cat "$SYNC/reader.out")" == SECRETal ]]; then
	echo "ok    the overwrite:  U's earlier read open on A keeps reading"
	passed=$((passed + 1))
else
	echo "FAIL  the overwrite:  U's earlier read open on A read '$(cat "$SYNC/reader.out")'"
fi
release "$SYNC/writer"
wait "$writer"
expect_a "the overwrite published:  V reads on A" SECRETal as "$V" cat "$FA3V4"
expect_a "the overwrite published:  V reads through v3 on A" SECRETal \
	as "$V" cat "$FA3V3"
# a v3 client renames a file it has just written, rsync's temporary file
# (FSIO design §6.3, T15(k)):  the close's COMMIT leaves the global open's
# session unpublished, so the rename publishes it first rather than
# returning EPERM
RN="rn-$$"
checks=$((checks + 1))
if out="$(sh -c "printf renamed > '$A3/$BKT/$RN.tmp' && mv '$A3/$BKT/$RN.tmp' '$A3/$BKT/$RN'" 2>&1)"; then
	echo "ok    the v3 rename of a file just written"
	passed=$((passed + 1))
else
	echo "FAIL  the v3 rename of a file just written:  '$out'"
fi
expect "the v3 rename:  B reads the new name" renamed cat "$B/$BKT/$RN"
expect "the v3 rename:  the old name is gone on B" gone \
	sh -c "test -e '$B/$BKT/$RN.tmp' && echo present || echo gone"
rm -f "$A/$BKT/$RN" "$A/$BKT/$RN.tmp"
umount "$A3" 2>/dev/null
umount "$A4" 2>/dev/null
rm -rf "$SYNC"
rm -f "$FA3"

rm -f "$FA"
rmdir "$A/$BKT" 2>/dev/null
umount "$A" 2>/dev/null
umount "$B" 2>/dev/null
stop_checked "$BUILD_DIR/out/ganesha"
stop_checked "$BUILD_DIR/out/ganesha-1" --instance 1

echo "$passed of $checks checks as expected"
[[ $passed -eq $checks ]]
