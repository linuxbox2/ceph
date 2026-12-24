#!/bin/bash
#
# Run nfs-ganesha's FSAL_RGW against a vstart cluster's build tree.
#
# By default the whole stack, as rgw-vstart.sh starts its own:  stops
# anything earlier, starts a RADOS vstart cluster, enables the zonegroup's
# fsio and gc-manifest features, restarts radosgw on 8000 so it serves
# them (vstart creates RGW's users only when it starts one), writes
# s3tests.conf, and starts --ganesha N gateways, each as --attach would;
# --stop takes it all down.  --attach runs one gateway against a cluster
# already up, as ganesha-gateways.sh and fsio_validate.rs do.
#
# librgw is loaded from the build directory (lib/), so no ceph install is
# needed.  Ganesha itself is installed under a prefix (default
# /cache/nfs-rgw);  --rebuild builds and installs it against this tree first.
#
# Usage (from the build directory, as root):
#   sudo ../src/script/rgw/ganesha-vstart.sh [OPTIONS]
#   sudo ../src/script/rgw/ganesha-vstart.sh --stop
#   sudo ../src/script/rgw/ganesha-vstart.sh --attach [OPTIONS]
#
# Stack options (without --attach):
#   --ganesha N         Gateways to start, instances 0 to N-1 (default: 1;
#                       0 for the cluster and radosgw alone)
#   --mount             Mount each gateway, NFSv4.2, on ganesha-mnt/gN in
#                       the build directory (default: no mounts).  Not
#                       under out/, which vstart.sh -n empties:  a mount
#                       left there would hang it
#   --ramdisk           The cluster's data on /dev/shm, as fsio_validate.rs
#                       --ramdisk puts it
#   --vstart-debug      vstart.sh -d:  the daemons' debug logging
#   --stop              Unmount, stop the gateways, radosgw and the
#                       cluster, and remove the ramdisk
#
# Gateway options (each gateway the stack starts, or the one --attach
# starts):
#   --prefix DIR        Ganesha install prefix (default: /cache/nfs-rgw)
#   --rebuild DIR       Configure, build (as $SUDO_USER) and install the
#                       nfs-ganesha checkout DIR against this tree first;
#                       its build directory is DIR/build
#   --installed         Load librgw from the system library path, not
#                       the build directory
#   --conf FILE         Use FILE as ganesha.conf instead of generating one
#   --user UID          RGW user the export mounts as (default: testid,
#                       vstart's user;  other users' keys are read with
#                       radosgw-admin)
#   --name NAME         Ceph entity librgw runs as (e.g. client.rgw.8000);
#                       default: librgw's own default
#   --debug-rgw N       librgw debug level (default: 20)
#   --log PRESET        Ganesha log components:  quiet (Ganesha's
#                       defaults), rgw (FSAL, protocol, state,
#                       callbacks and up-calls at FULL_DEBUG;  the
#                       default), full (ALL=FULL_DEBUG)
#   --protocols LIST    NFS protocols to export (default: 3,4)
#   --fsio-delivery M   The export's FSIO_Delivery, relaxed or reliable
#                       (default:  none written, FSAL_RGW's relaxed)
#   --delegations D     NFSv4 delegations:  NFSV4 Delegations = true and
#                       the export's Delegations = D, R or RW (default:
#                       none written, ganesha's none)
#   --grace             A grace period after each start (NFSV4 Graceless =
#                       false), short:  Lease_Lifetime 10, Grace_Period
#                       45, past a dead gateway's watch timeout (30 s), as
#                       ganesha's default 90 is (default:  graceless)
#   --extra-export M    A second export of "/" (Export_Id 78, pseudo
#                       /extra) with FSIO_Delivery M:  differing from the
#                       first's, librgw's conflicting-exports rule fails it
#   --gtest BIN         Run BIN, a ganesha gtest suite (src/gtest), on this
#                       configuration in place of ganesha.nfsd:  in the
#                       foreground, its status the script's;  it serves
#                       the port itself while it runs
#   --gdb               With --gtest, run it under gdb -batch, printing
#                       every thread's backtrace where it stops
#   --instance N        A further ganesha on this host (default 0):  port
#                       2049+N, NFSv4 only, no NLM or RQUOTA, its own
#                       server owner and recovery root, its files under
#                       out/ganesha-N/ and out/ganesha-N*.log
#   --no-fsio           Leave the zonegroup's fsio and gc-manifest features
#                       as they are (default: enable both, so librgw serves
#                       FSIO-capable buckets through FSIO)
#   --daemon            Run in the background and wait for port 2049
#                       (default: foreground, stop with Ctrl-C)
#   --attach            One gateway against the running cluster;  with
#                       --stop, stop that gateway alone
#   --stop              Stop a daemon started with --daemon (--attach), or
#                       the whole stack
#   --dry-run           Print the configuration and commands, run nothing
#
# Files, all under out/ in the build directory:
#   ganesha/ganesha.conf   the generated configuration
#   ganesha/ganesha.pid    the pid file
#   ganesha.log            Ganesha's log
#   ganesha-librgw.log     librgw's log

