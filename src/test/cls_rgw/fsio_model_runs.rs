#!/usr/bin/env -S cargo +nightly -Zscript
---
[package]
edition = "2021"
---
//! Runs the FSIO model checker's tiers in parallel.
//!
//! Each run is one invocation of `ceph_test_cls_rgw_fsio_model` with its
//! bounds in the environment;  the runs of a tier are independent, so
//! they run side by side, one core each, and the tier takes as long as
//! its longest run.  Each prints its summary as it ends;  its full
//! output, traces included, goes to `<out>/<name>.log` as it runs.
//!
//!   fsio_model_runs.rs [--bin PATH] [--live-bin PATH] [--out DIR]
//!                      [--jobs N (8)] [--seconds S] [--seed S]
//!                      [--only NAME,...] TIER...
//!
//! Every invocation's output is found the same way.  <out> is a new
//! directory under /tmp/fsio-runs, `<YYYYMMDD-HHMMSS>-<tiers>`, unless
//! --out names one;  either way /tmp/fsio-runs/latest links to it, and
//! /tmp/fsio-runs/INDEX gains a line:  the start time, <out>, the
//! worktree and the command.  The summary lines also go to
//! <out>/summary.log.  So `tail -F /tmp/fsio-runs/latest/*.log` follows
//! the newest invocation's runs.
//!
//! --only NAME[,NAME...] keeps the runs whose name contains one of them.
//! --seconds caps each run's time (FSIO_MODEL_SECONDS);  a run that
//! reaches it is a partial sample, as at the state limit.  The attribute
//! runs (FSIO_MODEL_ATTRS) are in smoke, quick and sample, named
//! *-attrs-*;  the lock runs (FSIO_MODEL_LOCKS) in quick and sample, named
//! *-locks-*.
//!
//! When to run what (provisional, 2026-12-04;  Matt:  "I think it needs
//! more work, but let's document it this way for now"):
//!   a step   dev, and skips --only the checks the step touches
//!   a commit commit:  minutes, not the hour quick takes
//!   a group of cycles done
//!            group:  29 minutes, 27% of daily (2026-12-04;
//!            Matt:  "could we define something 30% or so of the run
//!            time of the above daily run")
//!   a day, or a milestone (a D-item done, before a push)
//!            daily:  quick, vectors, skips, sample, about 112 minutes;
//!            or its two slices of about an hour, in any order, at
//!            different times so long as no code changes between them,
//!            both green on the tree pushed (2026-12-04;  Matt:  "can we
//!            maybe slice things a bit finer?  maybe targeting 1h
//!            runtime or thereabouts?")
//!            daily-1:  quick, about 60 minutes
//!            daily-2:  skips, vectors, sample, about 52 minutes
//!
//! For a change:  dev, then commit.  After several commits, the big
//! validation:  daily (DECISIONS 2026-12-27:  no capped search in any
//! tier;  a search kept only where it finishes in minutes, the rest
//! walked).
//!
//! Tiers:
//!   smoke    small bounds over every configuration kind;  for every change
//!   quick    the checkpoint tier, before a commit:  every configuration's
//!            search in full where it is small;  the long ones (QUICK_LONG)
//!            walked, ten minutes each (2026-12-11, Matt:  "yes, make that
//!            split and walk the long ones";  "by doing sampling runs
//!            frequently, we will in aggregate detect latent issues").
//!            The tier times below predate this:  to be measured again
//!   dev      a minute's check while building on the core:  one cheap run
//!            per mechanism (two gateways, two handles, sizes, S3 under a
//!            writer, creation, discard, hand-off, versioned, a gateway
//!            reading while writing under a PUT, locks), the attribute
//!            run and every vector capped at 60 seconds;  a configuration
//!            whose search is longer is sampled, as in commit;  quick
//!            stays the checkpoint
//!   vectors  the vectors in fsio_vectors/ that are not a skipped
//!            check's:  a search from each, in its "# env:" configuration
//!   skips    every skip check, each expected to be caught:  replayed
//!            from its vector (a "# skip:" header) when it has one, else
//!            searched (SHORTEST, STOP_AT_FIRST);  a refinement, expected
//!            clean, walked for a minute, its search not finishing
//!            (DECISIONS 2026-12-27)
//!   skips-search  every skip check by search, vector or not
//!   commit   the check before a commit:  quick's searches that finish
//!            within a minute;  its longer configurations sampled
//!            instead, by random walks capped at a minute each;  every
//!            vector capped at a minute;  and the skip checks kept as
//!            vectors
//!   group    commit and sample (its capped searches dropped, DECISIONS
//!            2026-12-27)
//!   daily    quick, vectors, skips and sample:  every search in full
//!   daily-1, daily-2  daily's two slices, together exactly daily
//!
//!   sample   random walks (FSIO_MODEL_WALKS) over configurations beyond
//!            the exhaustive search, crashes, zombies and resends all on.
//!            Every feature quick searches has one here:  its search turns
//!            some failures off to finish, or does not finish, and then
//!            covers one corner of its space, whatever its states
//!   sample-skips  each skip check under random walks:  walks to catch;
//!            a miss is reported as "missed (sampling)" and does not fail
//!            the run, the exhaustive skips tier being the authority
//!   cluster  the sample tier's configurations, fewer walks, each core
//!            call also sent to a RADOS cluster as its CLS method and
//!            compared (FSIO_MODEL_CLUSTER, fsio_model_cluster.h);  needs
//!            CEPH_CONF and a running vstart, whose keyring is root's:
//!            the tier asks for sudo once and runs the model under it
//!   live     the live open2 checker (ceph_test_rgw_fsio_live, --live-bin):
//!            random walks over librgw's file API and S3 through the SAL,
//!            two working mounts and an observer in one process, checked
//!            by the content oracle;  in five configurations:  one key,
//!            one key with S3 PUT/DELETE/self-copy, two keys, one key
//!            starting absent with creates, and with creates and S3.
//!            Needs what the cluster tier
//!            does, and AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY for the
//!            test user (testid);  under sudo, as it reads root's keyring.
//!            A violation's vector replays with FSIO_LIVE_PREFIX;  the
//!            vectors kept in src/test/fsio/live_vectors/ are replayed
//!            too, each as one walk in its "# env:" configuration,
//!            expected clean
//!
//! Walks (dev, commit, group, sample) start from a new seed every
//! invocation, printed at the start;  --seed S repeats them, and a
//! violation's vector names its seed.  The cluster tier's are fixed.
//!
//! A vector whose steps no longer apply fails as STALE VECTOR.  A walk's
//! violation is also written as <out>/<name>.vector.txt.
//!
//! A run passes when it is clean, or, for a skip check, when it finds a
//! violation;  walks that reach their time are "clean (sampled)";  a
//! search that reaches FSIO_MODEL_LIMIT or its time is reported as
//! partial, not a pass, and the partial runs are listed at the end:  each
//! is a search to shrink until it finishes, or to walk (DECISIONS
//! 2026-12-27).  The exit status is non-zero if any run fails.

use std::collections::VecDeque;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::Instant;

const LIMIT: &str = "20000000";
/* where every invocation's output is found (the header comment) */
const RUNS_ROOT: &str = "/tmp/fsio-runs";

#[derive(Clone)]
struct Run {
    name: String,
    env: Vec<(String, String)>,
    expect_violation: bool,
    /* a measurement of sampling's reach:  a miss is reported, not failed */
    measure: bool,
    /* runs against the cluster, under sudo */
    sudo: bool,
    /* the live checker's, not the model's */
    live: bool,
}

fn run(name: &str, env: &[(&str, &str)]) -> Run {
    Run {
        name: name.to_string(),
        env: env.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect(),
        expect_violation: false,
        measure: false,
        sudo: false,
        live: false,
    }
}

fn smoke() -> Vec<Run> {
    vec![
        run("smoke-wr", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0"),
                          ("FSIO_MODEL_ZOMBIES", "0")]),
        run("smoke-w-s3", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1")]),
        run("smoke-w+r", &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0")]),
        run("smoke-v-w", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w"),
                           ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0")]),
        run("smoke-null-w", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                              ("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
                              ("FSIO_MODEL_EXPIRER_CRASHES", "0")]),
        run("smoke-v-w+r", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w+r"),
                             ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                             ("FSIO_MODEL_EXPIRER_CRASHES", "0")]),
        /* §3.5, §4.6:  the attributes (FSIO_MODEL_ATTRS) */
        run("smoke-attrs-w-s3", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1"),
                                  ("FSIO_MODEL_ATTRS", "1")]),
    ]
}

/* the baselines, without resends (FSIO_MODEL_RESENDS=0), and two runs
 * with them (Z22) */
