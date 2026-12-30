#!/usr/bin/env -S cargo +nightly -Zscript
---
[package]
edition = "2021"
---
//! Runs a validation of FSIO on RADOS:  the steps named on the command
//! line, each a command you could run by hand, with one sudo password
//! for the whole run.  `--dry-run` prints them.
//!
//!   fsio_validate.rs [--dry-run] [--no-build] [--build DIR]
//!                    [--filter PATTERN] [--s3-profile NAME] [--timeout SECS] [--reuse]
//!                    [--tests] [--progress] [--debug-rgw LEVEL]
//!                    [--clone-latency] [--lock-bench] [--ramdisk] [--no-vstart-debug]
//!                    [--pool KIND[,KIND...]] [--ganesha-build DIR]
//!                    [--pynfs DIR] STEP|PRESET...
//!
//! `--s3-profile NAME` runs one of s3-tests-rs's nextest profiles in
//! `s3-rados`, `baseline` its pre-commit gate, with the features of RGW over
//! RADOS (`fails_on_rados,rgw_admin`), in place of the subset and the races;
//! its step's limit is then an hour.
//!
//! `--ramdisk` puts the RADOS cluster's mon and OSD data in
//! `/dev/shm/fsio-validate-dev`, a 32G BlueStore block file, removed when
//! the cluster stops;  `--no-vstart-debug` starts it without vstart's
//! `-d` (debug osd 20, debug ms 1).  The nsfs phase is unchanged.
//!
//! `--pool` names the data pools the RADOS steps run on (plan 9h), each
//! on its own fresh cluster, in the order given:
//!   replicated     as before, on one OSD                     (the default)
//!   ec             2+1 erasure-coded, the legacy backend, ec_overwrites
//!   fastec         2+1 erasure-coded, ec_overwrites and ec_optimizations
//!   all            the three
//! An EC kind's cluster has three OSDs, and its setup makes the pool
//! `fsio-ec-data`, checks its two flags with the mon, and makes it the
//! default placement's STANDARD data pool, so every bucket's heads and
//! tails are on it (its index and extra pools stay replicated).  The
//! tests read the zone when they start;  vstart's own gateway is
//! restarted only by `s3-rados`, the one step that talks to it.  The pool's objects are listed
//! before the steps, and after each step that uses it a check that the
//! step added names of its own:  `cls` under its tests' marker,
//! `cluster-tier` under `fsiom.`, the driver steps and `live` any (a bucket's
//! marker is made with it).  Its logs go to `<run>/<kind>/`, its summary
//! lines read `harness@fastec`.  `clone-to` selects its tests' own pool
//! parameters by kind.  On an EC kind, `cls` runs the CLS head test and
//! the neorados CLS test on the kind's pool (`FSIO_TEST_POOL`, which
//! they otherwise make for themselves), not the unit tests or the `nm`
//! check, which take no pool;  `cluster-tier` runs on it
//! (`FSIO_MODEL_POOL`).  `model` and `nsfs-librgw` take no pool.
//!
//! Steps:
//!   cls            the unit tests of the core, the attribute core, the
//!                  two oracles and the notifier (no cluster), the CLS
//!                  head test and the neorados CLS test, and libcls_rgw
//!                  calling no RGW symbol                     (RADOS)
//!   librgw-rados   ceph_test_librgw_file_fsio_put, then
//!                  ceph_test_librgw_file_lock (FSIO locking's
//!                  events on a mount)                        (RADOS)
//!   clone-to       the neorados CLONE_TO and pool-type tests, on the
//!                  kind's own pool parameters                (RADOS)
//!   harness        unittest_rgw_fsio_geometry (no cluster), then
//!                  ceph_test_rgw_fsio_rados, the driver's harness, and
//!                  ceph_test_rgw_fsio_lock, the locking inbox and
//!                  coordinator (RADOS)
//!   bench          the harness's benchmarks:  reads and writes by call
//!                  size and mode, against RGW PUT and GET;  a small file's
//!                  session by phase, with WITH_RGW_FSIO_PHASES;  an S3
//!                  attribute write by path, legacy, routed and guarded
//!                  (FSIO design 3.9);  S3's operations with FSIO on
//!                  and off;  each call's latency on neorados and on
//!                  librados, as distributions                 (RADOS)
//!   write2-rados   write2, and nfsns with every group flag    (RADOS)
//!   gateways       invalidations between two gateways, the second a
//!                  child process, relaxed then reliable mounts
//!                  (FSIO design 4.4)                          (RADOS)
//!   cluster-tier   the model's cluster tier, the origin check off (RADOS)
//!   live           the live open2 checker's tier:  random walks over
//!                  librgw and S3 in one process, checked by the content
//!                  oracle                                     (RADOS)
//!   live-gateways  the live checker's stage 2:  random walks across two
//!                  gateway processes, reliable then relaxed mounts,
//!                  relaxed proving the notifiers coalesced    (RADOS)
//!   s3-rados       S3's in-place attribute writers through radosgw
//!                  (FSIO design 3.9):  vstart's radosgw restarted to
//!                  read the fsio feature, s3-tests-rs's tagging, acl,
//!                  copy and object_lock tests against it, its guard-set
//!                  races (fsio_guard_race, through the fsio-s3-race
//!                  driver hint, rgw_admin), then its log:
//!                  at least one fsio_s3_setattrs, and every one on its
//!                  request's coroutine, none blocking.  Needs
//!                  S3TESTS_RS (the suite's directory) and S3TEST_CONF
//!                  (its config, port 8000)                    (RADOS)
//!   ganesha        two nfs-ganesha gateways through the kernel NFS
//!                  client (script/rgw/ganesha-gateways.sh):  reliable,
//!                  relaxed, the conflicting-exports rule, FSAL_RGW's
//!                  xattr permission checks, with ganesha's gtest
//!                  test_xattr_access, and MDCACHE's access restriction
//!                  (gtest test_access_restriction), a lock in ganesha's
//!                  own list asked of librgw (test_lock_ask_always), NFSv4
//!                  delegations
//!                  recalled by the other gateway's opens, passed by S3 PUTs
//!                  (deleg), from --ganesha-build DIR (an
//!                  nfs-ganesha build configured USE_GTEST=ON, apart from
//!                  the one installed:  USE_GTEST links LTTng into
//!                  libganesha_nfsd, and the daemon, which forks, then
//!                  crashes at exit);  and byte-range locks, pynfs's
//!                  NFSv4.0 lock tests (locks), from --pynfs DIR (a
//!                  pynfs checkout, built), and locks across a gateway's
//!                  restart with grace (restart, its v4.1 library), and
//!                  a dead gateway's client reclaiming at another
//!                  (failover, the same);  needs the
//!                  ganesha ganesha-vstart.sh --rebuild installed (RADOS)
//!   model          the model's in-memory tiers:  quick vectors skips
//!   nsfs-librgw    write2, and nfsns with every group flag but
//!                  --marker1:  a smoke test of this branch's stale
//!                  nsfs copy, whose 2,048 synced creates would
//!                  dominate the run                           (nsfs)
//! Presets:
//!   driver   cls librgw-rados clone-to harness bench write2-rados gateways
//!   core     cls cluster-tier model
//!   full     every step but ganesha and s3-rados
//!
//! Which steps a change needs is the caller's to say:  the driver runs
//! what it is told and decides nothing about what changed.
//!
//! `--filter PATTERN` runs only the gtest tests matching `*PATTERN*`, or with
//! `A:B`, `*A*` or `*B*`;  one of them that no test matched fails the run.  With
//! each suite's INIT and SHUTDOWN, in the steps whose tests are gtest
//! binaries taking a filter:  cls, librgw-rados, harness;  for s3-rados
//! it selects the s3-tests-rs tests whose names match (a regex, with
//! rgw_admin) in place of the subset and the races;  for live, the
//! checker's runs whose names contain it (the runner's `--only`).  A reproduction
//! of one test:  `fsio_validate.rs --filter RewriteVersionUnderAReader
//! librgw-rados`.  The nsfs suites cannot take one (their main() rebuilds
//! its argument string after gtest strips its own), nor can the model.
//!
//! Run it as yourself, from a terminal:  it takes `sudo -v` once and
//! keeps the ticket alive for the run.  A RADOS vstart needs root here,
//! so the RADOS phase runs under `sudo -n`:  a fresh vstart, the fsio
//! feature enabled, its steps, then the cluster stopped and the build
//! directory's run files handed back to you.  Everything else runs as
//! you, under your own descriptor limit:  the build, the nsfs phase
//! (this tree's `rgw-vstart.sh --store nsfs --clean`, its suites, the
//! gateway stopped) and `model`.  The cluster tier's runner is built as
//! you and its binary run under `sudo -n`, since root has neither your
//! toolchain nor your cargo cache.
//!
//! Every command runs under coreutils `timeout`, inside the sudo for a
//! RADOS step, so a command that never returns (a hung test) fails its
//! step instead of stalling the run, and the run goes on to its
//! teardown.  `timeout` signals the command's whole process group, TERM
//! and KILL ten seconds after.  The limits, about two to three times what
//! each has taken:  20 minutes for the build and the cluster tier, 30 for
//! the model, 15 for each ganesha pass (pynfs's lock tests wait out
//! leases, about 5), 5 for each nsfs command, 2 for stopping the cluster and
//! handing its files back, 8 for the harness, 3 for every other command;  `--timeout SECS`
//! sets them all.
//!
//! A gtest step that fails lists each failed test under its summary line,
//! with its assertions' text;  `--tests` lists every test, the passing
//! ones with their time, on the console and in the summary.
//!
//! `--debug-rgw LEVEL` starts the harness, the librgw tests and the live
//! checker, over RADOS and over nsfs, with RGW's debug output at LEVEL on stderr, into
//! their logs (`CEPH_ARGS`:  they take it only at startup, and sudo drops
//! the caller's environment);  with `--filter`, for a failing test's
//! trace.
//!
//! `--progress` prints each gtest test's result as it ends, in the steps
//! whose tests are gtest binaries;  the model's runner prints each run's
//! as it ends, with or without it.
//!
//! `--clone-latency` runs the harness's disabled DISABLED_CloneLatency
//! alone:  how long a writer's open takes to construct objects of 64, 256
//! and 512 chunks, at rgw_fsio_clone_window 1 and 10 (plan, the driver's
//! step 3, element 5).  Its CLONE_LATENCY
//! lines go into the summary;  the harness's limit is 20 minutes for it.
//!
//! `--lock-bench` runs the lock protocol's benchmarks alone (FSIO_LOCK_BENCH=1):
//! in the harness step, the coordinator test's Bench* cases (one gateway, two
//! on disjoint ranges of one file, release to grant, two contending);  in the
//! librgw-rados step, the librgw lock test's (a mandatory lock with another
//! gateway confirming).  Their `[bench]` blocks are in the steps' logs.
//!
//! `--reuse` keeps a RADOS cluster between runs, for a quick loop while
//! prototyping:  if the build directory's cluster answers, the run skips
//! the stop and the fresh vstart (it still enables fsio, which is
//! idempotent), and either way it leaves the cluster running at the end,
//! its files root's until a run without `--reuse` hands them back.  It is
//! for changes on the client side (the RGW driver, librgw, the harness),
//! which each test process loads fresh;  a running OSD keeps the cls_rgw
//! it loaded, so a cls_rgw or OSD change needs a run without it.
//!
//! Before a run it builds what the chosen steps run, unless told
//! `--no-build`;  either way it then requires the build's version to be
//! HEAD's.  Each step's output goes to `<build>/fsio-validate/<time>/
//! <step>.log`, and a line per step to `summary.txt` beside them;  the
//! exit status is non-zero if any step failed.