set -euo pipefail

PREFIX=/cache/nfs-rgw
REBUILD=""
INSTALLED=false
CONF_IN=""
RGW_USER=testid
CEPH_NAME=""
DEBUG_RGW=20
LOG_PRESET=rgw
PROTOCOLS=3,4
FSIO=true
FSIO_DELIVERY=""
EXTRA_EXPORT=""
DELEGATIONS=""
GRACE=false
INSTANCE=0
DAEMON=false
STOP=false
DRY_RUN=false
ATTACH=false
GANESHAS=1
MOUNT=false
RAMDISK=false
VSTART_DEBUG=false
# the gateway options, which the stack passes to each gateway it starts
GW_ARGS=()

while [[ $# -gt 0 ]]; do
	case "$1" in
		--prefix)     PREFIX="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--rebuild)    REBUILD="$2"; shift 2 ;;
		--installed)  INSTALLED=true; GW_ARGS+=("$1"); shift ;;
		--conf)       CONF_IN="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--user)       RGW_USER="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--name)       CEPH_NAME="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--debug-rgw)  DEBUG_RGW="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--log)        LOG_PRESET="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--protocols)  PROTOCOLS="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--fsio-delivery) FSIO_DELIVERY="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--extra-export) EXTRA_EXPORT="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--delegations) DELEGATIONS="$2"; GW_ARGS+=("$1" "$2"); shift 2 ;;
		--grace) GRACE=true; GW_ARGS+=("$1"); shift ;;
		--attach)     ATTACH=true; shift ;;
		--ganesha)    GANESHAS="$2"; shift 2 ;;
		--mount)      MOUNT=true; shift ;;
		--ramdisk)    RAMDISK=true; shift ;;
		--vstart-debug) VSTART_DEBUG=true; shift ;;
		--gtest)      GTEST="$2"; shift 2 ;;
		--gdb)        GDB=true; shift ;;
		--instance)   INSTANCE="$2"; shift 2 ;;
		--no-fsio)    FSIO=false; shift ;;
		--daemon)     DAEMON=true; shift ;;
		--stop)       STOP=true; shift ;;
		--dry-run)    DRY_RUN=true; shift ;;
		*) echo "unknown option: $1" >&2; exit 1 ;;
	esac
done

case "$DELEGATIONS" in
	""|R|RW) ;;
	*) echo "error: --delegations must be R or RW" >&2; exit 1 ;;
esac

case "$LOG_PRESET" in
	quiet|rgw|full) ;;
	*) echo "error: --log must be quiet, rgw or full" >&2; exit 1 ;;
esac

BUILD_DIR="$(pwd)"
if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
	echo "error: run this from the build directory" >&2
	exit 1