fn quick() -> Vec<Run> {
    let mut v: Vec<Run> = vec![
        run("quick-wr", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0")]),
        run("quick-v-w", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w"),
                           ("FSIO_MODEL_S3_OPS", "0")]),
        run("quick-null-w", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                              ("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0")]),
        run("quick-f2", &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "2")]),
        run("quick-w+r", &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0")]),
        run("quick-w+w", &[("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "0")]),
    ];
    for r in &mut v {
        r.env.push(("FSIO_MODEL_RESENDS".into(), "0".into()));
    }
    v.push(run("quick-wr-resend", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0")]));
    v.push(run("quick-v-w-resend", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w"),
                                     ("FSIO_MODEL_S3_OPS", "0")]));
    /* W12:  a second read open after the published content moved
     * (FSIO_MODEL_REOPEN, off elsewhere) */
    v.push(run("quick-w+r-reopen", &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0"),
                                     ("FSIO_MODEL_REOPEN", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    /* §3, Z22:  a sequenced call's reply lost (FSIO_MODEL_LOST_REPLY, off
     * elsewhere) */
    v.push(run("quick-wr-lost", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0"),
                                  ("FSIO_MODEL_LOST_REPLY", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    /* §3.3:  size reports and a truncate (FSIO_MODEL_SIZES, off elsewhere) */
    v.push(run("quick-w+w-sizes-lost", &[("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "0"),
                                         ("FSIO_MODEL_SIZES", "1"), ("FSIO_MODEL_LOST_REPLY", "1"),
                                         ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                                         ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    v.push(run("quick-w+w-sizes", &[("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "0"),
                                    ("FSIO_MODEL_SIZES", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                    ("FSIO_MODEL_ZOMBIES", "0"),
                                    ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    /* §3.6:  a tail-keeping write, a copy onto itself (FSIO_MODEL_KEEP_TAIL,
     * off elsewhere) */
    v.push(run("quick-w+r-keep-tail", &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "1"),
                                        ("FSIO_MODEL_KEEP_TAIL", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    /* §3.1, Z24:  creation from no head, two creators meeting, an S3
     * PUT onto a created name (FSIO_MODEL_CREATE, off elsewhere) */
    v.push(run("quick-w-create", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1"),
                                   ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    v.push(run("quick-ww-create", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"),
                                    ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    v.push(run("quick-wr-create", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
                                    ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    /* §4.2, 8j:  a failed publish handed off, taken by the expirer or a
     * later writer (FSIO_MODEL_HANDOFF, off elsewhere) */
    v.push(run("quick-w-handoff", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
                                    ("FSIO_MODEL_HANDOFF", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    v.push(run("quick-ww-handoff", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"),
                                     ("FSIO_MODEL_HANDOFF", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                     ("FSIO_MODEL_ZOMBIES", "0")]));
    /* DECISIONS 2026-12-12:  recovery overlap-tolerant:  two expirers act
     * on one head concurrently, each with its own incarnations */
    v.push(run("quick-wr-expirers2", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0"),
                                       ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_EXPIRERS", "2")]));
    v.push(run("quick-w-handoff-expirers2", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
                                              ("FSIO_MODEL_HANDOFF", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                              ("FSIO_MODEL_EXPIRERS", "2")]));
    v.push(run("quick-v-w-expirers2", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w"),
                                        ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_RESENDS", "0"),
                                        ("FSIO_MODEL_EXPIRERS", "2")]));
    /* §3.1 step 0, 8i:  versioned creates:  of a name with no OLH, a PUT
     * or DELETE racing it;  over a delete marker;  a writer of the deleted
     * version still open (FSIO_MODEL_CREATE with FSIO_MODEL_VERSIONED) */
    v.push(run("quick-v-w-create-none", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "none"),
                                          ("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
                                          ("FSIO_MODEL_CREATE", "1")]));
    v.push(run("quick-v-ww-create-none", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "none"),
                                           ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"),
                                           ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                           ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
                                           ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    v.push(run("quick-v-wr-create-none", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "none"),
                                           ("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
                                           ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                           ("FSIO_MODEL_ZOMBIES", "0"),
                                           ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    v.push(run("quick-v-ww-create-marker", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "marker"),
                                             ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"),
                                             ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                             ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
                                             ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    v.push(run("quick-v-wr-create-marker", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "marker"),
                                             ("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0"),
                                             ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                             ("FSIO_MODEL_ZOMBIES", "0")]));
    v.push(run("quick-v-ww-create", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "ww"),
                                      ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CREATE", "1"),
                                      ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                                      ("FSIO_MODEL_CRASHES", "0"),
                                      ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    /* §3.5 item 4, 8h:  a close refused by policy, a discard leave, with
     * a follower and with another writer (FSIO_MODEL_DISCARD, off
     * elsewhere) */
    v.push(run("quick-w-discard", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
                                    ("FSIO_MODEL_DISCARD", "1")]));
    v.push(run("quick-wr-discard", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0"),
                                     ("FSIO_MODEL_DISCARD", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                     ("FSIO_MODEL_ZOMBIES", "0"),
                                     ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    v.push(run("quick-ww-discard", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"),
                                     ("FSIO_MODEL_DISCARD", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                     ("FSIO_MODEL_ZOMBIES", "0")]));
    v.push(run("quick-v-wr-discard", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "wr"),
                                       ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_DISCARD", "1"),
                                       ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                                       ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    /* §3.5, C1:  object tags, a tag write racing a publish
     * (FSIO_MODEL_TAGS, off elsewhere) */
    v.push(run("quick-w-tags", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "2"),
                                 ("FSIO_MODEL_TAGS", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    v.push(run("quick-wr-tags", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
                                  ("FSIO_MODEL_TAGS", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    /* §3.9 (DECISIONS 2026-12-05):  S3 tagging routed through
     * fsio_s3_setattrs, an NFS chmod between its read and its write
     * (FSIO_MODEL_ATTRS):  the guard set conflicts only on the tags */
    v.push(run("quick-attrs-w-tags", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "2"),
                                       ("FSIO_MODEL_TAGS", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                       ("FSIO_MODEL_RESENDS", "0")]));
    /* a reader's place in a version's open count landing after its gateway's
     * window ended (2026-12-30) */
    v.push(run("quick-v-rr-late-left", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "rr"),
                                         ("FSIO_MODEL_S3_OPS", "2"), ("FSIO_MODEL_LATE_LEFT", "1")]));
    /* §3:  every call that is not sequence-numbered applied twice, its
     * first reply lost (FSIO_MODEL_DUP, off elsewhere) */
    v.push(run("quick-v-w-dup", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w"),
                                  ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_RESENDS", "0"),
                                  ("FSIO_MODEL_DUP", "all")]));
    v.push(run("quick-w+r-keep-tail-dup", &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "1"),
                                            ("FSIO_MODEL_KEEP_TAIL", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                            ("FSIO_MODEL_DUP", "all")]));
    v.push(run("quick-v-w+r-reopen", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "w+r"),
                                       ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_REOPEN", "1"),
                                       ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                                       ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    /* §3.5, §4.6:  the attributes (FSIO_MODEL_ATTRS, off elsewhere):  a
     * removal, a PUT and a second removal under one session;  two
     * sessions, one publish replacing the other's content;  creation */
    v.push(run("quick-attrs-f-3", &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "3"),
                                    ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_RESENDS", "0")]));
    v.push(run("quick-attrs-ww-1", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                                     ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                     ("FSIO_MODEL_ZOMBIES", "0")]));
    v.push(run("quick-attrs-w-create", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "2"),
                                         ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                         ("FSIO_MODEL_RESENDS", "0")]));
    /* stage 4 (§4.6):  the overwrite's identity:  an overwrite at the
     * first write, an append then fsio_overwrite and its resend, a
     * truncate, chmods and an S3 write between (FSIO_MODEL_OVERWRITE) */
    v.push(run("quick-overwrite-ww-sizes", &[("FSIO_MODEL_OVERWRITE", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                        ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_SIZES", "1"),
                                        ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CRASHES", "0"),
                                        ("FSIO_MODEL_ZOMBIES", "0"),
                                        ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    /* increment 6:  versioned, the identity read before the construct
     * under the OLH header's identity_seq, then tracked on the session */
    v.push(run("quick-overwrite-v-ww", V_OVER_WW));
    /* D6 amended:  an NFS unlink beside the S3 DELETE (FSIO_MODEL_UNLINK,
     * off elsewhere) */
    /* §3.6 (2026-12-04):  a create after an unlink, the unlinked file's
     * session going on beside it */
    v.push(run("quick-ww-unlink-create", UNLINK_CREATE_WW));
    /* the locking design's §6.3:  a write-delegated writer beside an S3
     * PUT and another writer, and beside a reader */
    v.push(run("quick-ww-deleg", DELEG_WW));
    v.push(run("quick-wr-deleg", &[("FSIO_MODEL_DELEG", "1"), ("FSIO_MODEL_ROLES", "wr"),
                                   ("FSIO_MODEL_S3_OPS", "2"), ("FSIO_MODEL_ZOMBIES", "0"),
                                   ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                                   ("FSIO_MODEL_RESENDS", "0")]));
    v.push(run("quick-wr-unlink", &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
                                    ("FSIO_MODEL_UNLINK", "1"), ("FSIO_MODEL_RESENDS", "0"),
                                    ("FSIO_MODEL_ZOMBIES", "0"),
                                    ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    /* R4 round 17 (DECISIONS 2026-12-16):  a gateway presumed dead rearms
     * and takes its opens up again (FSIO_MODEL_REARM, off elsewhere) */
    for (name, env) in REARM_RUNS {
        let mut r = run(name, &[("FSIO_MODEL_REARM", "1")]);
        r.env.extend(env.iter().map(|(k, v)| (k.to_string(), v.to_string())));
        v.push(r);
    }
    /* stage 3:  versioned rgw_file changes (FSIO_MODEL_ATTRS with
     * FSIO_MODEL_VERSIONED):  each gateway's instance call and OLH call,
     * over a session an S3 PUT's version replaced */
    v.push(run("quick-v-attrs-ww", V_ATTRS_WW));
    /* stage 3, the versioned publish's attributes against the oracle:  a
     * gateway's crash (the expirer's completion and finalize), a delete
     * marker with creation, the null version */
    v.push(run("quick-v-attrs-ww-crash", V_ATTRS_WW_CRASH));
    v.push(run("quick-v-attrs-marker-create", V_ATTRS_MARKER_CREATE));
    v.push(run("quick-v-attrs-null", V_ATTRS_NULL));
    /* W42:  one writer, whose search finishes */
    v.push(run("quick-v-attrs-null-w", V_ATTRS_NULL_W));
    /* the validity fence, the lease and grace (DECISIONS 2026-12-08):  one
     * writer with crashes and zombies, an S3 operation between its step
     * 3a and its link, and the expirer's completion and finalize */
    v.push(run("quick-v-attrs-w-zombie", V_ATTRS_W_ZOMBIE));
    v.extend(quick_locks());
    v.extend(shut_quick());
    v.extend(small_quick());
    v
}

/* byte-range locks (FSIO_MODEL_LOCKS;  the locking design's §4, §5), each
 * a search that finishes.  One gateway:  three clients, so that one
 * release grants to two, and two clients with two calls each.  Two
 * gateways:  lost replies alone, zombies alone, then every failure with
 * one call each;  what one turns off another has on, and sample-locks-*
 * has everything on.  Mandatory locks (§6.2), with a write by each client:
 * between gateways, and on one, where a lock not confirmed is taken back.
 * Recovery (§9, the plan's R1, 2026-12-11):  every run checks that lock
 * state ends;  a crash and its restart, alone, with lost replies, with
 * delegations, and with [MS-FSA] owners, one failure kind each;  the
 * entries with every failure on run without the restart, and
 * quick-locks-11-recovery, everything with it, is walked */
fn quick_locks() -> Vec<Run> {
    const QUIET: Env = &[("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0")];
    const ZOMBIE: Env = &[("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")];
    const DELEGS: Env = &[("FSIO_MODEL_LOCK_DELEGS", "1")];
    const WINDOWS: Env = &[("FSIO_MODEL_LOCK_WINDOWS", "1")];
    /* the first client of each gateway gives no reclaim key (an ordinary SMB
     * handle, 2026-12-28) */
    const KEYLESS: Env = &[("FSIO_MODEL_LOCK_WINDOWS", "1"), ("FSIO_MODEL_LOCK_KEYLESS", "1")];
    const MANDATORY: Env = &[("FSIO_MODEL_LOCK_MANDATORY", "1"), ("FSIO_MODEL_RESENDS", "0")];
    const RESTART: Env = &[("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_RESENDS", "0")];
    const NO_RESTART: Env = &[("FSIO_MODEL_LOCK_RESTART", "0")];
    const DENIES: Env = &[("FSIO_MODEL_LOCK_DENIES", "1")];
    /* two expirers, two lock recoverers running R6's reclaim windows
     * (DECISIONS 2026-12-12) */
    const EXPIRERS2: Env = &[("FSIO_MODEL_EXPIRERS", "2"),
                             ("FSIO_MODEL_RECLAIM_WINDOWS", "1")];
    const FAILOVER: Env = &[("FSIO_MODEL_LOCK_FAILOVER", "1")];
    const DATA: Env = &[("FSIO_MODEL_LOCK_DATA", "1")];
    const OTHERS: Env = &[("FSIO_MODEL_LOCK_OTHERS", "2")];
    /* the file removed, by an NFS remove or a rename or S3, and its name made
     * again (R-9, 2026-12-29) */
    const REMOVES: Env = &[("FSIO_MODEL_LOCK_OTHERS", "3"), ("FSIO_MODEL_LOCK_REMOVES", "1")];
    const LATE_LEFT: Env = &[("FSIO_MODEL_LATE_LEFT", "1")];
    const PATIENT: Env = &[("FSIO_MODEL_LOCK_PATIENT", "1")];
    const NO_ZOMBIES: Env = &[("FSIO_MODEL_ZOMBIES", "0")];
    const WRITERS: Env = &[("FSIO_MODEL_LOCK_WRITERS", "1")];
    /* an open's record, written not waited, which its reclaim needs
     * (DECISIONS 2026-12-12 (B′)) */
    const RECORDS: Env = &[("FSIO_MODEL_OPEN_RECORDS", "1")];
    /* the watcher listing and the expirer's passes, a restarted gateway
     * dying again, fsio.incarnations (DECISIONS 2026-12-13) */
    const PASSES: Env = &[("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1")];
    /* R4's end protocol, stage 1 (inflight/r4-model-plan.md):  keys with
     * generations, rearms and declared_by;  windows with max_gen;  a zombie
     * that rearms;  two recoverers over the passes */
    const R4: Env = &[("FSIO_MODEL_EXPIRERS", "2"), ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
                      ("FSIO_MODEL_PASSES", "1"), ("FSIO_MODEL_R4", "1")];
    /* R6's T (inflight/fsio-r6-close.md §4.2):  a rearm against a peer's
     * window and a successor's grace, each end recorded in the incarnation's
     * key.  With the take-up, as the protocol has it (2026-12-28:  an option
     * of its own had none) */
    const R6_REARM: Env = &[("FSIO_MODEL_R4", "1")];
    const NO_RESENDS: Env = &[("FSIO_MODEL_RESENDS", "0")];
    const NLM: Env = &[("FSIO_MODEL_R4_NLM", "1")];
    const LATE: Env = &[("FSIO_MODEL_R4_LATE", "1")];
    const FAILS: Env = &[("FSIO_MODEL_LOCK_FAILS", "1")];
    const LOST: Env = &[("FSIO_MODEL_LOCK_LOST", "1")];
    let configs: &[(&str, &str, &str, &[Env])] = &[
        ("quick-locks-3-deleg", "3", "1", &[QUIET, DELEGS]),
        ("quick-locks-3-windows", "3", "1", &[QUIET, WINDOWS]),
        ("quick-locks-2-deleg", "2", "2", &[QUIET, DELEGS]),
        ("quick-locks-2-windows", "2", "2", &[QUIET, WINDOWS]),
        ("quick-locks-21-resend", "21", "1", &[QUIET]),
        ("quick-locks-11-windows-resend", "11", "2", &[QUIET, WINDOWS]),
        ("quick-locks-21-zombie", "21", "1", &[ZOMBIE]),
        ("quick-locks-11-zombie", "11", "2", &[ZOMBIE]),
        ("quick-locks-11-deleg", "11", "1", &[DELEGS, NO_RESTART]),
        ("quick-locks-11-windows", "11", "1", &[WINDOWS, NO_RESTART]),
        ("quick-locks-11-restart", "11", "1", &[RESTART]),
        ("quick-locks-11-restart-resend", "11", "1", &[&[("FSIO_MODEL_ZOMBIES", "0")]]),
        ("quick-locks-11-restart-deleg", "11", "1", &[RESTART, DELEGS]),
        ("quick-locks-11-restart-windows", "11", "1", &[RESTART, WINDOWS]),
        ("quick-locks-11-restart-keyless", "11", "1", &[RESTART, KEYLESS]),
        ("quick-locks-21-restart-keyless", "21", "1", &[RESTART, KEYLESS, PASSES]),
        ("quick-locks-11-r6-rearm-keyless", "11", "1",
         &[ZOMBIE, EXPIRERS2, PASSES, R6_REARM, KEYLESS]),
        /* NFSv4, NLM and SMB clients on one file (2026-12-28) */
        ("quick-locks-3-r4-mixed", "3", "2", &[ZOMBIE, R4, &[("FSIO_MODEL_LOCK_KINDS", "4sn")]]),
        /* a client with a deny, a delegation and an open record moves to a
         * live gateway (2026-12-28) */
        ("quick-locks-21-r4-late-denies-delegs-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, DENIES, DELEGS, RECORDS]),
        ("quick-locks-11-r4-denies-delegs-failover-crash", "11", "1",
         &[NO_RESENDS, NO_RESTART, R4, FAILOVER, DENIES, DELEGS, RECORDS]),
        ("quick-locks-11-r4-late-denies-delegs-failover-fails", "11", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, FAILS, DENIES, DELEGS, RECORDS]),
        /* mandatory locks, writers, a gateway back or its client failed over: its
         * writes shut out before another is told of a lock (2026-12-29) */
        ("quick-locks-11-r4-mandatory-writers-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, MANDATORY, WRITERS]),
        ("quick-locks-11-r4-late-denies-delegs", "11", "1",
         &[ZOMBIE, R4, LATE, DENIES, DELEGS, RECORDS]),
        ("quick-locks-21-r4-late-mixed-all-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, DENIES, DELEGS, RECORDS,
           &[("FSIO_MODEL_LOCK_KINDS", "4n,s")]]),
        /* the open move (2026-12-28):  SMB clients, their locks stacked;  and
         * written sessions, their gateway back in contact */
        ("quick-locks-11-r4-smb-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, &[("FSIO_MODEL_LOCK_KINDS", "s,s")]]),
        ("quick-locks-21-r4-late-smb-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, &[("FSIO_MODEL_LOCK_KINDS", "s4,s")]]),
        ("quick-locks-11-r4-late-smb-failover-fails", "11", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, FAILS, &[("FSIO_MODEL_LOCK_KINDS", "s,4")]]),
        ("quick-locks-11-r4-writers-failover", "11", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, WRITERS, DENIES, DELEGS, RECORDS]),
        ("quick-locks-21-r4-writers-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, WRITERS, RECORDS]),
        /* a request waits behind a client of its own gateway that moves away
         * with the lock (2026-12-28) */
        ("quick-locks-21-r4-mixed-failover-ops2", "21", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, &[("FSIO_MODEL_LOCK_KINDS", "4n,s")]]),
        /* NLM's own rules (locking design §4.5):  a lock past the shared
         * open's idle close, an unlock with nothing open */
        ("quick-locks-11-r4-late-nlm-idle-fails", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILS, LATE, &[("FSIO_MODEL_LOCK_KINDS", "n,n")]]),
        ("quick-locks-21-r4-nlm-idle", "21", "1",
         &[ZOMBIE, R4, &[("FSIO_MODEL_LOCK_KINDS", "nn,4")]]),
        ("quick-locks-21-r4-late-mixed-fails", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILS, LATE, &[("FSIO_MODEL_LOCK_KINDS", "4s,n")]]),
        ("quick-locks-21-r4-late-mixed-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, &[("FSIO_MODEL_LOCK_KINDS", "n4,s")]]),
        ("quick-locks-21-r4-mixed-keyless", "21", "1",
         &[ZOMBIE, R4, &[("FSIO_MODEL_LOCK_KINDS", "4k,n")]]),
        ("quick-locks-21-r4-mixed-denies", "21", "1",
         &[ZOMBIE, R4, DENIES, RECORDS, &[("FSIO_MODEL_LOCK_KINDS", "4s,n")]]),
        ("quick-locks-21-r4-mixed-delegs", "21", "1",
         &[ZOMBIE, R4, DELEGS, RECORDS, &[("FSIO_MODEL_LOCK_KINDS", "4s,n")]]),
        ("quick-locks-11-r4-late-keyless-fails", "11", "3",
         &[ZOMBIE, NO_RESTART, R4, KEYLESS, FAILS, LATE]),
        /* clients with no open, from any gateway, and what gateways ask of each
         * other (locking design §6.3, §4.5;  2026-12-29):  an attribute change,
         * a stat, a remove, a rename;  a recall;  the NLM client timeout */
        ("quick-locks-11-others-delegs", "11", "2", &[ZOMBIE, NO_RESTART, OTHERS, DELEGS]),
        ("quick-locks-21-others-delegs-view", "21", "2",
         &[ZOMBIE, NO_RESTART, OTHERS, DELEGS, DATA]),
        ("quick-locks-11-others-nlm", "11", "2",
         &[ZOMBIE, NO_RESTART, OTHERS, &[("FSIO_MODEL_LOCK_KINDS", "n,n")]]),
        ("quick-locks-21-others-mixed", "21", "2",
         &[ZOMBIE, NO_RESTART, OTHERS, &[("FSIO_MODEL_LOCK_KINDS", "n4,s")]]),
        ("quick-locks-11-r4-others-delegs", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, OTHERS, DELEGS]),
        ("quick-locks-11-r4-late-others-delegs-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, OTHERS, DELEGS]),
        ("quick-locks-21-r4-others-mixed-failover", "21", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, OTHERS, DELEGS, RECORDS,
           &[("FSIO_MODEL_LOCK_KINDS", "4n,4")]]),
        ("quick-locks-11-r4-others-smb-crash", "11", "2",
         &[NO_RESENDS, NO_RESTART, R4, FAILOVER, OTHERS,
           &[("FSIO_MODEL_LOCK_KINDS", "s,4")]]),
        /* a client's opens changed (2026-12-29):  a delegation kept past the
         * file's close, a second asked for (C1, C7);  a reopen (D-13);  writers
         * with mandatory locks, and those with a restart */
        ("quick-locks-11-opens-delegs", "11", "3", &[ZOMBIE, NO_RESTART, DELEGS]),
        ("quick-locks-11-r4-opens-delegs-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, DELEGS, RECORDS]),
        ("quick-locks-21-r4-opens-denies-delegs-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, DENIES, DELEGS, RECORDS]),
        ("quick-locks-21-reopen", "21", "1",
         &[ZOMBIE, NO_RESTART, DENIES, DELEGS, WRITERS, DATA]),
        ("quick-locks-21-r4-reopen-failover", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, DENIES, DELEGS, WRITERS, RECORDS]),
        ("quick-locks-11-writers-mandatory", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, WRITERS, RECORDS, MANDATORY]),
        ("quick-locks-11-r4-writers-mandatory-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, WRITERS, RECORDS, MANDATORY]),
        ("quick-locks-11-mandatory-restart", "11", "2", &[NO_RESENDS, MANDATORY]),
        ("quick-locks-11-r4-smb-mandatory-restart", "11", "2",
         &[NO_RESENDS, R4, WINDOWS, MANDATORY]),
        /* writers' sessions, every call's reply lost (W-5, 2026-12-29) */
        ("quick-locks-21-writers-resend", "21", "1",
         &[QUIET, NO_RESTART, WRITERS, DENIES, DELEGS, DATA]),
        ("quick-locks-21-r4-writers-resend-failover", "21", "1",
         &[&[("FSIO_MODEL_CRASHES", "0")], NO_RESTART, R4, FAILOVER, WRITERS, DENIES, DELEGS,
           RECORDS]),
        ("quick-locks-11-r4-writers-resend-mandatory", "11", "2",
         &[&[("FSIO_MODEL_CRASHES", "0")], NO_RESTART, R4, FAILOVER, WRITERS, RECORDS,
           &[("FSIO_MODEL_LOCK_MANDATORY", "1")]]),
        ("quick-locks-21-removes", "21", "1",
         &[ZOMBIE, NO_RESTART, NO_ZOMBIES, REMOVES, WRITERS, DENIES, DELEGS, DATA]),
        ("quick-locks-21-r4-removes-mixed", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, REMOVES, &[("FSIO_MODEL_LOCK_KINDS", "4n,s")]]),
        ("quick-locks-21-r4-late-removes", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, REMOVES, DENIES, DELEGS, DATA, RECORDS]),
        ("quick-locks-21-r4-removes-writers", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, REMOVES, WRITERS, DENIES, DELEGS, RECORDS]),
        ("quick-locks-21-r4-removes-mandatory", "21", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, REMOVES, WRITERS, MANDATORY, RECORDS]),
        ("quick-locks-21-r4-removes-crash", "21", "1",
         &[NO_RESENDS, NO_RESTART, R4, FAILOVER, REMOVES, WRITERS, DELEGS, RECORDS]),
        /* a rename's hold landing after its gateway's window ended (2026-12-30) */
        ("quick-locks-11-r4-removes-late-left", "11", "1",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, REMOVES, LATE_LEFT]),
        /* what batches 1 and 2 left (2026-12-29):  patient clients;  a second open
         * under a delegation;  the data a READ gives, writers and moves with it;  a
         * resize against mandatory locks */
        ("quick-locks-11-patient-nlm-timeout", "11", "2",
         &[ZOMBIE, NO_RESTART, OTHERS, PATIENT, NO_ZOMBIES, &[("FSIO_MODEL_LOCK_KINDS", "n,4")]]),
        ("quick-locks-11-patient-lost", "11", "2",
         &[ZOMBIE, NO_RESTART, OTHERS, PATIENT, NO_ZOMBIES, DELEGS, &[("FSIO_MODEL_LOCK_LOST", "1")]]),
        ("quick-locks-21-others-writers-data", "21", "2",
         &[ZOMBIE, NO_RESTART, OTHERS, DELEGS, WRITERS, DATA]),
        ("quick-locks-21-r4-others-data-failover", "21", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, OTHERS, DELEGS, RECORDS, DATA]),
        ("quick-locks-11-others-writers-mandatory", "11", "1",
         &[ZOMBIE, NO_RESTART, NO_ZOMBIES, OTHERS, WRITERS, MANDATORY]),
        /* the one NFS view at a grant and at an open (locking design §2,
         * (L-4), revised 2026-12-29):  data written under a lock */
        ("quick-locks-11-view", "11", "3", &[ZOMBIE, NO_RESTART, DATA]),
        ("quick-locks-21-view-mixed", "21", "2",
         &[ZOMBIE, NO_RESTART, DATA, &[("FSIO_MODEL_LOCK_KINDS", "4n,s")]]),
        ("quick-locks-11-view-delegs", "11", "2", &[ZOMBIE, NO_RESTART, DATA, DELEGS]),
        ("quick-locks-11-view-mandatory", "11", "2",
         &[ZOMBIE, NO_RESTART, DATA, WINDOWS, MANDATORY]),
        ("quick-locks-21-r4-view-failover", "21", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, DATA, &[("FSIO_MODEL_LOCK_KINDS", "4n,s")]]),
        ("quick-locks-11-r4-late-view-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, LATE, DATA]),
        ("quick-locks-11-r4-view-writers-failover", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILOVER, WRITERS, RECORDS, DATA]),
        /* share denies under their client's row (R1, 2026-12-11):  with
         * lost replies;  a restart, its reclaim rebinding the deny;  a
         * zombie, whose takeover expires its opens */
        ("quick-locks-11-denies", "11", "1", &[QUIET, DENIES]),
        ("quick-locks-11-restart-denies", "11", "1", &[RESTART, DENIES]),
        ("quick-locks-11-restart-expirers2", "11", "1", &[RESTART, EXPIRERS2]),
        ("quick-locks-11-restart-denies-expirers2", "11", "1", &[RESTART, DENIES, EXPIRERS2]),
        /* R6 (C2):  a dead gateway's client fails over and reclaims at a
         * live one, a range a write */
        ("quick-locks-11-failover", "11", "2", &[RESTART, EXPIRERS2, FAILOVER, RECORDS]),
        ("quick-locks-11-failover-denies", "11", "1",
         &[RESTART, DENIES, EXPIRERS2, FAILOVER, RECORDS]),
        /* R6:  a dead gateway's delegations held to its window's end, and a
         * failed-over client's reclaim of its own (DECISIONS 2026-12-12) */
        ("quick-locks-11-failover-delegs", "11", "1",
         &[RESTART, DELEGS, EXPIRERS2, FAILOVER, RECORDS]),
        /* R6's grace, (g-a):  clients that write, their dead gateway's
         * session finalized, its access held (2026-12-18) */
        ("quick-locks-11-writers-denies", "11", "1",
         &[RESTART, DENIES, WRITERS, EXPIRERS2, FAILOVER, RECORDS]),
        ("quick-locks-11-writers-delegs", "11", "1",
         &[RESTART, DELEGS, WRITERS, EXPIRERS2, FAILOVER, RECORDS]),
        ("quick-locks-11-writers-denies-passes", "11", "1",
         &[RESTART, DENIES, WRITERS, EXPIRERS2, PASSES]),
        ("quick-locks-11-writers-denies-zombie", "11", "1", &[ZOMBIE, DENIES, WRITERS]),
        /* step 3a (DECISIONS 2026-12-24):  a writer's open reclaim, which
         * fences the dead gateway's handles, into a session that stands */
        ("quick-locks-11-reclaim-writer", "11", "1",
         &[RESTART, WRITERS, EXPIRERS2, FAILOVER, RECORDS]),
        /* R3 with open records:  a restart's open reclaims need them */
        ("quick-locks-11-restart-records", "11", "1", &[RESTART, RECORDS]),
        /* R6:  an incarnation that starts and dies between two passes is
         * found through fsio.incarnations */
        ("quick-locks-11-restart-passes", "11", "1", &[RESTART, PASSES]),
        /* R6's T (2026-12-19):  a zombie rearms under a peer's window, or
         * beside its successor;  with crashes, open records, share denies,
         * writers, and delegations */
        ("quick-locks-11-r6-rearm", "11", "1", &[ZOMBIE, EXPIRERS2, PASSES, R6_REARM]),
        ("quick-locks-11-r6-rearm-crash", "11", "2",
         &[NO_RESENDS, EXPIRERS2, PASSES, R6_REARM]),
        ("quick-locks-11-r6-rearm-denies", "11", "1",
         &[NO_RESENDS, EXPIRERS2, PASSES, R6_REARM, DENIES, RECORDS]),
        ("quick-locks-11-r6-rearm-delegs", "11", "2",
         &[NO_RESENDS, EXPIRERS2, PASSES, R6_REARM, DELEGS, RECORDS]),
        ("quick-locks-21-r6-rearm-delegs", "21", "1",
         &[ZOMBIE, EXPIRERS2, PASSES, R6_REARM, DELEGS]),
        ("quick-locks-11-r6-rearm-writers-denies", "11", "1",
         &[NO_RESENDS, EXPIRERS2, PASSES, R6_REARM, DENIES, WRITERS, RECORDS]),
        ("quick-locks-11-r6-rearm-writers-delegs", "11", "1",
         &[NO_RESENDS, EXPIRERS2, PASSES, R6_REARM, DELEGS, WRITERS, RECORDS]),
        ("quick-locks-11-zombie-denies", "11", "1", &[ZOMBIE, DENIES]),
        /* every failure, and the restart:  too large a search for quick,
         * walked */
        ("quick-locks-11-recovery", "11", "1", &[]),
        ("quick-locks-11-mandatory", "11", "1", &[QUIET, MANDATORY]),
        /* §6.2:  with lost replies:  a resend's reply lists no opens, so
         * the confirm reads them (2026-12-10);  too large a search for
         * quick, walked */
        ("quick-locks-11-mandatory-resend", "11", "1",
         &[QUIET, &[("FSIO_MODEL_LOCK_MANDATORY", "1")]]),
        ("quick-locks-2-mandatory-windows", "2", "2", &[QUIET, MANDATORY, WINDOWS]),
        /* §6.2, §3.7:  a gateway dead with a write in flight:  its opens
         * removed, then its chunks fenced */
        ("quick-locks-11-mandatory-dead", "11", "1", &[RESTART, EXPIRERS2, PASSES, MANDATORY]),
        ("quick-locks-11-mandatory-zombie", "11", "1", &[ZOMBIE, EXPIRERS2, PASSES, MANDATORY]),
        /* R4 stage 1:  a zombie that rearms against the recoverers' ends;
         * with crashes and the restart;  with delegations;  with denies */
        ("quick-locks-11-r4", "11", "1", &[ZOMBIE, NO_RESTART, R4]),
        ("quick-locks-11-r4-restart", "11", "1", &[&[("FSIO_MODEL_RESENDS", "0")], R4]),
        ("quick-locks-11-r4-deleg", "11", "1", &[ZOMBIE, NO_RESTART, DELEGS, R4]),
        ("quick-locks-11-r4-denies", "11", "1", &[ZOMBIE, NO_RESTART, DENIES, R4]),
        /* R4 stage 2:  a successor started beside its zombie:  its grace
         * end's declared_by and bounded drop against the zombie's rearm, the
         * superseded test */
        ("quick-locks-11-r4-succ", "11", "1", &[ZOMBIE, R4]),
        /* R4 stage 3:  gw1's clients NLM (K2c):  their locks kept across a
         * revocation and carried at the rearm, or released when a peer
         * acted;  alone, and beside a successor */
        ("quick-locks-11-r4-nlm", "11", "1", &[ZOMBIE, NO_RESTART, R4, NLM]),
        ("quick-locks-11-r4-nlm-succ", "11", "1", &[ZOMBIE, R4, NLM]),
        /* R4's (k1):  a release's exec failing, applied or not, its
         * removals kept and carried first in the next write;  alone,
         * with lost replies, with a restart, with [MS-FSA] windows */
        ("quick-locks-11-fails", "11", "3", &[QUIET, NO_RESTART, FAILS]),
        ("quick-locks-11-fails-resend", "11", "3",
         &[&[("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0")], NO_RESTART, FAILS]),
        ("quick-locks-11-fails-restart", "11", "3", &[RESTART, FAILS]),
        ("quick-locks-11-fails-windows", "11", "3",
         &[QUIET, NO_RESTART, WINDOWS, FAILS, &[("FSIO_MODEL_RESENDS", "0")]]),
        /* R4 round 13's review:  kept drops and deny rebinds (their
         * `expired` kept with them), beside failed-over clients, and with
         * R4's end protocol and its NLM carry */
        ("quick-locks-11-fails-failover-denies", "11", "1",
         &[RESTART, DENIES, EXPIRERS2, FAILOVER, RECORDS, FAILS]),
        ("quick-locks-11-r4-fails", "11", "1", &[ZOMBIE, R4, FAILS]),
        ("quick-locks-11-r4-nlm-fails", "11", "1", &[ZOMBIE, R4, NLM, FAILS]),
        /* R4 round 15, H2:  a lock write in flight when its gateway is
         * presumed or stops lands at any later time, no grace bounding it:
         * a grant applies only under its open handle */
        ("quick-locks-11-r4-late-deleg", "11", "1", &[ZOMBIE, NO_RESTART, DELEGS, R4, LATE]),
        ("quick-locks-11-r4-late-denies", "11", "1", &[ZOMBIE, NO_RESTART, DENIES, R4, LATE]),
        ("quick-locks-11-r4-late-restart", "11", "1",
         &[&[("FSIO_MODEL_RESENDS", "0")], R4, LATE]),
        ("quick-locks-11-r4-late-succ", "11", "1", &[ZOMBIE, R4, LATE]),
        ("quick-locks-11-r4-late-nlm-succ", "11", "1", &[ZOMBIE, R4, NLM, LATE]),
        ("quick-locks-11-r4-late-nlm-fails", "11", "1", &[ZOMBIE, R4, NLM, FAILS, LATE]),
        /* R4 round 15, M2:  a client fails over from a gateway presumed dead
         * and still running, which may rearm;  beside a successor;  with
         * late writes */
        ("quick-locks-11-r4-failover", "11", "1", &[ZOMBIE, NO_RESTART, R4, FAILOVER]),
        ("quick-locks-11-r4-failover-succ", "11", "1", &[ZOMBIE, R4, FAILOVER]),
        ("quick-locks-11-r4-late-failover-succ", "11", "1", &[ZOMBIE, R4, FAILOVER, LATE]),
        /* (q1):  an NLM client's reclaim from a gateway listed again */
        ("quick-locks-11-r4-nlm-failover", "11", "1", &[ZOMBIE, NO_RESTART, R4, NLM, FAILOVER]),
        ("quick-locks-11-r4-nlm-failover-succ", "11", "1", &[ZOMBIE, R4, NLM, FAILOVER]),
        ("quick-locks-11-r4-late-nlm-failover-succ", "11", "1",
         &[ZOMBIE, R4, NLM, FAILOVER, LATE]),
        /* M3 and item 24:  the carry's write, or a reclaim's, fails, applied
         * or not or later, and is tried again */
        ("quick-locks-11-r4-nlm-failover-fails", "11", "1",
         &[ZOMBIE, NO_RESTART, R4, NLM, FAILOVER, FAILS]),
        ("quick-locks-11-r4-late-nlm-failover-fails", "11", "1",
         &[ZOMBIE, R4, NLM, FAILOVER, FAILS, LATE]),
        /* R4 round 16:  two lock calls a client:  a lock after a rearm, an
         * upgrade and its undo */
        ("quick-locks-11-r4-late-nlm-ops2-fails", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, NLM, FAILS, LATE]),
        ("quick-locks-11-r4-late-ops2-fails", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, FAILS, LATE]),
        /* [MS-FSA] owners across a lapse, by the same rules (2026-12-28) */
        ("quick-locks-11-r4-late-windows-fails", "11", "3",
         &[ZOMBIE, NO_RESTART, R4, WINDOWS, FAILS, LATE]),
        /* R4 round 17:  NLM with a gateway's death:  a client whose second
         * gateway, or whose gateway's successor, dies comes back */
        ("quick-locks-11-r4-nlm-failover-crash", "11", "1",
         &[&[("FSIO_MODEL_RESENDS", "0")], NO_RESTART, R4, NLM, FAILOVER]),
        ("quick-locks-11-r4-late-nlm-failover-crash", "11", "1",
         &[&[("FSIO_MODEL_RESENDS", "0")], NO_RESTART, R4, NLM, FAILOVER, LATE]),
        ("quick-locks-11-r4-late-nlm-crash", "11", "1",
         &[&[("FSIO_MODEL_RESENDS", "0")], R4, NLM, LATE]),
        /* two lock calls a client, the second in flight as its gateway
         * lapses, with failover */
        ("quick-locks-11-r4-late-failover-crash-ops2", "11", "2",
         &[&[("FSIO_MODEL_RESENDS", "0")], NO_RESTART, R4, FAILOVER, LATE]),
        ("quick-locks-11-r4-late-nlm-failover-crash-ops2", "11", "2",
         &[&[("FSIO_MODEL_RESENDS", "0")], NO_RESTART, R4, NLM, FAILOVER, LATE]),
        ("quick-locks-11-r4-late-nlm-failover-ops2-fails", "11", "2",
         &[ZOMBIE, NO_RESTART, R4, NLM, FAILOVER, FAILS, LATE]),
        /* a second failure during recovery (D-10, 2026-12-29) */
        ("quick-locks-11-second-failure", "11", "1",
         &[NO_RESENDS, R4, FAILOVER, LATE, DENIES, DELEGS, RECORDS]),
        ("quick-locks-11-second-failure-writers", "11", "1",
         &[NO_RESENDS, R4, FAILOVER, WRITERS, DENIES, DELEGS, RECORDS]),
        ("quick-locks-11-second-failure-nlm", "11", "1",
         &[NO_RESENDS, R4, NLM, FAILOVER]),
        ("quick-locks-111-second-failure", "111", "1",
         &[NO_RESENDS, R4, FAILOVER, DENIES, RECORDS]),
        /* a close's release lost:  the gateway's last open takes it */
        ("quick-locks-21-lost", "21", "1", &[QUIET, NO_RESTART, LOST]),
        ("quick-locks-21-lost-failover", "21", "1",
         &[EXPIRERS2, FAILOVER, NO_RESTART, LOST, &[("FSIO_MODEL_RESENDS", "0"),
                                              ("FSIO_MODEL_PASSES", "1")]]),
        ("quick-locks-21-lost-r4-late-nlm-failover", "21", "1",
         &[&[("FSIO_MODEL_RESENDS", "0")], NO_RESTART, R4, FAILOVER, LATE, LOST,
           &[("FSIO_MODEL_LOCK_KINDS", "4n,4")]]),
    ];
    configs
        .iter()
        .map(|(name, clients, ops, more)| {
            let mut env = vec![("FSIO_MODEL_LOCKS", "1"), ("FSIO_MODEL_ROLES", *clients),
                               ("FSIO_MODEL_LOCK_OPS", *ops)];
            env.extend(more.iter().flat_map(|e| e.iter().copied()));
            run(name, &env)
        })
        .collect()
}

/* stage 3:  versioned rgw_file changes over a session a version replaced */
const V_ATTRS_WW: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ATTRS", "1"),
                          ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                          ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                          ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")];

/* stage 4, increment 6:  the versioned overwrite's identity */
const V_OVER_WW: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ATTRS", "1"),
                         ("FSIO_MODEL_OVERWRITE", "1"),
                         ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                         ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                         ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")];

const V_ATTRS_WW_CRASH: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                                ("FSIO_MODEL_CRASHES", "1"), ("FSIO_MODEL_ZOMBIES", "0"),
                                ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                                ("FSIO_MODEL_RESENDS", "0")];
const V_ATTRS_MARKER_CREATE: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "marker"),
                                     ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                     ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_CRASHES", "0"),
                                     ("FSIO_MODEL_ZOMBIES", "0"),
                                     ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                                     ("FSIO_MODEL_RESENDS", "0")];
const V_ATTRS_NULL: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                            ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "ww"),
                            ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CRASHES", "0"),
                            ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                            ("FSIO_MODEL_RESENDS", "0")];

const V_ATTRS_NULL_W: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                              ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "w"),
                              ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CRASHES", "0"),
                              ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                              ("FSIO_MODEL_RESENDS", "0")];

const V_ATTRS_W_ZOMBIE: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                ("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1")];

/* R4 round 17:  the rearm in the session half.  One gateway searched, two
 * walked */
const REARM_RUNS: &[(&str, Env)] = &[
    ("quick-w-rearm", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1")]),
    ("quick-f-rearm", &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "1"),
                        ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                        ("FSIO_MODEL_RESENDS", "0")]),
    ("quick-w-rearm-unlink", &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "2"),
                               ("FSIO_MODEL_UNLINK", "1"), ("FSIO_MODEL_CRASHES", "0"),
                               ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                               ("FSIO_MODEL_RESENDS", "0")]),
    ("quick-f-rearm-create", &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "1"),
                               ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_UNLINK", "1"),
                               ("FSIO_MODEL_CRASHES", "0"),
                               ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                               ("FSIO_MODEL_RESENDS", "0")]),
    ("quick-ff-rearm", &[("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "1")]),
    ("quick-fw-rearm-expirers2", &[("FSIO_MODEL_ROLES", "fw"), ("FSIO_MODEL_S3_OPS", "2"),
                                   ("FSIO_MODEL_EXPIRERS", "2")]),
    ("quick-ff-rearm-unlink", &[("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "2"),
                                ("FSIO_MODEL_UNLINK", "1")]),
    ("quick-ff-rearm-attrs", &[("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "1"),
                               ("FSIO_MODEL_ATTRS", "1")]),
    ("quick-ww-rearm-sizes", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"),
                               ("FSIO_MODEL_SIZES", "1"), ("FSIO_MODEL_RESENDS", "0")]),
    ("quick-ww-rearm-handoff", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                                 ("FSIO_MODEL_HANDOFF", "1"), ("FSIO_MODEL_DISCARD", "1")]),
    /* a hand-off while a finalize carries its writer over (2026-12-29) */
    ("quick-ww-rearm-handoff-carried", &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                                         ("FSIO_MODEL_HANDOFF", "1")]),
    /* a lock held across the rearm, whatever becomes of the content (W-8) */
    ("quick-ff-rearm-locks", &[("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "2"),
                               ("FSIO_MODEL_UNLINK", "1"), ("FSIO_MODEL_REARM_LOCKS", "1")]),
    ("quick-fw-rearm-locks", &[("FSIO_MODEL_ROLES", "fw"), ("FSIO_MODEL_S3_OPS", "2"),
                               ("FSIO_MODEL_EXPIRERS", "2"), ("FSIO_MODEL_REARM_LOCKS", "1")]),
    ("quick-f-rearm-locks", &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "1"),
                              ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_UNLINK", "1"),
                              ("FSIO_MODEL_REARM_LOCKS", "1"), ("FSIO_MODEL_CRASHES", "0"),
                              ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")]),
];

/* dev:  one cheap run per mechanism, picked by their times (2026-12-02,
 * Matt:  "I'd really like to define a more compact set of model runs for
 * incremental development on higher level features");  what runs long
 * is capped, a partial sample rather than a pass */
const DEV_SECONDS: &str = "60";

/* commit, dev:  quick's configurations whose search runs past a minute,
 * sampled instead */
const COMMIT_SECONDS: &str = "60";
const QUICK_LONG: &[&str] = &[
    "quick-wr-resend", "quick-v-w-resend", "quick-f2", "quick-w+w-sizes-lost",
    "quick-wr-lost", "quick-w+r-keep-tail", "quick-wr-create", "quick-ww-create",
    "quick-v-wr-create-none", "quick-v-ww-create", "quick-w-tags", "quick-wr-tags",
    "quick-w+r-keep-tail-dup", "quick-attrs-f-3", "quick-attrs-ww-1",
    "quick-attrs-w-create", "quick-v-attrs-ww", "quick-v-attrs-ww-crash",
    "quick-v-attrs-marker-create", "quick-v-attrs-null", "quick-v-attrs-w-zombie",
    "quick-attrs-w-tags", "quick-overwrite-ww-sizes", "quick-overwrite-v-ww",
    "quick-locks-21-zombie", "quick-locks-11-zombie", "quick-locks-11-deleg",
    "quick-locks-11-mandatory-resend", "quick-locks-11-recovery",
    /* 2026-12-17:  past 1,200,000 states in 90 s */
    "quick-locks-11-mandatory-dead", "quick-locks-11-mandatory-zombie",
    /* 2026-12-11:  past two minutes each, after the locking efficiency
     * round and R1 */
    "quick-locks-21-resend", "quick-locks-11-windows-resend",
    "quick-locks-11-windows", "quick-locks-11-restart-resend",
    "quick-locks-11-restart-denies", "quick-locks-11-zombie-denies",
    /* the takeover expiring opens (R1 increment 2):  past a minute */
    "quick-locks-11-restart", "quick-locks-11-restart-deleg",
    /* two expirers (2026-12-12):  walked until measured */
    "quick-wr-expirers2", "quick-w-handoff-expirers2", "quick-v-w-expirers2",
    "quick-locks-11-restart-expirers2", "quick-locks-11-restart-denies-expirers2",
    "quick-locks-11-failover", "quick-locks-11-failover-denies",
    "quick-locks-11-failover-delegs", "quick-locks-11-restart-records",
    /* the passes (2026-12-13):  past 2,000,000 states */
    "quick-locks-11-restart-passes",
    /* R4 stage 1 (2026-12-13):  past 800,000 states in 90 s, walked */
    "quick-locks-11-r4", "quick-locks-11-r4-restart", "quick-locks-11-r4-deleg",
    "quick-locks-11-r4-denies",
    /* R4 stage 2 (2026-12-14) */
    "quick-locks-11-r4-succ",
    /* R4 stage 3 (2026-12-14) */
    "quick-locks-11-r4-nlm", "quick-locks-11-r4-nlm-succ",
    /* R4's (k1) (2026-12-14) */
    "quick-locks-11-fails", "quick-locks-11-fails-resend", "quick-locks-11-fails-restart",
    "quick-locks-11-fails-windows",
    /* R4 round 13's review (2026-12-14) */
    "quick-locks-11-fails-failover-denies", "quick-locks-11-r4-fails",
    "quick-locks-11-r4-nlm-fails",
    /* R4 round 15, H2 (2026-12-15) */
    "quick-locks-11-r4-late-deleg", "quick-locks-11-r4-late-denies",
    "quick-locks-11-r4-late-restart", "quick-locks-11-r4-late-succ",
    "quick-locks-11-r4-late-nlm-succ", "quick-locks-11-r4-late-nlm-fails",
    /* R4 round 15, M2:  with failover */
    "quick-locks-11-r4-failover", "quick-locks-11-r4-failover-succ",
    "quick-locks-11-r4-late-failover-succ", "quick-locks-11-r4-nlm-failover",
    "quick-locks-11-r4-nlm-failover-succ", "quick-locks-11-r4-late-nlm-failover-succ",
    "quick-locks-11-r4-nlm-failover-fails", "quick-locks-11-r4-late-nlm-failover-fails",
    "quick-locks-11-r4-late-nlm-ops2-fails", "quick-locks-11-r4-late-ops2-fails", "quick-locks-11-r4-late-windows-fails",
    "quick-locks-21-restart-keyless", "quick-locks-11-r6-rearm-keyless",
    "quick-locks-11-r4-late-nlm-idle-fails", "quick-locks-21-r4-nlm-idle",
    "quick-locks-21-r4-mixed-failover-ops2",
    "quick-locks-11-r4-smb-failover", "quick-locks-21-r4-late-smb-failover",
    "quick-locks-11-r4-late-smb-failover-fails", "quick-locks-11-r4-writers-failover",
    "quick-locks-21-r4-writers-failover",
    "quick-locks-21-r4-late-denies-delegs-failover",
    "quick-locks-11-r4-denies-delegs-failover-crash",
    "quick-locks-11-r4-late-denies-delegs-failover-fails",
    "quick-locks-11-r4-mandatory-writers-failover",
    "quick-locks-11-r4-late-denies-delegs", "quick-locks-21-r4-late-mixed-all-failover",
    "quick-locks-3-r4-mixed", "quick-locks-21-r4-late-mixed-fails",
    "quick-locks-21-r4-late-mixed-failover", "quick-locks-21-r4-mixed-keyless",
    "quick-locks-21-r4-mixed-denies", "quick-locks-21-r4-mixed-delegs",
    "quick-locks-11-r4-late-keyless-fails",
    "quick-locks-11-patient-nlm-timeout", "quick-locks-11-patient-lost",
    "quick-locks-21-others-writers-data", "quick-locks-21-r4-others-data-failover",
    "quick-locks-11-others-writers-mandatory",
    "quick-locks-11-opens-delegs", "quick-locks-11-r4-opens-delegs-failover",
    "quick-locks-21-r4-opens-denies-delegs-failover", "quick-locks-21-reopen",
    "quick-locks-21-writers-resend", "quick-locks-21-r4-writers-resend-failover",
    "quick-locks-11-r4-writers-resend-mandatory",
    "quick-locks-21-removes", "quick-locks-21-r4-removes-mixed",
    "quick-locks-11-second-failure", "quick-locks-11-second-failure-writers",
    "quick-locks-11-second-failure-nlm", "quick-locks-111-second-failure",
    "quick-locks-21-r4-late-removes", "quick-locks-21-r4-removes-writers",
    "quick-locks-21-r4-removes-mandatory", "quick-locks-21-r4-removes-crash",
    "quick-locks-11-r4-removes-late-left",
    "quick-locks-21-r4-reopen-failover", "quick-locks-11-writers-mandatory",
    "quick-locks-11-r4-writers-mandatory-failover", "quick-locks-11-mandatory-restart",
    "quick-locks-11-r4-smb-mandatory-restart",
    "quick-locks-11-others-delegs", "quick-locks-21-others-delegs-view",
    "quick-locks-11-others-nlm", "quick-locks-21-others-mixed",
    "quick-locks-11-r4-others-delegs", "quick-locks-11-r4-late-others-delegs-failover",
    "quick-locks-21-r4-others-mixed-failover", "quick-locks-11-r4-others-smb-crash",
    "quick-locks-11-view", "quick-locks-21-view-mixed", "quick-locks-11-view-delegs",
    "quick-locks-11-view-mandatory", "quick-locks-21-r4-view-failover",
    "quick-locks-11-r4-late-view-failover", "quick-locks-11-r4-view-writers-failover",
    /* R4 round 17 (2026-12-16) */
    "quick-w-rearm", "quick-f-rearm", "quick-ff-rearm", "quick-fw-rearm-expirers2",
    "quick-ff-rearm-unlink", "quick-ff-rearm-attrs", "quick-ww-rearm-sizes",
    "quick-ww-rearm-handoff", "quick-ww-rearm-handoff-carried", "quick-ff-rearm-locks",
    "quick-fw-rearm-locks",
    "quick-locks-11-r4-nlm-failover-crash", "quick-locks-11-r4-late-nlm-failover-crash",
    "quick-locks-11-r4-late-nlm-crash", "quick-locks-11-r4-late-failover-crash-ops2",
    "quick-locks-11-r4-late-nlm-failover-crash-ops2",
    "quick-locks-11-r4-late-nlm-failover-ops2-fails",
    "quick-locks-21-lost", "quick-locks-21-lost-failover",
    "quick-locks-21-lost-r4-late-nlm-failover",
    /* R6's T (2026-12-17, 2026-12-19) */
    "quick-locks-11-r6-rearm", "quick-locks-11-r6-rearm-crash",
    "quick-locks-11-r6-rearm-denies", "quick-locks-11-r6-rearm-delegs",
    "quick-locks-21-r6-rearm-delegs", "quick-locks-11-r6-rearm-writers-denies",
    "quick-locks-11-r6-rearm-writers-delegs",
    /* R6's grace, writers (2026-12-18) */
    "quick-locks-11-writers-denies", "quick-locks-11-writers-delegs",
    "quick-locks-11-writers-denies-passes", "quick-locks-11-writers-denies-zombie",
    "quick-locks-11-reclaim-writer",
    /* the rename's cut-off renamer (2026-12-22):  past 32,000,000 states */
    "quick-multigw-11-rename-zombie",
    /* the rename retried, the destination written (2026-12-23):  past
     * 20,000,000 states */
    "quick-multigw-10-rename-retry",
    /* an NFS remove, its remover cut off (2026-12-23):  past 2,000,000
     * states */
    "quick-multigw-11-remove-zombie",
    /* 2026-12-27:  no finish in 15 minutes (18,000,000 states), and past
     * the state limit in 4 minutes */
    "quick-wr-deleg", "quick-multigw-11-change-timed",
];

/* commit, dev:  searches past a minute that finish in minutes, walked
 * there;  searched in full in quick, smoke and so daily (DECISIONS
 * 2026-12-27:  a search kept where it finishes in minutes).  Measured
 * 2026-12-27 */
const QUICK_MINUTES: &[&str] = &[
    "quick-ww-discard",                  // 363 s
    "smoke-wr",                          // 209 s
    "smoke-attrs-w-s3",                  // 703 s
];

/* the same for vectors:  walked in commit and dev, searched in vectors */
const VECTOR_MINUTES: &[&str] = &[
    "fence-while-building",              // 150 s
];

fn walked_per_change(name: &str) -> bool {
    QUICK_LONG.contains(&name) || QUICK_MINUTES.contains(&name)
}

fn vector_walked_per_change(r: &Run) -> bool {
    VECTOR_MINUTES.iter().any(|v| r.name == format!("vector-{v}"))
}

/* quick, daily:  QUICK_LONG walked, capped */
const QUICK_WALK_SECONDS: &str = "600";

fn quick_tier(seed: u64) -> Vec<Run> {
    quick()
        .into_iter()
        .enumerate()
        .map(|(i, r)| if QUICK_LONG.contains(&r.name.as_str()) {
            let mut r = walked(r, "quick-walks-", seed + i as u64);
            r.env.push(("FSIO_MODEL_SECONDS".into(), QUICK_WALK_SECONDS.into()));
            r
        } else {
            r
        })
        .collect()
}

/* group:  commit and sample;  no capped search (DECISIONS 2026-12-27) */
fn group(src: &Path, seed: u64) -> Vec<Run> {
    let mut v = commit(src, seed);
    v.extend(sample(seed));
    v
}

fn commit(src: &Path, seed: u64) -> Vec<Run> {
    let mut v = Vec::new();
    for (i, mut r) in quick().into_iter().enumerate() {
        if walked_per_change(&r.name) {
            r = walked(r, "commit-walks-", seed + i as u64);
            r.env.push(("FSIO_MODEL_SECONDS".into(), COMMIT_SECONDS.into()));
        }
        v.push(r);
    }
    for mut r in vectors(src) {
        if vector_walked_per_change(&r) {
            sampled(&mut r);
        }
        r.env.push(("FSIO_MODEL_SECONDS".into(), COMMIT_SECONDS.into()));
        v.push(r);
    }
    v.extend(skip_vectors(src));
    v
}

/* a quick or smoke search's configuration, sampled */
fn walked(mut r: Run, prefix: &str, seed: u64) -> Run {
    r.name = match r.name.strip_prefix("quick-").or_else(|| r.name.strip_prefix("smoke-")) {
        Some(rest) => format!("{prefix}{rest}"),
        None => r.name,
    };
    /* a walk's refused opens, tried again at random, each count a step */
    if r.env.iter().any(|(k, _)| k == "FSIO_MODEL_LOCKS") {
        r.env.push(("FSIO_MODEL_MAX_DEPTH".into(), "400".into()));
    }
    r.env.push(("FSIO_MODEL_WALKS".into(), WALKS.into()));
    r.env.push(("FSIO_MODEL_SEED".into(), seed.to_string()));
    r
}

fn dev(src: &Path, seed: u64) -> Vec<Run> {
    const PICK: &[&str] = &["smoke-wr", "quick-w+r", "quick-w+w-sizes", "smoke-w-s3",
                            "quick-w-create", "quick-w-discard", "quick-w-handoff",
                            "quick-ww-discard", "smoke-v-w", "smoke-attrs-w-s3",
                            "quick-overwrite-ww-sizes", "quick-overwrite-v-ww",
                            "quick-ww-deleg", "quick-v-attrs-ww", "quick-locks-3-deleg",
                            "quick-locks-2-deleg", "quick-locks-21-resend",
                            "quick-locks-11-windows-resend", "quick-locks-11-mandatory",
                            "quick-locks-2-mandatory-windows"];
    let mut v: Vec<Run> = smoke().into_iter().chain(quick())
        .filter(|r| PICK.contains(&r.name.as_str()))
        .enumerate()
        .map(|(i, r)| if walked_per_change(&r.name) {
            walked(r, "dev-walks-", seed + i as u64)
        } else {
            r
        })
        .collect();
    /* three gateways, one's death with two others writing its session, each
     * moved by a finalize, more than once (2026-12-29) */
    v.push(walked(run("quick-fff", &[("FSIO_MODEL_ROLES", "fff"), ("FSIO_MODEL_S3_OPS", "2")]),
                  "dev-walks-", seed + 100));
    /* round 26:  a gateway reading while it writes, under an S3 PUT */
    v.push(run("dev-f-s3", &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "1"),
                             ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                             ("FSIO_MODEL_CRASHES", "0"),
                             ("FSIO_MODEL_EXPIRER_CRASHES", "0")]));
    v.extend(vectors(src).into_iter().map(|mut r| {
        if vector_walked_per_change(&r) {
            sampled(&mut r);
        }
        r
    }));
    for r in &mut v {
        r.env.push(("FSIO_MODEL_SECONDS".into(), DEV_SECONDS.into()));
    }
    v
}

/* a vector's header:  "# skip: CHECK" makes it a skipped check's
 * reproducer, expected caught;  "# env: K=V ..." is the configuration it
 * runs in;  "# replay: walk" replays it as one walk, which a livelock
 * needs (a search stops where the loop revisits a state);  "# replay:
 * search" searches on from a skipped check's prefix rather than
 * replaying it alone, which a state with no end state reachable needs;
 * "# replay: walks" samples from the prefix by random walks for a minute,
 * for a vector whose search from it does not finish in minutes (DECISIONS
 * 2026-12-27:  no capped search);  "# disabled: <why>" leaves it out of
 * every tier, listed at a run's end */
struct Vector {
    path: PathBuf,
    skip: Option<String>,
    disabled: Option<String>,
    env: Vec<(String, String)>,
    walk: bool,
    walks: bool,
    search: bool,
    /* "# expect-violation: <until>":  expected to fail until that step */
    expect: bool,
}

fn read_vectors(src: &Path) -> Vec<Vector> {
    read_vectors_in(&src.join("fsio_vectors"))
}

fn read_vectors_in(dir: &Path) -> Vec<Vector> {
    read_all_vectors_in(dir).into_iter().filter(|v| v.disabled.is_none()).collect()
}

fn read_all_vectors_in(dir: &Path) -> Vec<Vector> {
    let mut names: Vec<PathBuf> = std::fs::read_dir(dir)
        .map(|d| d.filter_map(|e| e.ok()).map(|e| e.path()).collect())
        .unwrap_or_default();
    names.sort();
    names
        .into_iter()
        .filter(|p| p.extension().map_or(false, |e| e == "txt"))
        .map(|p| {
            let text = std::fs::read_to_string(&p).unwrap_or_default();
            let mut v = Vector { path: p, skip: None, disabled: None, env: Vec::new(),
                                 walk: false, walks: false, search: false, expect: false };
            for l in text.lines() {
                if l.trim() == "# replay: walk" {
                    v.walk = true;
                } else if l.trim() == "# replay: walks" {
                    v.walks = true;
                } else if l.trim() == "# replay: search" {
                    v.search = true;
                } else if let Some(c) = l.strip_prefix("# skip: ") {
                    v.skip = Some(c.trim().to_string());
                } else if let Some(c) = l.strip_prefix("# disabled: ") {
                    v.disabled = Some(c.trim().to_string());
                } else if l.starts_with("# expect-violation: ") {
                    v.expect = true;
                } else if let Some(e) = l.strip_prefix("# env: ") {
                    for kv in e.split_whitespace() {
                        if let Some((k, val)) = kv.split_once('=') {
                            v.env.push((k.to_string(), val.to_string()));
                        }
                    }
                }
            }
            v
        })
        .collect()
}

fn vector_run(v: &Vector) -> Run {
    let stem = v.path.file_stem().unwrap().to_string_lossy().to_string();
    let mut r = run(&format!("vector-{stem}"), &[]);
    r.env = v.env.clone();
    r.env.push(("FSIO_MODEL_PREFIX".into(), v.path.to_string_lossy().into()));
    if v.walk {
        r.env.push(("FSIO_MODEL_WALKS".into(), "1".into()));
    } else if v.walks {
        sampled(&mut r);
    }
    if let Some(c) = &v.skip {
        r.env.push(("FSIO_MODEL_SKIP_CHECK".into(), c.clone()));
        if !v.walk && !v.search {
            r.env.push(("FSIO_MODEL_PREFIX_ONLY".into(), "1".into()));
        }
        r.env.push(("FSIO_MODEL_STOP_AT_FIRST".into(), "1".into()));
        r.expect_violation = true;
    } else if v.expect {
        r.env.push(("FSIO_MODEL_PREFIX_ONLY".into(), "1".into()));
        r.env.push(("FSIO_MODEL_STOP_AT_FIRST".into(), "1".into()));
        r.expect_violation = true;
    }
    r
}

/* the vectors that are not a skipped check's:  a search from each */
fn vectors(src: &Path) -> Vec<Run> {
    read_vectors(src).iter().filter(|v| v.skip.is_none()).map(vector_run).collect()
}

/* each check, the configuration that reaches it, and whether skipping it
 * must be caught;  the refinement changes no result.  A check caught
 * only in a narrower configuration carries its own settings, which
 * replace the shared ones:  the narrowest configuration found to catch it
 * within the cap (2026-11-18, after the versioned model grew) */
type Env = &'static [(&'static str, &'static str)];
/* no partitions, no expirer crash, plain depth-first */
const NARROW: Env = &[("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                      ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_SHORTEST", "0")];
const NARROW_W_R: Env = &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0"),
                          ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                          ("FSIO_MODEL_SHORTEST", "0")];

/* an NFS unlink (FSIO_MODEL_UNLINK) between two writers, narrow */
const UNLINK_WW: Env = &[("FSIO_MODEL_UNLINK", "1"), ("FSIO_MODEL_ROLES", "ww"),
                         ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_ZOMBIES", "0"),
                         ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                         ("FSIO_MODEL_RESENDS", "0")];

/* the locking design's §6.3 (2026-12-09):  gateway 1's write open holds a
 * write delegation, which an S3 PUT passes:  its build is from what it
 * joined (FSIO_MODEL_DELEG) */
const DELEG_WW: Env = &[("FSIO_MODEL_DELEG", "1"), ("FSIO_MODEL_ROLES", "ww"),
                        ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_ZOMBIES", "0"),
                        ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
                        ("FSIO_MODEL_RESENDS", "0")];

/* an NFS unlink beside creation:  a create after an unlink (§3.6) */
const UNLINK_CREATE_WW: Env = &[("FSIO_MODEL_UNLINK", "1"), ("FSIO_MODEL_CREATE", "1"),
                                ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "2"),
                                ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
                                ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")];

/* locks, no failure but lost replies */
const LOCKS_QUIET: Env = &[("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                           ("FSIO_MODEL_SHORTEST", "0")];

/* mandatory locks between two gateways, no failure */
const LOCKS_MANDATORY: Env = &[("FSIO_MODEL_LOCK_MANDATORY", "1"), ("FSIO_MODEL_ROLES", "11"),
                               ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
                               ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_SHORTEST", "0")];

type Check = (&'static str, Env, Env, bool);

/* R4 stage 3's skips:  gw1's clients NLM, a zombie that rearms against
 * two recoverers */

/* R4 round 15's:  writes in flight that no grace bounds */
const R4_LATE_SKIP: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "0"),
                            ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                            ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                            ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_LATE", "1")];
const R4_NLM_FAILOVER_FAILS_SKIP: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "0"),
                                    ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_LOCK_RESTART", "0"),
                                    ("FSIO_MODEL_EXPIRERS", "2"), ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
                                    ("FSIO_MODEL_PASSES", "1"), ("FSIO_MODEL_LOCK_FAILOVER", "1"),
                                    ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_NLM", "1"),
                                    ("FSIO_MODEL_LOCK_FAILS", "1")];
const R4_LATE_NLM_SKIP: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "0"),
                                ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                                ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                                ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_LATE", "1"),
                                ("FSIO_MODEL_R4_NLM", "1")];
/* the configurations the rewritten R4 model's walks caught its checks in
 * (2026-12-26) */
const R4_LATE_FAILOVER_SKIP: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_LOCK_OPS", "2"),
                                     ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_LOCK_RESTART", "0"),
                                     ("FSIO_MODEL_EXPIRERS", "2"), ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
                                     ("FSIO_MODEL_PASSES", "1"), ("FSIO_MODEL_R4", "1"),
                                     ("FSIO_MODEL_R4_LATE", "1"), ("FSIO_MODEL_LOCK_FAILOVER", "1")];
const R4_LATE_FAILS_SKIP: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_LOCK_OPS", "2"),
                                  ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0"),
                                  ("FSIO_MODEL_LOCK_RESTART", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                                  ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                                  ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_LATE", "1"),
                                  ("FSIO_MODEL_LOCK_FAILS", "1")];
const OPEN_MOVE: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_LOCK_OPS", "2"),
                         ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0"),
                         ("FSIO_MODEL_LOCK_RESTART", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                         ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                         ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_LOCK_FAILOVER", "1")];
const NLM_IDLE: Env = &[("FSIO_MODEL_ROLES", "1"), ("FSIO_MODEL_LOCK_KINDS", "n"),
                        ("FSIO_MODEL_LOCK_OPS", "1"), ("FSIO_MODEL_CRASHES", "0"),
                        ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_RESENDS", "0")];
const R4_LATE_NLM_FAILS_SKIP: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_LOCK_OPS", "2"),
                                      ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0"),
                                      ("FSIO_MODEL_LOCK_RESTART", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                                      ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                                      ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_LATE", "1"),
                                      ("FSIO_MODEL_R4_NLM", "1"), ("FSIO_MODEL_LOCK_FAILS", "1")];
/* and those whose checks it no longer shows, capped */
const R4_NLM_CRASH_CAPPED: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "1"),
                                   ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_LOCK_RESTART", "0"),
                                   ("FSIO_MODEL_EXPIRERS", "2"), ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
                                   ("FSIO_MODEL_PASSES", "1"), ("FSIO_MODEL_LOCK_FAILOVER", "1"),
                                   ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_NLM", "1"),
                                   ("FSIO_MODEL_SECONDS", "120")];
const R4_LATE_CAPPED: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "0"),
                              ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                              ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                              ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_LATE", "1"),
                              ("FSIO_MODEL_SECONDS", "120")];
const R4_LATE_NLM_CAPPED: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "0"),
                                  ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
                                  ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_PASSES", "1"),
                                  ("FSIO_MODEL_R4", "1"), ("FSIO_MODEL_R4_LATE", "1"),
                                  ("FSIO_MODEL_R4_NLM", "1"), ("FSIO_MODEL_SECONDS", "120")];

const REARM_SKIP: Env = &[("FSIO_MODEL_REARM", "1"), ("FSIO_MODEL_ROLES", "w"),
                          ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CRASHES", "0"),
                          ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")];

/* a skipped check expected not caught, searched for a while */
const CAPPED: Env = &[("FSIO_MODEL_SECONDS", "120")];

/* a writer's open reclaimed at another gateway, its window open (step 3a),
 * capped */
const RECLAIM_WRITER: Env = &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_ZOMBIES", "0"),
                                     ("FSIO_MODEL_RESENDS", "0"),
                                     ("FSIO_MODEL_LOCK_WRITERS", "1"),
                                     ("FSIO_MODEL_EXPIRERS", "2"),
                                     ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
                                     ("FSIO_MODEL_LOCK_FAILOVER", "1"),
                                     ("FSIO_MODEL_OPEN_RECORDS", "1"),
                                     ("FSIO_MODEL_SECONDS", "120")];

fn skip_table() -> Vec<Check> {
    let unv: Env = &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1")];
    let locks: Env = &[("FSIO_MODEL_LOCKS", "1"), ("FSIO_MODEL_LOCK_OPS", "1"),
                       ("FSIO_MODEL_ROLES", "21")];
    let ver: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "wr"),
                     ("FSIO_MODEL_S3_OPS", "1")];
    let null: Env = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                      ("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1")];
    let none: Env = &[];
    vec![
        ("W5_FINALIZE_RECHECKS_STATE", unv, none, true),
        /* 2026-12-25 held it subsumed by P8;  the skips tier's walks caught
         * it (2026-12-27):  without the takeover a zombie's publish lands
         * after the expirer took its hint.  Its vector re-enabled */
        ("W6_EXPIRE_TAKES_OVER_PUBLISH", unv, CAPPED, true),
        ("W3_FINALIZE_CREATES_TO_PUBLISHING", unv, none, true),
        ("W3_RESUMED_FINALIZE_TAKES_OVER", unv, none, true),
        ("W3_PUBLISHING_TO_RETIRES_FROM", unv,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_SHORTEST", "0")], true),
        ("W1_SHADOW_STORES_PSEUDO_MANIFEST", unv, none, true),
        /* since D6 a creation's shadow with nothing written (kept as a
         * vector) */
        ("CUR_SHADOW_SUPERSEDE", unv,
         &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CREATE", "1"),
           ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")], true),
        ("CUR_SHADOW_PUBLISH", unv, none, true),
        ("CUR_SHADOW_ABANDON", unv, none, true),
        ("W7_LEAVE_RETURNS_VERSION_READ", null, NARROW_W_R, true),
        ("W7_REBIND_WAITS_ON_PUBLISHING", ver, none, true),
        /* required since I4 (2026-11-19):  a handle learns it is counted
         * only when it gives up a read open, so a counted writer never
         * removes itself */
        ("W7_PUBLISH_COUNTS_READERS_ONLY", ver,
         &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_ZOMBIES", "0")],
         true),
        /* since invariant 18 (2026-12-24) the expirer's finalize of a
         * zombie's ready shadow waits until it is declared dead;  caught
         * again in a created name (step 3's S5, 2026-12-25:  the zombie
         * acts to its window's end) */
        ("V1_FINALIZE_REQUIRES_ABORTED_CLAIM", ver,
         &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "none"),
           ("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
           ("FSIO_MODEL_CREATE", "1")], true),
        ("W9_HINT_SPARES_WRITTEN_VERSION", ver, none, true),
        /* subsumed by recovery core 1.6, P8, as W6's (2026-12-25) */
        ("W9_HINT_WAITS_FOR_WRITER", ver, CAPPED, false),
        /* since the join/construct split (2026-12-01), expiry removes a dead
         * writer's open on a chunk set that is not a shadow, the published
         * one its completion left included:  skipped, nothing shows;  its
         * vector kept as a regression */
        ("V2_COMPLETE_REMOVES_DEAD_WRITERS", ver, none, false),
        ("V3_FINALIZER_HINTS_PLACEHOLDER", ver, &[("FSIO_MODEL_ROLES", "w")], true),
        /* 2026-12-25 held it subsumed by 1.1;  the skips tier's walks
         * caught it (2026-12-27):  the check carries P8's keeping of the
         * hint to the window's end.  Its vector re-enabled */
        ("V4_HINT_WAITS_FOR_GRACE", ver, CAPPED, true),
        /* whoever takes over aborts a zombie's claim at the declaration
         * (43a-1), the zombie still running */
        ("V4_PUBLISHER_KEEPS_HINT", null,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_SHORTEST", "0")], true),
        ("NULL_IS_HEAD", null, none, true),
        ("NULL_REMOVAL_RETIRES", null, none, true),
        ("PUBLISH_FOLLOWS_STATE", null, none, true),
        ("OPEN_HINT_BEFORE_JOIN", unv, none, true),
        ("OPEN_HINT_BEFORE_OCNT", ver, none, true),
        ("OPEN_HINT_HELD_UNTIL_RELEASED", unv, none, true),
        ("H1_FAILED_RELEASE_KEEPS_HINT", unv, none, true),
        ("H2_HINT_DROPPED_AFTER_GRACE", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0")], true),
        ("H3_PUBLISHER_HINTS_READERS", ver, NARROW_W_R, true),
        /* a gateway that both publishes and later reads its version */
        /* kept, though the hint before every ocnt_add (2026-11-20) now
         * covers its case:  skipped, nothing shows */
        ("I4_PUBLISHER_NOT_COUNTED", ver, &[("FSIO_MODEL_ROLES", "f")], false),
        /* a second read open after the publish its first open followed */
        ("HINT_BEFORE_EVERY_OCNT_ADD", ver,
         &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_REOPEN", "1"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0")], true),
        /* a live gateway's open that finds its version deleted */
        ("GONE_KEEPS_HINT_ONLY_IF_HELD", null,
         &[("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0")], true),
        ("H3_TRACKING_ONLY_IS_REMOVED", null,
         &[("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0")], false),
        ("H3_HINT_WAITS_FOR_LIVE_CLAIM", null, NARROW, true),
        ("H3_PUBLISH_HINT_REMOVES_READER_HINTS", null, NARROW, true),
        ("H3_PUBLISHER_CLEANUP_REMOVES_READER_HINTS", null,
         &[("FSIO_MODEL_PREFIX", "src/test/cls_rgw/fsio_vectors/h3-tracking-only.txt"),
           ("FSIO_MODEL_SHORTEST", "0")], true),
        ("W10_RELEASE_ONLY_WITH_LIVE_CLAIM", ver, none, true),
        ("W10_RELEASE_ABORTS_CLAIM_FIRST", ver, none, true),
        ("W15_CONSTRUCTOR_MAY_ABANDON", unv, none, true),
        /* round 26:  a writing gateway's reader follows its own shadow,
         * deferred by an S3 PUT -- versioned since D6 (2026-12-03), which
         * keeps an unversioned session with data written current */
        ("REBIND_TO_OWN_BINDING", ver,
         &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_RESENDS", "0"),
           ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0")], true),
        /* §3.4 step 4 (2026-12-03):  the drains no reply names, sent from
         * the header;  walks catch them, the search within its cap does
         * not (kept as vectors) */
        ("MULTI_DRAIN_HEADER_READ", unv, &[("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "2")], true),
        /* subsumed by recovery core 1.1 (step 3's S5, 2026-12-25):  the
         * expirer takes nothing of a gateway's until it is declared dead,
         * so no access of its is held before then;  skipped, nothing
         * shows.  Its vector disabled, capped */
        ("CLOSE_EINVAL_REREADS,R6_HELD_ACCESS", unv,
         &[("FSIO_MODEL_ROLES", "fff"), ("FSIO_MODEL_S3_OPS", "2"),
           ("FSIO_MODEL_SECONDS", "120")], false),
        /* D6 amended (2026-12-04):  an NFS unlink hides the name (kept as
         * vectors) */
        ("UNLINK_HIDES_NAME", unv, UNLINK_WW, true),
        ("UNLINKED_BUILD_NOT_CURRENT", unv, UNLINK_WW, true),
        /* §3.6 (2026-12-04):  the unlink marks the file's every earlier
         * generation (kept as a vector) */
        ("UNLINK_MARKS_GENERATIONS", unv, UNLINK_CREATE_WW, true),
        /* §3.6:  an NFS unlink of a creation not yet published (kept as a
         * vector) */
        ("UNLINK_REMOVES_HELD_NAME", unv, UNLINK_CREATE_WW, true),
        /* §4.7 rule 6 (2026-12-05):  a writer from before an NFS unlink
         * never rejoins the file a create made since */
        ("REJOIN_KEEPS_UNLINKED", unv, UNLINK_CREATE_WW, true),
        /* §4.7 rule 6 (2026-12-05), versioned:  a rejoin that would strand
         * the written session S1 (a) moved it into publishes it first
         * (kept as a vector) */
        ("REJOIN_PUBLISHES_FIRST", ver,
         &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_CREATE", "1"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0")], true),
        /* §3.5, D6:  a bound writer's first data write records its flags,
         * so an S3 PUT keeps a creation with a write as the view (kept as
         * a vector) */
        ("FIRST_WRITE_RECORDS_FLAGS", unv, UNLINK_CREATE_WW, true),
        /* Z22, §3.4 (2026-12-04):  a zombie's resent join after its head
         * was removed, then its construct naming the removed header's
         * chunk set;  each check alone fences it (their unit tests), and
         * sample walks caught the pair, the search within its cap does
         * not (kept as a vector) */
        ("HEAD_KEEPS_EXPIRED_SEQS,WRITER_BINDING_STAYS_IN_HEADER", unv,
         &[("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "2"), ("FSIO_MODEL_UNLINK", "1")],
         false),
        /* D4 (2026-12-04):  a create of a removed name begins a creation
         * (kept as a vector) */
        ("CREATE_OVER_REMOVED_NAME", unv,
         &[("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "2"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0")], true),
                /* C8 (b):  a writer closing while its session continues */
        ("LEAVE_KEEPS_CLOSING_WRITER", unv, &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0")], true),
        ("PUBLISH_DROPS_KEPT_READERS", unv, &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0")], true),
        /* S1 (a):  a moved writer, not told, reads what it joined */
        ("MOVED_WRITER_READS_JOINED", unv,
         &[("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_SIZES", "1")],
         true),
        /* the model's expirer clears only a dead constructor's shadow;  the
         * unit test detects it */
        ("A29_CLEAR_RECHECKS_CONSTRUCTOR", unv, NARROW, false),
        /* §3.7:  a versioned fenced finalize's resend returning a
         * conflict, its placeholder then deleted (kept as a vector) */
        ("FINALIZE_RESEND_RETURNS_TO", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
           ("FSIO_MODEL_DUP", "fsio_fenced_finalize")], true),
        /* §3.4:  fsio_forget's resend not reporting the drain its first
         * application started (kept as a vector) */
        /* §3.5:  a tag write between the publisher's read and its head
         * write */
        ("C1_PUBLISH_COMPARES_TAGS", unv,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1"), ("FSIO_MODEL_TAGS", "1"),
           ("FSIO_MODEL_RESENDS", "0")], true),
        /* 8i:  RGW's OLH begun on a created head;  skipped, the link
         * fails and the create is never published */
        ("OLH_BEGUN_ON_TRACKING_ONLY", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_CREATE", "1"),
           ("FSIO_MODEL_VSTART", "none"), ("FSIO_MODEL_RESENDS", "0")], true),
        /* shows only with the gateway's header read after a drain skipped
         * too (2026-12-04, §3.4 step 4;  kept as a vector) */
        ("FORGET_REPORTS_DRAIN_BY_STATE,MULTI_DRAIN_HEADER_READ", unv,
         &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_KEEP_TAIL", "1"),
           ("FSIO_MODEL_DUP", "fsio_forget")], true),
        /* §3, Z22:  a lost reply's resend dropping a hint a takeover
         * needs (kept as a vector) */
        ("LOST_REPLY_KEEPS_HINT", unv,
         &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "0"),
           ("FSIO_MODEL_LOST_REPLY", "1"), ("FSIO_MODEL_RESENDS", "0")], true),
        /* W14:  the model's writers have all left a publishing shadow, so
         * no call reaches it;  the unit and neorados tests cover it */
        ("W14_PUBLISHING_FREEZES_SIZE", unv,
         &[("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_SIZES", "1"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0")], false),
        /* a reader of a tail two writes share;  kept as a vector */
        ("SHARED_TAIL_AFTER_LAST_READER", unv, &[("FSIO_MODEL_ROLES", "f"), ("FSIO_MODEL_S3_OPS", "2"),
                                                 ("FSIO_MODEL_KEEP_TAIL", "1")], true),
        /* a reader of the head when S3 copies the object onto itself */
        ("A26_KEEP_TAIL_RECORDS_NO_MANIFEST", unv, &[("FSIO_MODEL_ROLES", "r"),
                                                     ("FSIO_MODEL_KEEP_TAIL", "1")], true),
        /* a reader of a version rewritten in place */
        ("A13_REWRITE_DEFERS", ver, &[("FSIO_MODEL_ROLES", "r")], true),
        /* a second read open between a publish's link and its publish
         * on the head (§3.1 step 4);  kept as a vector */
        ("JOIN_BINDS_LINKED_PUBLISH", ver, NARROW, false),
        /* Z22:  resends (FSIO_MODEL_RESENDS, on by default) */
        ("Z22_COUNTED_CALL_CHECKS_SEQ", unv,
         &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0")], true),
        /* since the join/construct split (2026-12-01), a writer's join
         * builds nothing:  resent after expiry and applied again, it only
         * binds the zombie to the published chunk set, which expiry removes
         * again;  no violation found by two 20M-state searches;  its vector
         * kept as a regression */
        ("Z22_EXPIRY_KEEPS_SEQ", unv,
         &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0")], false),
        /* subsumed by recovery core 1.1 (step 3's S5, 2026-12-25):  the
         * expirer takes nothing of a gateway's until it is declared dead,
         * past its grace too;  skipped, nothing shows.  Its vector
         * disabled, capped */
        ("Z22_ABANDON_WAITS_FOR_GRACE", unv,
         &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_SHORTEST", "0"),
           ("FSIO_MODEL_SECONDS", "120")],
         false),
        /* Z6:  the claim written back is caught as left over;  the
         * resolution's ID-tag test only with it, by its vector */
        ("Z6_INSTANCE_WRITE_DROPS_CLAIM", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0")], true),
        ("Z6_INSTANCE_WRITE_DROPS_CLAIM,Z6_RESOLUTION_TESTS_ID_TAG", ver, none, true),
        /* a cycle drawing new claims:  depth-first finds it */
        ("RESUME_REPLACES_CLAIM", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_SHORTEST", "0")],
         true),
        /* a livelock:  the livelock check is off under SHORTEST */
        ("RESUME_RESOLVES_CLAIM", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_SHORTEST", "0")],
         true),
        /* subsumed by recovery core 1.6, P7 (step 3's S5, 2026-12-25):  the
         * fenced finalize fences the zombie publisher's handle, so its
         * release is refused before this check.  Its vector disabled,
         * capped */
        ("W20_RELEASE_CHECKS_PUBLISHER", null,
         &[("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_SECONDS", "120")], false),
        /* stage 3 (2026-12-06):  the order key on one instance, the
         * keyed setid clear, no-target changes to the live sessions (kept
         * as vectors:  their searches reach past the cap) */
        ("V_ORDER_KEY_ON_ONE_INSTANCE", ver, V_ATTRS_WW, true),
        /* stage 3, the versioned publish (2026-12-06):  the link's
         * expectation, step 3a's naming the displaced version, the tag
         * kept by a rewrite, rule 2's window, the expirer's completion
         * computing (kept as vectors) */
        ("V_LINK_EXPECTS_CURRENT", ver, V_ATTRS_WW, true),
        ("V_DISPLACED_IS_EXPECTED", ver, V_ATTRS_WW, true),
        ("V_REWRITE_KEEPS_DISPLACED", ver, V_ATTRS_WW, true),
        ("V_BUSY_WHILE_DISPLACING", ver, V_ATTRS_WW, true),
        ("V_EXPIRER_COMPLETES_RETARGET", ver, V_ATTRS_WW_CRASH, true),
        /* the expirer clears the dead publisher's tag only after its
         * fenced finalize (a sample walk found it, 2026-12-07) */
        /* stage 4:  the overwrite's identity set once, so fsio_overwrite
         * needs no sequence number (kept as a vector) */
        ("OVERWRITE_WRITE_ONCE", unv,
         &[("FSIO_MODEL_OVERWRITE", "1"), ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "ww"),
           ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")], true),
        /* a finalize's new shadow with its session's entry (2026-12-30) */
        ("FINALIZE_KEEPS_SHADOW_ENTRY", unv,
         &[("FSIO_MODEL_OVERWRITE", "1"), ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "ww"),
           ("FSIO_MODEL_S3_OPS", "0"), ("FSIO_MODEL_CRASHES", "1"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0"), ("FSIO_MODEL_RESENDS", "0")], true),
        /* increment 6:  the versioned identity's read guarded, each
         * change tracked, in its instance calls' order */
        ("V_IDENTITY_SEQ_GUARD", ver, V_OVER_WW, true),
        ("V_IDENTITY_TRACKED", ver, V_OVER_WW, true),
        ("V_IDENTITY_TRACKED_IN_ORDER", ver, V_OVER_WW, true),
        /* as V1's:  caught again since step 3's S5 (2026-12-25) */
        ("V_EXPIRER_UNDISPLACES_AFTER_FINALIZE", ver,
         &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ATTRS", "1"),
           ("FSIO_MODEL_VSTART", "marker"), ("FSIO_MODEL_CREATE", "1"),
           ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1")], true),
        /* the joined-but-unconstructed writer keyed by its join (a walk
         * found it:  crashes and zombies) */
        ("V_JOIN_KEYS_UNCONSTRUCTED", ver,
         &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ATTRS", "1"),
           ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1")], true),
        ("V_SETID_CLEAR_BY_KEYS", ver, V_ATTRS_WW, true),
        ("V_NO_TARGET_TO_SESSIONS", ver,
         &[("FSIO_MODEL_VSTART", "marker"), ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_ATTRS", "1"),
           ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_EXPIRER_CRASHES", "0")], true),
        /* DECISIONS 2026-12-08:  (a') the removed null version's writer
         * builds from its leaf clone;  the key's last version's removal
         * strips a head holding FSIO state (both kept as vectors) */
        ("NULL_REMOVAL_BUILDS_FROM_CLONE", null,
         &[("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "2"),
           ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
           ("FSIO_MODEL_RESENDS", "0")], true),
        /* W42:  the null version's attributes, for the sessions built from
         * it, as it is removed or replaced */
        ("NULL_REPLACED_KEEPS_ATTRS", null, V_ATTRS_NULL_W, true),
        /* the locking design's §6.3 (2026-12-09):  a write-delegated
         * writer builds from the content it joined */
        ("DELEGATED_WRITER_KEEPS_GENERATION", unv, DELEG_WW, true),
        /* the locking design's §4 (semantic writes):  a waiting write's
         * request still blocked, and the sequenced call (LOCKF_OWN_ROWS
         * guards against a gateway no model plan makes:  the unit tests') */
        ("LOCKF_QUEUE_BLOCKED", locks, LOCKS_QUIET, true),
        ("LOCKF_SEQ", locks,
         &[("FSIO_MODEL_ROLES", "2"), ("FSIO_MODEL_LOCK_WINDOWS", "1"),
           ("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0")], true),
        /* the locking design's §6.2:  a mandatory lock told once earlier I/O
         * is done, and read by an open that finds a lock record */
        ("MANDATORY_CONFIRM_AFTER_IO", locks, LOCKS_MANDATORY, true),
        ("MANDATORY_OPEN_READS_LOCKS", locks, LOCKS_MANDATORY, true),
        /* and not told while a takeover has yet to fence a dead writer's
         * chunks (kept as a vector too) */
        ("MANDATORY_WAITS_FOR_FENCE", locks, none, true),
        /* semantic writes:  a grant from a stale copy is refused by the
         * ranges' re-check alone (kept as a vector too) */
        ("LOCKF_RANGE_RECHECK", locks, LOCKS_QUIET, true),
        /* R6 (C2):  a failed-over client's rebind after its window ended */
        ("LOCKF_REBIND_FINDS_DEAD", locks,
         &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_EXPIRERS", "2"),
           ("FSIO_MODEL_RECLAIM_WINDOWS", "1"), ("FSIO_MODEL_LOCK_FAILOVER", "1")], true),
        /* R6 (DECISIONS 2026-12-13):  an incarnation found though no pass
         * saw it listed (kept as a vector too) */
        ("INCARNATIONS_LISTED", locks,
         &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_ZOMBIES", "0"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
           ("FSIO_MODEL_PASSES", "1")], true),
        /* R4's live checks, its lock model rewritten to the recovery core
         * (2026-12-26:  no revocation, no generations, no carry;  the
         * checks of those removed with them).  Each kept as a vector,
         * re-recorded by a walk in the configuration below */
        ("R4_GRANT_UNDER_OPEN", locks, R4_LATE_FAILOVER_SKIP, true),
        /* not caught since a takeover waits for declared dead (2026-12-28):  an
         * incarnation declared dead never comes back, so none of its opens
         * is past what an expiry names;  walked, its vector disabled */
        ("R4_DROP_WAITS_FOR_NAMED", locks, R4_LATE_FAILOVER_SKIP, false),
        /* shown again since a lock write under way as its gateway loses contact
         * names its handle, as every one does (2026-12-30) */
        ("R4_DROP_AFTER_OPENS", locks, R4_LATE_NLM_FAILS_SKIP, true),
        ("R4_REARM_REJOINS", locks, R4_LATE_NLM_SKIP, true),
        /* since R1 (2026-12-28) a reclaim waits for its write's outcome, so
         * none is asked twice for a failed write:  not caught, walked;  the
         * rule stays, for a client that asks again all the same */
        ("RECLAIM_FINDS_OWN", locks, R4_NLM_FAILOVER_FAILS_SKIP, false),
        ("DOWNGRADE_ASKED_AGAIN", locks, none, true),
        ("LOCKS_END_WITH_LAST_OPEN", locks, none, true),
        /* not shown by the rewritten model (2026-12-26), each searched ten
         * minutes and walked in three configurations, capped:  ganesha
         * asking librgw (`lock_ask_always`, built) mattered where its own
         * list and the record disagreed, after a revocation;  the rows a
         * carry sent, and a drop waking its own waiters, by the same
         * cause.  The checks stand, in the code;  their vectors archived
         * (`archive/r4/vectors/`) */
        /* caught again by the skips tier's walks (2026-12-27):  a client
         * that comes back after its gateway's key went */
        ("R4_RECLAIM_ASKS_LIBRGW,R6_WINDOW_DECLARES", locks, R4_NLM_CRASH_CAPPED, true),
        ("R4_LOCK_ASKS_LIBRGW", locks, R4_NLM_CRASH_CAPPED, false),
        ("R4_SENT_ROWS_ARE_USED", locks, R4_LATE_CAPPED, false),
        ("R4_DROP_WAKES_ITS_OWN", locks, R4_LATE_NLM_CAPPED, false),
        /* R4 round 17, the session half's rearm (each kept as a vector) */
        /* subsumed (step 3's S5, 2026-12-26):  a peer finalizes only once
         * its writers are declared dead (invariant 18), takes nothing of a
         * presumed-dead gateway's (recovery core 1.1), and one declared dead
         * never rearms:  nothing a peer decided lands on a rearmed session.
         * Its search complete, not caught;  its vector disabled */
        ("R4_RESUME_NEW_HANDLE", REARM_SKIP, none, false),
        ("R4_WRITER_RESUMES", REARM_SKIP, none, true),
        ("R4_WRITER_JOINS_SAME_CONTENT", REARM_SKIP,
         &[("FSIO_MODEL_S3_OPS", "2"), ("FSIO_MODEL_UNLINK", "1")], true),
        /* R4 round 15, M1 and item 25:  an op that names an incarnation which
         * rearmed since.  Subsumed (recovery core 1.1, 2026-12-26):  a
         * presumed-dead gateway's opens are never expired, and one declared
         * dead never rearms, so nothing a peer decided lands on a rearmed
         * incarnation.  Searched to the state limit (20M states), not
         * caught;  their vectors disabled */
        ("LOCKF_WAITING_FOLLOWS_OPENS", locks, R4_LATE_SKIP, false),
        ("EXPIRE_NAMES_HANDLES", locks, R4_LATE_SKIP, false),
        /* R6's grace and termination (inflight/fsio-r6-close.md;  each kept
         * as a vector) */
        ("R6_HELD_ACCESS", locks, none, true),
        /* with the window's opening declaring its gateway dead (2026-12-29) one
         * back after it stops:  what these three guard is reached only with
         * that skipped too.  By itself it is not caught by the locks' runs;
         * R-13's, a reclaim before the old gateway's writes are shut out */
        ("R6_WINDOW_DECLARES", locks, R4_LATE_SKIP, false),
        ("R6_END_RECORDS_ACT,R6_WINDOW_DECLARES", locks, none, true),
        ("R6_ENDED_ADOPTED", locks, none, true),
        ("R6_WINDOW_IN_KEY", locks, none, true),
        ("R6_SUCCESSOR_DECLARES", locks, none, true),
        ("R6_OWN_EXPIRY_LAST", locks, none, true),
        ("OLH_CLEAR_STRIPS", null,
         &[("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "r"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_EXPIRER_CRASHES", "0"),
           ("FSIO_MODEL_RESENDS", "0")], true),
        /* the change value's pair and the construction race (2026-12-22,
         * N-6, N-7):  the recovery model's, kept as vectors */
        ("MULTIGW_GETATTR_HEAD_HOLDS", none, none, true),
        /* the attributes a gateway keeps (2026-12-29, D-1, D-12 to D-14):
         * kept as vectors */
        ("MULTIGW_GETATTR_WAITS_FOR_RECORD", none, none, true),
        ("MULTIGW_GETATTR_TAKES_NEWER", none, none, true),
        ("MULTIGW_WRITE_DROPS_ALIAS", none, none, true),
        ("MULTIGW_FINALIZED_HAS_NO_ALIAS", none, none, true),
        ("MULTIGW_LETS_GO_ITS_OWN", none, none, true),
        ("MULTIGW_ONE_ATTRS_READ", none, none, true),
        /* found by a long walk (2026-12-29, D-6):  kept as a vector */
        ("MULTIGW_LETS_GO_HELD_ONLY", none, none, true),
        /* a release refused by a fence (2026-12-29, D-11):  as a vector */
        ("MULTIGW_LET_GO_TRIED_AGAIN", none, none, true),
        /* two clients trying again for ever (2026-12-29, D-9):  as a vector */
        ("MULTIGW_OPEN_WITHOUT_DELEG", none, none, true),
        ("READY_HEAD_UNMOVED", none, none, true),
        /* the rename's hold and its guarded unlink (inflight/fsio-rename.md,
         * 2026-12-22):  kept as vectors */
        ("MULTIGW_JOIN_WAITS_FOR_HOLD", none, none, true),
        ("MULTIGW_RENAME_UNLINK_GUARDED", none, none, true),
        ("MULTIGW_RENAME_UNLINK_ID_TAG", none, none, true),
        ("MULTIGW_RENAME_READS_KEY", none, none, true),
        ("MULTIGW_RENAME_COPY_DST_ID_TAG", none, none, true),
        /* an NFS remove's tail tag (inflight/fsio-client-order.md R-3,
         * 2026-12-23):  kept as vectors */
        ("MULTIGW_REMOVE_TAIL_TAG", none, none, true),
        /* FSIO invariant 18, a missing gateway's ready shadow (2026-12-24):
         * kept as a vector */
        /* subsumed by recovery core 1.1 (step 3's S5, 2026-12-25):  the
         * expirer takes nothing of a gateway's until it is declared dead,
         * its ready shadows with the rest;  skipped, nothing shows.  Its
         * vector disabled, capped */
        ("READY_WAITS_FOR_DECLARED", unv,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "0"),
           ("FSIO_MODEL_SECONDS", "120")], false),
        /* step 3a (DECISIONS 2026-12-24):  a writer's open reclaim fences
         * the dead gateway's handles on the head.  Skipped, nothing shows:
         * a dead gateway's writer left unfenced holds the shadow only
         * until it is declared dead, when a finalize names it, and only a
         * gateway presumed dead that still calls shows the fence.  With
         * zombies and passes (step 3's S5) still not caught:  the lock
         * model's zombie writer sends nothing past the reclaim the fence
         * would refuse (the vector's reason);  the class's unit test is the
         * evidence.  Its vector disabled, capped */
        ("RECLAIM_FENCES", locks, RECLAIM_WRITER, false),
        /* and a call naming a fenced handle fails;  and (recovery core 1.6,
         * P7, step 3's S5) an expiry, an abandon or a fenced finalize fences
         * the handles whose opens it removes, a declared-dead incarnation's
         * whole (2026-12-26).  Caught by the invariant that a cleared handle
         * never holds an open again, with a zombie that reopens after an S3
         * PUT (2026-12-26;  the trace first found by injecting its start) */
        ("FENCED_HANDLE_REFUSED", unv,
         &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
           ("FSIO_MODEL_REOPEN", "1")], true),
        ("EXPIRY_FENCES", unv,
         &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
           ("FSIO_MODEL_REOPEN", "1")], true),
        /* P7 (DECISIONS 2026-12-27):  a publish or a discard fences a declared-dead
         * incarnation whose kept reader it drops.  Caught by the same
         * invariant, the trace the commit tier's ff-rearm walks found */
        ("DROP_FENCES_KEPT_READERS", unv,
         &[("FSIO_MODEL_REARM", "1"), ("FSIO_MODEL_ROLES", "ff"),
           ("FSIO_MODEL_S3_OPS", "1")], true),
        /* DECISIONS 2026-12-27:  the expirer takes over a zombie's
         * versioned publish, and clears its displacement tag, at its
         * window's end;  at grace, the zombie's link lands after the
         * takeover.  The trace the commit tier's v-attrs-w-zombie walks
         * found */
        /* DECISIONS 2026-12-27:  a completing publish accepts the publish
         * its caller's expiry took over (W6);  without it the expirer's
         * completion is refused and retried without end.  The trace the
         * harness's DeadPublishersPublishWaitsForItsWindow led to */
        /* P7 (DECISIONS 2026-12-27):  a completion fences a declared-dead
         * incarnation whose writer open it removes */
        ("COMPLETE_FENCES_WRITERS", ver, &[("FSIO_MODEL_ROLES", "f")], true),
        ("COMPLETE_TAKES_OWN_TAKEOVER", ver,
         &[("FSIO_MODEL_ROLES", "w"), ("FSIO_MODEL_S3_OPS", "1")], true),
        /* the reclaim's takeover and the open move (DECISIONS 2026-12-28), on
         * their own models:  each search is short */
        ("TAKEOVER_ABORTS_CLAIM", TAKEOVER,
         &[("FSIO_MODEL_TAKEOVER_VERSIONED", "1")], true),
        ("TAKEOVER_READS_AGAIN", TAKEOVER,
         &[("FSIO_MODEL_TAKEOVER_VERSIONED", "1")], true),
        ("TAKEOVER_KEEPS_HINT", TAKEOVER,
         &[("FSIO_MODEL_TAKEOVER_VERSIONED", "1")], true),
        ("TAKEOVER_REWRITE_ID_TAG", TAKEOVER,
         &[("FSIO_MODEL_TAKEOVER_VERSIONED", "1"), ("FSIO_MODEL_TAKEOVER_LOSSES", "0"),
           ("FSIO_MODEL_TAKEOVER_PUTS", "1"), ("FSIO_MODEL_TAKEOVER_ATTRS", "1")], true),
        /* a failed lock write (locking design §4.2, 2026-12-28):  its call
         * waits for the outcome (R1), kept as a vector.  The outcome found
         * before a rearm's take-up (P4) is not caught:  the take-up's new
         * handle keeps a late write from adding anything ((g3)), and the
         * call goes on waiting;  walked */
        ("LOCKF_CALL_WAITS", locks, none, true),
        ("LOCKF_CHECK_BEFORE_TAKE_UP", locks, R4_LATE_FAILS_SKIP, false),
        /* R4:  an unlock succeeds though its write's outcome is unknown, its
         * removal kept till done.  Not answered so, nothing here shows:  the
         * client is told less, never wrong;  walked */
        ("LOCKF_REMOVAL_KEPT", locks,
         &[("FSIO_MODEL_ROLES", "1"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_ZOMBIES", "0"), ("FSIO_MODEL_RESENDS", "0"),
           ("FSIO_MODEL_LOCK_RESTART", "0"), ("FSIO_MODEL_LOCK_OPS", "2"),
           ("FSIO_MODEL_LOCK_FAILS", "1")], true),
        ("LOCKF_REMOVAL_ANSWERED", locks, R4_LATE_FAILS_SKIP, false),
        ("LOCKF_DECIDES_FAILED_WRITE", locks, none, true),
        ("LOCKF_EMPTY_WRITE_FIRST", locks, none, true),
        /* the whole-file table against the open counts, a deny and a delegation */
        ("LOCKF_RECHECK", locks, none, true),
        ("LOCKF_UNLOCK_OVER_WOKEN", locks, none, true),
        ("LOCKF_UNLOCK_ENDS_TRYING", locks, none, true),
        ("SETATTRS_DELEGATED", locks, none, true),
        ("REMOVE_DELEGATED", locks, none, true),
        ("LOCKF_NO_DELEG_WHILE_HELD", locks, none, true),
        ("HELD_COUNTS_AT_ITS_OWN", locks, none, true),
        ("TAKE_UP_LEAVES_CLOSED_WRITER", locks, none, true),
        ("KEPT_LEAVE_SETTLES", locks, none, true),
        ("REARM_KEEPS_LOCKS", locks, none, true),
        ("HANDOFF_NAMES_ITS_SHADOW", locks, none, true),
        ("HELD_TAKEN_READS_LOCKS", locks, none, true),
        ("WINDOW_END_CLEARS_HELD", locks, none, true),
        ("DELEG_IS_AN_OPEN", locks, none, true),
        ("REOPEN_TRUNCATES_LAST", locks, none, true),
        ("DELEG_HERE_IS_AN_OPEN", locks, none, true),
        /* C4:  a delay, not a wrong answer:  the time to reclaim over, the old
         * gateway closes the file all the same;  walked */
        ("DELEG_MOVED_FREES_OPEN", locks, R4_LATE_FAILOVER_SKIP, false),
        ("NLM_TIMEOUT_ASKED_WHEN_WANTED", locks, none, true),
        ("RECALL_REMOVES_NOBODYS", locks, none, true),
        ("STAT_ANSWER_NOT_CACHED", locks, none, true),
        ("VIEW_READ_MOVES", locks, none, true),
        ("REOPEN_BOTH_OR_NEITHER", locks, none, true),
        ("RECLAIM_CONFIRMS_MANDATORY", locks, none, true),
        ("MANDATORY_TAKE_UP_READS_LOCKS", locks, none, true),
        ("DELEG_ONE_PER_CLIENT", locks, none, true),
        ("STAT_ASKS_HOLDER", locks, none, true),
        ("RECALL_COUNTS_GRANT", locks, none, true),
        ("RECALL_CHECKED_AT_REMOVAL", locks, none, true),
        ("RECALL_SPARES_HELD", locks, none, true),
        ("REMOVE_READS_DEAD_ROWS", locks, none, true),
        ("NLM_TIMEOUT_CHECKED_AT_RELEASE", locks, none, true),
        ("VIEW_AT_GRANT", locks, none, true),
        ("VIEW_AT_OPEN", locks, none, true),
        ("VIEW_BARRIER_AT_WAKE", locks, none, true),
        ("VIEW_BARRIER", locks, none, true),
        ("VIEW_READ_DISCARDED", locks, none, true),
        ("LOCKF_IO_OWN_VIEW", locks, none, true),
        ("MOVE_IGNORES_BROUGHT", locks, none, true),
        ("LOCKF_PENDING_ACROSS_LAPSE", locks, none, true),
        ("HOLD_OWNER_LOOKED_UP", locks, none, true),
        ("COUNT_OWNERS_LOOKED_UP", ver, none, true),
        ("RECLAIM_ANSWERED_ONCE_READ", locks, none, true),
        ("REMOVAL_FINDS_RECLAIMED", locks, none, true),
        ("IO_CHECKS_RECLAIMED", locks, none, true),
        ("LOCKF_DELEG_JUDGES_ADDED", locks, none, true),
        ("MOVE_NUMBER_KEPT", locks, none, true),
        ("LOCKS_END_WITH_PUBLISH", locks, none, true),
        /* F10:  a delay, not a wrong answer:  the re-check sends them anyway;
         * walked */
        ("LOCKF_REFUSED_SENDS_KEPT", locks, R4_LATE_FAILS_SKIP, false),
        /* the fence is checked only for a call that adds lock state
         * (2026-12-28).  Not caught:  no run here has a close made with a
         * fenced handle that removes and nothing else;  walked */
        ("LOCKF_FENCE_SPARES_REMOVALS", locks, R4_LATE_FAILOVER_SKIP, false),
        /* the open move:  a reclaimed open brings its locks;  more to move than
         * reserved, or a lock write crossing it, planned again (H-1);  the
         * gateway's waiters re-checked;  a reader's reclaim fences (C5) */
        ("MOVE_WITH_OPEN", locks, none, true),
        ("MOVE_RECHECKS_WAITERS", locks, none, true),
        ("MOVE_JOIN_DECIDES,R6_WINDOW_DECLARES", locks, none, true),
        /* a record outliving its window is not made by any run here */
        ("MOVE_RECORD_HOLDS_ACCESS", locks, R4_LATE_SKIP, false),
        ("MOVE_COUNTS_ROWS", locks, none, true),
        /* walked, not caught here:  a gateway's own calls land in the order
         * sent, and a late write of the old gateway's names a handle no
         * longer open ((g3));  the small model has both (OPENMOVE_*) */
        ("MOVE_LOW_ROW_STALE", locks, OPEN_MOVE, false),
        ("MOVE_FENCES_FOR_READER", locks, OPEN_MOVE, false),
        /* NLM (locking design §4.5):  its lock outlives the shared open;  its
         * unlock with nothing open grants nobody */
        ("NLM_OUTLIVES_OPEN", locks, NLM_IDLE, true),
        ("NLM_UNLOCK_ALONE", locks, none, true),
        /* recovery core 1.1, S1:  the rows of a gateway only presumed dead
         * stay, whoever could reclaim them */
        ("LOCKF_DROP_WAITS_FOR_DECLARED", locks,
         &[("FSIO_MODEL_ROLES", "11"), ("FSIO_MODEL_CRASHES", "0"),
           ("FSIO_MODEL_RESENDS", "0"), ("FSIO_MODEL_LOCK_OPS", "1"),
           ("FSIO_MODEL_EXPIRERS", "2"), ("FSIO_MODEL_RECLAIM_WINDOWS", "1"),
           ("FSIO_MODEL_PASSES", "1"), ("FSIO_MODEL_R4", "1"),
           ("FSIO_MODEL_LOCK_WINDOWS", "1"), ("FSIO_MODEL_LOCK_KEYLESS", "1")], true),
        ("OPENMOVE_MARK_STAYS", OPENMOVE, none, true),
        ("OPENMOVE_NUMBER_KEPT", OPENMOVE, none, true),
        ("OPENMOVE_COUNTS_LOCKS", OPENMOVE, none, true),
        ("OPENMOVE_FENCES", OPENMOVE,
         &[("FSIO_MODEL_OPENMOVE_OWNERS", "2")], true),
        ("OPENMOVE_LOW_ROW_STALE", OPENMOVE,
         &[("FSIO_MODEL_OPENMOVE_OPEN", "1")], true),
        ("OPENMOVE_ONE_CLIENT_ROW", OPENMOVE,
         &[("FSIO_MODEL_OPENMOVE_OPEN", "2")], true),
        ("OPENMOVE_IGNORES_BROUGHT", OPENMOVE,
         &[("FSIO_MODEL_OPENMOVE_OPEN", "1"), ("FSIO_MODEL_OPENMOVE_LOSSES", "2")], true),
        /* a fenced finalize that carries a live writer over, on the class's own
         * calls (2026-12-29) */
        ("FINALIZE_MOVES_WRITERS", FINALIZE_MOVE, none, true),
        ("MOVED_WRITER_NOT_PUBLISHED", FINALIZE_MOVE, none, true),
        ("MOVED_WRITER_CLOSE_WAITS", FINALIZE_MOVE, none, true),
        ("MOVED_WRITER_WAITS_FOR_READY", FINALIZE_MOVE, none, true),
        ("RECLONE_KEEPS_CUT", FINALIZE_MOVE, none, true),
        ("FINALIZE_BEFORE_RECLAIM", FINALIZE_MOVE, none, true),
        /* what a reader sees across it:  the one NFS view */
        ("READ_CHECKS_FENCE", FINALIZE_MOVE, &[("FSIO_MODEL_FINALIZE_MOVE_READER", "2")], true),
        ("MOVED_WRITER_HOLDS_OLD_SHADOW", FINALIZE_MOVE, &[("FSIO_MODEL_FINALIZE_MOVE_READER", "1")], true),
        ("FINALIZE_SESSION_IS_VIEW", FINALIZE_MOVE, &[("FSIO_MODEL_FINALIZE_MOVE_READER", "3")], true),
        /* an NLM client's reclaims at two gateways, on the class's own calls
         * (2026-12-29) */
        ("ATTR_CHANGE_DELEGATED", VCHANGE, none, true),
        ("ATTR_CHANGE_NO_DELEG", VCHANGE, none, true),
        ("ATTR_CHANGE_EXPIRED", VCHANGE, none, true),
        ("CHANGE_OWNER_LOOKED_UP", VCHANGE, &[("FSIO_MODEL_LATE_LEFT", "1")], true),
        ("LOCK_CALL_LOOKS_UP", LATE_OPEN, none, true),
        ("V_REMOVE_DELEGATED", VCHANGE, none, true),
        ("V_PENDING_NO_DELEG", VCHANGE, none, true),
        ("NLM_DEAD_FIRST", NLM_RECLAIM, none, true),
        ("NLM_LOOKS_AGAIN", NLM_RECLAIM, none, true),
        ("NLM_HELD_NOT_RELEASED", NLM_RECLAIM, none, true),
        ("LOCKF_TAKES_HELD_ONLY", NLM_RECLAIM, none, true),
        /* one client's reclaims at two gateways (2026-12-29) */
        ("MOVE_TAKEN_ELSEWHERE", OPENMOVE,
         &[("FSIO_MODEL_OPENMOVE_THIRD", "2")], true),
        /* its second gateway dead too, its delegation still at the first (D-15) */
        ("RECLAIM_OWN_DELEGATION", none, none, true),
        ("OPENMOVE_MATCHES_OWNER", OPENMOVE,
         &[("FSIO_MODEL_OPENMOVE_OWNERS", "2")], true),
    ]
}

/* each skip check:  replayed from its vector when it has one (a check
 * whose search is long), else searched */
fn skips(src: &Path) -> Vec<Run> {
    let vecs = read_vectors(src);
    skip_table()
        .iter()
        .flat_map(|(c, ..)| {
            let mine: Vec<Run> = vecs
                .iter()
                .filter(|v| v.skip.as_deref() == Some(*c))
                .map(|v| {
                    let mut r = vector_run(v);
                    let stem = v.path.file_stem().unwrap().to_string_lossy().to_string();
                    r.name = format!("skip-{c} ({stem})");
                    r
                })
                .collect();
            if mine.is_empty() { vec![skip_search(c)] } else { mine }
        })
        .collect()
}

/* the skip checks kept as vectors, replayed;  no search */
fn skip_vectors(src: &Path) -> Vec<Run> {
    let names: Vec<&str> = skip_table().iter().map(|(c, ..)| *c).collect();
    read_vectors(src)
        .iter()
        .filter(|v| v.skip.as_deref().map_or(false, |c| names.contains(&c)))
        .map(|v| {
            let mut r = vector_run(v);
            let stem = v.path.file_stem().unwrap().to_string_lossy().to_string();
            r.name = format!("skip-{} ({stem})", v.skip.as_deref().unwrap());
            r
        })
        .collect()
}

/* the walks' seed, the invocation's (main sets it) */
static SEED: std::sync::OnceLock<u64> = std::sync::OnceLock::new();

/* random walks for a minute in place of a search that does not finish in
 * minutes:  "not caught in N walks", never a capped search's partial
 * result (DECISIONS 2026-12-27) */
const SAMPLED_SECONDS: &str = "60";

fn sampled(r: &mut Run) {
    r.env.retain(|(k, _)| k != "FSIO_MODEL_SECONDS" && k != "FSIO_MODEL_WALKS" &&
                 k != "FSIO_MODEL_SEED");
    r.env.push(("FSIO_MODEL_WALKS".into(), WALKS.into()));
    r.env.push(("FSIO_MODEL_SECONDS".into(), SAMPLED_SECONDS.into()));
    r.env.push(("FSIO_MODEL_SEED".into(), SEED.get().copied().unwrap_or(1).to_string()));
}

fn skip_search(check: &str) -> Run {
    skips_search().into_iter().find(|r| r.name == format!("skip-{check}")).unwrap()
}

/* each skip check by search, vector or not */
fn skips_search() -> Vec<Run> {
    skip_table()
        .iter()
        .map(|(c, env, own, caught)| {
            let mut r = run(&format!("skip-{c}"), env);
            r.env.push(("FSIO_MODEL_SKIP_CHECK".into(), c.to_string()));
            if *caught {
                r.env.push(("FSIO_MODEL_SHORTEST".into(), "1".into()));
                r.env.push(("FSIO_MODEL_STOP_AT_FIRST".into(), "1".into()));
            }
            /* later settings replace earlier ones of the same name */
            for (k, v) in own.iter() {
                r.env.retain(|(ek, _)| ek != k);
                r.env.push((k.to_string(), v.to_string()));
            }
            /* a refinement, expected clean:  its search does not finish,
             * so it is sampled (DECISIONS 2026-12-27) */
            if !*caught {
                sampled(&mut r);
            }
            r.expect_violation = *caught;
            r
        })
        .collect()
}

const WALKS: &str = "200000";

fn walks(name: &str, env: &[(&str, &str)], seed: u64) -> Run {
    let mut r = run(name, env);
    r.env.push(("FSIO_MODEL_WALKS".into(), WALKS.into()));
    r.env.push(("FSIO_MODEL_SEED".into(), seed.to_string()));
    r
}

/* random walks over configurations beyond the exhaustive search;  a
 * distinct seed per run */
fn sample(seed: u64) -> Vec<Run> {
    let mut v = sample_calls(seed);
    let n = v.len() as u64;
    v.extend(sample_model(seed + n));
    let n = v.len() as u64;
    v.extend(shut_sample(seed + n));
    v
}

/* the recovery core's fencing (FSIO_MODEL_MULTIGW, fsio_model_multigw.h;
 * inflight/fsio-recovery-core.md, fsio-shut-model-findings.md), 2026-12-20:
 * a client moving between gateways, crashes, cut-offs and replacements,
 * share denies (DENY=1) and delegations (DENY=2), the change value
 * (CHANGE).  The searches here finish;  NFSv3 is in its vectors only, its
 * random runs meeting its accepted limits */
const SHUT: Env = &[("FSIO_MODEL_MULTIGW", "1"), ("FSIO_MODEL_MAX_DEPTH", "600")];

fn shut_run(name: &str, roles: &str, env: Env) -> Run {
    let mut r = run(name, SHUT);
    r.env.push(("FSIO_MODEL_ROLES".into(), roles.into()));
    r.env.extend(env.iter().map(|(k, v)| (k.to_string(), v.to_string())));
    r
}

fn shut_quick() -> Vec<Run> {
    const NONE: Env = &[("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "0")];
    const CRASH: Env = &[("FSIO_MODEL_CRASHES", "1"), ("FSIO_MODEL_ZOMBIES", "0")];
    const ZOMBIE: Env = &[("FSIO_MODEL_CRASHES", "0"), ("FSIO_MODEL_ZOMBIES", "1")];
    let configs: &[(&str, &str, &[Env])] = &[
        ("quick-multigw-10-m1", "10", &[NONE, &[("FSIO_MODEL_MULTIGW_MOVES", "1")]]),
        ("quick-multigw-10-m2", "10", &[NONE, &[("FSIO_MODEL_MULTIGW_MOVES", "2")]]),
        ("quick-multigw-10-m3", "10", &[NONE, &[("FSIO_MODEL_MULTIGW_MOVES", "3")]]),
        ("quick-multigw-10-m1-crash", "10", &[CRASH, &[("FSIO_MODEL_MULTIGW_MOVES", "1")]]),
        ("quick-multigw-11-m1", "11", &[NONE, &[("FSIO_MODEL_MULTIGW_MOVES", "1")]]),
        ("quick-multigw-1-replaced", "1", &[CRASH, &[("FSIO_MODEL_MULTIGW_MOVES", "0"),
                                                  ("FSIO_MODEL_MULTIGW_RESTARTS", "1")]]),
        ("quick-multigw-11-denies-m1", "11", &[NONE, &[("FSIO_MODEL_MULTIGW_DENY", "1"),
                                                    ("FSIO_MODEL_MULTIGW_MOVES", "1")]]),
        ("quick-multigw-2-denies-replaced", "2", &[CRASH, &[("FSIO_MODEL_MULTIGW_DENY", "1"),
                                                         ("FSIO_MODEL_MULTIGW_MOVES", "1"),
                                                         ("FSIO_MODEL_MULTIGW_RESTARTS", "1")]]),
        ("quick-multigw-11-delegs-crash", "11", &[CRASH, &[("FSIO_MODEL_MULTIGW_DENY", "2"),
                                                        ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        ("quick-multigw-1-change-writes", "1", &[NONE, &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                                      ("FSIO_MODEL_MULTIGW_WRITES", "2"),
                                                      ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        ("quick-multigw-2-change-attrs", "2", &[NONE, &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                                     ("FSIO_MODEL_MULTIGW_ATTRS", "2"),
                                                     ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        ("quick-multigw-11-change-attrs", "11", &[NONE, &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                                       ("FSIO_MODEL_MULTIGW_ATTRS", "1"),
                                                       ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        /* W4 row 1:  the shared-file cadence, beside a reader's GETATTRs */
        ("quick-multigw-11-change-timed", "11", &[NONE, &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                                       ("FSIO_MODEL_MULTIGW_WRITES", "2"),
                                                       ("FSIO_MODEL_MULTIGW_TIMED", "2"),
                                                       ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        /* a rename (inflight/fsio-rename.md):  its hold against a writer at
         * another gateway and an overwrite of its source, and a renamer
         * that crashes */
        ("quick-multigw-11-rename", "11", &[NONE, &[("FSIO_MODEL_MULTIGW_RENAME", "1"),
                                                 ("FSIO_MODEL_MULTIGW_RENAME_PUTS", "1"),
                                                 ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        ("quick-multigw-11-rename-crash", "11", &[CRASH, &[("FSIO_MODEL_MULTIGW_RENAME", "1"),
                                                       ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        /* a renamer cut off:  its late hold, copy and unlink */
        ("quick-multigw-11-rename-zombie", "11", &[ZOMBIE, &[("FSIO_MODEL_MULTIGW_RENAME", "1"),
                                                         ("FSIO_MODEL_MULTIGW_RENAME_PUTS", "1"),
                                                         ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        /* a renamer cut off, its client's rename retried at another
         * gateway and the destination then written:  the late copy's
         * write of the destination (2026-12-23, Q5) */
        ("quick-multigw-10-rename-retry", "10", &[ZOMBIE, &[("FSIO_MODEL_MULTIGW_RENAME", "2"),
                                                        ("FSIO_MODEL_MULTIGW_RENAME_DST", "1")]]),
        /* an NFS remove (inflight/fsio-client-order.md R-3):  beside a
         * publish and an S3 change in place, and a remover cut off */
        ("quick-multigw-11-remove", "11", &[NONE, &[("FSIO_MODEL_MULTIGW_REMOVE", "1"),
                                                 ("FSIO_MODEL_MULTIGW_S3_ATTRS", "1"),
                                                 ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
        ("quick-multigw-11-remove-zombie", "11", &[ZOMBIE, &[("FSIO_MODEL_MULTIGW_REMOVE", "1"),
                                                         ("FSIO_MODEL_MULTIGW_S3_ATTRS", "1"),
                                                         ("FSIO_MODEL_MULTIGW_MOVES", "0")]]),
    ];
    configs
        .iter()
        .map(|(name, roles, envs)| {
            let mut r = shut_run(name, roles, &[]);
            for e in *envs {
                r.env.extend(e.iter().map(|(k, v)| (k.to_string(), v.to_string())));
            }
            r
        })
        .collect()
}

/* two rules of the recovery on models of their own (DECISIONS 2026-12-28):  a
 * reclaim that finds the shadow being built or published
 * (fsio_model_takeover.h), and a client's locks moving with its reclaimed
 * open (fsio_model_openmove.h).  Every search finishes */
const TAKEOVER: Env = &[("FSIO_MODEL_TAKEOVER", "1"), ("FSIO_MODEL_MAX_DEPTH", "600")];
const FINALIZE_MOVE: Env = &[("FSIO_MODEL_FINALIZE_MOVE", "1"), ("FSIO_MODEL_MAX_DEPTH", "300")];
/* a versioned file's attribute change, and its remove, against a delegation
 * (R-11, 2026-12-29) */
const VCHANGE: Env = &[("FSIO_MODEL_VCHANGE", "1"), ("FSIO_MODEL_MAX_DEPTH", "300")];
/* a lock call that meets a dead gateway's late open (2026-12-30) */
const LATE_OPEN: Env = &[("FSIO_MODEL_LATE_OPEN", "1"), ("FSIO_MODEL_MAX_DEPTH", "300")];
const NLM_RECLAIM: Env = &[("FSIO_MODEL_NLM_RECLAIM", "1"), ("FSIO_MODEL_MAX_DEPTH", "300")];
const OPENMOVE: Env = &[("FSIO_MODEL_OPENMOVE", "1"), ("FSIO_MODEL_MAX_DEPTH", "600")];

fn small_quick() -> Vec<Run> {
    let configs: &[(&str, Env, Env)] = &[
        ("quick-takeover", TAKEOVER, &[("FSIO_MODEL_CRASHES", "2"),
                                       ("FSIO_MODEL_TAKEOVER_LOSSES", "2")]),
        ("quick-takeover-v", TAKEOVER, &[("FSIO_MODEL_TAKEOVER_VERSIONED", "1"),
                                         ("FSIO_MODEL_CRASHES", "2"),
                                         ("FSIO_MODEL_TAKEOVER_LOSSES", "2")]),
        ("quick-takeover-v-put", TAKEOVER, &[("FSIO_MODEL_TAKEOVER_VERSIONED", "1"),
                                             ("FSIO_MODEL_TAKEOVER_PUTS", "1"),
                                             ("FSIO_MODEL_TAKEOVER_ATTRS", "1")]),
        ("quick-openmove", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_OWNERS", "2"),
                                       ("FSIO_MODEL_OPENMOVE_LOSSES", "3")]),
        ("quick-openmove-open", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_OPEN", "1"),
                                            ("FSIO_MODEL_OPENMOVE_OWNERS", "2"),
                                            ("FSIO_MODEL_OPENMOVE_LOSSES", "2")]),
        ("quick-openmove-own", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_OPEN", "2"),
                                           ("FSIO_MODEL_OPENMOVE_OWNERS", "2"),
                                           ("FSIO_MODEL_OPENMOVE_LOSSES", "2")]),
        ("quick-openmove-third", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_OPEN", "1"),
                                             ("FSIO_MODEL_OPENMOVE_THIRD", "1"),
                                             ("FSIO_MODEL_OPENMOVE_LOCKS", "1")]),
        ("quick-finalize-move", FINALIZE_MOVE, &[]),
        ("quick-finalize-move-reader", FINALIZE_MOVE,
         &[("FSIO_MODEL_FINALIZE_MOVE_READER", "1"),
           ("FSIO_MODEL_FINALIZE_MOVE_CRASHES", "0")]),
        ("quick-finalize-move-other-reader", FINALIZE_MOVE,
         &[("FSIO_MODEL_FINALIZE_MOVE_READER", "2"),
           ("FSIO_MODEL_FINALIZE_MOVE_CRASHES", "0")]),
        ("quick-finalize-move-new-open", FINALIZE_MOVE,
         &[("FSIO_MODEL_FINALIZE_MOVE_READER", "3"),
           ("FSIO_MODEL_FINALIZE_MOVE_CRASHES", "0"),
           ("FSIO_MODEL_FINALIZE_MOVE_TIMEOUT", "0")]),
        ("quick-vchange", VCHANGE, &[("FSIO_MODEL_CRASHES", "2")]),
        ("quick-vchange-late-left", VCHANGE, &[("FSIO_MODEL_CRASHES", "2"),
                                               ("FSIO_MODEL_LATE_LEFT", "1")]),
        ("quick-late-open", LATE_OPEN, &[]),
        ("quick-late-open-writer", LATE_OPEN, &[("FSIO_MODEL_LATE_OPEN_WRITER", "1")]),
        ("quick-late-open-moves", LATE_OPEN, &[("FSIO_MODEL_LATE_OPEN_MOVES", "1")]),
        ("quick-late-open-moves-writer", LATE_OPEN, &[("FSIO_MODEL_LATE_OPEN_MOVES", "1"),
                                                      ("FSIO_MODEL_LATE_OPEN_WRITER", "1")]),
        ("quick-nlm-reclaim", NLM_RECLAIM, &[("FSIO_MODEL_NLM_MOVES", "3"),
                                             ("FSIO_MODEL_NLM_LOSSES", "2")]),
        ("quick-openmove-and-back", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_THIRD", "3")]),
        ("quick-openmove-elsewhere-lost", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_THIRD", "2"),
                                                      ("FSIO_MODEL_OPENMOVE_LOSSES", "2")]),
        ("quick-openmove-elsewhere", OPENMOVE, &[("FSIO_MODEL_OPENMOVE_OPEN", "1"),
                                                 ("FSIO_MODEL_OPENMOVE_THIRD", "2"),
                                                 ("FSIO_MODEL_OPENMOVE_LOCKS", "1")]),
    ];
    configs
        .iter()
        .map(|(name, base, env)| {
            let mut r = run(name, base);
            r.env.extend(env.iter().map(|(k, v)| (k.to_string(), v.to_string())));
            r
        })
        .collect()
}

fn shut_sample(seed: u64) -> Vec<Run> {
    const ALL: Env = &[("FSIO_MODEL_CRASHES", "1"), ("FSIO_MODEL_ZOMBIES", "1"),
                       ("FSIO_MODEL_MULTIGW_RESTARTS", "1"), ("FSIO_MODEL_MULTIGW_MOVES", "4"),
                       ("FSIO_MODEL_MULTIGW_WRITES", "2")];
    let configs: &[(&str, &str, Env)] = &[
        ("sample-multigw-100", "100", &[]),
        ("sample-multigw-110", "110", &[]),
        ("sample-multigw-11", "11", &[]),
        ("sample-multigw-2", "2", &[("FSIO_MODEL_MULTIGW_RESTARTS", "2")]),
        ("sample-multigw-11-denies", "11", &[("FSIO_MODEL_MULTIGW_DENY", "1")]),
        ("sample-multigw-110-denies", "110", &[("FSIO_MODEL_MULTIGW_DENY", "1")]),
        ("sample-multigw-11-delegs", "11", &[("FSIO_MODEL_MULTIGW_DENY", "2")]),
        ("sample-multigw-101-delegs", "101", &[("FSIO_MODEL_MULTIGW_DENY", "2")]),
        ("sample-multigw-11-change", "11", &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                          ("FSIO_MODEL_MULTIGW_ATTRS", "2")]),
        /* two clients of one gateway, and its records on their own cadence */
        ("sample-multigw-2-change", "2", &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                        ("FSIO_MODEL_MULTIGW_ATTRS", "2"),
                                        ("FSIO_MODEL_MULTIGW_TIMED", "2")]),
        ("sample-multigw-21-change", "21", &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                          ("FSIO_MODEL_MULTIGW_ATTRS", "2"),
                                          ("FSIO_MODEL_MULTIGW_TIMED", "2")]),
        ("sample-multigw-1-change", "1", &[("FSIO_MODEL_MULTIGW_CHANGE", "1"),
                                        ("FSIO_MODEL_MULTIGW_ATTRS", "2"),
                                        ("FSIO_MODEL_MULTIGW_RESTARTS", "2")]),
        ("sample-multigw-11-rename", "11", &[("FSIO_MODEL_MULTIGW_RENAME", "1"),
                                              ("FSIO_MODEL_MULTIGW_RENAME_PUTS", "1")]),
    ];
    configs
        .iter()
        .enumerate()
        .map(|(i, (name, roles, env))| {
            let mut r = shut_run(name, roles, ALL);
            r.env.extend(env.iter().map(|(k, v)| (k.to_string(), v.to_string())));
            r.env.push(("FSIO_MODEL_WALKS".into(), WALKS.into()));
            r.env.push(("FSIO_MODEL_SEED".into(), (seed + i as u64).to_string()));
            r
        })
        .collect()
}

/* what the cluster tier does not send:  fsio_overwrite, fsio_lockf, and
 * the model's own replies lost and calls applied twice */
fn sample_model(seed: u64) -> Vec<Run> {
    let configs: &[(&str, Env)] = &[
        ("sample-ww-deleg", &[("FSIO_MODEL_DELEG", "1"), ("FSIO_MODEL_ROLES", "ww"),
                              ("FSIO_MODEL_S3_OPS", "2")]),
        ("sample-wr-lost", &[("FSIO_MODEL_LOST_REPLY", "1"), ("FSIO_MODEL_ROLES", "wr"),
                             ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-w+w-sizes-lost", &[("FSIO_MODEL_LOST_REPLY", "1"), ("FSIO_MODEL_SIZES", "1"),
                                    ("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-w+r-reopen", &[("FSIO_MODEL_REOPEN", "1"), ("FSIO_MODEL_ROLES", "w+r"),
                                ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-w+r-keep-tail-dup", &[("FSIO_MODEL_DUP", "all"), ("FSIO_MODEL_KEEP_TAIL", "1"),
                                       ("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-ww-unlink-create", &[("FSIO_MODEL_UNLINK", "1"), ("FSIO_MODEL_CREATE", "1"),
                                      ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "2")]),
        ("sample-v-ww-create-none", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "none"),
                                      ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_ROLES", "ww"),
                                      ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-v-attrs-null", &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                                  ("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "ww"),
                                  ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-overwrite-ww-sizes", &[("FSIO_MODEL_OVERWRITE", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                        ("FSIO_MODEL_SIZES", "1"), ("FSIO_MODEL_ROLES", "ww"),
                                        ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-overwrite-v-ww", &[("FSIO_MODEL_OVERWRITE", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                    ("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_ROLES", "ww"),
                                    ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-overwrite-null", &[("FSIO_MODEL_OVERWRITE", "1"), ("FSIO_MODEL_ATTRS", "1"),
                                    ("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null"),
                                    ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-locks-3", &[("FSIO_MODEL_LOCKS", "1"), ("FSIO_MODEL_ROLES", "3"),
                             ("FSIO_MODEL_LOCK_OPS", "4"), ("FSIO_MODEL_LOCK_DELEGS", "1")]),
        ("sample-locks-22", &[("FSIO_MODEL_LOCKS", "1"), ("FSIO_MODEL_ROLES", "22"),
                              ("FSIO_MODEL_LOCK_OPS", "3"), ("FSIO_MODEL_LOCK_DELEGS", "1")]),
        ("sample-locks-22-windows", &[("FSIO_MODEL_LOCKS", "1"), ("FSIO_MODEL_ROLES", "22"),
                                      ("FSIO_MODEL_LOCK_OPS", "3"),
                                      ("FSIO_MODEL_LOCK_DELEGS", "1"),
                                      ("FSIO_MODEL_LOCK_WINDOWS", "1")]),
        ("sample-locks-22-mandatory", &[("FSIO_MODEL_LOCKS", "1"), ("FSIO_MODEL_ROLES", "22"),
                                        ("FSIO_MODEL_LOCK_OPS", "3"),
                                        ("FSIO_MODEL_LOCK_DELEGS", "1"),
                                        ("FSIO_MODEL_LOCK_MANDATORY", "1")]),
        ("sample-locks-211-mandatory-windows", &[("FSIO_MODEL_LOCKS", "1"),
                                                 ("FSIO_MODEL_ROLES", "211"),
                                                 ("FSIO_MODEL_LOCK_OPS", "2"),
                                                 ("FSIO_MODEL_LOCK_MANDATORY", "1"),
                                                 ("FSIO_MODEL_LOCK_WINDOWS", "1")]),
    ];
    configs
        .iter()
        .enumerate()
        .map(|(i, (name, env))| walks(name, env, seed + i as u64))
        .collect()
}

fn sample_calls(seed: u64) -> Vec<Run> {
    let v: &[(&str, &str)] = &[("FSIO_MODEL_VERSIONED", "1")];
    let n: &[(&str, &str)] = &[("FSIO_MODEL_VERSIONED", "1"), ("FSIO_MODEL_VSTART", "null")];
    let configs: Vec<(&str, Vec<(&str, &str)>)> = vec![
        ("sample-fff-2", vec![("FSIO_MODEL_ROLES", "fff"), ("FSIO_MODEL_S3_OPS", "2")]),
        ("sample-wr-2", vec![("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "2")]),
        ("sample-w+r+r-1", vec![("FSIO_MODEL_ROLES", "w+r+r"), ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-w+r,w-1", vec![("FSIO_MODEL_ROLES", "w+rw"), ("FSIO_MODEL_S3_OPS", "1")]),
        ("sample-v-wr-2", [v, &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "2")]].concat()),
        ("sample-v-w+r-1", [v, &[("FSIO_MODEL_ROLES", "w+r"), ("FSIO_MODEL_S3_OPS", "1")]].concat()),
        ("sample-v-www-1", [v, &[("FSIO_MODEL_ROLES", "www"), ("FSIO_MODEL_S3_OPS", "1")]].concat()),
        ("sample-null-wr-2", [n, &[("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "2")]].concat()),
        /* §3.3:  size reports and a truncate (FSIO_MODEL_SIZES) */
        ("sample-w+w-sizes", vec![("FSIO_MODEL_ROLES", "w+w"), ("FSIO_MODEL_S3_OPS", "1"),
                                  ("FSIO_MODEL_SIZES", "1")]),
        /* §3.1, Z24:  creation (FSIO_MODEL_CREATE);  last, so the seeds
         * before it stay as they were */
        ("sample-ww-create", vec![("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                                  ("FSIO_MODEL_CREATE", "1")]),
        /* §4.2, 8j:  the hand-off (FSIO_MODEL_HANDOFF) */
        ("sample-wr-handoff", vec![("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
                                   ("FSIO_MODEL_HANDOFF", "1")]),
        /* §3.5 item 4, 8h:  a refused close (FSIO_MODEL_DISCARD) */
        ("sample-wr-discard", vec![("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "1"),
                                   ("FSIO_MODEL_DISCARD", "1")]),
        /* §3.1 step 0, 8i:  creates over a delete marker */
        ("sample-v-ww-create-marker", [v, &[("FSIO_MODEL_VSTART", "marker"),
                                            ("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "1"),
                                            ("FSIO_MODEL_CREATE", "1")]].concat()),
        /* §3.5, §4.6:  the attributes (FSIO_MODEL_ATTRS);  last, so the
         * seeds before them stay as they were */
        ("sample-attrs-ff-3", vec![("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "3"),
                                   ("FSIO_MODEL_ATTRS", "1")]),
        ("sample-attrs-wr-3-tags", vec![("FSIO_MODEL_ROLES", "wr"), ("FSIO_MODEL_S3_OPS", "3"),
                                        ("FSIO_MODEL_TAGS", "1"), ("FSIO_MODEL_KEEP_TAIL", "1"),
                                        ("FSIO_MODEL_ATTRS", "1")]),
        ("sample-attrs-ww-create", vec![("FSIO_MODEL_ROLES", "ww"), ("FSIO_MODEL_S3_OPS", "2"),
                                        ("FSIO_MODEL_CREATE", "1"), ("FSIO_MODEL_ATTRS", "1")]),
        /* D6 amended:  an NFS unlink (FSIO_MODEL_UNLINK);  last, so the
         * seeds before it stay as they were */
        ("sample-ff-unlink", vec![("FSIO_MODEL_ROLES", "ff"), ("FSIO_MODEL_S3_OPS", "2"),
                                  ("FSIO_MODEL_UNLINK", "1")]),
        /* stage 3:  versioned rgw_file changes, over a replaced session
         * and over a delete marker's creations;  last, so the seeds before
         * them stay as they were */
        ("sample-v-attrs-ww-1", [v, &[("FSIO_MODEL_ATTRS", "1"), ("FSIO_MODEL_ROLES", "ww"),
                                      ("FSIO_MODEL_S3_OPS", "1")]].concat()),
        ("sample-v-attrs-ww-create-marker", [v, &[("FSIO_MODEL_ATTRS", "1"),
                                                  ("FSIO_MODEL_VSTART", "marker"),
                                                  ("FSIO_MODEL_CREATE", "1"),
                                                  ("FSIO_MODEL_ROLES", "ww"),
                                                  ("FSIO_MODEL_S3_OPS", "1")]].concat()),
    ];
    configs
        .iter()
        .enumerate()
        .map(|(i, (name, env))| walks(name, env, seed + i as u64))
        .collect()
}

/* sample_calls()'s configurations against the cluster:  each walk's
 * calls go to the OSD, so fewer walks, from fixed seeds */
const CLUSTER_WALKS: &str = "2000";

fn cluster() -> Vec<Run> {
    sample_calls(1)
        .into_iter()
        .map(|mut r| {
            r.name = r.name.replacen("sample-", "cluster-", 1);
            for (k, v) in r.env.iter_mut() {
                if k == "FSIO_MODEL_WALKS" {
                    *v = CLUSTER_WALKS.into();
                }
            }
            r.env.push(("FSIO_MODEL_CLUSTER".into(), "1".into()));
            r.sudo = true;
            r
        })
        .collect()
}

/* the live open2 checker's configurations (inflight/fsio-live-checker.md):
 * each walk drives librgw and S3 against the cluster */
const LIVE_WALKS: &str = "50";

fn live() -> Vec<Run> {
    let configs: &[(&str, Env)] = &[
        ("live-1k-2m", &[("FSIO_LIVE_KEYS", "1")]),
        ("live-1k-2m-s3", &[("FSIO_LIVE_KEYS", "1"), ("FSIO_LIVE_S3", "1")]),
        ("live-2k-2m", &[("FSIO_LIVE_KEYS", "2")]),
        ("live-1k-2m-create", &[("FSIO_LIVE_KEYS", "1"), ("FSIO_LIVE_CREATE", "1")]),
        /* G9 (D3, D4):  creates beside S3 removals;  last, so the seeds
         * before it stay as they were */
        ("live-1k-2m-create-s3", &[("FSIO_LIVE_KEYS", "1"), ("FSIO_LIVE_CREATE", "1"),
                                   ("FSIO_LIVE_S3", "1")]),
        /* stage 3 (2026-12-06):  a versioned key, S3 PUTs linking
         * versions;  last, so the seeds before it stay */
        ("live-1k-2m-v-s3", &[("FSIO_LIVE_KEYS", "1"), ("FSIO_LIVE_S3", "1"),
                              ("FSIO_LIVE_VERSIONED", "1")]),
    ];
    configs
        .iter()
        .enumerate()
        .map(|(i, (name, env))| {
            let mut r = run(name, env);
            r.env.push(("FSIO_LIVE_WALKS".into(), LIVE_WALKS.into()));
            r.env.push(("FSIO_LIVE_SEED".into(), (i + 1).to_string()));
            r.sudo = true;
            r.live = true;
            r
        })
        .collect()
}

/* the live checker's kept vectors:  each replayed as one walk, clean */
fn live_vectors(here: &Path) -> Vec<Run> {
    let dir = here.parent().unwrap().join("fsio").join("live_vectors");
    read_vectors_in(&dir)
        .iter()
        .map(|v| {
            let stem = v.path.file_stem().unwrap().to_string_lossy().to_string();
            let mut r = run(&format!("live-vector-{stem}"), &[]);
            r.env = v.env.clone();
            r.env.push(("FSIO_LIVE_PREFIX".into(), v.path.to_string_lossy().into()));
            r.sudo = true;
            r.live = true;
            r
        })
        .collect()
}

/* each skip check under random walks, on its shared configuration and
 * its own roles only (none of the narrowing the search needed):  how
 * many walks each takes to be caught, or that walks miss it */
fn sample_skips() -> Vec<Run> {
    skip_table()
        .iter()
        .filter(|(_, _, _, caught)| *caught)
        .map(|(c, env, own, _)| {
            let mut r = walks(&format!("sample-skip-{c}"), env, 1);
            for (k, v) in own.iter().filter(|(k, _)| *k == "FSIO_MODEL_ROLES") {
                r.env.retain(|(ek, _)| ek != k);
                r.env.push((k.to_string(), v.to_string()));
            }
            r.env.push(("FSIO_MODEL_SKIP_CHECK".into(), c.to_string()));
            r.env.push(("FSIO_MODEL_STOP_AT_FIRST".into(), "1".into()));
            r.expect_violation = true;
            r.measure = true;
            r
        })
        .collect()
}

/* the first violation's trace in a run's log, as a vector:  its
 * configuration in the header, the steps, the violation as a comment */
fn walk_vector(r: &Run, text: &str) -> Option<String> {
    let start = text.find("\n--- ")? + 1;
    let mut lines = text[start..].lines();
    let what = lines.next()?.trim_start_matches("--- ").to_string();
    let walk = text.lines().find(|l| l.contains("] walk ") && l.contains(" of seed "))
        .map(|l| l.trim_start_matches("[fsio-model] ").trim_end_matches(':').to_string())
        .unwrap_or_default();
    let env: Vec<String> = r.env.iter()
        .filter(|(k, _)| !matches!(k.as_str(), "FSIO_MODEL_WALKS" | "FSIO_MODEL_SEED" |
                                              "FSIO_LIVE_WALKS" | "FSIO_LIVE_SEED"))
        .map(|(k, v)| format!("{k}={v}"))
        .collect();
    let mut v = format!("# {what}\n# found by {}, {walk};  to keep it, name the\n\
                         # check whose absence it shows (# skip:) and copy it to\n\
                         # fsio_vectors/\n# replay: walk\n# env: {}\n",
                        r.name, env.join(" "));
    for l in lines {
        let Some(step) = l.strip_prefix("    ") else { break };
        if step.starts_with("=> ") {
            v.push_str(&format!("# {step}\n"));
        } else {
            v.push_str(step);
            v.push('\n');
        }
    }
    Some(v)
}

/* the summary line a run ends with:  "N states, M end states, K kinds of
 * violation" */
fn summary(out: &str) -> (Option<u64>, Option<u64>) {
    for line in out.lines().rev() {
        if let Some(i) = line.find(" states") {
            if line.contains("kinds of violation") {
                let states = line[..i].split_whitespace().next()
                    .and_then(|w| w.parse().ok());
                let kinds = line.split(", ").last()
                    .and_then(|t| t.split_whitespace().next())
                    .and_then(|w| w.parse().ok());
                return (states, kinds);
            }
        }
    }
    (None, None)
}

/* a line on stdout and in <out>/summary.log */
fn say(summary: &Mutex<std::fs::File>, line: &str) {
    println!("{line}");
    let _ = writeln!(summary.lock().unwrap(), "{line}");
}

/* <out>, registered:  the latest link replaced by a rename, so a reader
 * never finds it missing, and a line in INDEX */
fn register(out: &Path, started: &str) {
    let root = Path::new(RUNS_ROOT);
    let abs = std::fs::canonicalize(out).expect("the output directory");
    let tmp = root.join(format!(".latest.{}", std::process::id()));
    let _ = std::fs::remove_file(&tmp);
    if std::os::unix::fs::symlink(&abs, &tmp).is_ok() {
        let _ = std::fs::rename(&tmp, root.join("latest"));
    }
    let cwd = std::env::current_dir().map(|d| d.display().to_string()).unwrap_or_default();
    let cmd: Vec<String> = std::env::args().collect();
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true)
        .open(root.join("INDEX")) {
        let _ = writeln!(f, "{started}  {}  {cwd}  {}", abs.display(), cmd.join(" "));
    }
}

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    /* run from the worktree root:  the paths below are relative to it */
    let here = PathBuf::from("src/test/cls_rgw");
    let mut bin = PathBuf::from("build/bin/ceph_test_cls_rgw_fsio_model");
    let mut live_bin = PathBuf::from("build/bin/ceph_test_rgw_fsio_live");
    let mut out: Option<PathBuf> = None;
    let mut jobs = 8;               // a modest default;  --jobs N for more
    let mut seconds: Option<u64> = None;
    let mut only: Vec<String> = Vec::new();
    let mut seed: Option<u64> = None;
    let mut tiers = Vec::new();
    while !args.is_empty() {
        let a = args.remove(0);
        match a.as_str() {
            "--bin" => bin = PathBuf::from(args.remove(0)),
            "--live-bin" => live_bin = PathBuf::from(args.remove(0)),
            "--out" => out = Some(PathBuf::from(args.remove(0))),
            "--jobs" => jobs = args.remove(0).parse().expect("--jobs N"),
            "--seconds" => seconds = Some(args.remove(0).parse().expect("--seconds S")),
            "--seed" => seed = Some(args.remove(0).parse().expect("--seed S")),
            "--only" => only = args.remove(0).split(',').map(str::to_string).collect(),
            t => tiers.push(t.to_string()),
        }
    }
    if tiers.is_empty() {
        eprintln!("usage:  fsio_model_runs.rs [--bin PATH] [--live-bin PATH] [--out DIR] [--jobs N] [--seconds S] \
                   [--seed S] [--only NAME,...] smoke|quick|dev|commit|group|daily|vectors|skips|skips-search|sample|sample-skips|cluster|live ...");
        std::process::exit(2);
    }
    /* the walks:  a new seed each invocation, unless --seed */
    let seed = seed.unwrap_or_else(|| {
        std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH)
            .map_or(1, |d| d.as_secs())
    });
    let _ = SEED.set(seed);
    let mut runs = Vec::new();
    for t in &tiers {
        match t.as_str() {
            "smoke" => runs.extend(smoke()),
            "quick" => runs.extend(quick_tier(seed)),
            "dev" => runs.extend(dev(&here, seed)),
            "commit" => runs.extend(commit(&here, seed)),
            "group" => runs.extend(group(&here, seed)),
            "daily" => {
                runs.extend(quick_tier(seed));
                runs.extend(vectors(&here));
                runs.extend(skips(&here));
                runs.extend(sample(seed));
            }
            "daily-1" => runs.extend(quick_tier(seed)),
            "daily-2" => {
                runs.extend(skips(&here));
                runs.extend(vectors(&here));
                runs.extend(sample(seed));
            }
            "vectors" => runs.extend(vectors(&here)),
            "skips" => runs.extend(skips(&here)),
            "skips-search" => runs.extend(skips_search()),
            "sample" => runs.extend(sample(seed)),
            "sample-skips" => runs.extend(sample_skips()),
            "cluster" => runs.extend(cluster()),
            "live" => {
                runs.extend(live());
                runs.extend(live_vectors(&here));
            }
            other => {
                eprintln!("unknown tier {other}");
                std::process::exit(2);
            }
        }
    }
    if !only.is_empty() {
        runs.retain(|r| only.iter().any(|o| r.name.contains(o.as_str())));
    }
    let started = Command::new("date").arg("+%Y%m%d-%H%M%S").output().ok()
        .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
        .unwrap_or_default();
    let out = out.unwrap_or_else(|| {
        Path::new(RUNS_ROOT).join(format!("{started}-{}", tiers.join("+")))
    });
    std::fs::create_dir_all(RUNS_ROOT).expect("create the runs root");
    std::fs::create_dir_all(&out).expect("create the output directory");
    register(&out, &started);
    let summary_log = Arc::new(Mutex::new(
        std::fs::File::create(out.join("summary.log")).expect("create summary.log")));
    /* the cluster tier's runs take sudo -n:  one password, asked here */
    if runs.iter().any(|r| r.sudo) {
        if std::env::var("CEPH_CONF").is_err() {
            eprintln!("the cluster and live tiers need CEPH_CONF");
            std::process::exit(2);
        }
        let ok = Command::new("sudo").arg("-v").status().map(|s| s.success());
        if !matches!(ok, Ok(true)) {
            eprintln!("the cluster and live tiers need sudo");
            std::process::exit(2);
        }
    }
    let n = runs.len();
    say(&summary_log, &format!("{n} runs, {jobs} at a time;  logs in {}", out.display()));
    if tiers.iter().any(|t| matches!(t.as_str(),
                                     "dev" | "commit" | "group" | "daily" | "daily-2" | "sample")) {
        say(&summary_log, &format!("walks from seed {seed} (--seed {seed} repeats them)"));
    }
    let queue = Arc::new(Mutex::new(runs.into_iter().collect::<VecDeque<_>>()));
    let failed = Arc::new(Mutex::new(Vec::<String>::new()));
    let partial = Arc::new(Mutex::new(Vec::<String>::new()));
    let start = Instant::now();
    let mut workers = Vec::new();
    for _ in 0..jobs.min(n) {
        let queue = Arc::clone(&queue);
        let failed = Arc::clone(&failed);
        let partial = Arc::clone(&partial);
        let bin = bin.clone();
        let live_bin = live_bin.clone();
        let out = out.clone();
        let summary_log = Arc::clone(&summary_log);
        workers.push(std::thread::spawn(move || loop {
            let Some(r) = queue.lock().unwrap().pop_front() else { break };
            let t0 = Instant::now();
            /* a cluster run under sudo, its environment passed by env(1),
             * which sudo would otherwise reset */
            let mut env: Vec<(String, String)> = vec![
                ("FSIO_MODEL_LIMIT".into(), LIMIT.into()),
                ("FSIO_MODEL_PROGRESS".into(), "1000000".into()),
            ];
            if let Some(s) = seconds {
                env.push(("FSIO_MODEL_SECONDS".into(), s.to_string()));
            }
            env.extend(r.env.iter().cloned());
            let mut cmd = if r.sudo {
                let mut c = Command::new("sudo");
                c.args(["-n", "env"]);
                if let Ok(conf) = std::env::var("CEPH_CONF") {
                    c.arg(format!("CEPH_CONF={conf}"));
                }
                for k in ["FSIO_MODEL_POOL", "AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY", "CEPH_ARGS"] {
                    if let Ok(v) = std::env::var(k) {
                        c.arg(format!("{k}={v}"));
                    }
                }
                for (k, v) in &env {
                    c.arg(format!("{k}={v}"));
                }
                c.arg(if r.live { &live_bin } else { &bin });
                c
            } else {
                let mut c = Command::new(if r.live { &live_bin } else { &bin });
                c.envs(env.iter().map(|(k, v)| (k.as_str(), v.as_str())));
                c
            };
            cmd.stdin(Stdio::null());
            /* the log is written as the run goes, so a long run's
             * progress lines can be read while it runs */
            let log = out.join(format!("{}.log", r.name));
            let f = std::fs::File::create(&log).expect("create the log");
            cmd.stdout(f.try_clone().expect("the log")).stderr(f);
            /* not started:  no summary, so not as expected */
            if let Err(e) = cmd.status() {
                let _ = std::fs::write(&log, format!("not started:  {e}\n"));
            }
            let text = std::fs::read_to_string(&log).unwrap_or_default();
            let (states, kinds) = summary(&text);
            /* a vector whose steps no longer apply:  the model prints
             * "prefix step N ... is not available" */
            let stale = text.contains("is not available;  the actions are:");
            let capped = states.map_or(false, |s| s.to_string() == LIMIT) ||
                text.contains("time limit reached");
            let found = kinds.map_or(false, |k| k > 0);
            /* walks at their time are a sample, its result "not caught in N
             * walks";  only a search at its cap is partial (DECISIONS
             * 2026-12-27) */
            let walked_run = text.contains("sampled by");
            let verdict = match (r.expect_violation, found, capped) {
                (true, true, _) => "caught",
                (true, false, _) if r.measure => "missed (sampling)",
                (true, false, _) => "MISSED",
                (false, true, _) => "VIOLATION",
                (false, false, true) if walked_run => "clean (sampled)",
                (false, false, true) => "partial (cap)",
                (false, false, false) => "clean",
            };
            let verdict = if stale { "STALE VECTOR" } else { verdict };
            /* a walk's violation, saved as a vector:  promoting it to
             * fsio_vectors/ is a copy */
            if found && !r.expect_violation && text.contains("sampled by") {
                if let Some(v) = walk_vector(&r, &text) {
                    let _ = std::fs::write(out.join(format!("{}.vector.txt", r.name)), v);
                }
            }
            if matches!(verdict, "MISSED" | "VIOLATION" | "STALE VECTOR") || states.is_none() {
                failed.lock().unwrap().push(r.name.clone());
            } else if verdict == "partial (cap)" {
                partial.lock().unwrap().push(r.name.clone());
            }
            let walked = text.lines().rev()
                .find_map(|l| l.split("sampled by ").nth(1))
                .and_then(|t| t.split_whitespace().next())
                .map(|w| format!("{w} walks"));
            say(&summary_log, &format!("{:<56} {:>18}  {:>7.1}s  {}",
                     r.name,
                     walked.unwrap_or_else(|| format!(
                         "{} states", states.map_or("?".into(), |s| s.to_string()))),
                     t0.elapsed().as_secs_f64(),
                     if states.is_none() { "NO SUMMARY" } else { verdict }));
        }));
    }
    for w in workers {
        w.join().expect("a worker of this runner failed");
    }
    let failed = failed.lock().unwrap();
    let partial = partial.lock().unwrap();
    if !partial.is_empty() {
        say(&summary_log, &format!("{} partial, not finished:  {}", partial.len(),
                                   partial.join(", ")));
    }
    say(&summary_log, &format!("{} of {n} as expected, {:.1}s", n - failed.len(),
             start.elapsed().as_secs_f64()));
    let disabled: Vec<String> = read_all_vectors_in(&here.join("fsio_vectors"))
        .iter()
        .filter(|v| v.disabled.is_some())
        .map(|v| v.path.file_stem().unwrap().to_string_lossy().to_string())
        .collect();
    if !disabled.is_empty() {
        say(&summary_log, &format!("{} vectors disabled:  {}", disabled.len(),
                                   disabled.join(", ")));
    }
    if !failed.is_empty() {
        say(&summary_log, &format!("not as expected:  {}", failed.join(", ")));
        std::process::exit(1);
    }
}