use std::io::IsTerminal;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

const AWS_KEY: &str = "0555b35654ad1656d804";
const AWS_SECRET: &str = "h7GhxuBLTrlhVUyxSPUKUV8r/2EI4ngqJxD7iBdBYLhwluN30JaT3Q==";

const STEPS: &[&str] = &["cls", "librgw-rados", "clone-to", "harness", "bench", "write2-rados",
                         "gateways", "cluster-tier", "live", "live-gateways", "s3-rados",
                         "ganesha", "model", "nsfs-librgw"];
const RADOS: &[&str] = &["cls", "librgw-rados", "clone-to", "harness", "bench", "write2-rados",
                         "gateways", "cluster-tier", "live", "live-gateways", "s3-rados",
                         "ganesha"];

/// s3-rados:  the suite's tests of the routed writers (FSIO design 3.9)
const S3_ROUTED: &str = "test(tagging::) | test(acl::) | test(copy::) | test(object_lock::)";

/// --pool:  the data pool kinds the RADOS steps run on (plan 9h)
#[derive(Clone, Copy, PartialEq)]
enum Pool {
    Replicated,
    Ec,
    FastEc,
}

impl Pool {
    fn name(self) -> &'static str {
        match self {
            Pool::Replicated => "replicated",
            Pool::Ec => "ec",
            Pool::FastEc => "fastec",
        }
    }
    /// what a summary line's step carries:  nothing for replicated, so
    /// earlier runs' lines still compare
    fn tag(self) -> String {
        if self == Pool::Replicated { String::new() } else { format!("@{}", self.name()) }
    }
    /// the run directory's subdirectory for its logs, none for replicated
    fn sub(self) -> &'static str {
        if self == Pool::Replicated { "" } else { self.name() }
    }
    /// {ec_overwrites, ec_optimizations}
    fn ec_flags(self) -> (bool, bool) {
        match self {
            Pool::Replicated => (false, false),
            Pool::Ec => (true, false),
            Pool::FastEc => (true, true),
        }
    }
    fn osds(self) -> u32 {
        if self == Pool::Replicated { 1 } else { 3 }
    }
}

/// the EC kinds' data pool and its profile
const EC_POOL: &str = "fsio-ec-data";
const EC_PROFILE: &str = "fsio-ec";

struct Opts {
    dry_run: bool,
    build: bool,
    build_dir: PathBuf,
    src: PathBuf,
    steps: Vec<&'static str>,
    filter: Option<String>,
    /// s3-rados:  an s3-tests-rs nextest profile, such as `baseline`
    s3_profile: Option<String>,
    timeout: Option<u64>,
    reuse: bool,
    tests: bool,
    progress: bool,
    debug_rgw: Option<u32>,
    clone_latency: bool,
    lock_bench: bool,
    ramdisk: bool,
    vstart_debug: bool,
    pools: Vec<Pool>,
    /// s3-rados:  the suite's directory and its config
    s3tests: Option<(PathBuf, String)>,
    /// ganesha:  the nfs-ganesha build directory, for its gtest
    ganesha_build: Option<PathBuf>,
    /// ganesha:  the pynfs checkout, for its lock tests
    pynfs: Option<PathBuf>,
}

/// --ramdisk:  the RADOS cluster's dev directory
const RAMDISK_DEV: &str = "/dev/shm/fsio-validate-dev";

/// A step's command's limit, in seconds
fn step_timeout(o: &Opts, step: &str) -> u64 {
    /* about two to three times what each has taken (2026-11-23) */
    if o.clone_latency && step == "harness" && o.timeout.is_none() {
        return 1200;
    }
    if o.s3_profile.is_some() && step == "s3-rados" && o.timeout.is_none() {
        return 3600;
    }
    o.timeout.unwrap_or(match step {
        "build" => 1200,
        "model" => 1800,
        "cluster-tier" | "live" => 1200,
        "live-gateways" => 900,
        "bench" => 900,
        "nsfs-librgw" | "write2-rados" => 300,
        /* four watch lapses and two reclaim windows (R6, 2026-12-12) */
        "gateways" => 600,
        "ganesha" => 900,
        "harness" => 480,
        "s3-rados" => 900,
        "rados-stop" | "rados-chown" => 120,
        _ => 180,
    })
}

/// The gtest filter for `--filter`, as an argument to append, or nothing
fn gtest_filter(o: &Opts) -> String {
    o.filter.as_ref().map_or(String::new(), |f| {
        let names: Vec<_> = f.split(':').map(|n| format!("*{n}*")).collect();
        format!(" --gtest_filter='*.INIT:{}:*.SHUTDOWN'", names.join(":"))
    })
}

/// The names in `--filter` that no gtest step ran a test of
fn unmatched(o: &Opts, run_dir: &Path) -> Vec<String> {
    const GTEST: &[&str] = &["cls", "librgw-rados", "harness"];
    let Some(f) = o.filter.as_ref().filter(|_| o.steps.iter().any(|s| GTEST.contains(s))) else {
        return vec![];
    };
    let mut ran = String::new();
    for dir in o.pools.iter().map(|p| run_dir.join(p.sub())) {
        for s in GTEST {
            if let Ok(b) = std::fs::read(dir.join(format!("{s}.log"))) {
                ran.extend(String::from_utf8_lossy(&b).lines()
                           .filter(|l| l.starts_with("[ RUN ")).map(|l| format!("{l}\n")));
            }
        }
    }
    /* a name's own wildcards:  its parts, in order, on one line */
    let matches = |n: &str, l: &str| {
        let mut rest = l;
        n.split('*').all(|p| rest.find(p).map(|i| rest = &rest[i + p.len()..]).is_some())
    };
    f.split(':').filter(|n| !ran.lines().any(|l| matches(n, l))).map(|n| n.to_string()).collect()
}

/// One command of the run:  what it is, how it is run, where its output goes.
struct Cmd {
    step: &'static str,
    what: String,
    argv: Vec<String>,
    cwd: PathBuf,
    sudo: bool,
    /// --pool's kind, after the step in its lines:  `@fastec`
    tag: String,
}