fi
SRC_DIR="$(grep -m1 'CMAKE_HOME_DIRECTORY' CMakeCache.txt | cut -d= -f2)"

if ! $DRY_RUN && [[ $(id -u) -ne 0 ]]; then
	echo "error: run as root (sudo)" >&2
	exit 1
fi

OWNER="${SUDO_USER:-root}"

# --- the stack ---

if ! $ATTACH; then
	if [[ -n "${GTEST:-}" ]]; then
		echo "error: --gtest runs on a running cluster:  add --attach" >&2
		exit 1
	fi
	if [[ ! "$GANESHAS" =~ ^[0-9]+$ ]]; then
		echo "error: --ganesha takes a number" >&2
		exit 1
	fi
	RAMDISK_DEV=/dev/shm/fsio-validate-dev
	MNT="$BUILD_DIR/ganesha-mnt"
	RGW_PID="$BUILD_DIR/out/radosgw.8000.pid"
	CEPH=("$BUILD_DIR/bin/ceph" -c "$BUILD_DIR/ceph.conf")
	ADMIN=("$BUILD_DIR/bin/radosgw-admin" -c "$BUILD_DIR/ceph.conf")

	srun() {
		echo "+ $*" >&2
		$DRY_RUN || "$@"
	}
	# radosgw-admin with a limit:  a cluster that went away is an
	# error, never a wait
	admin() {
		$DRY_RUN && { echo "+ radosgw-admin $*" >&2; return 0; }
		timeout 60 "${ADMIN[@]}" "$@" || {
			echo "error: radosgw-admin $*:  failed or timed out" >&2
			exit 1
		}
	}
	# the files back to the invoking user, as fsio_validate.rs's
	# rados-chown step does
	give_back() {
		$DRY_RUN && return 0
		chown -R "$OWNER" "$BUILD_DIR"/{asok,dev,out,ceph.conf,keyring} \
			"$BUILD_DIR/s3tests.conf" 2>/dev/null || true
	}
	# stopped once its pid file's lock is free, which a new radosgw must
	# take:  the pid in the file need not be the process holding the lock
	# (2026-12-24:  one stopped while still starting held it for some
	# seconds after that pid had gone);  radosgw ends itself 120 s after
	# a SIGTERM (handle_sigterm's alarm)
	stop_radosgw() {
		local pid
		pid="$(cat "$RGW_PID" 2>/dev/null || true)"
		# a pid file can outlive its process, and the pid be reused
		if [[ -n "$pid" && "$(cat "/proc/$pid/comm" 2>/dev/null)" == radosgw ]]; then
			srun kill "$pid"
		fi
		$DRY_RUN && return 0
		[[ -f "$RGW_PID" ]] || return 0
		for _ in $(seq 120); do
			flock -n "$RGW_PID" true && return 0
			sleep 1
		done
		echo "error: $RGW_PID still locked 120 s after radosgw was stopped:  $(fuser "$RGW_PID" 2>&1)" >&2
		return 1
	}
	# radosgw answers on 8000, within a minute
	rgw_answers() {
		$DRY_RUN && return 0
		for _ in $(seq 60); do
			curl -s -o /dev/null http://localhost:8000 && return 0
			sleep 1
		done
		return 1
	}
	stop_stack() {
		local m dir n
		for m in "$MNT"/g*; do
			[[ -d "$m" ]] || continue
			mountpoint -q "$m" || continue
			srun umount "$m" || srun umount -f -l "$m" || true
		done
		for dir in "$BUILD_DIR"/out/ganesha "$BUILD_DIR"/out/ganesha-[0-9]*; do
			[[ -f "$dir/ganesha.pid" ]] || continue
			n="${dir##*/ganesha}"
			n="${n#-}"
			"$0" --attach --stop --instance "${n:-0}" \
				$($DRY_RUN && echo --dry-run) || true
		done
		stop_radosgw
		srun "$SRC_DIR/src/stop.sh" > /dev/null 2>&1 || true
	}

	echo "==> stopping any earlier gateways, radosgw and cluster"
	stop_stack
	if $STOP; then
		srun rm -rf "$RAMDISK_DEV"
		give_back
		echo "==> stopped"
		exit 0
	fi

	VENV=(MON=1 OSD=1 RGW=1 MGR=1 MDS=0)
	VFLAGS=(-n)
	if $RAMDISK; then
		srun mkdir -p "$RAMDISK_DEV"
		VENV+=(CEPH_DEV_DIR="$RAMDISK_DEV")
		VFLAGS+=(-o 'bluestore_block_size = 32G')
	else
		VFLAGS+=(-o 'bluestore_block_size = 2T')
	fi
	if $VSTART_DEBUG; then
		VFLAGS+=(-d)
	fi
	VLOG="$BUILD_DIR/out/vstart.log"
	echo "==> vstart.sh (${VENV[*]}), its output in $VLOG"
	mkdir -p "$BUILD_DIR/out"
	if ! srun env "${VENV[@]}" "$SRC_DIR/src/vstart.sh" "${VFLAGS[@]}" \
		> "$VLOG" 2>&1; then
		echo "error: vstart.sh failed;  its output:  $VLOG" >&2
		give_back
		exit 1
	fi
	if ! $DRY_RUN && ! timeout 60 "${CEPH[@]}" health > /dev/null 2>&1; then
		echo "error: the cluster does not answer;  vstart.sh's output:  $VLOG" >&2
		give_back
		exit 1
	fi

	echo "==> the zonegroup's fsio and gc-manifest features"
	admin zonegroup modify --rgw-zonegroup=default --enable-feature=fsio > /dev/null
	admin zonegroup modify --rgw-zonegroup=default --enable-feature=gc-manifest > /dev/null
	if ! $DRY_RUN && timeout 60 "${ADMIN[@]}" realm get > /dev/null 2>&1; then
		admin period update --commit > /dev/null
	fi

	echo "==> radosgw on 8000, restarted to serve them"
	# vstart's, up first:  one stopped while still starting can take long
	# to stop (2026-12-24)
	if ! rgw_answers; then
		echo "error: vstart's radosgw does not answer on 8000;  its log:  out/radosgw.8000.log" >&2
		give_back
		exit 1
	fi
	if ! stop_radosgw; then
		give_back
		exit 1
	fi
	srun "$BUILD_DIR/bin/radosgw" -c "$BUILD_DIR/ceph.conf" \
		--log-file="$BUILD_DIR/out/radosgw.8000.log" \
		--debug-rgw="$DEBUG_RGW" --debug-ms=0 \
		--rgw_multipart_min_part_size=32 --rgw_driver_debug_apis=true \
		--admin-socket="$BUILD_DIR/out/radosgw.8000.asok" \
		--pid-file="$RGW_PID" -n client.rgw.8000 \
		'--rgw_frontends=beast port=8000'
	if ! rgw_answers; then
		echo "error: radosgw does not answer on 8000;  its log:  out/radosgw.8000.log" >&2
		give_back
		exit 1
	fi

	SAMPLE="$SRC_DIR/qa/workunits/rgw/s3tests-rs/s3tests.conf.SAMPLE"
	S3CONF="$BUILD_DIR/s3tests.conf"
	if [[ -f "$SAMPLE" ]] && ! $DRY_RUN; then
		cp "$SAMPLE" "$S3CONF"
		sed -i "s/bucket prefix = yournamehere-/bucket prefix = $OWNER-/" "$S3CONF"
	fi

	for ((i = 0; i < GANESHAS; i++)); do
		echo "==> gateway $i on $((2049 + i))"
		GW=("$0" --attach --instance "$i" --daemon --no-fsio "${GW_ARGS[@]}")
		$DRY_RUN && GW+=(--dry-run)
		# the build, once, before the first gateway
		[[ $i -eq 0 && -n "$REBUILD" ]] && GW+=(--rebuild "$REBUILD")
		if ! "${GW[@]}"; then
			echo "error: gateway $i did not start" >&2
			give_back
			exit 1
		fi
	done

	if $MOUNT; then
		for ((i = 0; i < GANESHAS; i++)); do
			opts=vers=4.2
			[[ $i -eq 0 ]] || opts+=",port=$((2049 + i))"
			srun mkdir -p "$MNT/g$i"
			echo "==> mounting gateway $i on $MNT/g$i"
			if ! srun timeout 60 mount -t nfs -o "$opts" localhost:/ "$MNT/g$i"; then
				echo "error: the mount of gateway $i failed" >&2
				give_back
				exit 1
			fi
		done
	fi
	give_back
	$DRY_RUN && exit 0

	info="$(admin user info --uid=testid)"
	echo
	echo "==> up:  the cluster$($RAMDISK && echo " on $RAMDISK_DEV"), radosgw on 8000, $GANESHAS gateway(s)"
	echo "    s3:  http://localhost:8000  access $(jq -r '.keys[0].access_key' <<<"$info")  secret $(jq -r '.keys[0].secret_key' <<<"$info")"
	[[ -f "$S3CONF" ]] && echo "    s3tests.conf:  $S3CONF"
	for ((i = 0; i < GANESHAS; i++)); do
		sfx=""
		[[ $i -eq 0 ]] || sfx="-$i"
		echo "    gateway $i:  port $((2049 + i)), logs out/ganesha$sfx.log and out/ganesha$sfx-librgw.log$($MOUNT && echo ", mounted on $MNT/g$i")"
	done
	if ! $MOUNT && [[ $GANESHAS -gt 0 ]]; then
		echo "    mount:  sudo mount -t nfs -o vers=4.2 localhost:/ /mnt/rgw   (gateway N:  -o vers=4.2,port=2049+N)"
	fi
	echo "    stop:  sudo $0 --stop"
	exit 0