fn main() {
    let o = parse_args();
    let run_dir = o.build_dir.join("fsio-validate").join(timestamp());
    let mut summary: Vec<String> = Vec::new();

    if !o.dry_run {
        if is_root() {
            die("run it as yourself, not root:  sudo is taken where it is needed");
        }
        if o.steps.iter().any(|s| RADOS.contains(s)) {
            if !std::io::stdin().is_terminal() {
                die("needs a terminal:  the sudo ticket is per tty, and the password is asked once, here");
            }
            take_sudo();
        }
        std::fs::create_dir_all(&run_dir).unwrap_or_else(|e| die(&format!("{}:  {e}", run_dir.display())));
        println!("run directory:  {}", run_dir.display());
    }

    if o.build {
        let mut targets = vec!["vstart-base", "erasure_code_plugins", "ceph-conf"];
        for s in &o.steps {
            targets.extend(match *s {
                "cls" => &["cls_rgw", "unittest_cls_rgw_fsio", "unittest_cls_rgw_fsio_attrs",
                           "unittest_fsio_attr_oracle", "unittest_fsio_content_oracle",
                           "unittest_rgw_fsio_notify",
                           "ceph_test_cls_rgw_fsio_head", "ceph_test_neorados_cls_rgw_fsio"][..],
                "librgw-rados" => &["rgw", "ceph_test_librgw_file_fsio_put",
                                    "ceph_test_librgw_file_lock"][..],
                "clone-to" => &["ceph_test_neorados_pool_type", "ceph_test_neorados_write_operations"][..],
                "harness" => &["unittest_rgw_fsio_geometry", "ceph_test_rgw_fsio_rados",
                               "ceph_test_rgw_fsio_lock", "radosgw-admin", "rados",
                               "ceph-diff-sorted"][..],
                "bench" => &["ceph_test_rgw_fsio_rados"][..],
                "cluster-tier" | "model" => &["ceph_test_cls_rgw_fsio_model"][..],
                "live" => &["rgw", "ceph_test_rgw_fsio_live"][..],
                "nsfs-librgw" | "write2-rados" =>
                    &["rgw", "ceph_test_librgw_file_write2", "ceph_test_librgw_file_nfsns"][..],
                "gateways" => &["rgw", "ceph_test_rgw_fsio_gateways"][..],
                "live-gateways" => &["rgw", "ceph_test_rgw_fsio_live_gateways"][..],
                "ganesha" => &["rgw"][..],
                "s3-rados" => &["radosgw"][..],
                _ => &[][..],
            });
        }
        let mut seen = std::collections::HashSet::new();
        targets.retain(|t| seen.insert(*t));
        let mut argv = vec!["ninja".to_string(), format!("-j{}", nproc())];
        argv.extend(targets.iter().map(|t| t.to_string()));
        let c = Cmd { step: "build", what: "build what the steps run".into(), argv, cwd: o.build_dir.clone(), sudo: false,
                      tag: String::new() };
        if !exec(&o, &c, &run_dir, &mut summary, |_| None) {
            finish(&o, &run_dir, &summary, true);
        }
    }
    if !o.dry_run {
        check_version(&o);
    }

    let mut failed = false;
    let rados: Vec<_> = o.steps.iter().filter(|s| RADOS.contains(s)).copied().collect();
    if !rados.is_empty() {
        for &pool in &o.pools {
            let dir = run_dir.join(pool.sub());
            if !o.dry_run {
                std::fs::create_dir_all(&dir).unwrap_or_else(|e| die(&format!("{}:  {e}", dir.display())));
            }
            failed |= rados_phase(&o, pool, &rados, &run_dir, &mut summary);
        }
    }
    if o.steps.contains(&"nsfs-librgw") {
        failed |= nsfs_phase(&o, &run_dir, &mut summary);
    }
    if o.steps.contains(&"model") {
        let c = Cmd {
            step: "model",
            what: "the model's in-memory tiers".into(),
            argv: vec![o.src.join("src/test/cls_rgw/fsio_model_runs.rs").display().to_string(),
                       "--bin".into(), o.build_dir.join("bin/ceph_test_cls_rgw_fsio_model").display().to_string(),
                       "--out".into(), run_dir.join("model").display().to_string(),
                       "--jobs".into(), "8".into(), "quick".into(), "vectors".into(), "skips".into()],
            cwd: o.src.clone(),
            sudo: false,
            tag: String::new(),
        };
        failed |= !exec(&o, &c, &run_dir, &mut summary, expected_count);
    }
    if !o.dry_run {
        for n in unmatched(&o, &run_dir) {
            summary.push(format!("--filter       FAILED  no test matches {n}"));
            failed = true;
        }
    }
    finish(&o, &run_dir, &summary, failed);
}

/// A fresh RADOS vstart with fsio enabled, the RADOS steps, the cluster
/// stopped and the run's files handed back.  True if any step failed.
fn rados_phase(o: &Opts, pool: Pool, steps: &[&'static str], root: &Path, summary: &mut Vec<String>) -> bool {
    let b = &o.build_dir;
    let run_dir = &root.join(pool.sub());
    let conf = b.join("ceph.conf").display().to_string();
    let gf = gtest_filter(o);
    let dbg = debug_env(o);
    let sh = |step: &'static str, what: &str, line: String| Cmd {
        step, what: what.into(), argv: vec!["sh".into(), "-c".into(), line], cwd: b.clone(), sudo: true,
        tag: pool.tag(),
    };
    /* --reuse:  a cluster that answers is kept */
    let running = o.reuse && !o.dry_run && Command::new("sudo")
        .args(["-n", "timeout", "20", "bin/ceph", "-c", "ceph.conf", "health"])
        .current_dir(b).stdout(Stdio::null()).stderr(Stdio::null())
        .status().map(|s| s.success()).unwrap_or(false);
    if running {
        println!("== [rados] the running cluster kept (--reuse)");
    }
    let mut setup = vec![
        sh("rados-stop", "stop whatever is running", "../src/stop.sh".into()),
        sh("rados-vstart", "a fresh RADOS vstart",
           format!("{}env MON=1 OSD={} RGW=1 MGR=1 MDS=0{} ../src/vstart.sh -n{} -o 'bluestore_block_size = {}'",
                   if o.ramdisk { format!("mkdir -p {RAMDISK_DEV} && ") } else { String::new() },
                   pool.osds(),
                   if o.ramdisk { format!(" CEPH_DEV_DIR={RAMDISK_DEV}") } else { String::new() },
                   if o.vstart_debug { " -d" } else { "" },
                   if o.ramdisk { "32G" } else { "2T" })),
        sh("rados-fsio", "enable the fsio zonegroup feature",
           "bin/radosgw-admin -c ceph.conf zonegroup modify --rgw-zonegroup=default --enable-feature=fsio \
            && bin/radosgw-admin -c ceph.conf zonegroup modify --rgw-zonegroup=default --enable-feature=gc-manifest".into()),
    ];
    if pool != Pool::Replicated {
        let (overwrites, optimizations) = pool.ec_flags();
        let ceph = "bin/ceph -c ceph.conf";
        let mut make = format!(
            "{ceph} osd erasure-code-profile set {EC_PROFILE} k=2 m=1 crush-failure-domain=osd \
             && {ceph} osd pool create {EC_POOL} 8 8 erasure {EC_PROFILE}");
        if overwrites {
            make += &format!(" && {ceph} osd pool set {EC_POOL} allow_ec_overwrites true");
        }
        if optimizations {
            make += &format!(" && {ceph} osd pool set {EC_POOL} allow_ec_optimizations true");
        }
        make += &format!(" && {ceph} osd pool application enable {EC_POOL} rgw");
        setup.push(sh("rados-ec", &format!("the {} data pool", pool.name()), make));
        setup.push(sh("rados-ec", "the pool's flags, from the mon", format!(
            "{ceph} osd pool get {EC_POOL} allow_ec_overwrites | grep -qx 'allow_ec_overwrites: {overwrites}' \
             && {ceph} osd pool get {EC_POOL} allow_ec_optimizations | grep -qx 'allow_ec_optimizations: {optimizations}'")));
        setup.push(sh("rados-ec", "the default placement's data pool", format!(
            "bin/radosgw-admin -c ceph.conf zone placement modify --rgw-zone=default \
             --placement-id=default-placement --storage-class=STANDARD --data-pool={EC_POOL}")));
    }
    let mut failed = false;
    for c in &setup {
        if running && c.step != "rados-fsio" && c.step != "rados-ec" {
            continue;
        }
        let vstart = c.step == "rados-vstart";
        let ok = exec(o, c, run_dir, summary, |log| {
            (vstart && log.contains("expected plugin")).then(|| "a plugin version mismatch".to_string())
        });
        if !ok {
            failed = true;
            break;
        }
    }
    if !failed {
        /* the data pool's objects before the steps:  each step's check
         * counts the names it added */
        if steps.iter().any(|s| pool_names(pool, s).is_some()) {
            let c = sh("rados-ec", "the data pool's objects before the steps", format!(
                "bin/rados -c ceph.conf -p {EC_POOL} ls | sort > {d}/objects.prev && wc -l < {d}/objects.prev",
                d = run_dir.display()));
            failed |= !exec(o, &c, run_dir, summary, |t| last_number(t).map(|n| format!("{n} objects")));
        }
    }
    if !failed {
        for s in steps {
            /* an EC kind's pool for the tests that otherwise make their own */
            let on_pool = if pool == Pool::Replicated { String::new() } else { format!(" FSIO_TEST_POOL={EC_POOL}") };
            let cmds: Vec<Cmd> = match *s {
                /* the unit tests and the nm check take no pool:
                 * the replicated pass covers them */
                "cls" if pool != Pool::Replicated => vec![
                    sh("cls", "the CLS head test", format!("env CEPH_CONF={conf}{on_pool} bin/ceph_test_cls_rgw_fsio_head{gf}")),
                    sh("cls", "the neorados CLS test", format!("env CEPH_CONF={conf}{on_pool} bin/ceph_test_neorados_cls_rgw_fsio{gf}")),
                ],
                "cls" => vec![
                    sh("cls", "libcls_rgw calls no RGW symbol",
                       "! nm -D --undefined-only lib/libcls_rgw.so | c++filt | grep ' rgw_'".into()),
                    sh("cls", "the core's unit tests", format!("bin/unittest_cls_rgw_fsio{gf}")),
                    sh("cls", "the attribute core against its oracle", format!("bin/unittest_cls_rgw_fsio_attrs{gf}")),
                    sh("cls", "the attribute oracle's unit tests", format!("bin/unittest_fsio_attr_oracle{gf}")),
                    sh("cls", "the content oracle's unit tests", format!("bin/unittest_fsio_content_oracle{gf}")),
                    sh("cls", "the notifier's unit tests", format!("bin/unittest_rgw_fsio_notify{gf}")),
                    sh("cls", "the CLS head test", format!("env CEPH_CONF={conf} bin/ceph_test_cls_rgw_fsio_head{gf}")),
                    sh("cls", "the neorados CLS test", format!("env CEPH_CONF={conf} bin/ceph_test_neorados_cls_rgw_fsio{gf}")),
                    /* §4.2:  link_olh's expectation of the current version, in
                     * cls_rgw's own suite;  its replicated variant, since the
                     * fast-EC one's pool needs more OSDs than this vstart has
                     * and never goes active (the check is the pool's alike) */
                    sh("cls", "cls_rgw's link_olh expectation", format!(
                        "env CEPH_CONF={conf} bin/ceph_test_cls_rgw --gtest_filter='*link_olh_expect_current/Replicated'")),
                ],
                "librgw-rados" if o.lock_bench => vec![sh("librgw-rados", "the lock benchmarks through librgw", format!(
                    "env CEPH_CONF={conf} FSIO_LOCK_BENCH=1 AWS_ACCESS_KEY_ID={AWS_KEY} AWS_SECRET_ACCESS_KEY='{AWS_SECRET}' \
                     bin/ceph_test_librgw_file_lock --gtest_filter='*.INIT:*Bench*:*.SHUTDOWN'"))],
                "librgw-rados" => vec![
                    sh("librgw-rados", "the librgw test", format!(
                        "env CEPH_CONF={conf} AWS_ACCESS_KEY_ID={AWS_KEY} AWS_SECRET_ACCESS_KEY='{AWS_SECRET}' \
                         bin/ceph_test_librgw_file_fsio_put --debug-rgw={} --log-to-stderr=true{}{gf}",
                        o.debug_rgw.unwrap_or(10),
                        if pool == Pool::Replicated { String::new() } else { format!(" --data-pool {EC_POOL}") })),
                    sh("librgw-rados", "the locking events on a mount", format!(
                        "env CEPH_CONF={conf} AWS_ACCESS_KEY_ID={AWS_KEY} AWS_SECRET_ACCESS_KEY='{AWS_SECRET}' \
                         bin/ceph_test_librgw_file_lock --debug-rgw={} --log-to-stderr=true",
                        o.debug_rgw.unwrap_or(10))),
                ],
                /* each kind's own parameters of the tests, which make
                 * their own pools */
                "clone-to" => {
                    let (types, clones) = match pool {
                        Pool::Replicated => ("NeoRadosPoolType.*", "NeoRadosWriteOps.CloneTo*:NeoRadosCloneTo.*/Replicated"),
                        Pool::Ec => ("NeoRadosPoolTypeEC.*", "NeoRadosCloneTo.*/ECLegacy*"),
                        Pool::FastEc => ("NeoRadosPoolTypeFastEC.*", "NeoRadosCloneTo.*/ECOptimized"),
                    };
                    vec![
                        sh("clone-to", "the pool-type tests", format!(
                            "env CEPH_CONF={conf} bin/ceph_test_neorados_pool_type --gtest_filter='{types}'")),
                        sh("clone-to", "the CLONE_TO tests", format!(
                            "env CEPH_CONF={conf} bin/ceph_test_neorados_write_operations --gtest_filter='{clones}'")),
                    ]
                }
                /* the librgw suites against the RADOS gateway, as against
                 * nsfs's:  the suite's backend-neutral tests answer through
                 * the fsio-inspect driver hint, its nsfs-only ones skip.
                 * No --filter:  their main() cannot take a gtest flag */
                "write2-rados" => {
                    let keys = format!("env CEPH_CONF={conf} AWS_ACCESS_KEY_ID={AWS_KEY} \
                                        AWS_SECRET_ACCESS_KEY='{AWS_SECRET}'{dbg}");
                    vec![
                        sh("write2-rados", "write2", format!(
                            "{keys} bin/ceph_test_librgw_file_write2 --create --userid testid \"-c {conf}\"")),
                        sh("write2-rados", "nfsns, every group", format!(
                            "{keys} bin/ceph_test_librgw_file_nfsns --create --userid testid \
                             --hier1 --dirs1 --marker1 --setattr --rename --readf --writef \"-c {conf}\"")),
                    ]
                }
                /* FSIO design 4.4:  invalidations between two gateways, the
                 * second a child process of the test */
                "gateways" => {
                    let keys = format!("env CEPH_CONF={conf} AWS_ACCESS_KEY_ID={AWS_KEY} \
                                        AWS_SECRET_ACCESS_KEY='{AWS_SECRET}'{dbg}");
                    vec![
                        sh("gateways", "invalidations between two gateways", format!(
                            "{keys} bin/ceph_test_rgw_fsio_gateways")),
                        sh("gateways", "the same, reliable mounts", format!(
                            "{keys} FSIO_GATEWAYS_DELIVERY=reliable                              bin/ceph_test_rgw_fsio_gateways")),
                    ]
                }
                /* the live checker's stage 2:  two gateway processes, the
                 * second its child */
                "live-gateways" => {
                    let keys = format!("env CEPH_CONF={conf} AWS_ACCESS_KEY_ID={AWS_KEY} \
                                        AWS_SECRET_ACCESS_KEY='{AWS_SECRET}'{dbg}");
                    vec![
                        sh("live-gateways", "two gateways' walks, reliable", format!(
                            "{keys} FSIO_LIVE2_MODE=reliable FSIO_LIVE2_LOG={}/live-gateways-reliable \
                             bin/ceph_test_rgw_fsio_live_gateways", run_dir.display())),
                        sh("live-gateways", "the same, relaxed and coalescing", format!(
                            "{keys} FSIO_LIVE2_MODE=relaxed FSIO_LIVE2_LOG={}/live-gateways-relaxed \
                             bin/ceph_test_rgw_fsio_live_gateways", run_dir.display())),
                    ]
                }
                /* two ganesha gateways and the kernel client:  each pass
                 * starts and stops its own ganesha */
                "ganesha" => {
                    let pass = |mode: &str, what: &str| sh("ganesha", what, format!(
                        "../src/script/rgw/ganesha-gateways.sh {mode} {}/ganesha-{mode}",
                        run_dir.display()));
                    vec![
                        pass("reliable", "two ganesha gateways, reliable"),
                        pass("relaxed", "the same, relaxed"),
                        pass("conflict", "a relaxed export beside a reliable one"),
                        /* FSIO_LOCKING_DESIGN.md §6, §6.3:  delegations
                         * recalled across gateways, and passed by S3 PUTs */
                        pass("deleg", "NFSv4 delegations, recalled by the other gateway, passed by S3"),
                        sh("ganesha", "FSAL_RGW's xattr permission checks", format!(
                            "GANESHA_BUILD={} ../src/script/rgw/ganesha-gateways.sh xattr-access \
                             {}/ganesha-xattr-access",
                            o.ganesha_build.as_ref().expect("checked by parse_args").display(),
                            run_dir.display())),
                        /* stage 4:  MDCACHE's access restriction, the overwrite
                         * access check's hook, in process */
                        sh("ganesha", "MDCACHE's access restriction", format!(
                            "GANESHA_BUILD={} ../src/script/rgw/ganesha-gateways.sh access-restriction \
                             {}/ganesha-access-restriction",
                            o.ganesha_build.as_ref().expect("checked by parse_args").display(),
                            run_dir.display())),
                        /* a lock in ganesha's own list, stale against
                         * librgw's record, in process */
                        sh("ganesha", "a lock in ganesha's list asked of librgw", format!(
                            "GANESHA_BUILD={} ../src/script/rgw/ganesha-gateways.sh lock-ask \
                             {}/ganesha-lock-ask",
                            o.ganesha_build.as_ref().expect("checked by parse_args").display(),
                            run_dir.display())),
                        /* FSIO_LOCKING_DESIGN.md §7.2, §8:  byte-range locks */
                        sh("ganesha", "byte-range locks, pynfs's lock tests", format!(
                            "PYNFS={} ../src/script/rgw/ganesha-gateways.sh locks {}/ganesha-locks",
                            o.pynfs.as_ref().expect("checked by parse_args").display(),
                            run_dir.display())),
                        /* §4 (L5):  both gateways' clients lock one file;  a
                         * release on one wakes a waiter on the other */
                        pass("locks-gateways", "byte-range locks from both gateways"),
                        /* §9 (R3):  a lock reclaimed across a gateway's
                         * restart, one not reclaimed dropped at grace's end */
                        sh("ganesha", "locks across a gateway's restart, with grace", format!(
                            "PYNFS={} ../src/script/rgw/ganesha-gateways.sh restart {}/ganesha-restart",
                            o.pynfs.as_ref().expect("checked by parse_args").display(),
                            run_dir.display())),
                        /* §9 (R6):  a dead gateway's client reclaims at
                         * another, by the dead one's filehandle */
                        sh("ganesha", "locks reclaimed at another gateway, after one dies", format!(
                            "PYNFS={} ../src/script/rgw/ganesha-gateways.sh failover {}/ganesha-failover",
                            o.pynfs.as_ref().expect("checked by parse_args").display(),
                            run_dir.display())),
                    ]
                }
                /* FSIO design 3.9:  S3's attribute writers through radosgw.
                 * vstart's gateway started before the fsio feature was
                 * enabled, so it is restarted, its log the run's;  with
                 * the suite's small parts allowed, as rgw-vstart.sh
                 * starts its gateways */
                "s3-rados" => {
                    let (suite, s3conf) = o.s3tests.clone().expect("checked by parse_args");
                    let rgwlog = run_dir.join("s3-rados-radosgw.log").display().to_string();
                    let mut v = vec![
                        sh("s3-rados", "vstart's radosgw restarted, the fsio feature read", format!(
                            "pid=$(cat out/radosgw.8000.pid 2>/dev/null) && [ -n \"$pid\" ] && kill $pid; \
                             for i in $(seq 30); do kill -0 $pid 2>/dev/null || break; sleep 1; done; \
                             bin/radosgw -c ceph.conf --log-file={rgwlog} --debug-rgw=10 --debug-ms=0 --rgw_multipart_min_part_size=32 --rgw_driver_debug_apis=true \
                             --admin-socket=out/radosgw.8000.asok --pid-file=out/radosgw.8000.pid \
                             -n client.rgw.8000 '--rgw_frontends=beast port=8000' \
                             && for i in $(seq 60); do curl -s -o /dev/null http://localhost:8000 && exit 0; sleep 1; done; \
                             echo 'radosgw did not answer on port 8000'; exit 1")),
                        /* --filter:  the suite's tests whose names match,
                         * with rgw_admin, in place of the subset and the
                         * races */
                        match (&o.s3_profile, &o.filter) {
                            /* --s3-profile:  one of the suite's profiles,
                             * as its own validate.rs runs one, with the
                             * features of RGW over RADOS */
                            (Some(p), _) => Cmd { step: "s3-rados", what: format!("s3-tests-rs:  profile {p}"),
                                tag: pool.tag(), cwd: suite.clone(), sudo: false,
                                argv: vec!["sh".into(), "-c".into(), format!(
                                    "set -o pipefail;  S3TEST_CONF={s3conf} cargo nextest run -P {p} --no-fail-fast \
                                     --features fails_on_rados,rgw_admin 2>&1 | tee /tmp/s3test-parallel.log")] },
                            (None, Some(f)) => Cmd { step: "s3-rados", what: format!("s3-tests-rs:  {f}"),
                                tag: pool.tag(), cwd: suite.clone(), sudo: false,
                                argv: vec!["sh".into(), "-c".into(), format!(
                                    "set -o pipefail;  S3TEST_CONF={s3conf} cargo nextest run --no-fail-fast \
                                     --features rgw_admin -E 'test(/{f}/)' 2>&1 | tee /tmp/s3test-parallel.log")] },
                            (None, None) => Cmd { step: "s3-rados", what: "s3-tests-rs:  tagging, acl, copy, object_lock".into(),
                                tag: pool.tag(), cwd: suite.clone(), sudo: false,
                                argv: vec!["sh".into(), "-c".into(), format!(
                                    "set -o pipefail;  S3TEST_CONF={s3conf} cargo nextest run --no-fail-fast \
                                     -E '{S3_ROUTED}' 2>&1 | tee /tmp/s3test-parallel.log")] },
                        },
                        /* FSIO design 3.9:  each routed writer's guard set,
                         * raced through the fsio-s3-race driver hint */
                        Cmd { step: "s3-rados", what: "s3-tests-rs:  the guard sets raced".into(),
                              tag: pool.tag(), cwd: o.s3tests.as_ref().unwrap().0.clone(), sudo: false,
                              argv: vec!["sh".into(), "-c".into(), format!(
                                  "set -o pipefail;  S3TEST_CONF={s3conf} cargo nextest run --no-fail-fast \\
                                   --features rgw_admin -E 'test(fsio_guard_race::)' 2>&1 \\
                                   | tee -a /tmp/s3test-parallel.log")] },
                        sh("s3-rados", "the routed calls, each on its request's coroutine", format!(
                            "n=$(grep -ac \"fsio_s3_setattrs on .*, on the request's coroutine\" {rgwlog}); \
                             b=$(grep -ac 'fsio_s3_setattrs on .*, blocking' {rgwlog}); \
                             echo \"$n on the request's coroutine, $b blocking\"; \
                             [ \"$n\" -gt 0 ] && [ \"$b\" -eq 0 ]")),
                    ];
                    if o.filter.is_some() || o.s3_profile.is_some() {
                        v.retain(|c| c.what != "s3-tests-rs:  the guard sets raced");
                    }
                    v
                }
                "bench" => {
                    let extra = std::cell::RefCell::new(Vec::new());
                    let c = sh("bench", "the I/O benchmark", format!(
                        "env CEPH_CONF={conf} bin/ceph_test_rgw_fsio_rados \
                         --gtest_also_run_disabled_tests --gtest_filter='*IoBench*:*SessionBench*:*AttrWriteBench*:*S3OpCostBench*:*ClientLatency*'"));
                    failed |= !exec(o, &c, run_dir, summary, |text| {
                        let (note, lines) = bench_report(text, root, pool);
                        *extra.borrow_mut() = lines;
                        Some(note)
                    });
                    summary.extend(extra.into_inner());
                    continue;
                }
                "harness" if o.lock_bench => vec![sh("harness", "the lock protocol's benchmarks", format!(
                    "env CEPH_CONF={conf} FSIO_LOCK_BENCH=1 bin/ceph_test_rgw_fsio_lock \
                     --gtest_filter='*Bench*'"))],
                "harness" if o.clone_latency => vec![sh("harness", "the clone latency", format!(
                    "env CEPH_CONF={conf} bin/ceph_test_rgw_fsio_rados \
                     --gtest_also_run_disabled_tests --gtest_filter='*CloneLatency*'"))],
                "harness" => vec![
                    sh("harness", "the chunk geometry", "bin/unittest_rgw_fsio_geometry".to_string()),
                    sh("harness", "the driver's harness", format!("env CEPH_CONF={conf}{dbg} bin/ceph_test_rgw_fsio_rados{gf}")),
                    sh("harness", "the locking inbox and coordinator", format!("env CEPH_CONF={conf} bin/ceph_test_rgw_fsio_lock")),
                ],
                "cluster-tier" => {
                    let runner = match model_runner(o) {
                        Some(r) => r,
                        None => {
                            summary.push(line("cluster-tier", "the runner's build", false, "cargo reported no executable"));
                            failed = true;
                            continue;
                        }
                    };
                    vec![
                        Cmd { step: "cluster-tier", what: "the model's cluster tier".into(), tag: pool.tag(),
                              argv: vec!["env".into(), format!("CEPH_CONF={conf}")]
                                  .into_iter()
                                  .chain((pool != Pool::Replicated).then(|| format!("FSIO_MODEL_POOL={EC_POOL}")))
                                  .chain([runner,
                                         "--bin".into(), b.join("bin/ceph_test_cls_rgw_fsio_model").display().to_string(),
                                         "--out".into(), run_dir.join("cluster-tier").display().to_string(),
                                         "--jobs".into(), "8".into(), "cluster".into()])
                                  .collect(),
                              cwd: o.src.clone(), sudo: true },
                    ]
                }
                /* the runner's live tier:  its buckets are on the kind's
                 * pool, the default placement's */
                "live" => {
                    let runner = match model_runner(o) {
                        Some(r) => r,
                        None => {
                            summary.push(line("live", "the runner's build", false, "cargo reported no executable"));
                            failed = true;
                            continue;
                        }
                    };
                    vec![Cmd { step: "live", what: "the live open2 checker".into(), tag: pool.tag(),
                               argv: vec!["env".into(), format!("CEPH_CONF={conf}"),
                                          format!("AWS_ACCESS_KEY_ID={AWS_KEY}"),
                                          format!("AWS_SECRET_ACCESS_KEY={AWS_SECRET}")]
                                   .into_iter()
                                   /* --debug-rgw:  the checker's librgw, through the runner */
                                   .chain(o.debug_rgw.map(|l| format!(
                                       "CEPH_ARGS=--debug-rgw={l} --debug-ms=0 --log-to-stderr=true")))
                                   .chain([runner,
                                          "--live-bin".into(), b.join("bin/ceph_test_rgw_fsio_live").display().to_string(),
                                          "--out".into(), run_dir.join("live").display().to_string(),
                                          "--jobs".into(), "4".into()])
                                   .chain(o.filter.iter().flat_map(|f| ["--only".into(), f.clone()]))
                                   .chain(["live".into()])
                                   .collect(),
                               cwd: o.src.clone(), sudo: true }]
                }
                _ => vec![],
            };
            for c in &cmds {
                failed |= !exec(o, c, run_dir, summary, |t| {
                    expected_count(t).or_else(|| nextest_summary(t)).or_else(|| routed_count(t))
                });
            }
            /* the step tested what it says:  it left objects of its own
             * in the data pool, names not there before it ran */
            if let Some(names) = pool_names(pool, s) {
                let c = sh("rados-ec", &format!("{s}'s objects in the data pool"), format!(
                    "bin/rados -c ceph.conf -p {EC_POOL} ls | sort > {d}/objects.{s} \
                     && comm -13 {d}/objects.prev {d}/objects.{s} > {d}/objects.{s}.new \
                     && cp {d}/objects.{s} {d}/objects.prev \
                     && n=$(grep -cE '{names}' {d}/objects.{s}.new || true) && echo \"$n\" && [ \"$n\" -gt 0 ]",
                    d = run_dir.display()));
                failed |= !exec(o, &c, run_dir, summary, new_objects);
            }
        }
    }
    if o.reuse {
        println!("== [rados] the cluster left running (--reuse)");
        return failed;
    }
    let (user, group) = (id("-un"), id("-gn"));
    let teardown = [
        sh("rados-stop", "stop the cluster",
           if o.ramdisk { format!("../src/stop.sh && rm -rf {RAMDISK_DEV}") } else { "../src/stop.sh".into() }),
        sh("rados-chown", "the run's files back to you", format!(
            "chown -R {user}:{group} asok dev out ceph.conf keyring rgwlib_readf.out {} 2>/dev/null; true",
            root.display())),
    ];
    for c in &teardown {
        failed |= !exec(o, c, run_dir, summary, |_| None);
    }
    failed
}

/// --debug-rgw:  RGW's output, for a program that takes it at its startup;
/// an `env` assignment, empty without the option
fn debug_env(o: &Opts) -> String {
    o.debug_rgw.map_or(String::new(), |l| {
        format!(" CEPH_ARGS='--debug-rgw={l} --log-to-stderr=true --err-to-stderr=true'")
    })
}

/// An nsfs gateway from this tree's rgw-vstart.sh, the librgw suites, the
/// gateway stopped.  True if any step failed.
fn nsfs_phase(o: &Opts, run_dir: &Path, summary: &mut Vec<String>) -> bool {
    let b = &o.build_dir;
    let conf = format!("-c {}", b.join("ceph.conf").display());
    let sh = |what: &str, line: String| Cmd {
        step: "nsfs-librgw", what: what.into(), argv: vec!["sh".into(), "-c".into(), line], cwd: b.clone(), sudo: false,
        tag: String::new(),
    };
    let keys = format!("env AWS_ACCESS_KEY_ID={AWS_KEY} AWS_SECRET_ACCESS_KEY='{AWS_SECRET}'{}",
                       debug_env(o));
    let cmds = [
        /* rgw-vstart.sh returns before the gateway's startup ends, and its
         * startup holds the user database's write lock:  a librgw INIT
         * then fails "database is locked".  It answers HTTP once done */
        sh("an nsfs gateway", "../src/script/rgw/rgw-vstart.sh --store nsfs --clean \
            && for i in $(seq 60); do curl -s -o /dev/null http://localhost:8000 && exit 0; \
            sleep 1; done; echo the gateway did not answer; exit 1".into()),
        sh("write2", format!("{keys} bin/ceph_test_librgw_file_write2 --create --userid testid \"{conf}\"")),
        sh("nfsns, every group but marker1", format!(
            "{keys} bin/ceph_test_librgw_file_nfsns --create --userid testid \
             --hier1 --dirs1 --setattr --rename --readf --writef \"{conf}\"")),
    ];
    let mut failed = false;
    for (i, c) in cmds.iter().enumerate() {
        let ok = exec(o, c, run_dir, summary, expected_count);
        failed |= !ok;
        if !ok && i == 0 {
            break;
        }
    }
    /* as rgw-vstart.sh says to:  stop.sh's "all" asks sudo about cephadm
     * first, which waits on a password when no RADOS phase cached one */
    failed |= !exec(o, &sh("stop the gateway",
                           "pid=$(cat out/radosgw.8000.pid) && kill $pid \
                            && while kill -0 $pid 2>/dev/null; do sleep 1; done".into()),
                    run_dir, summary, |_| None);
    failed
}

/// Runs one command, its output to `<run_dir>/<step>.log`, and records a
/// summary line.  `count` reads a result count from the output, or names
/// a failure the exit status does not show.  True if it succeeded.
fn exec(o: &Opts, c: &Cmd, run_dir: &Path, summary: &mut Vec<String>,
        count: impl Fn(&str) -> Option<String>) -> bool {
    let mut argv: Vec<String> = Vec::new();
    if c.sudo {
        argv.extend(["sudo".into(), "-n".into()]);
    }
    let limit = step_timeout(o, c.step);
    let label = format!("{}{}", c.step, c.tag);
    argv.extend(["timeout".into(), "-k".into(), "10".into(), limit.to_string()]);
    argv.extend(c.argv.iter().cloned());
    if o.dry_run {
        println!("[{label}] {}\n  (cd {} && {})", c.what, c.cwd.display(), shell_words(&argv));
        return true;
    }
    println!("== [{label}] {}", c.what);
    let log = run_dir.join(format!("{}.log", c.step));
    let mut f = std::fs::OpenOptions::new().create(true).append(true).open(&log)
        .unwrap_or_else(|e| die(&format!("{}:  {e}", log.display())));
    use std::io::Write;
    let _ = writeln!(f, "== {}\n$ (cd {} && {})", c.what, c.cwd.display(), shell_words(&argv));
    /* the model's runner prints a line as each run ends:  shown as it
     * comes, the step's line still after them all;  with --progress, a
     * gtest test's result line as it ends */
    let runner = c.argv.iter().any(|a| a.contains("fsio_model_runs"));
    let out = if runner {
        output_streamed(&argv, &c.cwd, |l| Some(format!("    {l}")))
    } else if o.progress {
        output_streamed(&argv, &c.cwd, |l| {
            let t = l.trim_end();
            if let Some(n) = t.strip_prefix("[       OK ]") {
                Some(format!("    ok     {}", n.trim()))
            } else if t.starts_with("[  FAILED  ]") && t.ends_with(")") {
                Some(format!("    FAILED {}", t.trim_start_matches("[  FAILED  ]").trim()))
            } else {
                None
            }
        })
    } else {
        Command::new(&argv[0]).args(&argv[1..]).current_dir(&c.cwd)
            .stdin(Stdio::null()).output()
    };
    let mut timed_out = false;
    let (ok, text) = match out {
        Ok(out) => {
            let text = format!("{}{}", String::from_utf8_lossy(&out.stdout), String::from_utf8_lossy(&out.stderr));
            /* timeout's own:  124 when it sent TERM, 137 when KILL */
            timed_out = matches!(out.status.code(), Some(124) | Some(137));
            (out.status.success(), text)
        }
        Err(e) => (false, format!("could not run:  {e}\n")),
    };
    let _ = f.write_all(text.as_bytes());
    let note = if timed_out {
        format!("timed out after {limit} s")
    } else {
        count(&text).unwrap_or_default()
    };
    let failed_note = !ok || timed_out || note.starts_with("a plugin");
    let l = line(&label, &c.what, !failed_note, &note);
    println!("{l}");
    summary.push(l);
    if failed_note || o.tests {
        for d in gtest_tests(&text, o.tests) {
            println!("{d}");
            summary.push(d);
        }
    }
    !failed_note
}

/// A command's output as `Command::output()` returns it, each stdout line
/// `show` returns a line for also printed as it comes
fn output_streamed(argv: &[String], cwd: &Path, show: impl Fn(&str) -> Option<String>)
                   -> std::io::Result<std::process::Output> {
    use std::io::{BufRead, Read};
    let mut child = Command::new(&argv[0]).args(&argv[1..]).current_dir(cwd)
        .stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped()).spawn()?;
    let mut err = child.stderr.take().unwrap();
    let errs = std::thread::spawn(move || {
        let mut v = Vec::new();
        let _ = err.read_to_end(&mut v);
        v
    });
    let mut stdout = Vec::new();
    for l in std::io::BufReader::new(child.stdout.take().unwrap()).split(b'\n') {
        let Ok(l) = l else { break };
        if let Some(p) = show(&String::from_utf8_lossy(&l)) {
            println!("{p}");
        }
        stdout.extend_from_slice(&l);
        stdout.push(b'\n');
    }
    let status = child.wait()?;
    Ok(std::process::Output { status, stdout, stderr: errs.join().unwrap_or_default() })
}

/// "[  PASSED  ] 18 tests." and "[  FAILED  ] 2 tests", or a tier's
/// "N of M as expected"
/// One benchmark case:  the test's `[ bench ]` line
struct BenchCase {
    op: String,
    bytes: u64,
    mode: String,
    mibs: f64,
    usec: f64,
    /// s3-op:  the fastest and slowest of its blocks
    spread: Option<(f64, f64)>,
}

fn bench_cases(text: &str) -> Vec<BenchCase> {
    text.lines().filter_map(|l| {
        let f: Vec<&str> = l.trim().strip_prefix("[ bench ]")?.trim().split('\t').collect();
        if f.len() != 5 && f.len() != 7 {
            return None;
        }
        Some(BenchCase {
            op: f[0].into(), bytes: f[1].parse().ok()?, mode: f[2].into(),
            mibs: f[3].parse().ok()?, usec: f[4].parse().ok()?,
            spread: if f.len() == 7 { Some((f[5].parse().ok()?, f[6].parse().ok()?)) } else { None },
        })
    }).collect()
}

fn size_name(b: u64) -> String {
    if b >= 1 << 20 { format!("{} MiB", b >> 20) } else { format!("{} KiB", b >> 10) }
}

/// The benchmark's cases saved as bench.tsv in the run directory, against
/// the newest earlier run that has one:  the step's note, and one summary
/// line per operation and size
fn bench_report(text: &str, root: &Path, pool: Pool) -> (String, Vec<String>) {
    let run_dir = &root.join(pool.sub());
    let label = format!("bench{}", pool.tag());
    let cases = bench_cases(text);
    if cases.is_empty() {
        return ("no cases".into(), vec![]);
    }
    let mut tsv = String::from("op\tbytes\tmode\tMiB/s\tusec/call\n");
    for c in &cases {
        tsv += &format!("{}\t{}\t{}\t{:.1}\t{:.1}", c.op, c.bytes, c.mode, c.mibs, c.usec);
        if let Some((lo, hi)) = c.spread {
            tsv += &format!("\t{lo:.1}\t{hi:.1}");
        }
        tsv += "\n";
    }
    let _ = std::fs::write(run_dir.join("bench.tsv"), &tsv);
    /* the newest earlier run directory with a bench.tsv of this kind:
     * the names sort by time */
    let earlier = root.parent().and_then(|p| std::fs::read_dir(p).ok()).and_then(|rd| {
        let mut dirs: Vec<PathBuf> = rd.filter_map(|e| e.ok().map(|e| e.path()))
            .filter(|d| d != root && d.join(pool.sub()).join("bench.tsv").exists()).collect();
        dirs.sort();
        dirs.pop()
    });
    let before: Vec<BenchCase> = earlier.as_ref()
        .and_then(|d| std::fs::read_to_string(d.join(pool.sub()).join("bench.tsv")).ok())
        .map(|t| bench_cases(&t.lines().skip(1).map(|l| format!("[ bench ] {l}"))
                             .collect::<Vec<_>>().join("\n")))
        .unwrap_or_default();
    let find = |cs: &[BenchCase], op: &str, bytes: u64, mode: &str| {
        cs.iter().find(|c| c.op == op && c.bytes == bytes && c.mode == mode).map(|c| c.mibs)
    };
    let mut keys: Vec<(String, u64)> = cases.iter()
        .filter(|c| c.op != "session" && c.op != "s3-attrs" && c.op != "s3-op")
        .map(|c| (c.op.clone(), c.bytes)).collect();
    keys.dedup();
    let mut lines = vec![];
    for (op, bytes) in keys {
        let best = cases.iter().filter(|c| c.op == op && c.bytes == bytes && c.mode != "rgw")
            .max_by(|a, b| a.mibs.total_cmp(&b.mibs));
        let Some(best) = best else { continue };
        let mut l = format!("{:<6} {:>7}:  {} {:.0} MiB/s", op, size_name(bytes), best.mode, best.mibs);
        if let Some(base) = find(&cases, &op, bytes, "w1t1") {
            l += &format!(";  {:.1}x w1t1", best.mibs / base);
        }
        if let Some(rgw) = find(&cases, &op, bytes, "rgw") {
            l += &format!(", {:.1}x RGW", best.mibs / rgw);
        }
        if let Some(was) = find(&before, &op, bytes, &best.mode) {
            let d = earlier.as_ref().and_then(|d| d.file_name()).map(|n| n.to_string_lossy().to_string())
                .unwrap_or_default();
            l += &format!(";  {:+.0}% on {d}", (best.mibs / was - 1.0) * 100.0);
        }
        lines.push(format!("{:<14} {l}", label));
    }
    /* FSIO design 3.9:  an S3 attribute write by path, one line, each
     * mode's microseconds per call and its change on the earlier run */
    let attrs: Vec<String> = cases.iter().filter(|c| c.op == "s3-attrs").map(|c| {
        let was = before.iter().find(|b| b.op == c.op && b.mode == c.mode).map(|b| b.usec);
        match was {
            Some(w) if w > 0.0 => format!("{} {:.0} us ({:+.0}%)", c.mode, c.usec, (c.usec / w - 1.0) * 100.0),
            _ => format!("{} {:.0} us", c.mode, c.usec),
        }
    }).collect();
    if !attrs.is_empty() {
        lines.push(format!("{:<14} s3-attrs:  {}", label, attrs.join(", ")));
    }
    /* FSIO's cost to S3's operations:  a line per operation, FSIO on and
     * off, the difference, and each mode's spread over its blocks */
    for c in cases.iter().filter(|c| c.op == "s3-op" && c.mode.ends_with("-on")) {
        let name = c.mode.trim_end_matches("-on");
        let Some(off) = cases.iter().find(|o| o.op == "s3-op" && o.mode == format!("{name}-off")) else { continue };
        let spread = |b: &BenchCase| b.spread.map_or(String::new(), |(lo, hi)| format!(" [{lo:.0}-{hi:.0}]"));
        lines.push(format!("{:<14} s3-op {:<11}:  on {:.0} us{}, off {:.0} us{};  {:+.0} us ({:+.1}%)",
                           label, name, c.usec, spread(c), off.usec, spread(off),
                           c.usec - off.usec, (c.usec / off.usec - 1.0) * 100.0));
    }
    /* the two clients' latency distributions:  a line per mode */
    for l in text.lines().filter_map(|l| l.trim().strip_prefix("[ lat ]")) {
        let f: Vec<&str> = l.trim().split('\t').collect();
        if f.len() == 7 {
            lines.push(format!("{:<14} lat {:<15}:  p50 {} us, p90 {}, p99 {}, p99.9 {}, max {}  ({} calls)",
                               label, f[0], f[1], f[2], f[3], f[4], f[5], f[6]));
        }
    }
    /* plan 9g:  the sessions' phases, saved as phases.tsv;  a line per
     * mode, its session time and its three largest phases */
    let phases: Vec<Vec<String>> = text.lines()
        .filter_map(|l| l.trim().strip_prefix("[ phase ]"))
        .map(|l| l.trim().split('\t').map(String::from).collect::<Vec<_>>())
        .filter(|f| f.len() == 4).collect();
    if !phases.is_empty() {
        let mut tsv = String::from("mode\tphase\tusec/session\tcalls/session\n");
        for f in &phases {
            tsv += &format!("{}\n", f.join("\t"));
        }
        let _ = std::fs::write(run_dir.join("phases.tsv"), &tsv);
    }
    for c in cases.iter().filter(|c| c.op == "session") {
        let mut top: Vec<(&str, f64)> = phases.iter()
            .filter(|f| f[0] == c.mode && f[1] != "busy" && f[1] != "retries")
            .filter_map(|f| Some((f[1].as_str(), f[2].parse::<f64>().ok()?))).collect();
        top.sort_by(|a, b| b.1.total_cmp(&a.1));
        let top: Vec<String> = top.iter().take(3)
            .map(|(n, v)| format!("{n} {:.2} ms", v / 1000.0)).collect();
        lines.push(format!("{:<14} session {:<8}:  {:.2} ms;  {}", label, c.mode,
                           c.usec / 1000.0, top.join(", ")));
    }
    if text.contains("built without WITH_RGW_FSIO_PHASES") {
        lines.push(format!("{:<14} session:  skipped, built without WITH_RGW_FSIO_PHASES", label));
    }
    let note = match &earlier {
        Some(d) => format!("{} cases;  against {}", cases.len(),
                           d.file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_default()),
        None => format!("{} cases;  no earlier run", cases.len()),
    };
    (note, lines)
}

/// The names a step leaves in an EC kind's data pool, as an ERE:  the
/// CLS tests' heads and siblings under their marker, the cluster tier's
/// per-walk heads;  RGW's names start with a bucket's marker, made when
/// the bucket is, so any new name is the driver steps'.  None for a step
/// that does not use the pool, and on the replicated kind.
fn pool_names(pool: Pool, step: &str) -> Option<&'static str> {
    if pool == Pool::Replicated {
        return None;
    }
    match step {
        "cls" => Some(r"^zone\.4125\.1[_~]"),
        "cluster-tier" => Some(r"^fsiom\."),
        "librgw-rados" | "harness" | "bench" | "write2-rados" | "gateways" | "live"
            | "live-gateways" | "ganesha" => Some("."),
        _ => None,
    }
}

/// The last line of a command's output that is a number.
fn last_number(text: &str) -> Option<&str> {
    text.lines().rev().map(str::trim).find(|l| !l.is_empty() && l.bytes().all(|c| c.is_ascii_digit()))
}

/// cargo nextest's closing line:  "N tests run:  X passed, Y failed"
fn nextest_summary(text: &str) -> Option<String> {
    text.lines().rev().map(str::trim).find(|l| l.starts_with("Summary ["))
        .and_then(|l| l.split_once(']')).map(|(_, rest)| rest.trim().to_string())
}

/// s3-rados's log check:  "N on the request's coroutine, M blocking"
fn routed_count(text: &str) -> Option<String> {
    text.lines().rev().map(str::trim).find(|l| l.ends_with(" blocking")).map(str::to_string)
}

fn new_objects(text: &str) -> Option<String> {
    last_number(text).map(|n| format!("{n} new objects"))
}

fn expected_count(text: &str) -> Option<String> {
    let mut parts: Vec<String> = Vec::new();
    for l in text.lines() {
        let t = l.trim();
        if t.starts_with("[  PASSED  ]") || (t.starts_with("[  FAILED  ]") && t.contains(" test")
            && t.chars().nth(13).map_or(false, |c| c.is_ascii_digit())) {
            parts.push(t.trim_start_matches("[  PASSED  ] ").trim_start_matches("[  FAILED  ] ")
                .trim_end_matches(", listed below:").trim_end_matches('.').to_string()
                + if t.starts_with("[  PASSED") { " passed" } else { " failed" });
        } else if t.contains(" as expected") && t.contains(" of ") {
            parts.push(t.to_string());
        } else if t.starts_with("CLONE_LATENCY ") {
            parts.push(t.trim_start_matches("CLONE_LATENCY ").to_string());
        } else if let Some(n) = t.strip_prefix("YOU HAVE ") {
            /* gtest's "YOU HAVE 1 DISABLED TEST":  a parked test stays seen */
            if let Some(n) = n.split_whitespace().next() {
                parts.push(format!("{n} disabled"));
            }
        }
    }
    (!parts.is_empty()).then(|| parts.join(", "))
}

/// A gtest run's tests:  each failed one's name, and under it its
/// assertions' text ("file:line: Failure" to the test's end), so a failing
/// step says which tests failed and why without opening its log;  with
/// `all`, each passing one's name and time too.  A test that started and
/// never ended, in a log with a failed ceph_assert or a signal, crashed
/// the run:  it is named with that line, since the tests after it did not
/// run
fn gtest_tests(text: &str, all: bool) -> Vec<String> {
    let mut out = Vec::new();
    let mut block: Vec<String> = Vec::new();
    let mut in_failure = false;
    let mut running: Option<String> = None;
    let mut crash: Option<String> = None;
    for l in text.lines() {
        let t = l.trim_end();
        if crash.is_none() && (t.contains("FAILED ceph_assert") || t.contains("*** Caught signal")) {
            crash = Some(t.rsplit('/').next().unwrap_or(t).trim().to_string());
        }
        if t.starts_with("[ RUN      ]") {
            block.clear();
            in_failure = false;
            running = Some(t.trim_start_matches("[ RUN      ]").trim().to_string());
        } else if t.starts_with("[       OK ]") {
            running = None;
            if all {
                out.push(format!("    ok     {}", t.trim_start_matches("[       OK ]").trim()));
            }
        } else if t.ends_with(": Failure") {
            in_failure = true;
            block.push(format!("      {}", t.rsplit('/').next().unwrap_or(t)));
        } else if t.starts_with("[  FAILED  ]") && t.ends_with(")") {
            /* "[  FAILED  ] Suite.Test (12 ms)":  the test's end */
            let name = t.trim_start_matches("[  FAILED  ]").trim();
            out.push(format!("    FAILED {}", name.split(" (").next().unwrap_or(name)));
            out.extend(block.drain(..));
            in_failure = false;
            running = None;
        } else if in_failure && !t.is_empty() && !t.starts_with('[') && block.len() < 40 {
            /* the assertion's lines, values cut short */
            let v: String = t.chars().take(160).collect();
            block.push(format!("      {v}"));
        }
    }
    if let (Some(name), Some(why)) = (running, crash) {
        let why: String = why.chars().take(160).collect();
        out.push(format!("    CRASHED {name}:  the tests after it did not run"));
        out.push(format!("      {why}"));
    }
    out
}

fn line(step: &str, what: &str, ok: bool, note: &str) -> String {
    format!("{:<14} {:<4} {}{}", step, if ok { "ok" } else { "FAIL" }, what,
            if note.is_empty() { String::new() } else { format!(":  {note}") })
}

fn finish(o: &Opts, run_dir: &Path, summary: &[String], failed: bool) -> ! {
    if !o.dry_run {
        let text = summary.join("\n") + "\n";
        let _ = std::fs::write(run_dir.join("summary.txt"), &text);
        println!("\n== summary  ({})\n{text}", run_dir.join("summary.txt").display());
    }
    std::process::exit(if failed { 1 } else { 0 });
}

/// The cluster tier's runner, built as you;  its binary's path, which
/// cargo reports, so that root can run it
fn model_runner(o: &Opts) -> Option<String> {
    let manifest = o.src.join("src/test/cls_rgw/fsio_model_runs.rs");
    if o.dry_run {
        return Some("<fsio_model_runs, built by cargo>".into());
    }
    let out = Command::new("cargo").args(["+nightly", "-Zscript", "build", "--manifest-path"])
        .arg(&manifest).arg("--message-format=json").stderr(Stdio::null()).output().ok()?;
    let text = String::from_utf8_lossy(&out.stdout);
    text.lines().rev().find_map(|l| {
        let i = l.find("\"executable\":\"")? + "\"executable\":\"".len();
        let rest = &l[i..];
        Some(rest[..rest.find('"')?].to_string())
    })
}

/// The build must be HEAD's:  vstart runs what is in it
fn check_version(o: &Opts) {
    let head = capture(&o.src, &["git", "rev-parse", "--short=11", "HEAD"]);
    let lib = o.build_dir.join("lib/libec_jerasure.so");
    let built = std::fs::read(&lib).ok().and_then(|bytes| {
        let s = String::from_utf8_lossy(&bytes).into_owned();
        let i = s.find("22.0.0-")?;
        let tail: String = s[i..].chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '.' || *c == '-').collect();
        tail.rsplit("-g").next().map(|h| h.to_string())
    });
    match built {
        Some(h) if h.starts_with(&head) || head.starts_with(&h) => {}
        Some(h) => die(&format!("the build is g{h}, HEAD is {head}:  build first (drop --no-build)")),
        None => die(&format!("no version in {}:  build first", lib.display())),
    }
}