fi

if [[ ! "$INSTANCE" =~ ^[0-9]+$ ]]; then
	echo "error: --instance takes a number" >&2
	exit 1
fi
if [[ "$INSTANCE" -eq 0 ]]; then
	SUFFIX=""
else
	SUFFIX="-$INSTANCE"
	PROTOCOLS=4			# v3 needs rpcbind and the fixed ports
fi
PORT=$((2049 + INSTANCE))
GDIR="$BUILD_DIR/out/ganesha$SUFFIX"
CONF="$GDIR/ganesha.conf"
PIDFILE="$GDIR/ganesha.pid"
GLOG="$BUILD_DIR/out/ganesha$SUFFIX.log"
RLOG="$BUILD_DIR/out/ganesha$SUFFIX-librgw.log"
NFSD="$PREFIX/bin/ganesha.nfsd"

run() {
	echo "+ $*" >&2
	$DRY_RUN || "$@"
}

# --- stop ---

stop_daemon() {
	[[ -f "$PIDFILE" ]] || return 0
	local pid
	pid="$(cat "$PIDFILE" 2>/dev/null || true)"
	if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
		echo "==> stopping ganesha.nfsd (pid $pid)"
		run kill "$pid"
		$DRY_RUN || for _ in $(seq 1 30); do
			kill -0 "$pid" 2>/dev/null || break
			sleep 1
		done
		if ! $DRY_RUN && kill -0 "$pid" 2>/dev/null; then
			echo "error: pid $pid still running after 30 s" >&2
			exit 1
		fi
	fi
	run rm -f "$PIDFILE"
}

if $STOP; then
	stop_daemon
	exit 0
fi

# --- rebuild ---

if [[ -n "$REBUILD" ]]; then
	GBUILD="$REBUILD/build"
	echo "==> building nfs-ganesha $REBUILD against $SRC_DIR"
	# the FSAL includes <include/rados/...>, so the include dir is src/
	run sudo -u "$OWNER" cmake -S "$REBUILD/src" -B "$GBUILD" \
		-DCMAKE_INSTALL_PREFIX="$PREFIX" \
		-DUSE_FSAL_RGW=ON \
		-DRGW_INCLUDE_DIR="$SRC_DIR/src" \
		-DRGW_LIBRARY_DIR="$BUILD_DIR/lib" \
		-DRGW_LIBRARY="$BUILD_DIR/lib/librgw.so"
	run sudo -u "$OWNER" cmake --build "$GBUILD" -j"$(nproc)"
	run cmake --install "$GBUILD"
fi

if [[ ! -x "$NFSD" ]] && ! $DRY_RUN; then
	echo "error: $NFSD not found;  install nfs-ganesha there or use --rebuild" >&2
	exit 1
fi

# --- library path ---

if $INSTALLED; then
	LIBPATH="$PREFIX/lib64:$PREFIX/lib64/ganesha"
else
	LIBPATH="$BUILD_DIR/lib:$PREFIX/lib64:$PREFIX/lib64/ganesha"