fn take_sudo() {
    println!("sudo is needed for the RADOS vstart and its steps;  once:");
    if !Command::new("sudo").arg("-v").status().map(|s| s.success()).unwrap_or(false) {
        die("sudo -v failed");
    }
    std::thread::spawn(|| loop {
        std::thread::sleep(std::time::Duration::from_secs(60));
        let _ = Command::new("sudo").args(["-n", "-v"]).status();
    });
}

fn parse_args() -> Opts {
    let mut dry_run = false;
    let mut build = true;
    let mut build_dir: Option<PathBuf> = None;
    let mut steps: Vec<&'static str> = Vec::new();
    let mut filter: Option<String> = None;
    let mut timeout: Option<u64> = None;
    let mut reuse = false;
    let mut tests = false;
    let mut progress = false;
    let mut debug_rgw: Option<u32> = None;
    let mut clone_latency = false;
    let mut lock_bench = false;
    let mut ramdisk = false;
    let mut vstart_debug = true;
    let mut pools: Vec<Pool> = Vec::new();
    let mut ganesha_build: Option<PathBuf> = None;
    let mut pynfs: Option<PathBuf> = None;
    let mut s3_profile: Option<String> = None;
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--dry-run" => dry_run = true,
            "--reuse" => reuse = true,
            "--tests" => tests = true,
            "--progress" => progress = true,
            "--debug-rgw" => debug_rgw = Some(args.next().and_then(|v| v.parse().ok())
                                              .unwrap_or_else(|| die("--debug-rgw needs a level"))),
            "--clone-latency" => clone_latency = true,
            "--lock-bench" => lock_bench = true,
            "--ramdisk" => ramdisk = true,
            "--no-vstart-debug" => vstart_debug = false,
            "--ganesha-build" => ganesha_build = Some(PathBuf::from(
                args.next().unwrap_or_else(|| die("--ganesha-build needs a directory")))),
            "--pynfs" => pynfs = Some(PathBuf::from(
                args.next().unwrap_or_else(|| die("--pynfs needs a directory")))),
            "--pool" => {
                let v = args.next().unwrap_or_else(|| die("--pool needs a kind:  replicated, ec, fastec or all"));
                for k in v.split(',') {
                    match k {
                        "replicated" => pools.push(Pool::Replicated),
                        "ec" => pools.push(Pool::Ec),
                        "fastec" => pools.push(Pool::FastEc),
                        "all" => pools.extend([Pool::Replicated, Pool::Ec, Pool::FastEc]),
                        _ => die(&format!("unknown pool kind {k}:  replicated, ec, fastec or all")),
                    }
                }
            }
            "--no-build" => build = false,
            "--build" => build_dir = Some(PathBuf::from(args.next().unwrap_or_else(|| die("--build needs a directory")))),
            "--filter" => filter = Some(args.next().unwrap_or_else(|| die("--filter needs a pattern"))),
            "--s3-profile" => s3_profile = Some(args.next().unwrap_or_else(|| die("--s3-profile needs a profile"))),
            "--timeout" => timeout = Some(args.next().and_then(|v| v.parse().ok())
                                          .unwrap_or_else(|| die("--timeout needs a number of seconds"))),
            "driver" => steps.extend(["cls", "librgw-rados", "clone-to", "harness", "bench", "write2-rados",
                                      "gateways"]),
            "core" => steps.extend(["cls", "cluster-tier", "model"]),
            /* ganesha needs a ganesha installed, s3-rados the suite:
             * named, never implied */
            "full" => steps.extend(STEPS.iter().filter(|s| !["ganesha", "s3-rados"].contains(*s))),
            "-h" | "--help" => {
                println!("usage:  fsio_validate.rs [--dry-run] [--no-build] [--build DIR] [--filter PATTERN] [--s3-profile NAME] [--timeout SECS] [--reuse] [--tests] [--progress] [--debug-rgw LEVEL] [--clone-latency] [--lock-bench] [--ramdisk] [--no-vstart-debug] [--pool KIND[,KIND...]] [--ganesha-build DIR] [--pynfs DIR] STEP|PRESET...\n\
                          steps:  {}\npresets:  driver core full", STEPS.join(" "));
                std::process::exit(0);
            }
            s => match STEPS.iter().find(|x| **x == s) {
                Some(x) => steps.push(x),
                None => die(&format!("unknown step or preset {s}")),
            },
        }
    }
    if steps.is_empty() {
        die("name the steps or a preset:  --help lists them");
    }
    let mut ordered: Vec<&'static str> = STEPS.iter().copied().filter(|s| steps.contains(s)).collect();
    ordered.dedup();
    if filter.is_some() {
        if let Some(s) = ordered.iter().find(|s| !["cls", "librgw-rados", "harness", "s3-rados", "live"].contains(s)) {
            die(&format!("--filter applies to cls, librgw-rados, harness, s3-rados and live, not {s}"));
        }
    }
    let src = PathBuf::from(capture(Path::new("."), &["git", "rev-parse", "--show-toplevel"]));
    let build_dir = build_dir.unwrap_or_else(|| src.join("build"));
    if !build_dir.join("build.ninja").exists() {
        die(&format!("{} is not a configured build directory", build_dir.display()));
    }
    if clone_latency && !steps.contains(&"harness") {
        die("--clone-latency runs the harness:  name the harness step");
    }
    if lock_bench && !steps.contains(&"harness") && !steps.contains(&"librgw-rados") {
        die("--lock-bench runs the harness's and librgw's benchmarks:  name a step");
    }
    if pools.is_empty() {
        pools.push(Pool::Replicated);
    }
    let mut seen = Vec::new();
    pools.retain(|p| if seen.contains(p) { false } else { seen.push(*p); true });
    if reuse && pools.len() > 1 {
        die("--reuse keeps one cluster:  name one pool kind");
    }
    if s3_profile.is_some() && !ordered.contains(&"s3-rados") {
        die("--s3-profile runs an s3-tests-rs profile in s3-rados:  name that step");
    }
    let s3tests = if ordered.contains(&"s3-rados") {
        let suite = std::env::var("S3TESTS_RS").unwrap_or_else(|_| die(
            "s3-rados needs S3TESTS_RS, the s3-tests-rs directory (its Cargo.toml)"));
        let conf = std::env::var("S3TEST_CONF").unwrap_or_else(|_| die(
            "s3-rados needs S3TEST_CONF, the suite's config, naming port 8000"));
        if !Path::new(&suite).join("Cargo.toml").exists() {
            die(&format!("S3TESTS_RS:  no Cargo.toml in {suite}"));
        }
        if !Path::new(&conf).exists() {
            die(&format!("S3TEST_CONF:  {conf} does not exist"));
        }
        Some((PathBuf::from(suite), conf))
    } else {
        None
    };
    /* ganesha's xattr pass runs the build's gtest, its locks pass pynfs:
     * named, or the step cannot run */
    if ordered.contains(&"ganesha") {
        match &ganesha_build {
            None => die("ganesha needs --ganesha-build DIR, the nfs-ganesha build directory \
                         (configured with USE_GTEST=ON)"),
            Some(d) if !d.join("gtest/fsal_api/test_xattr_access").exists() =>
                die(&format!("--ganesha-build:  no gtest/fsal_api/test_xattr_access in {}",
                             d.display())),
            _ => {}
        }
        match &pynfs {
            None => die("ganesha needs --pynfs DIR, a pynfs checkout, for its lock tests"),
            Some(d) if !d.join("nfs4.0/testserver.py").exists() =>
                die(&format!("--pynfs:  no nfs4.0/testserver.py in {}", d.display())),
            _ => {}
        }
    }
    let ganesha_build = ganesha_build.map(|d| d.canonicalize().unwrap_or(d));
    let pynfs = pynfs.map(|d| d.canonicalize().unwrap_or(d));
    Opts { dry_run, build, build_dir, src, steps: ordered, filter, s3_profile, timeout, reuse, tests, progress,
           debug_rgw, clone_latency, lock_bench, ramdisk, vstart_debug, pools, s3tests, ganesha_build, pynfs }
}

fn capture(cwd: &Path, argv: &[&str]) -> String {
    let out = Command::new(argv[0]).args(&argv[1..]).current_dir(cwd).output()
        .unwrap_or_else(|e| die(&format!("{}:  {e}", argv.join(" "))));
    if !out.status.success() {
        die(&format!("{} failed", argv.join(" ")));
    }
    String::from_utf8_lossy(&out.stdout).trim().to_string()
}

fn id(flag: &str) -> String {
    capture(Path::new("."), &["id", flag])
}

fn is_root() -> bool {
    id("-u") == "0"
}

fn nproc() -> String {
    capture(Path::new("."), &["nproc"])
}

fn timestamp() -> String {
    capture(Path::new("."), &["date", "+%Y%m%d-%H%M%S"])
}

fn shell_words(argv: &[String]) -> String {
    argv.iter().map(|a| {
        if a.chars().all(|c| c.is_ascii_alphanumeric() || "-_./=:,+".contains(c)) {
            a.clone()
        } else {
            format!("'{}'", a.replace('\'', "'\\''"))
        }
    }).collect::<Vec<_>>().join(" ")
}

fn die(msg: &str) -> ! {
    eprintln!("fsio_validate:  {msg}");
    std::process::exit(2);
}