fi

FSAL_SO="$PREFIX/lib64/ganesha/libfsalrgw.so"
if [[ -f "$FSAL_SO" ]]; then
	echo "==> libfsalrgw.so loads:"
	LD_LIBRARY_PATH="$LIBPATH" ldd "$FSAL_SO" | grep -E 'librgw|librados' || true
fi

# --- preflight ---

if ! $DRY_RUN; then
	if ss -ltnH "sport = :$PORT" | grep -q .; then
		echo "error: port $PORT is in use (kernel nfsd, or a ganesha already running?)" >&2
		ss -ltnpH "sport = :$PORT" >&2 || true
		exit 1
	fi
	# librgw and radosgw-admin wait for a monitor that is not there;  a
	# cluster that does not answer is an error now, not a hang later
	if ! timeout 20 "$BUILD_DIR/bin/ceph" -c "$BUILD_DIR/ceph.conf" health \
		> /dev/null 2>&1; then
		echo "error: no cluster answers ($BUILD_DIR/ceph.conf):  start the stack with $0, without --attach" >&2
		exit 1
	fi
	if [[ "$PROTOCOLS" == *3* ]] && ! systemctl is-active --quiet rpcbind; then
		echo "warning: rpcbind is not active;  NFSv3 mounts need it (systemctl start rpcbind)" >&2
	fi
fi

# --- fsio ---
# FSIO serves a bucket only where its zonegroup has the feature;  the GC
# entries FSIO sends are in manifest form.  librgw reads the zonegroup at
# mount, so this precedes the start.  In a realm, a period commit carries
# the change

if $FSIO; then
	echo "==> enabling the fsio and gc-manifest zonegroup features"
	ADMIN=("$BUILD_DIR/bin/radosgw-admin" -c "$BUILD_DIR/ceph.conf")
	run "${ADMIN[@]}" zonegroup modify --rgw-zonegroup=default --enable-feature=fsio > /dev/null
	run "${ADMIN[@]}" zonegroup modify --rgw-zonegroup=default --enable-feature=gc-manifest > /dev/null
	if ! $DRY_RUN && "${ADMIN[@]}" realm get > /dev/null 2>&1; then
		run "${ADMIN[@]}" period update --commit > /dev/null
	fi
fi

# --- keys ---

if [[ "$RGW_USER" == testid ]]; then
	ACCESS_KEY=0555b35654ad1656d804
	SECRET_KEY='h7GhxuBLTrlhVUyxSPUKUV8r/2EI4ngqJxD7iBdBYLhwluN30JaT3Q=='
elif $DRY_RUN; then
	ACCESS_KEY='<from radosgw-admin>'
	SECRET_KEY='<from radosgw-admin>'
else
	info="$("$BUILD_DIR/bin/radosgw-admin" -c "$BUILD_DIR/ceph.conf" user info --uid="$RGW_USER")"
	ACCESS_KEY="$(jq -r '.keys[0].access_key' <<<"$info")"
	SECRET_KEY="$(jq -r '.keys[0].secret_key' <<<"$info")"
fi

# --- configuration ---

log_components() {
	case "$LOG_PRESET" in
		quiet) ;;
		rgw) cat <<-EOF
		LOG {
			Components {
				FSAL = FULL_DEBUG;
				NFSPROTO = FULL_DEBUG;
				NFS_V4 = FULL_DEBUG;
				NFS_V4_LOCK = FULL_DEBUG;
				STATE = FULL_DEBUG;
				NFS_CB = FULL_DEBUG;
				FSAL_UP = FULL_DEBUG;
				NLM = FULL_DEBUG;
				NFS_READDIR = FULL_DEBUG;
				CACHE_INODE = FULL_DEBUG;
				EXPORT = FULL_DEBUG;
			}
		}
		EOF
		;;
		full) cat <<-EOF
		LOG {
			Components {
				ALL = FULL_DEBUG;
			}
		}
		EOF
		;;
	esac
}

INIT_ARGS="--debug-rgw=$DEBUG_RGW --log-file=$RLOG"
[[ -n "$CEPH_NAME" ]] && INIT_ARGS="--name=$CEPH_NAME $INIT_ARGS"
# a further instance is a node of its own for FSIO's per-node record
# (FSIO_LOCKING_DESIGN.md §9):  instance 0 takes ganesha's recovery node id,
# the host's, which a second instance on the host would share
[[ "$INSTANCE" -eq 0 ]] ||
	INIT_ARGS="--rgw-fsio-node-id=$(hostname)-ganesha$SUFFIX $INIT_ARGS"

DELEG_EXPORT=""
DELEG_V4=""
if [[ -n "$DELEGATIONS" ]]; then
	DELEG_EXPORT=$'\n''Delegations = '"$DELEGATIONS;"
	DELEG_V4=$'\n''Delegations = true;'
fi

GRACE_V4=$'\n''Graceless = true;'
if $GRACE; then
	GRACE_V4=$'\n''Graceless = false;'$'\n''Lease_Lifetime = 10;'$'\n''Grace_Period = 45;'
fi

DELIVERY_LINE=""
if [[ -n "$FSIO_DELIVERY" ]]; then
	DELIVERY_LINE=$'\n''FSIO_Delivery = '"$FSIO_DELIVERY;"
fi

extra_export() {
	[[ -n "$EXTRA_EXPORT" ]] || return 0
	cat <<-EOF
	EXPORT {
		Export_Id = 78;
		Path = "/";
		Pseudo = "/extra";
		Access_Type = RW;
		SecType = "sys";
		Protocols = $PROTOCOLS;
		Transports = TCP;
		Squash = No_Root_Squash;
		FSAL {
			Name = RGW;
			User_Id = "$RGW_USER";
			Access_Key_Id = "$ACCESS_KEY";
			Secret_Access_Key = "$SECRET_KEY";
			FSIO_Delivery = $EXTRA_EXPORT;
		}
	}

	EOF
}

# a further instance:  its own port, and an owner and scope of its own,
# or the client takes the two servers for one and trunks them;  v4 only
# in its core too, or it registers its own MOUNT and NFSv3 with rpcbind
# over instance 0's, and a v3 mount reaches it
instance_core() {
	[[ "$INSTANCE" -ne 0 ]] || return 0
	cat <<-EOF
	NFS_Port = $PORT;
	Protocols = 4;
	Enable_NLM = false;
	Enable_RQUOTA = false;
	EOF
}

# one Server_Scope for every gateway of the zone, each its own Server_Owner:
# RFC 8881's condition for a client to reclaim at another server (the
# locking design's §9, R6:  multi-gateway recovery, review M7)
instance_v4() {
	echo "Server_Scope = \"$(hostname)-fsio\";"
	[[ "$INSTANCE" -ne 0 ]] || return 0
	cat <<-EOF
	Server_Owner = "$(hostname)-ganesha$SUFFIX";
	RecoveryRoot = "$GDIR/recovery";
	EOF
}

generate_conf() {
	cat <<-EOF
	# generated by ganesha-vstart.sh from $BUILD_DIR
	EXPORT {
		Export_Id = 77;
		Path = "/";
		Pseudo = "/";
		Access_Type = RW;
		SecType = "sys";
		Protocols = $PROTOCOLS;
		Transports = TCP;
		Squash = No_Root_Squash;$DELEG_EXPORT
		FSAL {
			Name = RGW;
			User_Id = "$RGW_USER";
			Access_Key_Id = "$ACCESS_KEY";
			Secret_Access_Key = "$SECRET_KEY";$DELIVERY_LINE
		}
	}

	$(extra_export)
	RGW {
		ceph_conf = "$BUILD_DIR/ceph.conf";
		init_args = "$INIT_ARGS";
	}

	NFS_Core_Param {
		mount_path_pseudo = false;
	$(instance_core)
	}

	MDCACHE {
		# FSAL_RGW's readdir needs Dir_Chunk;  never 0
		Entries_HWMark = 20000;
		Dir_Chunk = 256;
	}

	NFSV4 {$GRACE_V4
		Allow_Numeric_Owners = true;
		Only_Numeric_Owners = true;$DELEG_V4
	$(instance_v4)
	}
	EOF
	log_components
}

stop_daemon
run mkdir -p "$GDIR"
[[ "$INSTANCE" -eq 0 ]] || run mkdir -p "$GDIR/recovery"
if [[ -n "$CONF_IN" ]]; then
	run cp "$CONF_IN" "$CONF"
elif $DRY_RUN; then
	echo "==> $CONF would contain:"
	generate_conf
else
	generate_conf > "$CONF"
fi
# the logs are written by root;  owned by the invoking user so they can be read
run touch "$GLOG" "$RLOG"
run chown "$OWNER" "$GDIR" "$CONF" "$GLOG" "$RLOG"

# --- start ---

# a crash leaves a core for systemd-coredump to keep
ulimit -c unlimited 2>/dev/null || true

if [[ -n "${GTEST:-}" ]]; then
	echo "==> logs:  $GLOG  $RLOG"
	echo "==> running $GTEST on export 77"
	GT=(env LD_LIBRARY_PATH="$LIBPATH" "$GTEST" --config "$CONF"
	    --logfile "$GLOG" --export 77)
	if ${GDB:-false}; then
		GT=(gdb -batch -ex "handle SIGUSR1 SIGUSR2 SIGPIPE nostop noprint pass" \
		    -ex run -ex "thread apply all bt" --args "${GT[@]}")
	fi
	run "${GT[@]}"
	exit $?
fi

CMD=(env LD_LIBRARY_PATH="$LIBPATH" "$NFSD" -f "$CONF" -L "$GLOG" -p "$PIDFILE")

echo "==> logs:  $GLOG  $RLOG"
if ! $DAEMON; then
	echo "==> starting ganesha.nfsd in the foreground (Ctrl-C to stop)"
	run "${CMD[@]}" -F
	exit $?
fi

echo "==> starting ganesha.nfsd"
run "${CMD[@]}"
$DRY_RUN && exit 0
for _ in $(seq 1 60); do
	if ss -ltnH "sport = :$PORT" | grep -q .; then
		echo "==> listening on $PORT, pid $(cat "$PIDFILE")"
		echo "    stop:  sudo $0 --attach --stop$([[ $INSTANCE -ne 0 ]] && echo " --instance $INSTANCE")  (from $BUILD_DIR)"
		exit 0
	fi
	sleep 1
done
echo "error: ganesha.nfsd not listening on $PORT after 60 s;  see $GLOG" >&2
exit 1
