// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* A model checker for FSIO on RADOS's head protocol.  It explores every
 * interleaving of gateways (open, write, follow, close, publish, crash),
 * S3 PUT and DELETE, the FSIO expirer and GC over one head, applying the
 * shared transitions in cls/rgw/cls_rgw_fsio.cc, and checks:
 *   - no open reads storage that was collected;
 *   - the head's published content is never collected;
 *   - chunk-set ids are unique, and at most one entry is PUBLISHED at HEAD;
 *   - no shadow is published twice;
 *   - a shadow's manifest can be found when it is needed;
 *   - at the end:  nothing leaks, no FSIO state is left, and every
 *     acknowledged write was published;  no hint in the FSIO state index is left.
 * Storage is abstract:  a published object's tail is one object "C<n>", a
 * shadow's chunks one object "S<counter>", a record clone "R<counter>".
 * Each gateway hints what it holds state on, and the FSIO expirer
 * reaches a head or an instance head only through a dead incarnation's
 * hint, by §4.3's rule for its kind and target.  A gateway either
 * crashes (a true death, presumed at once) or is partitioned (presumed
 * dead, still running:  a zombie, which stops once its grace has
 * elapsed);  the FSIO expirer decides a fenced finalize from one read
 * and calls it in a later step.
 *
 * The environment bounds a run:  FSIO_MODEL_OVERWRITEWAYS, or FSIO_MODEL_ROLES
 * with one letter per gateway (f full, w writer only, r reader only),
 * "+" joining the next letter to the previous gateway as its second
 * handle on the head ("w+r":  one process, a writer FSIOObject and a
 * reader FSIOObject;  FSIO state is keyed by handle, design §2.7, Z4);
 * FSIO_MODEL_S3_OPS;  and switches, each 1 by default:
 * FSIO_MODEL_CRASHES, FSIO_MODEL_ZOMBIES, FSIO_MODEL_EXPIRER_CRASHES.
 * FSIO_MODEL_EXPIRERS=2 runs two FSIO expirers at once, the second's
 * actions "expirer2", and the lock recovery as two recoverers, each a
 * decision from a read then the write of what it planned
 * ("recoverer1 decides gw5 taken over", "recoverer1: gw5 taken over"):
 * recovery is overlap-tolerant (DECISIONS 2026-12-12).
 * FSIO_MODEL_RECLAIM_WINDOWS=1 runs R6's reclaim-window records (one per
 * dead incarnation:  opened by a recoverer, taken over by a successor,
 * adopted when its runner dies, ended by an asserted write);
 * FSIO_MODEL_LOCK_FAILOVER=1 with it lets a dead gateway's client fail
 * over to a live one outside grace and reclaim there, a range a write
 * (review C2), while the dead incarnation's window is open.
 * FSIO_MODEL_CREATE=1 starts with no head:  every write open is a
 * create, unchecked or exclusive, and checks what each returns, that a
 * read of a created name before its publish binds its ready shadow
 * (2026-11-25:  the name exists from its create), and that every
 * created name is published (§3.1 steps 0 and 1, Z24);  unversioned.
 * FSIO_MODEL_HANDOFF=1 lets a writer's publish fail and be handed off
 * (§4.2, 8j):  released, the uncompleted-publish hint, the hand-off
 * leave;  the FSIO expirer takes and publishes an uncompleted publish
 * whatever its gateway's liveness, or a later writer does;  unversioned.
 * With FSIO_MODEL_VERSIONED, FSIO_MODEL_CREATE makes a write open that
 * finds no current version a create (§3.1 step 0, 8i):  with
 * FSIO_MODEL_VSTART=none no head and no OLH, =marker a delete marker over
 * I1;  the publish's link, or an S3 versioned PUT or DELETE, begins the
 * OLH on a created head.
 * FSIO_MODEL_DISCARD=1 lets a writer's close be refused by policy (§3.5
 * item 4, 8h):  a discard leave, which retires the shadow if it was the
 * last writer, its acknowledged writes the administrator's to lose.
 * FSIO_MODEL_TAGS=1 gives the head object tags, which an S3 PUT sets and
 * tag writes change, and checks a publish keeps the tags it evaluated
 * (§3.5, C1), which are the head's while its content is the one the
 * shadow was built from, else that content's as of its replacement (A.1);
 * unversioned.
 * FSIO_MODEL_ATTRS=1 runs the attribute core (cls_rgw_fsio_attrs.h)
 * beside the head protocol, with the attribute oracle's State as ghost
 * state (src/test/fsio/fsio_attr_oracle.h):  writer joins, data writes
 * (privileged, or not), publishes, the fenced finalize, S3 PUT, DELETE,
 * tagging and the copy onto itself apply to both, each gateway may make
 * one rgw_file change (a chmod setting S_ISUID, or a chown), and the
 * head's attributes and every publish's must agree (§3.5, §4.6);  NFS
 * publishes as "nfs", S3 as "s3";  unversioned.
 * FSIO_MODEL_UNLINK=1 adds an NFS unlink beside the S3 DELETE (an S3
 * operation):  the same removal, which also hides the name until something
 * makes it again (D6 amended);  unversioned.
 * FSIO_MODEL_OVERWRITE=1, with FSIO_MODEL_ATTRS, the overwrite's identity
 * (stage 4, §4.6):  the published content has a size;  gateway 1's first
 * write overwrites it, every other's appends and then writes at 0, sending
 * fsio_overwrite, which it resends once;  a truncate below the size
 * overwrites too.  The current overwrite's identity must be the head's when the
 * session's first such call applied, set once;  unversioned.
 * FSIO_MODEL_REARM=1 lets a gateway presumed dead rearm once its grace has
 * elapsed, in place of stopping (DECISIONS 2026-12-16):  the process never
 * stopped, so its clients' opens are still good, and it takes them up again
 * one at a time, other actors between.  A writer that has written resumes
 * its session where its own shadow is still on the head, under a new
 * handle, or its open ends with an error;  a reader, and a writer that has
 * written nothing, joins the view.  A resumed writer writes again, and no
 * write may land without the writer's earlier ones.  The handles from
 * before stay presumed dead:  the model gives the rearmed gateway a new
 * incarnation number, where the code has the same one and an expiry names
 * the last handle it means;  unversioned, one handle a gateway.
 * FSIO_MODEL_LOCKS=1 explores byte-range locks instead (the locking
 * design's §4, §5, §7.2):  each gateway's clients open, lock, wait, unlock,
 * cancel and close, over a file of LOCK_BYTES bytes, through the engine's
 * plans (rgw_fsio_lockf.h) and fsio_lockf;  no data is written.  Every
 * gateway writes its own clients' locks (L5), planned from its cached
 * record -- its own rows exact -- with no version condition (semantic
 * writes):  a step for the plan, for each send, and for each read and plan
 * after a refused grant or a waiting write no longer blocked, so another
 * gateway acts between any two;  a conflict found in the cache is read
 * again before it is answered;  a call's reply may be lost
 * (FSIO_MODEL_RESENDS per gateway) and the call resent.  A write that
 * shrinks a lock wakes the gateways the record lists as waiting on
 * another's lock, a message arriving in a later step;  after a gateway's
 * death, a periodic re-check stands for the wake it owed.  Ghost state is
 * what each client was told.  FSIO_MODEL_ROLES gives the gateways, a digit
 * each, its clients ("21":  two on the first, one on the second);
 * FSIO_MODEL_LOCK_OPS (2) is each client's lock calls.
 * FSIO_MODEL_LOCK_WINDOWS=1 makes their owners [MS-FSA]'s, whose locks
 * stack, so that a write applied twice shows.  FSIO_MODEL_LOCK_DELEGS=1
 * lets a client also take a delegation, one of its lock calls, and return
 * it before it closes;  a write delegation only while no other client of
 * its gateway has the file open, the NFS server's check.
 * FSIO_MODEL_LOCK_MANDATORY=1 makes the locks mandatory (§6.2):  each client
 * also makes one write, admitted against its gateway's copy of the locks and
 * landing in a later step, even after its gateway's death, until a takeover
 * fences its chunks, a step after it removes its opens;  a lock is told to
 * its client once every gateway with the file open has confirmed it.  No
 * write may land on a byte whose conflicting lock its holder was told of.
 * Recovery and termination (§9, the plan's R, DECISIONS 2026-12-11):  a
 * dead gateway's rows stay in force until removed;  a zombie, once its
 * lease stops it, has revoked its clients' state.  A dead gateway's
 * takeover drops its delegations and waiting listing;  its window's end
 * drops the rest;  each a write naming it dead.  FSIO_MODEL_LOCK_RESTART
 * (1;  never with mandatory locks) lets a dead gateway restart as a new
 * incarnation in grace:  its clients reopen and reclaim what they were
 * told they hold, rebinding the dead rows into its own in one write, and
 * grace's end drops what was not reclaimed.  A client whose state is
 * dropped loses it.  Every run that ends must leave no lock record.
 * FSIO_MODEL_OPEN_RECORDS=1 (with a restart or reclaim windows, R6,
 * DECISIONS 2026-12-12 (B′)) gives each open a record, set after the open
 * and removed at its close by writes not waited on, lost with their
 * gateway:  an open it had at its gateway's death is reclaimed only where
 * its record is found, at an incarnation it may reclaim from, else
 * NO_GRACE;  the record retired, guarded, once the open is made (gone, the
 * window ended:  the open not kept);  a window's or grace's end drops the
 * dead incarnation's records, and a run that ends leaves none.
 * FSIO_MODEL_PASSES=1 (with reclaim windows, DECISIONS 2026-12-13) adds
 * the watcher listing and the expirer's passes over it:  a crashed
 * incarnation stays listed until its watch lapses, a restarted one is
 * listed again, and a recoverer acts only on an incarnation one of its
 * passes presumed dead (a full read on its first pass, on a listing
 * changed since its last, or on a key of fsio.incarnations neither
 * listed nor presumed).  Each incarnation adds its key as it starts;  a
 * dead one's window, opened even with nothing to reclaim, removes it at
 * its end, and a run that ends leaves no dead incarnation's key.  A
 * restarted gateway may die again, so one can start and die between two
 * passes (INCARNATIONS_LISTED skipped:  its state is never found).
 * FSIO_MODEL_LOCK_DENIES=1 lets a client open denying reads (§7.5), the
 * deny kept under its client's row:  another incarnation's open is then
 * refused;  a reclaim rebinds the deny before the client opens again.
 * Not with FSIO_MODEL_CLUSTER.
 * FSIO_MODEL_LOCK_WRITERS=1 lets a client open for writing too, its first
 * write made with its open:  a shadow, ready, published at its close, or
 * by a takeover's fenced finalize.  One session at a time, the model's
 * limit.  Not with R4, mandatory locks or lost replies.
 * FSIO_MODEL_MULTIGW=1 runs the recovery core's design on its own:
 * fsio_model_multigw.h;  FSIO_MODEL_REC=1 its recording of size, time and
 * truncates:  fsio_model_rec.h.
 * FSIO_MODEL_SKIP_CHECK names one check of the core to skip
 * (cls_rgw_fsio_check), to show the model finds its absence.
 * FSIO_MODEL_MAX_DEPTH (200) bounds a path:  one that reaches it is a
 * cycle drawing new ids, which no visited state ends, and is reported.
 * FSIO_MODEL_STOP_AT_FIRST=1 ends the run at its first violation, as a
 * skipped-check run needs.
 * FSIO_MODEL_VERSIONED=1 runs a versioned bucket (inflight/
 * fsio-model-versioned.md):  the head is the OLH, versions have
 * instance heads with open counts, a publish makes a new version.  The
 * publish follows §4.2 with its claim (placeholder, guarded instance
 * write, link, fsio_publish);  the expirer resolves a dead publisher by
 * the claim (abort and a versioned fenced finalize, or complete), and
 * applies §4.3's publish-hint rule to instance-head hints as written.
 * Versioning may be suspended and enabled again (an S3 operation each);
 * a suspended bucket writes the null version in place, on the head
 * (§2.5a).  FSIO_MODEL_VSTART=null starts with versioning just enabled
 * over content FSIO has open, the head holding the null version.
 * FSIO_MODEL_DUP names calls that are not sequence-numbered (a comma
 * list of method names, or all), each of whose applications is followed
 * at once by a second:  its first reply lost beyond the PG log's dup
 * window, the caller sees the second's (§3;  the plan's resends of the
 * calls that are not sequence-numbered).
 * FSIO_MODEL_R4_LATE=1 (with FSIO_MODEL_R4) lets a lock write under way
 * when its gateway is presumed dead or stops land at any later time:  no
 * grace bounds it (round 15, H2).
 * FSIO_MODEL_SHORTEST=1 searches by iterative deepening:  depth-first to
 * a bound raised one step at a time, so the first violation found has the
 * shortest trace;  for STOP_AT_FIRST and skipped-check runs.
 * FSIO_MODEL_LIMIT (2,000,000) caps the states a run visits;  a run
 * that reaches it is a partial sample;  FSIO_MODEL_SECONDS, if set, caps
 * its time the same way, for the search and the walks alike.
 * FSIO_MODEL_PROGRESS (100,000)
 * prints a progress line every that many states.  FSIO_MODEL_PREFIX
 * names a vector, one action name per line as traces print them ('#',
 * blank and "=>" lines skipped):  the search takes those actions in
 * order, then goes on from where they lead, or stops there with
 * FSIO_MODEL_PREFIX_ONLY=1.  fsio_vectors/ holds the vectors.
 * FSIO_MODEL_CLUSTER=1, with FSIO_MODEL_WALKS, also sends every core
 * call to a RADOS cluster (CEPH_CONF) as its CLS method, on a head in
 * FSIO_MODEL_POOL (fsio-model, created if absent), and compares the
 * object with the core after each (fsio_model_cluster.h);  not with the
 * search, which a cluster cannot follow, nor with
 * FSIO_MODEL_SKIP_CHECK, which changes only the core in this process. */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gtest/gtest.h>

#include "cls/rgw/cls_rgw_fsio.h"
#include "common/errno.h"
#include "common/split.h"
#include "fsio_model_cluster.h"
#include "fsio_attr_convert.h"

namespace {

namespace fsio = cls_rgw_fsio;
namespace oa = ::fsio::oracle;
using fid_t = cls_rgw_fsio_id;

/* FSIO state is keyed by handle (design §2.7, Z4).  Each gateway here
 * holds one FSIOObject per head, handle 1;  the FSIO expirer is handle 0 */
cls_rgw_fsio_handle xh(uint64_t inc) { return {inc, 0}; }

/* an incarnation's counts by chunk set, summed over its handles */
std::map<fid_t, cls_rgw_fsio_counts>
inc_chunk_sets(const cls_rgw_fsio_opens& o)
{
  std::map<fid_t, cls_rgw_fsio_counts> m;
  for (const auto& [hd, ho] : o.handles) {
    for (const auto& [cs, c] : ho.chunk_sets) {
      m[cs].readers += c.readers;
      m[cs].writers += c.writers;
    }
  }
  return m;
}

/* the open count as incarnations:  whether one holds it, and which do */
bool ocnt_holds(const cls_rgw_fsio_ocnt& n, uint64_t inc)
{
  return std::any_of(n.holders.begin(), n.holders.end(),
		     [inc](const cls_rgw_fsio_handle& c) {
		       return c.incarnation == inc;
		     });
}
boost::container::flat_set<uint64_t> ocnt_incs(const cls_rgw_fsio_ocnt& n)
{
  boost::container::flat_set<uint64_t> s;
  for (const auto& c : n.holders) {
    s.insert(c.incarnation);
  }
  return s;
}
using state = cls_rgw_fsio_cs_state;
using at = cls_rgw_fsio_manifest_at;

constexpr uint64_t EXPIRER = 100;

/* FSIO_MODEL_REARM:  rearmed under the handle it had (a check skipped) */
constexpr uint64_t REARM_SAME = 99;

std::string sname(const fid_t& id)
{
  return fmt::format("S{}.{}", id.nonce, id.counter);
}
std::string rname(const fid_t& r) { return fmt::format("R{}", r.counter); }

ceph::buffer::list tok_bl(const std::string& t)
{
  ceph::buffer::list bl;
  encode(t, bl);
  return bl;
}

std::string tok(const ceph::buffer::list& bl)
{
  if (bl.length() == 0) {
    return {};
  }
  std::string t;
  auto p = bl.cbegin();
  decode(t, p);
  return t;
}

struct LOpen {
  bool writer = false;
  fid_t cs;
  std::string storage;
  std::string instance;          // versioned:  the version it bound through
  /* §3.5:  its first data write's fsio_construct sent:  the build, or for
   * a writer bound to a shadow already (a creation's, a built session's)
   * the call that records the first write's flags alone */
  uint8_t first = 0;
  /* FSIO_MODEL_DELEG:  a writer holding a write delegation (the locking
   * design's §6.3), and ghost, the content it joined, which its build must
   * be from */
  uint8_t delegated = 0;
  std::string joined;
  uint8_t ended = 0;             // FSIO_MODEL_REARM:  to take up again
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(writer, bl); encode(cs, bl); encode(storage, bl);
    encode(instance, bl); encode(first, bl);
    encode(delegated, bl); encode(joined, bl);
    encode(ended, bl);
  }
};

/* a hint (§2.7):  cls_rgw_fsio_hint, its target by name rather than by
 * bucket and key;  one shard, since each hint is handled on its own */
enum class HintKind : uint8_t { OPEN = 1, PUBLISH = 2,
  UNCOMPLETED = 3 };		// an uncompleted publish (§4.3, 8j)
enum class HintTarget : uint8_t { HEAD = 1, INSTANCE_HEAD = 2 };
struct Hint {
  HintKind kind;
  HintTarget target;
  std::string instance;          // INSTANCE_HEAD:  "I2";  empty for HEAD
  uint64_t incarnation = 0;
  uint64_t handle = 0;           // which of its handles (design §2.7, Z4)
  std::optional<fid_t> r;        // PUBLISH on a HEAD:  the leaf clone
  auto operator<=>(const Hint&) const = default;
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(static_cast<uint8_t>(kind), bl); encode(static_cast<uint8_t>(target), bl);
    encode(instance, bl); encode(incarnation, bl); encode(handle, bl);
    encode(r, bl);
  }
};
Hint presence_head(const cls_rgw_fsio_handle& c)
{
  return Hint{HintKind::OPEN, HintTarget::HEAD, {}, c.incarnation, c.handle};
}
Hint presence_ih(const std::string& inst, const cls_rgw_fsio_handle& c)
{
  return Hint{HintKind::OPEN, HintTarget::INSTANCE_HEAD, inst,
	      c.incarnation, c.handle};
}
Hint publish_head(const cls_rgw_fsio_handle& c, const fid_t& r)
{
  return Hint{HintKind::PUBLISH, HintTarget::HEAD, {}, c.incarnation,
	      c.handle, r};
}
Hint publish_ih(const std::string& inst, const cls_rgw_fsio_handle& c)
{
  return Hint{HintKind::PUBLISH, HintTarget::INSTANCE_HEAD, inst,
	      c.incarnation, c.handle};
}
/* 8j:  keyed by the shadow, not an incarnation */
Hint uncompleted_hint(const fid_t& cs)
{
  return Hint{HintKind::UNCOMPLETED, HintTarget::HEAD, {}, 0, 0, cs};
}

enum Step : uint8_t { NONE, CONSTRUCT, PUBLISH_WRITE, PUBLISH_GC, DRAIN_SEND,
  PUBLISH_HINT, CONSTRUCT_LEAVE,
  /* versioned (stage A) */
  V_COUNT, V_JOIN, V_OCNT_SEND, V_PUB_READ, V_PUB_WRITE, V_PUB_LINK,
  V_PUB_PUBLISH,
  /* versioned (stage B):  the claim */
  V_PUB_HINT, V_PLACE, V_LEAVE, V_UNPLACE, V_PUB_UNHINT, V_PUB_CLEANUP,
  /* a publisher that cannot proceed (§4.2, W10) */
  V_REL_RELEASE,
  /* §3.4, S1 (a):  a writer that never constructed, the last of the
   * shadow its leave found:  released, then its publish with a claim */
  V_ADOPT_RELEASE,
  /* §4.7 rule 6:  a versioned writer's rejoin, after its count */
  V_REJOIN,
  /* a sequenced call's reply lost (§3, Z22):  the resend, then the reply
   * rebuilt from the head */
  LOST_LEAVE, LOST_JOIN, LOST_REBIND, LOST_TRUNC,
  /* §3.5, C1:  the publisher reads the tags it evaluates policy with */
  PUBLISH_READ,
  /* §4.2, 8j:  a publish that failed, handed off */
  HANDOFF_HINT, HANDOFF_LEAVE,
  /* stage 3 (vattrs, §4.2 step 3a):  the displacement tag, the attribute
   * computation (again after a retarget, rewriting the instance), the
   * retarget, the tag's removal after the publish */
  V_PUB_DISPLACE, V_PUB_ATTRS, V_PUB_RETARGET, V_PUB_UNDISPLACE };

/* a handle's latest sequenced call, as sent (§3, Z22):  resent with the
 * same sequence number, it models a reply lost past the PG log's dup
 * window and the op run again */
enum class Counted : uint8_t { JOIN, LEAVE, REBIND, TRUNCATE, CONSTRUCT,
  REJOIN };
struct Resend {
  Counted kind = Counted::JOIN;
  uint64_t seq = 0;
  bool writer = false;           // fsio_join, fsio_leave
  uint64_t nonce = 0;            // join
  fsio::expired_t expired;       // fsio_join, fsio_leave
  std::string instance;          // join, rejoin:  versioned
  fid_t cs, to;                  // leave, truncate:  cs;  rebind:  cs to `to`
  uint64_t size = 0;             // truncate
  std::optional<fsio::publish_intent> intent;   // leave
  bool kept = false;             // leave:  a closed writer's kept count
  uint32_t readers = 0;          // rejoin:  its readers on `to`
  bool privileged = true;        // construct
  std::optional<std::string> parent_lineage;   // construct, versioned
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(static_cast<uint8_t>(kind), bl); encode(writer, bl);   // seq:  the handle's
    encode(nonce, bl); encode(expired, bl); encode(instance, bl);
    encode(cs, bl); encode(to, bl); encode(size, bl); encode(kept, bl);
    encode(readers, bl); encode(privileged, bl); encode(parent_lineage, bl);
    encode(intent.has_value(), bl);
    if (intent) {
      encode(intent->instance, bl); encode(intent->token, bl);
      encode(intent->now_epoch, bl);
    }
  }
};

/* FSIO_MODEL_LOCKS:  the bytes looked at:  the bounded ranges end at 3, so
 * the last stands for all of a lock to end of file past them */
constexpr size_t LOCK_BYTES = 4;
/* one client of a gateway, one open and one lock owner */
using lock_bytes = std::array<uint8_t, LOCK_BYTES>;   // per byte:  0, or a lock_type
/* ghost, [MS-FSA]:  a lock call, or a queued request a write woke, whose
 * outcome its client was not told.  Its locks stack, each a whole range, so
 * only that lock is in doubt, or, an unlock's, those of its range */
struct LkDoubt {
  static constexpr uint8_t UNLOCK = 0;
  static constexpr uint8_t CLOSE = 0xff;
  uint64_t inc = 0;              // a woken request's:  its gateway, its id
  uint64_t id = 0;
  uint8_t type = UNLOCK;         // else the lock's
  rgw::fsio::lock_range range;
  auto operator<=>(const LkDoubt&) const = default;
};

struct LkClient {
  uint8_t open = 0;              // 0 not yet, 1 open, 2 closed
  uint8_t ops = 0;               // lock calls made
  fid_t cs;                      // its open's binding
  /* FSIO_MODEL_LOCK_WRITERS:  its open, or the one it is to reclaim, is for
   * writing */
  uint8_t writes = 0;
  /* ghost:  what it was told it holds;  the bytes whose outcome it was
   * not told (a call that failed after one of its sends applied) */
  lock_bytes told{};
  std::array<uint8_t, LOCK_BYTES> unknown{};
  /* ghost, where `unknown`:  what it holds whichever way its call went, the
   * weaker of what it held and what it asked for;  it relies on that */
  lock_bytes sure{};
  /* its gateway's:  in the range of an unanswered downgrade, whose client
   * asks again.  A kept-state carry takes what the record has there */
  lock_bytes asks_again{};
  /* ghost, [MS-FSA]:  the locks it was told it holds, one each */
  std::multiset<std::pair<uint8_t, rgw::fsio::lock_range>> stack;
  std::multiset<LkDoubt> doubt;  // `unknown` is the bytes these cover
  /* its queued requests:  id -> whether another gateway's lock blocked it */
  std::map<uint64_t, uint8_t> waiting;
  /* ghost:  the delegation it was told it holds, and whether it was not
   * told the outcome of its last change */
  uint8_t deleg = 0;
  uint8_t deleg_unknown = 0;
  /* FSIO_MODEL_LOCK_MANDATORY:  its one write of IO_RANGE:  0 not yet, 1
   * admitted, 2 landed or blocked */
  uint8_t io = 0;
  /* §9 (R1):  its gateway restarted:  what it was told it holds is to be
   * reclaimed from the dead incarnation's rows */
  uint8_t reclaim = 0;
  /* ghost (FSIO_MODEL_LOCK_DENIES):  the share deny its open was told it
   * holds, and whether its last change's outcome is unknown */
  uint8_t deny = 0;
  uint8_t deny_unknown = 0;
  /* R6 (DECISIONS 2026-12-12):  failed over from a dead gateway:  the
   * incarnation and index its dead rows are under (0 none);  `moved`,
   * the client left behind on the dead gateway, quiet from then on */
  uint64_t from_inc = 0;
  uint8_t from_ci = 0;
  uint8_t moved = 0;
  /* FSIO_MODEL_R4 with failover (round 15, M2):  `kept`, on the client a
   * zombie presumed dead still has in memory:  what the client believes it
   * holds until it hears of the revocation (NFSv4), or what its gateway
   * keeps for it, gone or not, for the kept-state carry (NLM).  `home_inc`,
   * `home_ci`, ghost, on the client failed over:  where it came from, for
   * good */
  lock_bytes kept{};
  uint64_t home_inc = 0;
  uint8_t home_ci = 0;
  /* ghost:  its gateway died with its state, so it asks for nothing more */
  uint8_t gone = 0;
  /* (R6) ranges whose reclaim it was not answered:  it reclaims again */
  lock_bytes retry{};
  /* (q1):  on the client gone, the ranges its gateway is being told to
   * forget, taken from it by a reclaim elsewhere */
  lock_bytes forget{};
  /* FSIO_MODEL_OPEN_RECORDS (R6, DECISIONS 2026-12-12 (B′)):  its open's
   * record in the state index, written not waited:  0 none, 1 its set in
   * flight, 2 landed, 3 its removal in flight, 4 set then removal in
   * flight.  `reopen_inc`, `reopen_ci`:  the dead incarnation and index
   * its open, open at that death, is to be reclaimed from (0 none);
   * `retire`:  its reclaimed open made, the record's guarded retire to
   * come */
  uint8_t rec = 0;
  uint64_t reopen_inc = 0;
  uint8_t reopen_ci = 0;
  uint8_t retire = 0;
  /* ghost, FSIO_MODEL_R6_REARM:  its open is from before its gateway's
   * rearm, or under a handle from then, which the head no longer has */
  uint8_t lapsed = 0;
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(lapsed, bl);
    encode(open, bl); encode(ops, bl); encode(cs, bl);
    encode(from_inc, bl); encode(from_ci, bl); encode(moved, bl);
    for (auto b : kept) encode(b, bl);
    encode(home_inc, bl); encode(home_ci, bl); encode(gone, bl);
    for (auto b : forget) encode(b, bl);
    for (auto b : retry) encode(b, bl);
    encode(rec, bl); encode(reopen_inc, bl); encode(reopen_ci, bl);
    encode(retire, bl); encode(writes, bl);
    for (auto b : told) encode(b, bl);
    for (auto b : unknown) encode(b, bl);
    for (auto b : sure) encode(b, bl);
    for (auto b : asks_again) encode(b, bl);
    encode(waiting, bl); encode(deleg, bl); encode(deleg_unknown, bl);
    encode(io, bl); encode(reclaim, bl); encode(deny, bl);
    encode(deny_unknown, bl);
    encode(static_cast<uint32_t>(doubt.size()), bl);
    for (const auto& d : doubt) {
      encode(d.inc, bl); encode(d.id, bl); encode(d.type, bl);
      encode(d.range, bl);
    }
    for (const auto& [t, r] : stack) {
      encode(t, bl); encode(r, bl);
    }
  }
};

/* a gateway's lock write in progress:  LockCoordinator::update()'s, under
 * its mutex, so one at a time */
enum class LkPhase : uint8_t { SEND = 1, REREAD = 2 };
struct LkWrite {
  LkPhase phase = LkPhase::SEND;
  size_t client = 0;
  std::string what;              // the call, for traces
  bool closes = false;           // the client's close
  /* the call's plan, from the record as read:  made again after an ESTALE */
  fu2::function<rgw::fsio::lock_plan(const rgw::fsio::lock_table&,
				     const rgw::fsio::lock_waits&) const> make;
  rgw::fsio::lock_plan plan;
  /* the call's own change to what its client holds:  a type over the
   * range, 0 an unlock */
  uint8_t type = 0;
  rgw::fsio::lock_range range;
  std::optional<uint8_t> deleg;  // a delegation call:  its type, 0 a return
  bool undoes = false;           // a mandatory lock not confirmed, taken out
  bool wakes = false;            // a wake's re-check of the waiting requests
  int8_t waiting = 0;            // cls_rgw_fsio_lockf_op's
  std::vector<cls_rgw_fsio_lockf_queue> queue;   // and its requests
  bool fresh = false;            // planned from a read made in this call
  bool nowait = false;           // a lock without WAIT:  a refusal answers it
  std::optional<rgw::fsio::lock_request> req;   // a lock call's request
  /* a mandatory grant's reply:  who had the file open as it applied (none:
   * a resend's reply, which does not list them) */
  std::optional<boost::container::flat_set<uint64_t>> opens_listed;
  uint8_t tries = 0;             // plans sent
  uint8_t applied = 0;           // ghost:  a send applied, its reply lost
  uint8_t doubted = 0;           // ghost, [MS-FSA]:  in its client's `doubt`
  /* §9 (R1):  a reclaim, rebinding a dead incarnation's rows, named in
   * `expired`, into its own */
  bool reclaims = false;
  std::optional<size_t> takes;   // (R6) the byte a failed-over reclaim moves
  boost::container::flat_set<uint64_t> expired;
  /* a write the coordinator sends as a release (update(..., true)):  the
   * deny rebind's (RadosFSIOObject::reclaim_deny), kept on a failure */
  bool releases = false;
  std::optional<uint8_t> share;  // a share deny's write:  the deny
  /* (k1), R4:  the failed releases it carries first (File::unreleased as
   * it was sent;  a resend sends the same) */
  std::vector<cls_rgw_fsio_lockf_delta> earlier;
};

/* FSIO_MODEL_LOCK_MANDATORY:  a lock written, its client not told until
 * every gateway with the file open confirms (confirm_mandatory()) */
struct LkConfirm {
  size_t client = 0;
  uint8_t type = 0;
  rgw::fsio::lock_range range;
  std::array<uint8_t, LOCK_BYTES> unknown{};   // the client's, before it
  bool own = false;              // this gateway's own I/O asked about
  bool listed = false;           // who has the file open, read
  boost::container::flat_set<uint64_t> ask;        // incarnations not yet told
  /* told:  its clients whose write was admitted before it read the locks */
  std::map<uint64_t, std::set<uint32_t>> owed;
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(static_cast<uint32_t>(client), bl); encode(type, bl);
    encode(range, bl);
    for (auto u : unknown) encode(u, bl);
    encode(own, bl); encode(listed, bl); encode(ask, bl); encode(owed, bl);
  }
};

/* FSIO_MODEL_R4_LATE:  an exec sent by an incarnation presumed dead, or
 * stopped, since:  a lock write, under the handle its call came through;
 * or the kept-state carry, which comes under no open (its clients as it
 * was sent, and its two generations) */
struct LkLate {
  uint64_t handle = 0;
  fsio::lockf_in in;
  bool carry = false;
  std::vector<LkClient> clients;
  uint32_t gen = 0, kept_gen = 0;
  /* a recoverer's fsio_expire of this incarnation's opens, decided from a
   * listing without it;  `handle`, the last it had then */
  bool expire = false;
};

struct Lk {
  std::vector<LkClient> clients;
  std::vector<LkLate> late;
  std::optional<LkConfirm> confirm;
  /* this gateway's copy of the mandatory locks;  none:  none known */
  std::optional<rgw::fsio::lock_table> copy;
  rgw::fsio::lock_waits waits;
  std::optional<LkWrite> write;
  /* its cached lock record:  none cached, or the record as last read or
   * written here (none:  absent) */
  bool cached = false;
  std::optional<cls_rgw_fsio_lockf> rec;
  uint8_t wake = 0;              // a wake sent here, not yet arrived
  /* the releasing writes' deltas the wakes carry (the narrow push), in
   * order;  `wake_bare`:  one carried none (a re-check), so it reads */
  std::vector<cls_rgw_fsio_lockf_delta> wake_deltas;
  uint8_t wake_bare = 0;
  uint64_t rows = 1;             // LockCoordinator::next_row_n
  uint64_t seq = 0;              // LockCoordinator::last_seq
  uint64_t next_id = 1;
  uint8_t lost = 0;              // replies lost
  /* §9 (R1):  restarted as a new incarnation:  its predecessors, and the
   * one whose rows its grace holds for reclaim (0 none) */
  std::vector<uint64_t> preds;
  uint64_t pred = 0;
  /* FSIO_MODEL_R4:  its live lock generation, and its predecessor's at
   * its restart (the rows grace holds are that generation's) */
  uint32_t gen = 0, pred_gen = 0;
  /* FSIO_MODEL_R4:  rearmed once already;  generations it revoked that no
   * window of its own covers yet (a listed recoverer's ENDED window kept,
   * or its rearm's, until a pass of its own), the highest of them */
  uint8_t rearmed = 0, revoked = 0;
  /* round 16 (FSIO_MODEL_R4_LATE):  its handle went from the head at its
   * rearm, and a file still open here, by an NLM owner's fd that nothing
   * reopens, keeps it (H2);  it revoked at its lease's deadline, listed
   * all along (K3a, M2) */
  uint8_t stale_handle = 0, deadline = 0;
  /* round 17:  a generation begun (its rearm, or its lease's deadline) and
   * its opens not yet taken up under a new handle:  it serves nothing */
  uint8_t take_up = 0;
  /* its own window's end, as the code has it (round 16's review, M2):  the
   * record read and its removal planned, then, others between, written */
  std::optional<cls_rgw_fsio_lockf_delta> own_end;
  uint32_t revoked_max = 0;
  /* FSIO_MODEL_R4 stage 2:  its node (the slot it started in;  a
   * successor beside a zombie shares it);  a successor started beside it
   * while it was a zombie;  the predecessor's rearms its successor read;
   * its grace end's step (0 the re-list and re-read, 1 declared_by to
   * write, 2 the drops, 3 the key's removal) (round 13, 3.4) */
  uint64_t node = 0;
  uint8_t beside = 0;
  uint32_t pred_rearms = 0;
  uint8_t grace_step = 0;
  /* stage 2 (b3, 2026-12-14):  its rearm in steps (0 none, 1 the
   * increment made, 2 its node's record read, not superseded) and the
   * increment's reply:  the key missing, or declared_by's writer;  a
   * successor's read of its predecessor's key still to come */
  uint8_t rearm_step = 0, rearm_nokey = 0;
  uint8_t lapses = 0;            // FSIO_MODEL_R6_REARM:  its presumptions
  uint64_t rearm_eb = 0;
  uint8_t start_read = 0;
  /* its grace end's bound:  the generation its re-read before declared_by
   * found (R4_ALL_GENS:  no key) */
  uint32_t grace_max = 0;
  /* stage 3 (K2c):  a revocation kept its NLM clients' granted locks,
   * under the revoked generation `nlm_locks_kept_gen`, for the kept-state
   * carry (or their release) */
  uint8_t nlm_locks_kept_at_revocation = 0;
  uint32_t nlm_locks_kept_gen = 0;
  /* FSIO_MODEL_R4 (b3):  stopped at a pass of its own with a lock write
   * under way, which no grace drained:  its exec may still land (round
   * 13's review, M1) */
  uint8_t stopped_mid_write = 0;
  /* ghost:  a shrinking write landed without the WAKE it would have sent
   * it (its gateway died, or the write failed):  the periodic re-check's */
  uint8_t wake_lost = 0;
  /* FSIO_MODEL_LOCK_FAILS:  File::unreleased, a failed release's removals
   * and unlocks, each retried by the re-check as a write of its own;
   * failures made */
  std::vector<cls_rgw_fsio_lockf_delta> unreleased;
  /* File::unreleased_expired:  their `expired`, sent with them */
  boost::container::flat_set<uint64_t> unreleased_expired;
  /* ghost:  the dead incarnations whose grace-end drop is among them
   * (not a deny rebind's removal) */
  std::map<uint64_t, uint32_t> kept_drops;   // and each one's bound
  uint8_t fails = 0;
  void encode(ceph::buffer::list& bl) const;
};

struct Gw {
  uint64_t inc = 0;
  uint64_t handle = 1;           // its FSIOObject on the head:  a second shares inc (Z4)
  char role = 'f';               // f full, w writer only, r reader only
  bool alive = true;
  std::vector<LOpen> opens;
  uint8_t did_read = 0, did_write = 0, did_io = 0, did_follow = 0,
    did_crash = 0, did_reopen = 0;
  std::string read_tok;          // the content the first read open bound:
				 // its token, or versioned its instance
  uint8_t zombie = 0;            // presumed dead, still running
  Step step = NONE;
  fid_t step_cs;
  fid_t step_r;
  bool step_born = false;
  std::optional<fid_t> step_drained;
  std::string step_tags;         // PUBLISH_READ:  the tags it evaluated (C1)
  uint8_t did_handoff = 0;       // 8j:  one failed publish handed off
  uint8_t did_setattr = 0;       // FSIO_MODEL_ATTRS:  its rgw_file change
  /* stage 3 (vattrs):  its rgw_file change made on the instance head, the
   * OLH head's call still to send (§3.9) */
  std::optional<cls_rgw_fsio_setattrs_op> polh;
  uint8_t owe_head_hint = 0;     // OPEN_HINT_BEFORE_JOIN skipped:  to add
  uint8_t release_failed = 0;    // a release call failed:  keeps its hint (H1)
  std::string owe_ih_hint;       // OPEN_HINT_BEFORE_OCNT skipped:  to add
  uint8_t did_trunc = 0;		// FSIO_MODEL_SIZES:  its one truncate
  /* FSIO_MODEL_LOST_REPLY:  the lost call's number and role */
  uint64_t lost_seq = 0;
  uint8_t lost_writer = 0, did_lose = 0;
  uint8_t lost_check = 0;        // after the work handed back:  the hint (Z22)
  /* §4.1, C8 (b):  the shadow it closed a write on while the session
   * continued, and the reader binding its leave kept there (its reply) */
  std::optional<fid_t> closed_on, kept;
  uint64_t lost_nonce = 0;       // a lost fsio_join's nonce
  uint8_t did_lose_join = 0;
  fid_t lost_to;                 // a lost fsio_rebind's target
  uint8_t did_lose_rebind = 0, did_lose_trunc = 0;
  /* stage 3 (vattrs, §4.2):  the version its publish displaces ("" none),
   * the OLH entry's current version step 3a read with it (the link's
   * expectation;  "" a delete marker), the attributes it computed, its
   * retargets;  a change's client resend after BUSY, and its re-writes
   * onto a version made current since (§3.9 step 5) */
  std::string pub_displaced;
  std::optional<std::string> pub_expect;
  std::optional<cls_rgw_fsio_attrs> pub_attrs;
  uint8_t pub_retargets = 0, setattr_resent = 0, rewrites = 0;
  oa::Time pub_now = 0;           // the publish's time, its attributes'
  uint8_t did_rejoin = 0;        // §4.7 rule 6:  its unwritten writer moved
  uint8_t rejoining = 0;         // versioned:  V_COUNT is the rejoin's
  /* versioned */
  std::string pending;           // the instance an open in progress read
  bool pending_writer = false;
  uint8_t pending_create = 0;    // 8i:  0 none, 1 unchecked, 2 exclusive
  std::set<std::string> counted; // instances whose open count holds it (§2.5)
  std::string step_inst;         // V_OCNT_SEND:  that instance
  std::string pub_instance;      // the publish's new version
  std::string pub_token;         // its claim (§4.2 step 1)
  boost::container::flat_set<cls_rgw_fsio_handle> pub_incs;   // the handles it read (§4.2 step 3)
  uint64_t pub_epoch = 0;
  bool pub_began_suspended = false;  // the bucket's state when the publish began
  uint8_t released = 0;          // released once:  a bound, else release and
				 // retry would cycle, each drawing a new instance
  uint8_t pub_retry = 0;         // released:  publishes again after the cleanup
  uint64_t seq = 0;              // its sequenced calls' sequence (Z22)
  std::optional<Resend> resend;  // its latest sequenced call
  uint8_t resent = 0;            // resends made
  /* ghost:  it held a write open when an NFS unlink came (§3.6):  its
   * session is the unlinked file's, deferred, never the name's view */
  uint8_t pre_unlink = 0;
  std::vector<fid_t> owe_drains; // drains it owes (§3.4)
  uint8_t owe_reread = 0;        // the header read after a drain (§3.4)
  /* FSIO_MODEL_OVERWRITE:  its later write below the parent's size sent
   * fsio_overwrite (1), and its resend landed (2) */
  uint8_t did_over = 0;
  fid_t over_cs;
  /* FSIO_MODEL_OVERWRITE, versioned:  its read of the joined version's
   * identity, its mtime and the OLH header's identity_seq, before the
   * construct that passes them */
  uint8_t did_vread = 0;
  std::string vread_inst;	// the version it read:  only its own construct uses it
  cls_rgw_fsio_identity vread_ident;
  std::optional<uint64_t> vread_seq;
  ceph::real_time vread_mtime;
  /* FSIO_MODEL_REARM:  rearmed, from that incarnation (0 not);  the shadow
   * its last acknowledged write went to;  a resume's reply lost */
  uint64_t rearmed_from = 0;
  std::string wrote;
  uint8_t did_lose_resume = 0, take_up = 0;
  std::optional<Lk> lk;          // FSIO_MODEL_LOCKS
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(inc, bl); encode(handle, bl); encode(alive, bl);
    encode(did_over, bl); encode(over_cs, bl);
    encode(did_vread, bl); encode(vread_inst, bl); encode(vread_ident, bl);
    encode(vread_seq, bl);
    encode(vread_mtime, bl);
    encode(static_cast<uint32_t>(opens.size()), bl);
    for (auto& o : opens) o.encode(bl);
    encode(did_read, bl); encode(did_write, bl); encode(did_io, bl);
    encode(did_follow, bl); encode(did_crash, bl); encode(zombie, bl);
    encode(did_reopen, bl); encode(read_tok, bl);
    encode(did_trunc, bl);
    encode(lost_seq, bl); encode(lost_writer, bl); encode(did_lose, bl);
    encode(lost_check, bl); encode(lost_nonce, bl); encode(did_lose_join, bl);
    encode(closed_on, bl); encode(kept, bl);
    encode(lost_to, bl); encode(did_lose_rebind, bl); encode(did_lose_trunc, bl);
    encode(static_cast<uint8_t>(step), bl); encode(step_cs, bl); encode(step_r, bl);
    encode(step_born, bl); encode(step_drained, bl); encode(step_tags, bl);
    encode(did_handoff, bl); encode(did_setattr, bl); encode(polh, bl);
    encode(owe_head_hint, bl); encode(owe_ih_hint, bl);
    encode(release_failed, bl);
    encode(pending, bl); encode(pending_writer, bl); encode(counted, bl);
    encode(pending_create, bl);
    encode(step_inst, bl); encode(pub_instance, bl); encode(pub_incs, bl);
    encode(pub_epoch, bl); encode(pub_token, bl);
    encode(released, bl); encode(pub_retry, bl);
    encode(pub_began_suspended, bl);
    encode(resent, bl);            // seq:  equal to its records' last_seq
    encode(pre_unlink, bl);
    encode(owe_drains, bl); encode(owe_reread, bl);
    encode(did_rejoin, bl); encode(rejoining, bl);
    encode(pub_displaced, bl); encode(pub_expect, bl); encode(pub_attrs, bl);
    encode(pub_retargets, bl); encode(setattr_resent, bl); encode(rewrites, bl);
    encode(pub_now, bl);
    encode(rearmed_from, bl); encode(wrote, bl); encode(did_lose_resume, bl);
    encode(take_up, bl);
    encode(resend.has_value(), bl);
    if (resend) {
      resend->encode(bl);
    }
    if (lk) {
      lk->encode(bl);
    }
  }
};

/* a gateway handle's identity, and its name in traces:  "1" for an
 * incarnation's first handle, "1.2" for its second (Z4) */
cls_rgw_fsio_handle hd(const Gw& g) { return {g.inc, g.handle}; }
std::string glabel(const Gw& g)
{
  return g.handle == 1 ? fmt::format("{}", g.inc) :
    fmt::format("{}.{}", g.inc, g.handle);
}


/* what a run explores (the header comment) */
#include "fsio_model_multigw.h"
#include "fsio_model_rec.h"

struct Config {
  int crashes = 1;
  int zombies = 1;
  int expirer_crashes = 1;
  int expirers = 1;              // FSIO_MODEL_EXPIRERS:  concurrent expirers
  int versioned = 0;
  bool vstart_null = false;      // FSIO_MODEL_VSTART=null
  bool vstart_none = false;      // FSIO_MODEL_VSTART=none:  no head, no OLH (8i)
  bool vstart_marker = false;    // FSIO_MODEL_VSTART=marker:  a delete marker (8i)
  int resends = 1;               // FSIO_MODEL_RESENDS:  per handle (Z22)
  bool reopen = false;           // FSIO_MODEL_REOPEN:  a second read open (W12)
  bool keep_tail = false;        // FSIO_MODEL_KEEP_TAIL:  a copy onto itself (§3.6)
  bool sizes = false;            // FSIO_MODEL_SIZES:  the size hint (§3.3)
  bool lost_reply = false;       // FSIO_MODEL_LOST_REPLY:  a reply lost (Z22)
  bool tags = false;             // FSIO_MODEL_TAGS:  object tags (§3.5, C1)
  bool create = false;           // FSIO_MODEL_CREATE:  creation (§3.1, Z24)
  bool handoff = false;          // FSIO_MODEL_HANDOFF:  the hand-off (§4.2, 8j)
  bool discard = false;          // FSIO_MODEL_DISCARD:  a refused publish (§3.5, 8h)
  bool attrs = false;            // FSIO_MODEL_ATTRS:  the attributes (§3.5, §4.6)
  /* FSIO_MODEL_ATTRS with FSIO_MODEL_VERSIONED (stage 3):  the versioned
   * attribute calls and their checks;  `attrs`, the unversioned layer and
   * its oracle, off */
  bool vattrs = false;
  bool unlink = false;           // FSIO_MODEL_UNLINK:  an NFS unlink (D6 amended)
  bool rearm = false;            // FSIO_MODEL_REARM:  a zombie rearms (R4)
  /* FSIO_MODEL_OVERWRITE (stage 4, §4.6):  the overwrite's identity:  the
   * published content has size OVERWRITE_SIZE;  gateway 1's first write is at 0,
   * an overwrite, every other's at OVERWRITE_SIZE, an append, followed by a
   * write at 0 that sends fsio_overwrite, resent once;  unversioned, with
   * FSIO_MODEL_ATTRS for the chmods the identity must not follow */
  bool overwrite = false;
  /* FSIO_MODEL_DELEG (the locking design's §6.3, 2026-12-09):  gateway
   * 1's unversioned write open holds a write delegation, a forward
   * proposal against the content it joined, which an S3 PUT passes */
  bool deleg = false;
  bool locks = false;            // FSIO_MODEL_LOCKS:  byte-range locks, alone
  bool lock_windows = false;     // FSIO_MODEL_LOCK_WINDOWS:  [MS-FSA] owners
  int lock_ops = 2;              // FSIO_MODEL_LOCK_OPS:  per client
  /* FSIO_MODEL_LOCK_FAILS:  a release's lockf exec fails with an op error,
   * applied or not, once per gateway;  its removals kept for the re-check
   * (LockCoordinator::keep_unreleased) */
  bool lock_fails = false;
  bool lock_lost = false;        // FSIO_MODEL_LOCK_LOST:  a close's forgotten
  bool lock_delegs = false;      // FSIO_MODEL_LOCK_DELEGS:  and delegations
  bool lock_mandatory = false;   // FSIO_MODEL_LOCK_MANDATORY:  and writes
  bool r4_nlm = false;           // FSIO_MODEL_R4_NLM:  node 1's clients are NLM (K2c)
  /* FSIO_MODEL_R4_LATE (round 15, H2):  a lock write under way when its
   * gateway is presumed dead or stops lands at any later time, or never:
   * no grace bounds it */
  bool r4_late = false;
  bool lock_restart = true;      // FSIO_MODEL_LOCK_RESTART:  a dead gateway restarts
  /* FSIO_MODEL_RECLAIM_WINDOWS:  R6's reclaim-window records, the lock
   * recoverers running them (DECISIONS 2026-12-12) */
  bool reclaim_windows = false;
  /* FSIO_MODEL_LOCK_FAILOVER:  with reclaim windows, a dead gateway's
   * client fails over to a live one and reclaims there, a range a write
   * (review C2) */
  bool lock_failover = false;
  bool lock_denies = false;      // FSIO_MODEL_LOCK_DENIES:  share denies
  bool lock_writers = false;     // FSIO_MODEL_LOCK_WRITERS:  opens for writing
  /* FSIO_MODEL_OPEN_RECORDS (with a restart or reclaim windows):  an
   * open's record, written not waited, which its reclaim after its
   * gateway's death needs (DECISIONS 2026-12-12 (B′)) */
  bool open_records = false;
  /* FSIO_MODEL_PASSES (with reclaim windows):  the watcher listing and the
   * expirer's passes over it:  a recoverer acts only on an incarnation a
   * pass presumed dead, and a restarted gateway may die again
   * (DECISIONS 2026-12-13) */
  bool passes = false;
  /* FSIO_MODEL_R4 (with passes, never with failover):  R4's end protocol,
   * inflight/r4-model-plan.md stage 1:  keys with generations, rearms and
   * declared_by;  windows with max_gen;  a zombie that rearms */
  bool r4 = false;
  /* FSIO_MODEL_R6_REARM (with passes, never with R4):  a rearm with no
   * lock generation:  a zombie watches again under its incarnation, its
   * own opens expired, its clients' locks kept;  R6's T (DECISIONS
   * 2026-12-17) against a peer's window and a successor's grace:  R4's
   * end protocol without its generations (inflight/fsio-r6-close.md
   * §4.2), a gateway that finds itself declared dead stopping.  A recoverer may
   * die too, once, and a gateway is presumed twice at most */
  bool r6_rearm = false;
  std::set<std::string> dup;     // FSIO_MODEL_DUP:  calls applied twice
};

/* versioned:  one instance head and what it holds */
struct Version;
bool decided_by_claim(const Version& v);

struct Version {
  cls_rgw_fsio_instance_head ih;
  std::string tail;              // its content:  "C<n>", or a shadow "S<id>"
  uint64_t epoch = 0;            // linked at
  std::optional<std::string> claim;  // user.rgw.fsio.claim:  a token, "aborted"
  /* stage 3 (§3.5):  its content's lineage tag, which a gateway reads
   * with the instance and passes to fsio_construct as a session's parent;
   * a rewrite keeps it, new content gets a new one */
  std::string lineage;
  /* ghost (vattrs):  per attribute, the instance mtime of the last
   * rgw_file change made on this version, and of the last whose OLH call
   * a session's record took:  equal, that change is the one the record
   * must hold (V_CHANGES_CONVERGE) */
  std::map<std::string, ceph::real_time> vlast, vlanded;
  /* ghost (FSIO_MODEL_OVERWRITE):  per identity attribute, the instance
   * mtime and value (-1 absent) of the latest change whose rgw_file
   * setattr returned, the value before the first change at mtime 0 */
  std::map<std::string, std::pair<ceph::real_time, int64_t>> vdone;
  /* and those that returned BUSY:  per attribute, {time, value} */
  std::map<std::string, std::set<std::pair<ceph::real_time, int64_t>>> vbusy;
  /* written by a publish (§4.2 step 4) and not yet linked:  no versioned
   * bucket index entry, so no unlink of another version makes it current
   * (cls_rgw's next instance is a linked one) */
  bool unlinked = false;
  bool placeholder() const { return ih.exists && ih.id_tag.empty() && claim; }
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(ih, bl); encode(tail, bl); encode(epoch, bl); encode(claim, bl);
    encode(lineage, bl); encode(vlast, bl); encode(vlanded, bl);
    encode(unlinked, bl); encode(vdone, bl); encode(vbusy, bl);
  }
};

/* §4.2:  an instance head with an ID tag is written, whatever its claim;
 * only one without is decided by its claim (Z6) */
bool decided_by_claim(const Version& v)
{
  return v.ih.exists && v.claim &&
    (v.ih.id_tag.empty() || FSIO_SKIP_CHECK(Z6_RESOLUTION_TESTS_ID_TAG));
}
Config cfg;

/* the core calls, each also sent to the cluster as its CLS method when
 * the cluster tier runs (fsio_model_cluster.h);  the in-memory core is
 * the oracle */
fsio_cluster::Cluster cl;

namespace fc = fsio_cluster;

fc::Obj head_after(const cls_rgw_fsio_head& h, const cls_rgw_fsio_effects& fx)
{
  return fx.remove_head ? fc::Obj{} : fc::head_obj(h);
}
fc::Obj instance_after(const cls_rgw_fsio_instance_head& ih,
		       const cls_rgw_fsio_effects& fx)
{
  return fx.remove_head ? fc::Obj{} : fc::instance_obj(ih);
}
template <typename Op>
ceph::buffer::list enc(const Op& op)
{
  ceph::buffer::list bl;
  encode(op, bl);
  return bl;
}
template <typename Ret>
std::optional<Ret> dec(const char* method, const ceph::buffer::list& bl)
{
  try {
    Ret ret;
    auto it = bl.cbegin();
    decode(ret, it);
    return ret;
  } catch (const ceph::buffer::error&) {
    cl.reply_mismatch(method, "undecodable");
    return std::nullopt;
  }
}
std::optional<cls_rgw_fsio_intent> op_intent(const fsio::publish_intent* i)
{
  if (!i) {
    return std::nullopt;
  }
  return cls_rgw_fsio_intent{i->instance, i->token, i->now_epoch,
			     i->displaced};
}

/* FSIO_MODEL_DUP:  a call that is not sequence-numbered, applied, its
 * reply lost, and applied again;  the caller sees the second reply.  A
 * head the first removed returns ENOENT to the second (require()) */
template <typename Once>
int twice(const char* method, const cls_rgw_fsio_effects& fx, Once&& once)
{
  if (cfg.dup.count(method) || cfg.dup.count("all")) {
    if (once() == 0 && fx.remove_head) {
      return -ENOENT;
    }
  }
  return once();
}

/* a head method with no reply to compare */
template <typename Core, typename Op, typename Method>
int on_cluster_head(const char* method, const Method& m,
		    cls_rgw_fsio_head& h, cls_rgw_fsio_effects& fx,
		    const Op& op, Core&& core,
		    ceph::buffer::list* reply_out = nullptr,
		    bool may_create = false)
{
  if (!cl.on) {
    return core();
  }
  const auto pre = fc::head_obj(h);
  const int r = core();
  ceph::buffer::list reply;
  const auto oid = cl.head_oid();
  const int rc = cl.call(oid, pre, fx, m, enc(op), reply);
  cl.check(method, oid, r, rc, pre, head_after(h, fx), fx, may_create);
  /* a reply only when the CLS call succeeded:  on an absent head it
   * returns ENOENT where the core, with no such check, may succeed */
  if (reply_out) {
    *reply_out = rc == 0 ? std::move(reply) : ceph::buffer::list{};
  }
  return r;
}
template <typename Core, typename Op, typename Method>
int on_cluster_instance(const char* method, const Method& m,
			const std::string& inst,
			cls_rgw_fsio_instance_head& ih,
			cls_rgw_fsio_effects& fx, const Op& op, Core&& core,
			ceph::buffer::list* reply_out = nullptr)
{
  if (!cl.on) {
    return core();
  }
  const auto pre = fc::instance_obj(ih);
  const int r = core();
  ceph::buffer::list reply;
  const auto oid = cl.instance_oid(inst);
  const int rc = cl.call(oid, pre, fx, m, enc(op), reply);
  cl.check(method, oid, r, rc, pre, instance_after(ih, fx), fx);
  /* a reply only when the CLS call succeeded:  on an absent head it
   * returns ENOENT where the core, with no such check, may succeed */
  if (reply_out) {
    *reply_out = rc == 0 ? std::move(reply) : ceph::buffer::list{};
  }
  return r;
}

int m_join(cls_rgw_fsio_head& h, const fsio::join_in& in, fsio::join_out& out,
	   cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_join_op op;
  op.caller = in.caller;
  op.seq = in.seq;
  op.writer = in.writer;
  op.nonce = in.nonce;
  op.counter_seed = in.counter_seed;
  op.expired = in.expired;
  op.instance = in.instance;
  op.marker = cl.marker;
  op.create = static_cast<uint8_t>(in.create);
  op.absent = in.absent;
  op.creation = in.creation;
  op.now = in.now;
  op.lineage_tag = in.lineage_tag;
  /* as rgw_fsio_join() stats the head:  the cluster tier's head object
   * holds data when it has an ID tag (rgw_part()), and its clone is then
   * in role 'd' (§2.7) */
  auto jin = in;
  jin.head_data = h.exists && !h.id_tag.empty();
  ceph::buffer::list reply;
  const int r = on_cluster_head("fsio_join", cls::rgw::method::fsio_join, h, fx, op,
				[&] { return fsio::join(h, jin, out, fx); }, &reply,
				in.writer && in.create != fsio::create_mode::NONE);
  if (cl.on && r == 0 && reply.length()) {
    if (auto ret = dec<cls_rgw_fsio_join_ret>("fsio_join", reply);
	ret && (ret->bound != out.bound || ret->construct != out.construct ||
		ret->already_applied != out.already_applied ||
		ret->state != static_cast<uint8_t>(out.state) ||
		ret->others != out.others ||
		ret->last_run != out.last_run)) {
      cl.reply_mismatch("fsio_join", fmt::format(
	"bound {} construct {:d} already_applied {:d};  the core {} {:d} {:d}",
	ret->bound.to_str(), ret->construct, ret->already_applied,
	out.bound.to_str(), out.construct, out.already_applied));
    }
  }
  return r;
}

/* §3.9:  fsio_setattrs, its op's mtime the head's + 1 ns, the head's
 * RADOS mtime set to the core's input so the CLS reads the same */
int m_setattrs(cls_rgw_fsio_head& h, const fsio::setattrs_in& in)
{
  cls_rgw_fsio_setattrs_op op;
  op.expected_id_tag = in.expected_id_tag;
  op.id_tag = in.id_tag;
  op.change = in.change;
  op.creation = in.creation;
  op.mtime = in.now;
  op.now = in.now;
  op.clear_setid = in.clear_setid;
  if (!cl.on) {
    return fsio::setattrs(h, in);
  }
  auto pre = fc::head_obj(h);
  pre.mtime = in.head_mtime;
  cls_rgw_fsio_effects fx;
  const int r = fsio::setattrs(h, in);
  ceph::buffer::list reply;
  const auto oid = cl.head_oid();
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_setattrs,
			 enc(op), reply, op.mtime);
  cl.check("fsio_setattrs", oid, r, rc, pre, head_after(h, fx), fx);
  return r;
}

/* stage 3 (§3.9):  fsio_setattrs on a version's instance head, its op
 * built from the core's input field by field, the instance's RADOS mtime
 * the core's input so the CLS reads the same */
int m_setattrs_instance(const std::string& inst,
			cls_rgw_fsio_instance_head& ih,
			const fsio::setattrs_in& in)
{
  cls_rgw_fsio_setattrs_op op;
  op.target = cls_rgw_fsio_setattrs_target::INSTANCE_HEAD;
  op.expected_id_tag = in.expected_id_tag;
  op.id_tag = in.id_tag;
  op.change = in.change;
  op.creation = in.creation;
  op.mtime = in.now;
  op.now = in.now;
  op.clear_setid = in.clear_setid;
  op.xattr_flags = in.xattr_flags;
  op.stale_tag = in.stale_tag;
  if (!cl.on) {
    return fsio::setattrs_instance(ih, in);
  }
  auto pre = fc::instance_obj(ih);
  pre.mtime = in.head_mtime;
  const int r = fsio::setattrs_instance(ih, in);
  cls_rgw_fsio_effects fx;
  ceph::buffer::list reply;
  const auto oid = cl.instance_oid(inst);
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_setattrs,
			 enc(op), reply, op.mtime);
  cl.check("fsio_setattrs (instance head)", oid, r, rc, pre,
	   fc::instance_obj(ih), fx);
  return r;
}

/* stage 3 (§3.9):  fsio_setattrs on the OLH head, its op built from the
 * core's input field by field;  `mtime` the op's, above the OLH head's */
int m_setattrs_olh(cls_rgw_fsio_head& h, const fsio::setattrs_olh_in& in,
		   fsio::setattrs_olh_out& out, ceph::real_time mtime)
{
  cls_rgw_fsio_setattrs_op op;
  op.target = cls_rgw_fsio_setattrs_target::OLH_HEAD;
  op.change = in.change;
  op.creation = in.creation;
  op.instance = in.instance;
  op.instance_mtime = in.instance_mtime;
  op.current_lineage_tag = in.current_lineage_tag;
  op.mtime = mtime;
  op.now = mtime;
  if (!cl.on) {
    return fsio::setattrs_olh(h, in, out);
  }
  auto pre = fc::head_obj(h);
  pre.mtime = mtime - std::chrono::nanoseconds(1);
  cls_rgw_fsio_effects fx;
  const int r = fsio::setattrs_olh(h, in, out);
  ceph::buffer::list reply;
  const auto oid = cl.head_oid();
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_setattrs,
			 enc(op), reply, op.mtime);
  cl.check("fsio_setattrs (OLH head)", oid, r, rc, pre, head_after(h, fx), fx);
  if (r == 0 && rc == 0) {
    if (auto ret = dec<cls_rgw_fsio_setattrs_ret>("fsio_setattrs", reply);
	ret && ret->found != out.found) {
      cl.reply_mismatch("fsio_setattrs (OLH head)", "found differs");
    }
  }
  return r;
}

/* §3.9 (DECISIONS 2026-12-05):  fsio_s3_setattrs, a logged write, its
 * op's mtime above the head's RADOS mtime as the cluster sets it;  the
 * core's tracking-only report is the method's ENOENT, nothing written */
int m_s3_setattrs(cls_rgw_fsio_head& h,
		  const std::map<std::string, ceph::buffer::list>& xattrs,
		  const fsio::s3_setattrs_in& in, fsio::s3_setattrs_out& out)
{
  if (!cl.on) {
    return fsio::s3_setattrs(h, xattrs, in, out);
  }
  cls_rgw_fsio_s3_setattrs_op op;
  op.expected = in.expected;
  op.set = in.set;
  op.remove = in.remove;
  op.prefix_replace = in.prefix_replace;
  op.id_tag = in.id_tag;
  op.mtime = ceph::real_time(std::chrono::seconds(2));
  auto pre = fc::head_obj(h);
  pre.mtime = ceph::real_time(std::chrono::seconds(1));
  cls_rgw_fsio_effects fx;
  const int r = fsio::s3_setattrs(h, xattrs, in, out);
  ceph::buffer::list reply;
  const auto oid = cl.head_oid();
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_s3_setattrs,
			 enc(op), reply, op.mtime);
  /* the core returns the writes, which the caller applies to its head */
  auto want = head_after(h, fx);
  if (r == 0 && !out.tracking_only) {
    for (const auto& n : out.remove) {
      want.attrs.erase(n);
    }
    for (const auto& [n, v] : out.set) {
      want.attrs[n] = v;
    }
  }
  cl.check("fsio_s3_setattrs", oid, out.tracking_only ? -ENOENT : r, rc, pre,
	   want, fx);
  return r;
}

int m_construct(cls_rgw_fsio_head& h, const fsio::construct_in& in,
		fsio::construct_out& out, cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_construct_op op;
  op.caller = in.caller;
  op.seq = in.seq;
  op.cs = in.cs;
  op.expired = in.expired;
  op.marker = cl.marker;
  op.privileged = in.privileged;
  op.parent_lineage_tag = in.parent_lineage_tag;
  op.offset = in.offset;
  op.parent_size = in.parent_size;
  op.start_identity = in.start_identity;
  op.identity_seq = in.identity_seq;
  op.start_mtime = in.start_mtime;
  /* as rgw_fsio_construct() stats the head (m_join) */
  auto cin = in;
  cin.head_data = h.exists && !h.id_tag.empty();
  ceph::buffer::list reply;
  const int r = on_cluster_head("fsio_construct", cls::rgw::method::fsio_construct,
				h, fx, op,
				[&] { return fsio::construct(h, cin, out, fx); },
				&reply);
  if (cl.on && r == 0 && reply.length()) {
    if (auto ret = dec<cls_rgw_fsio_construct_ret>("fsio_construct", reply);
	ret && (ret->bound != out.bound || ret->construct != out.construct ||
		ret->already_applied != out.already_applied ||
		ret->clone_from != out.clone_from ||
		ret->drained != out.drained)) {
      cl.reply_mismatch("fsio_construct", "differs from the core's construct_out");
    }
  }
  return r;
}

int m_leave(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	    uint64_t seq, const fid_t& cs, bool writer,
	    const fsio::expired_t& expired, fsio::leave_out& out,
	    cls_rgw_fsio_effects& fx, const fsio::publish_intent* intent,
	    bool handoff = false, bool discard = false, bool kept = false)
{
  cls_rgw_fsio_leave_op op;
  op.caller = caller;
  op.seq = seq;
  op.cs = cs;
  op.writer = writer;
  op.expired = expired;
  op.intent = op_intent(intent);
  op.handoff = handoff;
  op.discard = discard;
  op.kept = kept;
  ceph::buffer::list reply;
  const int r = on_cluster_head("fsio_leave", cls::rgw::method::fsio_leave, h, fx, op, [&] {
      return fsio::leave(h, caller, seq, cs, writer, expired, out, fx, intent,
			 handoff, discard, kept);
    }, &reply);
  if (cl.on && r == 0 && reply.length()) {
    if (auto ret = dec<cls_rgw_fsio_leave_ret>("fsio_leave", reply);
	ret && (ret->already_applied != out.already_applied ||
		ret->publishing != out.publishing ||
		ret->abandoned != out.abandoned ||
		/* X31:  the OSD's time, where the core's is logical */
		(out.olh_epoch ? !cl.in_call(ret->olh_epoch) :
		 ret->olh_epoch != 0) ||
		ret->instance != out.instance || ret->drained != out.drained ||
		ret->left != out.left ||
		ret->held != out.held)) {
      cl.reply_mismatch("fsio_leave", "differs from the core's leave_out");
    }
  }
  return r;
}

int m_rebind(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     uint64_t seq, const fid_t& from, const fid_t& to,
	     uint32_t readers, fsio::rebind_out* pout = nullptr)
{
  cls_rgw_fsio_rebind_op op;
  op.caller = caller;
  op.seq = seq;
  op.from = from;
  op.to = to;
  op.readers = readers;
  cls_rgw_fsio_effects fx;
  fsio::rebind_out out;
  ceph::buffer::list reply;
  const int r = on_cluster_head("fsio_rebind", cls::rgw::method::fsio_rebind, h, fx, op, [&] {
      return fsio::rebind(h, caller, seq, from, to, readers, &out);
    }, &reply);
  if (cl.on && r == 0 && reply.length()) {
    if (auto ret = dec<cls_rgw_fsio_rebind_ret>("fsio_rebind", reply);
	ret && (ret->already_applied != out.already_applied ||
		ret->drained != out.drained)) {
      cl.reply_mismatch("fsio_rebind", "already_applied or drained differs");
    }
  }
  if (pout) {
    *pout = out;
  }
  return r;
}

int m_rejoin(cls_rgw_fsio_head& h, const fsio::rejoin_in& in,
	     fsio::rejoin_out& out, cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_rejoin_op op;
  op.caller = in.caller;
  op.seq = in.seq;
  op.cs = in.cs;
  op.rcs = in.rcs;
  op.readers = in.readers;
  op.expired = in.expired;
  op.instance = in.instance;
  op.lineage_tag = in.lineage_tag;
  ceph::buffer::list reply;
  const int r = on_cluster_head("fsio_rejoin", cls::rgw::method::fsio_rejoin, h, fx, op, [&] {
      return fsio::rejoin(h, in, out, fx);
    }, &reply);
  if (cl.on && r == 0 && reply.length()) {
    if (auto ret = dec<cls_rgw_fsio_rejoin_ret>("fsio_rejoin", reply);
	ret && (ret->already_applied != out.already_applied ||
		ret->bound != out.bound || ret->drained != out.drained ||
		ret->state != static_cast<uint8_t>(out.state))) {
      cl.reply_mismatch("fsio_rejoin", "differs from the core's rejoin_out");
    }
  }
  return r;
}

int m_ready(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	    const fid_t& cs, const std::vector<cls_rgw_fsio_run>& runs,
	    std::optional<fid_t>* drained = nullptr)
{
  cls_rgw_fsio_runs_op op;
  op.caller = caller;
  op.cs = cs;
  op.runs = runs;
  cls_rgw_fsio_effects fx;
  std::optional<fid_t> d;
  const int r = twice("fsio_ready", fx, [&] {
    d.reset();
    return on_cluster_head("fsio_ready", cls::rgw::method::fsio_ready, h, fx, op,
			   [&] {
			     return fsio::ready(h, caller, cs, runs,
						fsio::extent_max_runs, &d);
			   });
  });
  if (drained) {
    *drained = d;
  }
  return r;
}

int m_publish_release(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		      const fid_t& cs)
{
  cls_rgw_fsio_cs_op op;
  op.caller = caller;
  op.cs = cs;
  cls_rgw_fsio_effects fx;
  return twice("fsio_publish_release", fx, [&] {
    return on_cluster_head("fsio_publish_release", cls::rgw::method::fsio_publish_release, h, fx, op,
			   [&] { return fsio::publish_release(h, caller, cs); });
  });
}

/* stage 3 (§4.2, G2):  the retarget records the version it displaces now */
int m_retarget(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	       const fid_t& cs, const std::string& displaced)
{
  cls_rgw_fsio_retarget_op op;
  op.caller = caller;
  op.cs = cs;
  op.displaced = displaced;
  cls_rgw_fsio_effects fx;
  return twice("fsio_retarget", fx, [&] {
    return on_cluster_head("fsio_retarget", cls::rgw::method::fsio_retarget, h,
			   fx, op,
			   [&] { return fsio::retarget(h, caller, cs, displaced); });
  });
}

int m_forget(cls_rgw_fsio_head& h, const fid_t& cs, cls_rgw_fsio_effects& fx,
	     std::optional<fid_t>* drained = nullptr)
{
  cls_rgw_fsio_cs_op op;
  op.cs = cs;
  std::optional<fid_t> d;
  const int r = twice("fsio_forget", fx, [&] {
    d.reset();
    ceph::buffer::list reply;
    const int r = on_cluster_head("fsio_forget", cls::rgw::method::fsio_forget, h, fx, op,
				  [&] { return fsio::forget(h, cs, fx, &d); }, &reply);
    if (cl.on && r == 0 && reply.length()) {
      if (auto ret = dec<cls_rgw_fsio_forget_ret>("fsio_forget", reply);
	  ret && ret->drained != d) {
	cl.reply_mismatch("fsio_forget", "drained differs");
      }
    }
    return r;
  });
  if (drained) {
    *drained = d;
  }
  return r;
}

/* §3.3:  ftruncate()'s call */
int m_truncate(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	       uint64_t seq, const fid_t& cs, uint64_t size,
	       fsio::truncate_out& out)
{
  cls_rgw_fsio_truncate_op op;
  op.caller = caller;
  op.seq = seq;
  op.cs = cs;
  op.size = size;
  cls_rgw_fsio_effects fx;
  return on_cluster_head("fsio_truncate", cls::rgw::method::fsio_truncate, h, fx, op, [&] {
      return fsio::truncate(h, caller, seq, cs, size, out);
    });
}

int m_overwrite(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		const fid_t& cs, uint64_t offset)
{
  cls_rgw_fsio_overwrite_op op;
  op.caller = caller;
  op.cs = cs;
  op.offset = offset;
  cls_rgw_fsio_effects fx;
  return on_cluster_head("fsio_overwrite", cls::rgw::method::fsio_overwrite, h,
			 fx, op, [&] {
			   return fsio::overwrite(h, caller, cs, offset);
			 });
}

/* §3.3, W14:  a call on a publishing shadow changes nothing of it */
std::optional<std::string> frozen_check(const cls_rgw_fsio_head& before,
					const cls_rgw_fsio_head& after,
					const fid_t& cs, const char* who)
{
  const auto* b = before.hdr ? before.hdr->find(cs) : nullptr;
  const auto* a = after.hdr ? after.hdr->find(cs) : nullptr;
  if (b && a && b->state == state::PUBLISHING && b->shadow && a->shadow) {
    ceph::buffer::list bb, ab;
    encode(*b->shadow, bb);
    encode(*a->shadow, ab);
    if (!bb.contents_equal(ab)) {
      return fmt::format("{} changed publishing {}", who, sname(cs));
    }
  }
  return std::nullopt;
}

int m_drop_seqs(cls_rgw_fsio_head& h, uint64_t incarnation,
		cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_drop_seqs_op op;
  op.incarnation = incarnation;
  return twice("fsio_drop_seqs", fx, [&] {
    return on_cluster_head("fsio_drop_seqs", cls::rgw::method::fsio_drop_seqs, h, fx, op,
			   [&] { return fsio::drop_seqs(h, incarnation, fx); });
  });
}

int m_fenced_finalize(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& finalizer,
		      const fid_t& from, const fsio::expired_t& expired,
		      fid_t& to, const fsio::publish_intent* intent = nullptr,
		      const std::string& aborted = {})
{
  cls_rgw_fsio_finalize_op op;
  op.finalizer = finalizer;
  op.from = from;
  op.expired = expired;
  op.intent = op_intent(intent);
  op.aborted = aborted;
  cls_rgw_fsio_effects fx;
  return twice("fsio_fenced_finalize", fx, [&] {
    ceph::buffer::list reply;
    const int r = on_cluster_head("fsio_fenced_finalize", cls::rgw::method::fsio_fenced_finalize, h, fx, op, [&] {
	return fsio::fenced_finalize(h, finalizer, from, expired, to, intent,
				     aborted);
      }, &reply);
    if (cl.on && r == 0 && reply.length()) {
      if (auto ret = dec<cls_rgw_fsio_finalize_ret>("fsio_fenced_finalize", reply);
	  ret && ret->to != to) {
	cl.reply_mismatch("fsio_fenced_finalize", fmt::format(
	  "to {};  the core {}", ret->to.to_str(), to.to_str()));
      }
    }
    return r;
  });
}

/* §3.8, 8j:  the expirer takes an uncompleted publish (fsio_expire) */
int m_take(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   const fid_t& cs, cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_expire_op op;
  op.caller = caller;
  op.uncompleted = cs;
  return on_cluster_head("fsio_expire", cls::rgw::method::fsio_expire, h, fx,
			 op, [&] { return fsio::take_uncompleted(h, caller, cs); });
}

int m_expire(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     const fsio::expired_t& expired,
	     const std::optional<fid_t>& clear, fsio::expire_out& out,
	     cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_expire_op op;
  op.caller = caller;
  op.expired = expired;
  op.clear = clear;
  return twice("fsio_expire", fx, [&] {
    out = fsio::expire_out{};
    ceph::buffer::list reply;
    const int r = on_cluster_head("fsio_expire", cls::rgw::method::fsio_expire, h, fx, op, [&] {
	return fsio::expire(h, caller, expired, clear, out, fx);
      }, &reply);
    if (cl.on && r == 0 && reply.length()) {
      if (auto ret = dec<cls_rgw_fsio_expire_ret>("fsio_expire", reply);
	  ret && (ret->drained != !out.drained.empty() ||
		  ret->finalize != out.finalize)) {
	cl.reply_mismatch("fsio_expire", "drained or finalize differs");
      }
    }
    return r;
  });
}

int m_replace_head(cls_rgw_fsio_head& h, const fsio::replace_in& in,
		   fsio::replace_out& out, cls_rgw_fsio_effects& fx)
{
  if (!cl.on) {
    return fsio::replace_head(h, in, out, fx);
  }
  const auto pre = fc::head_obj(h);
  const int r = fsio::replace_head(h, in, out, fx);
  cls_rgw_fsio_replace_op op;
  op.mode = static_cast<uint8_t>(in.mode);
  op.r = in.r;
  op.expected_id_tag = in.expected_id_tag;
  op.caller = in.caller;
  op.shadow = in.shadow;
  op.versioned = in.versioned;
  op.complete = in.complete;
  op.expired = in.expired;
  op.keep_tail = in.keep_tail;
  op.owner = in.owner;
  op.now = in.now;
  op.expected_tags = in.expected_tags;
  op.keep_attr_prefixes = {std::string(fc::OLH_PREFIX)};
  op.marker = cl.marker;

  /* §3:  a versioned publish stores the records alone;  every other mode
   * recreates the head with the kept attributes and the new records, or
   * removes it if nothing is kept */
  fc::Obj want;
  if (in.mode == fsio::replace_mode::PUBLISH && in.versioned) {
    want = head_after(h, fx);
  } else {
    for (const auto& [k, v] : pre.attrs) {
      if (k.starts_with(fc::OLH_PREFIX)) {
	want.attrs[k] = v;
      }
    }
    if (in.mode == fsio::replace_mode::PUBLISH && h.tags.length()) {
      want.attrs[std::string(fc::TAGS)] = h.tags;
    }
    /* §3.5, §4.6:  the unversioned publish's attributes, onto the head
     * the CLS recreates, over the old head's stored ACL policy;  RGW's
     * head write follows */
    if (in.mode == fsio::replace_mode::PUBLISH) {
      cls_rgw_fsio::head_attrs none;
      none.policy = cls_rgw_fsio::load_head_attrs(pre.attrs).policy;
      for (auto& [k, v] : cls_rgw_fsio::store_head_attrs(none, h.attrs)) {
	if (v) {
	  want.attrs[k] = std::move(*v);
	}
      }
    }
    if (!fx.remove_head) {
      want.attrs.merge(fc::records_of(h));
    }
    want.exists = !want.attrs.empty();
  }
  ceph::buffer::list reply;
  const auto oid = cl.head_oid();
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_replace_head, enc(op), reply);
  cl.check("fsio_replace_head", oid, r, rc, pre, want, fx);
  if (rc == 0) {
    static const char* modes[] = {"supersede", "delete", "publish",
				  "remove_null"};
    const auto m = static_cast<size_t>(in.mode);
    cl.count(fmt::format("fsio_replace_head({}{})",
			 m < std::size(modes) ? modes[m] : "?",
			 in.mode == fsio::replace_mode::PUBLISH && in.versioned ?
			 ", versioned" : ""));
  }
  if (r == 0 && rc == 0) {
    if (auto ret = dec<cls_rgw_fsio_replace_ret>("fsio_replace_head", reply);
	ret && (ret->keep_tail != out.keep_tail ||
		ret->born_drained != out.born_drained ||
		ret->drained != out.drained)) {
      cl.reply_mismatch("fsio_replace_head", "differs from the core's replace_out");
    }
  }
  return r;
}

int m_ocnt_add(const std::string& inst, cls_rgw_fsio_instance_head& ih,
	       const cls_rgw_fsio_handle& holder, fsio::ocnt_add_out& out)
{
  cls_rgw_fsio_ocnt_op op;
  op.holder = holder;
  cls_rgw_fsio_effects fx;
  return twice("fsio_ocnt_add", fx, [&] {
    ceph::buffer::list reply;
    const int r = on_cluster_instance("fsio_ocnt_add", cls::rgw::method::fsio_ocnt_add, inst, ih, fx, op,
				      [&] { return fsio::ocnt_add(ih, holder, &out); }, &reply);
    if (cl.on && r == 0 && reply.length()) {
      if (auto ret = dec<cls_rgw_fsio_ocnt_add_ret>("fsio_ocnt_add", reply);
	  ret && (ret->gone != out.gone || ret->held != out.held)) {
	cl.reply_mismatch("fsio_ocnt_add", "gone or held differs");
      }
    }
    return r;
  });
}

int m_ocnt_remove(const std::string& inst, cls_rgw_fsio_instance_head& ih,
		  const cls_rgw_fsio_handle& holder, fsio::ocnt_drain& d)
{
  cls_rgw_fsio_ocnt_op op;
  op.holder = holder;
  cls_rgw_fsio_effects fx;
  return twice("fsio_ocnt_remove", fx, [&] {
    d = fsio::ocnt_drain{};
    ceph::buffer::list reply;
    const int r = on_cluster_instance("fsio_ocnt_remove", cls::rgw::method::fsio_ocnt_remove, inst, ih, fx, op,
				      [&] { return fsio::ocnt_remove(ih, holder, d); },
				      &reply);
    if (cl.on && r == 0 && reply.length()) {
      if (auto ret = dec<cls_rgw_fsio_flags_ret>("fsio_ocnt_remove", reply);
	  ret && (ret->drained != d.drained || ret->removed != d.removed)) {
	cl.reply_mismatch("fsio_ocnt_remove", "drained or removed differs");
      }
    }
    return r;
  });
}

int m_ocnt_expire(const std::string& inst, cls_rgw_fsio_instance_head& ih,
		  const fsio::expired_t& expired, fsio::ocnt_drain& d)
{
  cls_rgw_fsio_ocnt_op op;
  op.expired = expired;
  cls_rgw_fsio_effects fx;
  return twice("fsio_ocnt_expire", fx, [&] {
    d = fsio::ocnt_drain{};
    ceph::buffer::list reply;
    const int r = on_cluster_instance("fsio_ocnt_expire", cls::rgw::method::fsio_ocnt_expire, inst, ih, fx, op,
				      [&] { return fsio::ocnt_expire(ih, expired, d); },
				      &reply);
    if (cl.on && r == 0 && reply.length()) {
      if (auto ret = dec<cls_rgw_fsio_flags_ret>("fsio_ocnt_expire", reply);
	  ret && (ret->drained != d.drained || ret->removed != d.removed)) {
	cl.reply_mismatch("fsio_ocnt_expire", "drained or removed differs");
      }
    }
    return r;
  });
}

int m_ocnt_forget(const std::string& inst, cls_rgw_fsio_instance_head& ih,
		  const std::vector<cls_rgw_fsio_id>& sent,
		  cls_rgw_fsio_effects& fx)
{
  cls_rgw_fsio_ocnt_op op;
  op.sent = sent;
  return twice("fsio_ocnt_forget", fx, [&] {
    return on_cluster_instance("fsio_ocnt_forget", cls::rgw::method::fsio_ocnt_forget, inst, ih, fx, op,
			       [&] { return fsio::ocnt_forget(ih, sent, fx); });
  });
}

int m_remove_version(const std::string& inst, cls_rgw_fsio_instance_head& ih,
		     const fid_t& rr, fsio::remove_out& out,
		     cls_rgw_fsio_effects& fx)
{
  if (!cl.on) {
    return fsio::remove_version(ih, rr, out, fx);
  }
  const auto pre = fc::instance_obj(ih);
  const int r = fsio::remove_version(ih, rr, out, fx);
  cls_rgw_fsio_remove_version_op op;
  op.r = rr;
  op.marker = cl.marker;
  /* §2.5:  the instance head removed, and recreated with its open count
   * alone while the count keeps it */
  fc::Obj want;
  if (ih.exists && ih.ocnt) {
    want.exists = true;
    encode(*ih.ocnt, want.attrs[std::string(fc::OCNT)]);
  }
  ceph::buffer::list reply;
  const auto oid = cl.instance_oid(inst);
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_remove_version, enc(op), reply);
  cl.check("fsio_remove_version", oid, r, rc, pre, want, fx);
  if (r == 0 && rc == 0) {
    if (auto ret = dec<cls_rgw_fsio_remove_version_ret>("fsio_remove_version",
							 reply);
	ret && ret->keep_tail != out.keep_tail) {
      cl.reply_mismatch("fsio_remove_version", "keep_tail differs");
    }
  }
  return r;
}

/* §2.5, Y6, A13:  a version rewritten in place (a lifecycle or cloud-tier
 * transition, a restore, an admin rewrite):  fsio_replace_head's
 * supersede on its instance head, before RGW's write of the new content */
int m_rewrite_version(const std::string& inst, cls_rgw_fsio_instance_head& ih,
		      const fid_t& rr, fsio::remove_out& out,
		      cls_rgw_fsio_effects& fx)
{
  if (!cl.on) {
    return fsio::rewrite_version(ih, rr, false, out, fx);
  }
  const auto pre = fc::instance_obj(ih);
  const int r = fsio::rewrite_version(ih, rr, false, out, fx);
  cls_rgw_fsio_replace_op op;
  op.mode = static_cast<uint8_t>(fsio::replace_mode::SUPERSEDE);
  op.r = rr;
  op.marker = cl.marker;
  /* with an open count, the instance head recreated with it alone
   * (rewrite_instance);  without, the head path removes it, nothing kept.
   * RGW's write of the new content follows in its op */
  fc::Obj want;
  if (ih.ocnt) {
    want.exists = true;
    encode(*ih.ocnt, want.attrs[std::string(fc::OCNT)]);
  }
  if (ih.displaced_by && !FSIO_SKIP_CHECK(V_REWRITE_KEEPS_DISPLACED)) {
    want.exists = true;			// the tag kept (stage 3)
    want.attrs["user.rgw.fsio.displaced_by"] = fc::str_bl(*ih.displaced_by);
  }
  ceph::buffer::list reply;
  const auto oid = cl.instance_oid(inst);
  const int rc = cl.call(oid, pre, fx, cls::rgw::method::fsio_replace_head, enc(op), reply);
  cl.check("fsio_replace_head", oid, r, rc, pre, want, fx);
  if (rc == 0) {
    cl.count("fsio_replace_head(rewrite)");
  }
  if (r == 0 && rc == 0) {
    if (auto ret = dec<cls_rgw_fsio_replace_ret>("fsio_replace_head", reply);
	ret && ret->keep_tail != out.keep_tail) {
      cl.reply_mismatch("fsio_replace_head", "keep_tail differs");
    }
  }
  return r;
}


/* the sequenced calls, numbered per handle and kept for a resend (Z22).
 * A call takes the next number when it applies:  a failed call changes
 * nothing, so its number can be used again.  So a handle record's
 * last_seq always equals the handle's counter, and the state key leaves
 * both out (World::key) */
std::set<fid_t> drained_ids(const cls_rgw_fsio_head& h)
{
  std::set<fid_t> d;
  if (h.hdr) {
    for (const auto& e : h.hdr->chunk_sets) {
      if (e.drained) {
	d.insert(e.id);
      }
    }
  }
  return d;
}

int counted_join(cls_rgw_fsio_head& h, Gw& g, fsio::join_in& in,
		 fsio::join_out& out, cls_rgw_fsio_effects& fx)
{
  in.seq = g.seq + 1;
  int r = m_join(h, in, out, fx);
  g.resend.reset();
  if (r == 0) {
    g.seq = in.seq;
  }
  if (r == 0 && g.resent < cfg.resends) {
    g.resend = Resend{Counted::JOIN, in.seq, in.writer, in.nonce, in.expired,
		      in.instance};
  }
  return r;
}
int counted_leave(cls_rgw_fsio_head& h, Gw& g, const fid_t& cs, bool writer,
		  const boost::container::flat_set<uint64_t>& expired, fsio::leave_out& out,
		  cls_rgw_fsio_effects& fx,
		  const fsio::publish_intent* intent = nullptr,
		  bool handoff = false, bool discard = false, bool kept = false)
{
  const auto seq = g.seq + 1;
  int r = m_leave(h, hd(g), seq, cs, writer, expired, out, fx, intent,
		  handoff, discard, kept);
  if (r == 0 && out.drained && !FSIO_SKIP_CHECK(MULTI_DRAIN_HEADER_READ)) {
    g.owe_reread = 1;		// §3.4:  after the reply's drain, the header
  }
  if (r == 0 && out.held) {
    g.release_failed = 1;	// R6's grace, (g-a):  its access held, its
				// hint kept (`access_held`)
  }
  if (r == -CLS_RGW_ERR_FSIO_FENCED) {
    g.release_failed = 1;	// stale (ESTALE):  its state the pass's
  }
  g.resend.reset();
  if (r == 0) {
    g.seq = seq;
  }
  /* §4.1, C8 (b):  a write closed while the session continues */
  if (r == 0 && writer && !out.publishing && !handoff && !discard) {
    const auto* e = h.hdr ? h.hdr->find(out.left) : nullptr;
    if (e && e->is_shadow() && e->state == state::READY) {
      g.closed_on = out.left;
    }
  }
  if (r == 0 && out.kept) {
    g.kept = out.left;
  }
  if (r == 0 && g.resent < cfg.resends && !handoff) {
    Resend rs{Counted::LEAVE, seq, writer, 0, expired};
    rs.cs = cs;
    rs.kept = kept;
    if (intent) {
      rs.intent = *intent;
    }
    g.resend = rs;
  }
  return r;
}
int counted_rebind(cls_rgw_fsio_head& h, Gw& g, const fid_t& from,
		   const fid_t& to, uint32_t readers,
		   fsio::rebind_out* pout = nullptr)
{
  const auto seq = g.seq + 1;
  int r = m_rebind(h, hd(g), seq, from, to, readers, pout);
  g.resend.reset();
  if (r == 0) {
    g.seq = seq;
  }
  if (r == 0 && g.resent < cfg.resends) {
    Resend rs{Counted::REBIND, seq};
    rs.cs = from;
    rs.to = to;
    g.resend = rs;
  }
  return r;
}

/* §4.7 rule 6:  sequenced, as fsio_rebind */
int counted_rejoin(cls_rgw_fsio_head& h, Gw& g, fsio::rejoin_in& in,
		   fsio::rejoin_out& out, cls_rgw_fsio_effects& fx)
{
  in.seq = g.seq + 1;
  int r = m_rejoin(h, in, out, fx);
  g.resend.reset();
  if (r == 0) {
    g.seq = in.seq;
  }
  if (r == 0 && g.resent < cfg.resends) {
    Resend rs{Counted::REJOIN, in.seq};
    rs.cs = in.cs;
    rs.to = in.rcs;
    rs.readers = in.readers;
    rs.expired = in.expired;
    rs.instance = in.instance;
    g.resend = rs;
  }
  return r;
}

/* §4.1:  sequenced, as fsio_rebind */
int counted_construct(cls_rgw_fsio_head& h, Gw& g, fsio::construct_in& in,
		      fsio::construct_out& out, cls_rgw_fsio_effects& fx)
{
  in.seq = g.seq + 1;
  int r = m_construct(h, in, out, fx);
  if (r == 0 && out.drained && !FSIO_SKIP_CHECK(MULTI_DRAIN_HEADER_READ)) {
    g.owe_reread = 1;		// §3.4:  after the reply's drain, the header
  }
  g.resend.reset();
  if (r == 0) {
    g.seq = in.seq;
  }
  if (r == 0 && g.resent < cfg.resends) {
    Resend rs{Counted::CONSTRUCT, in.seq};
    rs.cs = in.cs;
    rs.expired = in.expired;
    rs.privileged = in.privileged;
    rs.parent_lineage = in.parent_lineage_tag;
    g.resend = rs;
  }
  return r;
}

enum ExPhase : uint8_t { EX_IDLE, EX_FF_PUBLISH, EX_FF_RECLONE, EX_FF_DECIDED,
  /* the fenced finalize's publish reads its tags first (§3.5, C1);
   * before VF_DECIDED, which begins the versioned phases */
  EX_FF_TAGS,
  /* versioned:  the fenced finalize as §4.2's sequence for `to` */
  VF_DECIDED, VF_CALL, VF_RECLONE, VF_WRITE, VF_LINK, VF_PUBLISH, VF_PLACE };

/* one FSIO expirer (§4.3).  Several run at once (FSIO_MODEL_EXPIRERS,
 * DECISIONS 2026-12-12:  recovery is overlap-tolerant), each its own
 * incarnations from base(e), a crash its next */
struct Expirer {
  ExPhase ex = EX_IDLE;
  fid_t to, from;
  uint64_t inc = EXPIRER;        // its incarnation;  each crash a new one
  int crashes = 1;               // crashes allowed
  std::string tags;              // EX_FF_TAGS:  the tags it evaluated
  std::string inst, token;       // a versioned finalize's `to`
  std::string aborted;           // the claim it aborted (V1)
  oa::Time now = 0;              // a versioned finalize's attributes' time
  /* FSIO_MODEL_REARM:  whom the listing behind its decision omitted;  a
   * ready shadow's finalize, those of them declared dead (invariant 18) */
  boost::container::flat_set<uint64_t> omitted;

  static uint64_t base(size_t e) { return EXPIRER + 50 * e; }
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(static_cast<uint8_t>(ex), bl); encode(to, bl); encode(from, bl);
    encode(inc, bl); encode(crashes, bl); encode(tags, bl);
    encode(inst, bl); encode(token, bl); encode(aborted, bl);
    encode(now, bl); encode(omitted, bl);
  }
};

/* §9 (R1):  the stand-in actor whose writes end a dead gateway's lock
 * state (see lk_drop) */
constexpr uint64_t RECOVERER = 200;

/* with two expirers, the lock recoverers (DECISIONS 2026-12-12):  each
 * decides a takeover or a window's end from a read, then writes what it
 * planned, the other free to act between;  incarnations from base(r) */
struct Recov {
  uint64_t inc = RECOVERER;
  uint64_t seq = 0;              // its lock writes' sequence
  uint64_t dead = 0;             // the gateway whose rows it decided on
  /* 1 a takeover, 2 a window's end;  by the key (ends_by_key()):  2
   * declared_by, 3 ENDED (R4's with the drops), 5 the drops, 4 the key */
  uint8_t kind = 0;
  cls_rgw_fsio_lockf_delta plan; // the removals it planned
  uint64_t ver = 0;              // R6:  the window record's version read
  /* FSIO_MODEL_PASSES:  whether it has passed, the listing its last pass
   * took, and the incarnations its passes presumed dead */
  uint8_t passed = 0;
  boost::container::flat_set<uint64_t> last_live, presumed;
  /* FSIO_MODEL_R4:  each presumed incarnation's key `rearms`, read by the
   * pass before its listing (X29) */
  std::map<uint64_t, uint32_t> pass_rearms, pass_gen;
  /* the last of its handles its hints named, read before that listing:
   * what an expiry of this recoverer's names */
  std::map<uint64_t, uint64_t> pass_handle;
  uint8_t died = 0;              // FSIO_MODEL_R6_REARM:  once already

  static uint64_t base(size_t r) { return RECOVERER + 50 * r; }
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(inc, bl); encode(seq, bl); encode(dead, bl); encode(kind, bl);
    plan.encode(bl); encode(ver, bl);
    encode(passed, bl); encode(last_live, bl); encode(presumed, bl);
    encode(pass_rearms, bl); encode(pass_gen, bl); encode(pass_handle, bl);
    encode(died, bl);
  }
};

/* R6 (DECISIONS 2026-12-12):  a dead incarnation's reclaim-window record,
 * fsio.reclaim_window.<incarnation>:  every change asserts its version */
enum RWinState : uint8_t { RW_OPEN = 1, RW_SUCCEEDED = 2, RW_ENDED = 3 };
struct RWin {
  RWinState state = RW_OPEN;
  uint64_t runner = 0;           // the recoverer, or the successor
  uint64_t ver = 1;
  /* FSIO_MODEL_R4:  the highest generation it covers;  its drops never
   * go above it */
  uint32_t max_gen = 0;
  /* ghost, FSIO_MODEL_R6_REARM:  the incarnation's lapses as the runner's
   * clock on it started */
  uint8_t lapses = 0;
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(static_cast<uint8_t>(state), bl); encode(runner, bl);
    encode(ver, bl); encode(max_gen, bl); encode(lapses, bl);
  }
};

/* FSIO_MODEL_R4:  an incarnation's key in fsio.incarnations, by round 12
 * (inflight/locking-r4-lapse-v13.md 3.1):  its live generation, the
 * count of its rearms, and a peer's record that it is ending it */
constexpr uint32_t R4_ALL_GENS = 0xffffffff;
/* the model's generations stay below this (a presumption, then a
 * revoke-everything), so "every generation" is enumerable */
constexpr uint32_t R4_GEN_LIMIT = 4;
struct R4Key {
  uint32_t gen = 0;
  uint32_t rearms = 0;
  uint64_t eb_writer = 0;        // declared_by's writer, 0 none
  uint32_t eb_max = 0;           // declared_by's max_gen
  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(gen, bl); encode(rearms, bl); encode(eb_writer, bl);
    encode(eb_max, bl);
  }
};

struct World {
  std::optional<multigw::State> multigw;	// FSIO_MODEL_MULTIGW
  std::optional<rec::State> rec;	// FSIO_MODEL_REC
  cls_rgw_fsio_head head;
  std::set<std::string> storage;
  std::map<std::string, std::string> records;    // R<r> -> manifest token
  std::map<std::string, std::string> pms;        // S<id> -> pseudo-manifest token
  std::set<std::string> fenced;                  // shadows whose chunks carry the fence
  std::vector<std::vector<std::string>> gcq;
  std::vector<Gw> gws;
  int s3_budget = 0;
  uint8_t del_phase = 0;
  std::string del_tag, del_tok;
  /* §3.9 (DECISIONS 2026-12-05):  an S3 tagging call between its read
   * and its fsio_s3_setattrs:  1 a put, 2 a delete;  the tags it read */
  uint8_t tag_phase = 0;
  ceph::buffer::list tag_read;
  /* ghost:  an NFS unlink removed the name, which nothing has made again
   * (an S3 write, a publish, or the head gone) */
  uint8_t unlinked = 0;
  std::vector<Expirer> xs{1};    // the FSIO expirers
  std::vector<Recov> recovs;     // two expirers:  the lock recoverers
  std::map<uint64_t, RWin> rwins;  // R6:  by dead incarnation
  /* (B′):  the open records the state index holds, by the incarnation
   * and client index whose open it was */
  std::set<std::pair<uint64_t, uint8_t>> crecs;
  /* R6's grace, (g-a):  incarnations whose reclaim window, or successor's
   * grace, has ended:  no key and no window, as a pass reads them */
  std::set<uint64_t> windows_over;
  /* recovery core 1.1:  incarnations a replacement on their node declared
   * dead at once (declared_by in the key), their windows running from then */
  std::set<uint64_t> replaced;
  /* FSIO_MODEL_PASSES:  the incarnations the watchers list (a crashed
   * one until its watch lapses), and fsio.incarnations' keys
   * (DECISIONS 2026-12-13) */
  boost::container::flat_set<uint64_t> watches, incs;
  /* FSIO_MODEL_R4:  the keys' values, by incarnation (`incs` their set) */
  std::map<uint64_t, R4Key> r4keys;
  /* FSIO_MODEL_PASSES:  incarnations a window's end removed from their
   * node's record (DECISIONS 2026-12-13, (a)) */
  boost::container::flat_set<uint64_t> swept;
  /* FSIO_MODEL_LOCK_MANDATORY:  dead incarnations whose takeover removed
   * their writer opens (fsio_fenced_finalize) and has yet to fence their
   * chunks (finalize_own()):  until then a late write of theirs lands */
  boost::container::flat_set<uint64_t> finalizing;
  std::map<std::string, int> acked;              // shadow -> writes acked
  /* D6:  the shadows with an acknowledged data write (acked counts a
   * create's acknowledgement too) */
  std::set<std::string> data_acked;
  std::map<std::string, std::string> base;       // shadow -> token cloned from
  /* storage -> the data it holds, where that is another token's:  an
   * in-place rewrite moves a version's data to new storage unchanged
   * (§2.5, Y6).  What a reader sees compares data;  what must stay alive
   * compares storage */
  std::map<std::string, std::string> same_data;
  /* the recovery core 2.1:  per shadow, its record's time:  its writers'
   * last data write, which the publish takes (FSIO_MODEL_ATTRS) */
  std::map<std::string, oa::Time> rec_time;
  std::string data(const std::string& s) const {
    auto i = same_data.find(s);
    return i == same_data.end() ? s : i->second;
  }
  std::map<std::string, std::string> recloned;   // to -> from
  std::map<std::string, int> published;          // shadow -> times published
  /* §3.5, A.1, FSIO_MODEL_TAGS ghosts:  content token -> the tags it
   * last had as the head's content, so its tags as of its replacement;
   * shadow -> the content it was built from;  record -> the head's content
   * it retired */
  std::map<std::string, std::string> content_tags;
  std::map<std::string, std::string> parent_content;
  std::map<std::string, std::string> rcontent;
  uint64_t next_c = 1, next_r = 1000, next_tag = 1, next_nonce = 1;
  /* versioned */
  std::map<std::string, Version> versions;       // "I<n>"
  std::string olh_cur;                           // "" a delete marker
  std::set<Hint> hints;                          // the FSIO state index (§2.7)
  boost::container::flat_set<uint64_t> graced;                     // incarnations past their grace (§4.3)
  std::set<std::string> creates;                 // shadows a create made (Z24)
  bool suspended = false;                        // versioning suspended (§2.5a)
  uint64_t olh_epoch = 0, next_i = 2, next_epoch = 1;
  /* FSIO_MODEL_ATTRS:  the attribute core's state, and the oracle's as
   * ghost state;  a session is a shadow to the core, a number to the
   * oracle, a fenced finalize's `to` taking its `from`'s;  a logical
   * clock */
  oa::State oattrs;
  /* stage 3 (vattrs), ghost:  each no-target change an OLH call
   * returned success for, by the parent lineage tag of each session it
   * must reach and the attribute, with the op's time:  held while such a
   * session lives (V_NO_TARGET_HELD) */
  std::map<std::pair<std::string, std::string>, ceph::real_time> nt_held;
  std::map<fid_t, oa::SessionId> osession;
  oa::SessionId next_osession = 1;
  oa::Time clock = 0;
  /* stage 3 (vattrs):  each linked version's oracle id;  a removed
   * version's attributes by its lineage, as its §2.5 sibling keeps them
   * (the model's instance head is reset);  the oracle off once versioning
   * was suspended, which it does not model */
  std::map<std::string, oa::VersionId> oversion;
  std::map<std::string, cls_rgw_fsio_attrs> sibs;
  bool ooff = false;
  /* the newest delete marker's epoch:  current when no version is newer */
  uint64_t marker_epoch = 0;
  /* ghost:  drained chunk set -> the action that set its drained, which
   * a leak's message names */
  std::map<fid_t, std::string> drain_origin;
  /* ghost (FSIO_MODEL_OVERWRITE):  per shadow, the parent size it was built
   * with, and the head's identity (the oracle's) when a call of the
   * session's first started below it */
  std::map<fid_t, uint64_t> overwrite_parent;
  std::map<fid_t, oa::Identity> overwrite_ident;
  /* versioned:  the version the session overwrote, and per identity
   * attribute the values a linearization allows its overwrite identity:
   * the last returned change's, or one still under way */
  std::map<fid_t, std::string> overwrite_inst;
  std::map<fid_t, std::map<std::string, std::set<int64_t>>> overwrite_okay;

  /* a gateway passes a fresh nonce with every fsio_join, used only if
   * the call creates the header (§2.2, §3.1):  the next one is available, and taken
   * when it was used */
  uint64_t nonce_for_join() const { return next_nonce; }
  void took_nonce() {
    if (head.hdr && head.hdr->nonce == next_nonce) {
      ++next_nonce;
    }
  }

  std::string key() const {
    using ceph::encode;
    ceph::buffer::list bl;
    if (rec) {
      rec->key(bl);
      return bl.to_str();
    }
    if (multigw) {
      multigw->key(bl);
      return bl.to_str();
    }
    if (cfg.locks) {
      const auto now = head.lockf ? std::optional{head.lockf->version} :
	std::nullopt;
      for (const auto& g : gws) {
	const auto rv = g.lk->rec ? std::optional{g.lk->rec->version} :
	  std::nullopt;
	encode(g.lk->cached && rv == now, bl);
      }
    }
    /* a handle record's last_seq equals its handle's counter (Z22,
     * counted_join), so neither is part of the state */
    if (head.opens.empty() && head.olh_instance.empty() && !head.olh_removed &&
	!head.lockf) {
      encode(head, bl);
    } else {
      /* what the OLH names is olh_cur's, set before a call that reads it */
      auto h = head;
      h.olh_instance.clear();
      h.olh_removed = false;
      /* a write is either the newest its gateway applied, or newer:  the
       * Lk's `applied` says which;  a cached record and a write's expected
       * version are the record's, or stale (above) */
      if (h.lockf) {
	h.lockf->version.seq = 0;
      }
      for (auto& [i, o] : h.opens) {
	o.lockf_seq = 0;		// as the lock record's:  `applied`
	for (auto& [k, ho] : o.handles) {
	  ho.last_seq = 0;
	}
	/* a kept seq is the handle's counter, or behind it */
	for (auto& [k, v] : o.seqs) {
	  auto g = std::find_if(gws.begin(), gws.end(), [&](const Gw& x) {
	    return x.inc == i && x.handle == k;
	  });
	  v = g != gws.end() && g->seq == v ? 1 : 2;
	}
      }
      encode(h, bl);
    }
    encode(storage, bl); encode(records, bl);
    encode(pms, bl); encode(fenced, bl);
    encode(gcq, bl);
    if (cfg.r4 || cfg.r6_rearm) {	// a successor beside its zombie adds a slot
      encode(static_cast<uint32_t>(gws.size()), bl);
    }
    for (auto& g : gws) g.encode(bl);
    encode(s3_budget, bl); encode(del_phase, bl); encode(del_tag, bl);
    encode(del_tok, bl); encode(unlinked, bl);
    encode(tag_phase, bl); encode(tag_read, bl);
    for (const auto& x : xs) x.encode(bl);
    for (const auto& r : recovs) r.encode(bl);
    encode(static_cast<uint32_t>(rwins.size()), bl);
    for (const auto& [inc, r] : rwins) {
      encode(inc, bl);
      r.encode(bl);
    }
    encode(windows_over, bl);
    encode(replaced, bl);
    encode(static_cast<uint32_t>(crecs.size()), bl);
    for (const auto& [inc, ci] : crecs) {
      encode(inc, bl);
      encode(ci, bl);
    }
    encode(watches, bl); encode(incs, bl); encode(swept, bl);
    encode(finalizing, bl);
    encode(static_cast<uint32_t>(r4keys.size()), bl);
    for (const auto& [inc, k] : r4keys) {
      encode(inc, bl);
      k.encode(bl);
    }
    encode(acked, bl); encode(data_acked, bl); encode(base, bl);
    encode(recloned, bl);
    encode(same_data, bl);
    encode(rec_time, bl);
    encode(published, bl);
    encode(content_tags, bl); encode(parent_content, bl);
    encode(rcontent, bl);
    encode(next_c, bl); encode(next_r, bl); encode(next_tag, bl);
    encode(next_nonce, bl);
    encode(static_cast<uint32_t>(versions.size()), bl);
    for (auto& [i, v] : versions) {
      encode(i, bl);
      v.encode(bl);
    }
    encode(olh_cur, bl); encode(olh_epoch, bl); encode(next_i, bl);
    encode(static_cast<uint32_t>(hints.size()), bl);
    for (const auto& h : hints) h.encode(bl);
    encode(graced, bl); encode(suspended, bl); encode(creates, bl);
    encode(next_epoch, bl);
    encode(marker_epoch, bl);
    if (cfg.vattrs) {
      encode(nt_held, bl);
      encode(oversion, bl); encode(sibs, bl); encode(ooff, bl);
      encode(oattrs.next_version, bl); encode(oattrs.next_lineage, bl);
      encode(static_cast<uint32_t>(oattrs.versions.size()), bl);
      for (const auto& v : oattrs.versions) {
	encode(v.id, bl); encode(v.marker, bl); encode(v.lineage, bl);
	encode(v.epoch, bl); encode(fsio_attr::to_core(v.attrs), bl);
      }
      encode(static_cast<uint32_t>(oattrs.sessions.size()), bl);
      for (const auto& [id, se] : oattrs.sessions) {
	encode(id, bl); encode(se.replaced, bl); encode(se.built, bl);
	encode(se.parent, bl); encode(se.parent_lineage, bl);
	encode(static_cast<uint32_t>(se.changes.size()), bl);
	for (const auto& c : se.changes) {
	  encode(fsio_attr::to_core(c.change), bl); encode(c.no_target, bl);
	}
	encode(se.publishing.has_value(), bl);
	if (se.publishing) {
	  encode(fsio_attr::to_core(*se.publishing), bl);
	}
	encode(se.publishing_replaced, bl);
      }
      encode(static_cast<uint32_t>(oattrs.removed.size()), bl);
      for (const auto& [id, v] : oattrs.removed) {
	encode(id, bl); encode(fsio_attr::to_core(v.attrs), bl);
      }
      encode(osession, bl); encode(next_osession, bl); encode(clock, bl);
    }
    if (cfg.attrs) {
      encode(fsio_attr::to_core(oattrs.head), bl); encode(oattrs.exists, bl);
      encode(oattrs.lineage, bl); encode(oattrs.next_lineage, bl);
      encode(static_cast<uint32_t>(oattrs.sessions.size()), bl);
      for (const auto& [id, se] : oattrs.sessions) {
	encode(id, bl); encode(se.replaced, bl);
	encode(fsio_attr::to_core(se.view), bl);
	encode(se.unpriv_written, bl); encode(se.last_write, bl);
	encode(se.built, bl);
      }
      encode(osession, bl); encode(next_osession, bl); encode(clock, bl);
    }
    encode(drain_origin, bl);
    encode(overwrite_parent, bl);
    encode(static_cast<uint32_t>(overwrite_ident.size()), bl);
    for (const auto& [s, i] : overwrite_ident) {
      encode(s, bl);
      encode(i.present, bl); encode(i.uid, bl); encode(i.gid, bl);
      encode(i.mode, bl);
    }
    encode(overwrite_inst, bl);
    encode(overwrite_okay, bl);
    return bl.to_str();
  }

  /* a gateway's list of presumed-dead incarnations:  never its own, which
   * it cannot know (a partitioned gateway does not see itself presumed
   * dead;  one that reconnects is a new incarnation) */
  /* whose state a gateway's call may take as it passes (recovery core
   * 1.1:  declared dead only;  takeable()) */
  boost::container::flat_set<uint64_t> dead_for(const Gw& g) const;
  boost::container::flat_set<uint64_t> dead() const {
    boost::container::flat_set<uint64_t> d;
    for (auto& g : gws) {
      if (!g.alive || g.zombie) d.insert(g.inc);
      if (g.rearmed_from && g.rearmed_from != REARM_SAME) {
	d.insert(g.rearmed_from);
      }
      if (g.lk) {
	d.insert(g.lk->preds.begin(), g.lk->preds.end());
      }
    }
    /* FSIO_MODEL_R4:  a predecessor rearmed beside its successor is live */
    if (cfg.r4 || cfg.r6_rearm) {
      for (auto& g : gws) {
	if (g.alive && !g.zombie) d.erase(g.inc);
      }
    }
    for (size_t e = 0; e < xs.size(); ++e) {
      for (auto i = Expirer::base(e); i < xs[e].inc; ++i) {
	d.insert(i);
      }
    }
    return d;
  }
  /* an S3 object on the head:  an OLH's ID tag (8i) is not one, unless
   * the null version's content is there (§2.5a) */
  bool head_real() const {
    return head.exists && !head.id_tag.empty() &&
      (!head.olh || head.manifest.length());
  }
  std::string head_tok() const { return head_real() ? tok(head.manifest) : ""; }
};


struct Action {
  std::string name;
  std::function<std::optional<std::string>(World&)> run;  // a violation, if any
  bool failure = false;          // a crash or partition:  optional, never work
  bool pass = false;             // the expirer's pass on the head (§4.3)
};

bool kept_count_published(const cls_rgw_fsio_head& h, const fid_t& cs);

/* §4.3:  what a gateway holds on the head, which its open hint
 * covers:  opens, and a step under way (a publish, a drain) until the
 * call that releases it */
bool holds_head(const Gw& g)
{
  if (FSIO_SKIP_CHECK(OPEN_HINT_HELD_UNTIL_RELEASED)) {
    return !g.opens.empty();
  }
  /* §4.1, C8 (b):  and a closed writer's kept reader count */
  return !g.opens.empty() || g.step != NONE || g.kept ||
    !g.owe_drains.empty() || g.owe_reread;
}

/* the dead incarnations whose hints lead the expirer to the head:  any on
 * the head, and publish hints on instance heads, whose rule runs
 * fsio_expire on the OLH first (§4.3) */
bool head_reached(const World& w, const boost::container::flat_set<uint64_t>& dead)
{
  for (const auto& h : w.hints) {
    if (dead.count(h.incarnation) &&
	(h.target == HintTarget::HEAD || h.kind == HintKind::PUBLISH)) {
      return true;
    }
  }
  return false;
}

/* the actions added from here to the end of scope are the pass's */
struct MarkPass {
  std::vector<Action>& acts;
  size_t from;
  ~MarkPass() {
    for (auto i = from; i < acts.size(); ++i) {
      acts[i].pass = true;
    }
  }
};

/* the manifest a shadow's chunks are named by, found as the design says
 * (§2.2, §2.4):  the pseudo-manifest on its shadow head */
std::optional<std::string> design_manifest(const World& w,
					   const cls_rgw_fsio_chunk_set& e)
{
  auto s = sname(e.id);
  if (!w.storage.count(s) || !w.pms.count(s)) {
    return std::nullopt;
  }
  return w.pms.at(s);
}

std::optional<std::string> check_manifest(const World& w, const fid_t& cs,
					  const char* who)
{
  const auto* e = w.head.hdr ? w.head.hdr->find(cs) : nullptr;
  if (!e) {
    return fmt::format("{}: no entry for shadow {}", who, sname(cs));
  }
  auto s = sname(cs);
  auto truth = w.base.count(s) ? w.base.at(s) : std::string{};
  auto m = design_manifest(w, *e);
  if (!m) {
    return fmt::format("{}: manifest for {} not found (base {})", who, s,
		       truth);
  }
  if (*m != truth) {
    return fmt::format("{}: manifest for {} is {}, chunks named from {}",
		       who, s, *m, truth);
  }
  return std::nullopt;
}

void apply_clones(World& w, const cls_rgw_fsio_effects& fx,
		  const std::string& head_tok)
{
  for (const auto& c : fx.clones) {
    if (c.role == 'G') {
      auto rn = rname(c.r);
      w.storage.insert(rn);
      /* the record as the core wrote it:  the head's manifest, or none
       * for a tail-keeping write (§3.6, Y2) */
      w.records[rn] = c.record.manifest.length() ? head_tok : "";
      if (cfg.tags) {
	w.rcontent[rn] = head_tok;
      }
    } else if (c.role == 'a' || c.role == 'd') {
      w.pms[sname(c.r)] = tok(c.pm);
    }
  }
}

/* a tags token as the head holds it:  absent tags an empty list */
ceph::buffer::list tags_bl(const std::string& t)
{
  return t.empty() ? ceph::buffer::list{} : tok_bl(t);
}

/* §3.5, A.1:  the tags a publish keeps, as the design states it:  the
 * head's when its content is still the one the shadow was built from,
 * else that content's as of its replacement;  stated apart from the
 * core's fsio_publish_tags(), on the ghosts, not the core's lineage tags */
std::string design_tags(const World& w, const std::string& s)
{
  const auto p = w.parent_content.find(s);
  if (p == w.parent_content.end()) {
    return {};
  }
  if (w.head_tok() == p->second) {
    return tok(w.head.tags);
  }
  const auto t = w.content_tags.find(p->second);
  return t == w.content_tags.end() ? std::string{} : t->second;
}

/* round 16, H1:  a kept undo of an upgrade only weakens:  where its owner
 * still holds the range for writing, it holds it for reading;  anywhere
 * else, its row gone or the upgrade never landed, there is nothing to undo.
 * It adds nothing, so (g3) does not ask for its open.  A stand-in:  the
 * undo's LOCKs, the class's own op at R4's build, resolved against the
 * table they meet */
std::vector<cls_rgw_fsio_lockf_delta> r4_resolve_undos(
  const cls_rgw_fsio_head& h,
  const std::vector<cls_rgw_fsio_lockf_delta>& earlier)
{
  auto out = earlier;
  if (!cfg.r4_late || FSIO_SKIP_CHECK(R4_UNDO_ONLY_WEAKENS)) {
    return out;
  }
  auto t = h.lockf ? h.lockf->table : rgw::fsio::lock_table{};
  for (auto& d : out) {
    std::erase_if(d.lock_ops, [&t](const auto& op) {
      if (op.op != rgw::fsio::lock_op::LOCK) {
	return false;
      }
      const auto o = t.owners().find(op.owner);
      /* an undo's ranges are a byte each, the last with its tail */
      return o == t.owners().end() ||
	!o->second.write.contains(op.range.posix_interval().first);
    });
    if (d.apply_to(t) < 0) {
      break;				// the class's to report
    }
  }
  return out;
}

int lockf_exec(cls_rgw_fsio_head& h, fsio::lockf_in in, fsio::lockf_out& out,
	       cls_rgw_fsio_effects& fx)
{
  in.earlier = r4_resolve_undos(h, in.earlier);
  return fsio::lockf_apply(h, in, out, fx);
}

/* after each action:  the head's content's tags, as they now are */
void note_tags(World& w)
{
  if (cfg.locks) {
    return;
  }
  if (cfg.tags && w.head_real()) {
    w.content_tags[w.head_tok()] = tok(w.head.tags);
  }
}

/* D6 amended:  the name made again ends what an NFS unlink did */
void note_unlinked(World& w)
{
  if (w.head_real() || !w.head.exists ||
      (w.head.hdr && w.head.hdr->created)) {
    w.unlinked = 0;			// a creation makes the name again too
  }
}

/* which action drained each chunk set */
void note_drains(World& w, const std::set<fid_t>& before,
		 const std::string& action)
{
  const auto now = drained_ids(w.head);
  std::erase_if(w.drain_origin, [&](const auto& kv) {
    return !now.count(kv.first);
  });
  for (const auto& id : now) {
    if (!before.count(id)) {
      w.drain_origin[id] = action;
    }
  }
}

/* §3.5, C1:  the tags the publish will keep, as the gateway reads them:
 * fsio_publish_tags() on the head and the shadow's parent lineage tag */
std::string read_publish_tags(const World& w, const fid_t& cs)
{
  std::optional<std::string> parent;
  if (w.head.hdr) {
    if (const auto* e = w.head.hdr->find(cs); e && e->shadow) {
      parent = e->shadow->parent_lineage_tag;
    }
  }
  return tok(fsio_publish_tags(w.head.lineage_tag, w.head.tags,
			       w.head.replaced, parent));
}

/* FSIO_MODEL_ATTRS:  the oracle's session for a shadow */
oa::SessionId osid(World& w, const fid_t& cs)
{
  auto [i, added] = w.osession.try_emplace(cs, w.next_osession);
  if (added) {
    ++w.next_osession;
  }
  return i->second;
}

oa::Time tick(World& w)
{
  w.clock += 2;
  return w.clock;
}

/* stage 3 (vattrs):  the oracle followed, until versioning is suspended */
bool oracle_on(const World& w)
{
  return cfg.vattrs && !w.ooff;
}

/* the head's attributes as the core keeps them on the head (its S3 tags
 * the head's own), and the oracle's, agree;  an S3 object is a head with
 * an ID tag */
std::optional<std::string> attr_check(const World& w, const std::string& after)
{
  auto a = w.head.attrs;
  a.tags.clear();
  a.tags.append(tok(w.head.tags));	// the oracle's form of the head's
  const auto got = fsio_attr::to_oracle(a);
  const bool object = w.head_real();
  if (got != w.oattrs.head || object != w.oattrs.exists) {
    return fmt::format("attributes after {}:  the core's head {} (object "
		       "{:d}), the oracle's {} (object {:d})", after,
		       fsio_attr::show(got), object,
		       fsio_attr::show(w.oattrs.head), w.oattrs.exists);
  }
  return std::nullopt;
}

/* a writer's join:  the session begins, if it is the first;  a join
 * that created the name gave the created head its lineage tag (§3.1
 * step 0) */
void attr_join(World& w, const Gw& g, const fid_t& cs)
{
  if (!cfg.attrs) {
    return;
  }
  oa::apply(w.oattrs, oa::Join{osid(w, cs), static_cast<oa::HandleId>(g.inc), true});
}

std::optional<std::string> attr_write(World& w, const Gw& g, const fid_t& cs,
				      bool privileged)
{
  if (!cfg.attrs) {
    return std::nullopt;
  }
  const auto now = tick(w);
  /* the recovery core 2.1:  the write's time reaches the session's record
   * at its writer's next barrier, the close among them:  the session's last
   * write.  A writer no longer bound to the shadow records nothing there */
  const auto* e = w.head.hdr ? w.head.hdr->find(cs) : nullptr;
  const auto* oc = w.head.find(hd(g));
  const bool reported = e && e->shadow && oc && oc->chunk_sets.count(cs) &&
    oc->chunk_sets.at(cs).writers > 0;
  if (reported) {
    auto& t = w.rec_time[sname(cs)];
    t = std::max(t, now);
  }
  /* §4.6, A.8:  an unprivileged one's conditional clear, a call of its
   * own, sent whatever the gateway's cache shows */
  if (!privileged) {
    fsio::setattrs_in in;
    in.expected_id_tag = w.head.id_tag;
    in.id_tag = w.head.id_tag.empty() ? "" :
      fmt::format("t{}", w.next_tag++);
    in.now = fsio_attr::rt(now);
    in.head_mtime = fsio_attr::rt(now - 1);	// the op's must exceed it
    in.clear_setid = cs;
    if (int r = m_setattrs(w.head, in); r < 0) {
      return fmt::format("the conditional setid clear for {}:  {}", sname(cs),
			 r);
    }
  }
  oa::apply(w.oattrs, oa::DataWrite{osid(w, cs), static_cast<oa::HandleId>(g.inc),
				    privileged, now, now - 1, reported});
  return attr_check(w, fmt::format("a write to {}", sname(cs)));
}

/* a publish of the session of `cs`:  what the core publishes must be
 * what the oracle does (§3.5's "At the publish") */
std::optional<std::string> attr_publish(World& w, const fid_t& cs,
					oa::Time now)
{
  if (!cfg.attrs) {
    return std::nullopt;
  }
  const auto s = sname(cs);
  const auto sid = osid(w, cs);
  if (!w.oattrs.sessions.count(sid)) {
    return fmt::format("{} published, no writer's join began its attribute "
		       "session", s);
  }
  oa::Published want;
  oa::apply(w.oattrs, oa::Publish{sid, "nfs", now}, &want);
  auto a = w.head.attrs;
  a.tags.clear();
  a.tags.append(tok(w.head.tags));	// the oracle's form of the head's
  const auto g = fsio_attr::to_oracle(a);
  if (g != want.attrs) {
    return fmt::format("attributes of {}'s publish:  the core's {}, the "
		       "oracle's {} (replaced {:d})", s, fsio_attr::show(g),
		       fsio_attr::show(want.attrs), want.replaced);
  }
  return attr_check(w, fmt::format("the publish of {}", s));
}

/* §4.1:  the session moves to the shadow, its parent lineage tag from
 * what the shadow is built from:  a retired entry's leaf clone, or the
 * head (after a tail-keeping supersede, its record re-keyed) */
void attr_construct(World& w, const cls_rgw_fsio_head& before,
		    const fid_t& from, const fid_t& to)
{
  if (!cfg.attrs && !cfg.vattrs) {
    return;
  }
  if (!w.osession.count(to)) {
    const auto sid = osid(w, from);
    w.osession[to] = sid;		// else it joined the session there
  }
}

/* §3.7:  a fenced finalize's `to` continues the session of `from` */
void attr_finalize(World& w, const fid_t& from, const fid_t& to)
{
  if (!cfg.attrs && !cfg.vattrs) {
    return;
  }
  const auto sid = osid(w, from);
  w.osession[to] = sid;
}

/* §3.8 (b):  an abandon sends the writers moved into `s` back to their
 * generation's chunk set, and their attribute session with them, unless a
 * later join began one there;  with none sent back it is discarded */
void attr_abandon(World& w, const cls_rgw_fsio_head& before, const fid_t& s)
{
  if (!cfg.attrs) {
    return;
  }
  std::optional<fid_t> back;
  for (const auto& [inc, rec] : before.opens) {
    for (const auto& [hdl, o] : rec.handles) {
      auto c = o.chunk_sets.find(s);
      if (c == o.chunk_sets.end() || !c->second.writers) {
	continue;
      }
      auto ai = w.head.opens.find(inc);
      if (ai == w.head.opens.end()) {
	continue;
      }
      auto ah = ai->second.handles.find(hdl);
      if (ah == ai->second.handles.end()) {
	continue;
      }
      for (const auto& [id, b] : ah->second.chunk_sets) {
	if (b.writers && id != s) {
	  back = id;
	}
      }
    }
  }
  if (back && !w.osession.count(*back)) {
    attr_finalize(w, s, *back);
  }
  /* the abandoned shadow's writers never wrote:  its session is no
   * longer built, whether they were sent back or the open failed;  sent
   * to the current published content, it moves to it, as the core's
   * writers do (D4) */
  const auto* be = back && w.head.hdr ? w.head.hdr->find(*back) : nullptr;
  const bool to_current = be && be->state == state::PUBLISHED;
  std::set<oa::SessionId> done;
  for (const auto& cs : {std::optional<fid_t>{s}, back}) {
    if (!cs) {
      continue;
    }
    if (auto oi = w.osession.find(*cs); oi != w.osession.end() &&
	w.oattrs.sessions.count(oi->second) && done.insert(oi->second).second) {
      oa::apply(w.oattrs, oa::Abandon{oi->second, to_current});
    }
  }
}

/* another writer's write:  the core's supersede or removal ran in the
 * action's head write (§3.6);  RGW's write then leaves the head's
 * attributes as the oracle's "What the other writers do" says */
std::optional<std::string> attr_other(World& w, const oa::Event& e,
				      bool removal, const char* what)
{
  if (!cfg.attrs) {
    return std::nullopt;
  }
  oa::apply(w.oattrs, e);
  if (!removal) {
    w.head.attrs = fsio_attr::to_core(w.oattrs.head);	// RGW's write
  }
  return attr_check(w, what);
}

/* an S3 PUT's attributes, its tags the head's (FSIO_MODEL_TAGS) */
oa::Attrs s3_request(const World& w, uint32_t uid, uint32_t mode)
{
  oa::Attrs a;
  a.identity = oa::Identity{uid, uid, mode};
  a.user_meta = {{"user.rgw.x-amz-meta-from", "s3"}};	// an RGW name
  a.tags = tok(w.head.tags);
  return a;
}

/* versioned (vattrs):  an S3 PUT whose ACL grants another reader, so an
 * unreplaced publish (the head's grants kept) and a replaced one (the PUT
 * default) differ (§3.5) */
oa::Attrs s3_request_v(const World& w)
{
  oa::Attrs a = s3_request(w, 0, 0644);
  a.acl = oa::put_default_acl("s3");
  a.acl.grants["reader"] = "READ";
  return a;
}

void apply_remove_head(World& w, const cls_rgw_fsio_effects& fx)
{
  if (fx.remove_head) {
    w.head = cls_rgw_fsio_head{};
    if (cfg.attrs) {
      oa::apply(w.oattrs, oa::Removed{});	// its attributes with it
    }
  }
}

std::vector<std::string> drain_objects(const World& w,
				       const cls_rgw_fsio_chunk_set& e)
{
  if (e.manifest_at == at::CLONE && e.clone) {
    auto rn = rname(*e.clone);
    std::vector<std::string> v{rn};
    if (w.records.count(rn) && !w.records.at(rn).empty()) {
      v.push_back(w.records.at(rn));
    }
    return v;
  }
  if (e.manifest_at == at::SHADOW) {
    return {sname(e.id)};
  }
  return {};
}

/* §3.4:  a drained chunk set's GC entry and fsio_forget, sent by the
 * caller whose call drained it, and any it lets drain in turn */
void send_drains(World& w, std::vector<fid_t> ids)
{
  cls_rgw_fsio_effects fx;
  for (size_t k = 0; k < ids.size(); ++k) {
    const auto* e = w.head.hdr ? w.head.hdr->find(ids[k]) : nullptr;
    if (!e) {
      continue;
    }
    w.gcq.push_back(drain_objects(w, *e));
    cls_rgw_fsio_effects f2;
    std::optional<fid_t> next;
    m_forget(w.head, ids[k], f2, &next);
    fx.remove_head |= f2.remove_head;
    if (next) {
      ids.push_back(*next);
    }
  }
  apply_remove_head(w, fx);
}

/* §2.5a:  a suspended bucket's write replaces the null version on the head
 * and makes it current */
void set_null_version(World& w, const std::string& tail)
{
  Version v;
  v.ih.exists = true;
  v.ih.id_tag = w.head.id_tag;
  v.ih.manifest = tok_bl(tail);
  v.tail = tail;
  v.epoch = w.next_epoch++;
  v.lineage = w.head.lineage_tag.value_or("");
  w.versions["null"] = v;
  w.olh_cur = "null";
  w.olh_epoch = v.epoch;
}

/* §3.4, S1 (a):  the chunk set holding a handle's writer open:  the one
 * its open names, or where another writer's construction, or an abandon
 * sending it back (§3.8), moved it;  as the gateway finds it from its
 * record on the head */
fid_t writer_at(const World& w, const Gw& g, const fid_t& named)
{
  auto i = w.head.opens.find(g.inc);
  if (i == w.head.opens.end()) {
    return named;
  }
  auto k = i->second.handles.find(g.handle);
  if (k == i->second.handles.end()) {
    return named;
  }
  const auto& m = k->second.chunk_sets;
  if (auto c = m.find(named); c != m.end() && c->second.writers) {
    return named;
  }
  for (const auto& [id, c] : m) {
    if (c.writers) {
      return id;
    }
  }
  return named;
}

bool on_shadow(const World& w, const fid_t& cs)
{
  const auto* e = w.head.hdr ? w.head.hdr->find(cs) : nullptr;
  return e && e->is_shadow();
}

/* a shadow a writer may write:  built.  One still constructing is its
 * constructor's to build;  a writer moved into it waits (fsio_construct
 * returns ERR_FSIO_BUSY) */
bool writable(const World& w, const fid_t& cs)
{
  const auto* e = w.head.hdr ? w.head.hdr->find(cs) : nullptr;
  return e && e->is_shadow() && e->state != state::CONSTRUCTING;
}

/* an open writing its shadow:  built, and the open bound to it as its
 * gateway knows it;  until then its first write's fsio_construct binds it */
bool writes_shadow(const World& w, const LOpen& o)
{
  return writable(w, o.cs) && o.storage == sname(o.cs);
}

/* §2.5a:  the null version is the head's own content */
bool is_null_inst(const std::string& i)
{
  return i.empty() || i == "null";
}

/* stage 3 (§3.5):  versioned, the lineage tag of the version an open
 * joined, which the gateway reads with it and passes to fsio_construct as
 * the session's parent;  the null version's, read from the head that
 * holds it (read_source()), as any other's */
std::optional<std::string> joined_lineage(const World& w, const LOpen& o)
{
  if (o.instance.empty()) {
    return std::nullopt;			// a creation:  no version
  }
  auto i = w.versions.find(o.instance);
  if (i == w.versions.end() || i->second.lineage.empty()) {
    return std::nullopt;
  }
  return i->second.lineage;
}

/* §3.5:  the first data write of a writer bound to a shadow already:
 * fsio_construct records its flags and builds nothing.  `failed`:  the
 * write fails to the client */
/* FSIO_MODEL_OVERWRITE (stage 4, §4.6):  the published content's size */
constexpr uint64_t OVERWRITE_SIZE = 10;

/* a gateway's first write's offset:  gateway 1's overwrites, the
 * others' append */
std::optional<uint64_t> overwrite_offset(size_t gi)
{
  if (!cfg.overwrite) {
    return std::nullopt;
  }
  return gi == 0 ? 0 : OVERWRITE_SIZE;
}

void name_olh(World& w);
std::string current_content(const World& w);

/* the size a construct building from the head passes:  its content's;
 * versioned, the joined version's */
uint64_t overwrite_size(const World& w, const LOpen& o)
{
  if (!cfg.overwrite) {
    return 0;
  }
  if (cfg.vattrs) {
    auto v = w.versions.find(o.instance);
    return v != w.versions.end() && v->second.ih.exists &&
      !v->second.ih.id_tag.empty() ? OVERWRITE_SIZE : 0;
  }
  return w.head.exists && !w.head.tracking_only() ? OVERWRITE_SIZE : 0;
}

const char* const identity_attrs[] = {"uid", "gid", "mode"};

/* an identity attribute's value, -1 absent;  the mode's permission bits
 * (a chown's setid clear plays no part in a read or execute check) */
int64_t identity_value(const cls_rgw_fsio_identity& i, const std::string& a)
{
  if (a == "uid") {
    return i.has(cls_rgw_fsio_identity::UID) ? i.uid : -1;
  }
  if (a == "gid") {
    return i.has(cls_rgw_fsio_identity::GID) ? i.gid : -1;
  }
  return i.has(cls_rgw_fsio_identity::MODE) ? (i.mode & 0777) : -1;
}

std::optional<int64_t> change_value(const cls_rgw_fsio_change& c,
				    const std::string& a)
{
  if (a == "uid" && c.uid) {
    return *c.uid;
  }
  if (a == "gid" && c.gid) {
    return *c.gid;
  }
  if (a == "mode" && c.mode) {
    return *c.mode & 0777;
  }
  return std::nullopt;
}

/* ghost:  a call of session `s` starting at `offset`:  the first below
 * its parent size takes the head's identity, the oracle's;  versioned
 * (`inst` the version it joined, current), any a linearization of the
 * changes to the version allows */
void overwrite_note(World& w, const fid_t& s, uint64_t offset,
		    const std::string& inst = {})
{
  if (!cfg.overwrite || w.overwrite_ident.count(s) ||
      w.overwrite_okay.count(s)) {
    return;
  }
  auto p = w.overwrite_parent.find(s);
  if (p == w.overwrite_parent.end() || offset >= p->second) {
    return;
  }
  if (!cfg.vattrs) {
    w.overwrite_ident[s] = w.oattrs.head.identity;
    return;
  }
  auto v = w.versions.find(inst);
  if (inst.empty() || inst != w.olh_cur || v == w.versions.end()) {
    return;
  }
  std::map<std::string, std::set<int64_t>> ok;
  for (const std::string a : identity_attrs) {
    if (is_null_inst(inst)) {
      /* §2.5a:  the head's, changed in one call, as unversioned */
      ok[a].insert(identity_value(w.head.attrs.identity, a));
      continue;
    }
    ceph::real_time since;
    if (auto d = v->second.vdone.find(a); d != v->second.vdone.end()) {
      ok[a].insert(d->second.second);
      since = d->second.first;
    } else {
      ok[a].insert(identity_value(v->second.ih.attrs.identity, a));
    }
    for (const auto& g : w.gws) {
      if (g.polh && g.polh->instance == inst &&
	  g.polh->instance_mtime > since) {
	if (auto c = change_value(g.polh->change, a)) {
	  ok[a].insert(*c);
	}
      }
    }
    if (auto b = v->second.vbusy.find(a); b != v->second.vbusy.end()) {
      for (const auto& [t, c] : b->second) {
	if (t > since) {
	  ok[a].insert(c);
	}
      }
    }
  }
  w.overwrite_okay[s] = std::move(ok);
  w.overwrite_inst[s] = current_content(w);
}

/* ghost:  before a change's instance call on `v`, the value it replaces,
 * the first time */
void vdone_before(Version& v, const cls_rgw_fsio_change& c)
{
  if (!cfg.overwrite) {
    return;
  }
  for (const std::string a : identity_attrs) {
    if (change_value(c, a) && !v.vdone.count(a)) {
      v.vdone[a] = {ceph::real_time{}, identity_value(v.ih.attrs.identity, a)};
    }
  }
}

/* ghost:  the change's setattr returned */
void vdone_returned(World& w, const cls_rgw_fsio_setattrs_op& op)
{
  if (!cfg.overwrite || op.instance.empty()) {
    return;
  }
  auto v = w.versions.find(op.instance);
  if (v == w.versions.end()) {
    return;
  }
  for (const std::string a : identity_attrs) {
    auto c = change_value(op.change, a);
    if (!c) {
      continue;
    }
    auto& d = v->second.vdone[a];
    if (op.instance_mtime > d.first) {
      d = {op.instance_mtime, *c};
    }
  }
}

/* ghost:  the change returned BUSY, written to the version and not to its
 * sessions:  until one done later, either value */
void vbusy_returned(World& w, const cls_rgw_fsio_setattrs_op& op)
{
  if (!cfg.overwrite || op.instance.empty()) {
    return;
  }
  auto v = w.versions.find(op.instance);
  if (v == w.versions.end()) {
    return;
  }
  for (const std::string a : identity_attrs) {
    if (auto c = change_value(op.change, a)) {
      v->second.vbusy[a].emplace(op.instance_mtime, *c);
    }
  }
}

/* ghost:  the content the OLH names:  a version, or the null version's, on
 * the head, by its lineage */
std::string current_content(const World& w)
{
  return is_null_inst(w.olh_cur) ?
    "null " + w.head.lineage_tag.value_or("") : w.olh_cur;
}

size_t gw_index(const World& w, const Gw& g)
{
  return static_cast<size_t>(&g - w.gws.data());
}

std::optional<std::string> first_write(World& w, Gw& g, LOpen& o,
				       bool privileged, bool& failed)
{
  failed = false;
  if (o.first || FSIO_SKIP_CHECK(FIRST_WRITE_RECORDS_FLAGS)) {
    return std::nullopt;
  }
  fsio::construct_in in{hd(g), 0, o.cs, w.dead_for(g)};
  in.privileged = privileged;
  in.delegated = o.delegated;
  in.parent_lineage_tag = joined_lineage(w, o);
  in.offset = overwrite_offset(gw_index(w, g));
  fsio::construct_out out;
  cls_rgw_fsio_effects fx;
  const auto save = w.head;
  const auto old = w.head_tok();
  name_olh(w);
  if (counted_construct(w.head, g, in, out, fx) < 0) {
    w.head = save;
    failed = true;
    return std::nullopt;
  }
  if (out.construct || out.bound != o.cs) {
    return fmt::format("gw{}'s first write to {} built or moved:  {}",
		       glabel(g), o.storage, sname(out.bound));
  }
  if (in.offset) {
    overwrite_note(w, out.bound, *in.offset, o.instance);
  }
  apply_clones(w, fx, old);
  if (out.drained) {
    send_drains(w, {*out.drained});
  }
  o.first = 1;
  return std::nullopt;
}

/* §4.1:  a writer's first data write:  fsio_construct, then the build it
 * names, or the ready shadow it is rebound to;  ERR_FSIO_BUSY tried
 * again later;  a binding gone (an abandon after a supersede, §3.8) fails
 * the write, ESTALE, and the open with it */
void construct_action(const World& w0, size_t gi, size_t oi,
		      std::vector<Action>& acts)
{
  const auto& g = w0.gws[gi];
  const auto& o = g.opens[oi];
  if (!o.writer || g.did_io || writes_shadow(w0, o)) {
    return;
  }
  /* versioned overwrite (increment 6):  the gateway reads the OLH
   * header's identity_seq, then the joined version's identity, before its
   * construct:  an identity change can land between */
  const bool vread = cfg.overwrite && cfg.vattrs && !o.instance.empty();
  if (vread && !(g.did_vread && g.vread_inst == o.instance)) {
    acts.push_back({fmt::format("gw{} read {}'s identity", glabel(g),
				o.instance),
	[gi, oi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  const auto& o = g.opens[oi];
	  g.did_vread = 1;
	  g.vread_inst = o.instance;
	  g.vread_seq.reset();
	  if (w.head.hdr) {
	    g.vread_seq = w.head.hdr->identity_seq;
	  }
	  g.vread_ident = cls_rgw_fsio_identity{};
	  g.vread_mtime = ceph::real_time{};
	  if (auto v = w.versions.find(o.instance); v != w.versions.end()) {
	    g.vread_ident = v->second.ih.attrs.identity;
	    for (const auto& [n, t] : v->second.vlast) {
	      g.vread_mtime = std::max(g.vread_mtime, t);
	    }
	  }
	  return std::nullopt;
	}});
    return;
  }
  acts.push_back({fmt::format("gw{} construct {}", glabel(g), o.storage),
      [gi, oi, vread](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	auto& o = g.opens[oi];
	name_olh(w);
	fsio::construct_in in{hd(g), 0, o.cs, w.dead_for(g)};
	in.delegated = o.delegated;
	in.parent_lineage_tag = joined_lineage(w, o);
	in.offset = overwrite_offset(gi);
	in.parent_size = overwrite_size(w, o);
	if (vread) {
	  in.start_identity = g.vread_ident;
	  in.identity_seq = g.vread_seq;
	  in.start_mtime = g.vread_mtime;
	  g.did_vread = 0;		// a later try reads again
	}
	fsio::construct_out out;
	cls_rgw_fsio_effects fx;
	auto save = w.head;
	const auto old = w.head_tok();
	/* the binding the core resolves, which a move or abandon the gateway
	 * was not told of can have changed:  its attribute session's key */
	const auto from = writer_at(w, g, o.cs);
	const int r = counted_construct(w.head, g, in, out, fx);
	if (r == -CLS_RGW_ERR_FSIO_BUSY || (vread && r == -ECANCELED)) {
	  w.head = save;
	  return std::nullopt;		// tried again (ECANCELED:  read again)
	}
	if (r < 0) {
	  w.head = save;
	  g.did_io = 1;			// the write fails:  ESTALE;  the open stays
	  return std::nullopt;
	}
	apply_clones(w, fx, old);	// the head's clone, in the op
	if (out.drained) {
	  send_drains(w, {*out.drained});	// §3.4:  the caller's to send
	}
	if (cfg.overwrite) {
	  /* the current shadow it built records the size its source read
	   * passed;  a deferred generation's, none */
	  if (out.construct && !out.clone_from) {
	    w.overwrite_parent[out.bound] = in.parent_size;
	  }
	  overwrite_note(w, out.bound, *in.offset, o.instance);
	}
	const auto s = sname(out.bound);
	if (from != out.bound) {
	  attr_construct(w, save, from, out.bound);	// the session moves with it
	}
	/* §4.1:  the construct builds the session's shadow:  it moves to the
	 * current content, or builds from what it holds (D1, D4) */
	if (cfg.attrs || oracle_on(w)) {
	  if (const auto sid = osid(w, out.bound); w.oattrs.sessions.count(sid)) {
	    oa::apply(w.oattrs, oa::Build{sid});
	  }
	}
	/* §3.6, 2026-12-04:  a writer from before an NFS unlink builds the
	 * unlinked file's session, never the name's view */
	if (g.pre_unlink && w.head.hdr && w.head.hdr->cur_shadow &&
	    *w.head.hdr->cur_shadow == out.bound) {
	  return fmt::format("gw{}'s writer from before an NFS unlink is "
			     "bound to the name's view {}", glabel(g), s);
	}
	o.cs = out.bound;
	o.storage = s;
	o.first = 1;
	if (out.construct && cfg.tags) {
	  std::string parent = old;
	  if (out.clone_from) {
	    auto rc = w.rcontent.find(rname(*out.clone_from));
	    parent = rc == w.rcontent.end() ? std::string{} : rc->second;
	  }
	  w.parent_content[s] = parent;
	}
	if (out.construct) {
	  std::string base = old;
	  if (out.clone_from) {
	    /* F5:  the gateway clones the leaf clone, its record's manifest
	     * the pseudo-manifest */
	    auto rn = w.records.find(rname(*out.clone_from));
	    base = rn == w.records.end() ? std::string{} : rn->second;
	    w.pms[s] = base;
	  } else if (!o.instance.empty() && !is_null_inst(o.instance)) {
	    /* versioned:  the gateway clones the instance head it joined, or
	     * its deferred content;  a version removed and its count drained
	     * since (its holder presumed dead) has neither, and the build
	     * fails:  the gateway gives up, its GC entry then its leave (§3.4,
	     * W15) */
	    auto vi = w.versions.find(o.instance);
	    if (vi == w.versions.end()) {
	      w.storage.insert(s);
	      w.gcq.push_back({s});
	      g.step = CONSTRUCT_LEAVE;
	      g.step_cs = out.bound;
	      return std::nullopt;
	    }
	    base = vi->second.tail;
	    w.pms[s] = base;
	  }
	  /* the locking design's §6.3:  a write-delegated writer's build is
	   * from the content it joined, never what an S3 PUT made since (a
	   * tail-keeping supersede, an append onto it, builds from the head) */
	  if (o.delegated && !cfg.keep_tail && base != o.joined) {
	    return fmt::format("gw{}'s write-delegated writer built {} from "
			       "{}, not the content it joined, {}", glabel(g),
			       s, base, o.joined);
	  }
	  w.storage.insert(s);
	  w.base[s] = base;
	  g.step = CONSTRUCT;
	  g.step_cs = out.bound;
	}
	return std::nullopt;
      }});
}

const cls_rgw_fsio_chunk_set* live_view(const cls_rgw_fsio_head& h);

/* versioned, §4.1:  a writer that never constructed wrote nothing:  its
 * leave;  moved since its open (S1 (a)), it may be the last writer of a
 * shadow another built, which the leave's left names:  that shadow
 * released, then published with a claim, as its own.  Its close, and a
 * rejoin's that would leave that shadow (rule 6,
 * CLS_RGW_ERR_FSIO_PUBLISH_FIRST) */
void close_unconstructed_writer(World& w, Gw& g, const LOpen& o)
{
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  auto save = w.head;
  if (counted_leave(w.head, g, o.cs, true, w.dead_for(g), out, fx) < 0) {
    w.head = save;
    g.release_failed = 1;         // keeps its hint (H1)
    return;
  }
  apply_remove_head(w, fx);
  if (out.publishing && !(w.suspended &&
			  !FSIO_SKIP_CHECK(PUBLISH_FOLLOWS_STATE))) {
    g.step = V_ADOPT_RELEASE;
    g.pub_began_suspended = w.suspended;
    g.step_cs = out.left;
    g.step_drained = out.drained;
  } else if (out.publishing) {
    g.step = PUBLISH_HINT;
    g.step_cs = out.left;
    g.step_drained = out.drained;	// sent after the publish
  } else if (out.drained) {
    g.step = DRAIN_SEND;
    g.step_cs = *out.drained;
  }
}

/* versioned, §4.7 rule 6:  the rejoin that would strand a written
 * shadow:  the writer's open closed as its close would, publishing that
 * shadow, and a new write open then joins the view (the gateway's, as one
 * call) */
void publish_first(World& w, Gw& g, size_t oi)
{
  const auto o = g.opens[oi];
  g.opens.erase(g.opens.begin() + oi);
  close_unconstructed_writer(w, g, o);
  g.did_write = 0;
}

/* §4.7 rule 6 (2026-12-05):  a write open before its first write follows
 * the view at its next READ, as a new open would -- the current shadow,
 * else the published content -- its gateway's readers of what it joined
 * with it (one slot, D4):  fsio_rejoin.  Unversioned;  once per gateway */
void rejoin_action(const World& w0, size_t gi, size_t oi,
		   std::vector<Action>& acts)
{
  const auto& g = w0.gws[gi];
  const auto& o = g.opens[oi];
  if (!o.writer || o.first || g.did_rejoin || g.did_io ||
      writes_shadow(w0, o) || !w0.head.hdr || w0.head.olh ||
      !is_null_inst(o.instance)) {
    return;
  }
  /* the locking design's §6.3:  a write delegation holds its proposal,
   * never following the view (the gateway's rule 6 skips it) */
  if (o.delegated) {
    return;
  }
  /* offered only when the view is not what it joined */
  const auto& hdr = *w0.head.hdr;
  bool current = false;
  if (hdr.cur_shadow) {
    current = *hdr.cur_shadow == o.cs;
  } else if (const auto* e = hdr.find(o.cs)) {
    current = e->state == state::PUBLISHED && o.storage == w0.head_tok();
  }
  if (current) {
    return;
  }
  acts.push_back({fmt::format("gw{} rejoin", glabel(g)),
      [gi, oi](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	g.did_rejoin = 1;
	auto& o = g.opens[oi];
	uint32_t readers = 0;
	for (const auto& r : g.opens) {
	  readers += !r.writer && r.cs == o.cs;
	}
	fsio::rejoin_in in{hd(g), 0, o.cs, o.cs, readers, w.dead_for(g)};
	fsio::rejoin_out out;
	cls_rgw_fsio_effects fx;
	const auto save = w.head;
	const int r = counted_rejoin(w.head, g, in, out, fx);
	if (r < 0) {
	  w.head = save;
	  /* unversioned, the session with data written stays the view (D6):
	   * a rejoin never moves off one */
	  if (r == -CLS_RGW_ERR_FSIO_PUBLISH_FIRST) {
	    return fmt::format("gw{}'s unversioned rejoin would leave {} with "
			       "data written", glabel(g), sname(o.cs));
	  }
	  /* nothing to follow only where nothing is the view */
	  if (r == -ENOENT && (w.head_real() || live_view(w.head))) {
	    return fmt::format("gw{}'s rejoin returned ENOENT while the name "
			       "has a view", glabel(g));
	  }
	  if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	    g.did_rejoin = 0;		// the gateway waits and tries again
	  }
	  return std::nullopt;		// EINVAL, ENOENT:  it stays
	}
	apply_remove_head(w, fx);
	const auto& h = *w.head.hdr;
	const auto* e = h.find(out.bound);
	if (h.cur_shadow ? out.bound != *h.cur_shadow
			 : (!e || e->state != state::PUBLISHED)) {
	  return fmt::format("gw{} rejoined {}, not the view a new open joins",
			     glabel(g), sname(out.bound));
	}
	/* §3.6:  a writer from before an NFS unlink never becomes the name's */
	if (g.pre_unlink) {
	  return fmt::format("gw{}'s writer from before an NFS unlink rejoined "
			     "the name's view {}", glabel(g), sname(out.bound));
	}
	if (out.bound != o.cs) {
	  attr_join(w, g, out.bound);
	}
	const bool shadow = on_shadow(w, out.bound);
	const auto storage = shadow ? sname(out.bound) : w.head_tok();
	for (auto& rd : g.opens) {
	  if (!rd.writer && rd.cs == o.cs) {
	    rd.cs = out.bound;
	    rd.storage = storage;
	  }
	}
	o.cs = out.bound;
	o.storage = storage;
	if (out.drained) {
	  g.step = DRAIN_SEND;		// §3.4:  the caller's to send
	  g.step_cs = *out.drained;
	}
	return std::nullopt;
      }});
}

/* a gateway's death or partition, at any point, a protocol step pending
 * included */
/* §3.4:  a constructor that gives up sends the shadow's GC entry, then
 * abandons it with its fsio_leave (W15) */
void construct_abandon_actions(const Gw& g, size_t gi, uint64_t inc,
			       std::vector<Action>& acts)
{
  if (g.step == CONSTRUCT) {
    acts.push_back({fmt::format("gw{} construct-gc {}", glabel(g), sname(g.step_cs)),
	[gi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  /* giving up fails the open (EAGAIN):  it serves no more I/O, so
	   * the gateway drops it before the GC entry can run */
	  auto& os = g.opens;
	  os.erase(std::remove_if(os.begin(), os.end(), [&](const LOpen& o) {
		     return o.writer && o.cs == g.step_cs;
		   }), os.end());
	  w.gcq.push_back({sname(g.step_cs)});
	  g.step = CONSTRUCT_LEAVE;
	  return std::nullopt;
	}});
    return;
  }
  acts.push_back({fmt::format("gw{} construct-leave {}", glabel(g), sname(g.step_cs)),
      [gi](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	fsio::leave_out out;
	cls_rgw_fsio_effects fx;
	auto save = w.head;
	if (int r = counted_leave(w.head, g, g.step_cs, true, w.dead_for(g),
				  out, fx, nullptr); r < 0 || !out.abandoned) {
	  w.head = save;                 // as first written:  no exit
	  g.step = NONE;
	  if (r < 0 && !FSIO_SKIP_CHECK(H1_FAILED_RELEASE_KEEPS_HINT)) {
	    g.release_failed = 1;	// its hint kept, for the pass (H1)
	  }
	  return std::nullopt;
	}
	attr_abandon(w, save, g.step_cs);
	apply_remove_head(w, fx);
	g.step = NONE;                   // the open failed:  EAGAIN
	if (out.drained) {
	  /* a deferred shadow's parent, nothing else holding it */
	  g.step = DRAIN_SEND;
	  g.step_cs = *out.drained;
	}
	return std::nullopt;
      }});
}

void fail_actions(const Gw& g, size_t gi, std::vector<Action>& acts)
{
  /* a process fails once, through its first handle;  the action takes
   * every handle of the incarnation */
  if (g.handle != 1) {
    return;
  }
  bool may_partition = true;
  /* a zombie may also die for real, leaving what it did as a zombie */
  if ((!g.did_crash || g.zombie) && cfg.crashes) {
    acts.push_back({fmt::format("gw{} crash", glabel(g)),
	[gi](World& w) -> std::optional<std::string> {
	  /* a process dies whole:  every handle of its incarnation (Z4) */
	  const auto inc = w.gws[gi].inc;
	  for (auto& g : w.gws) {
	    if (g.inc != inc) {
	      continue;
	    }
	    g.alive = false;
	    g.did_crash = 1;
	    g.opens.clear();
	    g.step = NONE;
	  }
	  return std::nullopt;
	}, true});
  }
  if (!g.did_crash && cfg.zombies && may_partition && !g.rearmed_from) {
    acts.push_back({fmt::format("gw{} partition", glabel(g)),
	[gi](World& w) -> std::optional<std::string> {
	  const auto inc = w.gws[gi].inc;
	  for (auto& g : w.gws) {
	    if (g.inc == inc) {
	      g.zombie = 1;
	      g.did_crash = 1;
	    }
	  }
	  return std::nullopt;
	}, true});
  }
}

/* §3, Z22:  a join applied and its reply lost:  the gateway keeps what it
 * sent, to resend */
std::optional<std::string> lose_join(Gw& g, const fsio::join_in& in)
{
  g.did_lose_join = 1;
  g.resend.reset();
  g.step = LOST_JOIN;
  g.lost_seq = g.seq;
  g.lost_writer = in.writer;
  g.lost_nonce = in.nonce;
  return std::nullopt;
}

std::string entry_tail(const World& w, const cls_rgw_fsio_chunk_set& e);

/* D4, D6:  what a new read open joins while there is one:  the current
 * session with data written, ready -- NFS's one mutable view;  unversioned
 * (the versioned rules are stage 3's) */
const cls_rgw_fsio_chunk_set* live_view(const cls_rgw_fsio_head& h)
{
  if (!h.hdr || h.olh || !h.hdr->cur_shadow) {
    return nullptr;
  }
  const auto* sh = h.hdr->find(*h.hdr->cur_shadow);
  return sh && sh->shadow && sh->shadow->data_written &&
    sh->state == state::READY ? sh : nullptr;
}

/* §3.5 item 4, 8h:  a refused close's discard leave retired its shadow:
 * its acknowledged writes, every writer's, are the administrator's to
 * lose, as a revoked S3 PUT's are */
void discarded(World& w, const fid_t& cs)
{
  const auto* e = w.head.hdr ? w.head.hdr->find(cs) : nullptr;
  if (!e || e->state == state::RETIRED) {
    w.acked[sname(cs)] = 0;
  }
}

/* §3.4:  a reader close's EINVAL read as a lost reply's (§3, Z22), as
 * RadosFSIOObject::close() does:  every drained chunk set the header
 * shows is sent, then open_hints() decides the hint */
void reread_after_einval(World& w, Gw& g)
{
  for (const auto& id : drained_ids(w.head)) {
    if (std::find(g.owe_drains.begin(), g.owe_drains.end(), id) ==
	g.owe_drains.end()) {
      g.owe_drains.push_back(id);
    }
  }
  g.lost_check = 1;
}

/* §3.4:  the drains a gateway owes, sent before its next call, as the
 * gateway sends them before it returns */
bool owed_drain_actions(const Gw& g, size_t gi, std::vector<Action>& acts)
{
  if (g.step != NONE || (g.owe_drains.empty() && !g.owe_reread)) {
    return false;
  }
  if (g.owe_drains.empty()) {
    /* after a drain, the header read:  every drained chunk set */
    acts.push_back({fmt::format("gw{} reread-drains", glabel(g)),
	[gi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  g.owe_reread = 0;
	  for (const auto& id : drained_ids(w.head)) {
	    g.owe_drains.push_back(id);
	  }
	  return std::nullopt;
	}});
    fail_actions(g, gi, acts);
    return true;
  }
  acts.push_back({fmt::format("gw{} drain-owed {}", glabel(g),
			      sname(g.owe_drains.front())),
      [gi](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	const auto id = g.owe_drains.front();
	g.owe_drains.erase(g.owe_drains.begin());
	const auto* e = w.head.hdr ? w.head.hdr->find(id) : nullptr;
	if (e && e->drained) {	// another may have sent it meanwhile
	  g.step = DRAIN_SEND;
	  g.step_cs = id;
	}
	return std::nullopt;
      }});
  fail_actions(g, gi, acts);
  return true;
}

/* FSIO_MODEL_DELEG:  the lock record the model does not hold, as D1b and
 * rgw_deleg enforce it:  while one gateway's open holds a write
 * delegation, another gateway's open is refused (fsio_join) */
bool deleg_bars(const World& w, size_t gi)
{
  if (!cfg.deleg) {
    return false;
  }
  for (size_t i = 0; i < w.gws.size(); ++i) {
    if (i == gi) {
      continue;
    }
    for (const auto& o : w.gws[i].opens) {
      if (o.delegated) {
	return true;
      }
    }
  }
  return false;
}

/* FSIO_MODEL_REARM, ghost:  `s` holds what was written to `earlier`:  it
 * is that shadow, a fenced finalize's copy of it, or built on one that is */
bool continues(const World& w, std::string s, const std::string& earlier)
{
  for (size_t n = 0; n < 64 && !s.empty(); ++n) {
    if (s == earlier) {
      return true;
    }
    if (auto r = w.recloned.find(s); r != w.recloned.end()) {
      s = r->second;
    } else if (auto b = w.base.find(s); b != w.base.end()) {
      s = b->second;
    } else {
      return false;
    }
  }
  return false;
}

/* FSIO_MODEL_REARM:  the take-up, a stand-in for a class method of R4's
 * build:  in one op, every open the handle from before still has on the
 * head becomes the new handle's, bound as it was.  By what the head
 * records, not by the view:  an NFS unlink hides a session, and the
 * content an unwritten writer joined, from every join.  Left for the
 * pass:  a writer of a shadow being constructed or published, whose
 * gateway dropped that work when it was declared dead.  Sent again, it finds nothing
 * more to move */
void m_take_up(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& from,
	       const cls_rgw_fsio_handle& to, uint64_t seq)
{
  auto oi = h.opens.find(from.incarnation);
  if (!h.hdr || oi == h.opens.end()) {
    return;
  }
  auto hi = oi->second.handles.find(from.handle);
  if (hi == oi->second.handles.end()) {
    return;
  }
  auto old = std::move(hi->second);
  cls_rgw_fsio_handle_opens left, now;
  left.last_seq = old.last_seq;
  now.last_seq = seq;
  bool writer = false;
  for (auto& [cs, c] : old.chunk_sets) {
    const auto* e = h.hdr->find(cs);
    const bool busy = e && (e->state == state::CONSTRUCTING ||
			    e->state == state::PUBLISHING ||
			    (e->is_shadow() && c.writers &&
			     FSIO_SKIP_CHECK(R4_WRITER_RESUMES)));
    writer |= !busy && c.writers;
    if (c.readers || c.writers) {
      (busy ? left : now).chunk_sets[cs] = c;
    }
  }
  /* a move's reader count goes with its writer open (none:  an expiry's
   * to drop), a closed writer's with its shadow */
  if (old.moved_from) {
    auto& n = writer ? now : left;
    auto& o = writer ? left : now;
    if (auto c = o.chunk_sets.find(*old.moved_from);
	c != o.chunk_sets.end()) {
      --c->second.readers;
      ++n.chunk_sets[*old.moved_from].readers;
      if (!c->second.readers && !c->second.writers) {
	o.chunk_sets.erase(c);
      }
    }
    n.moved_from = old.moved_from;
  }
  if (old.kept_reader) {
    (now.chunk_sets.contains(*old.kept_reader) ? now : left).kept_reader =
      old.kept_reader;
  }
  if (left.chunk_sets.empty()) {
    oi->second.seqs[from.handle] = left.last_seq;	// as an expiry's (Z22)
    oi->second.handles.erase(hi);
  } else {
    hi->second = std::move(left);
  }
  if (now.chunk_sets.empty()) {
    return;
  }
  h.opens[to.incarnation].handles[to.handle] = std::move(now);
}

bool declared(const World& w, uint64_t inc);

/* FSIO_MODEL_REARM:  a gateway every watch of which was dropped watches
 * again once its own ops are bounded (§4.3), its opens still its
 * clients';  what it had under way, and every state it left, is the
 * pass's.  One declared dead never serves again:  its rearm returns
 * `declared` (invariant 18) */
void rearm_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g0 = w0.gws[gi];
  if (!cfg.rearm || !g0.alive || !g0.zombie || g0.rearmed_from ||
      !w0.graced.count(g0.inc) || declared(w0, g0.inc)) {
    return;
  }
  acts.push_back({fmt::format("gw{} rearms", glabel(g0)),
      [gi](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	if (FSIO_SKIP_CHECK(R4_RESUME_NEW_HANDLE)) {
	  /* goes on with the handle it had */
	  g.zombie = 0;
	  g.did_crash = 0;
	  g.did_io = 0;
	  w.graced.erase(g.inc);
	  g.rearmed_from = REARM_SAME;
	  return std::nullopt;
	}
	Gw n;
	n.inc = g.inc + 20;
	n.role = g.role;
	n.rearmed_from = g.inc;
	n.did_read = g.did_read;
	n.did_write = g.did_write;
	n.did_follow = g.did_follow;
	n.wrote = g.wrote;
	n.did_trunc = g.did_trunc;
	for (auto o : g.opens) {
	  o.ended = 1;
	  n.opens.push_back(std::move(o));
	}
	n.kept = g.kept;
	n.closed_on = g.closed_on;
	n.take_up = !n.opens.empty() || n.kept;
	if (n.take_up) {
	  w.hints.insert(presence_head(hd(n)));
	}
	g = std::move(n);
	return std::nullopt;
      }});
}

/* what it had open, taken up again before the gateway serves:  first what
 * the head still has, then each open a peer removed */
void take_up_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g0 = w0.gws[gi];
  if (g0.take_up) {
    for (const bool lost : {false, true}) {
      if (lost && (g0.did_lose_resume || !cfg.resends)) {
	continue;
      }
      acts.push_back({fmt::format("gw{} takes up its opens{}", glabel(g0),
				  lost ? " (reply lost)" : ""),
	  [gi, lost](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	const cls_rgw_fsio_handle from{g.rearmed_from, 1};
	m_take_up(w.head, from, hd(g), g.seq + 1);
	if (lost) {
	  g.did_lose_resume = 1;	// applied, told nothing:  sent again
	  return std::nullopt;
	}
	++g.seq;
	g.take_up = 0;
	/* what is its own opens', not the count a moved writer or a closed
	 * one holds */
	decltype(cls_rgw_fsio_handle_opens::chunk_sets) has;
	const auto* ho = w.head.find(hd(g));
	if (ho) {
	  has = ho->chunk_sets;
	  if (ho->moved_from) {
	    --has[*ho->moved_from].readers;
	  }
	  if (ho->kept_reader) {
	    --has[*ho->kept_reader].readers;
	  }
	}
	for (auto& o : g.opens) {
	  /* a writer moved since its open is where the head has it */
	  const auto at = o.writer ? writer_at(w, g, o.cs) : o.cs;
	  const auto c = has.find(at);
	  if (c == has.end() || !(o.writer ? c->second.writers :
				  c->second.readers)) {
	    /* moved into a session since abandoned, the first try's reply
	     * lost:  as a lost join's (Z22), still a write open of what it
	     * joined, whose close releases the count the move kept */
	    if (o.writer && ho && ho->moved_from == o.cs) {
	      o.ended = 0;
	    }
	    continue;
	  }
	  o.ended = 0;
	}
	/* a closed writer's kept count:  its release finds out, and ends
	 * the sequence number the take-up left where a publish took it */
	if (g.kept && !(ho && ho->kept_reader == g.kept)) {
	  g.closed_on.reset();
	}
	return std::nullopt;
      }});
    }
    return;
  }
  for (size_t oi = 0; oi < g0.opens.size(); ++oi) {
    if (!g0.opens[oi].ended) {
      continue;
    }
    auto run = [gi, oi](World& w, bool& busy) -> std::optional<std::string> {
      auto& g = w.gws[gi];
      auto& o = g.opens[oi];
      if (o.writer && o.storage == sname(o.cs) && g.wrote == o.storage &&
	  !FSIO_SKIP_CHECK(R4_WRITER_RESUMES)) {
	/* its session was ended for it:  an error to its client;  what it
	 * was acknowledged is the finalize's to publish */
	g.opens.erase(g.opens.begin() + oi);
	return std::nullopt;
      }
      /* a writer that had written nothing, its open removed for it:  the
       * gateway can no longer tell an S3 write since from an NFS unlink and
       * a file made after it, which it must never join (§3.6);  so it joins
       * again only over the content it joined before, else an error */
      if (o.writer && !FSIO_SKIP_CHECK(R4_WRITER_JOINS_SAME_CONTENT) &&
	  !FSIO_SKIP_CHECK(R4_WRITER_RESUMES)) {
	const auto b = w.base.find(o.storage);
	if (const auto& was = b == w.base.end() ? o.storage : b->second;
	    was.empty() || w.head_tok() != was) {
	  g.opens.erase(g.opens.begin() + oi);
	  return std::nullopt;
	}
      }
      fsio::join_in in{hd(g), 0, o.writer, w.nonce_for_join(), 10,
		       w.dead_for(g)};
      fsio::join_out out;
      cls_rgw_fsio_effects fx;
      const auto save = w.head;
      const int r = counted_join(w.head, g, in, out, fx);
      if (r == -CLS_RGW_ERR_FSIO_BUSY || r == -EAGAIN) {
	w.head = save;
	busy = true;
	return std::nullopt;
      }
      if (r < 0) {
	w.head = save;
	g.opens.erase(g.opens.begin() + oi);	// the name is gone:  an error
	return std::nullopt;
      }
      w.took_nonce();
      apply_clones(w, fx, w.head_tok());
      if (out.construct) {
	return fmt::format("gw{}'s join at its rearm was told to construct",
			   g.inc);
      }
      if (o.writer) {
	attr_join(w, g, out.bound);
      }
      LOpen n{o.writer, out.bound,
	      on_shadow(w, out.bound) ? sname(out.bound) : w.head_tok()};
      o = n;
      if (!o.writer) {
	g.read_tok = w.head_tok();
      }
      return std::nullopt;
    };
    {
      World t = w0;			// BUSY:  available once it would pass
      bool busy = false;
      run(t, busy);
      if (busy) {
	continue;
      }
    }
    acts.push_back({fmt::format("gw{} joins again for its {} of {}", glabel(g0),
				g0.opens[oi].writer ? "write" : "read",
				g0.opens[oi].storage),
	[run](World& w) -> std::optional<std::string> {
	  bool busy = false;
	  return run(w, busy);
	}});
  }
}
/* 16a (step 3's S5):  a zombie is not stopped by its lease:  past its op
 * timeout it still acts, its calls left to the fences and to the pass a
 * later join runs over its record (recovery core 1.2, 1.6 P7).  It stops at
 * its window's end, when its fences are cleared:  what it sends after is
 * the limit accepted 2026-12-25 (16a) */
bool stopped_zombie(const World& w, const Gw& g)
{
  return g.zombie && w.windows_over.contains(g.inc);
}


void gw_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g = w0.gws[gi];
  if (!g.alive) {
    return;
  }
  if (g.take_up || std::any_of(g.opens.begin(), g.opens.end(),
			       [](const LOpen& o) { return o.ended; })) {
    take_up_actions(w0, gi, acts);	// it serves nothing meanwhile
    fail_actions(g, gi, acts);
    return;
  }
  if (stopped_zombie(w0, g)) {
    return;                  // its window over:  stopped (16a)
  }
  if (owed_drain_actions(g, gi, acts)) {
    return;
  }
  auto inc = g.inc;
  if (g.step != NONE) {
    switch (g.step) {
    case CONSTRUCT:
      acts.push_back({fmt::format("gw{} ready {}", glabel(g), sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    std::optional<fid_t> drained;
	    const int r = m_ready(w.head, hd(g), g.step_cs, {{0, 0}}, &drained);
	    g.step = NONE;
	    if (r == -CLS_RGW_ERR_FSIO_FENCED) {
	      /* stale (ESTALE):  the open fails, unacknowledged;  its state
	       * the pass's, its hint kept */
	      g.release_failed = 1;
	      std::erase_if(g.opens, [&g](const LOpen& o) {
		return o.writer && o.cs == g.step_cs;
	      });
	      return std::nullopt;
	    }
	    if (drained) {
	      send_drains(w, {*drained});	// §4.1, F5:  a parent no longer held
	    }
	    /* Z24:  the create-open returns once its shadow is ready:  an
	     * acknowledged create, which must end published, as a write */
	    if (w.creates.count(sname(g.step_cs))) {
	      ++w.acked[sname(g.step_cs)];
	    }
	    return std::nullopt;
	  }});
      construct_abandon_actions(g, gi, inc, acts);
      break;
    case CONSTRUCT_LEAVE:
      construct_abandon_actions(g, gi, inc, acts);
      break;
    case PUBLISH_HINT:
      /* §3.5:  the hint naming f(head, r) is added before the publish */
      acts.push_back({fmt::format("gw{} publish-hint", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.step_r = fid_t{w.next_r++, 0};
	    w.hints.insert(publish_head(hd(g), g.step_r));
	    g.step = cfg.tags ? PUBLISH_READ : PUBLISH_WRITE;
	    return std::nullopt;
	  }});
      break;
    case PUBLISH_READ:
      /* §3.5, C1:  the tags the publish will keep, read for its policy */
      acts.push_back({fmt::format("gw{} publish-read", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.step_tags = read_publish_tags(w, g.step_cs);
	    g.step = PUBLISH_WRITE;
	    return std::nullopt;
	  }});
      break;
    case PUBLISH_WRITE:
      acts.push_back({fmt::format("gw{} publish {}", glabel(g), sname(g.step_cs)),
	  [gi, inc](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    /* fsio_publish's own check (§3.5):  a zombie whose shadow was
	     * finalized fails here, before it reads anything */
	    const auto* e = w.head.hdr ? w.head.hdr->find(g.step_cs) : nullptr;
	    if (!e || e->state != state::PUBLISHING || !e->publishing ||
		e->publishing->publisher.incarnation != inc) {
	      w.hints.erase(publish_head(hd(g), g.step_r));
	      g.release_failed = 1;           // keeps its hint (H1)
	      g.step = NONE;
	      return std::nullopt;
	    }
	    if (auto v = check_manifest(w, g.step_cs, "publish")) {
	      return v;
	    }
	    auto old = w.head_tok();
	    fsio::replace_in in;
	    in.mode = fsio::replace_mode::PUBLISH;
	    in.r = g.step_r;
	    in.caller = hd(g);
	    in.shadow = g.step_cs;
	    if (cfg.tags) {
	      in.expected_tags = tags_bl(g.step_tags);
	    }
	    const oa::Time pnow = cfg.attrs ? tick(w) : 0;
	    in.owner = "nfs";
	    in.now = fsio_attr::rt(pnow);
	    /* the session's last write, its record's (prepare_publish()) */
	    if (auto t = w.rec_time.find(sname(g.step_cs));
		cfg.attrs && t != w.rec_time.end()) {
	      in.last_write = fsio_attr::rt(t->second);
	    }
	    const auto want_tags = design_tags(w, sname(g.step_cs));
	    fsio::replace_out out;
	    cls_rgw_fsio_effects fx;
	    int r = m_replace_head(w.head, in, out, fx);
	    if (r == -ECANCELED) {
	      g.step = PUBLISH_READ;          // a tag write since:  read again
	      return std::nullopt;
	    }
	    if (r < 0) {
	      w.hints.erase(publish_head(hd(g), g.step_r));
	      g.release_failed = 1;           // keeps its hint (H1)
	      g.step = NONE;
	      return std::nullopt;
	    }
	    apply_clones(w, fx, old);
	    auto s = sname(g.step_cs);
	    w.head.exists = true;
	    w.head.manifest = tok_bl(s);
	    w.head.id_tag = fmt::format("t{}", w.next_tag++);
	    w.head.lineage_tag = fmt::format("l{}", w.next_tag++);
	    if (cfg.versioned) {
	      set_null_version(w, s);        // suspended:  the null version (§2.5a)
	    }
	    if (++w.published[s] > 1) {
	      return fmt::format("{} published twice", s);
	    }
	    if (tok(w.head.tags) != g.step_tags) {
	      return fmt::format("{} published with tags '{}', its policy "
				 "evaluated with '{}'", s, tok(w.head.tags),
				 g.step_tags);
	    }
	    if (tok(w.head.tags) != want_tags) {
	      return fmt::format("{} published with tags '{}', not '{}'", s,
				 tok(w.head.tags), want_tags);
	    }
	    if (auto v = attr_publish(w, g.step_cs, pnow)) {
	      return v;
	    }
	    g.step = PUBLISH_GC;
	    g.step_r = in.r;
	    g.step_born = out.born_drained;
	    if (out.drained) {
	      if (g.step_drained && *g.step_drained != *out.drained) {
		send_drains(w, {*g.step_drained});	// its leave's, first
	      }
	      g.step_drained = out.drained;	// else its leave's, kept
	    }
	    return std::nullopt;
	  }});
      /* §4.2, 8j:  the publish fails, its wait spent:  released, then
       * handed off, nobody left to retry it */
      if (cfg.handoff && !g.did_handoff) {
	acts.push_back({fmt::format("gw{} publish-fails {}", glabel(g),
				    sname(g.step_cs)),
	    [gi](World& w) -> std::optional<std::string> {
	      auto& g = w.gws[gi];
	      g.did_handoff = 1;
	      w.hints.erase(publish_head(hd(g), g.step_r));
	      if (m_publish_release(w.head, hd(g), g.step_cs) < 0) {
		g.release_failed = 1;        // finalized meanwhile (H1)
		g.step = NONE;
		return std::nullopt;
	      }
	      g.step = HANDOFF_HINT;
	      return std::nullopt;
	    }});
      }
      break;
    case HANDOFF_HINT:
      /* §4.3:  the hint first, so the expirer always reaches it */
      acts.push_back({fmt::format("gw{} handoff-hint {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    w.hints.insert(uncompleted_hint(g.step_cs));
	    g.step = HANDOFF_LEAVE;
	    return std::nullopt;
	  }});
      break;
    case HANDOFF_LEAVE:
      acts.push_back({fmt::format("gw{} handoff-leave {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    fsio::leave_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    if (counted_leave(w.head, g, g.step_cs, true, w.dead_for(g), out, fx,
			      nullptr, true) < 0) {
	      w.head = save;
	      g.release_failed = 1;          // keeps its hint (H1)
	      g.step = NONE;
	      return std::nullopt;
	    }
	    apply_remove_head(w, fx);
	    /* its writer open is gone:  the gateway holds nothing */
	    auto& v = g.opens;
	    v.erase(std::remove_if(v.begin(), v.end(), [&](const LOpen& o) {
		      return o.writer && o.cs == g.step_cs;
		    }), v.end());
	    if (out.drained) {
	      g.step = DRAIN_SEND;
	      g.step_cs = *out.drained;
	    } else {
	      g.step = NONE;
	    }
	    return std::nullopt;
	  }});
      break;
    case PUBLISH_GC:
      acts.push_back({fmt::format("gw{} publish-gc", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    if (g.step_born) {
	      auto rn = rname(g.step_r);
	      std::vector<std::string> v{rn};
	      if (!w.records[rn].empty()) {
		v.push_back(w.records[rn]);
	      }
	      w.gcq.push_back(v);
	    }
	    w.hints.erase(publish_head(hd(g), g.step_r));
	    if (g.step_drained) {
	      g.step = DRAIN_SEND;
	      g.step_cs = *g.step_drained;
	      g.step_drained.reset();
	    } else {
	      g.step = NONE;
	    }
	    return std::nullopt;
	  }});
      break;
    case LOST_JOIN:
      acts.push_back({fmt::format("gw{} resend fsio_join (reply lost)", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.step = NONE;
	    fsio::join_in in{hd(g), g.lost_seq, static_cast<bool>(g.lost_writer),
			     g.lost_nonce, 10, w.dead_for(g)};
	    fsio::join_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    const int r = m_join(w.head, in, out, fx);
	    if (r == 0 && !out.already_applied) {
	      return fmt::format("gw{}'s resent fsio_join applied again",
				 glabel(g));
	    }
	    if (r < 0) {
	      w.head = save;
	    }
	    /* §3, Z22:  after the work it hands back, the hint stays while
	     * the head counts opens of the handle's it no longer holds, or
	     * keeps its last sequence number (open_hints()) */
	    g.lost_check = 1;
	    /* §3, Z22:  the reply rebuilt:  the binding from its own record,
	     * where its handle's count exceeds what its opens account for;
	     * construct, if that chunk set is constructing and it joined as
	     * writer */
	    std::optional<fid_t> bound;
	    if (auto i = w.head.opens.find(g.inc); i != w.head.opens.end()) {
	      if (auto h = i->second.handles.find(g.handle);
		  h != i->second.handles.end()) {
		for (const auto& [id, c] : h->second.chunk_sets) {
		  uint32_t local = 0;
		  for (const auto& o : g.opens) {
		    local += o.cs == id && o.writer == static_cast<bool>(g.lost_writer);
		  }
		  /* §4.1:  a move's or a closed writer's reader count is no
		   * open of its own */
		  const uint32_t moved = (h->second.moved_from == id) +
		    (h->second.kept_reader == id);
		  const uint32_t n = g.lost_writer ? c.writers : c.readers - moved;
		  if (n > local) {
		    bound = id;
		  }
		}
		/* moved into a session since abandoned:  as with the reply, a
		 * write open of what it joined, whose close releases the count
		 * the move kept */
		if (!bound && g.lost_writer) {
		  bound = h->second.moved_from;
		}
	      }
	    }
	    if (!bound || !w.head.hdr) {
	      return std::nullopt;     // its state went:  the open failed
	    }
	    const auto* e = w.head.hdr->find(*bound);
	    if (!e) {
	      return std::nullopt;
	    }
	    if (!g.lost_writer) {
	      const auto t = entry_tail(w, *e);
	      g.opens.push_back(LOpen{false, *bound, t});
	      g.read_tok = t;
	      return std::nullopt;
	    }
	    auto sn = sname(*bound);
	    /* §4.1:  it reads a shadow once built;  until then, moved into
	     * another's construction, or bound to no shadow, the content of
	     * the generation it joined */
	    std::string reads = writable(w, *bound) ? sn : entry_tail(w, *e);
	    if (e->state == state::CONSTRUCTING &&
		!(w.head.hdr->created && e->shadow &&
		  e->shadow->constructor == hd(g))) {
	      /* moved there:  what it joined, where its move kept a count */
	      const auto& mf = w.head.find(hd(g))->moved_from;
	      const auto* p = mf ? w.head.hdr->find(*mf) :
		e->shadow && e->shadow->parent ?
		w.head.hdr->find(*e->shadow->parent) : nullptr;
	      reads = p ? entry_tail(w, *p) : w.head_tok();
	    }
	    g.opens.push_back(LOpen{true, *bound, reads});
	    if (e->state == state::CONSTRUCTING && w.head.hdr->created &&
		e->shadow && e->shadow->constructor == hd(g)) {
	      /* a create's join constructs (§3.1 step 0):  the shadow built
	       * on what the join cloned, its pseudo-manifest;  a writer moved
	       * into another's construction is not its constructor (§4.1) */
	      w.storage.insert(sn);
	      w.base[sn] = w.pms.count(sn) ? w.pms.at(sn) : w.head_tok();
	      g.step = CONSTRUCT;
	      g.step_cs = *bound;
	    }
	    return std::nullopt;
	  }});
      break;
    case LOST_REBIND:
      acts.push_back({fmt::format("gw{} resend fsio_rebind {} (reply lost)",
				  glabel(g), sname(g.lost_to)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    const auto from = g.step_cs;
	    const auto to = g.lost_to;
	    g.step = NONE;
	    fsio::rebind_out out;
	    auto save = w.head;
	    const int r = m_rebind(w.head, hd(g), g.lost_seq, from, to, 1, &out);
	    if (r == 0 && !out.already_applied) {
	      return fmt::format("gw{}'s resent fsio_rebind applied again",
				 glabel(g));
	    }
	    if (r < 0) {
	      w.head = save;
	    }
	    /* §3, Z22:  the hint after the work handed back
	     * (open_hints()) */
	    g.lost_check = 1;
	    /* §3, Z22:  the reply rebuilt from its record:  its reader moved
	     * if its handle counts more readers on `to` than its opens there */
	    uint32_t on_to = 0;
	    if (auto i = w.head.opens.find(g.inc); i != w.head.opens.end()) {
	      if (auto h = i->second.handles.find(g.handle);
		  h != i->second.handles.end()) {
		if (auto c = h->second.chunk_sets.find(to);
		    c != h->second.chunk_sets.end()) {
		  on_to = c->second.readers;
		}
	      }
	    }
	    uint32_t local = 0;
	    for (const auto& o : g.opens) {
	      local += !o.writer && o.cs == to;
	    }
	    if (on_to > local) {
	      for (auto& o : g.opens) {
		if (!o.writer && o.cs == from) {
		  o.cs = to;
		  o.storage = sname(to);
		  break;
		}
	      }
	    }
	    return std::nullopt;
	  }});
      break;
    case LOST_TRUNC:
      acts.push_back({fmt::format("gw{} resend fsio_truncate {} (reply lost)",
				  glabel(g), sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    const auto cs = g.step_cs;
	    g.step = NONE;
	    fsio::truncate_out out;
	    auto save = w.head;
	    name_olh(w);
	    const int r = m_truncate(w.head, hd(g), g.lost_seq, cs,
				     g.lost_to.counter, out);
	    if (r == 0 && !out.already_applied) {
	      return fmt::format("gw{}'s resent fsio_truncate applied again",
				 glabel(g));
	    }
	    if (r < 0) {
	      w.head = save;
	    }
	    g.lost_check = 1;         // the hint (open_hints())
	    return std::nullopt;
	  }});
      break;
    case LOST_LEAVE:
      acts.push_back({fmt::format("gw{} resend fsio_leave {} (reply lost)", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    const auto cs = g.step_cs;
	    g.step = NONE;
	    fsio::leave_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    const int r = m_leave(w.head, hd(g), g.lost_seq, cs, g.lost_writer,
				  w.dead_for(g), out, fx, nullptr);
	    if (r == 0 && !out.already_applied) {
	      return fmt::format("gw{}'s resent fsio_leave of {} applied again",
				 glabel(g), sname(cs));
	    }
	    if (r < 0) {
	      w.head = save;           // EINVAL:  its record went, so done (§3)
	    } else {
	      apply_remove_head(w, fx);
	    }
	    /* §4.1, C8 (b):  a reader binding the lost leave kept, from its
	     * handle's record */
	    if (g.lost_writer) {
	      if (auto i = w.head.opens.find(g.inc); i != w.head.opens.end()) {
		if (auto k = i->second.handles.find(g.handle);
		    k != i->second.handles.end() && k->second.kept_reader == cs) {
		  g.kept = cs;
		  g.closed_on = cs;
		} else if (k == i->second.handles.end() &&
			   i->second.seqs.count(g.handle) &&
			   kept_count_published(w.head, cs)) {
		  /* its record emptied into its last sequence number by the
		   * publish that removed a count it kept:  its kept leave ends
		   * that number.  Not a fenced finalize's taking of its open,
		   * whose hint stays for the expirer (H1) */
		  g.kept = cs;
		}
	      }
	    }
	    /* §3, Z22:  the handle does any work the re-read hands back;
	     * once it is done, open_hints() decides the hint */
	    g.lost_check = 1;
	    /* §3, Z22:  the reply rebuilt from the head:  its publish to run,
	     * or a drained chunk set to send */
	    if (w.head.hdr) {
	      const auto* e = w.head.hdr->find(cs);
	      if (e && e->state == state::PUBLISHING && e->publishing &&
		  e->publishing->publisher == hd(g)) {
		g.step = PUBLISH_HINT;
		g.step_cs = cs;
	      } else if (e && e->drained) {
		g.step = DRAIN_SEND;
		g.step_cs = cs;
	      } else {
		for (const auto& d : w.head.hdr->chunk_sets) {
		  if (d.drained) {
		    g.step = DRAIN_SEND;
		    g.step_cs = d.id;
		    break;
		  }
		}
	      }
	    }
	    return std::nullopt;
	  }});
      break;
    case DRAIN_SEND:
      acts.push_back({fmt::format("gw{} drain {}", glabel(g), sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    const auto* e = w.head.hdr ? w.head.hdr->find(g.step_cs) : nullptr;
	    if (e) {
	      if (e->manifest_at == at::SHADOW) {
		if (auto v = check_manifest(w, e->id, "drain")) {
		  return v;
		}
	      }
	      w.gcq.push_back(drain_objects(w, *e));
	      cls_rgw_fsio_effects fx;
	      std::optional<fid_t> next;
	      m_forget(w.head, g.step_cs, fx, &next);
	      apply_remove_head(w, fx);
	      if (next) {
		g.step_cs = *next;           // §3.4:  the drain it let happen
		return std::nullopt;
	      }
	    }
	    g.step = NONE;
	    if (!FSIO_SKIP_CHECK(MULTI_DRAIN_HEADER_READ)) {
	      g.owe_reread = 1;		// §3.4:  the rest, from the header
	    }
	    return std::nullopt;
	  }});
      break;
    default:
      break;
    }
    fail_actions(g, gi, acts);
    return;
  }

  for (int lost = 0; lost < 2 && !g.did_read && g.role != 'w' &&
	 !deleg_bars(w0, gi); ++lost) {
    if (lost && !(cfg.lost_reply && !g.did_lose_join)) {
      continue;
    }
    acts.push_back({fmt::format("gw{} open-read{}", glabel(g),
				lost ? " (reply lost)" : ""),
	[gi, inc, lost](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  g.did_read = 1;
	  fsio::join_in in{hd(g), 0, false, w.nonce_for_join(), 10, w.dead_for(g)};
	  fsio::join_out out;
	  cls_rgw_fsio_effects fx;
	  auto save = w.head;
	  /* Z24, 2026-11-25:  a name being created exists from its create;
	   * its only content is its shadow */
	  const bool unpublished = !w.head.exists || w.head.tracking_only();
	  if (counted_join(w.head, g, in, out, fx) < 0) {
	    w.head = save;
	    return std::nullopt;
	  }
	  /* D4:  a session with data written is the view a new open joins,
	   * after a removal too (D6:  a creation under way) */
	  const auto* lv = live_view(save);
	  if (unpublished) {
	    const auto* sh = save.hdr && (save.hdr->created || lv) &&
	      save.hdr->cur_shadow ? save.hdr->find(*save.hdr->cur_shadow)
				   : nullptr;
	    if (!sh || sh->state != state::READY || out.bound != sh->id) {
	      return fmt::format("gw{} opened a name with no S3 object to read, "
				 "not bound to its creation's or session's ready "
				 "shadow", inc);
	    }
	  } else if (lv && out.bound != lv->id) {
	    return fmt::format("gw{} opened while {} has data written, bound to "
			       "{} (D4)", inc, sname(lv->id), sname(out.bound));
	  }
	  w.took_nonce();
	  if (lost) {
	    return lose_join(g, in);
	  }
	  g.opens.push_back(LOpen{false, out.bound,
				  unpublished || lv ? sname(out.bound)
						    : w.head_tok()});
	  g.read_tok = w.head_tok();
	  return std::nullopt;
	}});
  }
  /* W12, §3.3:  an open after the published content moved, by an S3
   * overwrite or an NFS publish, joins as reader and binds the published
   * content;  the first open keeps what it opened */
  if (cfg.reopen && g.did_read && !g.did_reopen && g.role != 'w' &&
      !g.read_tok.empty() && w0.head_tok() != g.read_tok) {
    acts.push_back({fmt::format("gw{} reopen-read", glabel(g)),
	[gi, inc](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  g.did_reopen = 1;
	  fsio::join_in in{hd(g), 0, false, w.nonce_for_join(), 10, w.dead_for(g)};
	  fsio::join_out out;
	  cls_rgw_fsio_effects fx;
	  auto save = w.head;
	  if (counted_join(w.head, g, in, out, fx) < 0) {
	    w.head = save;
	    return std::nullopt;
	  }
	  w.took_nonce();
	  /* D4:  the session with data written while there is one */
	  if (const auto* lv = live_view(save)) {
	    g.opens.push_back(LOpen{false, out.bound, sname(out.bound)});
	    if (out.bound != lv->id) {
	      return fmt::format("gw{}'s second read open binds {}, not the "
				 "session {} (D4)", inc, sname(out.bound),
				 sname(lv->id));
	    }
	    return std::nullopt;
	  }
	  g.opens.push_back(LOpen{false, out.bound, w.head_tok()});
	  const auto* e = w.head.hdr->find(out.bound);
	  if (!e || e->state != state::PUBLISHED) {
	    return fmt::format("gw{}'s second read open binds {}, not the "
			       "published content", inc, sname(out.bound));
	  }
	  return std::nullopt;
	}});
  }
  for (int lost = 0; lost < 2 && !g.did_write && g.role != 'r' &&
	 !deleg_bars(w0, gi); ++lost) {
    if (lost && !(cfg.lost_reply && !g.did_lose_join)) {
      continue;
    }
    /* Z24:  with FSIO_MODEL_CREATE every write open is a create,
     * unchecked, or exclusive (not with a lost reply) */
    for (int excl = 0; excl < (cfg.create && !lost ? 2 : 1); ++excl) {
    acts.push_back({fmt::format("gw{} open-write{}{}", glabel(g),
				excl ? " (exclusive)" : "",
				lost ? " (reply lost)" : ""),
	[gi, inc, lost, excl](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  g.did_write = 1;
	  fsio::join_in in{hd(g), 0, true, w.nonce_for_join(), 10, w.dead_for(g)};
	  if (cfg.create) {
	    in.create = excl ? fsio::create_mode::EXCLUSIVE
			     : fsio::create_mode::UNCHECKED;
	  }
	  fsio::join_out out;
	  cls_rgw_fsio_effects fx;
	  auto save = w.head;
	  /* an S3 object, a creation under way, or a session with data
	   * written (D6);  not a removed name's tracking-only head */
	  bool live = false;		// the core's live_session():  data written
	  if (w.head.hdr && w.head.hdr->cur_shadow && !w.head.olh) {
	    const auto* e = w.head.hdr->find(*w.head.hdr->cur_shadow);
	    live = e && e->shadow && e->shadow->data_written;
	  }
	  const bool named = w.head_real() ||
	    (w.head.hdr && (w.head.hdr->created || live));
	  if (int r = counted_join(w.head, g, in, out, fx); r < 0) {
	    w.head = save;
	    if (r == -EEXIST && !named) {
	      return fmt::format("gw{}'s exclusive create of an absent name "
				 "returned EEXIST", inc);
	    }
	    /* D4:  with create, a removed name begins a creation */
	    if (r == -ENOENT && cfg.create && !named && !w.head.olh) {
	      return fmt::format("gw{}'s create of a removed name returned "
				 "ENOENT (D4)", inc);
	    }
	    return std::nullopt;
	  }
	  if (excl && named) {
	    return fmt::format("gw{}'s exclusive create succeeded over an "
			       "existing name", inc);
	  }
	  w.took_nonce();
	  apply_clones(w, fx, w.head_tok());   // its effects ran in the op
	  attr_join(w, g, out.bound);
	  if (cfg.attrs && out.construct) {
	    oa::apply(w.oattrs, oa::Build{osid(w, out.bound)});	// a create's
	  }
	  if (lost) {
	    return lose_join(g, in);
	  }
	  auto s = sname(out.bound);
	  if (out.construct && w.head.hdr && w.head.hdr->created) {
	    /* Z24:  the gateway writes the shadow head, a fresh layout
	     * as its pseudo-manifest:  no content */
	    w.pms[s] = "";
	    w.creates.insert(s);
	  }
	  /* §4.1:  bound to the generation it joined, read as its content,
	   * until its first write constructs;  a create's shadow at once */
	  const bool shadow = on_shadow(w, out.bound);
	  g.opens.push_back(LOpen{true, out.bound, shadow ? s : w.head_tok()});
	  if (cfg.deleg && gw_index(w, g) == 0) {
	    /* rgw_deleg's re-check:  granted only while no other gateway
	     * has the file open */
	    bool others = false;
	    for (size_t i = 1; i < w.gws.size(); ++i) {
	      others |= !w.gws[i].opens.empty();
	    }
	    if (!others) {
	      g.opens.back().delegated = 1;
	      g.opens.back().joined = g.opens.back().storage;
	    }
	  }
	  if (out.construct) {
	    w.storage.insert(s);
	    w.base[s] = w.head_tok();
	    g.step = CONSTRUCT;
	    g.step_cs = out.bound;
	  } else if (shadow && w.base[s] != w.head_tok()) {
	    /* a new open sees the current content (plan §6.5) -- or the
	     * session with data written an S3 write carried (D6), which is
	     * NFS's one view whatever S3 did since */
	    const auto* e = w.head.hdr ? w.head.hdr->find(out.bound) : nullptr;
	    const bool carried = !w.head.olh && e && e->shadow &&
	      e->shadow->data_written;
	    if (!carried) {
	      return fmt::format("gw{}'s new write open joins {}, built on {}, "
				 "but the head is {}", inc, s, w.base[s],
				 w.head_tok());
	    }
	  }
	  return std::nullopt;
	}});
    }
  }
  /* FSIO_MODEL_ATTRS:  one rgw_file change, privileged:  a chmod setting
   * S_ISUID (the deliberate set, §3.5 unpriv_written), or a chown (its
   * clear, §4.6) */
  for (int k = 0; cfg.attrs && !g.did_setattr && w0.head.exists && k < 2;
       ++k) {
    acts.push_back({fmt::format("gw{} {}", glabel(g),
				k ? "chown 0" : "chmod 4755"),
	[gi, k](World& w) -> std::optional<std::string> {
	  const World before = w;
	  w.gws[gi].did_setattr = 1;
	  oa::RgwFileChange c;
	  c.privileged = true;
	  c.now = tick(w);
	  if (k) {
	    c.uid = 0;
	  } else {
	    c.mode = 04755;
	  }
	  c.head_time = c.now - 1;		// the op's mtime must exceed it
	  fsio::setattrs_in in;
	  in.expected_id_tag = w.head.id_tag;
	  in.id_tag = w.head.id_tag.empty() ? "" :
	    fmt::format("t{}", w.next_tag++);
	  in.change = fsio_attr::to_core(c);
	  in.now = fsio_attr::rt(c.now);
	  in.head_mtime = fsio_attr::rt(c.now - 1);
	  if (int r = m_setattrs(w.head, in); r < 0) {
	    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	      /* DECISIONS 2026-12-20:  a shadow constructing;  librgw returns
	       * EAGAIN, the client retries later:  nothing changed */
	      w = before;
	      return std::nullopt;
	    }
	    return fmt::format("an rgw_file change:  {}", r);
	  }
	  oa::apply(w.oattrs, c);
	  return attr_check(w, "an rgw_file change");
	}});
  }
  for (size_t oi = 0; oi < g.opens.size(); ++oi) {
    const auto& o = g.opens[oi];
    construct_action(w0, gi, oi, acts);
    rejoin_action(w0, gi, oi, acts);
    /* FSIO_MODEL_OVERWRITE:  an appender's later write at 0, which sends
     * fsio_overwrite before it replies;  then that call resent, after
     * whatever happened between (§4.6, stage 4:  not sequenced) */
    if (cfg.overwrite && gi != 0 && o.writer && g.did_io && !g.did_over &&
	writes_shadow(w0, o)) {
      acts.push_back({fmt::format("gw{} write-over {}", glabel(g), o.storage),
	  [gi, oi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    auto& o = g.opens[oi];
	    g.did_over = 1;
	    g.over_cs = o.cs;
	    name_olh(w);
	    if (m_overwrite(w.head, hd(g), o.cs, 0) < 0) {
	      return std::nullopt;           // fails to the client
	    }
	    overwrite_note(w, o.cs, 0, o.instance);
	    return std::nullopt;
	  }});
    }
    if (cfg.overwrite && g.did_over == 1 && g.alive && oi == 0) {
      acts.push_back({fmt::format("gw{} resend fsio_overwrite", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.did_over = 2;
	    name_olh(w);
	    (void)m_overwrite(w.head, hd(g), g.over_cs, 0);
	    return std::nullopt;
	  }});
    }
    /* FSIO_MODEL_ATTRS:  the write by a caller without privilege, too */
    for (int up = 0; o.writer && !g.did_io && writes_shadow(w0, o) &&
	   up < (cfg.attrs ? 2 : 1); ++up) {
      acts.push_back({fmt::format("gw{} write {}{}", glabel(g), o.storage,
				  up ? " (unprivileged)" : ""),
	  [gi, oi, up](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.did_io = 1;
	    auto& o = g.opens[oi];
	    bool failed;
	    if (auto v = first_write(w, g, o, !up, failed)) {
	      return v;
	    }
	    if (failed) {
	      return std::nullopt;           // fails to the client
	    }
	    const auto* e = w.head.hdr ? w.head.hdr->find(o.cs) : nullptr;
	    if (!e) {
	      return std::nullopt;           // fails to the client
	    }
	    if (w.fenced.count(o.storage)) {
	      return std::nullopt;           // fenced:  fails to the client
	    }
	    if (!w.storage.count(o.storage)) {
	      return fmt::format("write to {}, collected", o.storage);
	    }
	    if (e->state == state::PUBLISHED) {
	      return fmt::format("write into published {}", o.storage);
	    }
	    ++w.acked[o.storage];
	    w.data_acked.insert(o.storage);
	    if (cfg.rearm) {
	      if (!g.wrote.empty() && !continues(w, o.storage, g.wrote)) {
		return fmt::format("gw{} writes to {}, which lacks its earlier "
				   "writes to {}", glabel(g), o.storage,
				   g.wrote);
	      }
	      g.wrote = o.storage;
	    }
	    return attr_write(w, g, o.cs, !up);
	  }});
    }
    for (int lost = 0; lost < 2 && cfg.sizes && o.writer && !g.did_trunc &&
	   writes_shadow(w0, o); ++lost) {
      if (lost && !(cfg.lost_reply && !g.did_lose_trunc)) {
	continue;
      }
      acts.push_back({fmt::format("gw{} truncate {}{}", glabel(g), o.storage,
				  lost ? " (reply lost)" : ""),
	  [gi, oi, lost](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.did_trunc = 1;
	    auto& o = g.opens[oi];
	    auto before = w.head;
	    const auto seq = g.seq + 1;
	    /* each writer truncates to its own size */
	    const uint64_t size = 5 - 2 * std::min<size_t>(gi, 2);
	    /* with attributes, the truncate's time, which its record takes:  a
	     * size change is a data write (§4.1), the session's last */
	    const oa::Time now = cfg.attrs ? tick(w) : 0;
	    fsio::truncate_out out;
	    name_olh(w);
	    const int r = m_truncate(w.head, hd(g), seq, o.cs, size, out);
	    if (auto v = frozen_check(before, w.head, o.cs, "fsio_truncate")) {
	      return v;
	    }
	    if (r < 0) {
	      return std::nullopt;           // publishing (W14):  fails
	    }
	    g.seq = seq;
	    overwrite_note(w, o.cs, size, o.instance);
	    if (cfg.attrs && w.oattrs.sessions.count(osid(w, o.cs))) {
	      oa::apply(w.oattrs, oa::DataWrite{osid(w, o.cs),
				  static_cast<oa::HandleId>(g.inc), true, now,
				  now - 1, true});
	      auto& t = w.rec_time[sname(o.cs)];
	      t = std::max(t, now);
	    }
	    g.lost_to = fid_t{size, 0};        // the size, for its resend
	    if (lost) {
	      /* §3.3:  applied, its reply lost:  resent;  its size and time are
	       * the record's, which the reply does not carry */
	      g.did_lose_trunc = 1;
	      g.resend.reset();
	      g.step = LOST_TRUNC;
	      g.step_cs = o.cs;
	      g.lost_seq = seq;
	      return std::nullopt;
	    }
	    g.resend.reset();
	    if (g.resent < cfg.resends) {
	      Resend rs{Counted::TRUNCATE, seq};
	      rs.cs = o.cs;
	      rs.size = size;
	      g.resend = rs;
	    }
	    return std::nullopt;
	  }});
    }
    if (!o.writer && !g.did_follow && w0.head.hdr) {
      const auto* e = w0.head.hdr->find(o.cs);
      if (e && e->state == state::PUBLISHED) {
	for (const auto& t : w0.head.hdr->chunk_sets) {
	  const auto& c = w0.head.hdr->cur_shadow;
	  if (c && t.id == *c && t.state == state::READY) {
	    auto to = t.id;
	    for (int lost = 0; lost < 2; ++lost) {
	    if (lost && !(cfg.lost_reply && !g.did_lose_rebind)) {
	      continue;
	    }
	    acts.push_back({fmt::format("gw{} follow {}{}", glabel(g), sname(to),
					lost ? " (reply lost)" : ""),
		[gi, oi, to, lost](World& w) -> std::optional<std::string> {
		  auto& g = w.gws[gi];
		  g.did_follow = 1;
		  auto& o = g.opens[oi];
		  if (counted_rebind(w.head, g, o.cs, to, 1) == 0) {
		    if (lost) {
		      /* §3, Z22:  applied, its reply lost:  the gateway knows
		       * only what it sent */
		      g.did_lose_rebind = 1;
		      g.resend.reset();
		      g.step = LOST_REBIND;
		      g.step_cs = o.cs;
		      g.lost_to = to;
		      g.lost_seq = g.seq;
		      return std::nullopt;
		    }
		    o.cs = to;
		    o.storage = sname(to);
		  }
		  return std::nullopt;
		}});
	    }
	  }
	}
      }
    }
    if (!o.writer && w0.head.hdr) {
      /* round 26 (2026-12-02):  a reader of a gateway that writes follows
       * what its writer is bound to -- its shadow, or the content a writer
       * not yet constructed joined -- a deferred generation's too;  once per shadow,
       * not once per gateway as the follow above:  a reader that followed
       * the current shadow follows again when an S3 write defers it */
      const auto& c = w0.head.hdr->cur_shadow;
      for (const auto& wo : g.opens) {
	const auto* t = wo.writer ? w0.head.hdr->find(wo.cs) : nullptr;
	if (!t || t->id == o.cs || (c && t->id == *c) ||
	    (t->is_shadow() &&
	     !(t->state == state::READY || t->state == state::PUBLISHING))) {
	  continue;
	}
	auto to = t->id;
	/* the reader reads what its writer reads:  the writer's storage */
	const auto storage = wo.storage;
	acts.push_back({fmt::format("gw{} follow own {}", glabel(g), sname(to)),
	    [gi, oi, to, storage](World& w) -> std::optional<std::string> {
	      auto& g = w.gws[gi];
	      auto& o = g.opens[oi];
	      fsio::rebind_out out;
	      const int r = counted_rebind(w.head, g, o.cs, to, 1, &out);
	      if (r == 0) {
		g.did_follow = 1;
		o.cs = to;
		o.storage = storage;
		if (out.drained) {
		  /* from content an S3 write retired, its last reader gone
		   * (§3.4, A19):  the drain is the follower's */
		  g.step = DRAIN_SEND;
		  g.step_cs = *out.drained;
		}
	      } else if (r != -CLS_RGW_ERR_FSIO_BUSY) {
		/* refused only while the head still holds the gateway's writer
		 * on `to` and its reader on the source:  an expired gateway's
		 * opens are gone, and EINVAL is right for it */
		const auto* rec = w.head.find(hd(g));
		const bool held = rec && rec->chunk_sets.count(to) &&
		  rec->chunk_sets.at(to).writers > 0 &&
		  rec->chunk_sets.count(o.cs) &&
		  rec->chunk_sets.at(o.cs).readers > 0;
		if (held) {
		  return fmt::format("gw{}'s reader cannot follow its writer's "
				     "binding {}:  fsio_rebind returned {}",
				     glabel(g), sname(to), r);
		}
	      }
	      return std::nullopt;
	    }});
	break;
      }
    }
    for (int lost = 0; lost < 3; ++lost) {
    /* lost == 2:  the close refused by policy (§3.5 item 4, 8h) */
    const bool refused = lost == 2;
    if (lost == 1 && !(cfg.lost_reply && !g.did_lose)) {
      continue;
    }
    if (refused && !(cfg.discard && o.writer)) {
      continue;
    }
    acts.push_back({fmt::format("gw{} close-{} {}{}", glabel(g),
				o.writer ? "write" : "read", o.storage,
				refused ? " (refused)" :
				lost ? " (reply lost)" : ""),
	[gi, oi, lost, refused](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  auto o = g.opens[oi];
	  g.opens.erase(g.opens.begin() + oi);
	  /* §3.4, S1 (a):  a writer moved since its open, as the gateway
	   * reads it from its record before the leave */
	  const auto at = o.writer ? writer_at(w, g, o.cs) : o.cs;
	  fsio::leave_out out;
	  cls_rgw_fsio_effects fx;
	  auto save = w.head;
	  int lr = counted_leave(w.head, g, o.cs, o.writer, w.dead_for(g), out,
				 fx, nullptr, false, refused);
	  if (lr < 0) {
	    w.head = save;
	    if (!o.writer && !FSIO_SKIP_CHECK(CLOSE_EINVAL_REREADS)) {
	      reread_after_einval(w, g);
	      return std::nullopt;
	    }
	    g.release_failed = 1;         // keeps its hint (H1)
	    return std::nullopt;
	  }
	  apply_remove_head(w, fx);
	  if (refused) {
	    discarded(w, at);
	  }
	  if (lost == 1) {
	    /* §3, Z22:  applied, its reply lost:  the gateway knows only
	     * what it sent */
	    g.did_lose = 1;
	    g.resend.reset();
	    g.kept.reset();		// its reply's;  the resend rebuilds it
	    g.closed_on.reset();
	    g.step = LOST_LEAVE;
	    g.step_cs = at;
	    g.lost_seq = g.seq;
	    g.lost_writer = o.writer;
	    return std::nullopt;
	  }
	  if (out.publishing) {
	    g.step = PUBLISH_HINT;
	    g.step_cs = out.left;
	    g.step_drained = out.drained;	// sent after the publish
	  } else if (out.drained) {
	    g.step = DRAIN_SEND;
	    g.step_cs = *out.drained;
	  }
	  return std::nullopt;
	}});
    }
  }
  fail_actions(g, gi, acts);
}

/* versioned:  the content an OLH entry names (§2.2) */
std::string entry_tail(const World& w, const cls_rgw_fsio_chunk_set& e)
{
  if (e.manifest_at == at::INSTANCE && e.instance) {
    auto v = w.versions.find(*e.instance);
    return v == w.versions.end() ? std::string{} : v->second.tail;
  }
  if (e.manifest_at == at::HEAD) {
    return w.head_tok();                 // the head's own content (§2.5a)
  }
  if (e.manifest_at == at::CLONE && e.clone) {
    auto r = w.records.find(rname(*e.clone));
    return r == w.records.end() ? std::string{} : r->second;
  }
  return sname(e.id);
}

/* versioned:  the version whose content an open reads, from the header
 * (§2.5):  its entry's instance, or a publishing shadow's new version;
 * a shadow not yet publishing is no version's */
std::string open_version(const World& w, const LOpen& o)
{
  const auto* e = w.head.hdr ? w.head.hdr->find(o.cs) : nullptr;
  if (!e) {
    return o.instance;
  }
  if (e->manifest_at == at::INSTANCE && e->instance) {
    return *e->instance;
  }
  if (e->publishing) {
    return e->publishing->instance;
  }
  if (e->manifest_at == at::HEAD) {
    return "null";                       // the head's content (§2.5a)
  }
  return {};
}

/* versioned:  the newest live version, after a removal of the current one */
void relink(World& w)
{
  w.olh_cur.clear();
  uint64_t best = w.marker_epoch;	// a newer delete marker stays current
  for (const auto& [i, v] : w.versions) {
    if (v.ih.exists && !v.ih.id_tag.empty() && !v.unlinked &&
	v.epoch >= best) {
      best = v.epoch;
      w.olh_cur = i;
    }
  }
}

/* versioned:  an open count drained;  its GC entries, then ocnt_forget */
void ocnt_send(World& w, const std::string& inst)
{
  auto v = w.versions.find(inst);
  if (v == w.versions.end() || !v->second.ih.ocnt) {
    return;
  }
  std::vector<std::string> objs;
  std::vector<cls_rgw_fsio_id> sent;
  for (const auto& d : v->second.ih.ocnt->deferred) {
    objs.push_back(tok(d.manifest));
    objs.push_back(fmt::format("B{}", d.clone.counter));
    sent.push_back(d.clone);
  }
  if (!objs.empty()) {
    w.gcq.push_back(objs);
  }
  cls_rgw_fsio_effects fx;
  m_ocnt_forget(v->first, v->second.ih, sent, fx);
  if (fx.remove_head) {
    w.versions.erase(v);
  }
}

/* the incarnations an expirer call may treat as dead:  `dead` less a
 * zombie not yet graced that holds a versioned publish.  Taking that over
 * would let the zombie's instance write (its claim not aborted by the
 * takeover), rewrite and link, on objects the takeover does not touch,
 * land after the expirer's;  it waits for grace, when the lease has
 * stopped the zombie (DECISIONS 2026-12-08, the lease and grace) */
boost::container::flat_set<uint64_t> expirable(const World& w, boost::container::flat_set<uint64_t> dead)
{
  if (!w.head.hdr) {
    return dead;
  }
  for (const auto& g : w.gws) {
    if (!dead.count(g.inc) || !g.alive || !g.zombie ||
	w.graced.count(g.inc)) {
      continue;
    }
    for (const auto& e : w.head.hdr->chunk_sets) {
      if (e.state == state::PUBLISHING && e.publishing &&
	  e.publishing->publisher.incarnation == g.inc &&
	  !e.publishing->instance.empty()) {
	dead.erase(g.inc);
	break;
      }
    }
  }
  return dead;
}

/* a gateway's versioned publish still able to link:  its claim live, or
 * written;  its gateway able to act;  and the header's publishing
 * record, from its leave to its fsio_publish, still naming it the
 * publisher -- the expirer took over a
 * presumed-dead one, or completed it, and its link then fails its
 * expectation and its retarget CONFLICT
 * (inflight/fsio-publish-link-fence.md, F2) */
bool publish_live(const World& w, const Gw& p)
{
  /* crashed, or a zombie stopped at its window's end (16a) */
  if (!p.alive || stopped_zombie(w, p)) {
    return false;
  }
  auto pv = w.versions.find(p.pub_instance);
  if (pv == w.versions.end() ||
      !(pv->second.claim == p.pub_token ||
	(!pv->second.ih.id_tag.empty() && !pv->second.claim))) {
    return false;
  }
  const auto* e = w.head.hdr ? w.head.hdr->find(p.step_cs) : nullptr;
  return e && e->publishing && e->publishing->publisher == hd(p);
}

/* a versioned bucket's gateway (stage A):  an open reads the OLH, adds its
 * incarnation to that version's open count, then joins (§2.5, §3.1);  a
 * close leaves, and the count goes when nothing is bound to the version;
 * the last writer's close publishes a new version (§4.2, normal path) */
/* §3.1 step 0, 8i:  RGW begins an OLH on a name with none, absent or a
 * tracking-only head (A33):  an ID tag, an OLH tag, no OLH info until the
 * link.  Skipped:  on a tracking-only head its create was exclusive and
 * met the object, so nothing links (false) */
bool begin_olh(World& w)
{
  if (w.head.olh) {
    return true;
  }
  if (w.head.exists && FSIO_SKIP_CHECK(OLH_BEGUN_ON_TRACKING_ONLY)) {
    return false;
  }
  w.head.exists = true;
  w.head.olh = true;
  if (w.head.id_tag.empty()) {
    w.head.id_tag = fmt::format("o{}", w.next_tag++);
  }
  return true;
}

/* --- stage 3 (vattrs):  versioned rgw_file changes (§3.9) --- */

/* what the OLH names, as the gateway and CLS decode it, set on the head
 * before a call that reads it */
void name_olh(World& w)
{
  if (!w.head.olh) {
    return;
  }
  w.head.olh_removed = w.olh_cur.empty();
  w.head.olh_instance = w.olh_cur;
}

/* --- stage 3 (vattrs):  the versioned publish's attributes (§4.2) --- */

/* the instance head of a version, the null version's being the head's
 * own (§2.5a);  none if it holds no version */
cls_rgw_fsio_instance_head* version_ih(World& w, const std::string& inst)
{
  auto v = w.versions.find(inst);
  if (v == w.versions.end() || !v->second.ih.exists ||
      v->second.ih.id_tag.empty()) {
    return nullptr;
  }
  return &v->second.ih;
}

/* a publish released after its displacement returned BUSY, retried by
 * its idle timer:  the instance id, token and epoch it drew go back when
 * nothing names them and nothing drew after them, so the retry is the
 * state it was (the real gateway draws new ones;  their values carry
 * nothing a retry depends on).  Without this, a retry while another
 * publish holds its tag is a path drawing new ids without end, which the
 * search cannot tell from a livelock */
void give_back_draws(World& w, Gw& g)
{
  const auto& inst = g.pub_instance;
  if (w.versions.count(inst) || w.olh_cur == inst ||
      std::ranges::any_of(w.xs, [&](const Expirer& x) {
	return x.inst == inst || x.aborted == inst;
      }) || w.oversion.count(inst)) {
    return;
  }
  for (const auto& h : w.hints) {
    if (h.instance == inst) {
      return;
    }
  }
  /* a displacement tag holds a claim token */
  if (w.head.displaced_by == g.pub_token) {
    return;
  }
  for (const auto& [i, v] : w.versions) {
    if (v.ih.displaced_by == g.pub_token || v.claim == g.pub_token) {
      return;
    }
  }
  if (w.head.hdr) {
    for (const auto& e : w.head.hdr->chunk_sets) {
      if ((e.instance && *e.instance == inst) ||
	  (e.publishing && (e.publishing->instance == inst ||
			    e.publishing->token == g.pub_token))) {
	return;
      }
    }
  }
  auto num = [](const std::string& id) {
    return std::stoull(id.substr(1));
  };
  if (w.next_i != num(inst) + 1 || w.next_tag != num(g.pub_token) + 1 ||
      w.next_epoch != g.pub_epoch + 1) {
    return;
  }
  --w.next_i;
  --w.next_tag;
  --w.next_epoch;
}

/* §4.2 step 2:  the version a publish displaces:  the one the OLH names,
 * or with a delete marker current the newest that is not one */
std::string displaced_now(const World& w)
{
  if (!w.olh_cur.empty()) {
    return w.olh_cur;
  }
  std::string best;
  uint64_t e = 0;
  for (const auto& [i, v] : w.versions) {
    if (v.ih.exists && !v.ih.id_tag.empty() && !v.placeholder() &&
	!v.unlinked && (best.empty() || v.epoch >= e)) {
      best = i;
      e = v.epoch;
    }
  }
  return best;
}

/* DECISIONS 2026-12-06:  a tag's publish is live while the OLH head's
 * publishing fields name its token */
bool live_tag(const World& w, const std::string& token)
{
  if (!w.head.hdr) {
    return false;
  }
  for (const auto& e : w.head.hdr->chunk_sets) {
    if (e.publishing && e.publishing->token == token) {
      return true;
    }
  }
  return false;
}

/* §4.2 step 3a:  the tag, guarded on the version's ID tag (its read and
 * write one op here):  absent, nothing to hold;  another live publish's,
 * BUSY (G6);  a dead publish's, replaced */
int displace(World& w, const std::string& inst, const std::string& token)
{
  if (inst.empty()) {
    return 0;
  }
  auto* ih = version_ih(w, inst);
  if (!ih) {
    return 0;
  }
  if (ih->displaced_by && *ih->displaced_by != token &&
      (live_tag(w, *ih->displaced_by) ||
       FSIO_SKIP_CHECK(V_STALE_TAG_CLEARED))) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  if (ih->displaced_by && *ih->displaced_by == token) {
    return 0;
  }
  ih->displaced_by = token;
  ih->id_tag = fmt::format("i{}", w.next_tag++);
  if (inst == "null") {
    w.head.displaced_by = token;
    w.head.id_tag = ih->id_tag;
  }
  return 0;
}

/* step 6, a release, a retarget, the expirer:  cmpxattr(displaced_by, EQ,
 * token), rmxattr */
void undisplace(World& w, const std::string& inst, const std::string& token)
{
  if (inst.empty()) {
    return;
  }
  auto v = w.versions.find(inst);
  if (v != w.versions.end() && v->second.ih.displaced_by == token) {
    v->second.ih.displaced_by.reset();
  }
  if (inst == "null" && w.head.displaced_by == token) {
    w.head.displaced_by.reset();
  }
}

/* the bucket index OLH entry's current version, as step 3a reads it with
 * the attributes:  "" a delete marker;  none, no OLH */
std::optional<std::string> olh_expect(const World& w)
{
  if (!w.head.olh) {
    return std::nullopt;
  }
  return w.olh_cur;
}

/* §4.2 step 3a's computation, as the gateway's versioned_publish_attrs():
 * the parent version (its §2.5 sibling once removed), the displaced
 * version unless a marker is current, the OLH head's records;  the core's
 * no-target step, then its publish */
cls_rgw_fsio_attrs publish_attrs(const World& w, const fid_t& cs,
				 const std::string& displaced,
				 const std::optional<std::string>& expect,
				 oa::Time now)
{
  const auto view = fsio::attr_view(w.head);
  cls_rgw_fsio_session_attrs sa;
  if (auto i = view.sessions.find(cs); i != view.sessions.end()) {
    sa = i->second;
  }
  const auto& parent = sa.parent_lineage_tag;
  std::optional<cls_rgw_fsio_attrs> px;
  if (parent) {
    for (const auto& [i, v] : w.versions) {
      if (v.lineage == *parent && v.ih.exists && !v.ih.id_tag.empty()) {
	px = v.ih.attrs;
      }
    }
    if (!px) {
      if (auto s = w.sibs.find(*parent); s != w.sibs.end()) {
	px = s->second;
      }
    }
  }
  cls_rgw_fsio::attr_state s;
  const bool marker = expect && expect->empty();
  if (auto v = w.versions.find(displaced); !marker && v != w.versions.end() &&
      v->second.ih.exists && !v->second.ih.id_tag.empty()) {
    s.object = true;
    s.head = v->second.ih.attrs;
    if (!v->second.lineage.empty()) {
      s.lineage_tag = v->second.lineage;	// the null version's:  none
    }
  }
  s.replaced = w.head.replaced;
  if (parent && px) {
    s.replaced[*parent].parent_attrs = *px;
  }
  s.sessions[cs] = sa;
  cls_rgw_fsio::attrs_versioned_no_target(s, cs);
  const auto lineage_before = s.lineage_tag;
  if (std::getenv("FSIO_MODEL_TRACE_ATTRS")) {
    if (auto v = w.versions.find(displaced); v != w.versions.end()) {
      std::cerr << fmt::format("[publish_attrs]   {} raw lineage '{}' tail {} "
			       "id {} epoch {}\n", displaced, v->second.lineage,
			       v->second.tail, v->second.ih.id_tag,
			       v->second.epoch);
    }
  }
  const bool sticky = parent && s.replaced.count(*parent) &&
    s.replaced.at(*parent).replaced;
  const auto out = cls_rgw_fsio::attrs_publish(s, cs, "nfs",
					       fsio_attr::rt(now),
					       std::string{});
  if (std::getenv("FSIO_MODEL_TRACE_ATTRS")) {
    std::cerr << fmt::format("[publish_attrs] {} displaced {} expect {} "
			     "object {:d} lineage {} sticky {:d} parent {} "
			     "px {:d} replaced {:d} grants {}\n", sname(cs),
			     displaced, expect ? *expect : "(none)", s.object,
			     lineage_before.value_or("-"), sticky,
			     parent.value_or("-"), px.has_value(),
			     out.replaced,
			     fsio_attr::to_oracle(out.attrs).acl.grants.size());
  }
  return out.attrs;
}

/* a versioned publish linked (by its publisher or the expirer):  the
 * oracle's Publish at the link's epoch;  the version written must carry
 * its attributes (§3.5's "At the publish", versioned) */
std::optional<std::string> attr_publish_v(World& w, const fid_t& cs,
					  const std::string& inst,
					  uint64_t epoch, oa::Time now,
					  const char* by, bool current)
{
  if (!oracle_on(w)) {
    return std::nullopt;
  }
  const bool begun = w.osession.count(cs) > 0;
  const auto sid = osid(w, cs);
  if (!w.oattrs.sessions.count(sid)) {
    /* the same publish linked again:  the expirer's finalize, then its
     * presumed-dead publisher's link of the same instance at the same
     * epoch, which leaves the index and instance as they were (design
     * §4.2 step 4;  inflight/fsio-publish-link-fence.md, F7):  published
     * once.  Or of an instance removed since:  link_olh returns ENOENT
     * (F5, F6), and nothing is published again */
    const auto v = w.versions.find(inst);
    if (w.oversion.count(inst) ||
	(begun && (v == w.versions.end() || v->second.ih.id_tag.empty()))) {
      return std::nullopt;
    }
    return fmt::format("{} published as {}, no writer's join began its "
		       "attribute session", sname(cs), inst);
  }
  oa::Published want;
  oa::apply(w.oattrs, oa::Publish{sid, "nfs", now, epoch, current}, &want);
  /* the version it linked:  the oracle's last id drawn */
  w.oversion[inst] = "v" + std::to_string(w.oattrs.next_version - 1);
  auto v = w.versions.find(inst);
  if (v == w.versions.end() || v->second.ih.id_tag.empty()) {
    /* removed before its link (§4.2, Z34):  the oracle's goes too */
    if (auto o = w.oversion.find(inst); o != w.oversion.end()) {
      oa::apply(w.oattrs, oa::RemoveVersion{o->second});
      w.oversion.erase(o);
    }
    return std::nullopt;
  }
  const auto got = fsio_attr::to_oracle(v->second.ih.attrs);
  if (got != want.attrs) {
    const auto view = fsio::attr_view(w.head);
    const auto se = view.sessions.find(cs);
    std::string lineages;
    for (const auto& [i, x] : w.versions) {
      lineages += fmt::format(" {}={}{}", i, x.lineage,
			      x.ih.id_tag.empty() ? "(gone)" : "");
    }
    lineages += ", records";
    for (const auto& [k, ra] : w.head.replaced) {
      lineages += fmt::format(" {}{}", k, ra.replaced ? "(replaced)" : "");
    }
    return fmt::format("attributes of {}'s publish as {} ({}):  the core's "
		       "{}, the oracle's {} (replaced {:d});  its parent "
		       "lineage {}, versions{}", sname(cs), inst, by,
		       fsio_attr::show(got), fsio_attr::show(want.attrs),
		       want.replaced,
		       se != view.sessions.end() ?
		       se->second.parent_lineage_tag.value_or("none") : "?",
		       lineages);
  }
  return std::nullopt;
}

/* step 3a's reads:  the oracle's computation of the publish's
 * attributes, against the version it displaces (none with a delete marker
 * current, or once removed) */
void attr_publish_attrs_v(World& w, const fid_t& cs,
			  const std::string& displaced,
			  const std::optional<std::string>& expect, oa::Time now)
{
  if (!oracle_on(w)) {
    return;
  }
  const auto sid = osid(w, cs);
  if (!w.oattrs.sessions.count(sid)) {
    return;
  }
  oa::PublishAttrs pa{sid, "nfs", now};
  pa.named = true;
  const bool marker = expect && expect->empty();
  auto o = w.oversion.find(displaced);
  if (!marker && o != w.oversion.end() && version_ih(w, displaced)) {
    pa.displaced = o->second;
  }
  oa::apply(w.oattrs, pa);
}

/* an rgw_file change made on a version (its instance call), or with no
 * version current (its OLH call):  the oracle's change */
oa::RgwFileChange oracle_change(const cls_rgw_fsio_change& c, oa::Time now)
{
  oa::RgwFileChange o;
  o.privileged = true;
  if (c.uid) o.uid = *c.uid;
  if (c.gid) o.gid = *c.gid;
  if (c.mode) o.mode = *c.mode & 07777;
  o.now = now;
  o.head_time = now - 1;
  return o;
}

/* `apart`:  the instance call alone, its OLH call to follow */
void attr_change_v(World& w, const cls_rgw_fsio_change& c, oa::Time now,
		   bool apart = false)
{
  if (!oracle_on(w)) {
    return;
  }
  auto o = oracle_change(c, now);
  o.apart = apart;
  oa::apply(w.oattrs, o);
}

/* the change's OLH call, landed after its instance call on `inst` */
void attr_sessions_v(World& w, const cls_rgw_fsio_change& c, oa::Time now,
		     const std::string& inst)
{
  if (!oracle_on(w)) {
    return;
  }
  if (auto o = w.oversion.find(inst); o != w.oversion.end()) {
    oa::apply(w.oattrs, oa::SessionsChange{oracle_change(c, now), o->second});
  }
}

/* the attributes a change sets, by the names its record keys them under */
std::vector<std::string> change_names(const cls_rgw_fsio_change& c)
{
  std::vector<std::string> n;
  if (c.uid) n.push_back("uid");
  if (c.gid) n.push_back("gid");
  if (c.mode) n.push_back("mode");
  if (c.uid || c.gid) n.push_back("setid_clear");	// never a creation here
  if (c.mtime) n.push_back("mtime");
  if (c.atime) n.push_back("atime");
  for (const auto& [k, v] : c.user_meta) n.push_back("meta:" + k);
  return n;
}

/* one rgw_file change per gateway, privileged:  a chmod setting S_ISUID,
 * its bits the gateway's own so two chmods' order shows, or a chown, its
 * clear.  On a real version current:  the instance call,
 * then the OLH call;  with a delete marker current:  the OLH call alone,
 * `no_target` (step 5a) */
void vattr_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  if (!cfg.vattrs) {
    return;
  }
  const auto& g = w0.gws[gi];
  if (g.polh) {
    acts.push_back({fmt::format("gw{} setattrs-olh {}", glabel(g),
				g.polh->instance.empty() ? "(no target)" :
				g.polh->instance),
	[gi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  const auto op = *g.polh;
	  g.polh.reset();
	  if (!w.head.exists || !w.head.olh) {
	    vdone_returned(w, op);
	    return std::nullopt;	// no OLH:  nothing to write to
	  }
	  name_olh(w);
	  fsio::setattrs_olh_in in;
	  in.change = op.change;
	  in.creation = op.creation;
	  in.instance = op.instance;
	  in.instance_mtime = op.instance_mtime;
	  in.current_lineage_tag = op.current_lineage_tag;
	  fsio::setattrs_olh_out out;
	  /* the sessions a no-target change must reach:  each live write
	   * session's parent (step 5a, rule 1) */
	  std::set<std::string> parents;
	  if (op.instance.empty()) {
	    for (const auto& [cs, sa] : fsio::attr_view(w.head).sessions) {
	      if (sa.parent_lineage_tag) {
		parents.insert(*sa.parent_lineage_tag);
	      }
	    }
	  }
	  const auto now = tick(w);
	  /* a no-target change's key is the OLH op's own time, as the
	   * gateway sends it (increment 4) */
	  if (op.instance.empty()) {
	    in.instance_mtime = fsio_attr::rt(now);
	  }
	  const int r = m_setattrs_olh(w.head, in, out, fsio_attr::rt(now));
	  /* step 5a rule 2:  a publish between its step 3a and 6:  BUSY to the
	   * client, which resends the change (once here) */
	  if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	    vbusy_returned(w, op);
	    if (!g.setattr_resent) {
	      g.setattr_resent = 1;
	      g.did_setattr = 0;
	    }
	    return std::nullopt;
	  }
	  vdone_returned(w, op);
	  /* §3.9 step 5:  the OLH moved (ECANCELED), names the null version
	   * (EINVAL), or no session took the change:  the gateway resolves
	   * again and, the version current not the one it wrote, writes the
	   * change there too -- a change of its own (DECISIONS 2026-12-06);
	   * no one holding a no-target change (ENOENT):  ESTALE */
	  if (r == -ECANCELED || r == -EINVAL ||
	      (r == 0 && !op.instance.empty() && !out.found)) {
	    const auto cur = w.olh_cur;
	    if (cfg.vattrs && !op.instance.empty() && cur != op.instance &&
		!g.rewrites) {
	      if (auto* ih = version_ih(w, cur); ih && !is_null_inst(cur)) {
		g.rewrites = 1;
		const auto t = tick(w);
		fsio::setattrs_in i2;
		i2.expected_id_tag = ih->id_tag;
		i2.id_tag = fmt::format("i{}", w.next_tag++);
		i2.change = op.change;
		i2.now = fsio_attr::rt(t);
		i2.head_mtime = fsio_attr::rt(t - 1);
		if (ih->displaced_by && !live_tag(w, *ih->displaced_by)) {
		  i2.stale_tag = ih->displaced_by;
		}
		vdone_before(w.versions.at(cur), op.change);
		const int r2 = m_setattrs_instance(cur, *ih, i2);
		if (r2 == -CLS_RGW_ERR_FSIO_BUSY) {
		  return std::nullopt;	// a displacing publish:  BUSY to the client
		}
		if (r2 < 0) {
		  return fmt::format("gw{}'s re-write on {}:  {}", glabel(g), cur,
				     r2);
		}
		attr_change_v(w, op.change, t, true);
		auto& v = w.versions.at(cur);
		auto o2 = op;
		o2.instance = cur;
		o2.instance_mtime = fsio_attr::rt(t);
		o2.current_lineage_tag = v.lineage;
		for (const auto& n : change_names(op.change)) {
		  v.vlast[n] = o2.instance_mtime;
		}
		g.polh = o2;
	      }
	    }
	    return std::nullopt;
	  }
	  if (r == -ENOENT) {
	    return std::nullopt;
	  }
	  if (r < 0) {
	    return fmt::format("gw{}'s OLH call:  {}", glabel(g), r);
	  }
	  if (op.instance.empty()) {
	    /* step 5a rule 2:  a change into a publishing session's record
	     * after its step 3a read is in neither its publish nor, once
	     * fsio_publish removes the record, anywhere */
	    for (const auto& p : w.gws) {
	      if (cfg.vattrs && (p.step == V_PUB_WRITE || p.step == V_PUB_LINK ||
				 p.step == V_PUB_UNDISPLACE ||
				 p.step == V_PUB_PUBLISH)) {
		return fmt::format("gw{}'s no-target change taken while gw{}'s "
				   "publish is past its step 3a read",
				   glabel(g), glabel(p));
	      }
	    }
	    attr_change_v(w, op.change, now);	// no version:  no target
	    for (const auto& key : parents) {
	      for (const auto& n : change_names(op.change)) {
		w.nt_held[{key, n}] = in.instance_mtime;
	      }
	    }
	    return std::nullopt;
	  }
	  if (!out.found) {
	    return std::nullopt;
	  }
	  attr_sessions_v(w, op.change, op.instance_mtime.time_since_epoch()
			  .count(), op.instance);
	  if (auto v = w.versions.find(op.instance);
		     v != w.versions.end()) {
	    for (const auto& n : change_names(op.change)) {
	      auto& l = v->second.vlanded[n];
	      l = std::max(l, op.instance_mtime);
	    }
	  }
	  return std::nullopt;
	}});
    return;
  }
  if (g.did_setattr || !w0.head.olh) {
    return;
  }
  const auto& cur = w0.olh_cur;
  const bool marker = cur.empty();
  const auto vi = w0.versions.find(cur);
  const bool real = !marker && !is_null_inst(cur) && vi != w0.versions.end() &&
    vi->second.ih.exists && !vi->second.ih.id_tag.empty();
  if (!real && !marker) {
    return;
  }
  const uint32_t mode = gi % 2 ? 04711 : 04755;
  for (int k = 0; k < 2; ++k) {
    acts.push_back({fmt::format("gw{} {} ({})", glabel(g),
				k ? std::string("chown 0") :
				fmt::format("chmod {:o}", mode),
				marker ? "no target" : cur),
	[gi, k, mode](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  g.did_setattr = 1;
	  cls_rgw_fsio_change c;
	  if (k) {
	    c.uid = 0;
	  } else {
	    c.mode = mode;
	  }
	  const auto now = tick(w);
	  cls_rgw_fsio_setattrs_op op;
	  op.target = cls_rgw_fsio_setattrs_target::OLH_HEAD;
	  op.change = c;
	  op.instance_mtime = fsio_attr::rt(now);
	  if (!w.olh_cur.empty()) {
	    const auto inst = w.olh_cur;
	    auto& v = w.versions.at(inst);
	    fsio::setattrs_in in;
	    in.expected_id_tag = v.ih.id_tag;
	    in.id_tag = fmt::format("i{}", w.next_tag++);
	    in.change = c;
	    in.now = fsio_attr::rt(now);
	    in.head_mtime = fsio_attr::rt(now - 1);
	    /* a dead publish's tag, read with the version and found so on the
	     * OLH head after (DECISIONS 2026-12-06) */
	    if (v.ih.displaced_by && !live_tag(w, *v.ih.displaced_by)) {
	      in.stale_tag = v.ih.displaced_by;
	    }
	    if (std::getenv("FSIO_MODEL_TRACE_ATTRS")) {
	      std::string pubs;
	      if (w.head.hdr) {
		for (const auto& e : w.head.hdr->chunk_sets) {
		  if (e.publishing) {
		    pubs += fmt::format(" {}:{}/{}", sname(e.id),
					e.publishing->instance,
					e.publishing->token);
		  }
		}
	      }
	      std::cerr << fmt::format("[change_instance] gw{} on {}:  tag {} "
				       "stale {} publishing{}\n", glabel(g),
				       inst, v.ih.displaced_by.value_or("-"),
				       in.stale_tag.value_or("-"), pubs);
	    }
	    vdone_before(v, c);
	    const int r = m_setattrs_instance(inst, v.ih, in);
	    if (r == -CLS_RGW_ERR_FSIO_BUSY && v.ih.displaced_by &&
		!live_tag(w, *v.ih.displaced_by)) {
	      return fmt::format("gw{}'s change to {} held off by {}, a publish "
				 "that is over", glabel(g), inst,
				 *v.ih.displaced_by);
	    }
	    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	      /* a displacing publish:  BUSY to the client, which resends */
	      if (!g.setattr_resent) {
		g.setattr_resent = 1;
		g.did_setattr = 0;
	      }
	      return std::nullopt;
	    }
	    if (r < 0) {
	      return fmt::format("gw{}'s instance call on {}:  {}", glabel(g),
				 inst, r);
	    }
	    /* §4.2:  from step 3a to the link, the version a publish
	     * displaces takes no change:  one landing after the publish read
	     * it is in neither version */
	    for (const auto& p : w.gws) {
	      /* a publish still able to link:  its claim live, or written */
	      const bool live = publish_live(w, p);
	      if (cfg.vattrs && live && p.pub_displaced == inst &&
		  (p.step == V_PUB_WRITE || p.step == V_PUB_LINK)) {
		return fmt::format("gw{}'s change landed on {}, which gw{}'s "
				   "publish displaces, after its step 3a read",
				   glabel(g), inst, glabel(p));
	      }
	    }
	    attr_change_v(w, c, now, true);
	    for (const auto& n : change_names(c)) {
	      v.vlast[n] = op.instance_mtime;
	    }
	    op.instance = inst;
	    op.current_lineage_tag = v.lineage;
	  }
	  g.polh = op;
	  return std::nullopt;
	}});
  }
}

/* stage 3's checks */
std::optional<std::string> vattr_check(const World& w)
{
  /* V_KEYS_IN_CHANGES:  every key names an attribute in `changes` */
  for (const auto& [key, ra] : w.head.replaced) {
    const auto& c = ra.changes;
    for (const auto& [n, k] : ra.keys) {
      const bool in = n == "uid" ? c.uid.has_value() :
	n == "gid" ? c.gid.has_value() :
	n == "mode" ? c.mode.has_value() :
	n == "setid_clear" ? c.clear_setid :
	n == "mtime" ? c.mtime.has_value() :
	n == "atime" ? c.atime.has_value() :
	n.starts_with("meta:") && c.user_meta.count(n.substr(5));
      if (!in) {
	return fmt::format("V_KEYS_IN_CHANGES:  {} keyed in {}'s record, not "
			   "in its changes", n, key);
      }
    }
  }
  /* V_NO_TARGET_HELD:  a no-target change stays in its record while a
   * session with that parent lives */
  const auto view = fsio::attr_view(w.head);
  for (const auto& [kn, at] : w.nt_held) {
    const auto& [key, n] = kn;
    const bool live = std::any_of(view.sessions.begin(), view.sessions.end(),
				  [&](const auto& p) {
				    return p.second.parent_lineage_tag == key;
				  });
    if (!live) {
      continue;
    }
    auto ra = w.head.replaced.find(key);
    if (ra == w.head.replaced.end() || !ra->second.keys.count(n) ||
	ra->second.keys.at(n).instance_mtime < at) {
      return fmt::format("V_NO_TARGET_HELD:  {}'s no-target {} gone while "
			 "its session lives", key, n);
    }
  }
  /* V_CHANGES_CONVERGE:  with no OLH call in flight, each record holds,
   * for an attribute whose last change on the current version reached
   * it, that change's value:  the instance's */
  for (const auto& g : w.gws) {
    if (g.polh) {
      return std::nullopt;
    }
  }
  const auto vi = w.versions.find(w.olh_cur);
  if (w.olh_cur.empty() || is_null_inst(w.olh_cur) || vi == w.versions.end()) {
    return std::nullopt;
  }
  const auto& x = vi->first;
  const auto& v = vi->second;
  const auto& id = v.ih.attrs.identity;
  for (const auto& [key, ra] : w.head.replaced) {
    if (ra.keys.empty()) {
      continue;
    }
    const auto eff = fsio::effective_changes(ra);
    /* the last change on x to n reached this record:  its key is x's, at
     * the instance mtime of x's last change to n */
    auto last_here = [&](const std::string& n) {
      auto l = v.vlast.find(n);
      auto d = v.vlanded.find(n);
      auto k = ra.keys.find(n);
      return l != v.vlast.end() && d != v.vlanded.end() &&
	l->second == d->second && k != ra.keys.end() &&
	!k->second.no_target && k->second.instance == x &&
	k->second.instance_mtime == l->second;
    };
    auto landed_latest = [&](const std::string& n) {
      auto l = v.vlast.find(n);
      auto d = v.vlanded.find(n);
      return l != v.vlast.end() && d != v.vlanded.end() &&
	l->second == d->second;
    };
    if (landed_latest("uid") && ra.keys.count("uid") &&
	ra.keys.at("uid").instance == x) {
      if (!last_here("uid")) {
	return fmt::format("V_CHANGES_CONVERGE:  {}'s record keeps an older "
			   "uid change on {} than its last, which reached it",
			   key, x);
      }
      if (eff.uid != std::optional<uint32_t>(id.uid)) {
	return fmt::format("V_CHANGES_CONVERGE:  {}'s record has uid {} from "
			   "{}, the instance {}", key,
			   eff.uid ? std::to_string(*eff.uid) : "none", x,
			   id.uid);
      }
    }
    const bool mode_x = landed_latest("mode") && ra.keys.count("mode") &&
      ra.keys.at("mode").instance == x;
    const bool clear_ok = !v.vlast.count("setid_clear") ||
      (landed_latest("setid_clear") && ra.keys.count("setid_clear") &&
       ra.keys.at("setid_clear").instance == x);
    if (mode_x && clear_ok) {
      if (!last_here("mode")) {
	return fmt::format("V_CHANGES_CONVERGE:  {}'s record keeps an older "
			   "mode change on {} than its last, which reached it",
			   key, x);
      }
      if (!eff.mode || (*eff.mode & 07777) != (id.mode & 07777)) {
	return fmt::format("V_CHANGES_CONVERGE:  {}'s record has mode {:o}, "
			   "the instance {} {:o}", key,
			   eff.mode ? *eff.mode & 07777 : 0, x, id.mode & 07777);
      }
    }
  }
  return std::nullopt;
}

void gw_actions_v(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g = w0.gws[gi];
  if (!g.alive) {
    return;
  }
  if (stopped_zombie(w0, g)) {
    return;                  // its window over:  stopped (16a)
  }
  if (owed_drain_actions(g, gi, acts)) {
    return;
  }
  vattr_actions(w0, gi, acts);
  if (g.step == PUBLISH_HINT || g.step == PUBLISH_READ ||
      g.step == PUBLISH_WRITE || g.step == PUBLISH_GC) {
    gw_actions(w0, gi, acts);  // a suspended bucket's publish (§2.5a)
    return;
  }
  auto inc = g.inc;
  if (g.step != NONE) {
    switch (g.step) {
    case V_COUNT:
      acts.push_back({fmt::format("gw{} ocnt-add {}", glabel(g), g.pending),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    /* §4.3:  the open hint on the instance head comes first,
	     * before every ocnt_add, kept if it fails:  whether a publisher
	     * counted this handle and hinted it is not knowable here */
	    const bool every = !FSIO_SKIP_CHECK(HINT_BEFORE_EVERY_OCNT_ADD);
	    const bool had = !every && g.counted.count(g.pending);
	    if (!had) {
	      if (FSIO_SKIP_CHECK(OPEN_HINT_BEFORE_OCNT)) {
		g.owe_ih_hint = g.pending;   // in a step of its own, after
	      } else {
		w.hints.insert(presence_ih(g.pending, hd(g)));
	      }
	    }
	    /* §3, §4.3:  a version that is gone (absent, or its count
	     * removed) adds nothing;  the hint stays only if the count
	     * holds the handle (held) */
	    auto v = w.versions.find(g.pending);
	    fsio::ocnt_add_out ao;
	    int r = 0;
	    if (v == w.versions.end()) {
	      ao.gone = true;
	    } else {
	      r = m_ocnt_add(v->first, v->second.ih, hd(g), ao);
	    }
	    if (r < 0 || ao.gone) {
	      if (!had) {
		const bool keep = every &&
		  (FSIO_SKIP_CHECK(GONE_KEEPS_HINT_ONLY_IF_HELD) || ao.held);
		if (!keep) {
		  w.hints.erase(presence_ih(g.pending, hd(g)));
		}
		g.owe_ih_hint.clear();
	      }
	      g.step = NONE;                 // the open fails;  a rejoin stays
	      g.rejoining = 0;
	      return std::nullopt;
	    }
	    g.counted.insert(g.pending);
	    /* §4.7 rule 6:  counted on the new version first, then the
	     * rejoin;  the old count comes off once no open names it */
	    g.step = g.rejoining ? V_REJOIN : V_JOIN;
	    return std::nullopt;
	  }});
      break;
    case V_JOIN:
      acts.push_back({fmt::format("gw{} open-{} {}", glabel(g),
				  g.pending_writer ? "write" : "read",
				  g.pending),
	  [gi, inc](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.step = NONE;
	    if (w.olh_cur != g.pending) {
	      return std::nullopt;           // the OLH guard:  ECANCELED
	    }
	    fsio::join_in in{hd(g), 0, g.pending_writer, w.nonce_for_join(), 10,
			     w.dead_for(g), g.pending};
	    /* stage 3:  the joined version's lineage, read with it */
	    if (auto v = w.versions.find(g.pending);
		v != w.versions.end() && !is_null_inst(g.pending)) {
	      in.lineage_tag = v->second.lineage;
	    }
	    if (g.pending_create) {
	      in.create = g.pending_create == 2 ? fsio::create_mode::EXCLUSIVE
						 : fsio::create_mode::UNCHECKED;
	      /* §3.1 step 0, 8i:  an OLH with no current version names a
	       * delete marker */
	      in.absent = g.pending.empty() && w.head.olh;
	    }
	    const bool excl = g.pending_create == 2;
	    /* a creation, or a session with data written (G9):  the
	     * name's last version deleted takes its OLH, the head that of a
	     * name with no versions */
	    bool live = false;
	    if (w.head.hdr && w.head.hdr->cur_shadow && !w.head.olh) {
	      const auto* e = w.head.hdr->find(*w.head.hdr->cur_shadow);
	      live = e && e->shadow && e->shadow->data_written;
	    }
	    const bool under_way = w.head.hdr && (w.head.hdr->created || live);
	    fsio::join_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    if (int r = counted_join(w.head, g, in, out, fx); r < 0) {
	      w.head = save;
	      if (r == -EEXIST && g.pending.empty() && !under_way) {
		return fmt::format("gw{}'s exclusive create of a name with no "
				   "current version returned EEXIST", inc);
	      }
	      return std::nullopt;
	    }
	    if (excl && !g.pending.empty()) {
	      return fmt::format("gw{}'s exclusive create succeeded over "
				 "version {}", inc, g.pending);
	    }
	    if (excl && live) {
	      return fmt::format("gw{}'s exclusive create succeeded over a "
				 "session with data written (G9)", inc);
	    }
	    w.took_nonce();
	    if (g.pending.empty() && !g.pending_writer) {
	      /* 2026-11-25:  a read of a name being created binds its ready
	       * shadow, its only content */
	      const auto* sh = save.hdr && save.hdr->created &&
		save.hdr->cur_shadow ? save.hdr->find(*save.hdr->cur_shadow)
				     : nullptr;
	      if (!sh || sh->state != state::READY || out.bound != sh->id) {
		return fmt::format("gw{} opened a name with no current version "
				   "to read, not bound to its creation's ready "
				   "shadow", inc);
	      }
	      g.opens.push_back(LOpen{false, out.bound, sname(out.bound), ""});
	      return std::nullopt;
	    }
	    if (g.pending.empty()) {
	      /* 8i:  a create of a name with no current version:  the null
	       * path, nothing cloned, the shadow head the gateway's */
	      auto sn = sname(out.bound);
	      if (oracle_on(w)) {
		oa::apply(w.oattrs, oa::Join{osid(w, out.bound),
					     static_cast<oa::HandleId>(g.inc), true});
		oa::apply(w.oattrs, oa::Build{osid(w, out.bound)});
	      }
	      g.opens.push_back(LOpen{true, out.bound, sn, ""});
	      if (out.construct) {
		if (!w.head.hdr || !w.head.hdr->created) {
		  return fmt::format("gw{}'s create of {} constructed a "
				     "shadow on a head not being created",
				     inc, sn);
		}
		w.pms[sn] = "";
		w.creates.insert(sn);
		w.storage.insert(sn);
		w.base[sn] = "";
		g.step = CONSTRUCT;
		g.step_cs = out.bound;
	      }
	      return std::nullopt;
	    }
	    const auto cur = w.versions.at(w.olh_cur).tail;
	    if (!g.pending_writer) {
	      const auto* e = w.head.hdr->find(out.bound);
	      /* §3.1 step 4, first case:  bound to a publishing shadow, the
	       * reader reads the version through its instance head */
	      auto t = e->state == state::PUBLISHING ? cur : entry_tail(w, *e);
	      g.opens.push_back(LOpen{false, out.bound, t, g.pending});
	      if (g.read_tok.empty()) {
		g.read_tok = g.pending;
	      }
	      if (w.data(t) != w.data(cur)) {
		return fmt::format("gw{}'s new read open binds to {}, but the "
				   "OLH names {}", inc, t, cur);
	      }
	      return std::nullopt;
	    }
	    auto sn = sname(out.bound);
	    if (oracle_on(w)) {
	      oa::apply(w.oattrs, oa::Join{osid(w, out.bound), static_cast<oa::HandleId>(g.inc),
					   true});
	    }
	    /* §4.1:  bound to the version it joined until its first write */
	    const bool shadow = on_shadow(w, out.bound);
	    g.opens.push_back(LOpen{true, out.bound, shadow ? sn : cur,
				    g.pending});
	    apply_clones(w, fx, w.head_tok());   // the null version's (§2.5a)
	    if (out.construct) {
	      /* §4.1:  the gateway clones the instance head, its manifest the
	       * pseudo-manifest */
	      w.storage.insert(sn);
	      w.base[sn] = cur;
	      w.pms[sn] = cur;
	      g.step = CONSTRUCT;
	      g.step_cs = out.bound;
	    } else if (shadow && w.data(w.base[sn]) != w.data(cur)) {
	      return fmt::format("gw{}'s new write open joins {}, built on {}, "
				 "but the OLH names {}", inc, sn, w.base[sn],
				 cur);
	    }
	    return std::nullopt;
	  }});
      break;
    case CONSTRUCT:
      acts.push_back({fmt::format("gw{} ready {}", glabel(g), sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    std::optional<fid_t> drained;
	    const int r = m_ready(w.head, hd(g), g.step_cs, {{0, 0}}, &drained);
	    g.step = NONE;
	    if (r == -CLS_RGW_ERR_FSIO_FENCED) {
	      /* stale (ESTALE):  the open fails, unacknowledged;  its state
	       * the pass's, its hint kept */
	      g.release_failed = 1;
	      std::erase_if(g.opens, [&g](const LOpen& o) {
		return o.writer && o.cs == g.step_cs;
	      });
	      return std::nullopt;
	    }
	    if (drained) {
	      send_drains(w, {*drained});	// §4.1, F5:  a parent no longer held
	    }
	    /* Z24, 8i:  the create-open returns once its shadow is ready */
	    if (w.creates.count(sname(g.step_cs))) {
	      ++w.acked[sname(g.step_cs)];
	    }
	    return std::nullopt;
	  }});
      construct_abandon_actions(g, gi, inc, acts);
      break;
    case CONSTRUCT_LEAVE:
      construct_abandon_actions(g, gi, inc, acts);
      break;
    case V_REJOIN:
      acts.push_back({fmt::format("gw{} rejoin {}", glabel(g), g.pending),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.step = NONE;
	    g.rejoining = 0;
	    if (w.olh_cur != g.pending) {
	      g.did_rejoin = 0;		// the OLH guard:  read again
	      return std::nullopt;
	    }
	    size_t oi = g.opens.size();
	    for (size_t i = 0; i < g.opens.size(); ++i) {
	      const auto& o = g.opens[i];
	      if (o.writer && !o.first && !writes_shadow(w, o)) {
		oi = i;
		break;
	      }
	    }
	    if (oi == g.opens.size()) {
	      return std::nullopt;		// written meanwhile:  it stays
	    }
	    auto& o = g.opens[oi];
	    uint32_t readers = 0;
	    for (const auto& r : g.opens) {
	      readers += !r.writer && r.cs == o.cs;
	    }
	    fsio::rejoin_in in{hd(g), 0, o.cs, o.cs, readers, w.dead_for(g),
			       g.pending};
	    if (auto v = w.versions.find(g.pending);
		v != w.versions.end() && !is_null_inst(g.pending)) {
	      in.lineage_tag = v->second.lineage;
	    }
	    fsio::rejoin_out out;
	    cls_rgw_fsio_effects fx;
	    const auto save = w.head;
	    if (int r = counted_rejoin(w.head, g, in, out, fx); r < 0) {
	      w.head = save;
	      if (r == -CLS_RGW_ERR_FSIO_BUSY) {
		g.did_rejoin = 0;		// the gateway waits and tries again
	      } else if (r == -CLS_RGW_ERR_FSIO_PUBLISH_FIRST) {
		publish_first(w, g, oi);
	      }
	      return std::nullopt;
	    }
	    apply_remove_head(w, fx);
	    g.did_vread = 0;		// the identity read was the version it left
	    const auto& h = *w.head.hdr;
	    const auto* e = h.find(out.bound);
	    const bool view = h.cur_shadow ? out.bound == *h.cur_shadow :
	      (e && e->state == state::PUBLISHED &&
	       (is_null_inst(g.pending) ? e->manifest_at == at::HEAD :
		e->instance && *e->instance == g.pending));
	    if (!view) {
	      return fmt::format("gw{} rejoined {}, not the view a new open of "
				 "{} joins", glabel(g), sname(out.bound),
				 g.pending);
	    }
	    if (!is_null_inst(g.pending) && !g.counted.count(g.pending)) {
	      return fmt::format("gw{} rejoined {} with no count on it", glabel(g),
				 g.pending);
	    }
	    const bool shadow = on_shadow(w, out.bound);
	    const auto storage = shadow ? sname(out.bound)
					: w.versions.at(w.olh_cur).tail;
	    for (auto& rd : g.opens) {
	      if (!rd.writer && rd.cs == o.cs) {
		rd.cs = out.bound;
		rd.storage = storage;
		rd.instance = g.pending;
	      }
	    }
	    o.cs = out.bound;
	    o.storage = storage;
	    o.instance = g.pending;
	    /* §4.7 rule 6:  a new join's session, on the version current */
	    if (oracle_on(w)) {
	      oa::apply(w.oattrs, oa::Join{osid(w, out.bound),
					   static_cast<oa::HandleId>(g.inc), true});
	    }
	    if (out.drained) {
	      g.step = DRAIN_SEND;
	      g.step_cs = *out.drained;
	    }
	    return std::nullopt;
	  }});
      break;
    case V_OCNT_SEND:
      acts.push_back({fmt::format("gw{} ocnt-send {}", glabel(g), g.step_inst),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    ocnt_send(w, g.step_inst);
	    w.hints.erase(presence_ih(g.step_inst, hd(g)));
	    g.step = NONE;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_READ:
      /* §4.2 step 3:  the incarnations bound to the shadow, read now that
       * joining as reader waits */
      acts.push_back({fmt::format("gw{} publish-read {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.pub_incs.clear();
	    for (const auto& [i, o] : w.head.opens) {
	      for (const auto& [hdl, ho] : o.handles) {   // per handle (Z4)
		auto c = ho.chunk_sets.find(g.step_cs);
		/* §4.1, C8 (b):  a closed writer's kept count is no reader:
		 * the publish removes it */
		const uint32_t own = c == ho.chunk_sets.end() ? 0 :
		  c->second.readers -
		  (ho.kept_reader == g.step_cs ? 1 : 0);
		if (c != ho.chunk_sets.end() &&
		    (own ||
		     (FSIO_SKIP_CHECK(W7_PUBLISH_COUNTS_READERS_ONLY) &&
		      c->second.writers))) {
		  g.pub_incs.insert({i, hdl});  // readers only (§4.2 step 3, W7)
		}
	      }
	    }
	    /* §4.2 step 3:  a open hint on the new instance head for
	     * each, keyed by its incarnation (H3) */
	    if (!FSIO_SKIP_CHECK(H3_PUBLISHER_HINTS_READERS)) {
	      for (auto i : g.pub_incs) {
		w.hints.insert(presence_ih(g.pub_instance, i));
	      }
	    }
	    g.step = cfg.vattrs ? V_PUB_DISPLACE : V_PUB_WRITE;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_WRITE:
      /* §4.2 step 4:  the instance head, its open count those incarnations */
      acts.push_back({fmt::format("gw{} instance-write {}", glabel(g),
				  g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    auto sn = sname(g.step_cs);
	    /* the write's guard:  cmpxattr(fsio.claim, EQ, token);  an aborted
	     * or absent placeholder fails it, and the publisher stops:  the
	     * expirer owns the shadow (§4.2) */
	    auto vi = w.versions.find(g.pub_instance);
	    if (vi == w.versions.end() || vi->second.claim != g.pub_token) {
	      undisplace(w, g.pub_displaced, g.pub_token);
	      g.release_failed = 1;          // the publish failed (H1)
	      if (vi != w.versions.end() && vi->second.claim == "aborted" &&
		  !FSIO_SKIP_CHECK(V4_PUBLISHER_KEEPS_HINT)) {
		g.step = V_PUB_CLEANUP;      // keeps its hint (§4.2, V4)
		return std::nullopt;
	      }
	      w.hints.erase(publish_ih(g.pub_instance, hd(g)));
	      g.step = NONE;
	      return std::nullopt;
	    }
	    if (auto v = check_manifest(w, g.step_cs, "publish")) {
	      return v;
	    }
	    if (g.pub_began_suspended) {
	      return fmt::format("a publish begun in a suspended bucket made "
				 "version {}", g.pub_instance);
	    }
	    Version v;
	    v.ih.exists = true;
	    v.ih.id_tag = fmt::format("i{}", w.next_tag++);
	    v.ih.manifest = tok_bl(sn);
	    v.lineage = fmt::format("l{}", w.next_tag++);
	    if (!g.pub_incs.empty()) {
	      v.ih.ocnt.emplace();
	      v.ih.ocnt->holders = g.pub_incs;
	    }
	    v.tail = sn;
	    v.epoch = g.pub_epoch;
	    if (g.pub_attrs) {
	      v.ih.attrs = *g.pub_attrs;     // step 3a's (stage 3)
	    }
	    v.unlinked = true;
	    w.versions[g.pub_instance] = v;
	    /* the claim's removal goes after the head's replacement in the
	     * op, or the replacement writes it back (§3, the ordering rule) */
	    if (FSIO_SKIP_CHECK(Z6_INSTANCE_WRITE_DROPS_CLAIM)) {
	      w.versions[g.pub_instance].claim = g.pub_token;
	    }
	    if (++w.published[sn] > 1) {
	      return fmt::format("{} linked as a version twice", sn);
	    }
	    g.step = V_PUB_LINK;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_LINK:
      /* set_olh() at the epoch recorded at the transition (§4.2) */
      acts.push_back({fmt::format("gw{} link {}", glabel(g), g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    if (!begin_olh(w)) {
	      undisplace(w, g.pub_displaced, g.pub_token);
	      g.step = NONE;                   // the link fails:  ECANCELED
	      return std::nullopt;
	    }
	    /* stage 3 (§4.2):  the link expects the OLH entry's current version
	     * as step 3a read it -- none, with no OLH, included;  another
	     * linked since:  the retarget, while the publish's epoch would
	     * still make it current, else linked non-current with what it was
	     * published with, expecting the later version.  No count:  every
	     * link carries its expectation (DECISIONS 2026-12-08) */
	    if (cfg.vattrs && olh_expect(w) != g.pub_expect &&
		!FSIO_SKIP_CHECK(V_LINK_EXPECTS_CURRENT)) {
	      if (g.pub_epoch > w.olh_epoch) {
		g.step = V_PUB_RETARGET;
		return std::nullopt;
	      }
	      undisplace(w, g.pub_displaced, g.pub_token);
	      if (m_retarget(w.head, hd(g), g.step_cs, "") < 0) {
	        /* no longer its publisher (taken over, its incarnation
	         * presumed dead):  the expirer owns the publish and the tag */
	        g.release_failed = 1;
	        g.step = NONE;
	        return std::nullopt;
	      }
	      g.pub_displaced.clear();
	      g.pub_expect = olh_expect(w);
	    }
	    /* the fence's invariant:  a link that makes its version current
	     * displaces the version its attributes were derived from */
	    const auto before = olh_expect(w);
	    auto vi = w.versions.find(g.pub_instance);
	    /* Z34, F6:  an instance removed before its link has no index entry:
	     * link_olh returns ENOENT, and nothing becomes current */
	    const bool present = vi != w.versions.end() &&
	      !vi->second.ih.id_tag.empty();
	    if (vi != w.versions.end()) {
	      vi->second.unlinked = false;
	    }
	    const bool current = present && g.pub_epoch > w.olh_epoch;
	    if (current && cfg.vattrs && before != g.pub_expect) {
	      return fmt::format("{} linked current over {}, its attributes "
				 "derived with {} current", g.pub_instance,
				 before ? (before->empty() ? "a marker" : *before) :
				 "no OLH", g.pub_expect ? (g.pub_expect->empty() ?
				 "a marker" : *g.pub_expect) : "no OLH");
	    }
	    if (current) {
	      w.olh_cur = g.pub_instance;
	      w.olh_epoch = g.pub_epoch;
	    }
	    g.step = cfg.vattrs ? V_PUB_UNDISPLACE : V_PUB_PUBLISH;
	    if (cfg.vattrs) {
	      return attr_publish_v(w, g.step_cs, g.pub_instance, g.pub_epoch,
				    g.pub_now, "its publisher", current);
	    }
	    return std::nullopt;
	  }});
      break;
    case V_PUB_PUBLISH:
      acts.push_back({fmt::format("gw{} publish {}", glabel(g), sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    fsio::replace_in in;
	    in.mode = fsio::replace_mode::PUBLISH;
	    in.versioned = true;
	    in.caller = hd(g);
	    in.shadow = g.step_cs;
	    fsio::replace_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    if (m_replace_head(w.head, in, out, fx) < 0) {
	      w.head = save;
	      undisplace(w, g.pub_displaced, g.pub_token);
	      w.hints.erase(publish_ih(g.pub_instance, hd(g)));
	      g.release_failed = 1;           // keeps its hint (H1)
	      g.step = NONE;
	      return std::nullopt;
	    }
	    apply_remove_head(w, fx);
	    if (out.drained) {
	      if (g.step_drained && *g.step_drained != *out.drained) {
		send_drains(w, {*g.step_drained});	// its leave's, first
	      }
	      g.step_drained = out.drained;	// else its leave's, kept
	    }
	    g.step = V_PUB_UNHINT;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_DISPLACE:
      /* stage 3, §4.2 step 3a:  the tag on the version it displaces, and
       * the OLH entry's current version read with it;  another publish's
       * tag there, BUSY:  it cannot proceed (G6) */
      acts.push_back({fmt::format("gw{} displace {}", glabel(g),
				  g.pub_displaced.empty() ? "(none)" :
				  g.pub_displaced),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    if (displace(w, g.pub_displaced, g.pub_token) < 0) {
	      /* another publish's tag (G6):  it cannot proceed, and releases
	       * as a publisher that cannot does, its claim aborted first
	       * (W10) */
	      g.pub_displaced.clear();
	      g.released = 1;
	      auto vi = w.versions.find(g.pub_instance);
	      if (vi != w.versions.end() && vi->second.claim == g.pub_token) {
		vi->second.claim = "aborted";
		g.step = V_REL_RELEASE;
	      } else {
		g.release_failed = 1;		// already aborted:  the expirer's
		g.step = V_PUB_CLEANUP;
	      }
	      return std::nullopt;
	    }
	    /* the expectation must name the version the attributes are read
	     * from:  another linked or removed since the leave recorded it,
	     * the record and the tag move to the one current (G2) */
	    if (const auto now = displaced_now(w); now != g.pub_displaced &&
		!FSIO_SKIP_CHECK(V_DISPLACED_IS_EXPECTED)) {
	      undisplace(w, g.pub_displaced, g.pub_token);
	      if (m_retarget(w.head, hd(g), g.step_cs, now) < 0) {
	        /* no longer its publisher (taken over, its incarnation
	         * presumed dead):  the expirer owns the publish and the tag */
	        g.release_failed = 1;
	        g.step = NONE;
	        return std::nullopt;
	      }
	      g.pub_displaced = now;
	      if (displace(w, now, g.pub_token) < 0) {
		/* held by another publish (G6):  BUSY before the instance
		 * write, so it releases as V_PUB_DISPLACE's does, never linked
		 * over a version it did not derive from (DECISIONS 2026-12-08) */
		g.pub_displaced.clear();
		g.released = 1;
		auto vi = w.versions.find(g.pub_instance);
		if (vi != w.versions.end() && vi->second.claim == g.pub_token) {
		  vi->second.claim = "aborted";
		  g.step = V_REL_RELEASE;
		} else {
		  g.release_failed = 1;		// already aborted:  the expirer's
		  g.step = V_PUB_CLEANUP;
		}
		return std::nullopt;
	      }
	    }
	    g.pub_expect = olh_expect(w);
	    g.step = V_PUB_ATTRS;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_ATTRS:
      /* step 3a's computation;  after a retarget, the instance's
       * attributes rewritten with it, guarded on what the write left */
      acts.push_back({fmt::format("gw{} publish-attrs {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.pub_now = tick(w);
	    const auto a = publish_attrs(w, g.step_cs, g.pub_displaced,
					 g.pub_expect, g.pub_now);
	    /* the oracle's session records the computation of the publish
	     * that may still link:  one the expirer took over (its claim
	     * aborted, its shadow finalized) computes for an instance write
	     * that fails */
	    if (publish_live(w, g)) {
	      attr_publish_attrs_v(w, g.step_cs, g.pub_displaced, g.pub_expect,
				   g.pub_now);
	    }
	    if (g.pub_retargets) {
	      /* the retarget's rewrite;  the instance removed since, nothing
	       * to rewrite, and the link completes (Z34) */
	      auto vi = w.versions.find(g.pub_instance);
	      if (vi != w.versions.end() && !vi->second.ih.id_tag.empty()) {
		vi->second.ih.attrs = a;
	      }
	      g.step = V_PUB_LINK;
	      return std::nullopt;
	    }
	    g.pub_attrs = a;
	    g.step = V_PUB_WRITE;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_RETARGET:
      /* §4.2, G2:  its tag off the version it displaced;  the version now
       * current recorded as `displaced`, then tagged (record before tag);
       * held by another publish, BUSY:  the step stays, its expectation
       * the old one, and is taken again (DECISIONS 2026-12-08) */
      acts.push_back({fmt::format("gw{} retarget {}", glabel(g),
				  g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    undisplace(w, g.pub_displaced, g.pub_token);
	    auto next = displaced_now(w);
	    if (m_retarget(w.head, hd(g), g.step_cs, next) < 0) {
	      /* no longer its publisher (taken over, its incarnation
	       * presumed dead):  the expirer owns the publish and the tag */
	      g.release_failed = 1;
	      g.step = NONE;
	      return std::nullopt;
	    }
	    if (displace(w, next, g.pub_token) < 0) {
	      g.pub_displaced.clear();
	      return std::nullopt;
	    }
	    g.pub_displaced = next;
	    g.pub_expect = olh_expect(w);
	    ++g.pub_retargets;
	    g.step = V_PUB_ATTRS;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_UNDISPLACE:
      /* step 6:  the tag off the version it displaced, once linked and
       * before fsio_publish removes the fields naming it */
      acts.push_back({fmt::format("gw{} undisplace {}", glabel(g),
				  g.pub_displaced.empty() ? "(none)" :
				  g.pub_displaced),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    undisplace(w, g.pub_displaced, g.pub_token);
	    g.pub_displaced.clear();
	    g.pub_expect.reset();
	    g.pub_attrs.reset();
	    g.pub_retargets = 0;
	    g.step = V_PUB_PUBLISH;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_HINT:
      /* §4.2 step 1:  an instance id and a token, and a publish hint
       * naming the instance head */
      acts.push_back({fmt::format("gw{} publish-hint", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.pub_instance = fmt::format("I{}", w.next_i++);
	    g.pub_token = fmt::format("k{}", w.next_tag++);
	    w.hints.insert(publish_ih(g.pub_instance, hd(g)));
	    g.step = V_PLACE;
	    return std::nullopt;
	  }});
      break;
    case V_PLACE:
      acts.push_back({fmt::format("gw{} placeholder {}", glabel(g), g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    Version v;                           // exclusive create
	    v.ih.exists = true;
	    v.claim = g.pub_token;
	    w.versions.emplace(g.pub_instance, v);
	    g.step = V_LEAVE;
	    return std::nullopt;
	  }});
      break;
    case V_LEAVE:
      /* §4.2 step 2:  fsio_leave records the instance, token and epoch */
      acts.push_back({fmt::format("gw{} close-leave {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    fsio::leave_out out;
	    cls_rgw_fsio_effects fx;
	    fsio::publish_intent intent{g.pub_instance, g.pub_token,
					w.next_epoch};
	    /* stage 3 (§4.2 step 2, F2):  the version it displaces, recorded
	     * before step 3a tags it */
	    g.pub_displaced = cfg.vattrs ? displaced_now(w) : std::string{};
	    intent.displaced = g.pub_displaced;
	    auto save = w.head;
	    if (counted_leave(w.head, g, g.step_cs, true, w.dead_for(g), out, fx,
			    &intent) < 0) {
	      w.head = save;
	      g.release_failed = 1;         // keeps its hint (H1)
	      g.step = V_UNPLACE;
	      return std::nullopt;
	    }
	    apply_remove_head(w, fx);
	    /* §2.5, I4:  giving up its write open, the publisher's
	     * fsio_leave returns the version its publish creates, but no
	     * publish counts the writer:  it is not a
	     * version this handle is in, and taking it for one skipped the
	     * open hint on a later count of it (H1) */
	    if (!out.instance.empty() &&
		FSIO_SKIP_CHECK(I4_PUBLISHER_NOT_COUNTED)) {
	      g.counted.insert(out.instance);
	    }
	    if (out.publishing) {
	      ++w.next_epoch;
	      g.pub_epoch = out.olh_epoch;
	      g.step = V_PUB_READ;
	    } else {
	      g.step = V_UNPLACE;              // another writer remains
	    }
	    return std::nullopt;
	  }});
      break;
    case V_ADOPT_RELEASE:
      /* §3.4, S1 (a):  its leave carried no claim:  the shadow ready
       * again, its writer open restored, then the publish as its own */
      acts.push_back({fmt::format("gw{} adopt-release {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    if (m_publish_release(w.head, hd(g), g.step_cs) < 0) {
	      g.release_failed = 1;          // finalized meanwhile (H1)
	      if (g.step_drained) {
		g.step = DRAIN_SEND;
		g.step_cs = *g.step_drained;
		g.step_drained.reset();
	      } else {
		g.step = NONE;
	      }
	      return std::nullopt;
	    }
	    g.step = V_PUB_HINT;
	    return std::nullopt;
	  }});
      break;
    case V_UNPLACE:
      acts.push_back({fmt::format("gw{} unplace {}", glabel(g), g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    auto vi = w.versions.find(g.pub_instance);
	    if (vi != w.versions.end() && vi->second.claim == g.pub_token &&
		vi->second.ih.id_tag.empty()) {
	      w.versions.erase(vi);            // guarded:  claim == token
	    }
	    w.hints.erase(publish_ih(g.pub_instance, hd(g)));
	    if (g.step_drained) {
	      g.step = DRAIN_SEND;             // an adopter's first leave's
	      g.step_cs = *g.step_drained;
	      g.step_drained.reset();
	      return std::nullopt;
	    }
	    g.step = NONE;
	    return std::nullopt;
	  }});
      break;
    case V_PUB_UNHINT:
      acts.push_back({fmt::format("gw{} publish-unhint {}", glabel(g),
				  g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    w.hints.erase(publish_ih(g.pub_instance, hd(g)));
	    if (g.step_drained) {
	      g.step = DRAIN_SEND;
	      g.step_cs = *g.step_drained;
	      g.step_drained.reset();
	    } else {
	      g.step = NONE;
	    }
	    return std::nullopt;
	  }});
      break;
    case DRAIN_SEND:
      acts.push_back({fmt::format("gw{} drain {}", glabel(g), sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    const auto* e = w.head.hdr ? w.head.hdr->find(g.step_cs) : nullptr;
	    if (e) {
	      w.gcq.push_back(drain_objects(w, *e));
	      cls_rgw_fsio_effects fx;
	      std::optional<fid_t> next;
	      m_forget(w.head, g.step_cs, fx, &next);
	      apply_remove_head(w, fx);
	      if (next) {
		g.step_cs = *next;           // §3.4:  the drain it let happen
		return std::nullopt;
	      }
	    }
	    g.step = NONE;
	    if (!FSIO_SKIP_CHECK(MULTI_DRAIN_HEADER_READ)) {
	      g.owe_reread = 1;		// §3.4:  the rest, from the header
	    }
	    return std::nullopt;
	  }});
      break;
    case V_PUB_CLEANUP: {
      /* §4.2:  once no chunk-set entry names the instance, delete the
       * aborted placeholder, then drop the hint (V4) */
      bool named = false;
      if (w0.head.hdr) {
	for (const auto& e : w0.head.hdr->chunk_sets) {
	  named |= (e.instance && *e.instance == g.pub_instance) ||
	    (e.publishing && e.publishing->instance == g.pub_instance);
	}
      }
      if (!named) {
	acts.push_back({fmt::format("gw{} unplace-aborted {}", glabel(g),
				    g.pub_instance),
	    [gi](World& w) -> std::optional<std::string> {
	      auto& g = w.gws[gi];
	      /* first the open hints it wrote for its readers (H3f) */
	      if (!FSIO_SKIP_CHECK(H3_PUBLISHER_CLEANUP_REMOVES_READER_HINTS)) {
		for (auto i : g.pub_incs) {
		  w.hints.erase(presence_ih(g.pub_instance, i));
		}
	      }
	      auto vi = w.versions.find(g.pub_instance);
	      if (vi != w.versions.end() && vi->second.claim == "aborted" &&
		  vi->second.ih.id_tag.empty()) {
		w.versions.erase(vi);
	      }
	      w.hints.erase(publish_ih(g.pub_instance, hd(g)));
	      g.pub_incs.clear();
	      if (g.pub_retry) {
		give_back_draws(w, g);
	      }
	      g.step = g.pub_retry ? V_PUB_HINT : NONE;
	      g.pub_retry = 0;
	      return std::nullopt;
	    }});
      }
      break;
    }
    case V_REL_RELEASE:
      acts.push_back({fmt::format("gw{} publish-release {}", glabel(g),
				  sname(g.step_cs)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    if (m_publish_release(w.head, hd(g), g.step_cs) < 0) {
	      g.release_failed = 1;          // the expirer took the shadow over
	    } else {
	      g.pub_retry = 1;               // its idle timer publishes again
	    }
	    g.step = V_PUB_CLEANUP;
	    return std::nullopt;
	  }});
      break;
    default:
      break;
    }
    /* §4.2:  a publisher that cannot proceed releases only before its
     * instance write:  it aborts its own claim, releases, then cleans up
     * as after a failed instance write (W10) */
    if (!g.released &&
	(g.step == V_PUB_READ || g.step == V_PUB_WRITE ||
	 (g.step == V_PUB_ATTRS && !g.pub_retargets) ||
	 (FSIO_SKIP_CHECK(W10_RELEASE_ONLY_WITH_LIVE_CLAIM) &&
	  (g.step == V_PUB_LINK || g.step == V_PUB_PUBLISH)))) {
      acts.push_back({fmt::format("gw{} release-abort {}", glabel(g),
				  g.pub_instance),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    auto vi = w.versions.find(g.pub_instance);
	    g.released = 1;
	    /* stage 3:  its tag off the version it displaced (§4.2) */
	    undisplace(w, g.pub_displaced, g.pub_token);
	    g.pub_displaced.clear();
	    g.pub_expect.reset();
	    g.pub_attrs.reset();
	    if (vi != w.versions.end() && vi->second.claim == g.pub_token) {
	      if (FSIO_SKIP_CHECK(W10_RELEASE_ABORTS_CLAIM_FIRST)) {
		w.versions.erase(vi);        // as first written:  unplace first
	      } else {
		vi->second.claim = "aborted";
	      }
	      g.step = V_REL_RELEASE;
	    } else if (FSIO_SKIP_CHECK(W10_RELEASE_ONLY_WITH_LIVE_CLAIM) &&
		       vi != w.versions.end() && !vi->second.claim) {
	      g.step = V_REL_RELEASE;        // as first written:  after the write
	    } else {
	      g.release_failed = 1;          // already aborted:  the expirer's
	      g.step = V_PUB_CLEANUP;
	    }
	    return std::nullopt;
	  }});
    }
    fail_actions(g, gi, acts);
    return;
  }

  /* an open:  read the OLH first (§2.5).  W12, §3.3:  a second read
   * open once the OLH names another version */
  for (int writer = 0; writer < 2; ++writer) {
    const bool reopen = cfg.reopen && !writer && g.did_read &&
      !g.did_reopen && g.role != 'w' && !g.read_tok.empty() &&
      w0.olh_cur != g.read_tok;
    if (!reopen &&
	(writer ? (g.did_write || g.role == 'r') : (g.did_read || g.role == 'w'))) {
      continue;
    }
    /* 8i:  with FSIO_MODEL_CREATE a write open is a create, unchecked
     * or exclusive */
    for (int excl = 0; excl < (writer && cfg.create ? 2 : 1); ++excl) {
    acts.push_back({fmt::format("gw{} {}read-olh-{}{}", glabel(g),
				reopen ? "re" : "", writer ? "write" : "read",
				excl ? " (exclusive)" : ""),
	[gi, writer, reopen, excl](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  if (reopen) {
	    g.did_reopen = 1;
	  } else {
	    (writer ? g.did_write : g.did_read) = 1;
	  }
	  const bool create = writer && cfg.create;
	  /* a delete marker, or no OLH:  ENOENT (§4.1), unless the name is
	   * being created, which exists from its create (2026-11-25) */
	  if (w.olh_cur.empty() && !create &&
	      !(w.head.hdr && w.head.hdr->created)) {
	    return std::nullopt;
	  }
	  g.pending = w.olh_cur;
	  g.pending_writer = writer;
	  g.pending_create = create ? (excl ? 2 : 1) : 0;
	  /* §2.5a:  the null version has no open count;  joining is as in
	   * an unversioned bucket;  nor has a name with no current version */
	  g.step = w.olh_cur.empty() ||
	    (w.olh_cur == "null" && !FSIO_SKIP_CHECK(NULL_IS_HEAD)) ?
	    V_JOIN : V_COUNT;
	  return std::nullopt;
	}});
    }
  }
  for (size_t oi = 0; oi < g.opens.size(); ++oi) {
    const auto& o = g.opens[oi];
    construct_action(w0, gi, oi, acts);
    /* §4.7 rule 6:  an unwritten writer follows the version the OLH
     * names, or a session on it:  counted there first (V_COUNT), then
     * V_REJOIN;  once per gateway */
    if (o.writer && !o.first && !g.did_rejoin && !g.did_io &&
	!writes_shadow(w0, o) && w0.head.hdr && !w0.olh_cur.empty() &&
	(w0.olh_cur != o.instance ||
	 (w0.head.hdr->cur_shadow && *w0.head.hdr->cur_shadow != o.cs))) {
      acts.push_back({fmt::format("gw{} rejoin-read-olh", glabel(g)),
	  [gi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.did_rejoin = 1;
	    g.pending = w.olh_cur;
	    g.rejoining = 1;
	    g.step = is_null_inst(g.pending) || g.counted.count(g.pending) ?
	      V_REJOIN : V_COUNT;
	    return std::nullopt;
	  }});
    }
    if (o.writer && !g.did_io && writes_shadow(w0, o)) {
      acts.push_back({fmt::format("gw{} write {}", glabel(g), o.storage),
	  [gi, oi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    g.did_io = 1;
	    auto& o = g.opens[oi];
	    bool failed;
	    if (auto v = first_write(w, g, o, true, failed)) {
	      return v;
	    }
	    if (failed) {
	      return std::nullopt;           // fails to the client
	    }
	    const auto* e = w.head.hdr ? w.head.hdr->find(o.cs) : nullptr;
	    if (!e || w.fenced.count(o.storage)) {
	      return std::nullopt;           // fails to the client
	    }
	    if (!w.storage.count(o.storage)) {
	      return fmt::format("write to {}, collected", o.storage);
	    }
	    if (e->state == state::PUBLISHED) {
	      return fmt::format("write into published {}", o.storage);
	    }
	    ++w.acked[o.storage];
	    w.data_acked.insert(o.storage);
	    return std::nullopt;
	  }});
    }
    if (!o.writer && !g.did_follow && w0.head.hdr) {
      const auto* e = w0.head.hdr->find(o.cs);
      const auto& c = w0.head.hdr->cur_shadow;
      const auto* t = c ? w0.head.hdr->find(*c) : nullptr;
      if (e && e->state == state::PUBLISHED && t &&
	  (t->state == state::READY || t->state == state::PUBLISHING)) {
	auto to = t->id;
	/* as written:  a rebind takes no count (W7(a));  into a ready or a
	 * publishing shadow, as fsio_rebind allows (§3) */
	acts.push_back({fmt::format("gw{} follow {}", glabel(g), sname(to)),
	    [gi, oi, to](World& w) -> std::optional<std::string> {
	      auto& g = w.gws[gi];
	      auto& o = g.opens[oi];
	      if (counted_rebind(w.head, g, o.cs, to, 1) == 0) {
		g.did_follow = 1;
		o.cs = to;
		o.storage = sname(to);
	      }                              // BUSY:  follows later (§3, W7)
	      return std::nullopt;
	    }});
      }
    }
    if (!o.writer && w0.head.hdr) {
      /* round 26 (2026-12-02):  a reader of a gateway that writes follows
       * what its writer is bound to -- its shadow, or the content a writer
       * not yet constructed joined -- a deferred generation's too;  once per shadow,
       * not once per gateway as the follow above:  a reader that followed
       * the current shadow follows again when an S3 write defers it */
      const auto& c = w0.head.hdr->cur_shadow;
      for (const auto& wo : g.opens) {
	const auto* t = wo.writer ? w0.head.hdr->find(wo.cs) : nullptr;
	if (!t || t->id == o.cs || (c && t->id == *c) ||
	    (t->is_shadow() &&
	     !(t->state == state::READY || t->state == state::PUBLISHING))) {
	  continue;
	}
	auto to = t->id;
	/* the reader reads what its writer reads:  the writer's storage */
	const auto storage = wo.storage;
	acts.push_back({fmt::format("gw{} follow own {}", glabel(g), sname(to)),
	    [gi, oi, to, storage](World& w) -> std::optional<std::string> {
	      auto& g = w.gws[gi];
	      auto& o = g.opens[oi];
	      fsio::rebind_out out;
	      const int r = counted_rebind(w.head, g, o.cs, to, 1, &out);
	      if (r == 0) {
		g.did_follow = 1;
		o.cs = to;
		o.storage = storage;
		if (out.drained) {
		  /* from content an S3 write retired, its last reader gone
		   * (§3.4, A19):  the drain is the follower's */
		  g.step = DRAIN_SEND;
		  g.step_cs = *out.drained;
		}
	      } else if (r != -CLS_RGW_ERR_FSIO_BUSY) {
		/* refused only while the head still holds the gateway's writer
		 * on `to` and its reader on the source:  an expired gateway's
		 * opens are gone, and EINVAL is right for it */
		const auto* rec = w.head.find(hd(g));
		const bool held = rec && rec->chunk_sets.count(to) &&
		  rec->chunk_sets.at(to).writers > 0 &&
		  rec->chunk_sets.count(o.cs) &&
		  rec->chunk_sets.at(o.cs).readers > 0;
		if (held) {
		  return fmt::format("gw{}'s reader cannot follow its writer's "
				     "binding {}:  fsio_rebind returned {}",
				     glabel(g), sname(to), r);
		}
	      }
	      return std::nullopt;
	    }});
	break;
      }
    }
    if (o.writer && cfg.discard) {
      /* §3.5 item 4, 8h:  refused before step 1:  no claim, no
       * placeholder, a discard leave */
      acts.push_back({fmt::format("gw{} close-write {} (refused)", glabel(g),
				  o.storage),
	  [gi, oi](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    auto o = g.opens[oi];
	    g.opens.erase(g.opens.begin() + oi);
	    fsio::leave_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    if (counted_leave(w.head, g, o.cs, true, w.dead_for(g), out, fx,
			      nullptr, false, true) < 0) {
	      w.head = save;
	      g.release_failed = 1;         // keeps its hint (H1)
	      return std::nullopt;
	    }
	    apply_remove_head(w, fx);
	    discarded(w, o.cs);
	    if (!out.instance.empty()) {
	      g.counted.insert(out.instance);  // to remove itself from (§2.5)
	    }
	    if (out.drained) {
	      g.step = DRAIN_SEND;
	      g.step_cs = *out.drained;
	    }
	    return std::nullopt;
	  }});
    }
    acts.push_back({fmt::format("gw{} close-{} {}", glabel(g),
				o.writer ? "write" : "read", o.storage),
	[gi, oi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  auto o = g.opens[oi];
	  g.opens.erase(g.opens.begin() + oi);
	  if (o.writer && o.storage != sname(o.cs)) {
	    close_unconstructed_writer(w, g, o);
	    return std::nullopt;
	  }
	  if (o.writer && !(w.suspended &&
			    !FSIO_SKIP_CHECK(PUBLISH_FOLLOWS_STATE))) {
	    /* §4.2 step 1:  the claim comes before fsio_leave;  a publish
	     * keeps the versioning state it began with, as an RGW PUT does */
	    g.step = V_PUB_HINT;
	    g.step_cs = o.cs;
	    g.pub_began_suspended = w.suspended;
	    return std::nullopt;
	  }
	  if (o.writer) {
	    /* §2.5a:  suspended, a publish overwrites the null version:  the
	     * unversioned publish */
	    fsio::leave_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    if (counted_leave(w.head, g, o.cs, true, w.dead_for(g), out, fx) < 0) {
	      w.head = save;
	      g.release_failed = 1;         // keeps its hint (H1)
	      return std::nullopt;
	    }
	    apply_remove_head(w, fx);
	    if (out.publishing) {
	      g.step = PUBLISH_HINT;
	      g.step_cs = out.left;
	      g.step_drained = out.drained;	// sent after the publish
	    } else if (out.drained) {
	      g.step = DRAIN_SEND;
	      g.step_cs = *out.drained;
	    }
	    return std::nullopt;
	  }
	  fsio::leave_out out;
	  cls_rgw_fsio_effects fx;
	  auto save = w.head;
	  if (counted_leave(w.head, g, o.cs, false, w.dead_for(g), out, fx) < 0) {
	    w.head = save;
	    if (!FSIO_SKIP_CHECK(CLOSE_EINVAL_REREADS)) {
	      reread_after_einval(w, g);
	      return std::nullopt;
	    }
	    g.release_failed = 1;         // keeps its hint (H1)
	    return std::nullopt;
	  }
	  apply_remove_head(w, fx);
	  if (!out.instance.empty()) {
	    g.counted.insert(out.instance);  // to remove itself from (§2.5)
	  }
	  if (out.drained) {
	    g.step = DRAIN_SEND;
	    g.step_cs = *out.drained;
	  }
	  return std::nullopt;
	}});
  }
  /* §2.5:  a version none of the gateway's opens reads any more;  one
   * whose instance head is a placeholder with a live claim is removed
   * from once written (H3c) */
  for (const auto& inst : g.counted) {
    bool bound = false;
    for (const auto& o : g.opens) {
      bound |= open_version(w0, o) == inst;
    }
    if (bound) {
      continue;
    }
    {
      /* written:  remove now;  a placeholder with a live claim:  wait;
       * aborted or absent:  nothing to remove (H3c:  the placeholder
       * precedes fsio_leave's intent, so an absent one cannot appear) */
      auto vi = w0.versions.find(inst);
      bool wait = false;
      if (vi != w0.versions.end()) {
	wait = vi->second.placeholder() && *vi->second.claim != "aborted";
      }
      if (wait) {
	continue;
      }
    }
    acts.push_back({fmt::format("gw{} ocnt-remove {}", glabel(g), inst),
	[gi, inst](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  g.counted.erase(inst);
	  auto v = w.versions.find(inst);
	  if (v == w.versions.end()) {
	    w.hints.erase(presence_ih(inst, hd(g)));
	    return std::nullopt;
	  }
	  fsio::ocnt_drain d;
	  m_ocnt_remove(v->first, v->second.ih, hd(g), d);
	  if (d.drained) {
	    g.step = V_OCNT_SEND;            // the hint goes after the send
	    g.step_inst = inst;
	  } else {
	    w.hints.erase(presence_ih(inst, hd(g)));
	  }
	  return std::nullopt;
	}});
  }
  fail_actions(g, gi, acts);
}

/* §3.9 (DECISIONS 2026-12-05):  an S3 tagging call's write, routed:
 * fsio_s3_setattrs guarded on the tags it read, whatever came between.
 * It conflicts exactly when the tags changed since the read;  on an
 * object deleted since, it writes nothing (404) */
void s3_tagging_write(const World& w0, std::vector<Action>& acts)
{
  if (!w0.tag_phase) {
    return;
  }
  acts.push_back({w0.tag_phase == 1 ? "s3 put-tagging" : "s3 delete-tagging",
      [](World& w) -> std::optional<std::string> {
	const bool put = w.tag_phase == 1;
	w.tag_phase = 0;
	const std::string tags_name(fc::TAGS);
	std::map<std::string, ceph::buffer::list> x;
	if (w.head.tags.length()) {
	  x[tags_name] = w.head.tags;
	}
	fsio::s3_setattrs_in in;
	in.expected[tags_name] = w.tag_read;
	const auto tags = put ? tok_bl(fmt::format("g{}", w.next_tag++)) :
	  ceph::buffer::list{};
	if (put) {
	  in.set[tags_name] = tags;
	} else {
	  in.remove.insert(tags_name);
	}
	in.id_tag = fmt::format("t{}", w.next_tag++);
	const bool changed = !w.head.tags.contents_equal(w.tag_read);
	const bool gone = !w.head_real();
	fsio::s3_setattrs_out out;
	const int r = m_s3_setattrs(w.head, x, in, out);
	if (gone) {
	  if (r != -ENOENT && !(r == 0 && out.tracking_only)) {
	    return fmt::format("S3 tagging of an object deleted since its read "
			       "returned {}, not 404", r);
	  }
	  return std::nullopt;
	}
	/* S3 waits for no FSIO state (invariant 14;  DECISIONS 2026-12-22):
	 * a versioned publish displacing the head is no conflict */
	if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	  return fmt::format("S3 tagging returned BUSY{}",
			     w.head.displaced_by ? ", the head displaced" : "");
	}
	if ((r == -ECANCELED) != changed) {
	  return fmt::format("S3 tagging returned {}, the tags {}changed since "
			     "its read", r, changed ? "" : "un");
	}
	if (r == -ECANCELED) {
	  return std::nullopt;			// 503
	}
	if (r < 0 || out.tracking_only) {
	  return fmt::format("S3 tagging of a live object returned {}", r);
	}
	w.head.tags = tags;
	return attr_other(w, oa::S3Tagging{tok(w.head.tags)}, false,
			  put ? "S3 tagging" : "an S3 tagging delete");
      }});
}

void s3_actions(const World& w0, std::vector<Action>& acts)
{
  s3_tagging_write(w0, acts);
  if (w0.s3_budget <= 0) {
    return;
  }
  if (w0.del_phase == 0) {
    acts.push_back({"s3 put",
	[](World& w) -> std::optional<std::string> {
	  --w.s3_budget;
	  auto c = fmt::format("C{}", w.next_c++);
	  w.storage.insert(c);
	  auto old = w.head_tok();
	  fsio::replace_in in;
	  in.mode = fsio::replace_mode::SUPERSEDE;
	  in.r = fid_t{w.next_r++, 0};
	  fsio::replace_out out;
	  cls_rgw_fsio_effects fx;
	  /* D6:  the view with an acknowledged write, a creation's included,
	   * which the PUT must not end */
	  std::optional<fid_t> written_view;
	  if (w.head.hdr && w.head.hdr->cur_shadow && !w.head.olh &&
	      w.data_acked.count(sname(*w.head.hdr->cur_shadow))) {
	    written_view = w.head.hdr->cur_shadow;
	  }
	  /* a PUT of a name with no head object replaces nothing */
	  if (w.head.exists) {
	    m_replace_head(w.head, in, out, fx);
	  }
	  if (written_view && w.head.hdr->cur_shadow != written_view) {
	    return fmt::format("an S3 PUT ended the view {}, which has an "
			       "acknowledged write (D6)", sname(*written_view));
	  }
	  apply_clones(w, fx, old);
	  if (!out.keep_tail && !old.empty()) {
	    w.gcq.push_back({old});
	  }
	  w.head.exists = true;
	  w.head.manifest = tok_bl(c);
	  w.head.id_tag = fmt::format("t{}", w.next_tag++);
	  w.head.lineage_tag = fmt::format("l{}", w.next_tag++);
	  if (cfg.tags) {
	    /* a PUT replaces the tags, with tagging headers or without */
	    w.head.tags = tok_bl(fmt::format("g{}", w.next_tag++));
	  }
	  return attr_other(w, oa::S3Put{"s3", s3_request(w, 2000, 0644),
					 tick(w)}, false, "an S3 PUT");
	}});
    /* §3.5, C1:  tag writes change only the head's tags attribute;
     * §3.9:  routed, the read first (s3_tagging_write) */
    if (cfg.tags && w0.head_real() && !w0.tag_phase) {
      acts.push_back({"s3 put-tagging-read",
	  [](World& w) -> std::optional<std::string> {
	    --w.s3_budget;
	    w.tag_phase = 1;
	    w.tag_read = w.head.tags;
	    return std::nullopt;
	  }});
      if (w0.head.tags.length()) {
	acts.push_back({"s3 delete-tagging-read",
	    [](World& w) -> std::optional<std::string> {
	      --w.s3_budget;
	      w.tag_phase = 2;
	      w.tag_read = w.head.tags;
	      return std::nullopt;
	    }});
      }
    }
    /* §3.6, Y2:  a copy onto itself (or an append) reuses the tail:  the
     * head's data stays in its storage, under a new ID tag */
    if (cfg.keep_tail && w0.head_real() && !cfg.versioned) {
      acts.push_back({"s3 copy-onto-itself",
	  [](World& w) -> std::optional<std::string> {
	    --w.s3_budget;
	    auto old = w.head_tok();
	    const auto tags = w.head.tags;   // a copy keeps its source's
	    const auto lineage = w.head.lineage_tag;	// and the tail tag
	    fsio::replace_in in;
	    in.mode = fsio::replace_mode::SUPERSEDE;
	    in.r = fid_t{w.next_r++, 0};
	    in.keep_tail = true;
	    fsio::replace_out out;
	    cls_rgw_fsio_effects fx;
	    m_replace_head(w.head, in, out, fx);
	    apply_clones(w, fx, old);
	    w.head.exists = true;
	    w.head.manifest = tok_bl(old);
	    w.head.id_tag = fmt::format("t{}", w.next_tag++);
	    w.head.tags = tags;
	    w.head.lineage_tag = lineage;
	    return attr_other(w, oa::S3Copy{true, false, false, "s3", {}, {},
					    tick(w)}, false,
			      "an S3 copy onto itself");
	  }});
    }
    /* §3.6 (2026-12-04):  an NFS unlink of a name FSIO holds with no S3
     * object:  a creation under way, or a session D6 carried past a
     * removal */
    const bool held = cfg.unlink && !w0.head.olh && w0.head.exists &&
      w0.head.tracking_only() && w0.head.hdr &&
      (w0.head.hdr->created || [&] {
	const auto* e = w0.head.hdr->cur_shadow ?
	  w0.head.hdr->find(*w0.head.hdr->cur_shadow) : nullptr;
	return e && e->shadow && e->shadow->data_written;
      }());
    if (held) {
      acts.push_back({"nfs unlink-held",
	  [](World& w) -> std::optional<std::string> {
	    fsio::replace_in in;
	    in.mode = fsio::replace_mode::UNLINK;
	    in.r = fid_t{w.next_r++, 0};
	    fsio::replace_out out;
	    cls_rgw_fsio_effects fx;
	    if (int r = m_replace_head(w.head, in, out, fx); r < 0) {
	      return fmt::format("an NFS unlink of a name FSIO holds returned "
				 "{}", r);
	    }
	    --w.s3_budget;
	    apply_clones(w, fx, w.head_tok());
	    w.unlinked = 1;
	    for (auto& g : w.gws) {
	      for (const auto& o : g.opens) {
		g.pre_unlink |= o.writer;
	      }
	    }
	    return std::nullopt;
	  }});
    }
    if (w0.head_real()) {
      acts.push_back({"s3 delete-read",
	  [](World& w) -> std::optional<std::string> {
	    w.del_phase = 1;
	    w.del_tag = w.head.id_tag;
	    w.del_tok = w.head_tok();
	    return std::nullopt;
	  }});
    }
    acts.push_back({"s3 stop",
	[](World& w) -> std::optional<std::string> {
	  w.s3_budget = 0;
	  return std::nullopt;
	}});
  } else {
    acts.push_back({"s3 delete",
	[](World& w) -> std::optional<std::string> {
	  fsio::replace_in in;
	  in.mode = fsio::replace_mode::DELETE;
	  in.r = fid_t{w.next_r++, 0};
	  in.expected_id_tag = w.del_tag;
	  fsio::replace_out out;
	  cls_rgw_fsio_effects fx;
	  auto old = w.head_tok();
	  if (m_replace_head(w.head, in, out, fx) < 0) {
	    w.del_phase = 0;          // re-read and retry
	    return std::nullopt;
	  }
	  --w.s3_budget;
	  w.del_phase = 0;
	  apply_clones(w, fx, old);
	  if (!out.keep_tail && !w.del_tok.empty()) {
	    w.gcq.push_back({w.del_tok});    // RGW's cached chain
	  }
	  if (w.head.hdr || !w.head.opens.empty()) {
	    w.head.id_tag.clear();            // tracking-only
	    w.head.manifest.clear();
	  } else {
	    w.head = cls_rgw_fsio_head{};
	  }
	  return attr_other(w, oa::S3Delete{tick(w)}, true, "an S3 DELETE");
	}});
    /* D6 amended:  an NFS client's own unlink, the same DELETE through
     * librgw, which hides the name */
    if (cfg.unlink) {
      acts.push_back({"nfs unlink",
	  [](World& w) -> std::optional<std::string> {
	    fsio::replace_in in;
	    in.mode = fsio::replace_mode::UNLINK;
	    in.r = fid_t{w.next_r++, 0};
	    in.expected_id_tag = w.del_tag;
	    fsio::replace_out out;
	    cls_rgw_fsio_effects fx;
	    auto old = w.head_tok();
	    if (m_replace_head(w.head, in, out, fx) < 0) {
	      w.del_phase = 0;
	      return std::nullopt;
	    }
	    --w.s3_budget;
	    w.del_phase = 0;
	    apply_clones(w, fx, old);
	    if (!out.keep_tail && !w.del_tok.empty()) {
	      w.gcq.push_back({w.del_tok});
	    }
	    if (w.head.hdr || !w.head.opens.empty()) {
	      w.head.id_tag.clear();
	      w.head.manifest.clear();
	      w.unlinked = 1;
	      for (auto& g : w.gws) {
		for (const auto& o : g.opens) {
		  g.pre_unlink |= o.writer;
		}
	      }
	    } else {
	      w.head = cls_rgw_fsio_head{};
	    }
	    return attr_other(w, oa::S3Delete{tick(w)}, true, "an NFS unlink");
	  }});
    }
  }
}

/* §3.7 step 1:  records the finalize, or takes a recorded one over */
/* FSIO invariant 18:  `inc` declared dead, never to serve again:  its key
 * gone (its window over), its window taken over by a successor, declared_by
 * in its key, or a successor restarted on its node */
bool declared(const World& w, uint64_t inc)
{
  if (w.windows_over.contains(inc) || w.replaced.contains(inc)) {
    return true;
  }
  if (const auto rw = w.rwins.find(inc);
      rw != w.rwins.end() && rw->second.state == RW_SUCCEEDED) {
    return true;
  }
  if (const auto k = w.r4keys.find(inc);
      k != w.r4keys.end() && k->second.eb_writer) {
    return true;
  }
  /* FSIO_MODEL_REARM:  rearmed, its state the pass's, as the code's own
   * pass at a rearm takes it under the same incarnation, at once */
  return std::any_of(w.gws.begin(), w.gws.end(), [inc](const Gw& g) {
    return g.rearmed_from == inc ||
      (g.lk && (g.lk->pred == inc ||
		std::find(g.lk->preds.begin(), g.lk->preds.end(), inc) !=
		g.lk->preds.end()));
  });
}

/* recovery core 1.1:  of `dead`, the incarnations whose state a pass or a
 * call may take:  declared dead;  one only presumed dead is left alone,
 * its opens, constructions and shadows.  An expirer's own incarnations,
 * no gateway's, are not held back */
boost::container::flat_set<uint64_t> takeable(
  const World& w, boost::container::flat_set<uint64_t> dead)
{
  for (auto i = dead.begin(); i != dead.end(); ) {
    const auto inc = *i;
    if (!declared(w, inc) &&
	std::any_of(w.gws.begin(), w.gws.end(),
		    [inc](const Gw& g) { return g.inc == inc; })) {
      i = dead.erase(i);
    } else {
      ++i;
    }
  }
  return dead;
}

boost::container::flat_set<uint64_t> World::dead_for(const Gw& g) const
{
  auto d = takeable(*this, dead());
  d.erase(g.inc);
  return d;
}

/* recovery core 1.6, P8:  a dead incarnation's listings are kept to its
 * window's end;  a rearmed one's own pass takes them at once */
bool hints_may_go(const World& w, uint64_t inc)
{
  return w.windows_over.contains(inc) ||
    std::any_of(w.gws.begin(), w.gws.end(), [inc](const Gw& g) {
      return g.rearmed_from == inc;
    });
}

/* FSIO invariant 18:  every incarnation writing `cs` has been declared
 * dead */
bool writers_declared(const World& w, const fid_t& cs)
{
  for (const auto& [inc, o] : w.head.opens) {
    const auto ocs = inc_chunk_sets(o);
    if (const auto c = ocs.find(cs); c != ocs.end() && c->second.writers &&
	!declared(w, inc)) {
      return false;
    }
  }
  return true;
}

/* a fenced finalize decided on a ready shadow:  its writers declared dead,
 * and the call names those, as the pass names its one target (a writer
 * that joins after, presumed dead by then, is not the call's) */
std::optional<std::string> decide_ready(World& w, size_t xi,
					const fid_t& from)
{
  if (!writers_declared(w, from)) {
    return fmt::format("{} finalized before its writers were declared dead",
		       sname(from));
  }
  w.xs[xi].omitted.clear();
  for (auto inc : w.dead()) {
    if (declared(w, inc)) {
      w.xs[xi].omitted.insert(inc);
    }
  }
  return std::nullopt;
}

std::optional<std::string> start_finalize(World& w, size_t xi,
					  const fid_t& from,
					  const fsio::expired_t& dead)
{
  fid_t to;
  if (m_fenced_finalize(w.head, xh(w.xs[xi].inc), from, dead, to) < 0) {
    w.xs[xi].ex = EX_IDLE;              // drop the decision, re-read next pass
    return std::nullopt;
  }
  w.xs[xi].ex = EX_FF_RECLONE;
  w.xs[xi].from = from;
  w.xs[xi].to = to;
  return std::nullopt;
}

void expirer_actions(const World& w0, std::vector<Action>& acts, size_t xi)
{
  /* §4.3, 8j:  an uncompleted publish, whatever its gateway's liveness:
   * taken and published;  its hint dropped once the shadow is published
   * or gone, and kept while a writer is bound, whose close publishes or
   * hands off again */
  if (cfg.handoff && w0.xs[xi].ex == EX_IDLE) {
    for (const auto& hnt : w0.hints) {
      if (hnt.kind != HintKind::UNCOMPLETED || !hnt.r) {
	continue;
      }
      const fid_t cs = *hnt.r;
      const auto* e = w0.head.hdr ? w0.head.hdr->find(cs) : nullptr;
      if (!e || e->state == state::PUBLISHED) {
	acts.push_back({fmt::format("expirer uncompleted-drop {}", sname(cs)),
	    [cs, xi](World& w) -> std::optional<std::string> {
	      w.hints.erase(uncompleted_hint(cs));
	      return std::nullopt;
	    }});
      } else if (e->state == state::RETIRED && e->drained) {
	/* retired by a fenced finalize:  its drain, as the pass's step 5;
	 * readers still bound drain it themselves */
	acts.push_back({fmt::format("expirer uncompleted-drain {}", sname(cs)),
	    [cs, xi](World& w) -> std::optional<std::string> {
	      const auto* e = w.head.hdr ? w.head.hdr->find(cs) : nullptr;
	      if (e) {
		w.gcq.push_back(drain_objects(w, *e));
		cls_rgw_fsio_effects fx;
		std::optional<fid_t> next;
		m_forget(w.head, cs, fx, &next);
		apply_remove_head(w, fx);
	      }
	      return std::nullopt;
	    }});
      } else if (e->state == state::PUBLISHING && e->uncompleted_publish &&
		 e->publishing &&
		 w0.dead().count(e->publishing->publisher.incarnation)) {
	/* taken by an expirer presumed dead since, which may still be
	 * publishing:  a fenced finalize, as for any dead publisher (§3.7) */
	acts.push_back({fmt::format("expirer decide-finalize-uncompleted {}",
				    sname(cs)),
	    [cs, xi](World& w) -> std::optional<std::string> {
	      w.xs[xi].from = cs;
	      w.xs[xi].ex = EX_FF_DECIDED;
	      if (cfg.rearm) {
		w.xs[xi].omitted = w.dead();
	      }
	      return std::nullopt;
	    }});
      } else if (e->state == state::READY && e->uncompleted_publish &&
		 !w0.head.bound(cs).writers) {
	acts.push_back({fmt::format("expirer take-uncompleted {}", sname(cs)),
	    [cs, xi](World& w) -> std::optional<std::string> {
	      cls_rgw_fsio_effects fx;
	      auto save = w.head;
	      if (m_take(w.head, xh(w.xs[xi].inc), cs, fx) < 0) {
		w.head = save;
		return fmt::format("the expirer could not take the uncompleted "
				   "publish of {}", sname(cs));
	      }
	      w.xs[xi].to = cs;
	      w.xs[xi].ex = cfg.tags ? EX_FF_TAGS : EX_FF_PUBLISH;
	      return std::nullopt;
	    }});
      }
    }
  }
  auto dead = w0.dead();
  if (dead.empty() && w0.xs[xi].ex == EX_IDLE) {
    return;
  }
  if (w0.xs[xi].ex != EX_IDLE && w0.xs[xi].crashes > 0) {
    acts.push_back({"expirer crash",
	[xi](World& w) -> std::optional<std::string> {
	  ++w.xs[xi].inc;
	  --w.xs[xi].crashes;
	  w.xs[xi].ex = EX_IDLE;
	  w.xs[xi].omitted.clear();
	  return std::nullopt;
	}, true});
  }
  if (w0.xs[xi].ex == EX_FF_DECIDED) {
    acts.push_back({fmt::format("expirer fenced-finalize {}", sname(w0.xs[xi].from)),
	[xi](World& w) -> std::optional<std::string> {
	  if (cfg.rearm || !w.xs[xi].omitted.empty()) {
	    auto omitted = std::exchange(w.xs[xi].omitted, {});
	    return start_finalize(w, xi, w.xs[xi].from, omitted);
	  }
	  return start_finalize(w, xi, w.xs[xi].from, w.dead());
	}});
    return;
  }
  if (w0.xs[xi].ex == EX_FF_RECLONE) {
    acts.push_back({fmt::format("expirer reclone {}", sname(w0.xs[xi].to)),
	[xi](World& w) -> std::optional<std::string> {
	  auto from = w.xs[xi].from;
	  if (auto v = check_manifest(w, from, "fenced finalize")) {
	    return v;
	  }
	  auto fs = sname(from), ts = sname(w.xs[xi].to);
	  if (!w.storage.count(fs)) {
	    return fmt::format("fenced finalize:  {} already collected", fs);
	  }
	  if (w.published.count(fs)) {
	    return fmt::format("fenced finalize of {}, already published", fs);
	  }
	  w.fenced.insert(fs);
	  w.storage.insert(ts);
	  w.acked[ts] = w.acked[fs];
	  if (w.data_acked.count(fs)) {
	    w.data_acked.insert(ts);
	  }
	  w.base[ts] = w.base[fs];
	  w.pms[ts] = w.pms[fs];
	  if (auto t = w.rec_time.find(fs); t != w.rec_time.end()) {
	    w.rec_time[ts] = t->second;	// the record, as recloned
	  }
	  if (auto p = w.parent_content.find(fs); p != w.parent_content.end()) {
	    w.parent_content[ts] = p->second;	// the session continues
	  }
	  w.recloned[ts] = fs;
	  attr_finalize(w, from, w.xs[xi].to);
	  w.xs[xi].ex = cfg.tags ? EX_FF_TAGS : EX_FF_PUBLISH;
	  return std::nullopt;
	}});
    return;
  }
  if (w0.xs[xi].ex == EX_FF_TAGS) {
    /* §3.5, C1:  the tags the publish will keep, read for its policy */
    acts.push_back({fmt::format("expirer publish-read {}", sname(w0.xs[xi].to)),
	[xi](World& w) -> std::optional<std::string> {
	  w.xs[xi].tags = read_publish_tags(w, w.xs[xi].to);
	  w.xs[xi].ex = EX_FF_PUBLISH;
	  return std::nullopt;
	}});
    return;
  }
  if (w0.xs[xi].ex == EX_FF_PUBLISH) {
    acts.push_back({fmt::format("expirer publish {}", sname(w0.xs[xi].to)),
	[xi](World& w) -> std::optional<std::string> {
	  fsio::replace_in in;
	  in.mode = fsio::replace_mode::PUBLISH;
	  in.r = fid_t{w.next_r++, 0};
	  in.caller = xh(w.xs[xi].inc);
	  in.shadow = w.xs[xi].to;
	  if (cfg.tags) {
	    in.expected_tags = tags_bl(w.xs[xi].tags);
	  }
	  const oa::Time pnow = cfg.attrs ? tick(w) : 0;
	  in.owner = "nfs";
	  in.now = fsio_attr::rt(pnow);
	  /* the session's last write, its record's, as the reclone carried it */
	  if (auto t = w.rec_time.find(sname(w.xs[xi].to));
	      cfg.attrs && t != w.rec_time.end()) {
	    in.last_write = fsio_attr::rt(t->second);
	  }
	  const auto want_tags = design_tags(w, sname(w.xs[xi].to));
	  fsio::replace_out out;
	  cls_rgw_fsio_effects fx;
	  auto save = w.head;
	  if (auto v = check_manifest(w, w.xs[xi].to, "fenced finalize publish")) {
	    return v;
	  }
	  auto old = w.head_tok();
	  if (int r = m_replace_head(w.head, in, out, fx); r == -ECANCELED) {
	    w.head = save;
	    w.xs[xi].ex = EX_FF_TAGS;               // a tag write since:  read again
	    return std::nullopt;
	  } else if (r < 0) {
	    w.head = save;
	    return fmt::format("fenced finalize cannot publish {}:  {}",
			       sname(w.xs[xi].to), r);
	  }
	  apply_clones(w, fx, old);
	  auto s = sname(w.xs[xi].to);
	  w.head.exists = true;
	  w.head.manifest = tok_bl(s);
	  w.head.id_tag = fmt::format("t{}", w.next_tag++);
	  w.head.lineage_tag = fmt::format("l{}", w.next_tag++);
	  if (cfg.versioned) {
	    set_null_version(w, s);          // suspended:  the null version (§2.5a)
	  }
	  if (out.born_drained) {
	    auto rn = rname(in.r);
	    std::vector<std::string> v{rn};
	    if (!w.records[rn].empty()) {
	      v.push_back(w.records[rn]);
	    }
	    w.gcq.push_back(v);
	  }
	  if (out.drained) {
	    send_drains(w, {*out.drained});	// its `from`, §3.4
	  }
	  w.xs[xi].ex = EX_IDLE;
	  if (++w.published[s] > 1) {
	    return fmt::format("{} published twice", s);
	  }
	  if (tok(w.head.tags) != w.xs[xi].tags) {
	    return fmt::format("{} published with tags '{}', its policy "
			       "evaluated with '{}'", s, tok(w.head.tags),
			       w.xs[xi].tags);
	  }
	  if (tok(w.head.tags) != want_tags) {
	    return fmt::format("{} published with tags '{}', not '{}'", s,
			       tok(w.head.tags), want_tags);
	  }
	  return attr_publish(w, w.xs[xi].to, pnow);
	}});
    return;
  }
  /* grace (§4.3):  rgw_fsio_op_timeout after presumption;  after it a
   * presumed-dead incarnation can do nothing more */
  for (auto inc : dead) {
    if (w0.graced.count(inc)) continue;
    acts.push_back({fmt::format("expirer grace {}", inc),
	[inc, xi](World& w) -> std::optional<std::string> {
	  w.graced.insert(inc);
	  return std::nullopt;
	}});
  }
  /* FSIO invariant 18:  one past its grace is declared dead in time (its
   * window's end, or a successor's start), not one that rearmed;  with
   * reclaim windows modelled, only where a ready shadow of its waits for
   * that.  Without, its window's end (DECISIONS 2026-12-13 (B)), which
   * every dead incarnation gets:  its held access and its fences go (R6's
   * grace, (g-a);  recovery core 1.6, P7), and from then its hints (P8) */
  /* recovery core 1.1:  replaced on its node, it is declared dead at once,
   * its window running from then:  a zombie acts on, its state the pass's */
  for (auto inc : dead) {
    if (xi != 0 || cfg.reclaim_windows || declared(w0, inc) ||
	std::none_of(w0.gws.begin(), w0.gws.end(), [inc](const Gw& g) {
	  return g.inc == inc && !g.rearmed_from;
	}) ||
	std::any_of(w0.gws.begin(), w0.gws.end(), [inc](const Gw& g) {
	  return g.rearmed_from == inc;
	})) {
      continue;
    }
    acts.push_back({fmt::format("gw{} is replaced:  declared dead", inc),
	[inc](World& w) -> std::optional<std::string> {
	  w.replaced.insert(inc);
	  return std::nullopt;
	}});
  }
  for (auto inc : dead) {
    if (xi != 0 || !w0.graced.count(inc) || w0.windows_over.contains(inc) ||
	(cfg.reclaim_windows && declared(w0, inc)) ||
	std::any_of(w0.gws.begin(), w0.gws.end(), [inc](const Gw& g) {
	  return g.rearmed_from == inc;
	})) {
      continue;
    }
    if (cfg.reclaim_windows) {
      const auto o = w0.head.opens.find(inc);
      if (!w0.head.hdr || o == w0.head.opens.end()) {
	continue;
      }
      const auto ocs = inc_chunk_sets(o->second);
      const bool waits = std::any_of(
	w0.head.hdr->chunk_sets.begin(), w0.head.hdr->chunk_sets.end(),
	[&ocs](const auto& e) {
	  const auto c = ocs.find(e.id);
	  return e.state == state::READY && c != ocs.end() && c->second.writers;
	});
      if (!waits) {
	continue;
      }
    }
    acts.push_back({fmt::format("expirer declares {} dead", inc),
	[inc](World& w) -> std::optional<std::string> {
	  w.windows_over.insert(inc);
	  if (cfg.reclaim_windows) {
	    return std::nullopt;
	  }
	  fsio::expired_t e;
	  e.add(inc);
	  fsio::expire_out eo;
	  cls_rgw_fsio_effects fx;
	  if (int r = fsio::expire(w.head, {RECOVERER, 1}, e, std::nullopt,
				   eo, fx, true); r < 0) {
	    return fmt::format("the window's end of {} returned {}", inc, r);
	  }
	  apply_remove_head(w, fx);
	  return std::nullopt;
	}});
  }
  dead = takeable(w0, std::move(dead));
  /* the pass (§4.3):  only a dead incarnation's hint leads the expirer to
   * the head;  everything below is the pass's work */
  if (!head_reached(w0, dead)) {
    return;
  }
  MarkPass mark{acts, acts.size()};
  /* reader expiry, and the drains it causes */
  bool has_dead_opens = false;
  for (auto inc : dead) {
    auto i = w0.head.opens.find(inc);
    if (i != w0.head.opens.end()) {
      for (auto& [cs, c] : inc_chunk_sets(i->second)) {
	if (c.readers) has_dead_opens = true;
	/* §3.8:  and its writers that never constructed */
	if (c.writers && !on_shadow(w0, cs)) has_dead_opens = true;
      }
    }
  }
  bool has_drained = false;
  if (w0.head.hdr) {
    for (auto& e : w0.head.hdr->chunk_sets) {
      if (e.drained) has_drained = true;
    }
  }
  if (has_dead_opens || has_drained) {
    acts.push_back({"expirer expire",
	[dead, xi](World& w) -> std::optional<std::string> {
	  fsio::expire_out out;
	  cls_rgw_fsio_effects fx;
	  m_expire(w.head, xh(w.xs[xi].inc), expirable(w, dead), std::nullopt, out,
		 fx);
	  std::vector<fid_t> all = out.drained;
	  if (w.head.hdr) {
	    for (auto& e : w.head.hdr->chunk_sets) {
	      if (e.drained && std::find(all.begin(), all.end(), e.id) ==
		  all.end()) {
		all.push_back(e.id);
	      }
	    }
	  }
	  for (size_t k = 0; k < all.size(); ++k) {
	    const auto id = all[k];
	    const auto* e = w.head.hdr ? w.head.hdr->find(id) : nullptr;
	    if (!e) continue;
	    if (e->manifest_at == at::SHADOW) {
	      if (auto v = check_manifest(w, id, "expirer drain")) {
		return v;
	      }
	    }
	    w.gcq.push_back(drain_objects(w, *e));
	    cls_rgw_fsio_effects f2;
	    std::optional<fid_t> next;
	    m_forget(w.head, id, f2, &next);
	    fx.remove_head |= f2.remove_head;
	    if (next) {
	      all.push_back(*next);          // §3.4:  the drain it let happen
	    }
	  }
	  apply_remove_head(w, fx);
	  return std::nullopt;
	}});
  }
  /* dead incarnations' publish hints on the head (§4.3 step 1) */
  for (const auto& h : w0.hints) {
    if (h.kind != HintKind::PUBLISH || h.target != HintTarget::HEAD ||
	!dead.count(h.incarnation)) {
      continue;
    }
    {
      auto r = *h.r;
      acts.push_back({fmt::format("expirer hint {}", rname(r)),
	  [h, r, dead, xi](World& w) -> std::optional<std::string> {
	    /* §4.3 step 1:  fsio_expire first, taking over the dead
	     * incarnation's publishes in flight, then the head, then the
	     * hint */
	    {
	      fsio::expire_out out;
	      cls_rgw_fsio_effects fx;
	      m_expire(w.head, xh(w.xs[xi].inc), expirable(w, dead), std::nullopt, out,
		 fx);
	      apply_remove_head(w, fx);
	    }
	    w.hints.erase(h);
	    if (w.head.hdr) {
	      for (auto& e : w.head.hdr->chunk_sets) {
		if (e.clone && *e.clone == r) {
		  return std::nullopt;
		}
	      }
	    }
	    auto rn = rname(r);
	    if (w.storage.count(rn)) {
	      std::vector<std::string> v{rn};
	      if (!w.records[rn].empty()) v.push_back(w.records[rn]);
	      w.gcq.push_back(v);
	    }
	    return std::nullopt;
	  }});
    }
  }
  if (!w0.head.hdr) {
    return;
  }
  for (const auto& e : w0.head.hdr->chunk_sets) {
    auto b = w0.head.bound(e.id);
    bool live_writer = false;
    for (auto& [inc, o] : w0.head.opens) {
      auto ocs = inc_chunk_sets(o);
      auto c = ocs.find(e.id);
      if (c != ocs.end() && c->second.writers && !dead.count(inc)) {
	live_writer = true;
      }
    }
    /* abandoned construction (§3.8):  its constructor presumed dead and
     * its grace elapsed, so no resent call of its can recreate the shadow
     * (Z22);  writers moved into it do not keep it (A29) */
    const auto ctor = e.shadow ? e.shadow->constructor.incarnation : 0;
    if (e.state == state::CONSTRUCTING && dead.count(ctor) &&
	(w0.graced.count(ctor) ||
	 FSIO_SKIP_CHECK(Z22_ABANDON_WAITS_FOR_GRACE))) {
      auto id = e.id;
      acts.push_back({fmt::format("expirer abandon {}", sname(id)),
	  [id, dead, xi](World& w) -> std::optional<std::string> {
	    w.gcq.push_back({sname(id)});
	    fsio::expire_out out;
	    cls_rgw_fsio_effects fx;
	    const auto before = w.head;
	    m_expire(w.head, xh(w.xs[xi].inc), expirable(w, dead), id, out, fx);
	    attr_abandon(w, before, id);
	    /* a deferred shadow's parent, nothing else holding it */
	    for (size_t k = 0; k < out.drained.size(); ++k) {
	      const auto* e = w.head.hdr ? w.head.hdr->find(out.drained[k])
					 : nullptr;
	      if (!e) {
		continue;
	      }
	      w.gcq.push_back(drain_objects(w, *e));
	      cls_rgw_fsio_effects f2;
	      std::optional<fid_t> next;
	      m_forget(w.head, out.drained[k], f2, &next);
	      fx.remove_head |= f2.remove_head;
	      if (next) {
		out.drained.push_back(*next);
	      }
	    }
	    apply_remove_head(w, fx);
	    return std::nullopt;
	  }});
    }
    /* fenced finalize (§3.7);  a ready shadow once its writers are
     * declared dead (invariant 18) */
    bool ff = (e.state == state::READY && b.writers && !live_writer &&
	       (writers_declared(w0, e.id) ||
		FSIO_SKIP_CHECK(READY_WAITS_FOR_DECLARED))) ||
      (e.state == state::PUBLISHING && e.publishing &&
       (dead.count(e.publishing->publisher.incarnation) ||
	e.publishing->publisher.incarnation == w0.xs[xi].inc));
    if (ff && !w0.head.hdr->fenced_finalizes.size() && !cfg.versioned) {
      auto from = e.id;
      const bool ready = e.state == state::READY;
      acts.push_back({fmt::format("expirer decide-finalize {}", sname(from)),
	  [from, ready, xi](World& w) -> std::optional<std::string> {
	    w.xs[xi].ex = EX_FF_DECIDED;
	    w.xs[xi].from = from;
	    if (ready) {
	      return decide_ready(w, xi, from);
	    }
	    if (cfg.rearm) {
	      w.xs[xi].omitted = w.dead();
	    }
	    return std::nullopt;
	  }});
    }
  }
  /* a recorded finalize whose finalizer died:  resumed by takeover (§3.7);
   * versioned buckets resume in expirer_actions_v */
  for (const auto& ff : w0.head.hdr->fenced_finalizes) {
    if (cfg.versioned) {
      break;
    }
    auto from = ff.from;
    acts.push_back({fmt::format("expirer resume-finalize {}", sname(from)),
	[from, dead, xi](World& w) -> std::optional<std::string> {
	  return start_finalize(w, xi, from, dead);
	}});
  }
}

/* design §2.2 (DECISIONS 2026-12-08):  the key's last version removed,
 * RGW's clear_olh() (or, on a head never made an OLH, its removal):
 * fsio_olh_clear strips a head holding FSIO state to tracking-only, or
 * removes it.  A delete marker is a version (the model never removes
 * one);  a publish's version not yet linked has its pending OLH entry,
 * which the clear's guard waits for */
void clear_olh(World& w)
{
  if (!w.head.exists || (!w.head.id_tag.empty() && !w.head.olh) ||
      w.marker_epoch != 0) {
    return;
  }
  for (const auto& [i, v] : w.versions) {
    if (v.ih.exists && !v.ih.id_tag.empty()) {
      return;
    }
  }
  if (fsio::olh_clear_strips(w.head)) {
    w.head.olh = false;
    w.head.olh_removed = false;
    w.head.olh_instance.clear();
    w.head.id_tag.clear();
  } else {
    w.head = cls_rgw_fsio_head{};
  }
  /* bucket_index_clear_olh():  the next link starts a new OLH entry, which
   * any epoch makes current (F6) */
  w.olh_cur.clear();
  w.olh_epoch = 0;
}

/* a versioned bucket's S3:  a PUT makes a new version, a DELETE a delete
 * marker, DELETE ?versionId= removes one (§2.5) */
/* §2.5a:  the null version removed from the head object (DELETE
 * ?versionId=null, or a suspended bucket's DELETE):  the remove-null mode */
void remove_null(World& w)
{
  auto vi = w.versions.find("null");
  if (vi == w.versions.end()) {
    return;
  }
  /* §2.5, (b') (DECISIONS 2026-12-08):  its attributes stay on its leaf
   * clone, the null version's sibling, for the sessions it is the parent
   * of */
  if (cfg.vattrs && !vi->second.lineage.empty()) {
    w.sibs[vi->second.lineage] = vi->second.ih.attrs;
  }
  auto old = w.head_tok();
  fsio::replace_in in;
  in.mode = fsio::replace_mode::REMOVE_NULL;
  in.r = fid_t{w.next_r++, 0};
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  m_replace_head(w.head, in, out, fx);
  apply_clones(w, fx, old);
  if (!out.keep_tail) {
    w.gcq.push_back({vi->second.tail});
  }
  w.head.id_tag.clear();                 // the OLH stays, without content
  w.head.manifest.clear();
  w.versions.erase(vi);
  /* the oracle's null version goes too, as an instance version's does
   * (2026-12-08:  left, the oracle kept it current, and a session built
   * from it unreplaced) */
  if (oracle_on(w)) {
    if (auto o = w.oversion.find("null"); o != w.oversion.end()) {
      oa::apply(w.oattrs, oa::RemoveVersion{o->second});
      w.oversion.erase(o);
    }
  }
  clear_olh(w);
  if (w.olh_cur == "null") {
    relink(w);
  }
}

/* a versioned bucket's S3:  enabled, a PUT makes a new version and a
 * DELETE a delete marker;  suspended, both act on the null version, in
 * place (§2.5a);  DELETE ?versionId= removes one;  versioning may be
 * suspended and enabled again */
void s3_actions_v(const World& w0, std::vector<Action>& acts)
{
  if (w0.s3_budget <= 0) {
    return;
  }
  if (!w0.suspended) {
    acts.push_back({"s3 put",
	[](World& w) -> std::optional<std::string> {
	  --w.s3_budget;
	  if (!begin_olh(w)) {
	    return std::nullopt;             // the link fails
	  }
	  auto inst = fmt::format("I{}", w.next_i++);
	  auto c = fmt::format("C{}", w.next_c++);
	  w.storage.insert(c);
	  Version v;
	  v.ih.exists = true;
	  v.ih.id_tag = fmt::format("i{}", w.next_tag++);
	  v.ih.manifest = tok_bl(c);
	  v.tail = c;
	  v.epoch = w.next_epoch++;
	  v.lineage = fmt::format("l{}", w.next_tag++);
	  if (cfg.vattrs) {
	    v.ih.attrs.identity = cls_rgw_fsio_identity{0, 0, 0100644};
	  }
	  if (oracle_on(w)) {
	    /* the oracle's S3 PUT, its attributes RGW's write */
	    oa::apply(w.oattrs, oa::S3Put{"s3", s3_request_v(w), tick(w),
					  v.epoch});
	    v.ih.attrs = fsio_attr::to_core(w.oattrs.head);
	    w.oversion[inst] = "v" + std::to_string(w.oattrs.next_version - 1);
	  }
	  w.versions[inst] = v;
	  w.olh_cur = inst;
	  w.olh_epoch = v.epoch;
	  return std::nullopt;
	}});
  } else {
    acts.push_back({"s3 put (suspended)",
	[](World& w) -> std::optional<std::string> {
	  /* overwrites the null version on the head:  a supersede */
	  --w.s3_budget;
	  auto c = fmt::format("C{}", w.next_c++);
	  w.storage.insert(c);
	  auto old = w.versions.count("null") ? w.head_tok() : std::string{};
	  fsio::replace_in in;
	  in.mode = fsio::replace_mode::SUPERSEDE;
	  in.r = fid_t{w.next_r++, 0};
	  fsio::replace_out out;
	  cls_rgw_fsio_effects fx;
	  m_replace_head(w.head, in, out, fx);
	  apply_clones(w, fx, old);
	  if (!out.keep_tail && !old.empty()) {
	    w.gcq.push_back({old});
	  }
	  w.head.exists = true;
	  w.head.manifest = tok_bl(c);
	  w.head.id_tag = fmt::format("t{}", w.next_tag++);
	  w.head.lineage_tag = fmt::format("l{}", w.next_tag++);
	  set_null_version(w, c);
	  return std::nullopt;
	}});
  }
  acts.push_back({w0.suspended ? "s3 delete (suspended)" : "s3 delete",
      [](World& w) -> std::optional<std::string> {
	--w.s3_budget;
	if (w.suspended) {
	  remove_null(w);                    // the null version goes too
	} else if (!begin_olh(w)) {
	  return std::nullopt;               // the link fails
	}
	w.olh_cur.clear();                   // a delete marker
	w.olh_epoch = w.next_epoch++;
	w.marker_epoch = w.olh_epoch;
	if (w.suspended) {
	  w.ooff = true;
	} else if (oracle_on(w)) {
	  oa::apply(w.oattrs, oa::S3Delete{tick(w), w.olh_epoch});
	}
	return std::nullopt;
      }});
  acts.push_back({w0.suspended ? "s3 enable-versioning" : "s3 suspend-versioning",
      [](World& w) -> std::optional<std::string> {
	--w.s3_budget;
	w.suspended = !w.suspended;
	w.ooff = true;			// the oracle does not model suspension
	return std::nullopt;
      }});
  for (const auto& [i, v] : w0.versions) {
    if (!v.ih.exists || v.ih.id_tag.empty()) {
      continue;
    }
    auto inst = i;
    acts.push_back({fmt::format("s3 delete-version {}", inst),
	[inst](World& w) -> std::optional<std::string> {
	  --w.s3_budget;
	  if (inst == "null") {
	    remove_null(w);
	    return std::nullopt;
	  }
	  auto& v = w.versions.at(inst);
	  /* §2.5:  its attributes stay on the sibling for the sessions it is
	   * the parent of */
	  if (cfg.vattrs) {
	    w.sibs[v.lineage] = v.ih.attrs;
	  }
	  fsio::remove_out out;
	  cls_rgw_fsio_effects fx;
	  fid_t r{w.next_r++, 0};
	  m_remove_version(inst, v.ih, r, out, fx);
	  if (out.keep_tail) {
	    w.storage.insert(fmt::format("B{}", r.counter));   // the sibling
	  } else {
	    w.gcq.push_back({v.tail});
	  }
	  if (!v.ih.exists) {
	    w.versions.erase(inst);
	  }
	  if (w.olh_cur == inst) {
	    relink(w);
	  }
	  if (oracle_on(w)) {
	    if (auto o = w.oversion.find(inst); o != w.oversion.end()) {
	      oa::apply(w.oattrs, oa::RemoveVersion{o->second});
	      w.oversion.erase(o);
	    }
	  }
	  clear_olh(w);
	  return std::nullopt;
	}});
    if (inst == "null") {
      continue;                  // the null version's rewrite is the head's
    }
    /* §2.5, Y6, A13:  rewritten in place, the version stays;  under an
     * open count its old content is deferred, else collected */
    acts.push_back({fmt::format("s3 rewrite-version {}", inst),
	[inst](World& w) -> std::optional<std::string> {
	  --w.s3_budget;
	  auto& v = w.versions.at(inst);
	  /* RGW's write of the new content keeps the attributes, FSIO's
	   * records split out of them (§2.6, fsio_split_attrs());  the CLS
	   * keeps a displacement tag, as it keeps the open count (stage 3) */
	  const auto attrs = v.ih.attrs;
	  const auto displaced_by = v.ih.displaced_by;
	  fsio::remove_out out;
	  cls_rgw_fsio_effects fx;
	  fid_t r{w.next_r++, 0};
	  m_rewrite_version(inst, v.ih, r, out, fx);
	  v.ih.attrs = attrs;
	  v.ih.displaced_by = FSIO_SKIP_CHECK(V_REWRITE_KEEPS_DISPLACED) ?
	    std::nullopt : displaced_by;
	  if (out.keep_tail) {
	    w.storage.insert(fmt::format("B{}", r.counter));   // the sibling
	  } else {
	    w.gcq.push_back({v.tail});
	  }
	  /* the same data in new storage */
	  auto c = fmt::format("C{}", w.next_c++);
	  w.storage.insert(c);
	  w.same_data[c] = w.data(v.tail);
	  v.tail = c;
	  v.ih.manifest = tok_bl(c);
	  v.ih.id_tag = fmt::format("t{}", w.next_tag++);
	  return std::nullopt;
	}});
  }
  /* item 7 (stage 3):  S3's tagging write on a version, routed:  a live
   * publish displacing it is no conflict, the write landing on the
   * displaced version as one racing a PUT does, its tag kept, the new
   * version keeping what it inherited (invariants 9, 14;  DECISIONS
   * 2026-12-22);  a dead publish's tag removed;  the version's tags set
   * and a new ID tag (fsio_s3_setattrs, modelled at the protocol) */
  if (cfg.vattrs) {
    for (const auto& [i, v] : w0.versions) {
      if (!v.ih.exists || v.ih.id_tag.empty() || v.unlinked ||
	  is_null_inst(i)) {
	continue;
      }
      auto inst = i;
      acts.push_back({fmt::format("s3 tag-version {}", inst),
	  [inst](World& w) -> std::optional<std::string> {
	    --w.s3_budget;
	    auto& v = w.versions.at(inst);
	    if (v.ih.displaced_by && !live_tag(w, *v.ih.displaced_by) &&
		!FSIO_SKIP_CHECK(V_STALE_TAG_CLEARED)) {
	      v.ih.displaced_by.reset();
	    }
	    const auto t = fmt::format("s{}", w.next_tag++);
	    v.ih.attrs.tags.clear();
	    v.ih.attrs.tags.append(t);
	    v.ih.id_tag = fmt::format("i{}", w.next_tag++);
	    if (oracle_on(w)) {
	      if (auto o = w.oversion.find(inst); o != w.oversion.end()) {
		oa::apply(w.oattrs, oa::S3Tagging{t, o->second});
	      }
	    }
	    return std::nullopt;
	  }});
    }
  }
  acts.push_back({"s3 stop",
      [](World& w) -> std::optional<std::string> {
	w.s3_budget = 0;
	return std::nullopt;
      }});
}

/* versioned fenced finalize, after the call:  adopt `to`'s recorded claim */
void adopt_to(World& w, size_t xi, const fid_t& to)
{
  const auto* t = w.head.hdr->find(to);
  attr_finalize(w, w.xs[xi].from, to);	// `to` continues `from`'s session
  w.xs[xi].to = to;
  w.xs[xi].inst = t->publishing->instance;
  w.xs[xi].token = t->publishing->token;
  w.xs[xi].ex = VF_RECLONE;
}

/* the expirer in a versioned bucket:  the OLH as unversioned (reader
 * expiry, abandoned constructions), each version's open count (§2.5),
 * a dead publisher resolved by its claim (§4.2), the versioned fenced
 * finalize run as §4.2's sequence for `to` (§3.7), and §4.3's rule for
 * a dead gateway's publish hints, applied to instance-head hints as
 * written (W9) */
void expirer_actions_v(const World& w0, std::vector<Action>& acts,
		       size_t xi)
{
  if (w0.dead().empty()) {
    return;
  }
  auto dead = takeable(w0, w0.dead());	// grace and the declaring are the
					// base actions'
  if (w0.xs[xi].ex >= VF_DECIDED) {
    if (w0.xs[xi].crashes > 0) {
      acts.push_back({"expirer crash",
	  [xi](World& w) -> std::optional<std::string> {
	    ++w.xs[xi].inc;
	    --w.xs[xi].crashes;
	    w.xs[xi].ex = EX_IDLE;
	    return std::nullopt;
	  }, true});
    }
    switch (w0.xs[xi].ex) {
    case VF_DECIDED:
      /* §3.7 step 1, versioned:  a publish hint on the instance head under
       * the finalizer's own incarnation, then the claim (V3) */
      acts.push_back({fmt::format("expirer publish-hint for {}",
				  sname(w0.xs[xi].from)),
	  [xi](World& w) -> std::optional<std::string> {
	    w.xs[xi].inst = fmt::format("I{}", w.next_i++);
	    w.xs[xi].token = fmt::format("k{}", w.next_tag++);
	    if (!FSIO_SKIP_CHECK(V3_FINALIZER_HINTS_PLACEHOLDER)) {
	      w.hints.insert(publish_ih(w.xs[xi].inst, xh(w.xs[xi].inc)));
	    }
	    w.xs[xi].ex = VF_PLACE;
	    return std::nullopt;
	  }});
      break;
    case VF_PLACE:
      acts.push_back({fmt::format("expirer placeholder {}", w0.xs[xi].inst),
	  [xi](World& w) -> std::optional<std::string> {
	    Version v;
	    v.ih.exists = true;
	    v.claim = w.xs[xi].token;
	    w.versions.emplace(w.xs[xi].inst, v);
	    w.xs[xi].ex = VF_CALL;
	    return std::nullopt;
	  }});
      break;
    case VF_CALL:
      acts.push_back({fmt::format("expirer fenced-finalize {}",
				  sname(w0.xs[xi].from)),
	  [xi](World& w) -> std::optional<std::string> {
	    fid_t to;
	    /* stage 3:  the publisher's tag, which its publishing fields name
	     * until the finalize replaces them;  read before the call */
	    std::optional<std::pair<std::string, std::string>> tag;
	    if (const auto* e = w.head.hdr ? w.head.hdr->find(w.xs[xi].from) : nullptr;
		cfg.vattrs && e && e->publishing) {
	      tag.emplace(e->publishing->displaced.value_or(""),
			  e->publishing->token);
	    }
	    if (tag && FSIO_SKIP_CHECK(V_EXPIRER_UNDISPLACES_AFTER_FINALIZE)) {
	      undisplace(w, tag->first, tag->second);
	      tag.reset();
	    }
	    fsio::publish_intent intent{w.xs[xi].inst, w.xs[xi].token, w.next_epoch};
	    if (m_fenced_finalize(w.head, xh(w.xs[xi].inc), w.xs[xi].from, w.dead(), to,
				      &intent, w.xs[xi].aborted) < 0) {
	      auto vi = w.versions.find(w.xs[xi].inst);
	      if (vi != w.versions.end() && vi->second.claim == w.xs[xi].token) {
		w.versions.erase(vi);        // its own placeholder
	      }
	      w.hints.erase(publish_ih(w.xs[xi].inst, xh(w.xs[xi].inc)));
	      w.xs[xi].ex = EX_IDLE;
	      return std::nullopt;
	    }
	    /* the finalize replaced the fields, its claim aborted first (V1):
	     * the publisher is dead, and its tag cleared so routed S3
	     * writers, which do not find it dead, need not wait on it (a
	     * change from NFS would remove it, DECISIONS 2026-12-06).  Not
	     * before:  a finalize that returns CONFLICT leaves a publisher
	     * that can still link, its tag holding */
	    if (tag) {
	      undisplace(w, tag->first, tag->second);
	    }
	    ++w.next_epoch;
	    adopt_to(w, xi, to);
	    return std::nullopt;
	  }});
      break;
    case VF_RECLONE:
      acts.push_back({fmt::format("expirer reclone {}", sname(w0.xs[xi].to)),
	  [xi](World& w) -> std::optional<std::string> {
	    auto from = w.head.hdr ? [&]() -> std::optional<fid_t> {
	      for (const auto& ff : w.head.hdr->fenced_finalizes) {
		if (ff.to == w.xs[xi].to) return ff.from;
	      }
	      return std::nullopt;
	    }() : std::nullopt;
	    if (!from) {
	      w.xs[xi].ex = EX_IDLE;
	      return std::nullopt;
	    }
	    w.xs[xi].from = *from;
	    if (auto v = check_manifest(w, *from, "fenced finalize")) {
	      return v;
	    }
	    auto fs = sname(*from), ts = sname(w.xs[xi].to);
	    if (!w.storage.count(fs)) {
	      return fmt::format("fenced finalize:  {} already collected", fs);
	    }
	    if (w.published.count(fs)) {
	      return fmt::format("fenced finalize of {}, already published", fs);
	    }
	    w.fenced.insert(fs);
	    w.storage.insert(ts);
	    w.acked[ts] = w.acked[fs];
	    if (w.data_acked.count(fs)) {
	      w.data_acked.insert(ts);
	    }
	    w.base[ts] = w.base[fs];
	    w.pms[ts] = w.pms[fs];
	    if (auto t = w.rec_time.find(fs); t != w.rec_time.end()) {
	      w.rec_time[ts] = t->second;	// the record, as recloned
	    }
	    w.recloned[ts] = fs;
	    w.xs[xi].ex = VF_WRITE;
	    return std::nullopt;
	  }});
      break;
    case VF_WRITE:
      acts.push_back({fmt::format("expirer instance-write {}", w0.xs[xi].inst),
	  [xi](World& w) -> std::optional<std::string> {
	    auto vi = w.versions.find(w.xs[xi].inst);
	    if (vi == w.versions.end() || vi->second.claim != w.xs[xi].token) {
	      w.xs[xi].ex = EX_IDLE;
	      return std::nullopt;
	    }
	    const auto* t = w.head.hdr ? w.head.hdr->find(w.xs[xi].to) : nullptr;
	    auto ts = sname(w.xs[xi].to);
	    Version v;
	    v.ih.exists = true;
	    v.ih.id_tag = fmt::format("i{}", w.next_tag++);
	    v.ih.manifest = tok_bl(ts);
	    v.tail = ts;
	    v.epoch = t && t->publishing ? t->publishing->olh_epoch : 0;
	    v.lineage = fmt::format("l{}", w.next_tag++);
	    if (cfg.vattrs) {
	      /* §3.7:  the finalize publishes with step 3a's computation,
	       * untagged:  the dead publisher's tag the expirer's to clear */
	      w.xs[xi].now = tick(w);
	      const auto d = displaced_now(w);
	      v.ih.attrs = publish_attrs(w, w.xs[xi].to, d, olh_expect(w), w.xs[xi].now);
	      attr_publish_attrs_v(w, w.xs[xi].to, d, olh_expect(w), w.xs[xi].now);
	    }
	    v.unlinked = true;
	    vi->second = v;
	    if (FSIO_SKIP_CHECK(Z6_INSTANCE_WRITE_DROPS_CLAIM)) {
	      vi->second.claim = w.xs[xi].token;     // written back (§3, Z6)
	    }
	    if (++w.published[ts] > 1) {
	      return fmt::format("{} linked as a version twice", ts);
	    }
	    w.xs[xi].ex = VF_LINK;
	    return std::nullopt;
	  }});
      break;
    case VF_LINK:
      acts.push_back({fmt::format("expirer link {}", w0.xs[xi].inst),
	  [xi](World& w) -> std::optional<std::string> {
	    /* set_olh() of a version removed since its write fails;  the
	     * publish goes on */
	    auto vi = w.versions.find(w.xs[xi].inst);
	    const uint64_t epoch = vi != w.versions.end() ? vi->second.epoch : 0;
	    /* stage 3:  going current, its attributes against the version
	     * current at its link, as a retarget computes them (DECISIONS
	     * 2026-12-06) */
	    if (cfg.vattrs && vi != w.versions.end() &&
		!vi->second.ih.id_tag.empty() && epoch > w.olh_epoch &&
		w.oattrs.sessions.count(osid(w, w.xs[xi].to)) &&
		!FSIO_SKIP_CHECK(V_EXPIRER_COMPLETES_RETARGET)) {
	      const auto d = displaced_now(w);
	      vi->second.ih.attrs = publish_attrs(w, w.xs[xi].to, d, olh_expect(w),
						  w.xs[xi].now);
	      attr_publish_attrs_v(w, w.xs[xi].to, d, olh_expect(w), w.xs[xi].now);
	    }
	    if (vi != w.versions.end()) {
	      vi->second.unlinked = false;
	    }
	    bool current = false;
	    if (vi != w.versions.end() && !vi->second.ih.id_tag.empty() &&
		vi->second.epoch > w.olh_epoch && begin_olh(w)) {
	      w.olh_cur = w.xs[xi].inst;
	      w.olh_epoch = vi->second.epoch;
	      current = true;
	    }
	    w.xs[xi].ex = VF_PUBLISH;
	    /* a resumed finalize links again what it linked before its
	     * crash:  published once */
	    if (cfg.vattrs && vi != w.versions.end() &&
		w.oattrs.sessions.count(osid(w, w.xs[xi].to))) {
	      return attr_publish_v(w, w.xs[xi].to, w.xs[xi].inst, epoch, w.xs[xi].now,
				    "the expirer's finalize", current);
	    }
	    return std::nullopt;
	  }});
      break;
    case VF_PUBLISH:
      acts.push_back({fmt::format("expirer publish {}", sname(w0.xs[xi].to)),
	  [xi](World& w) -> std::optional<std::string> {
	    fsio::replace_in in;
	    in.mode = fsio::replace_mode::PUBLISH;
	    in.versioned = true;
	    in.caller = xh(w.xs[xi].inc);
	    in.shadow = w.xs[xi].to;
	    fsio::replace_out out;
	    cls_rgw_fsio_effects fx;
	    auto save = w.head;
	    if (int r = m_replace_head(w.head, in, out, fx); r < 0) {
	      w.head = save;
	      return fmt::format("fenced finalize cannot publish {}:  {}",
				 sname(w.xs[xi].to), r);
	    }
	    apply_remove_head(w, fx);
	    if (out.drained) {
	      send_drains(w, {*out.drained});	// its `from`, §3.4
	    }
	    w.hints.erase(publish_ih(w.xs[xi].inst, xh(w.xs[xi].inc)));   // its own (V3)
	    w.xs[xi].ex = EX_IDLE;
	    return std::nullopt;
	  }});
      break;
    default:
      break;
    }
    return;
  }
  expirer_actions(w0, acts, xi);
  if (w0.xs[xi].ex != EX_IDLE) {
    return;
  }
  /* a dead incarnation's open hints on instance heads (§4.3):
   * ocnt_expire, the drain's send, and the hint dropped once the open
   * count no longer holds the incarnation */
  for (const auto& h : w0.hints) {
    if (h.kind != HintKind::OPEN ||
	h.target != HintTarget::INSTANCE_HEAD || !dead.count(h.incarnation)) {
      continue;
    }
    acts.push_back({fmt::format("expirer ocnt {} for {}", h.instance,
				h.incarnation),
	[h, dead, xi](World& w) -> std::optional<std::string> {
	  auto vi = w.versions.find(h.instance);
	  if (vi != w.versions.end() && vi->second.ih.ocnt) {
	    fsio::ocnt_drain d;
	    m_ocnt_expire(vi->first, vi->second.ih, dead, d);
	    if (vi->second.ih.ocnt && vi->second.ih.ocnt->holders.empty()) {
	      ocnt_send(w, h.instance);
	    }
	  }
	  vi = w.versions.find(h.instance);
	  const bool live_claim = vi != w.versions.end() &&
	    vi->second.placeholder() && *vi->second.claim != "aborted" &&
	    !FSIO_SKIP_CHECK(H3_HINT_WAITS_FOR_LIVE_CLAIM);
	  if (!live_claim &&            // a publish may still set it (H3b)
	      (vi == w.versions.end() || !vi->second.ih.ocnt ||
	       !ocnt_holds(*vi->second.ih.ocnt, h.incarnation)) &&
	      (hints_may_go(w, h.incarnation) ||
	       FSIO_SKIP_CHECK(H2_HINT_DROPPED_AFTER_GRACE))) {
	    w.hints.erase(h);              // after its window (H2, P8)
	  }
	  return std::nullopt;
	}});
  }
  /* a dead incarnation's publish hints on instance heads (§4.3, W9):
   * keep while a chunk-set entry names the instance;  never collect a
   * written version;  delete a placeholder once its incarnation holds no
   * writer open.  `drop` removes the hint from wherever it is kept:  a
   * gateway's, or a finalizer's own (V3) */
  auto hint_rule = [dead, xi](World& w, const std::string& inst, uint64_t owner,
			  const std::function<void(World&)>& drop) {
    {
      fsio::expire_out out;
      cls_rgw_fsio_effects fx;
      m_expire(w.head, xh(w.xs[xi].inc), expirable(w, dead), std::nullopt, out,
		 fx);
      apply_remove_head(w, fx);
    }
    if (w.head.hdr) {
      for (const auto& e : w.head.hdr->chunk_sets) {
	if ((e.instance && *e.instance == inst) ||
	    (e.publishing && e.publishing->instance == inst)) {
	  return;                          // 1. the claim resolution's
	}
      }
    }
    /* recovery core 1.6, P8:  a listing that led to nothing is kept to
     * its incarnation's window's end:  what it was made for may still be
     * on its way */
    const bool graced = hints_may_go(w, owner) ||
      FSIO_SKIP_CHECK(V4_HINT_WAITS_FOR_GRACE);
    /* 4., 5.:  the open hints the publisher wrote for its readers
     * (§4.2 step 3) cover nothing once the claim is aborted (H3d, H3e) */
    auto drop_presence = [&inst, xi](World& w) {
      if (FSIO_SKIP_CHECK(H3_PUBLISH_HINT_REMOVES_READER_HINTS)) {
	return;
      }
      std::erase_if(w.hints, [&inst](const Hint& p) {
	return p.kind == HintKind::OPEN &&
	  p.target == HintTarget::INSTANCE_HEAD && p.instance == inst;
      });
    };
    auto vi = w.versions.find(inst);
    if (vi == w.versions.end()) {
      if (graced) {
	drop_presence(w);
	drop(w);                           // 5., after grace (V4)
      }
      return;
    }
    if (!vi->second.claim || !decided_by_claim(vi->second)) {
      /* 2. written by the publish:  its ID tag (Z6), or no claim, live
       * or since removed (V5:  a removal clears the ID tag) */
      if (FSIO_SKIP_CHECK(W9_HINT_SPARES_WRITTEN_VERSION)) {
	w.gcq.push_back({vi->second.tail});   // as first written
      }
      drop(w);
      return;
    }
    if (vi->second.claim && *vi->second.claim != "aborted") {
      bool writer = false;
      auto o = w.head.opens.find(owner);
      if (o != w.head.opens.end()) {
	for (const auto& [cs, c] : inc_chunk_sets(o->second)) {
	  writer |= c.writers > 0;
	}
      }
      if (writer && !FSIO_SKIP_CHECK(W9_HINT_WAITS_FOR_WRITER)) {
	return;                            // 3.  a zombie could still leave
      }
    } else if (!graced) {
      return;                              // 4. waits for grace (V4)
    } else {
      drop_presence(w);                    // 4.
    }
    w.versions.erase(vi);                  // 3., 4.
    drop(w);
  };
  for (const auto& h : w0.hints) {
    if (h.kind != HintKind::PUBLISH ||
	h.target != HintTarget::INSTANCE_HEAD || !dead.count(h.incarnation)) {
      continue;
    }
    acts.push_back({fmt::format("expirer hint {} for {}", h.instance,
				h.incarnation),
	[h, hint_rule, xi](World& w) -> std::optional<std::string> {
	  hint_rule(w, h.instance, h.incarnation,
		    [h, xi](World& w) { w.hints.erase(h); });
	  return std::nullopt;
	}});
  }
  /* the pass's versioned work on the OLH head, reached by a hint (§4.3) */
  if (!head_reached(w0, dead)) {
    return;
  }
  MarkPass mark{acts, acts.size()};
  if (!w0.head.hdr) {
    return;
  }
  /* stage 3 (§4.2 step 6):  a dead publisher's displacement tag, on the
   * version its publishing fields record as `displaced`, cleared -- only
   * once the publisher can no longer link:  crashed, or a zombie the
   * lease stopped (graced).  Before, its link may still land with its
   * expectation holding, over a change the tag let through
   * (DECISIONS 2026-12-08, the validity fence) */
  auto stopped = [&w0](uint64_t inc) {
    if (w0.graced.count(inc)) {
      return true;
    }
    for (const auto& g : w0.gws) {
      if (g.inc == inc) {
	return !g.alive;
      }
    }
    return true;			// an expirer incarnation, crashed
  };
  for (const auto& e : w0.head.hdr->chunk_sets) {
    if (e.state != state::PUBLISHING || !e.publishing ||
	e.publishing->displaced.value_or("").empty() ||
	!dead.count(e.publishing->publisher.incarnation) ||
	!stopped(e.publishing->publisher.incarnation)) {
      continue;
    }
    const auto inst = e.publishing->displaced.value_or("");
    const auto token = e.publishing->token;
    auto vi = w0.versions.find(inst);
    if (vi == w0.versions.end() || vi->second.ih.displaced_by != token) {
      continue;
    }
    acts.push_back({fmt::format("expirer undisplace {}", inst),
	[inst, token, xi](World& w) -> std::optional<std::string> {
	  undisplace(w, inst, token);
	  return std::nullopt;
	}});
  }
  /* a recorded finalize whose finalizer died:  resumed by takeover */
  for (const auto& ff : w0.head.hdr->fenced_finalizes) {
    auto from = ff.from;
    const auto* t = w0.head.hdr->find(ff.to);
    /* its finalizer is `to`'s publisher (§3.7 step 1):  a live one's,
     * another expirer's, is left to it, as the call's takeover rule
     * (ERR_FSIO_BUSY) and the driver's resolve_own (passes()) leave it --
     * not its claim aborted first (DECISIONS 2026-12-12, two expirers) */
    const uint64_t finalizer = t && t->publishing ?
      t->publishing->publisher.incarnation : 0;
    if (finalizer && !dead.count(finalizer) &&
	finalizer != w0.xs[xi].inc) {
      continue;
    }
    const bool versioned = t && t->publishing &&
      !t->publishing->instance.empty();
    /* §3.7 step 4:  `to` never written:  its placeholder's claim aborted,
     * then a fresh claim through the takeover with an intent
     * (VF_DECIDED to VF_CALL);  written, the resume below completes it */
    if (versioned) {
      const auto inst = t->publishing->instance;
      const auto token = t->publishing->token;
      auto vi = w0.versions.find(inst);
      if (vi != w0.versions.end() && decided_by_claim(vi->second)) {
	if (*vi->second.claim == token) {
	  const auto displaced = t->publishing->displaced.value_or("");
	  acts.push_back({fmt::format("expirer abort {}", inst),
	      [inst, displaced, token, xi](World& w) -> std::optional<std::string> {
		w.versions.at(inst).claim = "aborted";
		undisplace(w, displaced, token);	// the dead publisher's tag
		return std::nullopt;
	      }});
	} else {
	  acts.push_back({fmt::format("expirer decide-finalize {}", sname(from)),
	      [from, inst, xi](World& w) -> std::optional<std::string> {
		w.xs[xi].ex = VF_DECIDED;
		w.xs[xi].from = from;
		w.xs[xi].aborted = inst;       // `to`'s claim, aborted
		return std::nullopt;
	      }});
	}
	continue;
      }
    }
    acts.push_back({fmt::format("expirer resume-finalize {}", sname(from)),
	[from, dead, versioned, xi](World& w) -> std::optional<std::string> {
	  if (!versioned) {
	    return start_finalize(w, xi, from, dead);   // a suspended bucket's
	  }
	  fid_t to;
	  if (m_fenced_finalize(w.head, xh(w.xs[xi].inc), from, dead, to) < 0) {
	    return std::nullopt;
	  }
	  w.xs[xi].from = from;
	  adopt_to(w, xi, to);
	  /* §3.7 step 4:  `to`'s claim resolved as §4.2 does before the
	   * finalize goes on:  written, it completes through set_olh();
	   * written then removed, it publishes */
	  auto vi = w.versions.find(w.xs[xi].inst);
	  if (FSIO_SKIP_CHECK(RESUME_RESOLVES_CLAIM)) {
	    return std::nullopt;
	  }
	  if (vi != w.versions.end() && !vi->second.ih.id_tag.empty() &&
	      !decided_by_claim(vi->second)) {
	    w.xs[xi].ex = VF_LINK;                  // the ID tag first (Z6)
	  } else if (vi == w.versions.end() ||
		     (!vi->second.claim && vi->second.ih.id_tag.empty())) {
	    w.xs[xi].ex = VF_PUBLISH;
	  }
	  return std::nullopt;
	}});
  }
  if (!w0.head.hdr->fenced_finalizes.empty()) {
    return;
  }
  /* a dead publisher, resolved by its claim first (§4.2);  a ready shadow
   * whose writers are all dead, finalized */
  for (const auto& e : w0.head.hdr->chunk_sets) {
    const auto b = w0.head.bound(e.id);
    bool live_writer = false;
    for (const auto& [inc, o] : w0.head.opens) {
      auto ocs = inc_chunk_sets(o);
      auto c = ocs.find(e.id);
      if (c != ocs.end() && c->second.writers && !dead.count(inc)) {
	live_writer = true;
      }
    }
    auto from = e.id;
    /* a suspended bucket's shadow publishes over the null version:  the
     * unversioned fenced finalize (§2.5a) */
    auto decide_unversioned = [&acts, from, xi](bool ready) {
      acts.push_back({fmt::format("expirer decide-finalize {}", sname(from)),
	  [from, ready, xi](World& w) -> std::optional<std::string> {
	    w.xs[xi].ex = EX_FF_DECIDED;
	    w.xs[xi].from = from;
	    if (ready) {
	      return decide_ready(w, xi, from);
	    }
	    if (cfg.rearm) {
	      w.xs[xi].omitted = w.dead();
	    }
	    return std::nullopt;
	  }});
    };
    if (e.state == state::READY && b.writers && !live_writer) {
      if (!writers_declared(w0, e.id) &&
	  !FSIO_SKIP_CHECK(READY_WAITS_FOR_DECLARED)) {
	continue;			// invariant 18
      }
      if (w0.suspended) {
	decide_unversioned(true);
	continue;
      }
      acts.push_back({fmt::format("expirer decide-finalize {}", sname(from)),
	  [from, xi](World& w) -> std::optional<std::string> {
	    if (!writers_declared(w, from)) {
	      return fmt::format("{} finalized before its writers were "
				 "declared dead", sname(from));
	    }
	    w.xs[xi].ex = VF_DECIDED;
	    w.xs[xi].from = from;
	    w.xs[xi].aborted.clear();            // no claim:  ready
	    return std::nullopt;
	  }});
      continue;
    }
    if (e.state != state::PUBLISHING || !e.publishing ||
	!(dead.count(e.publishing->publisher.incarnation) ||
	  e.publishing->publisher.incarnation == w0.xs[xi].inc)) {
      continue;
    }
    if (e.publishing->instance.empty()) {
      decide_unversioned(false);           // an unversioned publish's
      continue;
    }
    const auto inst = e.publishing->instance;
    const auto token = e.publishing->token;
    auto vi = w0.versions.find(inst);
    auto complete = [from, dead, xi](World& w, bool link)
      -> std::optional<std::string> {
      const auto* e = w.head.hdr->find(from);
      const auto inst = e->publishing->instance;
      const auto epoch = e->publishing->olh_epoch;
      /* stage 3 (§4.2, DECISIONS 2026-12-06):  the dead publisher's
       * version linked with step 3a's computation against the version
       * current now, its instance rewritten first, as its own retarget
       * would have:  it may have died between recording a retarget and
       * rewriting */
      auto gp = std::find_if(w.gws.begin(), w.gws.end(), [&](const Gw& x) {
	return x.pub_instance == inst;
      });
      const oa::Time pnow = gp != w.gws.end() ? gp->pub_now : tick(w);
      const bool computed = cfg.vattrs && link &&
	w.oattrs.sessions.count(osid(w, from)) &&
	!FSIO_SKIP_CHECK(V_EXPIRER_COMPLETES_RETARGET);
      if (computed) {
	if (auto vi = w.versions.find(inst); vi != w.versions.end() &&
	    !vi->second.ih.id_tag.empty() && epoch > w.olh_epoch) {
	  const auto d = displaced_now(w);
	  vi->second.ih.attrs = publish_attrs(w, from, d, olh_expect(w), pnow);
	  attr_publish_attrs_v(w, from, d, olh_expect(w), pnow);
	}
      }
      if (auto vi = w.versions.find(inst); link && vi != w.versions.end()) {
	vi->second.unlinked = false;
      }
      bool current = false;
      if (link && e->publishing->olh_epoch > w.olh_epoch && begin_olh(w)) {
	w.olh_cur = e->publishing->instance;
	w.olh_epoch = e->publishing->olh_epoch;
	current = true;
      }
      /* the dead publisher's version, as it wrote it (§4.2);  its tag off
       * the version it displaced, read from its publishing fields */
      undisplace(w, e->publishing->displaced.value_or(""),
		 e->publishing->token);
      std::optional<std::string> v;
      if (cfg.vattrs && w.oattrs.sessions.count(osid(w, from))) {
	// not already published by it
	v = attr_publish_v(w, from, inst, epoch, pnow,
			   "the expirer's completion", current);
      }
      fsio::replace_in in;
      in.mode = fsio::replace_mode::PUBLISH;
      in.versioned = true;
      in.complete = true;
      in.caller = xh(w.xs[xi].inc);
      in.shadow = from;
      in.expired = dead;
      in.expired.add(w.xs[xi].inc);           // a publish it took over
      fsio::replace_out out;
      cls_rgw_fsio_effects fx;
      auto save = w.head;
      if (m_replace_head(w.head, in, out, fx) < 0) {
	w.head = save;
      }
      apply_remove_head(w, fx);
      return v;
    };
    /* the ID tag first (Z6):  written, whatever its claim */
    if (vi != w0.versions.end() && !vi->second.ih.id_tag.empty() &&
	!decided_by_claim(vi->second)) {
      acts.push_back({fmt::format("expirer complete {}", inst),
	  [complete, xi](World& w) { return complete(w, true); }});
    } else if (vi == w0.versions.end() ||
	(!vi->second.claim && vi->second.ih.id_tag.empty() &&
	 !FSIO_SKIP_CHECK(H3_TRACKING_ONLY_IS_REMOVED))) {
      /* written, then removed (§4.2):  absent, or tracking-only (H3) */
      acts.push_back({fmt::format("expirer complete-removed {}", sname(from)),
	  [complete, xi](World& w) { return complete(w, false); }});
    } else if (decided_by_claim(vi->second) && *vi->second.claim == token) {
      const auto displaced = e.publishing->displaced.value_or("");
      acts.push_back({fmt::format("expirer abort {}", inst),
	  [inst, displaced, token, xi](World& w) -> std::optional<std::string> {
	    w.versions.at(inst).claim = "aborted";
	    undisplace(w, displaced, token);	// the dead publisher's tag
	    return std::nullopt;
	  }});
    } else if (decided_by_claim(vi->second)) {
      acts.push_back({fmt::format("expirer decide-finalize {}", sname(from)),
	  [from, inst, xi](World& w) -> std::optional<std::string> {
	    w.xs[xi].ex = VF_DECIDED;
	    w.xs[xi].from = from;
	    w.xs[xi].aborted = inst;             // the claim it aborted (V1)
	    return std::nullopt;
	  }});
    }
  }
}

/* §3, Z22:  a handle resends its latest sequenced call, with the same
 * sequence number, once the original has applied;  the reply is the one
 * the handle never saw, so it changes nothing on the handle's side */
/* §4.1, C8 (b):  the shadow a lost leave named was published, not taken
 * by a fenced finalize:  no publishing entry for it, and no finalize
 * from or to it */
bool kept_count_published(const cls_rgw_fsio_head& h, const fid_t& cs)
{
  if (!h.hdr) {
    return true;
  }
  const auto* e = h.hdr->find(cs);
  if (e && e->state != state::PUBLISHED) {
    return false;
  }
  for (const auto& ff : h.hdr->fenced_finalizes) {
    if (ff.from == cs || ff.to == cs) {
      return false;
    }
  }
  return true;
}

/* §4.1, C8 (b):  a closed writer's kept binding, which the gateway checks
 * against the head at its next use:  ended by a kept leave once its
 * shadow is published or discarded (the CLS removed the count with it),
 * or when the handle is released while the shadow is still unpublished */
void kept_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g = w0.gws[gi];
  if (!g.alive || stopped_zombie(w0, g) || !g.kept ||
      g.step != NONE || g.take_up) {
    return;
  }
  const auto k = *g.kept;
  const auto* e = w0.head.hdr ? w0.head.hdr->find(k) : nullptr;
  const bool live = e && e->is_shadow() &&
    (e->state == state::READY || e->state == state::PUBLISHING);
  if (live && !g.opens.empty()) {
    return;			// the handle is released with its last open
  }
  acts.push_back({fmt::format("gw{} release-kept {}", glabel(g), sname(k)),
      [gi, k](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	fsio::leave_out out;
	cls_rgw_fsio_effects fx;
	auto save = w.head;
	/* EINVAL:  the head holds nothing of the handle's, since the kept
	 * leave ends a sequence number a publish left;  either way the
	 * head decides the hint (§3, Z22), over any earlier failure the
	 * kept leave ended */
	if (counted_leave(w.head, g, k, false, w.dead_for(g), out, fx,
			  nullptr, false, false, true) < 0) {
	  w.head = save;
	} else {
	  apply_remove_head(w, fx);
	}
	g.release_failed = 0;
	g.lost_check = 1;
	g.kept.reset();
	g.closed_on.reset();
	if (out.drained) {
	  g.step = DRAIN_SEND;
	  g.step_cs = *out.drained;
	}
	return std::nullopt;
      }});
}

void resend_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g = w0.gws[gi];
  if (!g.resend || g.resent >= cfg.resends || !g.alive ||
      stopped_zombie(w0, g)) {
    return;
  }
  static const char* names[] = {"fsio_join", "fsio_leave", "fsio_rebind",
				"fsio_truncate", "fsio_construct",
				"fsio_rejoin"};
  acts.push_back({fmt::format("gw{} resend {}", glabel(g),
			      names[static_cast<int>(g.resend->kind)]),
      [gi](World& w) -> std::optional<std::string> {
	auto& g = w.gws[gi];
	const auto r = *g.resend;
	g.resend.reset();
	++g.resent;
	cls_rgw_fsio_effects fx;
	auto save = w.head;
	int ret = 0;
	switch (r.kind) {
	case Counted::JOIN: {
	  fsio::join_in in{hd(g), r.seq, r.writer, r.nonce, 10, r.expired,
			   r.instance};
	  fsio::join_out out;
	  const auto tok = w.head_tok();
	  ret = m_join(w.head, in, out, fx);
	  if (ret == 0) {
	    apply_clones(w, fx, tok);      // its effects run in the op
	  }
	  break;
	}
	case Counted::LEAVE: {
	  fsio::leave_out out;
	  ret = m_leave(w.head, hd(g), r.seq, r.cs, r.writer, r.expired,
			    out, fx, r.intent ? &*r.intent : nullptr, false,
			    false, r.kept);
	  if (ret == 0) {
	    apply_remove_head(w, fx);
	  }
	  break;
	}
	case Counted::REBIND:
	  ret = m_rebind(w.head, hd(g), r.seq, r.cs, r.to, 1);
	  break;
	case Counted::TRUNCATE: {
	  fsio::truncate_out out;
	  name_olh(w);
	  ret = m_truncate(w.head, hd(g), r.seq, r.cs, r.size, out);
	  break;
	}
	case Counted::CONSTRUCT: {
	  name_olh(w);
	  fsio::construct_in in{hd(g), r.seq, r.cs, r.expired};
	  in.privileged = r.privileged;
	  in.parent_lineage_tag = r.parent_lineage;
	  fsio::construct_out out;
	  const auto tok = w.head_tok();
	  ret = m_construct(w.head, in, out, fx);
	  if (ret == 0) {
	    apply_clones(w, fx, tok);
	  }
	  break;
	}
	case Counted::REJOIN: {
	  fsio::rejoin_in in{hd(g), r.seq, r.cs, r.to, r.readers, r.expired,
			     r.instance};
	  fsio::rejoin_out out;
	  ret = m_rejoin(w.head, in, out, fx);
	  if (ret == 0 && !out.already_applied) {
	    return fmt::format("gw{}'s resent fsio_rejoin applied again",
			       glabel(g));
	  }
	  if (ret == 0) {
	    apply_remove_head(w, fx);
	  }
	  break;
	}
	}
	if (ret < 0) {
	  w.head = save;
	}
	return std::nullopt;
      }});
}

/* §4.3:  a gateway's open hint on the head, added before the call
 * that creates its first state there and removed after the call that
 * releases its last;  folded into those actions.  With
 * OPEN_HINT_BEFORE_JOIN skipped, it is added in a step of its own
 * after the call */
void open_hints(const World& w0, size_t gi, std::vector<Action>& acts,
		    size_t first)
{
  for (auto i = first; i < acts.size(); ++i) {
    if (acts[i].failure) {
      continue;
    }
    auto inner = std::move(acts[i].run);
    acts[i].run = [gi, inner](World& w) -> std::optional<std::string> {
      const auto h = presence_head(hd(w.gws[gi]));
      const bool before = holds_head(w.gws[gi]);
      if (!before && !FSIO_SKIP_CHECK(OPEN_HINT_BEFORE_JOIN)) {
	w.hints.insert(h);
      }
      auto v = inner(w);
      auto& g = w.gws[gi];
      /* §3, Z22:  after a lost reply and any work it handed back, the
       * head still counting opens of the handle's that it no longer
       * holds, or keeping its last sequence number with none of its opens
       * counted, means others are taking its state over:  the hint stays,
       * as a failed release's does (H1), for the expirer */
      if (g.lost_check && g.step == NONE) {
	g.lost_check = 0;
	bool beyond = false;
	if (auto i = w.head.opens.find(g.inc); i != w.head.opens.end()) {
	  if (auto h = i->second.handles.find(g.handle);
	      h != i->second.handles.end()) {
	    bool counted = false;
	    for (const auto& [id, c] : h->second.chunk_sets) {
	      uint32_t r = 0, wr = 0;
	      for (const auto& o : g.opens) {
		if (o.cs == id) {
		  (o.writer ? wr : r) += 1;
		}
	      }
	      /* §4.1:  a move's or a closed writer's reader count is no
	       * open of its own */
	      const uint32_t readers = c.readers -
		(h->second.moved_from == id ? 1 : 0) -
		(h->second.kept_reader == id ? 1 : 0);
	      beyond |= readers > r || c.writers > wr;
	      /* a kept count is state it holds:  the record is not emptied */
	      counted |= c.readers > 0 || c.writers > 0;
	    }
	    /* an emptied record:  its last sequence number, none of its
	     * opens counted */
	    beyond |= !counted;
	  } else {
	    beyond = i->second.seqs.count(g.handle) > 0;
	  }
	  /* R6's grace, (g-a), keeps_hint():  its access held */
	  beyond |= i->second.holds_access();
	}
	if (beyond && !FSIO_SKIP_CHECK(LOST_REPLY_KEEPS_HINT)) {
	  g.release_failed = 1;
	}
      }
      if (!holds_head(g) &&
	  !(g.release_failed && !FSIO_SKIP_CHECK(H1_FAILED_RELEASE_KEEPS_HINT))) {
	w.hints.erase(h);
	g.owe_head_hint = 0;
      } else if (!before && FSIO_SKIP_CHECK(OPEN_HINT_BEFORE_JOIN)) {
	g.owe_head_hint = 1;
      }
      return v;
    };
  }
  const auto& g = w0.gws[gi];
  if (!g.alive || stopped_zombie(w0, g)) {
    return;
  }
  if (g.owe_head_hint) {
    acts.push_back({fmt::format("gw{} open-hint", glabel(g)),
	[gi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  w.hints.insert(presence_head(hd(g)));
	  g.owe_head_hint = 0;
	  return std::nullopt;
	}});
  }
  if (!g.owe_ih_hint.empty()) {
    acts.push_back({fmt::format("gw{} open-hint {}", glabel(g), g.owe_ih_hint),
	[gi](World& w) -> std::optional<std::string> {
	  auto& g = w.gws[gi];
	  if (g.counted.count(g.owe_ih_hint)) {
	    w.hints.insert(presence_ih(g.owe_ih_hint, hd(g)));
	  }
	  g.owe_ih_hint.clear();
	  return std::nullopt;
	}});
  }
}

/* §4.3 step 6:  the pass done, a dead incarnation's open hint on the
 * head is dropped:  no pass work is left, and the head holds no opens of
 * that incarnation */
void drop_open_hints(const World& w0, std::vector<Action>& acts)
{
  if (std::ranges::any_of(w0.xs, [](const Expirer& x) {
	return x.ex != EX_IDLE;
      })) {
    return;
  }
  for (const auto& a : acts) {
    if (a.pass) {
      return;
    }
  }
  const auto dead = w0.dead();
  for (const auto& h : w0.hints) {
    if (h.kind != HintKind::OPEN || h.target != HintTarget::HEAD ||
	!dead.count(h.incarnation)) {
      continue;
    }
    if (auto i = w0.head.opens.find(h.incarnation);
	i != w0.head.opens.end() && !i->second.handles.empty()) {
      continue;                  // its opens, not only its last sequence numbers
    }
    /* R6's grace, (g-a):  its access held, its record stays, and so does
     * the hint (`cleared`) that leads its window's end here */
    if (auto i = w0.head.opens.find(h.incarnation);
	cfg.reclaim_windows && i != w0.head.opens.end() &&
	i->second.holds_access()) {
      continue;
    }
    if (!hints_may_go(w0, h.incarnation) &&
	!FSIO_SKIP_CHECK(H2_HINT_DROPPED_AFTER_GRACE)) {
      continue;                  // a late call may still land (H2, P8)
    }
    acts.push_back({fmt::format("expirer drop-hint {}", h.incarnation),
	[h](World& w) -> std::optional<std::string> {
	  /* §4.3 step 6:  the last_seq its expired handles kept goes
	   * first, then the hint (Z22);  its window over, what an expiry
	   * held or fenced since goes too, as the pass's end_held() */
	  cls_rgw_fsio_effects fx;
	  {
	    fsio::expired_t e;
	    e.add(h.incarnation);
	    fsio::expire_out eo;
	    if (int r = fsio::expire(w.head, {RECOVERER, 1}, e, std::nullopt,
				     eo, fx, true); r < 0) {
	      return fmt::format("the window's end of {} returned {}",
				 h.incarnation, r);
	    }
	  }
	  m_drop_seqs(w.head, h.incarnation, fx);
	  apply_remove_head(w, fx);
	  w.hints.erase(h);
	  return std::nullopt;
	}});
  }
  /* recovery core 1.2:  a join reads the key of each other incarnation on
   * the head, and for one whose key is gone runs the pass over the head,
   * as its open hint would lead one there:  what of its landed after its
   * window's end, which no hint leads a pass to.  Any later join of any
   * gateway's, one started since included */
  for (const auto& [inc, rec] : w0.head.opens) {
    const auto hint = presence_head(cls_rgw_fsio_handle{inc, 0});
    if (!w0.windows_over.contains(inc) || w0.hints.count(hint)) {
      continue;
    }
    acts.push_back({fmt::format("a later join finds gw{}'s key gone", inc),
	[hint](World& w) -> std::optional<std::string> {
	  w.hints.insert(hint);
	  return std::nullopt;
	}});
  }
}

void gc_actions(const World& w0, std::vector<Action>& acts)
{
  for (size_t i = 0; i < w0.gcq.size(); ++i) {
    acts.push_back({fmt::format("gc {}", fmt::join(w0.gcq[i], ",")),
	[i](World& w) -> std::optional<std::string> {
	  for (auto& o : w.gcq[i]) {
	    w.storage.erase(o);
	  }
	  w.gcq.erase(w.gcq.begin() + i);
	  return std::nullopt;
	}});
  }
}

std::optional<std::string> vattr_check(const World& w);

/* stage 4 (§4.6):  the current overwrite is the current live session's, built
 * from the head's content, with the identity the head had when the
 * session's first call below its parent size applied:  set once */
std::optional<std::string> overwrite_check_v(const World& w);

std::optional<std::string> overwrite_check(const World& w)
{
  if (cfg.vattrs) {
    return overwrite_check_v(w);
  }
  const auto got = fsio::current_overwrite(w.head);
  std::optional<oa::Identity> want;
  if (w.head.hdr && w.head.hdr->cur_shadow) {
    const auto* e = w.head.hdr->find(*w.head.hdr->cur_shadow);
    if (e && e->is_shadow() && e->shadow &&
	e->shadow->parent_lineage_tag == w.head.lineage_tag) {
      if (auto i = w.overwrite_ident.find(e->id); i != w.overwrite_ident.end()) {
	want = i->second;
      }
    }
  }
  auto show = [](uint8_t p, uint32_t u, uint32_t g, uint32_t m) {
    return fmt::format("[{:x} {}:{} {:o}]", p, u, g, m);
  };
  const auto* gi = got ? &got->identity : nullptr;
  if (got && (!w.head.hdr || !w.head.hdr->cur_shadow ||
	      got->session != *w.head.hdr->cur_shadow)) {
    return fmt::format("the current overwrite names {}, not the current session",
		       sname(got->session));
  }
  if (got.has_value() != want.has_value() ||
      (got && (gi->present != want->present || gi->uid != want->uid ||
	       gi->gid != want->gid || gi->mode != want->mode))) {
    return fmt::format("the current overwrite's identity is {}, the session's first "
		       "overwrite saw the head's identity {}",
		       got ? show(gi->present, gi->uid, gi->gid, gi->mode)
			   : std::string("none"),
		       want ? show(want->present, want->uid, want->gid,
				   want->mode)
			    : std::string("none"));
  }
  return std::nullopt;
}

/* versioned (increment 6):  the current overwrite is the current
 * session's, built from the version the OLH names, each identity
 * attribute one a linearization of that version's changes allows */
std::optional<std::string> overwrite_check_v(const World& w)
{
  auto h = w.head;
  if (h.olh) {
    h.olh_removed = w.olh_cur.empty();
    h.olh_instance = w.olh_cur;
  }
  const auto got = fsio::current_overwrite(h);
  const std::map<std::string, std::set<int64_t>>* want = nullptr;
  if (h.hdr && h.hdr->cur_shadow) {
    const auto s = *h.hdr->cur_shadow;
    auto i = w.overwrite_inst.find(s);
    auto k = w.overwrite_okay.find(s);
    if (i != w.overwrite_inst.end() && k != w.overwrite_okay.end() &&
	!h.olh_removed && i->second == current_content(w)) {
      want = &k->second;
    }
  }
  if (got && (!h.hdr || !h.hdr->cur_shadow ||
	      got->session != *h.hdr->cur_shadow)) {
    return fmt::format("the current overwrite names {}, not the current session",
		       sname(got->session));
  }
  if (got.has_value() != (want != nullptr)) {
    return fmt::format("the current overwrite is {}, the ghost's {}",
		       got ? sname(got->session) : std::string("none"),
		       want ? std::string("one") : std::string("none"));
  }
  if (!got) {
    return std::nullopt;
  }
  for (const std::string a : identity_attrs) {
    const auto v = identity_value(got->identity, a);
    const auto& ok = want->at(a);
    if (!ok.count(v)) {
      return fmt::format("the current overwrite's {} is {:o}, a linearization "
			 "allows {}", a, v, fmt::join(ok, ","));
    }
  }
  return std::nullopt;
}

/* --- FSIO_MODEL_LOCKS --- */

void Lk::encode(ceph::buffer::list& bl) const
{
  using ceph::encode;
  auto enc_waits = [&bl](const rgw::fsio::lock_waits& w) {
    encode(static_cast<uint32_t>(w.requests().size()), bl);
    for (const auto& q : w.requests()) {
      encode(q.id, bl); encode(q.key, bl);
      encode(static_cast<uint8_t>(q.type), bl); encode(q.range, bl);
      encode(q.blockers, bl); encode(q.client, bl); encode(q.notify, bl);
    }
  };
  encode(static_cast<uint32_t>(clients.size()), bl);
  for (const auto& c : clients) c.encode(bl);
  encode(gen, bl); encode(pred_gen, bl);
  encode(rearmed, bl); encode(stale_handle, bl); encode(deadline, bl); encode(take_up, bl); encode(own_end, bl); encode(revoked, bl); encode(revoked_max, bl);
  encode(node, bl); encode(beside, bl); encode(pred_rearms, bl);
  encode(grace_step, bl);
  encode(rearm_step, bl); encode(rearm_nokey, bl); encode(rearm_eb, bl);
  encode(start_read, bl); encode(grace_max, bl); encode(lapses, bl);
  encode(nlm_locks_kept_at_revocation, bl); encode(nlm_locks_kept_gen, bl);
  enc_waits(waits);
  encode(confirm.has_value(), bl);
  if (confirm) {
    confirm->encode(bl);
  }
  encode(copy, bl);
  encode(cached, bl);
  if (rec) {
    auto r = *rec;
    r.version.seq = 0;
    encode(true, bl); encode(r, bl);
  } else {
    encode(false, bl);
  }
  encode(wake, bl); encode(rows, bl);
  encode(wake_deltas, bl); encode(wake_bare, bl);
  encode(unreleased, bl); encode(unreleased_expired, bl); encode(kept_drops, bl); encode(fails, bl);
  encode(next_id, bl); encode(lost, bl);
  encode(preds, bl); encode(pred, bl); encode(wake_lost, bl);
  encode(stopped_mid_write, bl);
  encode(static_cast<uint32_t>(late.size()), bl);
  for (const auto& l : late) {
    encode(l.handle, bl); encode(l.in.incarnation, bl);
    encode(l.in.delta, bl); encode(l.in.waiting, bl);
    encode(l.in.queue, bl); encode(l.in.expired, bl);
    encode(l.in.reclaims_from, bl);
    encode(l.in.earlier, bl);
    encode(l.in.seq < seq, bl);		// a resend to the class, if it wrote since
    encode(l.carry, bl); encode(l.gen, bl); encode(l.kept_gen, bl);
    encode(l.expire, bl);
    for (const auto& c : l.clients) c.encode(bl);
  }
  encode(write.has_value(), bl);
  if (write) {
    const auto& p = write->plan;
    encode(static_cast<uint8_t>(write->phase), bl);
    encode(static_cast<uint32_t>(write->client), bl);
    encode(write->what, bl); encode(write->closes, bl);
    encode(write->type, bl); encode(write->range, bl);
    encode(write->deleg, bl); encode(write->undoes, bl);
    encode(write->wakes, bl); encode(write->waiting, bl);
    encode(write->queue, bl); encode(write->fresh, bl);
    encode(write->nowait, bl); encode(write->opens_listed, bl);
    encode(write->tries, bl); encode(write->applied, bl);
    encode(write->doubted, bl);
    encode(write->reclaims, bl); encode(write->expired, bl);
    encode(write->releases, bl);
    encode(write->share, bl); encode(write->earlier, bl);
    encode(static_cast<int32_t>(p.result), bl);
    if (p.changes) {
      encode(cls_rgw_fsio_lockf_delta{*p.changes}, bl);
    }
    if (p.waits) {
      enc_waits(*p.waits);
    }
    encode(p.woken, bl); encode(p.cancelled, bl);
  }
}

/* FSIO_MODEL_R4:  the generation is part of the client's identity
 * (round 4's repair 1), stood in for by `client` until lock_client
 * carries it, so each generation gets fresh rows through the planner */
rgw::fsio::lock_client lk_client_at(uint64_t inc, size_t ci, uint32_t gen = 0)
{
  rgw::fsio::lock_client c;
  c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
  c.incarnation = inc;
  c.client_id = ci + 1;
  if (cfg.r4) {
    c.client = fmt::format("g{}", gen);
  }
  return c;
}

/* FSIO_MODEL_R4:  a client row's generation, from its identity */
uint32_t lk_gen_of(const rgw::fsio::lock_client& c)
{
  return c.client.size() > 1 && c.client[0] == 'g' ?
    static_cast<uint32_t>(std::stoul(c.client.substr(1))) : 0;
}

rgw::fsio::lock_client lk_client(const Gw& g, size_t ci)
{
  return lk_client_at(g.inc, ci, g.lk->gen);
}

/* §9 (R1):  the incarnations a client holds rows under:  its gateway's,
 * and in grace its predecessor's while it has them to reclaim.  A client
 * that never learned of a lock (its reply lost before the crash) does not
 * reclaim it:  that row is held for nobody until grace ends */
struct LkId { uint64_t inc; size_t ci; uint32_t gen; };
std::vector<LkId> lk_ids(const Gw& g, size_t ci)
{
  std::vector<LkId> v{{g.inc, ci, g.lk->gen}};
  const auto& c = g.lk->clients[ci];
  /* FSIO_MODEL_R4 stage 3:  its kept NLM locks, awaiting the carry */
  if (g.lk->nlm_locks_kept_at_revocation) {
    v.push_back({g.inc, ci, g.lk->nlm_locks_kept_gen});
  }
  if (g.lk->pred && c.reclaim) {
    /* FSIO_MODEL_R4:  under every generation of the predecessor up to the
     * one its key named (stage 3:  kept NLM locks stay under an older
     * one until carried) */
    const uint32_t top = !cfg.r4 ? g.lk->pred_gen :
      g.lk->pred_gen == R4_ALL_GENS || g.lk->start_read ||
      (cfg.r4_nlm && !g.alive) ? R4_GEN_LIMIT :
      g.lk->pred_gen;
    for (uint32_t gg = cfg.r4 ? 0 : g.lk->pred_gen; gg <= top; ++gg) {
      v.push_back({g.lk->pred, ci, gg});
    }
  }
  /* R6:  failed over:  its dead rows, under its old identity;  with
   * FSIO_MODEL_R4, under any generation of it (carried there) */
  if (c.from_inc) {
    for (uint32_t gg = 0; gg <= (cfg.r4 ? R4_GEN_LIMIT : 0); ++gg) {
      v.push_back({c.from_inc, c.from_ci, gg});
    }
  }
  return v;
}

/* its one open's id, its one owner;  the row is the plan's to find */
rgw::fsio::lock_owner lk_owner(size_t ci)
{
  return {{}, ci + 1, 0, "o", cfg.lock_windows, cfg.lock_mandatory};
}

std::string lk_name(const Gw& g, size_t ci)
{
  return fmt::format("gw{} client{}", g.inc, ci + 1);
}

std::string lk_show(const lock_bytes& b)
{
  std::string s;
  for (auto t : b) {
    s += t == 0 ? '-' :
      t == static_cast<uint8_t>(rgw::fsio::lock_type::WRITE) ? 'W' : 'R';
  }
  return s;
}

bool lk_covers(const rgw::fsio::lock_range& r, size_t b)
{
  return b >= r.offset && (r.to_eof || b < r.offset + r.length);
}

/* the owner's row in the record, by its client's identity under `inc` */
std::optional<rgw::fsio::lock_row> lk_row_at(const rgw::fsio::lock_table& t,
					      uint64_t inc, size_t ci,
					      uint32_t gen = 0)
{
  const auto c = lk_client_at(inc, ci, gen);
  for (const auto& [row, rc] : t.clients) {
    if (rc == c) {
      auto k = lk_owner(ci);
      k.row = row;
      return t.find_owner(k);
    }
  }
  return std::nullopt;
}

std::optional<rgw::fsio::lock_row> lk_row(const rgw::fsio::lock_table& t,
					   const Gw& g, size_t ci)
{
  return lk_row_at(t, g.inc, ci, g.lk->gen);
}

/* what the record says the client holds, byte by byte, from the coverage
 * map:  the model's own reading, not the engine's conflict test;  in its
 * gateway's grace, under either incarnation */
lock_bytes lk_held(const World& w, const Gw& g, size_t ci)
{
  lock_bytes b{};
  if (!w.head.lockf) {
    return b;
  }
  const auto& t = w.head.lockf->table;
  for (const auto [inc, ri, gn] : lk_ids(g, ci)) {
    const auto row = lk_row_at(t, inc, ri, gn);
    if (!row) {
      continue;
    }
    for (size_t i = 0; i < LOCK_BYTES; ++i) {
      const auto [s, e] = t.coverage().get_containing_range(
	rgw::fsio::lock_pos::byte(i), rgw::fsio::lock_pos::span(1));
      for (auto j = s; j != e; ++j) {
	for (const auto& [h, n] : j.get_val()) {
	  if (h.owner == *row) {
	    b[i] = std::max(b[i], static_cast<uint8_t>(h.type));
	  }
	}
      }
    }
  }
  return b;
}

/* whether an end goes by the key of fsio.incarnations:  declared_by,
 * conditional on the rearms read, before anything is dropped (R4's 3.4,
 * R6's §4.2);  skipped, as the code did before it */
bool ends_by_key()
{
  return cfg.r4 || (cfg.r6_rearm && !FSIO_SKIP_CHECK(R6_END_RECORDS_ACT));
}

/* the delegation the record says the client holds */
uint8_t lk_deleg(const World& w, const Gw& g, size_t ci)
{
  if (w.head.lockf) {
    const auto& t = w.head.lockf->table;
    for (const auto [inc, ri, gn] : lk_ids(g, ci)) {
      const auto c = lk_client_at(inc, ri, gn);
      for (const auto& d : t.delegs) {
	if (auto i = t.clients.find(d.row);
	    i != t.clients.end() && i->second == c) {
	  return d.type;
	}
      }
    }
  }
  return 0;
}

/* the share deny the record keeps for the client's open */
uint8_t lk_deny(const World& w, const Gw& g, size_t ci)
{
  if (w.head.lockf) {
    const auto& t = w.head.lockf->table;
    for (const auto [inc, ri, gn] : lk_ids(g, ci)) {
      const auto c = lk_client_at(inc, ri, gn);
      for (const auto& n : t.denies) {
	if (auto i = t.clients.find(n.row);
	    i != t.clients.end() && i->second == c && n.open_id == ri + 1) {
	  return n.deny;
	}
      }
    }
  }
  return 0;
}

/* R6:  the bytes the record holds under one identity's owner */
lock_bytes lk_held_gen(const rgw::fsio::lock_table& t, uint64_t inc, size_t ci,
		       uint32_t gen)
{
  lock_bytes b{};
  const auto row = lk_row_at(t, inc, ci, gen);
  if (!row) {
    return b;
  }
  for (size_t i = 0; i < LOCK_BYTES; ++i) {
    const auto [s, e] = t.coverage().get_containing_range(
      rgw::fsio::lock_pos::byte(i), rgw::fsio::lock_pos::span(1));
    for (auto j = s; j != e; ++j) {
      for (const auto& [h, n] : j.get_val()) {
	if (h.owner == *row) {
	  b[i] = std::max(b[i], static_cast<uint8_t>(h.type));
	}
      }
    }
  }
  return b;
}

/* the same, under every generation up to `max_gen` (FSIO_MODEL_R4) */
lock_bytes lk_held_at(const rgw::fsio::lock_table& t, uint64_t inc, size_t ci,
		      uint32_t max_gen = R4_ALL_GENS)
{
  auto b = lk_held_gen(t, inc, ci, 0);
  for (uint32_t gg = 1; cfg.r4 && gg <= std::min(max_gen, R4_GEN_LIMIT); ++gg) {
    const auto more = lk_held_gen(t, inc, ci, gg);
    for (size_t i = 0; i < LOCK_BYTES; ++i) {
      b[i] = std::max(b[i], more[i]);
    }
  }
  return b;
}

/* R6:  the deny the record keeps under one identity, for its open */
std::optional<rgw::fsio::lock_deny> lk_deny_at(const rgw::fsio::lock_table& t,
					       uint64_t inc, size_t ci)
{
  const auto c = lk_client_at(inc, ci);
  for (const auto& n : t.denies) {
    if (auto i = t.clients.find(n.row);
	i != t.clients.end() && i->second == c && n.open_id == ci + 1) {
      return n;
    }
  }
  return std::nullopt;
}

/* the delegation the record keeps under `inc`'s row for client `ci` */
std::optional<rgw::fsio::lock_deleg> lk_deleg_at(const rgw::fsio::lock_table& t,
						 uint64_t inc, size_t ci)
{
  const auto c = lk_client_at(inc, ci);
  for (const auto& d : t.delegs) {
    if (auto i = t.clients.find(d.row);
	i != t.clients.end() && i->second == c) {
      return d;
    }
  }
  return std::nullopt;
}

/* R6's grace (DECISIONS 2026-12-17):  an open reclaim at `caller`
 * refused by a share deny or delegation another gateway granted after its
 * open was expired.  Not under an incarnation it was itself a client of
 * (`own`):  what that gateway held beside its open there coexisted with
 * it by that gateway's own check, and its own denies its reclaim rebinds
 * (reclaim_open(), by owner).  One for writing (`writes`), by a read
 * delegation too */
bool lk_refused_by_another(const rgw::fsio::lock_table& t, uint64_t caller,
			   const std::vector<uint64_t>& own, bool writes)
{
  auto mine = [&own](const rgw::fsio::lock_client& c) {
    return std::find(own.begin(), own.end(), c.incarnation) != own.end();
  };
  for (const auto& n : t.denies) {
    const auto c = t.clients.find(n.row);
    if (c == t.clients.end() || c->second.incarnation == caller ||
	mine(c->second)) {
      continue;
    }
    if (n.deny & rgw::fsio::lock_deny::READ) {
      return true;
    }
  }
  for (const auto& d : t.delegs) {
    const auto c = t.clients.find(d.row);
    if (c == t.clients.end() || c->second.incarnation == caller ||
	mine(c->second)) {
      continue;
    }
    if (writes || d.type == rgw::fsio::lock_deleg::WRITE) {
      return true;
    }
  }
  return false;
}

/* R6:  a failed-over client's dead rows still hold something of what it
 * knows it holds */
bool lk_dead_left(const World& w, const LkClient& c)
{
  if (!c.from_inc || !w.head.lockf) {
    return false;
  }
  for (size_t i = 0; i < LOCK_BYTES; ++i) {
    if (c.told[i] && c.retry[i]) {
      return true;			// asked, not answered (item 24)
    }
  }
  const auto& t = w.head.lockf->table;
  const auto b = lk_held_at(t, c.from_inc, c.from_ci);
  for (size_t i = 0; i < LOCK_BYTES; ++i) {
    if (b[i] && c.told[i] && (!c.unknown[i] || c.retry[i])) {
      return true;
    }
  }
  return (c.deny && !c.deny_unknown &&
	  lk_deny_at(t, c.from_inc, c.from_ci).has_value()) ||
    (c.deleg && !c.deleg_unknown &&
     lk_deleg_at(t, c.from_inc, c.from_ci).has_value());
}

/* R6:  before `dead`'s rows drop, a client failed over from it loses what
 * it had not yet reclaimed -- the bytes and the deny still under its dead
 * row;  what it rebound stays */
void lk_lose_residue(World& w, uint64_t dead, uint32_t max_gen = R4_ALL_GENS)
{
  if (!w.head.lockf) {
    return;
  }
  const auto& t = w.head.lockf->table;
  for (auto& g : w.gws) {
    for (size_t ci = 0; ci < g.lk->clients.size(); ++ci) {
      auto& c = g.lk->clients[ci];
      if (c.from_inc != dead) {
	continue;
      }
      const auto b = lk_held_at(t, c.from_inc, c.from_ci, max_gen);
      /* a later generation's rows stay, and hold what they name for it */
      lock_bytes later{};
      for (uint32_t gg = max_gen; cfg.r4 && gg < R4_GEN_LIMIT;) {
	const auto more = lk_held_gen(t, c.from_inc, c.from_ci, ++gg);
	for (size_t i = 0; i < LOCK_BYTES; ++i) {
	  later[i] = std::max(later[i], more[i]);
	}
      }
      const auto own = lk_held_gen(
	t, g.inc, ci, g.lk->nlm_locks_kept_at_revocation ?
	g.lk->nlm_locks_kept_gen : g.lk->gen);
      for (size_t i = 0; i < LOCK_BYTES; ++i) {
	if (b[i] && !own[i] && !later[i]) {	// own:  rebound from another
	  c.told[i] = 0;
	  c.unknown[i] = 0;
	}
      }
      /* FSIO_MODEL_R4:  a later generation's rows, the bound past them,
       * stay under its old identity */
      if (std::any_of(later.begin(), later.end(), [](auto l) { return l; })) {
	continue;
      }
      if (lk_deny_at(t, c.from_inc, c.from_ci)) {
	c.deny = 0;
	c.deny_unknown = 0;
      }
      if (lk_deleg_at(t, c.from_inc, c.from_ci)) {
	c.deleg = 0;
	c.deleg_unknown = 0;
      }
      c.from_inc = 0;
      c.reclaim = 0;
    }
  }
}

/* R6 (C2, DECISIONS 2026-12-12):  one range rebound from a dead owner:
 * unlocked there and locked under the client's own, in one write */
rgw::fsio::lock_plan lk_rebind_plan(const rgw::fsio::lock_table& t,
				    const rgw::fsio::lock_waits& waits,
				    uint64_t inc, size_t ci, uint64_t from,
				    size_t fci, size_t b, uint8_t type,
				    uint32_t gen = 0)
{
  rgw::fsio::lock_plan p;
  rgw::fsio::lock_changes ch;
  /* only a lock to the end of file holds the last byte modelled:  its tail
   * goes with it */
  const auto r = b == LOCK_BYTES - 1 ?
    rgw::fsio::lock_range{b, 0, true} : rgw::fsio::lock_range{b, 1, false};
  /* the dead owner no longer holds it:  its window ended, the residue
   * dropped -- refused (NO_GRACE), never granted afresh */
  /* every generation's row of it, as the driver takes every matching one:
   * one left there would be carried, or drop what was reclaimed */
  std::vector<rgw::fsio::lock_row> dead;
  for (uint32_t gg = 0; gg <= (cfg.r4 ? R4_GEN_LIMIT : 0); ++gg) {
    if (lk_held_gen(t, from, fci, gg)[b] &&
	(dead.empty() || !FSIO_SKIP_CHECK(R4_RECLAIM_TAKES_EVERY_ROW))) {
      dead.push_back(*lk_row_at(t, from, fci, gg));
    }
  }
  if (dead.empty()) {
    /* item 24, round 15:  its own row here holds it:  an earlier try
     * applied, its reply lost */
    if (cfg.r4 && !FSIO_SKIP_CHECK(RECLAIM_FINDS_OWN) &&
	lk_held_gen(t, inc, ci, gen)[b] >= type) {
      return p;
    }
    p.result = -ESRCH;
    return p;
  }
  for (const auto& row : dead) {
    ch.lock_ops.push_back({rgw::fsio::lock_op::UNLOCK, row,
			   rgw::fsio::lock_type::READ, r});
  }
  auto mine = lk_row_at(t, inc, ci, gen);
  if (!mine) {
    const auto cid = lk_client_at(inc, ci, gen);
    std::optional<rgw::fsio::lock_row> crow;
    for (const auto& [row, rc] : t.clients) {
      if (rc == cid) {
	crow = row;
      }
    }
    rgw::fsio::lock_row orow;
    if (crow) {
      orow = t.next_row(inc);
    } else {
      crow = t.next_row(inc);
      ch.add_clients[*crow] = cid;
      orow = {inc, crow->n + 1};
    }
    auto key = lk_owner(ci);
    key.row = *crow;
    ch.add_owners[orow] = key;
    mine = orow;
  }
  ch.lock_ops.push_back({rgw::fsio::lock_op::LOCK, *mine,
			 static_cast<rgw::fsio::lock_type>(type), r});
  auto after = t;
  if (cls_rgw_fsio_lockf_delta{ch}.apply_to(after) < 0 || !after.consistent()) {
    p.result = -EAGAIN;
    return p;
  }
  /* §5 (R6):  the requests queued behind the dead owner re-checked
   * against the table as the rebind leaves it (the driver's rebind) */
  auto w = waits;
  rgw::fsio::lock_set<rgw::fsio::lock_row> blockers(dead.begin(), dead.end());
  /* round 15, M2:  and those behind a row since replaced (a carry's), which
   * names a lock that is the dead owner's now */
  for (const auto& q : waits.requests()) {
    if (cfg.r4) {
      blockers.insert(q.blockers.begin(), q.blockers.end());
    }
  }
  for (const auto& row : blockers) {
    rgw::fsio::wake_into(after, ch, w, row, p.woken);
  }
  p.waits = std::move(w);
  p.changes = std::move(ch);
  return p;
}

/* R6:  a dead client's deny rebound under the client's own row */
rgw::fsio::lock_plan lk_rebind_deny_plan(const rgw::fsio::lock_table& t,
					 uint64_t inc, size_t ci,
					 uint64_t from, size_t fci,
					 uint8_t deny)
{
  rgw::fsio::lock_plan p;
  rgw::fsio::lock_changes ch;
  const auto d = lk_deny_at(t, from, fci);
  if (!d) {
    p.result = -ESRCH;		// as lk_rebind_plan:  the window ended
    return p;
  }
  ch.remove_denies.push_back(*d);
  const auto cid = lk_client_at(inc, ci);
  std::optional<rgw::fsio::lock_row> crow;
  for (const auto& [row, rc] : t.clients) {
    if (rc == cid) {
      crow = row;
    }
  }
  if (!crow) {
    crow = t.next_row(inc);
    ch.add_clients[*crow] = cid;
  }
  ch.add_denies.push_back({*crow, ci + 1, deny});
  auto after = t;
  if (cls_rgw_fsio_lockf_delta{ch}.apply_to(after) < 0) {
    p.result = -EAGAIN;
    return p;
  }
  p.changes = std::move(ch);
  return p;
}

/* R6 (DECISIONS 2026-12-12):  a failed-over client's delegation reclaim:
 * its dead delegation retired, guarded (gone, the window ended);  the
 * grant afresh is ganesha's pre-recalled one, returned at once */
rgw::fsio::lock_plan lk_rebind_deleg_plan(const rgw::fsio::lock_table& t,
					  uint64_t from, size_t fci)
{
  rgw::fsio::lock_plan p;
  const auto d = lk_deleg_at(t, from, fci);
  if (!d) {
    p.result = -ESRCH;
    return p;
  }
  rgw::fsio::lock_changes ch;
  ch.remove_delegs.push_back(*d);
  p.changes = std::move(ch);
  return p;
}

/* [MS-FSA]:  the bytes its locks in doubt cover */
std::array<uint8_t, LOCK_BYTES> lk_doubt_bytes(const LkClient& c)
{
  std::array<uint8_t, LOCK_BYTES> v{};
  for (const auto& d : c.doubt) {
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      v[b] |= lk_covers(d.range, b) ? 1 : 0;
    }
  }
  return v;
}

/* [MS-FSA]:  a call or a request in doubt answered:  that one is known,
 * the others stay so */
void lk_settle(LkClient& c, const LkDoubt& d)
{
  if (auto i = c.doubt.find(d); i != c.doubt.end()) {
    c.doubt.erase(i);
    c.unknown = lk_doubt_bytes(c);
  }
}

/* [MS-FSA]:  a lock over `r` it was told of is its own whatever is in
 * doubt, but a close, or an unlock of the same range */
bool lk_certain(const LkClient& c, const rgw::fsio::lock_range& r)
{
  return std::none_of(c.doubt.begin(), c.doubt.end(), [&r](const auto& d) {
    return d.type == LkDoubt::CLOSE ||
      (d.type == LkDoubt::UNLOCK && d.range == r);
  });
}

/* whether it knows of a lock it holds, to reclaim */
bool lk_knows(const LkClient& c)
{
  if (cfg.lock_windows) {
    return std::any_of(c.stack.begin(), c.stack.end(), [&c](const auto& l) {
      return lk_certain(c, l.second);
    });
  }
  for (size_t b = 0; b < LOCK_BYTES; ++b) {
    if (c.told[b] && !c.unknown[b]) {
      return true;
    }
  }
  return false;
}

LkDoubt lk_doubt_of(const LkWrite& wr)
{
  return {0, 0, wr.closes ? LkDoubt::CLOSE : wr.type, wr.range};
}

/* the clients a delta's lock ops and removals name:  those whose outcome a
 * lost reply leaves unknown, with the bytes */
void lk_unknown(World& w, Gw& g, LkWrite& wr)
{
  auto& cl = g.lk->clients;
  if (wr.deleg) {
    cl[wr.client].deleg_unknown = 1;
    return;
  }
  if (wr.share || wr.closes) {
    cl[wr.client].deny_unknown = 1;
    if (wr.share) {
      return;
    }
  }
  if (wr.takes) {			// R6:  a range being reclaimed
    cl[wr.client].unknown[*wr.takes] = 1;
    cl[wr.client].retry[*wr.takes] = 1;
  }
  /* a reclaim's plan removes the dead row's delegation with its locks
   * (lk_reclaim_plan):  answered, the client is told it has none;  its
   * reply lost, it does not know */
  if (wr.reclaims && cl[wr.client].deleg) {
    cl[wr.client].deleg_unknown = 1;
  }
  /* a lock call's:  over what it holds, what it can rely on since */
  if (!cfg.lock_windows && !wr.takes && !wr.reclaims && !wr.wakes) {
    constexpr auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
    constexpr auto R = static_cast<uint8_t>(rgw::fsio::lock_type::READ);
    auto& c = cl[wr.client];
    const uint8_t asked = wr.closes ? 0 : wr.type;
    bool downgrade = false;
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (lk_covers(wr.range, b)) {
	const auto had = c.unknown[b] ? c.sure[b] : c.told[b];
	downgrade |= had && c.told[b] == W && asked == R;	// or again
	c.sure[b] = std::min(had, asked);
      }
    }
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (lk_covers(wr.range, b)) {
	c.asks_again[b] = downgrade;
      }
    }
  }
  if (cfg.lock_windows) {
    /* an undo's lock is in doubt already, since it was written */
    if (!wr.reclaims && !wr.wakes && !wr.undoes && !wr.doubted) {
      wr.doubted = 1;
      cl[wr.client].doubt.insert(lk_doubt_of(wr));
      cl[wr.client].unknown = lk_doubt_bytes(cl[wr.client]);
    }
  } else {
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (lk_covers(wr.range, b)) {
	cl[wr.client].unknown[b] = 1;
      }
    }
  }
  for (const auto& q : g.lk->waits.requests()) {
    if (std::find(wr.plan.woken.begin(), wr.plan.woken.end(), q.id) ==
	wr.plan.woken.end() || q.notify) {
      continue;
    }
    if (cfg.lock_windows) {
      auto& qc = cl[q.client.client_id - 1];
      const LkDoubt d{g.inc, q.id, static_cast<uint8_t>(q.type), q.range};
      if (!qc.doubt.contains(d)) {
	qc.doubt.insert(d);
	qc.unknown = lk_doubt_bytes(qc);
      }
      continue;
    }
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (lk_covers(q.range, b)) {
	cl[q.client.client_id - 1].unknown[b] = 1;
      }
    }
  }
}

/* [MS-FSA]:  `told`, from the locks it was told of */
void lk_told_bytes(LkClient& c)
{
  c.told.fill(0);
  for (const auto& [t, r] : c.stack) {
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (lk_covers(r, b)) {
	c.told[b] = std::max(c.told[b], t);
      }
    }
  }
}

void lk_tell(LkClient& c, uint8_t type, const rgw::fsio::lock_range& r,
	     bool closes = false)
{
  if (cfg.lock_windows) {
    constexpr auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
    constexpr auto R = static_cast<uint8_t>(rgw::fsio::lock_type::READ);
    if (closes) {
      c.stack.clear();
      c.doubt.clear();
      c.unknown.fill(0);
    } else if (type) {
      c.stack.emplace(type, r);
    } else {
      if (auto i = c.stack.find({W, r}); i != c.stack.end()) {
	c.stack.erase(i);		// the exclusive one first
      } else if (i = c.stack.find({R, r}); i != c.stack.end()) {
	c.stack.erase(i);
	/* an exclusive one in doubt there, had it been granted, went in its
	 * place:  a shared one is left, or none */
	if (auto d = std::find_if(c.doubt.begin(), c.doubt.end(),
				  [&r](const auto& d) {
	      return d.type == W && d.range == r;
	    }); d != c.doubt.end()) {
	  auto left = *d;
	  c.doubt.erase(d);
	  left.type = R;
	  c.doubt.insert(left);
	}
      }
      /* its last there unlocked now:  an unlock in doubt had not been */
      if (std::none_of(c.stack.begin(), c.stack.end(),
		       [&r](const auto& l) { return l.second == r; })) {
	std::erase_if(c.doubt, [&r](const auto& d) {
	  return d.type == LkDoubt::UNLOCK && d.range == r;
	});
	c.unknown = lk_doubt_bytes(c);
      }
    }
    lk_told_bytes(c);
    return;
  }
  for (size_t b = 0; b < LOCK_BYTES; ++b) {
    if (lk_covers(r, b)) {
      c.told[b] = type;
      c.unknown[b] = 0;
      c.sure[b] = 0;
      c.asks_again[b] = 0;
    }
  }
}

std::optional<std::string> lk_told(World& w, Gw& g, int r);
bool lk_holds_opens(const cls_rgw_fsio_head& h, uint64_t inc);

const rgw::fsio::lock_range IO_RANGE{0, 2, false};

/* whose opens a lock client's open or close expires, as it passes.  With
 * mandatory locks they stand for writers' opens, on a shadow, which only a
 * takeover's fenced finalize removes (lazy_expire(), §3.7):  none */
boost::container::flat_set<uint64_t> lk_dead_for(const World& w, const Gw& g)
{
  if (cfg.lock_mandatory) {
    return {};
  }
  return w.dead_for(g);
}

/* FSIO_MODEL_LOCK_WRITERS:  a session not published yet */
bool lk_in_session(const World& w)
{
  return w.head.hdr &&
    std::any_of(w.head.hdr->chunk_sets.begin(), w.head.hdr->chunk_sets.end(),
		[](const cls_rgw_fsio_chunk_set& e) { return e.is_shadow() &&
		  e.state != state::RETIRED; });
}

/* a session published by `by` */
int lk_publish(World& w, const cls_rgw_fsio_handle& by, const fid_t& cs)
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.r = fid_t{w.next_r++, 0};
  in.caller = by;
  in.shadow = cs;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  if (int r = m_replace_head(w.head, in, out, fx); r < 0) {
    return r;
  }
  apply_remove_head(w, fx);
  return 0;
}

/* a client's open, its first write with it if for writing:  the shadow
 * constructed and readied */
/* `from`:  an open reclaim from that dead incarnation, its window open:
 * the join names only it, up to its last handle here, and the client, as
 * the driver's reclaim does (step 3a:  a writer's reclaim fences it) */
int lk_open(World& w, Gw& g, bool writes, fsio::join_out& out,
	    uint64_t from = 0)
{
  fsio::join_in in{hd(g), 0, writes, w.nonce_for_join(), 10,
		   lk_dead_for(w, g)};
  if (from) {
    in.expired = {};
    const auto o = w.head.opens.find(from);
    in.expired.last[from] = o == w.head.opens.end() ||
      o->second.handles.empty() ? 0 : o->second.handles.rbegin()->first;
    in.reclaim_client = "reclaim";
  }
  cls_rgw_fsio_effects fx;
  if (int r = counted_join(w.head, g, in, out, fx); r < 0 || !writes) {
    return r;
  }
  /* joined a session's ready shadow (a reclaim's):  nothing to build */
  if (const auto* e = w.head.hdr ? w.head.hdr->find(out.bound) : nullptr;
      e && e->state == state::READY) {
    return 0;
  }
  fsio::construct_in cin{hd(g), g.seq + 1, out.bound, lk_dead_for(w, g)};
  fsio::construct_out co;
  if (int r = m_construct(w.head, cin, co, fx); r < 0) {
    return r;
  }
  ++g.seq;
  out.bound = co.bound;
  return m_ready(w.head, hd(g), co.bound, {{0, 0}});
}

/* another incarnation than `inc` writes `cs`, not declared dead:  a
 * finalize names each one declared dead (add_declared_writers()) */
bool lk_other_writer(const World& w, uint64_t inc, const fid_t& cs)
{
  for (const auto& [i, o] : w.head.opens) {
    if (i == inc || declared(w, i)) {
      continue;
    }
    for (const auto& [h, ho] : o.handles) {
      if (const auto c = ho.chunk_sets.find(cs);
	  c != ho.chunk_sets.end() && c->second.writers) {
	return true;
      }
    }
  }
  return false;
}

/* FSIO_MODEL_LOCK_WRITERS:  a ready shadow `dead` writes, and no other
 * incarnation:  one bound to it (a reclaim joined it, step 3a) publishes
 * it at its close, and a finalize is refused meanwhile */
bool lk_session_waits(const World& w, uint64_t dead)
{
  const auto o = w.head.opens.find(dead);
  if (!cfg.lock_writers || !w.head.hdr || o == w.head.opens.end()) {
    return false;
  }
  const auto ocs = inc_chunk_sets(o->second);
  return std::any_of(
    w.head.hdr->chunk_sets.begin(), w.head.hdr->chunk_sets.end(),
    [&](const auto& e) {
      const auto c = ocs.find(e.id);
      return e.state == state::READY && c != ocs.end() && c->second.writers &&
	!lk_other_writer(w, dead, e.id);
    });
}

/* a takeover's finalize (§3.7):  a dead gateway's session, its writer's
 * open taken, published by the finalizer;  another's only once it is
 * declared dead (FSIO invariant 18), its own at once */
std::optional<std::string> lk_finalize(World& w, uint64_t dead,
				       const cls_rgw_fsio_handle& by)
{
  if (!cfg.lock_writers || !w.head.hdr) {
    return std::nullopt;
  }
  if (by.incarnation != dead && !declared(w, dead) &&
      !FSIO_SKIP_CHECK(READY_WAITS_FOR_DECLARED)) {
    return std::nullopt;
  }
  std::vector<fid_t> from;
  for (const auto& e : w.head.hdr->chunk_sets) {
    const auto o = w.head.opens.find(dead);
    if (e.state != state::READY || o == w.head.opens.end()) {
      continue;
    }
    for (const auto& [h, ho] : o->second.handles) {
      if (const auto c = ho.chunk_sets.find(e.id);
	  c != ho.chunk_sets.end() && c->second.writers) {
	from.push_back(e.id);
	break;
      }
    }
  }
  /* a live writer bound to it (a reclaim joined it, step 3a):  the class
   * refuses, and the driver leaves the session to that writer's close */
  for (const auto& f : from) {
    /* and each other writer declared dead (add_declared_writers()) */
    fsio::expired_t expired;
    expired.add(dead);
    for (const auto& [i, o] : w.head.opens) {
      if (i != dead && i != by.incarnation && declared(w, i) &&
	  std::any_of(o.handles.begin(), o.handles.end(), [&](const auto& ho) {
	    const auto c = ho.second.chunk_sets.find(f);
	    return c != ho.second.chunk_sets.end() && c->second.writers;
	  })) {
	expired.add(i);
      }
    }
    fid_t to;
    if (int r = m_fenced_finalize(w.head, by, f, expired, to); r < 0) {
      if (r == -CLS_RGW_ERR_FSIO_CONFLICT && lk_other_writer(w, dead, f)) {
	continue;
      }
      return fmt::format("the finalize of gw{}'s session returned {}", dead, r);
    }
    if (int r = lk_publish(w, by, to); r < 0) {
      return fmt::format("the publish of gw{}'s finalized session returned {}",
			 dead, r);
    }
  }
  return std::nullopt;
}

/* a gateway reads the record into its copy */
void lk_read(const World& w, Gw& g)
{
  g.lk->copy.reset();
  if (w.head.lockf && w.head.lockf->table.has_mandatory()) {
    g.lk->copy = w.head.lockf->table;
  }
}

std::set<uint32_t> lk_admitted(const Gw& g)
{
  std::set<uint32_t> s;
  for (uint32_t i = 0; i < g.lk->clients.size(); ++i) {
    if (g.lk->clients[i].io == 1 &&
	!FSIO_SKIP_CHECK(MANDATORY_CONFIRM_AFTER_IO)) {
      s.insert(i);
    }
  }
  return s;
}

/* the call's end;  a close's open then leaves, its locks released or not */
/* (g3) refuses an exec whose earlier deltas restore a lock under no open */
bool r4_undo_refused(World& w, const Gw& g,
		     const std::vector<cls_rgw_fsio_lockf_delta>& earlier);

/* where the class's own rule (fsio_leave, end_locks()) is not the one to
 * check:  R4's, which is narrower, and the model's two limits below.  The
 * class's is then skipped for the leave, and lk_last_leave() stands in */
bool lk_stand_in(const Gw& g)
{
  return cfg.r4 || cfg.lock_denies || g.zombie;
}

int lk_leave(World& w, Gw& g, const fid_t& cs, fsio::leave_out& out,
	     cls_rgw_fsio_effects& fx, bool writes = false)
{
  const bool had = w.head.lockf.has_value();
  const auto rows = had ? w.head.lockf->table.clients.size() : 0;
  auto& also = cls_rgw_fsio::also_skipped_check;
  const auto was = also;
  if (lk_stand_in(g) && was == cls_rgw_fsio_check::NONE) {
    also = cls_rgw_fsio_check::LOCKS_END_WITH_LAST_OPEN;
  }
  int r = counted_leave(w.head, g, cs, writes, lk_dead_for(w, g), out, fx);
  also = was;
  if (r == 0 && out.publishing) {
    r = lk_publish(w, hd(g), cs);
  }
  if (had && (!w.head.lockf || w.head.lockf->table.clients.size() < rows)) {
    for (auto& o : w.gws) {
      o.lk->wake_lost = 1;		// the leave names nobody to wake
    }
  }
  return r;
}

/* the stand-in:  a gateway's last open on the head
 * takes with it what its locks, denies and delegations left there, however
 * they were left.  Its live generation's alone (R4):  an ended one's may be
 * a client's gone elsewhere, yet to reclaim them.  By the gateway's own
 * leave, never by an expiry.  The leave names nobody to wake:  the periodic
 * re-checks find what it unblocks */
void lk_last_leave(World& w, Gw& g)
{
  if (!lk_stand_in(g) || !w.head.lockf || lk_holds_opens(w.head, g.inc) ||
      FSIO_SKIP_CHECK(LOCKS_END_WITH_LAST_OPEN)) {
    return;
  }
  /* an NLM client gone to another gateway, this one not told, or come back
   * since:  ganesha has its lock listed, and its file open with it */
  for (size_t ci = 0; ci < g.lk->clients.size(); ++ci) {
    const auto& c = g.lk->clients[ci];
    const auto held = lk_held_gen(w.head.lockf->table, g.inc, ci, g.lk->gen);
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (c.moved ? c.kept[b] : c.open == 0 && held[b] && c.told[b]) {
	return;
      }
    }
  }
  auto& t = w.head.lockf->table;
  std::vector<rgw::fsio::lock_row> rows;
  for (const auto& [row, c] : t.clients) {
    bool its = row.incarnation == g.inc;
    /* the model's limit:  it reclaims a deny in one step, its row there
     * before its open;  the driver's removes the dead one, opens, then
     * sets its own */
    its &= !(cfg.lock_denies && c.client_id <= g.lk->clients.size() &&
	     g.lk->clients[c.client_id - 1].open == 0);
    if (its && cfg.r4 && !FSIO_SKIP_CHECK(R4_LAST_OPEN_ITS_GENERATION)) {
      its = lk_gen_of(c) == g.lk->gen;
    }
    if (its) {
      rows.push_back(row);
    }
  }
  if (rows.empty()) {
    return;
  }
  for (const auto& row : rows) {
    t.remove_client(row);
  }
  t.drop_unused();
  for (auto& o : w.gws) {
    o.lk->wake_lost = 1;
  }
  if (w.head.lockf->empty()) {
    w.head.lockf.reset();
    cls_rgw_fsio_effects fx;
    fx.remove_head = !w.head.hdr && !w.head.holds_opens() &&
      w.head.tracking_only() && w.head.opens.empty();
    apply_remove_head(w, fx);
  }
}

/* ganesha's open for an NLM client gone from `g`, or come back:  one more
 * on the head than its other clients have */
std::optional<fid_t> lk_open_kept_for(World& w, const Gw& g, size_t ci)
{
  const auto* ho = w.head.find(hd(g));
  if (!ho) {
    return std::nullopt;
  }
  uint32_t theirs = 0;
  for (size_t oi = 0; oi < g.lk->clients.size(); ++oi) {
    const auto& o = g.lk->clients[oi];
    theirs += oi != ci && (o.open == 1 || o.open == 3);
  }
  for (const auto& [cs, n] : ho->chunk_sets) {
    if (n.readers > theirs) {
      return cs;
    }
  }
  return std::nullopt;
}

/* the last of a gone NLM client's entries dropped from ganesha's list:  its
 * open closed, the gateway's last there or not */
void lk_entries_end(World& w, Gw& g, size_t ci)
{
  const auto& c = g.lk->clients[ci];
  if (g.zombie || std::any_of(c.kept.begin(), c.kept.end(),
			      [](auto b) { return b; })) {
    return;
  }
  if (const auto cs = lk_open_kept_for(w, g, ci)) {
    fsio::leave_out out;
    cls_rgw_fsio_effects fx;
    if (lk_leave(w, g, *cs, out, fx) < 0) {
      return;
    }
    apply_remove_head(w, fx);
  }
  lk_last_leave(w, g);
}

std::optional<std::string> lk_done(World& w, Gw& g, int r)
{
  const bool closes = g.lk->write->closes;
  const size_t ci = g.lk->write->client;
  /* [MS-FSA]:  answered, whatever the answer but a failure, the call is no
   * longer in doubt */
  if (g.lk->write->doubted && r != -EBUSY) {
    lk_settle(g.lk->clients[ci], lk_doubt_of(*g.lk->write));
  }
  /* (B′):  an open reclaim refused NO_GRACE before it opened has no open
   * to leave */
  const bool opened = g.lk->clients[ci].open == 1 ||
    g.lk->clients[ci].open == 3;
  if (auto v = lk_told(w, g, r)) {
    return v;
  }
  if (closes && opened && g.lk->stale_handle) {
    /* nothing of it on the head;  its last fd ends the handle */
    if (std::none_of(g.lk->clients.begin(), g.lk->clients.end(),
		     [](const auto& c) { return c.open == 1 || c.open == 3; })) {
      g.lk->stale_handle = 0;
      ++g.handle;
      g.lk->cached = false;
      g.lk->rec.reset();
    }
    return std::nullopt;
  }
  if (closes && opened) {
    fsio::leave_out out;
    cls_rgw_fsio_effects fx;
    const int e = lk_leave(w, g, g.lk->clients[ci].cs, out, fx,
			   std::exchange(g.lk->clients[ci].writes, 0));
    if (e < 0 && !g.zombie) {
      return fmt::format("a leave returned {}:  {}", e, lk_name(g, ci));
    }
    apply_remove_head(w, fx);
    /* it gave up an open, its last or not;  its lease lapsed, it sends no
     * leave, and its locks stay for their clients' reclaims */
    if (e == 0 && !g.zombie) {
      lk_last_leave(w, g);
    }
    if (std::none_of(g.lk->clients.begin(), g.lk->clients.end(),
		     [](const auto& c) { return c.open == 1 || c.open == 3; })) {
      g.lk->copy.reset();		// with the file's last handle here
      g.lk->cached = false;
      g.lk->rec.reset();
      if (cfg.r4_late && !lk_holds_opens(w.head, g.inc)) {
	++g.handle;			// the next open draws a new one
      }
    }
  }
  return std::nullopt;
}

/* update()'s `done`, then the reply to the client and the events to those
 * it woke */
std::optional<std::string> lk_told(World& w, Gw& g, int r)
{
  auto& lk = *g.lk;
  const auto wr = std::move(*lk.write);
  lk.write.reset();
  auto& c = lk.clients[wr.client];
  const auto who = fmt::format("{} {}", lk_name(g, wr.client), wr.what);
  /* §7.5:  a share deny:  held, or refused against another gateway's open
   * (the open stays, with no deny) */
  if (wr.share) {
    if (r == 0 && wr.plan.result == 0) {
      c.deny = *wr.share;
      c.deny_unknown = 0;
    } else if (r < 0 && r != -EAGAIN && r != -EBUSY) {
      return fmt::format("a share deny returned {}:  {}", cpp_strerror(r), who);
    }
    return std::nullopt;
  }
  /* §9 (R1):  a reclaim in grace finds its rows held:  nothing granted in
   * grace conflicts with them, so it never fails */
  if (wr.reclaims) {
    /* a reclaimed deny conflicts with its predecessor's own opens until
     * the takeover expires them:  NFS4ERR_DELAY, reclaimed again later
     * (inflight/locking-recovery-reconciliation.md §5, gap 8);  R6, the
     * dead incarnation the reclaim names */
    const uint64_t dead = wr.expired.empty() ? g.lk->pred : *wr.expired.begin();
    if (r == -EAGAIN && lk_holds_opens(w.head, dead)) {
      return std::nullopt;
    }
    /* FSIO_MODEL_LOCK_FAILS:  a deny rebind failed with an op error:
     * DELAY, the client reclaims again;  its outcome unknown meanwhile */
    if (r == -EBUSY && wr.releases) {
      c.deny_unknown = 1;
      return std::nullopt;
    }
    /* R6:  its dead state gone, the window ended:  NO_GRACE;  what it
     * had not rebound it already lost (lk_lose_residue) */
    if (wr.plan.result == -ESRCH) {
      /* one it retried:  lost to it;  applied before, its row stays under
       * this gateway, unknown to it (round 15, item 24) */
      if (cfg.r4 && wr.takes && w.head.lockf &&
	  lk_held_gen(w.head.lockf->table, g.inc, wr.client,
		      g.lk->gen)[*wr.takes]) {
	return fmt::format("a reclaim returned NO_GRACE for a range held here "
			   "for its client:  {}", who);
      }
      if (wr.takes && c.retry[*wr.takes]) {
	const auto b = *wr.takes;
	c.retry[b] = 0;
	if (w.head.lockf && !lk_held_at(w.head.lockf->table, g.inc,
					wr.client)[b]) {
	  c.told[b] = 0;
	  c.unknown[b] = 0;
	}
      }
      return std::nullopt;
    }
    if (r < 0 || wr.plan.result < 0) {
      return fmt::format("a reclaim failed:  {}", who);
    }
    /* §5 (R6):  what the rebind's re-check woke, told */
    std::map<uint64_t, rgw::fsio::lock_request> was;
    for (const auto& q : lk.waits.requests()) {
      was.emplace(q.id, q);
    }
    if (wr.plan.waits) {
      lk.waits = *wr.plan.waits;
    }
    for (auto id : wr.plan.woken) {
      auto i = was.find(id);
      if (i == was.end()) {
	return fmt::format("woke a request not queued:  {}, {}", who, id);
      }
      const auto& q = i->second;
      auto& wc = lk.clients[q.client.client_id - 1];
      if (!wc.waiting.erase(id)) {
	return fmt::format("woke a request cancelled or told already:  {}, {}",
			   who, id);
      }
      if (!q.notify) {
	lk_settle(wc, {g.inc, id, static_cast<uint8_t>(q.type), q.range});
	lk_tell(wc, static_cast<uint8_t>(q.type), q.range);
      }
    }
    /* (q1):  the gateway it left, if it keeps the range, is told */
    if (wr.takes) {
      c.unknown[*wr.takes] = 0;
      c.retry[*wr.takes] = 0;
      for (auto& o : w.gws) {
	if (o.inc == c.from_inc && o.alive &&
	    o.lk->clients[c.from_ci].kept[*wr.takes]) {
	  o.lk->clients[c.from_ci].forget[*wr.takes] = 1;
	  /* its own waiters there were behind that lock, so not listed:
	   * re-checked once it is told, or by its periodic re-check */
	  o.lk->wake_lost = 1;
	}
      }
    }
    /* [MS-FSA]:  what it did not reclaim went with its dead rows, and with
     * them what was in doubt */
    if (cfg.lock_windows) {
      std::erase_if(c.stack, [&c](const auto& l) {
	return !lk_certain(c, l.second);
      });
      c.doubt.clear();
      c.unknown.fill(0);
      lk_told_bytes(c);
    }
    /* R6:  a failed-over client reclaims a range a write */
    c.reclaim = c.from_inc ? lk_dead_left(w, c) : 0;
    c.deleg = 0;			// granted recalled, and returned
    c.deleg_unknown = 0;
    return std::nullopt;
  }
  if (wr.undoes) {
    /* -EBUSY to the client;  the range, released, or its outcome unknown */
    if (r == 0) {
      if (cfg.lock_windows) {
	lk_settle(c, {0, 0, lk.confirm->type, lk.confirm->range});
      } else {
	c.unknown = lk.confirm->unknown;
	lk_tell(c, 0, wr.range);
      }
      lk.waits = *wr.plan.waits;
      for (auto id : wr.plan.woken) {
	for (auto& wc : lk.clients) {
	  wc.waiting.erase(id);
	}
      }
    }
    lk.confirm.reset();
    return std::nullopt;
  }
  if (wr.wakes && r < 0) {
    lk.wake = 1;			// checked again later, by a read
    lk.wake_bare = 1;
    return std::nullopt;
  }
  if (r < 0) {
    /* §7.3:  contended, or the record's re-check refused it */
    if (r != -EBUSY && r != -EAGAIN) {
      return fmt::format("a valid lock call returned {}:  {}", cpp_strerror(r),
			 who);
    }
    if (wr.closes) {
      c.open = 2;		// the close goes on without it
      c.deny_unknown = c.deny || c.deny_unknown ? 1 : 0;
      c.waiting.clear();
      lk.waits = rgw::fsio::plan_release({}, lk.waits, g.inc,
					 wr.client + 1).waits.value();
      c.unknown.fill(1);
    }
    if (wr.deleg == 0) {
      c.deleg = 0;		// the client is done with it all the same
      c.deleg_unknown = 1;
    }
    return std::nullopt;
  }
  std::map<uint64_t, rgw::fsio::lock_request> was;
  for (const auto& q : lk.waits.requests()) {
    was.emplace(q.id, q);
  }
  const int res = wr.plan.result;
  /* an unlock of a lock whose outcome its client was not told (its last
   * release failed, applied or not) may find it gone:  [MS-FSA]'s "not
   * locked", and the client holds nothing there */
  if (res == -ENOENT && wr.type == 0 && !wr.closes && !wr.deleg &&
      !wr.undoes && !wr.wakes && !wr.reclaims && !wr.share) {
    bool unknown = true;
    if (cfg.lock_windows) {
      unknown = !lk_certain(c, wr.range);
    } else {
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	unknown &= !lk_covers(wr.range, b) || c.unknown[b];
      }
    }
    if (unknown) {
      if (cfg.lock_windows) {
	auto there = [&wr](const auto& l) { return l.second == wr.range; };
	std::erase_if(c.stack, there);
	std::erase_if(c.doubt, [&wr](const auto& d) {
	  return d.range == wr.range;
	});
	c.unknown = lk_doubt_bytes(c);
      }
      lk_tell(c, 0, wr.range);
      return std::nullopt;
    }
  }
  if (res < 0 && res != -EAGAIN && res != -EINPROGRESS) {
    return fmt::format("a valid lock call returned {}:  {}", cpp_strerror(res),
		       who);
  }
  if (wr.deleg) {
    c.deleg = *wr.deleg;
    c.deleg_unknown = 0;
  } else if (res == 0 && cfg.lock_mandatory && wr.type) {
    LkConfirm cf;
    cf.client = wr.client;
    cf.type = wr.type;
    cf.range = wr.range;
    cf.unknown = c.unknown;
    if (cfg.lock_windows) {
      c.doubt.insert(LkDoubt{0, 0, wr.type, wr.range});
    }
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (lk_covers(wr.range, b)) {
	c.unknown[b] = 1;		// in the record, not yet told
      }
    }
    if (wr.opens_listed) {		// the reply's list
      cf.listed = true;
      cf.ask = *wr.opens_listed;
    }
    lk.confirm = std::move(cf);
  } else if (res == 0 && !wr.wakes) {
    lk_tell(c, wr.type, wr.range, wr.closes);
  }
  if (wr.plan.waits) {
    lk.waits = *wr.plan.waits;
  }
  if (res == -EINPROGRESS) {
    c.waiting[lk.waits.requests().back().id] = 0;
    ++lk.next_id;
  }
  for (auto id : wr.plan.cancelled) {
    if (!c.waiting.erase(id)) {
      return fmt::format("cancelled another client's request:  {}, {}", who, id);
    }
  }
  for (auto id : wr.plan.woken) {
    auto i = was.find(id);
    if (i == was.end()) {
      return fmt::format("woke a request not queued:  {}, {}", who, id);
    }
    const auto& q = i->second;
    auto& wc = lk.clients[q.client.client_id - 1];
    if (!wc.waiting.erase(id)) {
      return fmt::format("woke a request cancelled or told already:  {}, {}",
			 who, id);
    }
    if (!q.notify) {
      lk_settle(wc, {g.inc, id, static_cast<uint8_t>(q.type), q.range});
      lk_tell(wc, static_cast<uint8_t>(q.type), q.range);
    }
  }
  if (wr.closes) {
    c.open = 2;
    c.deny = 0;
    c.deny_unknown = 0;
  }
  return std::nullopt;
}

/* the record read into the gateway's cache */
void lk_cache(const World& w, Gw& g)
{
  g.lk->cached = true;
  g.lk->rec = w.head.lockf;
}

/* LockCoordinator::update()'s plan, from the cached record -- its own rows
 * exact, other gateways' as last read -- read first when none is cached,
 * or after an ESTALE or a refusal;  a conflict found in a cache not read in
 * this call is read again before it is answered.  Then nothing to write, or
 * a write to send, with no version condition (semantic writes) */
/* (k1), R4:  the copy as the failed releases kept leave it:  what a
 * call is planned against, they going first in its write */
rgw::fsio::lock_table lk_kept_applied(const Lk& lk)
{
  auto t = lk.rec ? lk.rec->table : rgw::fsio::lock_table{};
  for (const auto& d : lk.unreleased) {
    (void)d.apply_to(t);
  }
  return t;
}

std::optional<std::string> lk_plan(World& w, Gw& g)
{
  auto& lk = *g.lk;
  auto& wr = *lk.write;
  /* §4 (L5):  a release retries until it applies:  each ESTALE is another
   * gateway's write applied, so some write always makes progress, and a
   * release given up would leave its locks;  an acquisition gives up */
  const bool releases = wr.closes || wr.undoes || wr.deleg == 0 ||
    wr.reclaims || (!wr.deleg && wr.type == 0 && !wr.wakes);
  if (wr.tries == 3 && !releases) {
    return lk_done(w, g, -EBUSY);
  }
  if (!lk.cached || wr.phase == LkPhase::REREAD) {
    lk_cache(w, g);
    wr.fresh = true;
  }
  auto plan = [&] {
    if (!lk.rec) {
      lk.rec.emplace();			// an empty copy:  as an absent record
    }
    auto& n = lk.rec->table.next_rows[g.inc];
    n = std::max(n, lk.rows);
    wr.plan = wr.make(lk_kept_applied(lk), lk.waits);
  };
  /* the driver's plan_lock_call() (the write-up's §11):  a lock without
   * WAIT whose copy shows a conflict with other gateways' locks only tries
   * the grant planned from its own rows, the class's refusal answering it */
  auto try_own = [&] {
    if (!wr.req || wr.req->id || wr.plan.result != -EAGAIN ||
	!wr.plan.conflict || wr.plan.conflict->owner.incarnation == g.inc) {
      return;
    }
    auto own = lk_kept_applied(lk);
    std::vector<rgw::fsio::lock_row> theirs;
    for (const auto& [row, o] : own.owners()) {
      if (row.incarnation != g.inc) {
	theirs.push_back(row);
      }
    }
    for (const auto& row : theirs) {
      (void)own.remove_owner(row);
    }
    auto gp = rgw::fsio::plan_lock(std::move(own), lk.waits, *wr.req);
    if (gp.result == 0 && gp.woken.empty()) {
      wr.plan = std::move(gp);
    }
  };
  plan();
  try_own();
  /* a conflict found in the copy -- its own rows' -- and a wake's request
   * still waiting:  read before concluding so (a wake that reads sees an
   * emptied record, §4.3).  A queued request's waiting write is its check */
  if ((wr.plan.result == -EAGAIN ||
       (cfg.r4 && wr.takes && wr.plan.result == -ESRCH) ||
       (wr.wakes && wr.plan.waits && !wr.plan.waits->empty())) &&
      !wr.fresh) {
    lk_cache(w, g);
    wr.fresh = true;
    plan();
    try_own();
  }
  /* (k1), R4 (w1):  an unlock finding nothing to remove only because a
   * failed release kept, carried first in this write, removes it:  done
   * (RadosFSIOObject::remove_lock) */
  if (wr.plan.result == -ENOENT && wr.type == 0 && !wr.closes && !wr.deleg &&
      !wr.undoes && !wr.wakes && !wr.reclaims && !wr.share &&
      !lk.unreleased.empty() && lk.rec &&
      wr.make(lk.rec->table, lk.waits).result == 0) {
    wr.plan = rgw::fsio::lock_plan{};
  }
  /* the record's waiting set (semantic writes):  a write queueing a request
   * another gateway's lock blocks enters it, carrying the request, whatever
   * the copy says;  so does one leaving such a request waiting while the
   * copy does not list it (an emptied record took the set with it:  a
   * wake reads first, so it sees that);  one leaving no such request
   * leaves it, if the copy lists it */
  const auto t = lk.rec ? lk_kept_applied(lk) : rgw::fsio::lock_table{};
  const auto& waits = wr.plan.waits ? *wr.plan.waits : lk.waits;
  const bool listed = lk.rec && lk.rec->waiting.contains(g.inc);
  auto blocked_elsewhere = [&](const rgw::fsio::lock_request& q) {
    return std::any_of(q.blockers.begin(), q.blockers.end(),
		       [&](const auto& b) {
			 return b.incarnation != g.inc && t.owners().contains(b);
		       });
  };
  wr.queue.clear();
  wr.waiting = 0;
  /* it enters the set queueing a request another gateway blocks, or
   * leaving one waiting unlisted:  carrying every such request, each of
   * which the class checks (2026-12-20) */
  if ((wr.plan.result == -EINPROGRESS &&
       blocked_elsewhere(waits.requests().back())) || !listed) {
    for (const auto& q : waits.requests()) {
      if (blocked_elsewhere(q)) {
	wr.queue.push_back(cls_rgw_fsio_lockf_queue{q.key, q.type, q.range});
      }
    }
  }
  /* leaving is lenient where entering is strict:  a blocker of another
   * gateway's the copy lacks -- a refusal names one the copy never held --
   * still holds it in the set */
  auto any_other_blocker = [&] {
    return std::any_of(waits.requests().begin(), waits.requests().end(),
		       [&](const auto& q) {
			 return std::any_of(q.blockers.begin(), q.blockers.end(),
					    [&](const auto& b) {
					      return b.incarnation != g.inc;
					    });
		       });
  };
  if (!wr.queue.empty()) {
    wr.waiting = 1;
  } else if (listed && !any_other_blocker()) {
    wr.waiting = -1;
  }
  wr.earlier = lk.unreleased;
  if (!wr.plan.changes && wr.waiting <= 0 && wr.earlier.empty()) {
    return lk_done(w, g, 0);
  }
  ++lk.seq;
  if (!releases) {
    ++wr.tries;
  }
  wr.applied = 0;
  wr.phase = LkPhase::SEND;
  return std::nullopt;
}

/* LockCoordinator::keep_unreleased (rgw_fsio_lock.cc:847-864):  a
 * failed release's removals and unlocks, none of its grants */
cls_rgw_fsio_lockf_delta lk_unreleased_of(const cls_rgw_fsio_lockf_delta& d)
{
  cls_rgw_fsio_lockf_delta r;
  r.remove_clients = d.remove_clients;
  r.remove_delegs = d.remove_delegs;
  r.remove_denies = d.remove_denies;
  r.remove_owners = d.remove_owners;
  for (const auto& op : d.lock_ops) {
    if (op.op != rgw::fsio::lock_op::LOCK) {
      r.lock_ops.push_back(op);
    }
  }
  return r;
}

bool lk_any(const cls_rgw_fsio_lockf_delta& r)
{
  return !r.remove_clients.empty() || !r.remove_delegs.empty() ||
    !r.remove_denies.empty() || !r.remove_owners.empty() ||
    !r.lock_ops.empty();
}

/* kept removals of dead incarnations' rows (`expired`) landed:  as the
 * drop that succeeds, failed-over clients lose what they had not rebound,
 * read from the record as it was before */
void lk_kept_landed(World& w, const decltype(World::head)& before,
		    const std::map<uint64_t, uint32_t>& drops)
{
  if (!cfg.lock_failover || drops.empty()) {
    return;
  }
  auto after = std::move(w.head);
  w.head = before;
  for (const auto& [dead, max_gen] : drops) {
    lk_lose_residue(w, dead, max_gen);
  }
  w.head = std::move(after);
}

std::optional<std::string> lk_begin(World& w, Gw& g, LkWrite wr)
{
  g.lk->write = std::move(wr);
  return lk_plan(w, g);
}

/* (B′):  an open reclaim refused NO_GRACE, or its retire finding the
 * record gone:  the open closed, what came under it here released;  what
 * it reclaimed, its outcome unknown to it */
std::optional<std::string> lk_no_grace(World& w, Gw& g, size_t ci)
{
  auto& c = g.lk->clients[ci];
  c.reopen_inc = 0;
  c.reopen_ci = 0;
  c.retire = 0;
  c.told.fill(0);
  c.stack.clear();
  c.unknown.fill(1);
  c.deleg = 0;
  c.deleg_unknown = 1;
  c.deny = 0;
  c.deny_unknown = 1;
  c.reclaim = 0;
  c.from_inc = 0;
  LkWrite wr;
  wr.client = ci;
  wr.what = "close, NO_GRACE";
  wr.closes = true;
  wr.range = {0, 0, true};
  wr.make = [inc = g.inc, cl = lk_client(g, ci), ci](const auto& t,
						     const auto& waits) {
    auto p = rgw::fsio::plan_release(t, waits, inc, ci + 1);
    if (auto d = rgw::fsio::plan_deny(t, cl, ci + 1, 0); d.changes) {
      if (!p.changes) {
	p.changes.emplace();
      }
      for (const auto& n : d.changes->remove_denies) {
	p.changes->remove_denies.push_back(n);
      }
    }
    return p;
  };
  return lk_begin(w, g, std::move(wr));
}

/* FSIO_MODEL_R4_LATE ((g3), round 15;  a stand-in until R4's build, the
 * class's own there, in the same op):  an exec that adds lock state -- a
 * row, a lock, a place in the waiting set -- applies only while the handle
 * it came through is open on the head.  An incarnation's opens go before
 * its rows do, and a reopen is a new handle, so one sent before its
 * incarnation was declared dead never adds state after, however late it lands */
bool r4_adds(const fsio::lockf_in& in)
{
  const auto& d = in.delta;
  return in.waiting > 0 || !d.add_clients.empty() || !d.add_owners.empty() ||
    !d.add_delegs.empty() || !d.add_denies.empty() ||
    std::any_of(d.lock_ops.begin(), d.lock_ops.end(), [](const auto& op) {
      return op.op == rgw::fsio::lock_op::LOCK;
    });
}

bool r4_under_open(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& c)
{
  const auto* o = h.find(c);
  return o && std::any_of(o->chunk_sets.begin(), o->chunk_sets.end(),
			  [](const auto& b) {
			    return b.second.readers || b.second.writers;
			  });
}

bool r4_undo_refused(World& w, const Gw& g,
		     const std::vector<cls_rgw_fsio_lockf_delta>& earlier)
{
  return cfg.r4_late && FSIO_SKIP_CHECK(R4_UNDO_ONLY_WEAKENS) &&
    !r4_under_open(w.head, hd(g)) &&
    std::any_of(earlier.begin(), earlier.end(), [](const auto& d) {
      return std::any_of(d.lock_ops.begin(), d.lock_ops.end(),
			 [](const auto& op) {
			   return op.op == rgw::fsio::lock_op::LOCK;
			 });
    });
}

/* §6.2:  a takeover that has yet to fence its dead writer's chunks:  the
 * lock is not confirmed, as if asked of one that never answers */
void lk_ask_finalizing(const World& w,
		       boost::container::flat_set<uint64_t>& ask)
{
  if (!FSIO_SKIP_CHECK(MANDATORY_WAITS_FOR_FENCE)) {
    ask.insert(w.finalizing.begin(), w.finalizing.end());
  }
}

/* one send of the call:  LockCoordinator::update()'s */
std::optional<std::string> lk_send(World& w, Gw& g, bool lose)
{
  auto& lk = *g.lk;
  auto& wr = *lk.write;
  fsio::lockf_in in;
  in.incarnation = g.inc;
  if (wr.plan.changes) {
    in.delta = cls_rgw_fsio_lockf_delta{*wr.plan.changes};
  }
  in.waiting = wr.waiting;
  in.queue = wr.queue;
  in.seq = lk.seq;
  in.expired = wr.expired;
  if (wr.reclaims) {
    in.reclaims_from = wr.expired;
  }
  in.earlier = wr.earlier;
  if (!wr.earlier.empty()) {
    in.expired.insert(lk.unreleased_expired.begin(),
		      lk.unreleased_expired.end());
  }
  if (r4_undo_refused(w, g, in.earlier)) {
    return fmt::format("a kept undo no open admits refuses gw{}'s every lock "
		       "write here", g.inc);
  }
  /* a serving gateway's own:  never what the check refuses */
  if (cfg.r4_late && r4_adds(in) && !r4_under_open(w.head, hd(g))) {
    return fmt::format("a serving gateway's grant comes under no open:  {} {}",
		       lk_name(g, wr.client), wr.what);
  }
  fsio::lockf_out out;
  cls_rgw_fsio_effects fx;
  const auto before = w.head;
  const int r = lockf_exec(w.head, in, out, fx);
  if (r < 0) {
    w.head = before;
  }
  /* (k1), R4:  the reply come back, its grant not refused ((f1):  a
   * refusal applies none):  the kept releases it carried applied */
  if (r == 0 && !out.refused && !wr.earlier.empty()) {
    lk_kept_landed(w, before, lk.kept_drops);
  }
  if (!lose && r == 0 && !out.refused && !wr.earlier.empty()) {
    lk.unreleased.erase(lk.unreleased.begin(),
			lk.unreleased.begin() +
			std::min(wr.earlier.size(), lk.unreleased.size()));
    if (lk.unreleased.empty()) {
      lk.unreleased_expired.clear();
      lk.kept_drops.clear();
    }
    /* what they released, its own waiters' re-check's to find:  the
     * call's plan does not look at them */
    if (std::any_of(wr.earlier.begin(), wr.earlier.end(),
		    [](const auto& d) { return d.shrinks(); })) {
      lk.wake_lost = 1;
    }
  }
  /* §4.2:  a resend of an applied write changes nothing */
  if (r == 0 && wr.applied &&
      (w.head.lockf.has_value() != before.lockf.has_value() ||
       (w.head.lockf && !(w.head.lockf->table == before.lockf->table)))) {
    return fmt::format("a resend changed the record:  {} {}",
		       lk_name(g, wr.client), wr.what);
  }
  if (lose) {
    ++lk.lost;
    if (r == 0 && !out.refused) {	// a refusal applies nothing
      wr.applied = 1;
      lk_unknown(w, g, wr);
    }
    return std::nullopt;		// the Objecter sends the same op again
  }
  /* semantic writes:  a grant refused, its copy stale or a race:  read,
   * and plan again */
  if (r == 0 && out.refused) {
    /* the class's answer, authoritative:  a lock without WAIT, granting
     * nothing else, is told the conflict at once */
    if (wr.nowait && wr.plan.woken.empty()) {
      return lk_done(w, g, -EAGAIN);
    }
    /* a lock with WAIT:  queued behind the lock the reply names, its
     * waiting write next, no read (the write-up's §11) */
    if (wr.req && wr.req->id && wr.plan.result == 0 &&
	wr.plan.woken.empty() && out.conflict) {
      wr.plan = rgw::fsio::plan_queue(
	lk.rec ? lk.rec->table : rgw::fsio::lock_table{}, lk.waits, *wr.req,
	{out.conflict->owner});
      /* the queued one, its blocker the reply's;  and every other one a
       * lock of another gateway's in the copy blocks */
      const auto& rq = wr.plan.waits->requests();
      wr.queue.clear();
      for (const auto& q : rq) {
	const bool other = std::any_of(
	  q.blockers.begin(), q.blockers.end(), [&](const auto& b) {
	    return b.incarnation != g.inc && lk.rec &&
	      lk.rec->table.owners().contains(b);
	  });
	if (&q == &rq.back() || other) {
	  wr.queue.push_back(cls_rgw_fsio_lockf_queue{q.key, q.type, q.range});
	}
      }
      wr.waiting = 1;
      ++lk.seq;
      wr.applied = 0;
      wr.phase = LkPhase::SEND;
      return std::nullopt;
    }
    wr.phase = LkPhase::REREAD;
    return std::nullopt;
  }
  if (r == 0) {
    /* §4 (L5):  a lock shrank:  the gateways the record listed as waiting
     * when the write applied are told (the reply's);  a resend's caller,
     * not knowing them, tells every gateway with the file open */
    const bool shrank = (wr.plan.changes && in.delta.shrinks()) ||
      std::any_of(in.earlier.begin(), in.earlier.end(),
		  [](const auto& d) { return d.shrinks(); });
    if (shrank) {
      rgw::fsio::lock_set<uint64_t> tell;
      if (out.already_applied) {
	for (const auto& [i, o] : w.head.opens) {
	  tell.insert(i);
	}
      } else {
	tell = out.waiting;
	/* a resend the class no longer knows:  its first send emptied the
	 * record, the waiting set with it, and its caller's open is gone:
	 * whom to wake is lost, the periodic re-checks' to find, as after a
	 * failure (an accepted limit, DECISIONS 2026-12-16) */
	if (wr.applied) {
	  for (auto& o : w.gws) {
	    if (o.inc != g.inc) {
	      o.lk->wake_lost = 1;
	    }
	  }
	}
      }
      for (auto& o : w.gws) {
	if (o.inc != g.inc && o.alive && tell.contains(o.inc)) {
	  o.lk->wake = 1;
	  /* with kept releases before it, no delta:  the woken read */
	  o.lk->wake_deltas.push_back(in.earlier.empty() ? in.delta :
				      cls_rgw_fsio_lockf_delta{});
	}
      }
    }
    /* §6.2:  a mandatory grant's reply lists who has the file open as it
     * applied;  a resend's does not */
    if (!out.already_applied && cfg.lock_mandatory && wr.type) {
      boost::container::flat_set<uint64_t> ask;
      for (const auto& o : w.gws) {
	if (o.inc != g.inc &&
	    std::any_of(o.lk->clients.begin(), o.lk->clients.end(),
			[](const auto& c) { return c.open == 1 || c.open == 3; })) {
	  ask.insert(o.inc);
	}
      }
      lk_ask_finalizing(w, ask);
      wr.opens_listed = std::move(ask);
    }
    /* the copy:  its own delta applied, as the object class applied it;
     * other gateways' rows as last read.  A resend's:  not known */
    if (out.already_applied) {
      lk.cached = false;
    } else {
      auto l = lk.rec.value_or(cls_rgw_fsio_lockf{});
      bool ok = true;
      for (const auto& d : in.earlier) {
	ok = ok && d.apply_to(l.table) == 0;
      }
      if (!ok || in.delta.apply_to(l.table) < 0) {
	lk.cached = false;
      } else {
	l.version = {g.inc, in.seq};
	if (in.waiting > 0) {
	  l.waiting.insert(g.inc);
	} else if (in.waiting < 0) {
	  l.waiting.erase(g.inc);
	}
	for (auto e : in.expired) {
	  l.waiting.erase(e);
	}
	lk.rows = std::max(lk.rows, l.table.next_row(g.inc).n);
	lk.rec = std::move(l);
      }
    }
    return lk_done(w, g, 0);
  }
  if (r == -CLS_RGW_ERR_FSIO_CONFLICT) {
    return lk_done(w, g, -EAGAIN);
  }
  if (r != -ESTALE) {
    return lk_done(w, g, r);
  }
  wr.phase = LkPhase::REREAD;
  return std::nullopt;
}

/* a write lands:  on no byte whose conflicting lock its holder was told of
 * (§6.2:  an exclusive lock blocks other opens' writes, a shared one every
 * open's, its [MS-FSA] owner's own too) */
std::optional<std::string> lk_land(World& w, Gw& g, size_t ci)
{
  constexpr auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
  g.lk->clients[ci].io = 2;
  for (auto& o : w.gws) {
    if (o.lk->confirm) {
      if (auto i = o.lk->confirm->owed.find(g.inc);
	  i != o.lk->confirm->owed.end()) {
	i->second.erase(ci);
      }
    }
    for (size_t oi = 0; oi < o.lk->clients.size(); ++oi) {
      const auto& c = o.lk->clients[oi];
      const bool own = o.inc == g.inc && oi == ci;
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	if (!lk_covers(IO_RANGE, b) || c.unknown[b] || !c.told[b] ||
	    (own && (c.told[b] == W || !cfg.lock_windows))) {
	  continue;
	}
	return fmt::format("a write landed on a locked byte:  {}'s, byte {}, "
			   "{} told it holds {}", lk_name(g, ci), b,
			   lk_name(o, oi), lk_show(c.told));
      }
    }
  }
  return std::nullopt;
}

/* confirm_mandatory():  this gateway's own I/O, then who has the file open,
 * read after the lock was written, then each of them;  any may fail to
 * answer, whatever it did */
void confirm_actions(
  const World& w0, const Gw& g0,
  const std::function<void(std::string,
			   std::function<std::optional<std::string>(World&, Gw&)>)>& add)
{
  const auto& cf = *g0.lk->confirm;
  const auto who = fmt::format("{} lock", lk_name(g0, cf.client));
  const bool waits = std::any_of(cf.owed.begin(), cf.owed.end(),
				 [](const auto& o) { return !o.second.empty(); });
  if (!cf.own) {
    add(who + ":  its own gateway checks it", [](World& w, Gw& g) {
      lk_read(w, g);
      g.lk->confirm->own = true;
      g.lk->confirm->owed[g.inc] = lk_admitted(g);
      return std::nullopt;
    });
  } else if (!cf.listed && !waits) {
    add(who + ":  reads who has the file open", [](World& w, Gw& g) {
      auto& cf = *g.lk->confirm;
      cf.listed = true;
      /* the clients' opens stand for writers':  a dead gateway's stay
       * until its takeover */
      for (const auto& o : w.gws) {
	if (o.inc != g.inc &&
	    std::any_of(o.lk->clients.begin(), o.lk->clients.end(),
			[](const auto& c) { return c.open == 1 || c.open == 3; })) {
	  cf.ask.insert(o.inc);
	}
      }
      lk_ask_finalizing(w, cf.ask);
      return std::nullopt;
    });
  }
  for (auto inc : cf.ask) {
    auto o = std::find_if(w0.gws.begin(), w0.gws.end(),
			  [inc](const Gw& x) { return x.inc == inc; });
    if (o == w0.gws.end() || !o->alive) {
      continue;				// it never answers
    }
    add(fmt::format("{}:  gw{} reads the locks", who, inc),
	[inc](World& w, Gw& g) {
	  auto o = std::find_if(w.gws.begin(), w.gws.end(),
				[inc](const Gw& x) { return x.inc == inc; });
	  lk_read(w, *o);
	  g.lk->confirm->ask.erase(inc);
	  g.lk->confirm->owed[inc] = lk_admitted(*o);
	  return std::nullopt;
	});
  }
  /* its own gateway's I/O first, as confirm_mandatory() does:  the reply's
   * list may already be in */
  if (cf.own && cf.listed && cf.ask.empty() && !waits) {
    add(who + ":  granted", [](World&, Gw& g) {
      const auto cf = std::move(*g.lk->confirm);
      g.lk->confirm.reset();
      auto& c = g.lk->clients[cf.client];
      if (cfg.lock_windows) {
	lk_settle(c, {0, 0, cf.type, cf.range});
      } else {
	c.unknown = cf.unknown;
      }
      lk_tell(c, cf.type, cf.range);
      return std::nullopt;
    });
  } else {
    add(who + ":  not confirmed", [](World& w, Gw& g) {
      const auto& cf = *g.lk->confirm;
      LkWrite wr;
      wr.client = cf.client;
      wr.what = "lock's undo";
      wr.range = cf.range;
      wr.undoes = true;
      wr.make = [c = lk_client(g, cf.client), ci = cf.client,
		 type = static_cast<rgw::fsio::lock_type>(cf.type),
		 r = cf.range](const auto& t, const auto& waits) {
	auto p = rgw::fsio::plan_retract(t, waits, c, lk_owner(ci), type, r);
	if (!p.waits) {
	  p.waits = waits;
	}
	return p;
      };
      return lk_begin(w, g, std::move(wr));
    });
  }
}

/* FSIO_MODEL_R6_REARM:  a window is part of its incarnation's key, so it
 * is there only while a pass can find it, and the two go in one op;
 * skipped, an object of its own, removed before the key */
bool window_in_key()
{
  return cfg.r6_rearm && ends_by_key() && !FSIO_SKIP_CHECK(R6_WINDOW_IN_KEY);
}

/* FSIO_MODEL_R6_REARM:  a successor that starts records declared_by in its
 * predecessor's key as it takes the window over:  its clients reclaim
 * there from now on, so the predecessor never serves again, whatever
 * becomes of the successor or of the window */
void lk_successor_ends(World& w, uint64_t pred, uint64_t inc)
{
  if (auto k = w.r4keys.find(pred); cfg.r6_rearm && ends_by_key() &&
      k != w.r4keys.end() && !FSIO_SKIP_CHECK(R6_SUCCESSOR_DECLARES)) {
    k->second.eb_writer = inc;
  }
}

/* §9 (R1):  the gateway that takes a dead one over, or ends its window:
 * any live one, or none at all (the window runs on);  its identity does
 * not matter to the record, whose writes it only removes */
/* (RECOVERER:  defined with the expirers, before World) */

/* the slots whose clients hold `dead`'s rows:  the dead gateway itself, or
 * the one that restarted from it, in grace */
template <typename F>
void lk_holders_of(World& w, uint64_t dead, F&& f)
{
  for (auto& g : w.gws) {
    if ((g.inc == dead && !g.alive) || (g.lk->pred == dead)) {
      f(g);
    }
  }
}

/* §9 (R1):  `actor`'s write removing, with `all`, `dead`'s every row,
 * naming it dead;  a shrinking write wakes the waiting */
/* the removals of a dead incarnation's rows:  with `all`, every row of
 * its, its delegations among them (held for its clients' reclaims until
 * then, DECISIONS 2026-12-12) */
/* FSIO_MODEL_R4:  bounded by `max_gen`:  only client rows of a
 * generation at or below it, and what hangs off them (I4) */
cls_rgw_fsio_lockf_delta lk_drop_plan(const rgw::fsio::lock_table& t,
				      uint64_t dead, bool all,
				      uint32_t max_gen = R4_ALL_GENS)
{
  cls_rgw_fsio_lockf_delta d;
  auto in_bound = [&t, max_gen](const rgw::fsio::lock_row& row) {
    if (!cfg.r4) {
      return true;
    }
    auto c = t.clients.find(row);
    return c != t.clients.end() && lk_gen_of(c->second) <= max_gen;
  };
  if (all) {
    for (const auto& dg : t.delegs) {
      if (dg.row.incarnation == dead && in_bound(dg.row)) {
	d.remove_delegs.push_back(dg);
      }
    }
    for (const auto& [row, c] : t.clients) {
      if (row.incarnation == dead && in_bound(row)) {
	d.remove_clients.push_back(row);
      }
    }
    for (const auto& n : t.denies) {
      if (n.incarnation() == dead && in_bound(n.row)) {
	d.remove_denies.push_back(n);
      }
    }
  }
  return d;
}

/* `d`, planned from a read that may be stale, written by `actor` naming
 * `dead`:  a removal of what is gone changes nothing */
/* the same, from the head's record:  none, nothing to drop */
cls_rgw_fsio_lockf_delta lk_drop_plan_of(const World& w, uint64_t dead,
					 bool all,
					 uint32_t max_gen = R4_ALL_GENS)
{
  return w.head.lockf ? lk_drop_plan(w.head.lockf->table, dead, all, max_gen) :
    cls_rgw_fsio_lockf_delta{};
}

std::optional<std::string> lk_drop_apply(World& w, uint64_t actor,
					 uint64_t seq, uint64_t dead,
					 const cls_rgw_fsio_lockf_delta& d)
{
  if (!w.head.lockf) {
    return std::nullopt;
  }
  fsio::lockf_in in;
  in.incarnation = actor;
  in.delta = d;
  in.seq = seq;
  /* FSIO_MODEL_R4:  a gateway removing its own revoked generations'
   * rows names nobody dead */
  if (dead != actor) {
    in.expired = {dead};
  }
  fsio::lockf_out out;
  cls_rgw_fsio_effects fx;
  if (int r = lockf_exec(w.head, in, out, fx); r < 0 || out.refused) {
    return fmt::format("a drop of gw{}'s rows returned {}{}", dead, r,
		       out.refused ? ", refused" : "");
  }
  apply_remove_head(w, fx);
  if (d.shrinks()) {
    for (auto& o : w.gws) {
      /* and, round 16, the incarnation whose rows went, if it serves again:
       * its own requests may be queued behind them */
      const bool its = cfg.r4 && o.inc == dead && !o.zombie &&
	!o.lk->waits.empty() && !FSIO_SKIP_CHECK(R4_DROP_WAKES_ITS_OWN);
      if (o.inc != actor && o.alive &&
	  (out.waiting.contains(o.inc) || its)) {
	o.lk->wake = 1;
	o.lk->wake_deltas.push_back(d);
      }
    }
  }
  return std::nullopt;
}

std::optional<std::string> lk_drop(World& w, uint64_t actor, uint64_t seq,
				   uint64_t dead, bool all)
{
  if (!w.head.lockf) {
    return std::nullopt;
  }
  return lk_drop_apply(w, actor, seq, dead,
		       lk_drop_plan(w.head.lockf->table, dead, all));
}

/* FSIO_MODEL_LOCK_FAILS:  a gateway's drop of a dead incarnation's rows
 * (RadosFSIOObject::remove_dead, a release through its coordinator)
 * fails with an op error, landed or not:  no WAKE, the periodic
 * re-checks owe it;  its removals kept for the re-check
 * (LockCoordinator::keep_unreleased), the drop tried again later */
void lk_lose(LkClient& c, bool locks);
void lk_drop_crecs(World& w, uint64_t dead);
/* R6's grace, (g-a):  the open access held for `dead`'s clients cleared */
void lk_end_held(World& w, uint64_t dead);

std::optional<std::string> lk_drop_fails(World& w, Gw& g, uint64_t dead,
					 uint32_t max_gen, bool landed)
{
  auto& lk = *g.lk;
  const auto d = lk_drop_plan_of(w, dead, true, max_gen);
  /* landed:  failed-over clients' residue lost, read from the record
   * before the drop (as the drop that succeeds);  not landed, the dead
   * rows stay for their reclaims */
  if (landed) {
    if (cfg.lock_failover || cfg.r4_nlm) {
      lk_lose_residue(w, dead, max_gen);
    }
    lk_drop_crecs(w, dead);		// (B′)
  }
  if (landed && w.head.lockf) {
    fsio::lockf_in in;
    in.incarnation = g.inc;
    in.delta = d;
    in.seq = ++lk.seq;
    in.expired = {dead};
    fsio::lockf_out out;
    cls_rgw_fsio_effects fx;
    const auto before = w.head;
    if (int r = lockf_exec(w.head, in, out, fx); r < 0 || out.refused) {
      w.head = before;
      return fmt::format("a drop of gw{}'s rows returned {}{}", dead, r,
			 out.refused ? ", refused" : "");
    }
    apply_remove_head(w, fx);
    if (d.shrinks()) {
      for (auto& o : w.gws) {
	o.lk->wake_lost = 1;
      }
    }
  }
  /* what its clients did not reclaim, lost */
  for (auto& c : lk.clients) {
    if (c.reclaim) {
      lk_lose(c, true);
    }
  }
  lk_holders_of(w, dead, [dead](Gw& o) {
    if (o.inc == dead) {
      for (auto& cl : o.lk->clients) {
	lk_lose(cl, true);
      }
    }
  });
  ++lk.fails;
  lk.cached = false;
  lk.unreleased.push_back(lk_unreleased_of(d));
  lk.unreleased_expired.insert(dead);
  lk.kept_drops[dead] = max_gen;
  return std::nullopt;
}

/* whether `inc` still holds an open count on the head:  what the record's
 * re-check counts;  fsio_expire takes it, the sequence record stays */
bool lk_holds_opens(const cls_rgw_fsio_head& h, uint64_t inc)
{
  auto o = h.opens.find(inc);
  if (o == h.opens.end()) {
    return false;
  }
  for (const auto& [k, ho] : o->second.handles) {
    for (const auto& [id, c] : ho.chunk_sets) {
      if (c.readers || c.writers) {
	return true;
      }
    }
  }
  return false;
}

/* an open of `inc`'s other than a writer's on a ready shadow */
bool lk_holds_other_opens(const cls_rgw_fsio_head& h, uint64_t inc)
{
  auto o = h.opens.find(inc);
  if (o == h.opens.end()) {
    return false;
  }
  for (const auto& [k, ho] : o->second.handles) {
    for (const auto& [id, c] : ho.chunk_sets) {
      const auto* e = h.hdr ? h.hdr->find(id) : nullptr;
      if (c.readers ||
	  (c.writers && (!e || e->state != cls_rgw_fsio_cs_state::READY))) {
	return true;
      }
    }
  }
  return false;
}

/* FSIO_MODEL_PASSES:  whether a full read of the state index finds `inc`:
 * a hint of its holds lock rows, a waiting listing, an open, or an open
 * record.  FSIO_MODEL_R4_LATE:  its hint went with the rows its window's
 * end dropped (swept), so a row that lands after has none */
bool lk_has_hints(const World& w, uint64_t inc)
{
  if (w.head.lockf && !(cfg.r4_late && w.swept.contains(inc))) {
    const auto& l = *w.head.lockf;
    if (l.waiting.contains(inc) ||
	std::any_of(l.table.clients.begin(), l.table.clients.end(),
		    [inc](const auto& c) { return c.first.incarnation == inc; })) {
      return true;
    }
  }
  return lk_holds_opens(w.head, inc) ||
    std::any_of(w.crecs.begin(), w.crecs.end(),
		[inc](const auto& k) { return k.first == inc; });
}

/* FSIO_MODEL_PASSES:  recoverer r's pass (RGWRados::fsio_expirer_pass):
 * its first, or one whose listing differs from its last, or (the list,
 * DECISIONS 2026-12-13) one finding a key of fsio.incarnations neither
 * listed nor presumed, reads its whole share and presumes dead every
 * unlisted incarnation it finds;  any other reads only what it presumed.
 * An incarnation it presumed with nothing left is done (out of its set) */
boost::container::flat_set<uint64_t> lk_pass_presumes(const World& w, size_t r)
{
  const auto& rc = w.recovs[r];
  const auto& cur = w.watches;
  auto presumed = rc.presumed;
  bool full = !rc.passed || cur != rc.last_live;
  for (const auto k : w.incs) {
    full |= !cur.contains(k) && !rc.presumed.contains(k);
  }
  if (full) {
    boost::container::flat_set<uint64_t> found(w.incs.begin(), w.incs.end());
    for (const auto& g : w.gws) {
      found.insert(g.inc);
      found.insert(g.lk->preds.begin(), g.lk->preds.end());
    }
    for (const auto inc : found) {
      if (!cur.contains(inc) && (lk_has_hints(w, inc) || w.incs.contains(inc))) {
	presumed.insert(inc);
      }
    }
  }
  for (auto i = presumed.begin(); i != presumed.end(); ) {
    i = !lk_has_hints(w, *i) && !w.incs.contains(*i) && !w.rwins.contains(*i) ?
      presumed.erase(i) : std::next(i);
  }
  return presumed;
}

/* (B′):  its gateway died:  an open it had is to be reclaimed from
 * `dead` (its index there `ci`);  its record's writes in flight lost */
void lk_reopen_at(LkClient& c, uint64_t dead, size_t ci)
{
  if (!cfg.open_records) {
    c.writes = 0;
    return;
  }
  if (c.open == 1 || c.open == 3) {
    c.reopen_inc = dead;
    c.reopen_ci = static_cast<uint8_t>(ci);
  }
  c.rec = 0;
  c.retire = 0;
}

/* (B′):  the window or grace of `dead` ended:  its open records dropped;
 * and R6's grace, (g-a):  the open access held for its clients' reclaims
 * (lk_end_held(), an expire naming it, as RGW's end_held() sends) */
void lk_drop_crecs(World& w, uint64_t dead)
{
  std::erase_if(w.crecs, [dead](const auto& k) { return k.first == dead; });
  w.windows_over.insert(dead);
  lk_end_held(w, dead);
}

void lk_end_held(World& w, uint64_t dead)
{
  if (auto i = w.head.opens.find(dead);
      i != w.head.opens.end() &&
      i->second.holds_access()) {
    fsio::expired_t e;
    e.add(dead);
    fsio::expire_out eo;
    cls_rgw_fsio_effects fx;
    if (fsio::expire(w.head, {RECOVERER, 1}, e, std::nullopt, eo, fx,
		     true) == 0) {
      apply_remove_head(w, fx);
    }
  }
}

/* a client loses what the record no longer holds for it */
void lk_lose(LkClient& c, bool locks)
{
  c.deleg = 0;
  c.deleg_unknown = 0;
  c.sure.fill(0);
  c.asks_again.fill(0);
  if (locks) {
    c.told.fill(0);
    c.stack.clear();
    c.reclaim = 0;
    c.deny = 0;
    c.deny_unknown = 0;
    c.from_inc = 0;		// R6:  its dead rows no longer its to reclaim
  }
}

/* FSIO_MODEL_R4_NLM:  a client whose gateway died before it reclaimed,
 * once a window has ended:  nobody told it anything, so it loses only what
 * the record no longer holds under `inc`, the gateway it came from, which
 * may serve again with its locks carried */
void lk_lose_dropped(const World& w, LkClient& c, uint64_t inc, size_t ci,
		     const lock_bytes& here = {})
{
  auto held = cfg.r4_nlm && w.head.lockf ?
    lk_held_at(w.head.lockf->table, inc, ci) : lock_bytes{};
  for (size_t b = 0; b < LOCK_BYTES; ++b) {
    held[b] = std::max(held[b], here[b]);
  }
  if (std::none_of(held.begin(), held.end(), [](auto b) { return b; })) {
    lk_lose(c, true);
    return;
  }
  for (size_t b = 0; b < LOCK_BYTES; ++b) {
    if (!held[b]) {
      c.told[b] = 0;
      c.unknown[b] = 0;
      c.retry[b] = 0;
    }
  }
}

/* FSIO_MODEL_R4_NLM:  a dead gateway's rows for a client hold ranges it
 * believes it holds and ranges it knows it lost (revoked there, their
 * generation's window to end):  it goes nowhere until that window ends (a
 * model limit) */
bool lk_partly_lost(const World& w, const Gw& g, size_t ci)
{
  if (!w.head.lockf) {
    return false;
  }
  const auto there = lk_held_at(w.head.lockf->table, g.inc, ci);
  const auto& c = g.lk->clients[ci];
  bool its = false, lost = false;
  for (size_t b = 0; b < LOCK_BYTES; ++b) {
    (c.told[b] && (!c.unknown[b] || c.retry[b]) ? its : lost) |=
      there[b] != 0;
  }
  return its && lost;
}

/* the reclaiming client's write (§9, R1, DECISIONS 2026-12-11):  what it
 * was told it holds, rebound from the dead incarnation's rows into its
 * own, in one write:  its own client and owner added, the locks taken,
 * the dead owner and delegation removed.  A conflict:  -EAGAIN */
rgw::fsio::lock_plan lk_reclaim_plan(const rgw::fsio::lock_table& t,
				     uint64_t inc, uint64_t pred, size_t ci,
				     const LkClient& c, uint32_t gen = 0,
				     uint32_t pred_gen = 0, bool upto = false)
{
  rgw::fsio::lock_plan p;
  rgw::fsio::lock_changes ch;
  std::vector<rgw::fsio::lock_row> dead_owners;
  bool found = false;
  /* FSIO_MODEL_R4, `upto`:  the predecessor's rows of every generation up
   * to `pred_gen` */
  for (const auto& e : t.clients) {
    bool match = e.second == lk_client_at(pred, ci, pred_gen);
    if (upto && !match) {
      for (uint32_t gg = 0; gg < std::min(pred_gen, R4_GEN_LIMIT + 1) && !match;
	   ++gg) {
	match = e.second == lk_client_at(pred, ci, gg);
      }
    }
    if (!match) {
      continue;
    }
    const auto drow = &e;
    found = true;
    for (const auto& [row, o] : t.owners()) {
      if (o.key.row == drow->first) {
	dead_owners.push_back(row);
	ch.remove_owners.push_back(row);
      }
    }
    for (const auto& dg : t.delegs) {
      if (dg.row == drow->first) {
	ch.remove_delegs.push_back(dg);
      }
    }
    for (const auto& n : t.denies) {
      if (n.row == drow->first) {
	ch.remove_denies.push_back(n);
      }
    }
  }
  const uint8_t deny = c.deny_unknown ? 0 : c.deny;
  /* only what it knows it holds:  a byte whose outcome it was not told
   * stays the dead row's, held for nobody */
  std::vector<std::pair<uint8_t, rgw::fsio::lock_range>> locks;
  if (cfg.lock_windows) {
    for (const auto& [type, r] : c.stack) {
      if (lk_certain(c, r)) {
	locks.emplace_back(type, r);
      }
    }
  } else {
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (c.told[b] && !c.unknown[b]) {
	locks.emplace_back(c.told[b], rgw::fsio::lock_range{b, 1, false});
      }
    }
  }
  if (!locks.empty() || deny) {
    /* its rows dropped, the window ended:  NO_GRACE, never a fresh grant
     * (a carry, from its own incarnation, has a check of its own) */
    const bool dead = pred != inc;
    if (dead && !found) {
      p.result = -ESRCH;
      return p;
    }
    /* and dropped between this plan and its write, an UNLOCK of each dead
     * owner, as the driver's rebind sends, makes the write ESTALE */
    for (const auto& row : dead_owners) {
      if (!dead) {
	break;
      }
      for (const auto& [type, r] : locks) {
	ch.lock_ops.push_back({rgw::fsio::lock_op::UNLOCK, row,
			       static_cast<rgw::fsio::lock_type>(type), r});
      }
    }
    const auto crow = t.next_row(inc);
    ch.add_clients[crow] = lk_client_at(inc, ci, gen);
    if (deny) {
      ch.add_denies.push_back({crow, ci + 1, deny});
    }
    if (!locks.empty()) {
      const rgw::fsio::lock_row orow{inc, crow.n + 1};
      auto key = lk_owner(ci);
      key.row = crow;
      ch.add_owners[orow] = key;
      for (const auto& [type, r] : locks) {
	ch.lock_ops.push_back({rgw::fsio::lock_op::LOCK, orow,
			       static_cast<rgw::fsio::lock_type>(type), r});
      }
    }
  }
  auto after = t;
  if (cls_rgw_fsio_lockf_delta{ch}.apply_to(after) < 0 || !after.consistent()) {
    p.result = -EAGAIN;
    return p;
  }
  p.changes = std::move(ch);
  return p;
}

/* FSIO_MODEL_R4_LATE:  the write under way, left in flight by its
 * gateway's presumption or stop */
void r4_leave_in_flight(Gw& g)
{
  auto& lk = *g.lk;
  if (!lk.write) {
    return;
  }
  const auto& wr = *lk.write;
  if (wr.phase == LkPhase::SEND) {
    LkLate l;
    l.handle = g.handle;
    l.in.incarnation = g.inc;
    if (wr.plan.changes) {
      l.in.delta = cls_rgw_fsio_lockf_delta{*wr.plan.changes};
    }
    l.in.waiting = wr.waiting;
    l.in.queue = wr.queue;
    l.in.seq = lk.seq;
    l.in.expired = wr.expired;
    if (wr.reclaims) {
      l.in.reclaims_from = wr.expired;
    }
    l.in.earlier = wr.earlier;
    if (!wr.earlier.empty()) {
      l.in.expired.insert(lk.unreleased_expired.begin(),
			  lk.unreleased_expired.end());
    }
    /* a row's number is used once its write is sent, landed or not (round
     * 16):  one it may yet add is not drawn again */
    if (!FSIO_SKIP_CHECK(R4_SENT_ROWS_ARE_USED)) {
      for (const auto& [row, c] : l.in.delta.add_clients) {
	lk.rows = std::max(lk.rows, row.n + 1);
      }
      for (const auto& [row, o] : l.in.delta.add_owners) {
	lk.rows = std::max(lk.rows, row.n + 1);
      }
    }
    lk.late.push_back(std::move(l));
  }
  lk.write.reset();
}

/* the opens of `dead` still on the head, which its rows' drop waits for:
 * those a peer's expiry can name, up to `last`, the last handle its pass
 * knew (round 16, H3);  skipped, any, a rearmed gateway's too, which is
 * round 15's text and which no peer can expire */
bool r4_opens_left(const World& w, uint64_t dead, uint64_t last)
{
  if (!cfg.r4_late || FSIO_SKIP_CHECK(R4_DROP_AFTER_OPENS)) {
    return false;
  }
  const auto o = w.head.opens.find(dead);
  if (o == w.head.opens.end() || !lk_holds_opens(w.head, dead)) {
    return false;
  }
  return FSIO_SKIP_CHECK(R4_DROP_WAITS_FOR_NAMED) ||
    (!o->second.handles.empty() && o->second.handles.begin()->first <= last);
}

/* its clients reopen */
void r4_opens_gone(World& w, uint64_t dead)
{
  for (auto& g : w.gws) {
    if (g.inc != dead) {
      continue;
    }
    if (g.alive && cfg.r4) {
      continue;			// a process that runs on:  its take-up's
    }
    for (auto& c : g.lk->clients) {
      if (c.open == 1 || c.open == 3) {
	lk_reopen_at(c, dead, &c - g.lk->clients.data());
	c.open = 0;
      }
    }
  }
}

std::optional<std::string> r4_expire_opens(
  World& w, uint64_t dead, uint64_t actor,
  uint64_t last = fsio::expired_t::EVERY)
{
  fsio::expire_out eo;
  cls_rgw_fsio_effects fx;
  fsio::expired_t expired;
  expired.add(dead, last);
  if (int e = fsio::expire(w.head, {actor, 1}, expired, std::nullopt, eo, fx);
      e < 0) {
    return fmt::format("gw{}'s opens' expiry returned {}", dead, e);
  }
  apply_remove_head(w, fx);
  if (lk_holds_opens(w.head, dead)) {
    return fmt::format("a drop of gw{}'s rows waits for opens its actor "
		       "cannot expire", dead);
  }
  r4_opens_gone(w, dead);
  return std::nullopt;
}

/* FSIO_MODEL_R4 (round 12, 3.4):  a recoverer's end of a window it runs,
 * in three steps:  declared_by in the key, conditional on the rearms its
 * pass read (a rearm since, or a generation past the window's bound:  it
 * gives the window up);  ENDED, the drop bounded by max_gen, the node
 * record's sweep and the window's removal;  the key's removal,
 * conditional the same way (failed:  declared_by stays for the gateway) */
std::optional<std::string> r4_recov_step(World& w, size_t r)
{
  auto& c = w.recovs[r];
  const auto dead = c.dead;
  auto reset = [&c] {
    c.kind = 0;
    c.dead = 0;
    c.plan = {};
  };
  auto rw = w.rwins.find(dead);
  auto key = w.r4keys.find(dead);
  const auto pr = c.pass_rearms.find(dead);
  const uint32_t read = pr == c.pass_rearms.end() ? 0 : pr->second;
  const bool runs = rw != w.rwins.end() && rw->second.ver == c.ver &&
    rw->second.state == RW_OPEN && rw->second.runner == c.inc;
  if (c.kind == 2) {
    if (!runs) {
      reset();
      return std::nullopt;
    }
    if (key != w.r4keys.end()) {
      if (key->second.rearms != read) {
	/* rearmed since its pass:  given up until its next pass reads the
	 * key again (round 12, repair 4) */
	c.pass_rearms.erase(dead);
	c.pass_gen.erase(dead);
	reset();
	return std::nullopt;
      }
      if (key->second.gen > rw->second.max_gen) {
	/* past the window's bound, no rearm since its pass:  the window
	 * re-adopted with the bound that pass read, its length afresh, so
	 * the newer generation gets a full window (the model's finding
	 * against round 12's repair 4, which gave the window up for good) */
	if (auto pg = c.pass_gen.find(dead);
	    pg != c.pass_gen.end() && pg->second > rw->second.max_gen) {
	  rw->second.max_gen = pg->second;
	  ++rw->second.ver;
	}
	c.pass_rearms.erase(dead);
	c.pass_gen.erase(dead);
	reset();
	return std::nullopt;
      }
      key->second.eb_writer = c.inc;
      key->second.eb_max = rw->second.max_gen;
    }
    c.kind = 3;
    return std::nullopt;
  }
  if (c.kind == 3) {
    if (!runs) {
      reset();
      return std::nullopt;
    }
    rw->second.state = RW_ENDED;
    ++rw->second.ver;
    const auto max_gen = rw->second.max_gen;
    lk_drop_crecs(w, dead);
    if (cfg.lock_failover || cfg.r4_nlm) {
      lk_lose_residue(w, dead, max_gen);
    }
    c.plan = lk_drop_plan_of(w, dead, true, max_gen);
    if (auto e = lk_drop_apply(w, c.inc, ++c.seq, dead, c.plan)) {
      return e;
    }
    lk_holders_of(w, dead, [&w, dead, max_gen](Gw& g) {
      for (size_t ci = 0; ci < g.lk->clients.size(); ++ci) {
	auto& cl = g.lk->clients[ci];
	/* what it has at this gateway past the window's bound */
	const auto here = w.head.lockf ?
	  lk_held_at(w.head.lockf->table, g.inc, ci) : lock_bytes{};
	/* not what a rearm since was granted, past the window's bound */
	if ((g.inc == dead && g.lk->gen <= max_gen) || cl.reclaim) {
	  if (cl.from_inc) {
	    lk_lose_dropped(w, cl, cl.from_inc, cl.from_ci, here);
	  } else if (cl.reclaim && g.lk->pred) {
	    lk_lose_dropped(w, cl, g.lk->pred, ci);
	  } else {
	    lk_lose(cl, true);
	  }
	} else if (cfg.r4_nlm && g.inc == dead && !cl.moved) {
	  /* it died between its revocation and its key's swap:  its kept
	   * locks' rows were of the generation dropped.  Failed over here, it
	   * keeps what it reclaimed since, and what is left to reclaim */
	  if (cl.from_inc) {
	    lk_lose_dropped(w, cl, cl.from_inc, cl.from_ci, here);
	  } else {
	    lk_lose_dropped(w, cl, dead, ci);
	  }
	}
      }
      /* its reclaim applied, the reply lost, then it died:  its rows are
       * there, unknown to it */
      if (!g.alive && g.lk->write && g.lk->write->applied &&
	  g.lk->write->reclaims) {
	g.lk->clients[g.lk->write->client].unknown.fill(1);
      }
    });
    w.swept.insert(dead);		// its node's record, before its key (a)
    w.rwins.erase(dead);
    c.kind = 4;
    c.plan = {};
    return std::nullopt;
  }
  if (key != w.r4keys.end() && key->second.rearms == read &&
      key->second.gen <= key->second.eb_max) {
    w.r4keys.erase(key);
    w.incs.erase(dead);
  }
  reset();
  return std::nullopt;
}

uint8_t lk_lapses(const World& w, uint64_t inc)
{
  auto g = std::find_if(w.gws.begin(), w.gws.end(),
			[inc](const Gw& g) { return g.inc == inc; });
  return g == w.gws.end() ? 0 : g->lk->lapses;
}

/* FSIO_MODEL_R6_REARM:  what a drop of `dead`'s rows takes from clients:
 * everything from those of a gateway that died, or that still runs
 * presumed dead, which its rearm will tell it;  from a successor's, what
 * they had not reclaimed.  One that serves has been told nothing */
void r6_lose_dropped(World& w, uint64_t dead)
{
  for (auto& g : w.gws) {
    const bool its = g.inc == dead && (!g.alive || g.zombie);
    if (!its && g.lk->pred != dead) {
      continue;
    }
    for (auto& cl : g.lk->clients) {
      if (!cl.moved && (its || cl.reclaim)) {
	lk_lose(cl, true);
      }
    }
  }
}

/* FSIO_MODEL_R6_REARM (inflight/fsio-r6-close.md §4.2):  a recoverer's end
 * of a window it runs, others between its steps:  declared_by in the key, if
 * it still has the rearms its pass read before its listing;  ENDED,
 * asserted;  the drops and the node's record;  the window and, on the
 * same condition, the key (failed:  left to a later window) */
std::optional<std::string> r6_recov_step(World& w, size_t r)
{
  auto& c = w.recovs[r];
  const auto dead = c.dead;
  auto reset = [&c] {
    c.kind = 0;
    c.dead = 0;
    c.plan = {};
  };
  auto rw = w.rwins.find(dead);
  auto key = w.r4keys.find(dead);
  const auto pr = c.pass_rearms.find(dead);
  const bool same = key != w.r4keys.end() && pr != c.pass_rearms.end() &&
    key->second.rearms == pr->second;
  const bool runs = rw != w.rwins.end() && rw->second.ver == c.ver &&
    rw->second.runner == c.inc;
  switch (c.kind) {
  case 2:
    if (!runs || (key != w.r4keys.end() && !same)) {
      c.pass_rearms.erase(dead);
      reset();
      return std::nullopt;
    }
    if (key != w.r4keys.end()) {
      key->second.eb_writer = c.inc;
    }
    c.kind = 3;
    return std::nullopt;
  case 3:
    if (!runs) {
      reset();
      return std::nullopt;
    }
    if (rw->second.lapses != lk_lapses(w, dead) && lk_lapses(w, dead)) {
      return fmt::format("gw{}'s window ends by the clock of an earlier lapse",
			 dead);
    }
    rw->second.state = RW_ENDED;
    c.ver = ++rw->second.ver;
    c.kind = 5;
    return std::nullopt;
  case 5:
    if (!runs) {
      reset();
      return std::nullopt;
    }
    if (cfg.lock_failover) {
      lk_lose_residue(w, dead);
    }
    lk_drop_crecs(w, dead);
    c.plan = lk_drop_plan_of(w, dead, true);
    if (auto e = lk_drop_apply(w, c.inc, ++c.seq, dead, c.plan)) {
      return e;
    }
    r6_lose_dropped(w, dead);
    w.swept.insert(dead);
    if (!window_in_key()) {
      w.rwins.erase(dead);
    }
    c.kind = 4;
    c.plan = {};
    return std::nullopt;
  default:
    if (window_in_key()) {
      if (!runs) {
	reset();
	return std::nullopt;
      }
      w.rwins.erase(dead);
    }
    if (same) {
      w.r4keys.erase(key);
      w.incs.erase(dead);
    }
    reset();
    return std::nullopt;
  }
}

/* FSIO_MODEL_R4:  the gateway's own window for its revoked generations
 * (everything below its live one):  created, or taken back from a
 * recoverer's OPEN window, its bound set to the revoked one;  a
 * recoverer's ENDED window (its runner always listed) is left to it, the
 * generations kept until it is gone */
void r4_own_window(World& w, Gw& g)
{
  if (g.lk->gen == 0) {
    return;
  }
  const uint32_t revoked = g.lk->gen - 1;
  auto rw = w.rwins.find(g.inc);
  if (rw == w.rwins.end()) {
    w.rwins[g.inc] = RWin{RW_OPEN, g.inc, 1, revoked};
    g.lk->revoked = 0;
    return;
  }
  if (rw->second.state == RW_OPEN) {
    /* (t1), 2026-12-14:  its revoked bound, whatever the window held (one
     * adopted while it was listed read its live generation) */
    rw->second.runner = g.inc;
    rw->second.max_gen = revoked;
    ++rw->second.ver;
    g.lk->revoked = 0;
    return;
  }
  g.lk->revoked = 1;
  g.lk->revoked_max = std::max(g.lk->revoked_max, revoked);
}

/* a client loses what its gateway granted it;  what one failed over here
 * has yet to reclaim the gateway never granted, and it keeps that claim */
void r4_lose_granted(const World& w, LkClient& c)
{
  if (c.from_inc && w.head.lockf) {
    const auto owed = lk_held_at(w.head.lockf->table, c.from_inc, c.from_ci);
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (owed[b] && c.retry[b]) {
	continue;			// sent, not answered:  asked again
      }
      if (!owed[b] || c.unknown[b]) {
	c.told[b] = 0;
      }
      c.unknown[b] = 0;
      c.retry[b] = 0;
      c.sure[b] = 0;
      c.asks_again[b] = 0;
    }
    return;
  }
  lk_lose(c, true);
  c.unknown.fill(0);
  c.doubt.clear();
  c.retry.fill(0);
}

/* FSIO_MODEL_R4:  a revocation of everything:  its clients told (they
 * hold nothing), its coordinator's memory forgotten, the next generation
 * in memory;  the key's swap waits for a renewed lease (the rearm) */
void r4_revoke_all(const World& w, Gw& g)
{
  auto& lk = *g.lk;
  /* stage 3 (K2c):  an NLM gateway keeps its granted locks, their rows
   * under this generation until the carry */
  const bool nlm = cfg.r4_nlm && lk.node == 1;
  for (auto& c : lk.clients) {
    c.waiting.clear();
    /* what it believes it holds, or its gateway keeps (round 15, M2):  not
     * what one failed over here has yet to reclaim, which this gateway
     * never granted */
    if ((cfg.lock_failover || nlm) && !c.moved) {
      const auto owed = c.from_inc && w.head.lockf ?
	lk_held_at(w.head.lockf->table, c.from_inc, c.from_ci) : lock_bytes{};
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	/* a reclaim not answered:  the client still believes in the lock;
	 * an NLM gateway keeps what it knows it granted, a call in flight
	 * over it or not */
	c.kept[b] = owed[b] ? 0 :
	  !c.unknown[b] || (!nlm && c.retry[b]) ? c.told[b] :
	  FSIO_SKIP_CHECK(R4_KEEPS_UNDER_A_CALL) ? 0 : c.sure[b];
      }
    }
    if (nlm) {
      continue;
    }
    r4_lose_granted(w, c);
  }
  if (nlm) {
    lk.nlm_locks_kept_at_revocation = 1;
    lk.nlm_locks_kept_gen = lk.gen;
  }
  lk.own_end.reset();
  lk.copy.reset();
  lk.cached = false;
  lk.rec.reset();
  lk.waits = {};
  lk.wake = 0;
  lk.wake_deltas.clear();
  lk.wake_bare = 0;
  ++lk.gen;
}

/* FSIO_MODEL_R4 stage 3:  a peer acted:  everything revoked, NLM
 * included, ganesha's SAL entries released (n1);  no carry */
void r4_revoke_nlm(const World& w, Gw& g)
{
  for (auto& c : g.lk->clients) {
    c.kept.fill(0);
    if (!c.moved) {
      r4_lose_granted(w, c);
      c.waiting.clear();
    }
  }
  g.lk->nlm_locks_kept_at_revocation = 0;
}

/* FSIO_MODEL_R4 stage 2:  `inc` a live incarnation newer than g in g's
 * node's record:  on g's node, listed, its node record not swept of it
 * (round 12, 3.4, the superseded test;  (b3), 2026-12-14:  the older of
 * two stops) */
bool r4_live_in_node(const World& w, const Gw& g, uint64_t inc)
{
  return inc > g.inc && w.watches.contains(inc) && !w.swept.contains(inc) &&
    std::any_of(w.gws.begin(), w.gws.end(), [&g, inc](const Gw& o) {
      return o.inc == inc && o.alive && !o.zombie &&
	o.lk->node == g.lk->node;
    });
}

/* round 17 (DECISIONS 2026-12-16):  see the action */
std::optional<std::string> r4_take_up(World& w, Gw& g)
{
  auto& lk = *g.lk;
  lk.take_up = 0;
  const auto old = hd(g);
  const bool skip = FSIO_SKIP_CHECK(R4_REARM_REJOINS);
  if (!skip) {
    ++g.handle;
    m_take_up(w.head, old, hd(g), g.seq + 1);
    ++g.seq;
  }
  if (w.head.opens.contains(g.inc)) {	// its own pass:  by its hints
    fsio::expired_t left;
    left.add(g.inc, old.handle);
    fsio::expire_out eo;
    cls_rgw_fsio_effects fx;
    if (int e = fsio::expire(w.head, {g.inc, 0}, left, std::nullopt, eo,
			     fx); e < 0) {
      return fmt::format("gw{}'s self-expiry returned {}", g.inc, e);
    }
    apply_remove_head(w, fx);
  }
  if (skip) {
    /* librgw's one handle on the file, with the opens its clients have:
     * every one stale */
    lk.stale_handle = std::any_of(
      lk.clients.begin(), lk.clients.end(),
      [](const auto& c) { return c.open == 1 || c.open == 3; });
    return std::nullopt;
  }
  for (auto& c : lk.clients) {
    if (c.open != 1 && c.open != 3) {
      continue;
    }
    const auto* ho = w.head.find(hd(g));
    if (ho) {
      if (const auto b = ho->chunk_sets.find(c.cs);
	  b != ho->chunk_sets.end() && b->second.readers) {
	continue;
      }
    }
    /* a peer's expiry took every read of the handle's at once:  each
     * client's is joined again */
    std::vector<LkClient*> ended;
    for (auto& d : lk.clients) {
      if (d.open != 1 && d.open != 3) {
	continue;
      }
      fsio::join_in in{hd(g), 0, false, w.nonce_for_join(), 10, w.dead_for(g)};
      fsio::join_out out;
      cls_rgw_fsio_effects fx;
      const auto save = w.head;
      const int r = counted_join(w.head, g, in, out, fx);
      if ((r == -CLS_RGW_ERR_FSIO_CONFLICT && cfg.lock_delegs) ||
	  (r == -CLS_RGW_ERR_FSIO_SHARE_DENIED && cfg.lock_denies)) {
	w.head = save;
	ended.push_back(&d);		// an error:  its client may open again
	continue;
      }
      if (r < 0) {
	return fmt::format("gw{}'s join at its take-up returned {}", g.inc, r);
      }
      w.took_nonce();
      d.cs = out.bound;
    }
    for (auto* d : ended) {
      d->open = 0;
    }
    break;
  }
  return std::nullopt;
}

/* FSIO_MODEL_R4 stage 2:  superseded, it stops:  unwatched, nothing
 * healed;  its clients' state gone with it, as a zombie's stop */
void r4_stop(World& w, Gw& g)
{
  w.watches.erase(g.inc);
  g.alive = false;
  g.zombie = 0;
  g.lk->rearmed = 1;
  g.lk->rearm_step = 0;
  for (auto& c : g.lk->clients) {
    c.kept.fill(0);
    if (c.moved) {
      continue;
    }
    c.gone = 1;
    c.from_inc = 0;
    c.told.fill(0);
    c.stack.clear();
    c.unknown.fill(1);
    c.deleg = 0;
    c.deleg_unknown = 1;
    c.deny = 0;
    c.deny_unknown = 1;
    c.waiting.clear();
    c.reclaim = 0;
  }
}

bool r4_superseded(const World& w, const Gw& g)
{
  return std::any_of(w.gws.begin(), w.gws.end(), [&w, &g](const Gw& o) {
    return r4_live_in_node(w, g, o.inc);
  });
}

/* FSIO_MODEL_R4 stage 5 ((x1)):  the kept-state carry's deltas, its kept
 * releases first, against the table they leave;  `missing`, a kept lock
 * not held there under the revoked generation:  nothing is applied */
struct R4Carry {
  bool missing = false;
  std::vector<cls_rgw_fsio_lockf_delta> deltas;
  std::optional<std::string> error;
};
R4Carry r4_carry_plan(const cls_rgw_fsio_head& h, uint64_t inc,
		      const std::vector<LkClient>& clients, uint32_t gen,
		      uint32_t kept_gen,
		      const std::vector<cls_rgw_fsio_lockf_delta>& unreleased)
{
  R4Carry p;
  /* with failover, what this gateway granted and kept:  for a client gone
   * to another too, which it does not know (round 15, M2) */
  auto here = [](const LkClient& c) {
    auto v = c;
    if (cfg.lock_failover || cfg.r4_nlm) {
      v.told = c.kept;
      v.unknown.fill(0);
    }
    return v;
  };
  rgw::fsio::lock_table t = h.lockf ? h.lockf->table : rgw::fsio::lock_table{};
  const auto kept = r4_resolve_undos(h, unreleased);
  for (const auto& d : kept) {
    if (d.apply_to(t) < 0) {
      p.error = fmt::format("gw{}'s carry:  a kept release failed", inc);
      return p;
    }
  }
  /* an unanswered downgrade's range:  what the record has, its write
   * applied whole or not at all and, its handle gone, never to come */
  auto kept_of = [&](size_t ci) {
    auto v = here(clients[ci]);
    if (FSIO_SKIP_CHECK(R4_KEEPS_UNDER_A_CALL) ||
	FSIO_SKIP_CHECK(R4_DOWNGRADE_BY_RECORD)) {
      return v;
    }
    const auto held = lk_held_gen(t, inc, ci, kept_gen);
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (v.asks_again[b] && !clients[ci].moved) {
	v.told[b] = std::max(v.told[b], held[b]);
      }
    }
    return v;
  };
  for (size_t ci = 0; ci < clients.size(); ++ci) {
    const auto c = kept_of(ci);
    const auto row = lk_row_at(t, inc, ci, kept_gen);
    for (size_t b = 0; b < LOCK_BYTES; ++b) {
      if (!c.told[b] || c.unknown[b]) {
	continue;
      }
      uint8_t held = 0;
      if (row) {
	const auto [s, e] = t.coverage().get_containing_range(
	  rgw::fsio::lock_pos::byte(b), rgw::fsio::lock_pos::span(1));
	for (auto j = s; j != e; ++j) {
	  for (const auto& [h, n] : j.get_val()) {
	    if (h.owner == *row) {
	      held = std::max(held, static_cast<uint8_t>(h.type));
	    }
	  }
	}
      }
      /* per range (round 15, M2):  a failover's reclaims take a row's
       * ranges one by one;  skipped, the row alone is checked */
      /* or carried already:  an earlier try applied, its reply lost
       * (round 15, M3) */
      if (!FSIO_SKIP_CHECK(R4_CARRY_COUNTS_CARRIED) &&
	  lk_held_gen(t, inc, ci, gen)[b] >= c.told[b]) {
	continue;
      }
      p.missing |= FSIO_SKIP_CHECK(R4_CARRY_CHECKS_RANGES) ? !row :
	held < c.told[b];
    }
  }
  if (FSIO_SKIP_CHECK(R4_CARRY_HELD_CHECK)) {
    p.missing = false;
  }
  if (p.missing) {
    return p;
  }
  p.deltas = kept;
  for (size_t ci = 0; ci < clients.size(); ++ci) {
    const auto c = kept_of(ci);
    /* carried by that earlier try, whole (one exec) */
    const auto live = lk_held_gen(t, inc, ci, gen);
    if (std::any_of(live.begin(), live.end(), [](auto b) { return b; })) {
      continue;
    }
    if (FSIO_SKIP_CHECK(R4_KEPT_STATE_CARRY)) {
      continue;
    }
    if ((cfg.lock_failover || cfg.r4_nlm) &&
	std::none_of(c.told.begin(), c.told.end(), [](auto b) { return b; })) {
      continue;			// nothing kept:  nothing of its touched
    }
    auto r = lk_reclaim_plan(t, inc, inc, ci, c, gen, kept_gen);
    if (r.result < 0) {
      p.error = fmt::format("gw{}'s carry for client{} returned {}", inc,
			    ci + 1, r.result);
      return p;
    }
    if (!r.changes) {
      continue;
    }
    cls_rgw_fsio_lockf_delta d{*r.changes};
    if (d.apply_to(t) < 0) {
      p.error = fmt::format("gw{}'s carry for client{} does not apply", inc,
			    ci + 1);
      return p;
    }
    p.deltas.push_back(std::move(d));
  }
  return p;
}

/* FSIO_MODEL_R4_LATE:  an exec in flight lands.  Its reply goes to a
 * gateway that forgot it:  no WAKE, the periodic re-checks stand for it */
std::optional<std::string> r4_late_lands(World& w, LkLate l)
{
  if (l.expire) {
    const auto dead = l.in.incarnation;
    const bool had = lk_holds_opens(w.head, dead);
    fsio::expired_t expired;
    expired.add(dead, l.handle);
    fsio::expire_out eo;
    cls_rgw_fsio_effects fx;
    if (int e = fsio::expire(w.head, {RECOVERER, 1}, expired, std::nullopt,
			     eo, fx); e < 0) {
      return fmt::format("gw{}'s opens' expiry returned {}", dead, e);
    }
    apply_remove_head(w, fx);
    /* a serving gateway's clients are not told */
    const bool live = std::any_of(w.gws.begin(), w.gws.end(),
				  [dead](const Gw& g) {
      return g.inc == dead && g.alive && !g.zombie;
    });
    if (!live && had && !lk_holds_opens(w.head, dead)) {
      r4_opens_gone(w, dead);
    }
    return std::nullopt;
  }
  if (l.carry) {
    auto plan = r4_carry_plan(w.head, l.in.incarnation, l.clients, l.gen,
			      l.kept_gen, l.in.earlier);
    if (plan.missing || plan.error) {
      return std::nullopt;		// refused, nothing applied
    }
    l.in.earlier = std::move(plan.deltas);
  } else if (r4_adds(l.in) && !FSIO_SKIP_CHECK(R4_GRANT_UNDER_OPEN) &&
	     !r4_under_open(w.head, {l.in.incarnation, l.handle})) {
    return std::nullopt;
  }
  fsio::lockf_out out;
  cls_rgw_fsio_effects fx;
  const auto before = w.head;
  /* a carry's kept releases are resolved in its plan;  its own locks are
   * no undo's */
  if ((l.carry ? fsio::lockf_apply(w.head, l.in, out, fx) :
       lockf_exec(w.head, l.in, out, fx)) < 0 || out.refused) {
    w.head = before;
    return std::nullopt;
  }
  apply_remove_head(w, fx);
  if (l.in.delta.shrinks() ||
      std::any_of(l.in.earlier.begin(), l.in.earlier.end(),
		  [](const auto& d) { return d.shrinks(); })) {
    for (auto& o : w.gws) {
      o.lk->wake_lost = 1;
    }
  }
  return std::nullopt;
}

/* a takeover's two steps, §3.7:  the dead writers' opens removed on the
 * head, then their chunks fenced */
void lk_finalizing(World& w, uint64_t dead)
{
  if (cfg.lock_mandatory) {
    w.finalizing.insert(dead);
  }
}

/* every chunk fenced:  its writes still in flight fail, -EIO */
void lk_fence(World& w, uint64_t dead)
{
  w.finalizing.erase(dead);
  for (auto& g : w.gws) {
    if (g.inc != dead) {
      continue;
    }
    for (auto& c : g.lk->clients) {
      if (c.io == 1) {
	c.io = 2;
      }
    }
  }
}

void lock_actions(const World& w0, size_t gi, std::vector<Action>& acts)
{
  const auto& g0 = w0.gws[gi];
  const auto& lk0 = *g0.lk;
  for (size_t ci = 0; ci < lk0.clients.size(); ++ci) {
    if (lk0.clients[ci].io == 1) {	// sent:  its gateway's death is no matter
      acts.push_back({fmt::format("{} write lands", lk_name(g0, ci)),
	  [gi, ci](World& w) { return lk_land(w, w.gws[gi], ci); }});
    }
  }
  for (auto dead : w0.finalizing) {
    if (gi == 0) {
      acts.push_back({fmt::format("gw{}'s chunks fenced", dead),
	  [dead](World& w) {
	    lk_fence(w, dead);
	    return std::optional<std::string>{};
	  }});
    }
  }
  /* §9 (R1):  a dead gateway's takeover drops its waiting listing;  its
   * window's end, every row of its left, its delegations among them
   * (DECISIONS 2026-12-12).  Neither waits on a live gateway:  a stand-in
   * actor writes */
  if (gi == 0 && w0.head.lockf && w0.recovs.empty()) {
    const auto& l = *w0.head.lockf;
    for (const auto& s : w0.gws) {
      for (auto dead : {s.alive ? 0 : s.inc, s.lk->pred}) {
	if (!dead) {
	  continue;
	}
	/* its FSIO opens expired too (fsio_expire), its clients' opens with
	 * them;  their reclaim reopens */
	if (l.waiting.contains(dead) ||
	    lk_holds_opens(w0.head, dead)) {
	  acts.push_back({fmt::format("gw{} taken over", dead),
	      [dead](World& w) {
		const auto& v = w.head.lockf->version;
		if (auto e = lk_drop(w, RECOVERER,
				     v.incarnation == RECOVERER ? v.seq + 1 : 1,
				     dead, false)) {
		  return e;
		}
		if (lk_holds_opens(w.head, dead)) {
		  fsio::expire_out eo;
		  cls_rgw_fsio_effects fx;
		  if (int r = fsio::expire(w.head, {RECOVERER, 1}, {dead},
					   std::nullopt, eo, fx); r < 0) {
		    return std::optional<std::string>{
		      fmt::format("gw{}'s opens' expiry returned {}", dead, r)};
		  }
		  apply_remove_head(w, fx);
		  if (auto e = lk_finalize(w, dead, {RECOVERER, 1})) {
		    return e;
		  }
		  lk_finalizing(w, dead);
		}
		lk_holders_of(w, dead, [dead](Gw& g) {
		  for (auto& c : g.lk->clients) {
		    /* nothing of its clients' state taken:  its delegations
		     * held too (DECISIONS 2026-12-12) */
		    /* the dead gateway's own clients' opens:  expired */
		    if (g.inc == dead && !(g.alive && cfg.r4) &&
			(c.open == 1 || c.open == 3)) {
		      lk_reopen_at(c, dead, &c - g.lk->clients.data());
		      c.open = 0;
		    }
		  }
		});
		return std::optional<std::string>{};
	      }});
	}
	const bool rows = std::any_of(l.table.clients.begin(),
				      l.table.clients.end(), [dead](const auto& c) {
					return c.first.incarnation == dead;
				      });
	/* a live restart's grace ends its predecessor's;  a restart that died
	 * in its grace leaves both to their windows (the node's record holds
	 * every predecessor not yet swept) */
	if (rows && !s.alive) {
	  acts.push_back({fmt::format("gw{}'s window ends", dead),
	      [dead](World& w) {
		lk_drop_crecs(w, dead);
		const auto& v = w.head.lockf->version;
		if (auto e = lk_drop(w, RECOVERER,
				     v.incarnation == RECOVERER ? v.seq + 1 : 1,
				     dead, true)) {
		  return e;
		}
		lk_holders_of(w, dead, [](Gw& g) {
		  for (auto& c : g.lk->clients) {
		    lk_lose(c, true);
		  }
		});
		return std::optional<std::string>{};
	      }});
	}
      }
    }
  }
  /* R6 (DECISIONS 2026-12-12):  a dead gateway's client fails over to a
   * live one, reclaiming there while its reclaim window is open */
  if (gi == 0 && cfg.lock_failover) {
    for (size_t xi = 0; xi < w0.gws.size(); ++xi) {
      const auto& x = w0.gws[xi];
      /* FSIO_MODEL_R4:  or of one presumed dead and still running, which
       * the client cannot reach:  it may yet rearm */
      const bool running = cfg.r4 && x.alive && x.zombie && !x.lk->rearm_step;
      if ((x.alive && !running) || !x.lk->preds.empty()) {
	continue;
      }
      for (size_t ci = 0; ci < x.lk->clients.size(); ++ci) {
	const auto& c = x.lk->clients[ci];
	bool known = false;
	for (size_t b = 0; b < LOCK_BYTES; ++b) {
	  known |= running ? c.kept[b] : c.told[b] && !c.unknown[b];
	}
	if (c.moved || c.from_inc || !(known || (c.deny && !c.deny_unknown))) {
	  continue;
	}
	for (size_t yi = 0; yi < w0.gws.size(); ++yi) {
	  const auto& y = w0.gws[yi];
	  /* not onto a successor still in its grace:  its clients' reclaims
	   * of its predecessor stay apart from this one's */
	  if (yi == xi || !y.alive || y.zombie || y.lk->pred) {
	    continue;
	  }
	  /* back to the one it came from:  an action of that gateway's */
	  if (cfg.r4_nlm && !x.alive &&
	      (c.home_inc == y.inc || lk_partly_lost(w0, x, ci))) {
	    continue;
	  }
	  acts.push_back({fmt::format("{} fails over to gw{}", lk_name(x, ci),
				      y.inc),
	      [xi, yi, ci, running](World& w) {
		auto& from = w.gws[xi];
		auto c = from.lk->clients[ci];
		auto& left = from.lk->clients[ci];
		left = LkClient{};
		left.moved = 1;
		left.open = 2;
		if (running) {
		  if (from.lk->nlm_locks_kept_at_revocation) {
		    left.kept = c.kept;	// its gateway does not know
		  }
		  /* what its window's end took already is lost, NO_GRACE */
		  const auto held = w.head.lockf ?
		    lk_held_at(w.head.lockf->table, from.inc, ci) :
		    lock_bytes{};
		  for (size_t b = 0; b < LOCK_BYTES; ++b) {
		    const auto believed = c.retry[b] ? c.told[b] : c.kept[b];
		    c.told[b] = held[b] ? believed : 0;
		    /* under a call not answered, applied or not, or yet to
		     * land:  more may be there than it reclaims */
		    c.unknown[b] = c.told[b] && (held[b] != c.told[b] ||
		      std::any_of(from.lk->late.begin(), from.lk->late.end(),
				  [b](const LkLate& l) {
			return !l.carry && !l.expire &&
			  std::any_of(l.in.delta.lock_ops.begin(),
				      l.in.delta.lock_ops.end(),
				      [b](const auto& op) {
					return lk_covers(op.range, b);
				      });
		      }));
		    c.retry[b] = c.unknown[b];
		  }
		} else if (cfg.r4_nlm) {
		  /* or taken while its gateway ran on, dead since */
		  const auto held = w.head.lockf ?
		    lk_held_at(w.head.lockf->table, from.inc, ci) :
		    lock_bytes{};
		  for (size_t b = 0; b < LOCK_BYTES; ++b) {
		    if (!held[b] && !c.unknown[b]) {
		      c.told[b] = 0;
		    }
		  }
		}
		c.kept.fill(0);
		c.sure.fill(0);		// its reclaims' from here
		c.asks_again.fill(0);
		c.home_inc = from.inc;
		c.home_ci = static_cast<uint8_t>(ci);
		c.from_inc = from.inc;
		c.from_ci = static_cast<uint8_t>(ci);
		lk_reopen_at(c, from.inc, ci);
		c.open = 0;
		c.io = 0;
		c.waiting.clear();
		/* its delegation held across the death, to reclaim
		 * (DECISIONS 2026-12-12) */
		c.reclaim = 1;
		w.gws[yi].lk->clients.push_back(c);
		return std::optional<std::string>{};
	      }});
	}
      }
    }
  }
  /* the same, by two recoverers, each a decision from a read, then the
   * write of what it planned (DECISIONS 2026-12-12) */
  /* FSIO_MODEL_PASSES:  a dead incarnation's watch lapses;  a recoverer
   * passes, available where the pass changes what it knows */
  if (gi == 0 && cfg.passes) {
    for (const auto inc : w0.watches) {
      if (std::any_of(w0.gws.begin(), w0.gws.end(), [inc](const Gw& g) {
	    return g.inc == inc && g.alive &&
	      (!g.zombie || g.lk->rearm_step);
	  })) {
	continue;
      }
      acts.push_back({fmt::format("gw{}'s watch lapses", inc),
	  [inc](World& w) {
	    w.watches.erase(inc);
	    return std::optional<std::string>{};
	  }});
    }
    for (size_t r = 0; r < w0.recovs.size(); ++r) {
      const auto& rc = w0.recovs[r];
      auto presumed = lk_pass_presumes(w0, r);
      /* FSIO_MODEL_R4:  a pass also reads the keys anew:  available while
       * a presumed incarnation's reading would change (a pass recurs in
       * the code, rgw_fsio_expirer_interval) */
      bool reread = false;
      if (cfg.r4 || cfg.r6_rearm) {
	for (const auto inc : presumed) {
	  auto k = w0.r4keys.find(inc);
	  const uint32_t ra = k == w0.r4keys.end() ? 0 : k->second.rearms;
	  const uint32_t gn = k == w0.r4keys.end() ? R4_ALL_GENS : k->second.gen;
	  auto pr = rc.pass_rearms.find(inc);
	  auto pg = rc.pass_gen.find(inc);
	  reread |= pr == rc.pass_rearms.end() || pr->second != ra ||
	    pg == rc.pass_gen.end() || pg->second != gn;
	}
      }
      if (rc.passed && rc.last_live == w0.watches && rc.presumed == presumed &&
	  !reread) {
	continue;
      }
      acts.push_back({fmt::format("recoverer{} passes", r + 1),
	  [r, presumed = std::move(presumed)](World& w) {
	    auto& c = w.recovs[r];
	    c.presumed = presumed;
	    c.last_live = w.watches;
	    c.passed = 1;
	    if (cfg.r4 || cfg.r6_rearm) {
	      /* the keys read before the listing (X29):  each presumed
	       * incarnation's rearms as the pass found them */
	      c.pass_rearms.clear();
	      c.pass_gen.clear();
	      for (const auto inc : presumed) {
		auto k = w.r4keys.find(inc);
		c.pass_rearms[inc] = k == w.r4keys.end() ? 0 : k->second.rearms;
		c.pass_gen[inc] = k == w.r4keys.end() ? R4_ALL_GENS :
		  k->second.gen;
		if (auto o = w.head.opens.find(inc); o != w.head.opens.end() &&
		    !o->second.handles.empty() && !w.watches.contains(inc)) {
		  auto& last = c.pass_handle[inc];
		  last = std::max(last, o->second.handles.rbegin()->first);
		}
	      }
	    }
	    return std::optional<std::string>{};
	  }});
    }
  }
  /* R6's grace, (g-a):  an expiry after `dead`'s window ended (a join
   * naming it, a late pass) holds access that no window will end:  a pass
   * finds it with neither key nor window, and ends it */
  for (const auto dead : w0.windows_over) {
    const auto i = w0.head.opens.find(dead);
    if (gi != 0 || i == w0.head.opens.end() || !i->second.holds_access() ||
	w0.watches.contains(dead)) {
      continue;
    }
    acts.push_back({fmt::format("a pass ends gw{}'s held access", dead),
	[dead](World& w) {
	  lk_end_held(w, dead);
	  return std::optional<std::string>{};
	}});
  }
  /* FSIO_MODEL_LOCK_WRITERS:  the session of a dead incarnation that
   * neither a gateway nor its successor's grace stands for any longer, or
   * with no lock record, which the one recoverer's takeover above needs:
   * a pass finds it by its open hint, as any unlisted incarnation's */
  if (gi == 0 && cfg.lock_writers && lk_in_session(w0)) {
    for (const auto& [dead, o] : w0.head.opens) {
      if (w0.watches.contains(dead) || !lk_holds_opens(w0.head, dead) ||
	  std::any_of(w0.gws.begin(), w0.gws.end(), [&w0, dead](const Gw& g) {
	    return (g.inc == dead && g.alive) ||
	      ((g.inc == dead || g.lk->pred == dead) &&
	       (w0.head.lockf || !w0.recovs.empty()));
	  })) {
	continue;
      }
      acts.push_back({fmt::format("a pass finalizes gw{}'s session", dead),
	  [dead](World& w) -> std::optional<std::string> {
	    fsio::expire_out eo;
	    cls_rgw_fsio_effects fx;
	    if (int r = fsio::expire(w.head, {RECOVERER, 1}, {dead},
				     std::nullopt, eo, fx); r < 0) {
	      return fmt::format("gw{}'s opens' expiry returned {}", dead, r);
	    }
	    apply_remove_head(w, fx);
	    r4_opens_gone(w, dead);	// its clients reopen
	    return lk_finalize(w, dead, {RECOVERER, 1});
	  }});
    }
  }
  /* with no reclaim windows modelled, the window's end of a dead gateway
   * that left opens and no lock rows:  one with rows ends below */
  for (const auto& [dead, o] : w0.head.opens) {
    if (gi != 0 || cfg.reclaim_windows ||
	(!o.holds_access() && !lk_session_waits(w0, dead)) ||
	w0.windows_over.contains(dead) ||
	std::any_of(w0.gws.begin(), w0.gws.end(), [dead](const Gw& g) {
	  return g.alive && (g.inc == dead || g.lk->pred == dead);
	}) ||
	(w0.head.lockf &&
	 std::any_of(w0.head.lockf->table.clients.begin(),
		     w0.head.lockf->table.clients.end(),
		     [dead](const auto& c) {
	   return c.first.incarnation == dead;
	 }))) {
      continue;
    }
    acts.push_back({fmt::format("gw{}'s window ends, no rows", dead),
	[dead](World& w) {
	  lk_drop_crecs(w, dead);
	  return std::optional<std::string>{};
	}});
  }
  /* FSIO invariant 18:  a dead incarnation's session its takeover left,
   * finalized once it is declared dead */
  for (const auto dead : w0.dead()) {
    if (gi != 0 || w0.watches.contains(dead) || !declared(w0, dead) ||
	!lk_session_waits(w0, dead)) {
      continue;
    }
    acts.push_back({fmt::format("a pass finalizes gw{}'s session, declared "
				"dead", dead),
	[dead](World& w) { return lk_finalize(w, dead, {RECOVERER, 1}); }});
  }
  /* a dead incarnation has its window even with no lock record (DECISIONS
   * 2026-12-13).
   * FSIO_MODEL_LOCK_WRITERS:  a pass goes by its open hints, so a dead
   * writer's session is finalized with no lock record either */
  if (gi == 0 && !w0.recovs.empty() &&
      (w0.head.lockf || cfg.reclaim_windows ||
       (cfg.lock_writers && lk_in_session(w0)))) {
    static const cls_rgw_fsio_lockf no_lockf;
    const auto& l = w0.head.lockf ? *w0.head.lockf : no_lockf;
    for (size_t r = 0; r < w0.recovs.size(); ++r) {
      const auto& rc = w0.recovs[r];
      const auto who = fmt::format("recoverer{}", r + 1);
      const auto ph = rc.pass_handle.find(rc.dead);
      const uint64_t last = ph == rc.pass_handle.end() ? 0 : ph->second;
      if (rc.kind == 3 && r4_opens_left(w0, rc.dead, last)) {
	acts.push_back({fmt::format("{}: gw{}'s opens expired first", who,
				    rc.dead),
	    [dead = rc.dead, inc = rc.inc, last](World& w) {
	      return r4_expire_opens(w, dead, inc, last);
	    }});
	continue;
      }
      if (rc.kind) {
	acts.push_back({fmt::format("{}: gw{} {}", who, rc.dead,
				    rc.kind == 1 ? "taken over" :
				    !ends_by_key() || rc.kind == 3 ?
				    "window ends" :
				    rc.kind == 2 ? "writes declared_by" :
				    rc.kind == 5 ? "rows dropped" :
				    "key removed"),
	    [r, last](World& w) -> std::optional<std::string> {
	      auto& c = w.recovs[r];
	      if (ends_by_key() && c.kind >= 2) {
		return cfg.r4 ? r4_recov_step(w, r) : r6_recov_step(w, r);
	      }
	      const auto dead = c.dead;
	      const bool all = c.kind == 2;
	      if (cfg.reclaim_windows && all) {
		/* R6:  ENDED, asserting the version read and that it still
		 * runs it;  a successor's takeover or an adoption between
		 * fails it, and nothing is dropped */
		auto rw = w.rwins.find(dead);
		if (rw == w.rwins.end() || rw->second.ver != c.ver ||
		    rw->second.state != RW_OPEN || rw->second.runner != c.inc) {
		  c.kind = 0;
		  c.dead = 0;
		  c.plan = {};
		  return std::optional<std::string>{};
		}
		rw->second.state = RW_ENDED;
		++rw->second.ver;
		lk_lose_residue(w, dead);	// failed-over clients' unreclaimed
		lk_drop_crecs(w, dead);		// (B′)
		/* then the drop, from the record as it is now */
		c.plan = lk_drop_plan_of(w, dead, true);
	      }
	      if (auto e = lk_drop_apply(w, c.inc, ++c.seq, dead, c.plan)) {
		return e;
	      }
	      /* FSIO_MODEL_R6_REARM:  its opens up to the last handle its pass
	       * saw, as the driver's pass expires them (fsio_expire_hint's
	       * last_handle):  one opened after a rearm is newer */
	      const uint64_t upto = cfg.r6_rearm && last ? last :
		fsio::expired_t::EVERY;
	      if (!all && lk_holds_opens(w.head, dead)) {
		fsio::expire_out eo;
		cls_rgw_fsio_effects fx;
		fsio::expired_t expired;
		expired.add(dead, upto);
		if (int e = fsio::expire(w.head, {c.inc, 1}, expired,
					 std::nullopt, eo, fx); e < 0) {
		  return std::optional<std::string>{
		    fmt::format("gw{}'s opens' expiry returned {}", dead, e)};
		}
		apply_remove_head(w, fx);
		if (auto e = lk_finalize(w, dead, {c.inc, 1})) {
		  return e;
		}
		lk_finalizing(w, dead);
	      }
	      lk_holders_of(w, dead, [dead, all, upto](Gw& g) {
		for (auto& cl : g.lk->clients) {
		  /* a takeover takes nothing (2026-12-12);  a successor that
		   * died in its grace:  only what its clients had not yet
		   * reclaimed, the rest its own rows, ended with its window */
		  /* FSIO_MODEL_R6_REARM:  a gateway that rearmed and serves
		   * again has told its clients nothing:  ganesha still lists
		   * what the drop removes */
		  const bool serving = cfg.r6_rearm && g.inc == dead &&
		    g.alive && !g.zombie;
		  if (all && (g.inc == dead || cl.reclaim) && !serving) {
		    lk_lose(cl, true);
		  }
		  /* a rearmed gateway's opens under a newer handle are not
		   * the takeover's */
		  const bool newer = serving && g.handle > upto;
		  if (!all && g.inc == dead && !(g.alive && cfg.r4) && !newer &&
		      (cl.open == 1 || cl.open == 3)) {
		    lk_reopen_at(cl, dead, &cl - g.lk->clients.data());
		    cl.open = 0;
		  }
		}
	      });
	      if (cfg.reclaim_windows && all) {
		w.rwins.erase(dead);	// the record removed, its rows gone
		w.incs.erase(dead);	// its fsio.incarnations key with it
		w.r4keys.erase(dead);
		if (cfg.passes) {
		  w.swept.insert(dead);	// and its node's record (a)
		}
	      }
	      c.kind = 0;
	      c.dead = 0;
	      c.plan = {};
	      return std::optional<std::string>{};
	    }});
	/* FSIO_MODEL_R6_REARM:  the gateway that runs the window dies
	 * between its steps, and starts again */
	if (cfg.r6_rearm && rc.kind >= 2 && !rc.died) {
	  acts.push_back({fmt::format("{} dies, restarts", who), [r](World& w) {
	    auto& c = w.recovs[r];
	    const auto inc = c.inc + 1;
	    c = Recov{};
	    c.inc = inc;
	    c.died = 1;
	    return std::optional<std::string>{};
	  }});
	}
	continue;
      }
      /* FSIO_MODEL_R4:  a window it runs whose incarnation no slot holds
       * any longer (a restart from a swept predecessor):  ended as the
       * code ends every window in fsio_running, rgw_rados.cc:14677 on */
      if (cfg.r4 && cfg.reclaim_windows) {
	for (const auto& [dead, rw] : w0.rwins) {
	  const bool held = std::any_of(
	    w0.gws.begin(), w0.gws.end(), [dead](const Gw& g) {
	      return g.inc == dead || g.lk->pred == dead;
	    });
	  if (held || rw.state != RW_OPEN || rw.runner != rc.inc ||
	      w0.watches.contains(dead) || !rc.pass_rearms.contains(dead)) {
	    continue;
	  }
	  acts.push_back({fmt::format("{} decides gw{}'s window ends", who,
				      dead),
	      [r, dead](World& w) {
		auto& c = w.recovs[r];
		c.kind = 2;
		c.dead = dead;
		c.ver = w.rwins.at(dead).ver;
		return std::optional<std::string>{};
	      }});
	}
	/* and every presumed incarnation with a key and no window is given
	 * one (DECISIONS 2026-12-13 (B)), slot or none */
	for (const auto dead : rc.presumed) {
	  const bool held = std::any_of(
	    w0.gws.begin(), w0.gws.end(), [dead](const Gw& g) {
	      return g.inc == dead || g.lk->pred == dead;
	    });
	  if (held || w0.rwins.contains(dead) || !w0.incs.contains(dead) ||
	      w0.watches.contains(dead) || !rc.pass_gen.contains(dead)) {
	    continue;
	  }
	  acts.push_back({fmt::format("{} opens gw{}'s reclaim window", who,
				      dead),
	      [r, dead](World& w) {
		w.rwins[dead] = RWin{RW_OPEN, w.recovs[r].inc, 1,
				     w.recovs[r].pass_gen.at(dead)};
		return std::optional<std::string>{};
	      }});
	}
      }
      /* FSIO_MODEL_R4:  a window whose runner is a gateway unlisted and
       * dead (round 11, 3.4), its incarnation listed:  adopted OPEN, its
       * bound from the key read now;  its gateway then takes it back.  Or
       * its incarnation in no slot any longer, dead as it ran its own */
      if (cfg.r4 && cfg.reclaim_windows) {
	for (const auto& [inc, rw] : w0.rwins) {
	  const auto runner = rw.runner;
	  const bool runner_dead = std::any_of(
	    w0.gws.begin(), w0.gws.end(), [runner](const Gw& g) {
	      return g.inc == runner && !g.alive;
	    });
	  const bool slotless = runner == inc && std::none_of(
	    w0.gws.begin(), w0.gws.end(), [inc](const Gw& g) {
	      return g.inc == inc || g.lk->pred == inc;
	    });
	  if (rw.state == RW_ENDED ||
	      (slotless ? !rc.pass_rearms.contains(inc) :
	       !w0.watches.contains(inc) || !runner_dead) ||
	      w0.watches.contains(runner)) {
	    continue;
	  }
	  acts.push_back({fmt::format("{} adopts gw{}'s reclaim window", who,
				      inc),
	      [r, inc](World& w) {
		auto& rwin = w.rwins.at(inc);
		rwin.state = RW_OPEN;
		rwin.runner = w.recovs[r].inc;
		++rwin.ver;
		auto k = w.r4keys.find(inc);
		rwin.max_gen = k == w.r4keys.end() ? R4_ALL_GENS : k->second.gen;
		return std::optional<std::string>{};
	      }});
	}
      }
      /* FSIO_MODEL_R4_LATE:  its opens' expiry, decided from a listing
       * without it and the hints read before that, lands later:  the pass
       * lists once a shard, then goes through its hints */
      for (size_t si = 0; cfg.r4_late && si < w0.gws.size(); ++si) {
	const auto& s = w0.gws[si];
	if (!s.zombie || w0.watches.contains(s.inc) ||
	    !rc.presumed.contains(s.inc) || !lk_holds_opens(w0.head, s.inc) ||
	    std::any_of(s.lk->late.begin(), s.lk->late.end(),
			[](const auto& l) { return l.expire; })) {
	  continue;
	}
	acts.push_back({fmt::format("{} sends gw{}'s opens' expiry", who, s.inc),
	    [si](World& w) {
	      LkLate l;
	      l.expire = true;
	      l.in.incarnation = w.gws[si].inc;
	      l.handle = w.gws[si].handle;
	      w.gws[si].lk->late.push_back(std::move(l));
	      return std::optional<std::string>{};
	    }});
      }
      /* FSIO_MODEL_R6_REARM:  fsio_reclaim_windows(), by the keys and
       * windows alone, whatever slot an incarnation had */
      if (cfg.r6_rearm) {
	const auto unrun = [&w0](uint64_t runner) {
	  return !w0.watches.contains(runner) &&
	    std::none_of(w0.recovs.begin(), w0.recovs.end(),
			 [runner](const Recov& o) { return o.inc == runner; });
	};
	/* in the key:  if it still has the rearms the pass read before its
	 * listing, which was without it, however old that listing is */
	const auto stale = [&w0, &rc](uint64_t dead) {
	  auto k = w0.r4keys.find(dead);
	  return window_in_key() ? rc.last_live.contains(dead) ||
	    k == w0.r4keys.end() || k->second.rearms != rc.pass_rearms.at(dead) :
	    w0.watches.contains(dead);
	};
	for (const auto dead : rc.presumed) {
	  if (w0.rwins.contains(dead) || !rc.pass_rearms.contains(dead) ||
	      stale(dead) ||
	      (!w0.incs.contains(dead) &&
	       (window_in_key() || std::none_of(l.table.clients.begin(), l.table.clients.end(),
			    [dead](const auto& c) {
		 return c.first.incarnation == dead;
	       })))) {
	    continue;
	  }
	  acts.push_back({fmt::format("{} opens gw{}'s reclaim window", who,
				      dead),
	      [r, dead](World& w) {
		auto& c = w.recovs[r];
		w.rwins[dead] = RWin{RW_OPEN, c.inc, 1, 0, lk_lapses(w, dead)};
		return std::optional<std::string>{};
	      }});
	}
	for (const auto& [dead, rw] : w0.rwins) {
	  const bool listed = w0.watches.contains(dead);
	  if (rw.state == RW_OPEN && rw.runner == rc.inc) {
	    if (!ends_by_key() || (!listed && rc.pass_rearms.contains(dead))) {
	      acts.push_back({fmt::format("{} decides gw{}'s window ends", who,
					  dead),
		  [r, dead](World& w) {
		    auto& c = w.recovs[r];
		    c.kind = 2;
		    c.dead = dead;
		    c.ver = w.rwins.at(dead).ver;
		    return std::optional<std::string>{};
		  }});
	    } else if (listed && !window_in_key()) {
	      /* re-listed at the window's end:  its gateway serves again, so
	       * the window goes, asserted, and nothing with it (in the key,
	       * the rearm's increment removed it) */
	      acts.push_back({fmt::format("{} finds gw{} listed, removes its "
					  "window", who, dead),
		  [dead](World& w) {
		    w.rwins.erase(dead);
		    return std::optional<std::string>{};
		  }});
	    }
	    continue;
	  }
	  if (!unrun(rw.runner) || !rc.pass_rearms.contains(dead) ||
	      stale(dead) ||
	      (rw.state == RW_ENDED &&
	       (!ends_by_key() || FSIO_SKIP_CHECK(R6_ENDED_ADOPTED)))) {
	    continue;
	  }
	  acts.push_back({fmt::format("{} adopts gw{}'s reclaim window", who,
				      dead),
	      [r, dead](World& w) {
		auto& c = w.recovs[r];
		auto& rwin = w.rwins.at(dead);
		rwin.runner = c.inc;
		++rwin.ver;
		rwin.lapses = lk_lapses(w, dead);
		if (rwin.state == RW_ENDED) {	// to finish its drops
		  c.kind = 5;
		  c.dead = dead;
		  c.ver = rwin.ver;
		} else {
		  rwin.state = RW_OPEN;
		}
		return std::optional<std::string>{};
	      }});
	}
      }
      for (const auto& s : w0.gws) {
	/* FSIO_MODEL_R4, FSIO_MODEL_R6_REARM:  a zombie is presumed by the
	 * listing, and may yet rearm */
	const bool presumable = !s.alive ||
	  ((cfg.r4 || cfg.r6_rearm) && s.zombie);
	for (auto dead : {presumable ? s.inc : 0, s.lk->pred}) {
	  /* FSIO_MODEL_PASSES:  only what its passes presumed dead */
	  if (!dead || (cfg.passes && !rc.presumed.contains(dead))) {
	    continue;
	  }
	  /* FSIO_MODEL_R4 stage 1:  a zombie's opens are left to its own
	   * rearm (its self-expiry pass not modelled) */
	  /* FSIO_MODEL_R4:  nor a live incarnation's, through a successor's
	   * predecessor either */
	  const bool live = cfg.r4 &&
	    std::any_of(w0.gws.begin(), w0.gws.end(), [dead](const Gw& o) {
	      return o.inc == dead && o.alive;
	    });
	  /* FSIO invariant 18:  a writer's session on a ready shadow alone
	   * is not its until the gateway is declared dead, when the pass's
	   * finalize below takes it;  a takeover would leave it and come
	   * again */
	  const bool opens = lk_holds_opens(w0.head, dead) &&
	    (lk_holds_other_opens(w0.head, dead) ||
	     ((declared(w0, dead) || FSIO_SKIP_CHECK(READY_WAITS_FOR_DECLARED)) &&
	      lk_session_waits(w0, dead)));
	  if ((l.waiting.contains(dead) || opens) && !live &&
	      !(cfg.r6_rearm && ends_by_key() && w0.watches.contains(dead))) {
	    acts.push_back({fmt::format("{} decides gw{} taken over", who, dead),
		[r, dead](World& w) {
		  auto& c = w.recovs[r];
		  c.kind = 1;
		  c.dead = dead;
		  c.plan = lk_drop_plan_of(w, dead, false);
		  return std::optional<std::string>{};
		}});
	  }
	  const bool rows = std::any_of(
	    l.table.clients.begin(), l.table.clients.end(),
	    [dead](const auto& c) { return c.first.incarnation == dead; });
	  if (cfg.r6_rearm) {
	    continue;			// its windows:  above
	  }
	  if (cfg.reclaim_windows) {
	    /* R6:  the record's lifecycle (DECISIONS 2026-12-12) */
	    const auto rw = w0.rwins.find(dead);
	    const bool dead_for_sure = dead != s.inc || presumable;
	    /* FSIO_MODEL_R4:  a peer opens or adopts only on an incarnation
	     * it sees unlisted;  a listed one's window, its runner unlisted,
	     * is adopted below */
	    if (cfg.r4 && w0.watches.contains(dead)) {
	      continue;
	    }
	    if (rw == w0.rwins.end()) {
	      /* with no keys modelled (no FSIO_MODEL_PASSES), found by what it
	       * left */
	      const auto o = w0.head.opens.find(dead);
	      const bool left = !cfg.passes && !lk_holds_opens(w0.head, dead) &&
		((o != w0.head.opens.end() && o->second.holds_access()) ||
		 lk_has_hints(w0, dead));
	      if ((rows || left || w0.incs.contains(dead)) && dead_for_sure) {
		acts.push_back({fmt::format("{} opens gw{}'s reclaim window",
					    who, dead),
		    [r, dead](World& w) {
		      /* FSIO_MODEL_R4:  max_gen from the key its pass read */
		      uint32_t max_gen = 0;
		      if (cfg.r4) {
			const auto& pg = w.recovs[r].pass_gen;
			auto i = pg.find(dead);
			max_gen = i == pg.end() ? R4_ALL_GENS : i->second;
		      }
		      w.rwins[dead] = RWin{RW_OPEN, w.recovs[r].inc, 1, max_gen};
		      return std::optional<std::string>{};
		    }});
	      }
	      continue;
	    }
	    if (rw->second.state == RW_OPEN && rw->second.runner == rc.inc) {
	      /* FSIO_MODEL_R4:  it re-lists first:  listed, it leaves it */
	      if (cfg.r4 && (w0.watches.contains(dead) ||
			     !rc.pass_rearms.contains(dead))) {
		continue;
	      }
	      acts.push_back({fmt::format("{} decides gw{}'s window ends", who,
					  dead),
		  [r, dead](World& w) {
		    auto& c = w.recovs[r];
		    c.kind = 2;
		    c.dead = dead;
		    c.ver = w.rwins.at(dead).ver;
		    return std::optional<std::string>{};
		  }});
	      continue;
	    }
	    /* its runner dead:  a successor that died in its grace (no
	     * recoverer dies here) */
	    const auto runner = rw->second.runner;
	    const bool runner_dead = std::any_of(
	      w0.gws.begin(), w0.gws.end(),
	      [runner](const Gw& g) { return g.inc == runner && !g.alive; });
	    if (rw->second.state != RW_ENDED && runner_dead) {
	      acts.push_back({fmt::format("{} adopts gw{}'s reclaim window", who,
					  dead),
		  [r, dead](World& w) {
		    auto& rwin = w.rwins.at(dead);
		    rwin.state = RW_OPEN;
		    rwin.runner = w.recovs[r].inc;
		    ++rwin.ver;
		    if (cfg.r4) {	// max_gen from the key its pass read
		      const auto& pg = w.recovs[r].pass_gen;
		      auto i = pg.find(dead);
		      rwin.max_gen = i == pg.end() ? R4_ALL_GENS : i->second;
		    }
		    return std::optional<std::string>{};
		  }});
	    }
	    continue;
	  }
	  if (rows && !s.alive) {
	    acts.push_back({fmt::format("{} decides gw{}'s window ends", who,
					dead),
		[r, dead](World& w) {
		  auto& c = w.recovs[r];
		  c.kind = 2;
		  c.dead = dead;
		  c.plan = lk_drop_plan_of(w, dead, true);
		  return std::optional<std::string>{};
		}});
	  }
	}
      }
    }
  }
  /* §9 (R1):  a dead gateway restarts as a new incarnation, in grace:  its
   * clients reopen and reclaim what they were told they hold */
  if (!g0.alive && cfg.lock_restart && g0.lk->preds.empty() &&
      !g0.lk->beside) {
    acts.push_back({fmt::format("gw{} restarts", g0.inc), [gi](World& w) {
      auto& g = w.gws[gi];
      auto& lk = *g.lk;
      /* its write applied and unanswered:  every other gateway may have
       * a request queued, or about to be, that its wake was owed */
      if (lk.write && lk.write->applied) {
	for (auto& o : w.gws) {
	  if (&o != &g) {
	    o.lk->wake_lost = 1;
	  }
	}
      }
      lk.preds.push_back(g.inc);
      /* its node's record:  an incarnation whose window ended is no
       * longer there, so not its predecessor (DECISIONS 2026-12-13) */
      const bool swept = w.swept.contains(g.inc);
      lk.pred = swept ? 0 : g.inc;
      g.inc += 10;
      /* listed by the watchers;  in fsio.incarnations before it serves */
      if (cfg.passes) {
	w.watches.insert(g.inc);
	if (!FSIO_SKIP_CHECK(INCARNATIONS_LISTED)) {
	  w.incs.insert(g.inc);
	  if (cfg.r4 || cfg.r6_rearm) {
	    w.r4keys[g.inc] = R4Key{};
	  }
	}
      }
      /* FSIO_MODEL_R4:  its predecessor's rows are the generation its key
       * last named (a revocation's next one was never served) */
      if (auto k = w.r4keys.find(lk.preds.back()); k != w.r4keys.end()) {
	lk.pred_gen = k->second.gen;
	lk.pred_rearms = k->second.rearms;
      } else {
	lk.pred_gen = lk.gen;
	lk.pred_rearms = 0;
      }
      lk.grace_step = 0;
      lk.rearm_step = 0;
      lk.stale_handle = 0;
      lk.lapses = 0;
      lk.gen = 0;
      lk.rearmed = 0;
      lk.revoked = 0;
      lk.revoked_max = 0;
      lk_successor_ends(w, lk.pred, g.inc);
      /* R6:  it takes its predecessor's reclaim window over, asserted;
       * none yet, it creates it taken over, so no live gateway opens one */
      if (cfg.reclaim_windows && lk.pred) {
	auto [rw, made] = w.rwins.try_emplace(
	  lk.pred, RWin{RW_SUCCEEDED, g.inc, 1, cfg.r4 ? R4_ALL_GENS : 0});
	if (!made && rw->second.state != RW_ENDED) {
	  rw->second.state = RW_SUCCEEDED;
	  rw->second.runner = g.inc;
	  ++rw->second.ver;
	}
      }
      g.alive = true;
      g.zombie = 0;
      lk.write.reset();
      lk.confirm.reset();
      lk.copy.reset();
      lk.waits = {};
      lk.cached = false;
      lk.rec.reset();
      lk.wake = 0;
      lk.wake_deltas.clear();
      lk.wake_bare = 0;
      lk.rows = 1;
      lk.seq = 0;
      lk.next_id = 1;
      lk.unreleased.clear();		// a new process:  its memory gone
      lk.unreleased_expired.clear();
      lk.kept_drops.clear();
      for (auto& c : lk.clients) {
	if (lk.pred) {
	  lk_reopen_at(c, lk.pred, &c - lk.clients.data());
	}
	if (c.open == 1 || c.open == 3) {
	  c.open = 0;
	}
	c.waiting.clear();
	/* no predecessor:  its window ended, what it held lost there */
	if (!lk.pred) {
	  lk_lose(c, true);
	  c.unknown.fill(0);
	  c.doubt.clear();
	  c.rec = 0;			// its open record's writes, lost too
	  c.retire = 0;
	  continue;
	}
	/* R6:  failed over here, and this gateway died too:  it loses its
	 * state (its rows dropped at their windows' ends) */
	if (c.from_inc) {
	  lk_lose(c, true);
	  c.unknown.fill(0);
	  c.doubt.clear();
	  c.gone = 1;
	  continue;
	}
	/* what it knows it holds:  a lock whose call's reply it never had
	 * (applied or not) it does not reclaim (the model's limit:  Linux
	 * reclaims what it held) */
	c.sure.fill(0);
	c.asks_again.fill(0);
	c.reclaim = lk_knows(c) || (c.deleg && !c.deleg_unknown) ||
	  (c.deny && !c.deny_unknown);
      }
      return std::optional<std::string>{};
    }});
  }
  /* FSIO_MODEL_R4 (b3):  a stopped gateway's exec sent before its stop
   * lands late (a failure), or its grace passes without it:  nobody is
   * told either way */
  if (!g0.alive && lk0.stopped_mid_write && lk0.write) {
    for (const bool lands : {true, false}) {
      acts.push_back({fmt::format("gw{}'s write sent before its stop {}",
				  g0.inc, lands ? "lands" : "is lost"),
	  [gi, lands](World& w) -> std::optional<std::string> {
	    auto& g = w.gws[gi];
	    auto& lk = *g.lk;
	    const auto& wr = *lk.write;
	    if (lands) {
	      fsio::lockf_in in;
	      in.incarnation = g.inc;
	      if (wr.plan.changes) {
		in.delta = cls_rgw_fsio_lockf_delta{*wr.plan.changes};
	      }
	      in.waiting = wr.waiting;
	      in.queue = wr.queue;
	      in.seq = lk.seq;
	      in.expired = wr.expired;
	      if (wr.reclaims) {
	        in.reclaims_from = wr.expired;
	      }
	      in.earlier = wr.earlier;
	      if (!wr.earlier.empty()) {
		in.expired.insert(lk.unreleased_expired.begin(),
				  lk.unreleased_expired.end());
	      }
	      fsio::lockf_out out;
	      cls_rgw_fsio_effects fx;
	      const auto before = w.head;
	      if (lockf_exec(w.head, in, out, fx) < 0 || out.refused) {
		w.head = before;
	      } else {
		apply_remove_head(w, fx);
		/* its reply goes to a stopped gateway:  no WAKE;  the
		 * periodic re-checks stand for it */
		const bool shrank = in.delta.shrinks() ||
		  std::any_of(in.earlier.begin(), in.earlier.end(),
			      [](const auto& d) { return d.shrinks(); });
		if (shrank) {
		  for (auto& o : w.gws) {
		    o.lk->wake_lost = 1;
		  }
		}
	      }
	    }
	    lk.write.reset();
	    lk.stopped_mid_write = 0;
	    return std::nullopt;
	  }, lands});
    }
  }
  /* FSIO_MODEL_R4_LATE:  an exec in flight since its incarnation was presumed
   * or declared dead lands, whatever has happened since, or never does */
  for (size_t li = 0; li < lk0.late.size(); ++li) {
    const auto& l0 = lk0.late[li];
    for (const bool lands : {true, false}) {
      acts.push_back({fmt::format("gw{}'s {} in flight {}", l0.in.incarnation,
				  l0.expire ? "opens' expiry" :
				  l0.carry ? "carry" : "write",
				  lands ? "lands late" : "never lands"),
	  [gi, li, lands](World& w) -> std::optional<std::string> {
	    auto& lk = *w.gws[gi].lk;
	    auto l = std::move(lk.late[li]);
	    lk.late.erase(lk.late.begin() + li);
	    if (lands) {
	      return r4_late_lands(w, std::move(l));
	    }
	    return std::nullopt;
	  }, lands});
    }
  }
  if (!g0.alive) {
    return;
  }
  auto add = [&](std::string name,
		 std::function<std::optional<std::string>(World&, Gw&)> f,
		 bool failure = false) {
    acts.push_back({std::move(name), [gi, f = std::move(f)](World& w) {
      return f(w, w.gws[gi]);
    }, failure});
  };
  /* FSIO_MODEL_PASSES:  a restarted gateway may die again, so an
   * incarnation can start and die between two passes */
  if (cfg.crashes && (!g0.did_crash ||
		      (cfg.passes && g0.did_crash == 1 && !lk0.preds.empty()))) {
    add(fmt::format("gw{} crash", g0.inc), [](World&, Gw& g) {
      ++g.did_crash;
      g.alive = false;
      return std::nullopt;
    }, true);
  }
  /* FSIO_MODEL_R4:  every watch dropped:  the all-dropped callback
   * revokes at once (K3a);  stage 1 waits for no lock write in flight, and
   * a gateway is presumed once */
  if (cfg.zombies && !g0.zombie && lk0.preds.empty() &&
      (!cfg.r6_rearm || lk0.lapses < 2) &&
      (!cfg.r4 || ((!lk0.write || cfg.r4_late) && !lk0.confirm &&
		   !lk0.rearmed && !lk0.nlm_locks_kept_at_revocation))) {
    add(fmt::format("gw{} presumed dead, still running", g0.inc),
	[](World& w, Gw& g) {
	  g.zombie = 1;
	  g.lk->lapses += cfg.r6_rearm ? 1 : 0;
	  w.watches.erase(g.inc);	// its watch lapsed:  unlisted
	  if (cfg.r4) {
	    if (g.lk->write) {		// FSIO_MODEL_R4_LATE
	      lk_unknown(w, g, *g.lk->write);
	      r4_leave_in_flight(g);
	    }
	    r4_revoke_all(w, g);
	  }
	  return std::nullopt;
	}, true);
  }
  /* round 16, M2 (K3a):  its lease's deadline passes with its watches still
   * registered:  it revokes everything, listed all along, and once the
   * lease is renewed serves the next generation.  No self-expiry:  its
   * opens and its handle stay (K1b), and a write sent before may yet land */
  if (cfg.r4_late && cfg.zombies && !g0.zombie && lk0.preds.empty() &&
      !lk0.confirm && !lk0.deadline && !lk0.beside && !lk0.rearmed &&
      !lk0.nlm_locks_kept_at_revocation) {
    add(fmt::format("gw{}'s lease deadline passes:  revokes", g0.inc),
	[](World& w, Gw& g) -> std::optional<std::string> {
	  auto& lk = *g.lk;
	  lk.deadline = 1;
	  if (lk.write) {
	    lk_unknown(w, g, *lk.write);
	    r4_leave_in_flight(g);
	  }
	  r4_revoke_all(w, g);
	  auto key = w.r4keys.find(g.inc);
	  if (key == w.r4keys.end()) {
	    return fmt::format("gw{} has no key at its deadline", g.inc);
	  }
	  key->second.gen = lk.gen;
	  lk.revoked = 1;
	  lk.revoked_max = std::max(lk.revoked_max, lk.gen - 1);
	  lk.take_up = FSIO_SKIP_CHECK(R4_DEADLINE_TAKES_UP) ? 0 : 1;
	  return std::nullopt;
	}, true);
  }
  /* FSIO_MODEL_R4 stage 2:  its node starts a successor while it runs on,
   * presumed:  a new incarnation in a slot of its own, on its node, its
   * clients with it (the zombie revoked their state);  in grace over the
   * zombie's rows, its reclaim window taken over */
  for (const bool follow : {true, false}) {
  /* or its clients stay with the zombie (no floating address):  they may
   * lock again there once it rearms */
  /* FSIO_MODEL_R4_LATE:  or just after it rearms, its NLM carry to come */
  const bool carrying = cfg.r4_late && !follow && !g0.zombie && g0.alive &&
    lk0.rearmed && lk0.nlm_locks_kept_at_revocation;
  if ((cfg.r4 || (cfg.r6_rearm && ends_by_key() && !lk0.write &&
		  !lk0.confirm && lk0.rearm_step < 2)) && cfg.lock_restart &&
      ((g0.zombie && !lk0.rearmed) || carrying) &&
      !lk0.beside && lk0.preds.empty()) {
    acts.push_back({fmt::format("gw{} restarts beside its zombie{}", g0.inc,
				follow ? "" : ", its clients staying"),
	[gi, follow](World& w) {
	  auto& z = w.gws[gi];
	  Gw s;
	  s.inc = z.inc + 10;
	  s.handle = 1;
	  s.role = z.role;
	  s.lk.emplace();
	  auto& lk = *s.lk;
	  lk.node = z.lk->node;
	  lk.preds.push_back(z.inc);
	  /* its node's record:  a zombie a peer's window already ended is no
	   * longer there, so not its predecessor (as a restart's) */
	  const bool swept = w.swept.contains(z.inc);
	  lk.pred = swept ? 0 : z.inc;
	  lk.start_read = !swept;	// registered first, then the key read
	  lk.clients = z.lk->clients;
	  if (!follow) {
	    for (auto& c : lk.clients) {
	      c = LkClient{};
	      c.moved = 1;
	      c.open = 2;
	    }
	  }
	  for (auto& c : lk.clients) {
	    if (c.moved) {
	      continue;
	    }
	    /* what it held lost at that window's end;  or failed over to the
	     * zombie, as at a restart */
	    if (swept || c.from_inc) {
	      c.gone = 1;
	      lk_lose(c, true);
	      c.unknown.fill(0);
	      c.doubt.clear();
	      c.waiting.clear();
	      c.rec = 0;		// its open record's writes, lost too
	      c.retire = 0;
	      if (c.open == 1 || c.open == 3) {
		c.open = 0;
	      }
	      continue;
	    }
	    lk_reopen_at(c, lk.pred, &c - lk.clients.data());
	    if (c.open == 1 || c.open == 3) {
	      c.open = 0;
	    }
	    c.waiting.clear();
	    c.reclaim = lk_knows(c) || (c.deleg && !c.deleg_unknown) ||
	      (c.deny && !c.deny_unknown);
	  }
	  for (auto& c : z.lk->clients) {
	    if (follow) {
	      const auto kept = c.kept;	// in the zombie's memory, not theirs
	      c = LkClient{};
	      if (z.lk->nlm_locks_kept_at_revocation) {
		c.kept = kept;
	      }
	      c.moved = 1;
	      c.open = 2;
	    }
	  }
	  z.lk->beside = 1;
	  w.watches.insert(s.inc);
	  w.incs.insert(s.inc);
	  w.r4keys[s.inc] = R4Key{};
	  lk_successor_ends(w, lk.pred, s.inc);
	  if (lk.pred) {
	    auto [rw, made] = w.rwins.try_emplace(
	      lk.pred, RWin{RW_SUCCEEDED, s.inc, 1, R4_ALL_GENS});
	    if (!made && rw->second.state != RW_ENDED) {
	      rw->second.state = RW_SUCCEEDED;
	      rw->second.runner = s.inc;
	      ++rw->second.ver;
	    }
	  }
	  w.gws.push_back(std::move(s));
	  return std::optional<std::string>{};
	}});
  }
  }
  /* FSIO_MODEL_R4:  it rearms instead of stopping, in steps (round 12,
   * 3.4), each interleaving with a successor's start and grace end:
   * 1. re-watched (listed again), the conditional rearms increment, its
   *    reply kept:  the key missing, or declared_by's writer;
   * 2. its node's record read:  a newer live incarnation there:
   *    superseded, it stops, unwatched, nothing healed ((b3), whatever the
   *    key said);  else
   * 3. the key missing:  (s2), the re-add at its new generation;  else
   *    everything was revoked already, the clearing swap;  the swap finding
   *    the key gone since:  the decision of step 2 again;  then its own
   *    window for what it revoked */
  if (cfg.r4 && g0.zombie && !lk0.rearmed && lk0.rearm_step == 0) {
    add(fmt::format("gw{} rearms:  increment", g0.inc),
	[](World& w, Gw& g) {
	  auto& lk = *g.lk;
	  w.watches.insert(g.inc);
	  auto key = w.r4keys.find(g.inc);
	  lk.rearm_nokey = key == w.r4keys.end();
	  lk.rearm_eb = 0;
	  if (key != w.r4keys.end()) {
	    ++key->second.rearms;
	    lk.rearm_eb = key->second.eb_writer;
	  }
	  lk.rearm_step = 1;
	  return std::optional<std::string>{};
	});
  }
  if (cfg.r4 && g0.zombie && lk0.rearm_step == 1) {
    add(fmt::format("gw{} rearms:  reads its node's record", g0.inc),
	[](World& w, Gw& g) {
	  auto& lk = *g.lk;
	  if (r4_superseded(w, g) ||
	      (lk.rearm_eb && r4_live_in_node(w, g, lk.rearm_eb))) {
	    r4_stop(w, g);
	    return std::optional<std::string>{};
	  }
	  lk.rearm_step = 2;
	  return std::optional<std::string>{};
	});
  }
  if (cfg.r4 && g0.zombie && lk0.rearm_step == 2) {
    add(fmt::format("gw{} rearms:  swaps", g0.inc),
	[](World& w, Gw& g) -> std::optional<std::string> {
      auto& lk = *g.lk;
      auto key = w.r4keys.find(g.inc);
      if (!lk.rearm_nokey && key == w.r4keys.end() && r4_superseded(w, g)) {
	r4_stop(w, g);
	return std::nullopt;
      }
      lk.take_up = 1;
      g.zombie = 0;
      lk.rearmed = 1;
      lk.rearm_step = 0;
      /* stage 3:  a peer acted (its key gone, or declared_by):  NLM revoked,
       * not carried */
      if ((key == w.r4keys.end() || key->second.eb_writer) &&
	  !FSIO_SKIP_CHECK(R4_NLM_RELEASED_WHEN_PEER_ACTED)) {
	r4_revoke_nlm(w, g);
      }
      w.swept.erase(g.inc);		// its node's record healed (rule 4)
      if (key == w.r4keys.end()) {
	w.r4keys[g.inc] = R4Key{lk.gen, 0, 0, 0};
	w.incs.insert(g.inc);
      } else {
	key->second.gen = lk.gen;
	key->second.eb_writer = 0;
	key->second.eb_max = 0;
      }
      /* its own window, created or taken back at a pass of its own
       * (round 13, 3.4), not here:  owed meanwhile, so a crash between
       * the rearm and that pass leaves a peer's window as it was (round
       * 13's review, H2) */
      if (lk.gen > 0) {
	lk.revoked = 1;
	lk.revoked_max = std::max(lk.revoked_max, lk.gen - 1);
      }
      if (auto rw = w.rwins.find(g.inc);
	  rw != w.rwins.end() && rw->second.state != RW_OPEN &&
	  !FSIO_SKIP_CHECK(R4_NLM_RELEASED_WHEN_PEER_ACTED)) {
	r4_revoke_nlm(w, g);		// a listed peer's ENDED window:  revoked
      }
      return std::nullopt;
    });
  }
  /* (b3), 2026-12-14:  at every pass of its own, a newer live incarnation
   * in its node's record:  it stops */
  if (cfg.r4 && !g0.zombie && r4_superseded(w0, g0)) {
    add(fmt::format("gw{} superseded, stops", g0.inc), [](World& w, Gw& g) {
      if (cfg.r4_late) {
	auto& lk = *g.lk;
	r4_leave_in_flight(g);
	if (lk.nlm_locks_kept_at_revocation) {	// its carry sent, no reply yet
	  LkLate l;
	  l.carry = true;
	  l.in.incarnation = g.inc;
	  l.in.seq = ++lk.seq;
	  l.in.expired = lk.unreleased_expired;
	  l.in.earlier = lk.unreleased;
	  l.clients = lk.clients;
	  l.gen = lk.gen;
	  l.kept_gen = lk.nlm_locks_kept_gen;
	  lk.late.push_back(std::move(l));
	}
      } else {
	g.lk->stopped_mid_write = g.lk->write ? 1 : 0;
      }
      r4_stop(w, g);
      return std::nullopt;
    });
  }
  /* FSIO_MODEL_R6_REARM:  its own opens expired, every handle, with no
   * generation, so its clients keep what they were told and the record
   * keeps their rows */
  auto own_expiry = [](World& w, Gw& g) -> std::optional<std::string> {
    if (w.head.opens.contains(g.inc)) {	// by its hints
      fsio::expired_t own;
      own.add(g.inc);
      fsio::expire_out eo;
      cls_rgw_fsio_effects fx;
      if (int e = fsio::expire(w.head, {g.inc, 0}, own, std::nullopt, eo,
			       fx); e < 0) {
	return fmt::format("gw{}'s self-expiry returned {}", g.inc, e);
      }
      apply_remove_head(w, fx);
      if (auto e = lk_finalize(w, g.inc, {g.inc, 0})) {
	return e;
      }
    }
    /* `leased()`:  the file's one handle is stale for good, so its
     * leave never reaches the head;  ganesha's opens and locks are as
     * they were, and lock calls still apply (the coordinator's lease
     * check has no generation:  round 16's H1, today).  The last fd's
     * close ends the handle (lk_done).  Its queued requests stay
     * queued, its wakes the periodic re-check's (below) */
    auto& lk = *g.lk;
    lk.stale_handle = std::any_of(
      lk.clients.begin(), lk.clients.end(),
      [](const auto& c) { return c.open == 1 || c.open == 3; });
    return std::nullopt;
  };
  /* as `fsio_rearm()` did before the end protocol:  the expiry, then it
   * watches again, and serves;  a peer's window over it stands */
  if (cfg.r6_rearm && !ends_by_key() && g0.zombie && !lk0.write) {
    add(fmt::format("gw{} rearms, as today", g0.inc),
	[own_expiry](World& w, Gw& g) -> std::optional<std::string> {
      if (auto e = own_expiry(w, g)) {
	return e;
      }
      w.watches.insert(g.inc);
      g.zombie = 0;
      return std::nullopt;
    });
  }
  /* by the key:  listed again, not serving yet;  then the key's rearms
   * incremented:  an end that read it before fails from here on, and a
   * peer's OPEN window goes with the same op.  The key gone, or declared_by
   * there:  its rows are dropped, or about to be, or its successor's
   * clients reclaim them.  Then it stops, to be started again, its opens
   * left for a peer to expire and hold (R6's grace);  else it expires
   * them itself, and serves */
  if (cfg.r6_rearm && ends_by_key() && g0.zombie && !lk0.write) {
    const bool first = FSIO_SKIP_CHECK(R6_OWN_EXPIRY_LAST);
    if (lk0.rearm_step == 0) {
      add(fmt::format("gw{} rearms, watches again", g0.inc),
	  [own_expiry, first](World& w, Gw& g) -> std::optional<std::string> {
	if (first) {
	  if (auto e = own_expiry(w, g)) {
	    return e;
	  }
	}
	w.watches.insert(g.inc);
	g.lk->rearm_step = 1;
	return std::nullopt;
      });
    } else if (lk0.rearm_step == 1) {
      add(fmt::format("gw{} rearms:  increment", g0.inc),
	  [](World& w, Gw& g) {
	auto key = w.r4keys.find(g.inc);
	if (key != w.r4keys.end()) {
	  ++key->second.rearms;
	}
	if (key == w.r4keys.end() || key->second.eb_writer) {
	  r4_stop(w, g);
	  return std::optional<std::string>{};
	}
	if (window_in_key()) {
	  w.rwins.erase(g.inc);
	}
	g.lk->rearm_step = 2;
	return std::optional<std::string>{};
      });
    } else {
      add(fmt::format("gw{} rearms:  expires its own opens, serves", g0.inc),
	  [own_expiry, first](World& w, Gw& g) -> std::optional<std::string> {
	if (!first) {
	  if (auto e = own_expiry(w, g)) {
	    return e;
	  }
	}
	g.lk->rearm_step = 0;
	g.zombie = 0;
	for (auto& c : g.lk->clients) {
	  c.lapsed = c.open == 1 || c.open == 3;
	}
	if (!g.lk->stale_handle) {
	  ++g.handle;
	}
	/* its coordinator's copy is exact for its own rows only while nobody
	 * else removes them */
	g.lk->cached = false;
	return std::nullopt;
      });
    }
  }
  if (g0.zombie && !lk0.rearm_step) {
    /* §9 (R4):  its lease expired first:  it revoked its clients' state */
    add(fmt::format("gw{} stops, its grace elapsed", g0.inc),
	[](World&, Gw& g) {
	  g.alive = false;
	  for (auto& c : g.lk->clients) {
	    c.gone = 1;
	    c.from_inc = 0;
	    c.told.fill(0);
	    c.stack.clear();
	    c.unknown.fill(1);
	    c.deleg = 0;
	    c.deleg_unknown = 1;
	    c.deny = 0;
	    c.deny_unknown = 1;
	    c.waiting.clear();
	    c.reclaim = 0;
	  }
	  return std::nullopt;
	});
  }
  /* FSIO_MODEL_R4, FSIO_MODEL_R6_REARM:  an expired lease answers no
   * lock call (-EBUSY, 307fe0cc4f4) */
  if ((cfg.r4 || cfg.r6_rearm) && g0.zombie) {
    return;
  }
  /* round 17:  a new generation, its clients' opens as good as before:  in
   * one op every open the head has for it moves to a new handle;  one a
   * peer removed is joined again, or ends with an error;  what is left
   * under the old handle is its own pass's.  Then it serves */
  if (lk0.take_up) {
    add(fmt::format("gw{} takes up its opens, serves", g0.inc),
	[](World& w, Gw& g) { return r4_take_up(w, g); });
    return;
  }
  /* FSIO_MODEL_R4_NLM:  a client whose gateway died comes back to the one
   * it came from, which rearmed and carried its locks, and reclaims what it
   * believes it holds.  ganesha asks librgw though its own lock list covers
   * the range (fso_lock_ask_always);  librgw finds it under the client's
   * own row here (held_here), or under the dead gateway's.  Or, having
   * released them all there, it comes back to lock anew:  ganesha's entry
   * is stale, and only librgw can say whether the range is free */
  for (size_t ci = 0; cfg.r4_nlm && !lk0.write && !lk0.confirm &&
	 !lk0.nlm_locks_kept_at_revocation && !r4_superseded(w0, g0) &&
	 ci < lk0.clients.size(); ++ci) {
    if (!lk0.clients[ci].moved) {
      continue;
    }
    for (size_t yi = 0; yi < w0.gws.size(); ++yi) {
      const auto& y = w0.gws[yi];
      for (size_t di = 0; !y.alive && di < y.lk->clients.size(); ++di) {
	const auto& d0 = y.lk->clients[di];
	const auto& ps = y.lk->preds;
	if (d0.moved || d0.gone ||
	    !((d0.home_inc == g0.inc && d0.home_ci == ci) ||
	      (!d0.home_inc && di == ci &&
	       std::find(ps.begin(), ps.end(), g0.inc) != ps.end()))) {
	  continue;
	}
	auto any = [](const auto& v) {
	  return std::any_of(v.begin(), v.end(), [](auto b) { return b; });
	};
	const bool anew = !any(d0.told);
	if (anew) {
	  const auto& t = w0.head.lockf;
	  if (any(d0.unknown) || any(d0.retry) ||
	      (t && (any(lk_held_gen(t->table, g0.inc, ci, lk0.gen)) ||
		     any(lk_held_at(t->table, y.inc, di))))) {
	    continue;
	  }
	} else if (lk_partly_lost(w0, y, di)) {
	  continue;
	}
	add(fmt::format("{} comes back to gw{}{}", lk_name(y, di), g0.inc,
			anew ? ", to lock anew" : ""),
	    [ci, yi, di](World& w, Gw& g) -> std::optional<std::string> {
	      auto& y = w.gws[yi];
	      auto c = y.lk->clients[di];
	      const auto entry = g.lk->clients[ci].kept;
	      lock_bytes here{}, there{};
	      if (w.head.lockf) {
		here = lk_held_gen(w.head.lockf->table, g.inc, ci, g.lk->gen);
		there = lk_held_at(w.head.lockf->table, y.inc, di);
	      }
	      bool left = false;
	      const bool anew = std::none_of(c.told.begin(), c.told.end(),
					     [](auto b) { return b; });
	      for (size_t b = 0; b < LOCK_BYTES; ++b) {
		if (anew && entry[b] && FSIO_SKIP_CHECK(R4_LOCK_ASKS_LIBRGW)) {
		  return fmt::format("gw{}'s ganesha grants {} a new lock from "
				     "an entry released elsewhere, byte {}",
				     g.inc, lk_name(y, di), b);
		}
		if (!anew && entry[b] && here[b] < entry[b] &&
		    FSIO_SKIP_CHECK(R4_RECLAIM_ASKS_LIBRGW)) {
		  return fmt::format("gw{}'s ganesha answers {} from an entry "
				     "the record no longer holds, byte {}",
				     g.inc, lk_name(y, di), b);
		}
		/* what it was refused, or asked to release, it asks for no
		 * more, whatever row is left there */
		const bool its = c.told[b] && (!c.unknown[b] || c.retry[b]);
		if (!its || !(here[b] || there[b])) {
		  c.told[b] = 0;		// or NO_GRACE
		}
		c.unknown[b] = 0;
		c.retry[b] = 0;
		left |= its && !here[b] && there[b];
	      }
	      c.from_inc = left ? y.inc : 0;
	      c.from_ci = static_cast<uint8_t>(di);
	      c.reclaim = left;
	      c.home_inc = 0;
	      c.home_ci = 0;
	      c.open = 0;
	      /* ganesha's open for it goes on, if the head still has it */
	      if (const auto cs = lk_open_kept_for(w, g, ci)) {
		c.open = 1;
		c.cs = *cs;
	      }
	      c.waiting.clear();
	      c.kept.fill(0);
	      c.forget.fill(0);
	      g.lk->clients[ci] = c;
	      auto& gone = y.lk->clients[di];
	      gone = LkClient{};
	      gone.moved = 1;
	      gone.open = 2;
	      return std::nullopt;
	    });
      }
    }
  }
  /* (q1), round 15:  ranges its gone clients reclaimed elsewhere:  told,
   * it forgets them, or the notice is lost;  and a gone client that lost
   * everything with its next gateway:  its reboot's SM_NOTIFY releases
   * what is still held here for it, as any NLM server's does */
  for (size_t ci = 0; cfg.r4_nlm && cfg.lock_failover &&
	 ci < lk0.clients.size(); ++ci) {
    const auto& c0 = lk0.clients[ci];
    auto any = [](const lock_bytes& b) {
      return std::any_of(b.begin(), b.end(), [](auto x) { return x; });
    };
    if (!c0.moved) {
      continue;
    }
    if (any(c0.forget)) {
      for (const bool heard : {true, false}) {
	add(fmt::format("gw{} {} client{}'s reclaim elsewhere", g0.inc,
			heard ? "hears of" : "never hears of", ci + 1),
	    [ci, heard](World& w, Gw& g) {
	      auto& c = g.lk->clients[ci];
	      for (size_t b = 0; b < LOCK_BYTES && heard; ++b) {
		if (c.forget[b]) {
		  c.kept[b] = 0;
		}
	      }
	      c.forget.fill(0);
	      if (heard) {
		lk_entries_end(w, g, ci);
	      }
	      return std::optional<std::string>{};
	    }, !heard);
      }
    }
    const bool gone = std::any_of(
      w0.gws.begin(), w0.gws.end(), [&](const Gw& o) {
	return std::any_of(o.lk->clients.begin(), o.lk->clients.end(),
			   [&](const auto& d) {
	  return d.gone && d.home_inc == g0.inc && d.home_ci == ci;
	});
      });
    if (gone && any(c0.kept) && !lk0.nlm_locks_kept_at_revocation &&
	!lk0.write && !lk0.confirm) {
      add(fmt::format("client{} reboots, gw{} releases its locks", ci + 1,
		      g0.inc),
	  [ci](World& w, Gw& g) -> std::optional<std::string> {
	    cls_rgw_fsio_lockf_delta d;
	    if (w.head.lockf) {
	      const auto id = lk_client_at(g.inc, ci, g.lk->gen);
	      for (const auto& [row, c] : w.head.lockf->table.clients) {
		if (c == id) {
		  d.remove_clients.push_back(row);
		}
	      }
	    }
	    g.lk->clients[ci].kept.fill(0);
	    g.lk->clients[ci].forget.fill(0);
	    if (d.remove_clients.empty()) {
	      lk_entries_end(w, g, ci);
	      return std::nullopt;
	    }
	    if (auto e = lk_drop_apply(w, g.inc, ++g.lk->seq, g.inc, d)) {
	      return e;
	    }
	    lk_entries_end(w, g, ci);
	    g.lk->cached = false;
	    if (!g.lk->waits.empty()) {
	      g.lk->wake = 1;
	      g.lk->wake_bare = 1;
	    }
	    return std::nullopt;
	  });
    }
  }
  /* FSIO_MODEL_R4:  its own window, at its passes:  opened for what a
   * recoverer's ENDED window kept from it, once that is gone;  taken back
   * from a recoverer's OPEN window opened since its rearm, or removed if
   * it revoked nothing (n1);  ended (the notice wait not modelled), its
   * drop bounded by max_gen */
  if (cfg.r4) {
    const auto rw = w0.rwins.find(g0.inc);
    if (lk0.revoked && rw == w0.rwins.end()) {
      add(fmt::format("gw{} opens its own window", g0.inc),
	  [](World& w, Gw& g) {
	    w.rwins[g.inc] = RWin{RW_OPEN, g.inc, 1, g.lk->revoked_max};
	    g.lk->revoked = 0;
	    g.lk->revoked_max = 0;
	    return std::optional<std::string>{};
	  });
    }
    if (rw != w0.rwins.end() && rw->second.state == RW_OPEN &&
	rw->second.runner != g0.inc) {
      add(fmt::format("gw{} takes its window back", g0.inc),
	  [](World& w, Gw& g) {
	    if (g.lk->gen == 0) {
	      w.rwins.erase(g.inc);
	    } else {
	      r4_own_window(w, g);
	    }
	    return std::optional<std::string>{};
	  });
    }
    if (rw != w0.rwins.end() && rw->second.state == RW_OPEN &&
	rw->second.runner == g0.inc && !lk0.write && !lk0.confirm &&
	!lk0.nlm_locks_kept_at_revocation && !lk0.own_end) {
      add(fmt::format("gw{}'s own window, reads the record", g0.inc),
	  [](World& w, Gw& g) -> std::optional<std::string> {
	    g.lk->own_end = lk_drop_plan_of(w, g.inc, true,
					    w.rwins.at(g.inc).max_gen);
	    return std::nullopt;
	  });
    }
    if (rw != w0.rwins.end() && rw->second.state == RW_OPEN &&
	rw->second.runner == g0.inc && !lk0.write && !lk0.confirm &&
	!lk0.nlm_locks_kept_at_revocation && lk0.own_end) {
      add(fmt::format("gw{}'s own window ends", g0.inc),
	  [](World& w, Gw& g) -> std::optional<std::string> {
	    const auto max_gen = w.rwins.at(g.inc).max_gen;
	    if (cfg.lock_failover || cfg.r4_nlm) {
	      lk_lose_residue(w, g.inc, max_gen);
	    }
	    const auto d = *std::exchange(g.lk->own_end, std::nullopt);
	    /* no row of those generations there:  no exec, so no sequence
	     * number taken on this head (round 16, M2);  a write sent before
	     * is refused by its handle, taken up since (round 17) */
	    if (lk_any(d) || !cfg.r4_late) {
	      if (auto e = lk_drop_apply(w, g.inc, ++g.lk->seq, g.inc, d)) {
		return e;
	      }
	    }
	    /* a successor's clients, it dead before they reclaimed */
	    for (auto& o : w.gws) {
	      for (size_t ci = 0; ci < o.lk->clients.size(); ++ci) {
		auto& cl = o.lk->clients[ci];
		if (!o.alive && o.lk->pred == g.inc && cl.reclaim &&
		    !cl.from_inc) {
		  lk_lose_dropped(w, cl, g.inc, ci);
		  if (o.lk->write && o.lk->write->applied) {
		    cl.unknown.fill(1);	// its reclaim applied, not answered
		  }
		}
	      }
	    }
	    w.rwins.erase(g.inc);
	    g.lk->cached = false;
	    /* its own requests queued behind those rows, as recheck()'s
	     * wake(oid) (round 15) */
	    if (d.shrinks() && !g.lk->waits.empty()) {
	      g.lk->wake = 1;
	      g.lk->wake_bare = 1;
	    }
	    return std::nullopt;
	  });
    }
  }
  /* FSIO_MODEL_R4 stage 3, stage 5 ((x1), 2026-12-14):  the kept-state
   * carry (3.3 step 5, K2c), one lockf exec on the head before any new
   * call:  its kept releases first (`earlier`, with their `expired`), then
   * the carry, its NLM clients' kept locks rebound from the revoked
   * generation to the live one, only what each knows it holds.  The class
   * (a stand-in until R4's build:  `carry` is a field of the op there)
   * checks each carried row is held under the revoked generation in the
   * table the kept releases leave;  one not held (a peer acted):  nothing
   * applied, not counted, the row named, and the gateway revokes
   * everything, NLM included, a new generation served.  Calls wait while
   * the carry is owed (a model limit:  no call's exec carries it) */
  if (cfg.r4 && lk0.nlm_locks_kept_at_revocation && !lk0.write && !lk0.confirm) {
    /* round 15, M3:  its exec fails with an op error, applied or not:  the
     * carry stays owed, its kept releases kept, and it is tried again */
    /* FSIO_MODEL_R4_LATE:  or applied later, after another try */
    for (const int fails : {0, 1, 2, 3}) {
    if ((fails && (!cfg.lock_fails || lk0.fails)) ||
	(fails == 3 && !cfg.r4_late)) {
      continue;
    }
    add(fmt::format("gw{} carries its NLM locks{}", g0.inc, !fails ? "" :
		    fails == 1 ? ", fails, applied" :
		    fails == 2 ? ", fails, not applied" :
		    ", fails, still in flight"),
	[fails](World& w, Gw& g) -> std::optional<std::string> {
      auto& lk = *g.lk;
      if (fails) {
	++lk.fails;
      }
      if (fails == 2) {
	return std::nullopt;
      }
      if (fails == 3) {
	LkLate l;
	l.carry = true;
	l.in.incarnation = g.inc;
	l.in.seq = ++lk.seq;
	l.in.expired = lk.unreleased_expired;
	l.in.earlier = lk.unreleased;
	l.clients = lk.clients;
	l.gen = lk.gen;
	l.kept_gen = lk.nlm_locks_kept_gen;
	lk.late.push_back(std::move(l));
	return std::nullopt;
      }
      auto plan = r4_carry_plan(w.head, g.inc, lk.clients, lk.gen,
				lk.nlm_locks_kept_gen, lk.unreleased);
      if (plan.error) {
	return plan.error;
      }
      if (plan.missing && fails) {
	return std::nullopt;		// refused, the refusal lost too
      }
      if (plan.missing && cfg.lock_failover && w.head.lockf) {
	/* a revocation the record gives no cause for (M3) */
	bool all = true;
	for (size_t ci = 0; ci < lk.clients.size(); ++ci) {
	  const auto& c = lk.clients[ci];
	  const auto held = lk_held_at(w.head.lockf->table, g.inc, ci, lk.gen);
	  for (size_t b = 0; b < LOCK_BYTES; ++b) {
	    all &= held[b] >= c.kept[b];
	  }
	}
	if (all && lk.unreleased.empty()) {
	  return fmt::format("gw{} revokes NLM locks the record holds for it",
			     g.inc);
	}
      }
      if (plan.missing) {
	/* nothing applied, its kept releases included:  they stay kept,
	 * for the re-check's retry */
	r4_revoke_nlm(w, g);
	r4_revoke_all(w, g);		// v4 state too, the next generation
	lk.nlm_locks_kept_at_revocation = 0;
	if (auto k = w.r4keys.find(g.inc); k != w.r4keys.end()) {
	  k->second.gen = lk.gen;	// the clearing swap
	  k->second.eb_writer = 0;
	  k->second.eb_max = 0;
	}
	r4_own_window(w, g);
	return std::nullopt;
      }
      fsio::lockf_in in;
      in.incarnation = g.inc;
      in.seq = ++lk.seq;
      in.earlier = std::move(plan.deltas);
      in.expired = lk.unreleased_expired;
      if (!in.earlier.empty() && w.head.lockf) {
	fsio::lockf_out out;
	cls_rgw_fsio_effects fx;
	const auto before = w.head;
	if (int r = fsio::lockf_apply(w.head, in, out, fx); r < 0) {
	  w.head = before;
	  return fmt::format("gw{}'s carry exec returned {}", g.inc, r);
	}
	lk_kept_landed(w, before, lk.kept_drops);
	apply_remove_head(w, fx);
	if (std::any_of(in.earlier.begin(), in.earlier.end(),
			[](const auto& d) { return d.shrinks(); })) {
	  for (auto& o : w.gws) {
	    if (fails) {
	      o.lk->wake_lost = 1;	// the reply that names them lost
	    } else if (o.inc != g.inc && o.alive &&
		       out.waiting.contains(o.inc)) {
	      o.lk->wake = 1;
	      o.lk->wake_deltas.push_back(cls_rgw_fsio_lockf_delta{});
	    }
	  }
	}
      }
      if (fails) {
	return std::nullopt;
      }
      const bool released = !lk.unreleased.empty();
      lk.unreleased.clear();
      lk.unreleased_expired.clear();
      lk.kept_drops.clear();
      lk.nlm_locks_kept_at_revocation = 0;
      /* the calls the lapse left unanswered:  answered as failed, the
       * client holding what it held;  a downgrade, or a release, asked
       * again, and answered by what was carried */
      for (size_t ci = 0; ci < lk.clients.size(); ++ci) {
	auto& c = lk.clients[ci];
	if (c.moved) {
	  continue;
	}
	const auto held = w.head.lockf ?
	  lk_held_gen(w.head.lockf->table, g.inc, ci, lk.gen) : lock_bytes{};
	for (size_t b = 0; b < LOCK_BYTES; ++b) {
	  if (c.unknown[b] && !c.retry[b]) {
	    if (!c.sure[b] || (c.asks_again[b] &&
			       !FSIO_SKIP_CHECK(R4_DOWNGRADE_BY_RECORD))) {
	      c.told[b] = held[b];
	    }
	    c.unknown[b] = 0;
	    c.sure[b] = 0;
	    c.asks_again[b] = 0;
	  }
	}
      }
      lk.cached = false;
      /* its own waiters re-checked after its kept releases, as recheck()'s
       * wake(oid) */
      if (released && !lk.waits.empty()) {
	lk.wake = 1;
	lk.wake_bare = 1;
      }
      return std::nullopt;
    }, fails != 0);
    }
  }
  /* FSIO_MODEL_R4:  its grace ends in steps (round 12, 3.4, and the
   * re-read chosen 2026-12-14):  it re-lists and re-reads the
   * predecessor's key (listed:  it waits, (b3) stopping the predecessor);
   * declared_by, conditional on the rearms that read found (no key:  ended
   * already;  failed:  it keeps the predecessor, and retries only once the
   * predecessor is unlisted and its grace over);  the drops bounded by the
   * generation that read found, the node record's sweep and the window's
   * removal;  the key's removal, conditional the same way (failed:  it
   * stops, the key left to the peers) */
  if (ends_by_key() && lk0.start_read) {
    add(fmt::format("gw{} reads gw{}'s key", g0.inc, lk0.pred),
	[](World& w, Gw& g) {
	  auto& lk = *g.lk;
	  if (auto k = w.r4keys.find(lk.pred); k != w.r4keys.end()) {
	    lk.pred_gen = k->second.gen;
	    lk.pred_rearms = k->second.rearms;
	  } else {
	    lk.pred_gen = R4_ALL_GENS;	// no key:  counts as ended
	  }
	  lk.start_read = 0;
	  return std::optional<std::string>{};
	});
  }
  if (ends_by_key() && lk0.pred && !lk0.start_read && !lk0.write &&
      !lk0.confirm) {
    const auto pred = lk0.pred;
    /* its grace over:  dead, and no exec it sent before a stop still to
     * land (round 13's review, M1) */
    const bool graced = !w0.watches.contains(pred) &&
      std::none_of(w0.gws.begin(), w0.gws.end(), [pred](const Gw& o) {
	return o.inc == pred && ((o.alive && !cfg.r6_rearm) ||
				 o.lk->stopped_mid_write);
      });
    /* step 1:  unlisted, and its grace over from its unlisting, as a
     * peer's presumption waits (round 14;  round 12's repair 5 waited only
     * after a failed declared_by) */
    if (lk0.grace_step == 0 && graced) {
      add(fmt::format("gw{}'s grace ends:  re-lists, reads gw{}'s key",
		      g0.inc, pred),
	  [](World& w, Gw& g) {
	    auto& lk = *g.lk;
	    if (auto k = w.r4keys.find(lk.pred); k != w.r4keys.end()) {
	      lk.pred_rearms = k->second.rearms;
	      lk.grace_max = k->second.gen;
	    } else {
	      lk.grace_max = R4_ALL_GENS;
	    }
	    lk.grace_step = 1;
	    return std::optional<std::string>{};
	  });
    }
    if (lk0.grace_step == 1) {
      add(fmt::format("gw{}'s grace ends:  declared_by", g0.inc),
	  [](World& w, Gw& g) {
	    auto& lk = *g.lk;
	    if (auto k = w.r4keys.find(lk.pred); k != w.r4keys.end()) {
	      if (lk.grace_max == R4_ALL_GENS ||
		  k->second.rearms != lk.pred_rearms) {
		lk.grace_step = 0;		// kept:  step 1 again, graced
		return std::optional<std::string>{};
	      }
	      k->second.eb_writer = g.inc;
	      k->second.eb_max = lk.grace_max;
	    }
	    lk.grace_step = 2;
	    return std::optional<std::string>{};
	  });
    }
    if (lk0.grace_step == 2 &&
	r4_opens_left(w0, pred, fsio::expired_t::EVERY)) {
      add(fmt::format("gw{}'s grace ends:  gw{}'s opens expired first",
		      g0.inc, pred),
	  [](World& w, Gw& g) {
	    return r4_expire_opens(w, g.lk->pred, g.inc);
	  });
    } else if (lk0.grace_step == 2) {
      add(fmt::format("gw{}'s grace ends:  drops", g0.inc),
	  [](World& w, Gw& g) {
	    auto& lk = *g.lk;
	    lk_drop_crecs(w, lk.pred);	// (B′)
	    if (cfg.lock_failover || cfg.r4_nlm) {
	      lk_lose_residue(w, lk.pred, lk.grace_max);
	    }
	    const auto d = lk_drop_plan_of(w, lk.pred, true, lk.grace_max);
	    if (auto e = lk_drop_apply(w, g.inc, ++lk.seq, lk.pred, d)) {
	      return e;
	    }
	    for (auto& c : lk.clients) {
	      if (c.reclaim) {
		lk_lose(c, true);
	      }
	    }
	    if (cfg.r6_rearm) {		// its process may still run
	      r6_lose_dropped(w, lk.pred);
	    }
	    /* and clients that stayed on the predecessor */
	    lk_holders_of(w, lk.pred, [pred = lk.pred](Gw& o) {
	      if (o.inc == pred) {
		for (auto& cl : o.lk->clients) {
		  lk_lose(cl, true);
		}
	      }
	    });
	    w.swept.insert(lk.pred);
	    if (auto rw = w.rwins.find(lk.pred);
		rw != w.rwins.end() && rw->second.runner == g.inc &&
		!window_in_key()) {
	      w.rwins.erase(rw);
	    }
	    lk.cached = false;
	    lk.grace_step = 3;
	    return std::optional<std::string>{};
	  });
      if (cfg.lock_fails && !lk0.fails &&
	  lk_any(lk_unreleased_of(lk_drop_plan_of(w0, lk0.pred, true,
						  lk0.grace_max)))) {
	for (const bool landed : {true, false}) {
	  add(fmt::format("gw{}'s grace ends:  drops, fsio_lockf fails, {}",
			  g0.inc, landed ? "applied" : "not applied"),
	      [landed](World& w, Gw& g) {
		return lk_drop_fails(w, g, g.lk->pred, g.lk->grace_max, landed);
	      });
	}
      }
    }
    if (lk0.grace_step == 3) {
      add(fmt::format("gw{}'s grace ends:  key removed", g0.inc),
	  [](World& w, Gw& g) {
	    auto& lk = *g.lk;
	    if (auto k = w.r4keys.find(lk.pred);
		k != w.r4keys.end() && k->second.rearms == lk.pred_rearms &&
		k->second.gen <= k->second.eb_max) {
	      w.r4keys.erase(k);
	      w.incs.erase(lk.pred);
	    }
	    if (auto rw = w.rwins.find(lk.pred); window_in_key() &&
		rw != w.rwins.end() &&
		(rw->second.runner == g.inc || !w.incs.contains(lk.pred))) {
	      w.rwins.erase(rw);
	    }
	    lk.pred = 0;
	    lk.grace_step = 0;
	    return std::optional<std::string>{};
	  });
    }
  }
  /* §9 (R1):  its grace ends:  what its clients did not reclaim of its
   * predecessor's rows is dropped, and they lose it */
  if (!ends_by_key() && lk0.pred && !lk0.write && !lk0.confirm) {
    add(fmt::format("gw{}'s grace ends", g0.inc), [](World& w, Gw& g) {
      auto& lk = *g.lk;
      if (cfg.lock_failover || cfg.r4_nlm) {
	lk_lose_residue(w, lk.pred);	// R6:  failed-over clients' too
      }
      lk_drop_crecs(w, lk.pred);	// (B′)
      if (auto e = lk_drop(w, g.inc, ++lk.seq, lk.pred, true)) {
	return e;
      }
      for (auto& c : lk.clients) {
	if (c.reclaim) {
	  lk_lose(c, true);
	}
      }
      if (cfg.reclaim_windows) {
	if (auto rw = w.rwins.find(lk.pred);
	    rw != w.rwins.end() && rw->second.runner == g.inc) {
	  w.rwins.erase(rw);
	  w.incs.erase(lk.pred);
	  w.r4keys.erase(lk.pred);
	}
      }
      lk.pred = 0;
      lk.cached = false;
      return std::optional<std::string>{};
    });
    if (cfg.lock_fails && !lk0.fails &&
	lk_any(lk_unreleased_of(lk_drop_plan_of(w0, lk0.pred, true)))) {
      for (const bool landed : {true, false}) {
	add(fmt::format("gw{}'s grace ends:  drops, fsio_lockf fails, {}",
			g0.inc, landed ? "applied" : "not applied"),
	    [landed](World& w, Gw& g) {
	      return lk_drop_fails(w, g, g.lk->pred, R4_ALL_GENS, landed);
	    });
      }
    }
  }
  if (lk0.write) {
    const auto who = fmt::format("{} {}", lk_name(g0, lk0.write->client),
				 lk0.write->what);
    if (lk0.write->phase == LkPhase::REREAD) {
      add(who + ":  read after ESTALE", lk_plan);
      return;
    }
    add(who + ":  fsio_lockf", [](World& w, Gw& g) {
      return lk_send(w, g, false);
    });
    /* FSIO_MODEL_LOCK_LOST:  a close's release, or a delegation's return,
     * neither written nor kept, by whatever fault:  nobody asks again */
    if (cfg.lock_lost && !lk0.fails && lk0.write->plan.changes &&
	(lk0.write->closes || lk0.write->deleg == 0)) {
      add(who + ":  lost, not kept", [](World& w, Gw& g) {
	++g.lk->fails;
	g.lk->cached = false;
	if (g.lk->write->applied) {	// an earlier send landed:  no WAKE
	  for (auto& o : w.gws) {
	    o.lk->wake_lost = 1;
	  }
	}
	lk_unknown(w, g, *g.lk->write);
	return lk_done(w, g, -EBUSY);
      }, true);
    }
    /* FSIO_MODEL_LOCK_FAILS:  a release's exec fails with an op error,
     * landed or not:  the copy not known, the call answered with the error
     * (its outcome unknown to the client), its removals kept for the
     * re-check (rgw_fsio_lock.cc:528-545, :764-770) */
    if (cfg.lock_fails && !lk0.fails && lk0.write->plan.changes &&
	(!lk0.write->reclaims || lk0.write->releases) &&
	!lk0.write->wakes && !lk0.write->undoes &&
	!lk0.write->share &&
	(!lk0.write->type || lk0.write->closes || lk0.write->deleg == 0) &&
	lk_any(lk_unreleased_of(
		 cls_rgw_fsio_lockf_delta{*lk0.write->plan.changes}))) {
      for (const bool landed : {true, false}) {
	add(who + (landed ? ":  fsio_lockf fails, applied" :
		   ":  fsio_lockf fails, not applied"),
	    [landed](World& w, Gw& g) -> std::optional<std::string> {
	  auto& lk = *g.lk;
	  auto& wr = *lk.write;
	  const cls_rgw_fsio_lockf_delta d{*wr.plan.changes};
	  if (landed) {
	    fsio::lockf_in in;
	    in.incarnation = g.inc;
	    in.delta = d;
	    in.waiting = wr.waiting;
	    in.queue = wr.queue;
	    in.seq = lk.seq;
	    in.expired = wr.expired;
	    if (wr.reclaims) {
	      in.reclaims_from = wr.expired;
	    }
	    in.earlier = wr.earlier;
	    if (!wr.earlier.empty()) {
	      in.expired.insert(lk.unreleased_expired.begin(),
				lk.unreleased_expired.end());
	    }
	    fsio::lockf_out out;
	    cls_rgw_fsio_effects fx;
	    const auto before = w.head;
	    if (lockf_exec(w.head, in, out, fx) < 0 || out.refused) {
	      w.head = before;
	    } else {
	      if (!wr.earlier.empty()) {
		lk_kept_landed(w, before, lk.kept_drops);
	      }
	      apply_remove_head(w, fx);
	      /* no WAKE on a failure:  the periodic re-checks owe it, its own
	       * waiters' too */
	      if (d.shrinks()) {
		for (auto& o : w.gws) {
		  o.lk->wake_lost = 1;
		}
	      }
	    }
	  }
	  /* an earlier send of it landed, its reply lost:  no WAKE for that
	   * either */
	  if (!landed && wr.applied && d.shrinks()) {
	    for (auto& o : w.gws) {
	      o.lk->wake_lost = 1;
	    }
	  }
	  ++lk.fails;
	  lk.cached = false;
	  lk.unreleased.push_back(lk_unreleased_of(d));
	  lk.unreleased_expired.insert(wr.expired.begin(), wr.expired.end());
	  lk_unknown(w, g, wr);
	  return lk_done(w, g, -EBUSY);	// answered with the error
	});
      }
    }
    /* a downgrade fails with an op error, applied or not:  never answered
     * so, tried again from the record, or by its client (-EBUSY) */
    if (cfg.lock_fails && !cfg.lock_windows && !lk0.fails &&
	lk0.write->type == static_cast<uint8_t>(rgw::fsio::lock_type::READ) &&
	!lk0.write->reclaims && !lk0.write->wakes && !lk0.write->deleg &&
	!lk0.write->share && !lk0.write->closes && lk0.write->plan.changes &&
	lk0.write->plan.result == 0) {
      const auto& c = lk0.clients[lk0.write->client];
      bool downgrade = false;
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	downgrade |= lk_covers(lk0.write->range, b) && !c.unknown[b] &&
	  c.told[b] == static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
      }
      for (const bool landed : {true, false}) {
	if (!downgrade) {
	  break;
	}
	add(who + (landed ? ":  the downgrade fails, applied" :
		   ":  the downgrade fails, not applied"),
	    [landed](World& w, Gw& g) -> std::optional<std::string> {
	  auto& lk = *g.lk;
	  auto& wr = *lk.write;
	  if (landed) {
	    fsio::lockf_in in;
	    in.incarnation = g.inc;
	    in.delta = cls_rgw_fsio_lockf_delta{*wr.plan.changes};
	    in.seq = lk.seq;
	    in.expired = wr.expired;
	    if (wr.reclaims) {
	      in.reclaims_from = wr.expired;
	    }
	    in.earlier = wr.earlier;
	    fsio::lockf_out out;
	    cls_rgw_fsio_effects fx;
	    const auto before = w.head;
	    if (lockf_exec(w.head, in, out, fx) < 0 || out.refused) {
	      w.head = before;
	    } else {
	      apply_remove_head(w, fx);
	      for (auto& o : w.gws) {
		o.lk->wake_lost = 1;	// no WAKE on a failure
	      }
	    }
	  }
	  ++lk.fails;
	  lk.cached = false;
	  if (FSIO_SKIP_CHECK(DOWNGRADE_ASKED_AGAIN)) {
	    lk.write.reset();		// answered as failed
	    return std::nullopt;
	  }
	  lk_unknown(w, g, wr);
	  wr.tries = 0;
	  wr.applied = 0;
	  wr.phase = LkPhase::REREAD;
	  return std::nullopt;
	}, true);
      }
    }
    /* round 16, H1:  an upgrade of a read lock fails with an op error,
     * applied or not:  the client answered with the error, its read lock
     * what it still holds, and the undo that restores it kept */
    if (cfg.r4_late && cfg.lock_fails && !lk0.fails && lk0.write->type ==
	static_cast<uint8_t>(rgw::fsio::lock_type::WRITE) &&
	!lk0.write->reclaims && !lk0.write->wakes && lk0.write->plan.changes &&
	lk0.write->plan.result == 0) {
      const auto& c = lk0.clients[lk0.write->client];
      bool upgrades = false;
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	upgrades |= lk_covers(lk0.write->range, b) && !c.unknown[b] &&
	  c.told[b] == static_cast<uint8_t>(rgw::fsio::lock_type::READ);
      }
      for (const bool landed : {true, false}) {
	if (!upgrades) {
	  break;
	}
	add(who + (landed ? ":  the upgrade fails, applied" :
		   ":  the upgrade fails, not applied"),
	    [landed](World& w, Gw& g) -> std::optional<std::string> {
	  auto& lk = *g.lk;
	  const auto& wr = *lk.write;
	  if (landed) {
	    fsio::lockf_in in;
	    in.incarnation = g.inc;
	    in.delta = cls_rgw_fsio_lockf_delta{*wr.plan.changes};
	    in.seq = lk.seq;
	    in.expired = wr.expired;
	    if (wr.reclaims) {
	      in.reclaims_from = wr.expired;
	    }
	    in.earlier = wr.earlier;
	    fsio::lockf_out out;
	    cls_rgw_fsio_effects fx;
	    const auto before = w.head;
	    if (lockf_exec(w.head, in, out, fx) < 0 || out.refused) {
	      w.head = before;
	    } else {
	      apply_remove_head(w, fx);
	    }
	  }
	  auto& c = lk.clients[wr.client];
	  std::optional<rgw::fsio::lock_row> row;
	  if (w.head.lockf) {
	    row = lk_row(w.head.lockf->table, g, wr.client);
	  }
	  if (row) {
	    cls_rgw_fsio_lockf_delta undo;
	    for (size_t b = 0; b < LOCK_BYTES; ++b) {
	      if (!lk_covers(wr.range, b)) {
		continue;
	      }
	      /* held for write before the call, and after it:  the failure
	       * leaves nothing in doubt there, and the undo leaves it be
	       * (round 16's review, M3) */
	      const bool held = !c.unknown[b] && c.told[b] ==
		static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
	      if (held && !FSIO_SKIP_CHECK(R4_UNDO_LEAVES_HELD_WRITE)) {
		continue;
	      }
	      const auto r = b == LOCK_BYTES - 1 ?
		rgw::fsio::lock_range{b, 0, true} :
		rgw::fsio::lock_range{b, 1, false};
	      undo.lock_ops.push_back(
		{c.told[b] ? rgw::fsio::lock_op::LOCK :
		 rgw::fsio::lock_op::UNLOCK, *row, rgw::fsio::lock_type::READ,
		 r});
	      if (!held) {
		c.unknown[b] = 1;	// until the undo lands
		c.sure[b] = c.told[b];
	      }
	    }
	    lk.unreleased.push_back(std::move(undo));
	  }
	  ++lk.fails;
	  lk.cached = false;
	  lk.write.reset();
	  return std::nullopt;
	}, true);
      }
    }
    /* round 15, item 24:  a failed-over client's reclaim fails with an op
     * error, applied or not:  DELAY, and the client reclaims again */
    if (cfg.r4 && cfg.lock_fails && !lk0.fails && lk0.write->takes &&
	lk0.write->plan.changes) {
      for (const int landed : {1, 0, 2}) {
	if (landed == 2 && !cfg.r4_late) {
	  continue;
	}
	add(who + (landed == 1 ? ":  fsio_lockf fails, applied" :
		   landed == 0 ? ":  fsio_lockf fails, not applied" :
		   ":  fsio_lockf fails, still in flight"),
	    [landed](World& w, Gw& g) -> std::optional<std::string> {
	  auto& lk = *g.lk;
	  auto& wr = *lk.write;
	  if (landed) {
	    fsio::lockf_in in;
	    in.incarnation = g.inc;
	    in.delta = cls_rgw_fsio_lockf_delta{*wr.plan.changes};
	    in.seq = lk.seq;
	    in.expired = wr.expired;
	    if (wr.reclaims) {
	      in.reclaims_from = wr.expired;
	    }
	    if (landed == 2) {		// lands after another try, or never
	      LkLate l;
	      l.handle = g.handle;
	      l.in = std::move(in);
	      lk.late.push_back(std::move(l));
	      lk_unknown(w, g, wr);
	      ++lk.fails;
	      lk.cached = false;
	      lk.write.reset();
	      return std::nullopt;
	    }
	    fsio::lockf_out out;
	    cls_rgw_fsio_effects fx;
	    const auto before = w.head;
	    if (lockf_exec(w.head, in, out, fx) < 0 || out.refused) {
	      w.head = before;
	    } else {
	      apply_remove_head(w, fx);
	      for (auto& o : w.gws) {
		o.lk->wake_lost = 1;
	      }
	    }
	  }
	  lk_unknown(w, g, wr);
	  ++lk.fails;
	  lk.cached = false;
	  lk.write.reset();
	  return std::nullopt;
	}, true);
      }
    }
    if (lk0.lost < cfg.resends) {
      add(who + ":  fsio_lockf, reply lost", [](World& w, Gw& g) {
	return lk_send(w, g, true);
      });
    }
    return;
  }
  /* FSIO_MODEL_LOCK_FAILS:  with no call to carry them, the re-check
   * sends the failed releases kept in one write of their own, no delta
   * of its own ((k1), R4;  LockCoordinator::recheck) */
  if (!lk0.unreleased.empty()) {
    add(fmt::format("gw{} re-check retries a failed release", g0.inc),
	[](World& w, Gw& g) -> std::optional<std::string> {
	  auto& lk = *g.lk;
	  fsio::lockf_in in;
	  in.incarnation = g.inc;
	  in.seq = ++lk.seq;
	  in.earlier = lk.unreleased;
	  in.expired = lk.unreleased_expired;
	  if (r4_undo_refused(w, g, in.earlier)) {
	    return fmt::format("a kept undo no open admits refuses gw{}'s "
			       "every lock write here", g.inc);
	  }
	  fsio::lockf_out out;
	  cls_rgw_fsio_effects fx;
	  const auto before = w.head;
	  if (int r = lockf_exec(w.head, in, out, fx); r < 0) {
	    w.head = before;
	    return fmt::format("gw{}'s re-check write returned {}", g.inc, r);
	  }
	  lk_kept_landed(w, before, lk.kept_drops);
	  apply_remove_head(w, fx);
	  if (std::any_of(in.earlier.begin(), in.earlier.end(),
			  [](const auto& d) { return d.shrinks(); })) {
	    for (auto& o : w.gws) {
	      if (o.inc != g.inc && o.alive && out.waiting.contains(o.inc)) {
		o.lk->wake = 1;
		o.lk->wake_deltas.push_back(cls_rgw_fsio_lockf_delta{});
	      }
	    }
	  }
	  lk.unreleased.clear();
	  lk.unreleased_expired.clear();
	  lk.kept_drops.clear();
	  lk.cached = false;
	  /* recheck()'s wake(oid) after its retries:  its own waiters */
	  if (!lk.waits.empty()) {
	    lk.wake = 1;
	    lk.wake_bare = 1;
	  }
	  return std::nullopt;
	});
  }
  /* §4 (L5):  the periodic re-check of its waiters, for the wake a dead
   * gateway owed;  only after a death, so that it hides no other.  A
   * stale handle has no open on the head, so the record's waiting set
   * never names its gateway ((m2)):  every wake owed it is the re-check's */
  if (!lk0.wake && !lk0.waits.empty() &&
      (lk0.wake_lost || lk0.stale_handle || std::any_of(w0.gws.begin(), w0.gws.end(), [](const Gw& o) {
	return !o.alive || o.zombie;
      }))) {
    add(fmt::format("gw{} re-checks its waiters", g0.inc), [](World&, Gw& g) {
      g.lk->wake = 1;
      g.lk->wake_bare = 1;
      return std::nullopt;
    });
  }
  if (lk0.wake && !lk0.confirm) {
    add(fmt::format("gw{} wake arrives", g0.inc), [](World& w, Gw& g) {
      auto& lk = *g.lk;
      /* the narrow push (the write-up's §10):  the releasing writes'
       * deltas applied to the copy;  one that does not apply, or a wake
       * with none, and the record is read */
      if (lk.cached && !lk.wake_bare) {
	auto l = lk.rec.value_or(cls_rgw_fsio_lockf{});
	bool ok = true;
	for (const auto& d : lk.wake_deltas) {
	  ok = ok && d.apply_to(l.table) == 0;
	}
	if (ok) {
	  lk.rec = std::move(l);
	} else {
	  lk.cached = false;
	}
      } else {
	lk.cached = false;
      }
      lk.wake = 0;
      lk.wake_bare = 0;
      lk.wake_deltas.clear();
      lk.wake_lost = 0;
      LkWrite wr;
      wr.what = "wake";
      wr.wakes = true;
      wr.make = [](const auto& t, const auto& waits) {
	return rgw::fsio::plan_wake(t, waits);
      };
      return lk_begin(w, g, std::move(wr));
    });
  }
  if (lk0.confirm) {
    confirm_actions(w0, g0, add);
  }
  for (size_t ci = 0; ci < lk0.clients.size(); ++ci) {
    const auto& c0 = lk0.clients[ci];
    const auto who = lk_name(g0, ci);
    if (c0.moved) {
      continue;			// R6:  failed over, its state with it
    }
    if (lk0.nlm_locks_kept_at_revocation) {
      continue;			// stage 3:  the carry goes first on the head
    }
    /* (B′):  its open record's write lands, not waited on */
    if (c0.rec == 1 || c0.rec == 3 || c0.rec == 4) {
      add(who + " open record lands", [ci](World& w, Gw& g) {
	auto& c = g.lk->clients[ci];
	const std::pair<uint64_t, uint8_t> k{g.inc, static_cast<uint8_t>(ci)};
	if (c.rec == 3) {
	  w.crecs.erase(k);
	  c.rec = 0;
	} else {
	  w.crecs.insert(k);
	  c.rec = c.rec == 4 ? 3 : 2;
	}
	return std::nullopt;
      });
    }
    /* (B′):  its reclaimed open made:  the record retired, guarded;  gone,
     * the window ended meanwhile, and the open is not kept */
    if (c0.retire) {
      add(who + " retires its open record", [ci](World& w, Gw& g) {
	auto& c = g.lk->clients[ci];
	const std::pair<uint64_t, uint8_t> k{c.reopen_inc, c.reopen_ci};
	c.retire = 0;
	c.reopen_inc = 0;
	c.reopen_ci = 0;
	if (w.crecs.erase(k)) {
	  c.rec = 1;			// its own open's, set
	  return std::optional<std::string>{};
	}
	return lk_no_grace(w, g, ci);	// the window ended meanwhile
      });
      continue;
    }
    /* (B′):  an open it had at its gateway's death, reclaimed:  its record
     * found at an incarnation it may reclaim from;  none, NO_GRACE */
    if (cfg.open_records && c0.reopen_inc && c0.open == 0) {
      const std::pair<uint64_t, uint8_t> k{c0.reopen_inc, c0.reopen_ci};
      if (!w0.crecs.contains(k)) {
	add(who + " open reclaim:  NO_GRACE", [ci](World& w, Gw& g) {
	  return lk_no_grace(w, g, ci);
	});
      } else {
	bool auth = lk0.pred == c0.reopen_inc;	// a restart, in grace
	if (!auth && cfg.reclaim_windows) {
	  const auto rw = w0.rwins.find(c0.reopen_inc);
	  auth = rw != w0.rwins.end() &&
	    (rw->second.state == RW_OPEN ||
	     (rw->second.state == RW_SUCCEEDED && rw->second.runner == g0.inc));
	}
	/* step 3a:  a writer's, while the dead gateway's session stands,
	 * fences it there and joins that session */
	if (auth) {
	  add(who + " reclaims its open",
	      [ci](World& w, Gw& g) -> std::optional<std::string> {
	    fsio::join_out out;
	    const auto& c0 = g.lk->clients[ci];
	    const int r = lk_open(w, g, c0.writes, out,
				  lk_in_session(w) ? c0.reopen_inc : 0);
	    /* R6's grace, G (DECISIONS 2026-12-17):  from the presumption to
	     * the window's end nothing is granted against what a dead
	     * gateway's clients may reclaim.  While this client's open stood,
	     * another's deny or delegation conflicting with it was refused,
	     * so one that refuses its reclaim was granted in that time, and
	     * ganesha ends a reclaim that is refused.  Its own deny or
	     * delegation under the dead incarnation refuses it only until
	     * its own reclaim rebinds them:  reclaimed again later */
	    if ((r == -CLS_RGW_ERR_FSIO_CONFLICT && cfg.lock_delegs) ||
		(r == -CLS_RGW_ERR_FSIO_SHARE_DENIED && cfg.lock_denies)) {
	      const auto& c = g.lk->clients[ci];
	      std::vector<uint64_t> own{c.reopen_inc, c.from_inc, c.home_inc,
					g.lk->pred};
	      if (w.head.lockf &&
		  lk_refused_by_another(w.head.lockf->table, g.inc, own,
					c.writes) &&
		  /* its gateway's rearm took its open off the head, so
		   * another's was granted:  R4's take-up keeps it there */
		  !c.lapsed) {
		return fmt::format("R6's grace:  {}'s open reclaim refused ({}) "
				   "by another client's state granted in its "
				   "reclaim window", lk_name(g, ci), r);
	      }
	      return std::nullopt;
	    }
	    if (r < 0) {
	      return fmt::format("an open reclaim returned {}:  {}", r,
				 lk_name(g, ci));
	    }
	    w.took_nonce();
	    auto& c = g.lk->clients[ci];
	    c.open = cfg.lock_mandatory && w.head.lockf &&
	      !FSIO_SKIP_CHECK(MANDATORY_OPEN_READS_LOCKS) ? 3 : 1;
	    c.cs = out.bound;
	    c.lapsed = 0;
	    c.retire = 1;
	    return std::nullopt;
	  });
	}
      }
    }
    /* R6 (C2, DECISIONS 2026-12-12):  failed over, it reclaims a range a
     * write -- the authority its dead incarnation's open reclaim window --
     * and nothing else until its dead rows hold nothing it knows of */
    if (c0.from_inc && lk_dead_left(w0, c0) &&
	/* a lock call comes under an open, a reclaim's too;  a deny's
	 * reclaim alone comes before it */
	!(c0.open == 0 && !(c0.deny && cfg.lock_denies && !cfg.r4_late))) {
      auto rw = w0.rwins.find(c0.from_inc);
      const bool listed = cfg.r4 && w0.watches.contains(c0.from_inc);
      /* (q1), round 15:  an NLM client's reclaim takes the range from its
       * old gateway though it is listed again, in the one write, and that
       * gateway is told to forget it:  the client has gone, and nobody
       * else can release it there.  Otherwise EBUSY, reclaimed later */
      const bool takes = listed && cfg.r4_nlm &&
	!FSIO_SKIP_CHECK(R4_NLM_RECLAIM_FROM_LIVE) &&
	std::any_of(w0.gws.begin(), w0.gws.end(), [&c0](const Gw& o) {
	  return o.inc == c0.from_inc && o.lk->node == 1;
	});
      if (listed ? !takes :
	  rw == w0.rwins.end() || rw->second.state != RW_OPEN) {
	continue;
      }
      const auto& t = w0.head.lockf->table;
      if (c0.deny && !c0.deny_unknown &&
	  lk_deny_at(t, c0.from_inc, c0.from_ci)) {
	add(who + " reclaims its deny", [ci](World& w, Gw& g) {
	  const auto& c = g.lk->clients[ci];
	  LkWrite wr;
	  wr.client = ci;
	  wr.what = "reclaim deny";
	  wr.reclaims = true;
	  wr.releases = true;
	  wr.expired = {c.from_inc};
	  wr.make = [inc = g.inc, ci, from = c.from_inc, fci = c.from_ci,
		     deny = c.deny](const auto& t, const auto&) {
	    return lk_rebind_deny_plan(t, inc, ci, from, fci, deny);
	  };
	  return lk_begin(w, g, std::move(wr));
	});
      }
      if (c0.deleg && !c0.deleg_unknown &&
	  lk_deleg_at(t, c0.from_inc, c0.from_ci)) {
	add(who + " reclaims its delegation", [ci](World& w, Gw& g) {
	  const auto& c = g.lk->clients[ci];
	  LkWrite wr;
	  wr.client = ci;
	  wr.what = "reclaim delegation";
	  wr.reclaims = true;
	  wr.expired = {c.from_inc};
	  wr.make = [from = c.from_inc, fci = c.from_ci](const auto& t,
							 const auto&) {
	    return lk_rebind_deleg_plan(t, from, fci);
	  };
	  return lk_begin(w, g, std::move(wr));
	});
      }
      const auto dead_b = lk_held_at(t, c0.from_inc, c0.from_ci);
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	if ((!dead_b[b] && !c0.retry[b]) || !c0.told[b] || (c0.unknown[b] && !c0.retry[b])) {
	  continue;
	}
	add(fmt::format("{} reclaims [{}]", who, b), [ci, b](World& w, Gw& g) {
	  const auto& c = g.lk->clients[ci];
	  LkWrite wr;
	  wr.client = ci;
	  wr.what = fmt::format("reclaim [{}]", b);
	  wr.reclaims = true;
	  wr.takes = b;
	  wr.expired = {c.from_inc};
	  wr.make = [inc = g.inc, ci, from = c.from_inc, fci = c.from_ci, b,
		     type = c.told[b], gen = g.lk->gen](const auto& t,
							const auto& waits) {
	    return lk_rebind_plan(t, waits, inc, ci, from, fci, b, type, gen);
	  };
	  g.lk->cached = false;		// the driver's reads the record first
	  return lk_begin(w, g, std::move(wr));
	});
      }
      continue;
    }
    if (c0.open == 3) {
      add(who + " open reads the locks", [ci](World& w, Gw& g) {
	lk_read(w, g);
	g.lk->clients[ci].open = 1;
	return std::nullopt;
      });
      continue;
    }
    if (cfg.lock_mandatory && c0.open == 1 && c0.io == 0) {
      add(who + " write", [ci](World& w, Gw& g) {
	auto& lk = *g.lk;
	auto blocked = [&] {
	  return lk.copy && lk.copy->io_conflict(g.inc, ci + 1,
						 rgw::fsio::lock_type::WRITE,
						 IO_RANGE.offset,
						 IO_RANGE.length);
	};
	if (!blocked()) {
	  lk.clients[ci].io = 1;
	  return std::nullopt;
	}
	lk_read(w, g);			// before it blocks;  then tried again
	if (blocked()) {
	  lk.clients[ci].io = 2;
	}
	return std::nullopt;
      });
    }
    if (lk0.confirm || (c0.open == 1 && c0.io == 1)) {
      continue;		// the handle's mutex;  a close waits for its I/O
    }
    /* another client of this gateway:  open, or with a write delegation */
    bool other_open = false, other_write_deleg = false;
    for (size_t oi = 0; oi < lk0.clients.size(); ++oi) {
      if (oi != ci) {
	other_open |= lk0.clients[oi].open == 1;
	other_write_deleg |= cfg.lock_delegs &&
	  (lk0.clients[oi].deleg == rgw::fsio::lock_deleg::WRITE ||
	   lk0.clients[oi].deleg_unknown);
      }
    }
    /* §9 (R1):  in grace, a client reclaims what it holds -- a deny
     * before it opens again, else its own held deny refuses the open */
    /* FSIO_MODEL_R4_LATE:  after it, as the calls have it (rgw_lock's
     * reclaim comes through an open):  no denies or delegations there */
    /* a successor's, once it has read its predecessor's key:  the rows are
     * of any generation up to the one it names */
    if (lk0.pred && c0.reclaim && !lk0.start_read &&
	(cfg.r4_late || !cfg.lock_denies ? c0.open == 1 : c0.open != 2)) {
      add(who + " reclaims", [ci](World& w, Gw& g) {
	LkWrite wr;
	wr.client = ci;
	wr.what = "reclaim";
	wr.reclaims = true;
	wr.expired = {g.lk->pred};
	wr.make = [inc = g.inc, pred = g.lk->pred, ci,
		   c = g.lk->clients[ci], gen = g.lk->gen,
		   pred_gen = g.lk->pred_gen](const auto& t, const auto&) {
	  return lk_reclaim_plan(t, inc, pred, ci, c, gen, pred_gen, cfg.r4);
	};
	return lk_begin(w, g, std::move(wr));
      });
    }
    if (c0.open == 0) {
      if (other_write_deleg) {
	continue;		// recalled first:  after its return
      }
      if (cfg.open_records && (c0.rec || c0.reopen_inc)) {
	continue;		// (B′):  its record's removal first;  or a reclaim
      }
      /* §7.5:  an open, denying reads or not:  the deny written after
       * the join, under the client's row */
      if (cfg.lock_writers && !lk_in_session(w0) && !lk0.stale_handle &&
	  /* this gateway's own, recalled first */
	  std::none_of(lk0.clients.begin(), lk0.clients.end(),
		       [](const auto& c) { return c.deleg || c.deleg_unknown; })) {
	add(who + " open for writing",
	    [ci](World& w, Gw& g) -> std::optional<std::string> {
	  fsio::join_out out;
	  const int r = lk_open(w, g, true, out);
	  if ((r == -CLS_RGW_ERR_FSIO_CONFLICT && cfg.lock_delegs) ||
	      (r == -CLS_RGW_ERR_FSIO_SHARE_DENIED && cfg.lock_denies)) {
	    return std::nullopt;
	  }
	  if (r < 0) {
	    return fmt::format("an open for writing returned {}:  {}", r,
			       lk_name(g, ci));
	  }
	  w.took_nonce();
	  auto& c = g.lk->clients[ci];
	  c.open = 1;
	  c.writes = 1;
	  c.cs = out.bound;
	  if (cfg.open_records) {
	    c.rec = 1;
	  }
	  return std::nullopt;
	});
      }
      for (uint8_t deny : {uint8_t{0}, rgw::fsio::lock_deny::READ}) {
	if (deny && (!cfg.lock_denies || lk0.pred)) {
	  continue;
	}
	add(who + (deny ? " open denying reads" : " open"),
	    [ci, deny](World& w, Gw& g) -> std::optional<std::string> {
	  g.lk->clients[ci].lapsed = 0;
	  if (g.lk->stale_handle) {	// the file's handle, still there
	    g.lk->clients[ci].open = 1;
	    g.lk->clients[ci].lapsed = ends_by_key();
	    return std::nullopt;
	  }
	  fsio::join_in in{hd(g), 0, false, w.nonce_for_join(), 10,
			   lk_dead_for(w, g)};
	  fsio::join_out out;
	  cls_rgw_fsio_effects fx;
	  const int r = counted_join(w.head, g, in, out, fx);
	  if (r == -CLS_RGW_ERR_FSIO_CONFLICT && cfg.lock_delegs) {
	    return std::nullopt;	// another gateway's write delegation
	  }
	  if (r == -CLS_RGW_ERR_FSIO_SHARE_DENIED && cfg.lock_denies) {
	    return std::nullopt;	// another incarnation's deny
	  }
	  if (r < 0) {
	    return fmt::format("an open returned {}:  {}", r, lk_name(g, ci));
	  }
	  w.took_nonce();
	  g.lk->clients[ci].open = cfg.lock_mandatory && w.head.lockf &&
	    !FSIO_SKIP_CHECK(MANDATORY_OPEN_READS_LOCKS) ? 3 : 1;
	  g.lk->clients[ci].cs = out.bound;
	  g.lk->clients[ci].writes = 0;
	  if (cfg.open_records) {
	    g.lk->clients[ci].rec = 1;	// (B′):  its record, not waited
	  }
	  if (!deny) {
	    return std::nullopt;
	  }
	  LkWrite wr;
	  wr.client = ci;
	  wr.what = "deny reads";
	  wr.share = deny;
	  wr.make = [c = lk_client(g, ci), ci, deny](const auto& t, const auto&) {
	    return rgw::fsio::plan_deny(t, c, ci + 1, deny);
	  };
	  return lk_begin(w, g, std::move(wr));
	});
      }
      continue;
    }
    if (c0.open == 2) {
      continue;
    }
    /* §9 (R1):  in grace, a client only reclaims (above), then may close:
     * its other calls are refused until grace ends */
    if (lk0.pred && c0.reclaim) {
      continue;
    }
    auto deleg = [&](uint8_t type, const std::string& what) {
      add(fmt::format("{} {}", who, what), [ci, type, what](World& w, Gw& g) {
	auto& lk = *g.lk;
	if (type) {
	  ++lk.clients[ci].ops;
	}
	LkWrite wr;
	wr.client = ci;
	wr.what = what;
	wr.deleg = type;
	wr.make = [c = lk_client(g, ci), type](const auto& t, const auto&) {
	  return rgw::fsio::plan_deleg(t, c, type);
	};
	return lk_begin(w, g, std::move(wr));
      });
    };
    using rgw::fsio::lock_deleg;
    if (cfg.lock_delegs && c0.ops < cfg.lock_ops && !lk0.pred) {
      if (c0.deleg != lock_deleg::READ &&
	  std::none_of(lk0.clients.begin(), lk0.clients.end(),
		       [](const auto& c) { return c.open == 1 && c.writes; })) {
	deleg(lock_deleg::READ, "read delegation");
      }
      if (c0.deleg != lock_deleg::WRITE && !other_open) {
	deleg(lock_deleg::WRITE, "write delegation");
      }
    }
    auto close = [ci](World& w, Gw& g) -> std::optional<std::string> {
      /* (B′):  its open record removed, not waited on */
      if (auto& c = g.lk->clients[ci]; c.rec == 1 || c.rec == 2) {
	c.rec = c.rec == 2 ? 3 : 4;
      }
      LkWrite wr;
      wr.client = ci;
      wr.what = "close";
      wr.closes = true;
      wr.range = {0, 0, true};
      /* and its share deny with it (§7.5) */
      wr.make = [inc = g.inc, c = lk_client(g, ci), ci](const auto& t,
							const auto& waits) {
	auto p = rgw::fsio::plan_release(t, waits, inc, ci + 1);
	if (auto d = rgw::fsio::plan_deny(t, c, ci + 1, 0); d.changes) {
	  if (!p.changes) {
	    p.changes.emplace();
	  }
	  for (const auto& n : d.changes->remove_denies) {
	    p.changes->remove_denies.push_back(n);
	  }
	}
	return p;
      };
      return lk_begin(w, g, std::move(wr));
    };
    if (c0.deleg) {
      deleg(0, "delegation return");
    } else {
      add(who + " close", close);
    }
    for (const auto& q : lk0.waits.requests()) {
      if (q.client.client_id == ci + 1) {
	add(fmt::format("{} cancel {}", who, q.id), [ci, id = q.id](World&, Gw& g) {
	  g.lk->waits.cancel(id);
	  g.lk->clients[ci].waiting.erase(id);
	  return std::nullopt;
	});
      }
    }
    if (c0.ops >= cfg.lock_ops || lk0.pred) {
      continue;
    }
    using rgw::fsio::lock_type;
    /* another gateway's client may yet lock:  the plan may be made again */
    const bool others_may_lock =
      std::any_of(w0.gws.begin(), w0.gws.end(), [&](const Gw& o) {
	return o.inc != g0.inc && o.alive &&
	  std::any_of(o.lk->clients.begin(), o.lk->clients.end(),
		      [](const auto& c) { return c.open != 2; });
      });
    static const std::vector<rgw::fsio::lock_range> ranges =
      cfg.lock_windows ?
      std::vector<rgw::fsio::lock_range>{{0, 2, false}, {1, 2, false}} :
      std::vector<rgw::fsio::lock_range>{{0, 2, false}, {1, 2, false},
					 {0, 0, true}};
    for (const auto& r : ranges) {
      const auto rs = r.to_eof ? fmt::format("[{},eof)", r.offset) :
	fmt::format("[{},{})", r.offset, r.offset + r.length);
      for (auto t : {lock_type::READ, lock_type::WRITE}) {
	for (int wait = 0; wait < 3; ++wait) {
	  if (wait == 1 && cfg.lock_mandatory) {
	    continue;			// WAIT needs NOTIFY
	  }
	  const auto what = fmt::format("lock {}{}{}",
					t == lock_type::WRITE ? "W" : "R", rs,
					wait == 2 ? " notify" : wait ? " wait" : "");
	  /* a wait with nothing in the way is the plain lock, unless the plan
	   * may be made again */
	  if (wait && !others_may_lock &&
	      rgw::fsio::plan_lock(
		w0.head.lockf ? w0.head.lockf->table : rgw::fsio::lock_table{},
		lk0.waits, {lk0.next_id, lk_owner(ci), t, r, {},
			    lk_client(g0, ci), wait == 2}).result != -EINPROGRESS) {
	    continue;
	  }
	  add(fmt::format("{} {}", who, what),
	      [ci, r, t, wait, what](World& w, Gw& g) {
		auto& lk = *g.lk;
		++lk.clients[ci].ops;
		LkWrite wr;
		wr.client = ci;
		wr.what = what;
		wr.type = static_cast<uint8_t>(t);
		wr.range = r;
		wr.nowait = !wait;
		rgw::fsio::lock_request q{wait ? lk.next_id : 0, lk_owner(ci), t, r,
					  {}, lk_client(g, ci), wait == 2};
		wr.req = q;
		wr.make = [q = std::move(q)](const auto& t, const auto& waits) {
		  return rgw::fsio::plan_lock(t, waits, q);
		};
		return lk_begin(w, g, std::move(wr));
	      });
	}
      }
      /* [MS-FSA]:  a lock it holds, exactly */
      if (cfg.lock_windows ?
	  std::any_of(c0.stack.begin(), c0.stack.end(),
		      [&r](const auto& l) { return l.second == r; }) :
	  std::any_of(c0.told.begin(), c0.told.end(),
		      [](auto b) { return b; })) {
	const auto what = "unlock " + rs;
	add(fmt::format("{} {}", who, what), [ci, r, what](World& w, Gw& g) {
	  auto& lk = *g.lk;
	  ++lk.clients[ci].ops;
	  LkWrite wr;
	  wr.client = ci;
	  wr.what = what;
	  wr.range = r;
	  wr.make = [c = lk_client(g, ci), ci, r](const auto& t,
						  const auto& waits) {
	    return rgw::fsio::plan_unlock(t, waits, c, lk_owner(ci), r);
	  };
	  return lk_begin(w, g, std::move(wr));
	});
      }
    }
  }
}

/* whether clients' locks conflict on a byte */
bool lk_conflict(uint8_t a, uint8_t b)
{
  constexpr auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
  return a && b && (a == W || b == W);
}

std::optional<std::string> lock_check_state(const World& w)
{
  /* FSIO_MODEL_R4:  a serving gateway has its key, naming the generation
   * it serves */
  if (cfg.r4) {
    for (const auto& g : w.gws) {
      if (!g.alive || g.zombie) {
	continue;
      }
      auto k = w.r4keys.find(g.inc);
      if (k == w.r4keys.end()) {
	return fmt::format("gw{} serves with no key in fsio.incarnations",
			   g.inc);
      }
      if (k->second.gen != g.lk->gen) {
	return fmt::format("gw{} serves generation {}, its key names {}",
			   g.inc, g.lk->gen, k->second.gen);
      }
      /* stage 2:  declared_by is written only on an unlisted incarnation,
       * conditional on the rearms read, and a rearm clears it or stops */
      if (k->second.eb_writer) {
	return fmt::format("gw{} serves with declared_by from gw{} in its key",
			   g.inc, k->second.eb_writer);
      }
    }
  }
  /* FSIO_MODEL_R6_REARM:  nor does one serve that a peer has declared dead */
  if (cfg.r6_rearm && ends_by_key()) {
    for (const auto& g : w.gws) {
      auto k = w.r4keys.find(g.inc);
      if (g.alive && !g.zombie &&
	  (k == w.r4keys.end() || k->second.eb_writer)) {
	return fmt::format("gw{} serves, its key {}", g.inc,
			   k == w.r4keys.end() ? "gone" : "with declared_by");
      }
    }
  }
  if (cfg.r4_late) {
    for (const auto& g : w.gws) {
      if (g.alive && !g.zombie && !g.lk->stale_handle && !g.lk->take_up &&
	  std::any_of(g.lk->clients.begin(), g.lk->clients.end(),
		      [](const auto& c) { return c.open == 1; }) &&
	  !lk_holds_opens(w.head, g.inc)) {
	return fmt::format("gw{} serves an open the head no longer has", g.inc);
      }
    }
  }
  /* I11:  a serving gateway's ended generations, their window gone, hold
   * no row:  nothing would find one (round 16, M2) */
  if (cfg.r4_late && w.head.lockf) {
    for (const auto& g : w.gws) {
      if (!g.alive || g.zombie || g.lk->revoked || w.rwins.contains(g.inc) ||
	  g.lk->nlm_locks_kept_at_revocation) {
	continue;
      }
      for (const auto& [row, c] : w.head.lockf->table.clients) {
	if (row.incarnation == g.inc && lk_gen_of(c) < g.lk->gen) {
	  return fmt::format("a row of gw{}'s ended generation {}, its window "
			     "gone", g.inc, lk_gen_of(c));
	}
      }
    }
  }
  /* round 15, M2:  what a serving gateway carried for a client gone to
   * another:  not a lock the client holds there too, under that gateway's
   * row, nor one it has given up */
  if (cfg.r4_nlm && cfg.lock_failover && w.head.lockf) {
    const auto& t = w.head.lockf->table;
    for (const auto& g : w.gws) {
      if (!g.alive || g.zombie) {
	continue;
      }
      for (size_t ci = 0; ci < g.lk->clients.size(); ++ci) {
	if (!g.lk->clients[ci].moved) {
	  continue;
	}
	const auto here = lk_held_gen(t, g.inc, ci, g.lk->gen);
	for (const auto& o : w.gws) {
	  for (size_t oi = 0; oi < o.lk->clients.size(); ++oi) {
	    const auto& d = o.lk->clients[oi];
	    if (d.home_inc != g.inc || d.home_ci != ci) {
	      continue;
	    }
	    const auto there = lk_held_gen(t, o.inc, oi, o.lk->gen);
	    for (size_t b = 0; b < LOCK_BYTES; ++b) {
	      if (here[b] && (there[b] || (!d.gone && !d.told[b] && !d.unknown[b]))) {
		return fmt::format("gw{} carried a lock its client {}:  {}, "
				   "byte {}", g.inc, there[b] ?
				   "holds at another gateway" : "gave up",
				   lk_name(o, oi), b);
	      }
	    }
	  }
	}
      }
    }
  }
  struct One { const Gw* g; size_t ci; lock_bytes held; bool waived; };
  std::vector<One> all;
  for (const auto& g : w.gws) {
    /* FSIO_MODEL_R4 stage 3, K2c's waiver:  a zombie's kept NLM locks once
     * a peer acted on its key (declared_by, or the key gone) are lost without
     * notice;  its rearm releases them */
    bool waived = false;
    if (cfg.r4 && g.lk->nlm_locks_kept_at_revocation && g.zombie) {
      auto k = w.r4keys.find(g.inc);
      waived = k == w.r4keys.end() || k->second.eb_writer;
    }
    for (size_t ci = 0; ci < g.lk->clients.size(); ++ci) {
      if (!g.lk->clients[ci].moved) {	// R6:  its state went with it
	all.push_back({&g, ci, lk_held(w, g, ci), waived});
      }
    }
  }
  for (const auto& o : all) {
    const auto& c = o.g->lk->clients[o.ci];
    if (const auto n = lk_deny(w, *o.g, o.ci); !c.deny_unknown && c.deny != n) {
      return fmt::format("told and recorded share denies differ:  {} was told "
			 "{}, the record has {}", lk_name(*o.g, o.ci), c.deny, n);
    }
    /* §7.5:  while it holds a deny read it was told of, no other live
     * incarnation's client has the file open (a dead one's, a zombie's,
     * or one's from before a rearm, reads fail:  a reopen) */
    if (!c.deny_unknown && (c.deny & rgw::fsio::lock_deny::READ)) {
      for (const auto& p : all) {
	const auto& d = p.g->lk->clients[p.ci];
	if (p.g != o.g && p.g->alive && !p.g->zombie && !p.g->lk->take_up &&
	    !p.g->lk->stale_handle && (d.open == 1 || d.open == 3)) {
	  return fmt::format("an open beside a deny read:  {} holds it, {} is "
			     "open", lk_name(*o.g, o.ci), lk_name(*p.g, p.ci));
	}
      }
    }
    /* §6, §9 (R6, DECISIONS 2026-12-12):  while it holds a write
     * delegation it was told of -- through a dead gateway too, until it
     * reclaims or its window ends -- no other live incarnation's client
     * has the file open;  a read one, open for writing */
    if (!c.deleg_unknown && c.deleg) {
      const bool reads = c.deleg == rgw::fsio::lock_deleg::READ;
      const auto& holder = c.from_inc ? c.from_inc : o.g->inc;
      for (const auto& p : all) {
	const auto& d = p.g->lk->clients[p.ci];
	if (p.g->inc != holder && p.g != o.g && p.g->alive && !p.g->zombie &&
	    !p.g->lk->take_up && !p.g->lk->stale_handle &&
	    (!reads || d.writes) &&
	    (d.open == 1 || d.open == 3)) {
	  return fmt::format("an open beside a {} delegation:  {} holds "
			     "it, {} is open{}", reads ? "read" : "write",
			     lk_name(*o.g, o.ci), lk_name(*p.g, p.ci),
			     reads ? " for writing" : "");
	}
      }
    }
    if (const auto d = lk_deleg(w, *o.g, o.ci);
	!c.deleg_unknown && c.deleg != d) {
      return fmt::format("told and recorded delegations differ:  {} was told {}, "
			 "the record has {}", lk_name(*o.g, o.ci), c.deleg, d);
    }
    if (cfg.lock_windows && c.unknown == lk_doubt_bytes(c)) {
      decltype(c.stack) held;
      if (w.head.lockf) {
	const auto& t = w.head.lockf->table;
	for (const auto [inc, ri, gn] : lk_ids(*o.g, o.ci)) {
	  if (auto row = lk_row_at(t, inc, ri, gn)) {
	    for (const auto& l : t.owners().at(*row).records) {
	      held.emplace(static_cast<uint8_t>(l.type), l.range);
	    }
	  }
	}
      }
      /* each it was told of and is certain of is there, and nothing there
       * but those and the ones in doubt */
      decltype(c.stack) sure, most = c.stack;
      for (const auto& l : c.stack) {
	if (lk_certain(c, l.second)) {
	  sure.insert(l);
	}
      }
      for (const auto& d : c.doubt) {
	if (d.type != LkDoubt::UNLOCK && d.type != LkDoubt::CLOSE) {
	  most.emplace(d.type, d.range);
	}
      }
      if (!std::includes(held.begin(), held.end(), sure.begin(), sure.end()) ||
	  !std::includes(most.begin(), most.end(), held.begin(), held.end())) {
	return fmt::format("told and recorded [MS-FSA] locks differ:  {} was told "
			   "of {}, the record has {}", lk_name(*o.g, o.ci),
			   c.stack.size(), held.size());
      }
    }
    for (size_t b = 0; b < LOCK_BYTES && !o.waived; ++b) {
      /* a call not answered takes nothing it was told it holds, but what
       * the call gives up */
      if (c.unknown[b] && o.held[b] < c.sure[b]) {
	return fmt::format("a lock lost under an unanswered call:  {} holds "
			   "{} at least, the record has {}",
			   lk_name(*o.g, o.ci), lk_show(c.sure),
			   lk_show(o.held));
      }
      /* a row it left under the gateway it came from, its release not
       * applied there before it moved:  its window's end drops it */
      if (c.home_inc && !c.unknown[b] && !c.told[b] && o.held[b] &&
	  !lk_held_gen(w.head.lockf->table, o.g->inc, o.ci, o.g->lk->gen)[b]) {
	continue;
      }
      /* I1:  what it was told it holds is in the record, and no more */
      if (!c.unknown[b] && c.told[b] != o.held[b]) {
	return fmt::format("told and recorded locks differ:  {} was told {}, the "
			   "record has {}",
			   lk_name(*o.g, o.ci), lk_show(c.told),
			   lk_show(o.held));
      }
      for (const auto& p : all) {
	if ((p.g == o.g && p.ci == o.ci) || p.waived) {
	  continue;
	}
	const auto& d = p.g->lk->clients[p.ci];
	if (!c.unknown[b] && !d.unknown[b] && lk_conflict(c.told[b], d.told[b])) {
	  return fmt::format("told conflicting locks:  {} and {}, byte {}:  {} "
			     "and {}", lk_name(*o.g, o.ci), lk_name(*p.g, p.ci),
			     b, lk_show(c.told), lk_show(d.told));
	}
      }
    }
  }
  /* a request stays queued only while another client's lock conflicts,
   * or a wake for it is owed:  a write applied whose gateway has not yet
   * heard so */
  if (std::any_of(w.gws.begin(), w.gws.end(), [](const Gw& g) {
	return g.lk->write && g.lk->write->applied;
      })) {
    return std::nullopt;
  }
  for (const auto& g : w.gws) {
    /* a stale handle's wakes are all the re-check's (FSIO_MODEL_R6_REARM) */
    if (!g.alive || g.zombie || g.lk->write || g.lk->confirm || g.lk->wake ||
	g.lk->wake_lost || g.lk->stale_handle) {
      continue;
    }
    for (const auto& q : g.lk->waits.requests()) {
      const size_t qi = q.client.client_id - 1;
      const auto& c = g.lk->clients[qi];
      if (auto i = c.waiting.find(q.id); i == c.waiting.end() || i->second) {
	continue;
      }
      /* every owner's locks in the record:  a dead incarnation's row
       * held for nobody (§9) blocks as any other */
      bool blocked = false;
      if (w.head.lockf) {
	const auto& t = w.head.lockf->table;
	const auto own = lk_row(t, g, qi);
	for (size_t b = 0; b < LOCK_BYTES; ++b) {
	  if (!lk_covers(q.range, b)) {
	    continue;
	  }
	  const auto [s, e] = t.coverage().get_containing_range(
	    rgw::fsio::lock_pos::byte(b), rgw::fsio::lock_pos::span(1));
	  for (auto j = s; j != e; ++j) {
	    for (const auto& [h, n] : j.get_val()) {
	      /* its own:  only an [MS-FSA] owner's, against an exclusive
	       * request */
	      if (own && h.owner == *own &&
		  !(cfg.lock_windows && q.type == rgw::fsio::lock_type::WRITE)) {
		continue;
	      }
	      blocked |= lk_conflict(static_cast<uint8_t>(h.type),
				     static_cast<uint8_t>(q.type));
	    }
	  }
	}
      }
      if (!blocked) {
	return fmt::format("a request is queued with no lock in its way:  {}'s",
			   lk_name(g, qi));
      }
    }
  }
  return std::nullopt;
}

/* §9 (R1, DECISIONS 2026-12-11):  termination:  lock state ends, whatever
 * became of clients and gateways:  every window has ended by the time
 * nothing is left to do, and every client has closed or lost its state */
std::optional<std::string> lock_check_end(const World& w)
{
  /* FSIO_MODEL_PASSES:  a dead incarnation's key retired at its window's
   * end (DECISIONS 2026-12-13) */
  for (const auto inc : w.incs) {
    if (!std::any_of(w.gws.begin(), w.gws.end(), [inc](const Gw& g) {
	  return g.inc == inc && g.alive;
	})) {
      return fmt::format("gw{}'s key of fsio.incarnations left at the end",
			 inc);
    }
  }
  if (!w.rwins.empty()) {
    const auto& [inc, r] = *w.rwins.begin();
    return fmt::format("a reclaim-window record left at the end:  gw{}'s, "
		       "state {}, runner {}", inc, static_cast<int>(r.state),
		       r.runner);
  }
  for (const auto& [inc, o] : w.head.opens) {
    if (o.holds_access()) {
      return fmt::format("open access held at the end:  gw{}'s, {} readers, "
			 "{} writers", inc, o.held_readers, o.held_writers);
    }
  }
  if (cfg.lock_writers && lk_in_session(w)) {
    return "a session left unpublished at the end";
  }
  if (!w.crecs.empty()) {
    const auto& [inc, ci] = *w.crecs.begin();
    return fmt::format("an open record left at the end:  gw{}'s client {}",
		       inc, ci);
  }
  /* a lost release's lock stays while its gateway has the file open:  here
   * for an NLM client gone elsewhere, the gateway never told */
  const bool open_for_gone = cfg.lock_lost && w.head.lockf &&
    std::all_of(w.head.lockf->table.clients.begin(),
		w.head.lockf->table.clients.end(), [&w](const auto& row) {
      return std::any_of(w.gws.begin(), w.gws.end(), [&row](const Gw& g) {
	return g.alive && g.inc == row.first.incarnation && g.lk->fails &&
	  std::any_of(g.lk->clients.begin(), g.lk->clients.end(),
		      [](const auto& c) {
	    return c.moved && std::any_of(c.kept.begin(), c.kept.end(),
					  [](auto b) { return b; });
	  });
      });
    });
  if (w.head.lockf && !open_for_gone) {
    const auto& t = w.head.lockf->table;
    return fmt::format("the lock record left at the end:  {} clients, {} "
		       "owners, {} delegations, waiting {}", t.clients.size(),
		       t.owners().size(), t.delegs.size(),
		       w.head.lockf->waiting.size());
  }
  return std::nullopt;
}

std::optional<std::string> check_state(const World& w)
{
  if (w.rec) {
    return std::nullopt;		// each step checks its own
  }
  if (w.multigw) {
    return multigw::check_state(*w.multigw);
  }
  if (cfg.locks) {
    return lock_check_state(w);
  }
  if (cfg.overwrite) {
    if (auto v = overwrite_check(w)) {
      return v;
    }
  }
  if (cfg.vattrs) {
    if (auto v = vattr_check(w)) {
      return v;
    }
  }
  /* D6 amended, rule 11:  after an NFS unlink no session is the name's
   * view until something makes the name again */
  if (w.unlinked && w.head.hdr && w.head.hdr->cur_shadow) {
    return fmt::format("{} is the name's view after an NFS unlink, nothing "
		       "having made the name again (D6 amended)",
		       sname(*w.head.hdr->cur_shadow));
  }
  for (const auto& g : w.gws) {
    if (!g.alive || g.zombie) continue;   // a zombie's read fails:  a reopen
    for (const auto& o : g.opens) {
      if (o.ended) {
	continue;			// not served until it is taken up
      }
      if (g.step == LOST_REBIND && !o.writer && o.cs == g.step_cs) {
	continue;                // its rebind in flight:  reads wait for it
      }
      if (!w.storage.count(o.storage)) {
	return fmt::format("gw{}'s open reads {}, collected", glabel(g),
			   o.storage);
      }
    }
  }
  /* FSIO_MODEL_REARM:  a writer taken up again stays on the head as a
   * writer:  nobody presumes its gateway dead */
  for (const auto& g : w.gws) {
    if (!g.rearmed_from || !g.alive || g.zombie || g.step != NONE) {
      continue;
    }
    for (const auto& o : g.opens) {
      if (o.ended || !o.writer || o.storage != sname(o.cs)) {
	continue;
      }
      const auto i = w.head.opens.find(g.inc);
      const auto ocs = i == w.head.opens.end() ?
	decltype(inc_chunk_sets(i->second)){} : inc_chunk_sets(i->second);
      if (std::none_of(ocs.begin(), ocs.end(),
		       [](const auto& c) { return c.second.writers; })) {
	return fmt::format("gw{} serves a write open of {} which the head no "
			   "longer counts", glabel(g), o.storage);
      }
    }
  }
  /* §4.1, C8 (b):  a kept reader count holds only an unpublished
   * shadow:  the publish or a discard removes it, so it never keeps
   * published or replaced content from collection */
  for (const auto& [inc, rec] : w.head.opens) {
    for (const auto& [hdl, ho] : rec.handles) {
      if (!ho.kept_reader) continue;
      const auto* e = w.head.hdr ? w.head.hdr->find(*ho.kept_reader) : nullptr;
      if (e && (!e->is_shadow() ||
		(e->state != state::READY && e->state != state::PUBLISHING))) {
	return fmt::format("{}.{}'s kept reader count holds {}, no longer an "
			   "unpublished shadow", inc, hdl,
			   sname(*ho.kept_reader));
      }
    }
  }
  /* §4.1, C8 (b):  a gateway that closed a write while its session
   * continued serves that shadow, and its own writes, until the publish;
   * its next use after the publish finds it published and drops it */
  for (const auto& g : w.gws) {
    if (!g.alive || g.zombie || !g.closed_on || g.take_up) continue;
    const auto* e = w.head.hdr ? w.head.hdr->find(*g.closed_on) : nullptr;
    if (!e || !e->is_shadow() ||
	(e->state != state::READY && e->state != state::PUBLISHING)) {
      continue;
    }
    if (g.kept != g.closed_on) {
      return fmt::format("gw{} closed its write to {} while the session "
			 "continued, and holds no binding there:  its own "
			 "writes unseen at its close", glabel(g),
			 sname(*g.closed_on));
    }
    /* publishing:  its use waits for the publish, then reads the head */
    if (e->state == state::READY && !w.storage.count(sname(*g.kept))) {
      return fmt::format("gw{}'s kept binding reads {}, collected",
			 glabel(g), sname(*g.kept));
    }
  }
  if (w.head_real() && !w.storage.count(w.head_tok())) {
    return fmt::format("published content {} collected", w.head_tok());
  }
  /* §4.3, the open hint over-approximates, on the head too:  every
   * handle with FSIO state there, an open counted or its last sequence
   * number kept, has its open hint on the head */
  for (const auto& [inc, rec] : w.head.opens) {
    if (w.windows_over.contains(inc)) {
      continue;		// its key gone:  a later join clears it (recovery core 1.2)
    }
    boost::container::flat_set<uint64_t> handles;
    for (const auto& [k, ho] : rec.handles) {
      handles.insert(k);
    }
    for (const auto& [k, seq] : rec.seqs) {
      handles.insert(k);
    }
    for (auto k : handles) {
      if (!w.hints.count(presence_head(cls_rgw_fsio_handle{inc, k}))) {
	return fmt::format("the head holds {}.{}'s state with no open "
			   "hint", inc, k);
      }
    }
  }
  /* §2.2:  no dangling binding:  every count a handle holds names a
   * chunk-set entry (an emptied record, its last sequence number alone,
   * names none) */
  for (const auto& [inc, rec] : w.head.opens) {
    for (const auto& [k, ho] : rec.handles) {
      for (const auto& [id, c] : ho.chunk_sets) {
	if ((c.readers || c.writers) &&
	    !(w.head.hdr && w.head.hdr->find(id))) {
	  return fmt::format("{}.{} is bound to {}, which has no entry", inc,
			     k, sname(id));
	}
      }
    }
  }
  if (w.head.hdr) {
    const auto& hdr = *w.head.hdr;
    const auto dead = w.dead();
    for (const auto& e : hdr.chunk_sets) {
      const auto b = w.head.bound(e.id);
      /* §3.4:  a drained entry has nothing bound */
      if (e.drained && (b.readers || b.writers)) {
	return fmt::format("{} is drained with {} readers and {} writers "
			   "bound", sname(e.id), b.readers, b.writers);
      }
      /* §3.6:  a shared tail's holder drains after its sharers are gone */
      if (e.drained) {
	for (const auto& a : e.after) {
	  if (hdr.find(a)) {
	    return fmt::format("{} drained while {}, which shares its tail, "
			       "stands", sname(e.id), sname(a));
	  }
	}
      }
      /* §3.6:  a chunk set a tail-keeping write retired:  retired at
       * CLONE, its record naming no manifest */
      if (e.shares_tail) {
	const bool clone = e.state == state::RETIRED &&
	  e.manifest_at == at::CLONE && e.clone;
	const auto r = clone ? w.records.find(rname(*e.clone))
			     : w.records.end();
	if (!clone || (r != w.records.end() && !r->second.empty())) {
	  return fmt::format("{} shares the tail but is not a retired clone "
			     "whose record names no manifest", sname(e.id));
	}
      }
      /* §3.4, W14:  a publishing entry has its publisher, and no writer
       * but the publisher, or a presumed-dead incarnation's, which only
       * a fenced finalize removes */
      if (e.state == state::PUBLISHING) {
	if (!e.publishing) {
	  return fmt::format("{} is publishing with no publishing record",
			     sname(e.id));
	}
	for (const auto& [inc, rec] : w.head.opens) {
	  for (const auto& [k, ho] : rec.handles) {
	    auto c = ho.chunk_sets.find(e.id);
	    if (c == ho.chunk_sets.end() || !c->second.writers) {
	      continue;
	    }
	    const cls_rgw_fsio_handle h{inc, k};
	    if (h != e.publishing->publisher && !dead.count(inc)) {
	      return fmt::format("{}.{} writes publishing {}, not its "
				 "publisher", inc, k, sname(e.id));
	    }
	  }
	}
      }
    }
  }
  /* §2.2, §3.4:  a chunk-set entry's storage stands until the entry is
   * drained, its GC entry sent;  a constructing shadow is collected
   * before it is cleared (§3.8), and a fenced finalize's to before its
   * reclone holds none yet */
  if (w.head.hdr) {
    const auto& hdr = *w.head.hdr;
    for (const auto& e : hdr.chunk_sets) {
      if (e.drained || e.state == state::CONSTRUCTING) {
	continue;
      }
      std::vector<std::string> need;
      if (e.manifest_at == at::SHADOW) {
	bool to = false;
	for (const auto& ff : hdr.fenced_finalizes) {
	  to |= ff.to == e.id;
	}
	/* a versioned publish past its instance write:  the chunks are the
	 * version's tail, the version's to keep or remove (§2.5, §4.2),
	 * whatever became of the version since */
	const auto pub = w.published.find(sname(e.id));
	const bool written = pub != w.published.end() && pub->second > 0;
	if (!to && !written) {
	  need.push_back(sname(e.id));
	}
      } else if (e.manifest_at == at::CLONE && e.clone) {
	const auto rn = rname(*e.clone);
	need.push_back(rn);
	if (auto r = w.records.find(rn); r != w.records.end() &&
	    !r->second.empty()) {
	  need.push_back(r->second);
	}
      }
      for (const auto& n : need) {
	if (!w.storage.count(n)) {
	  return fmt::format("{}'s storage {} collected while its entry "
			     "stands", sname(e.id), n);
	}
      }
    }
  }
  for (const auto& [i, v] : w.versions) {
    if (v.ih.exists && !v.ih.id_tag.empty() && !w.storage.count(v.tail)) {
      return fmt::format("live version {}'s tail {} collected", i, v.tail);
    }
    /* §4.3, the open hint over-approximates:  every handle in a
     * version's open count has its open hint on that instance head,
     * in every state, since the hint is added before the count (the
     * handle's own ocnt_add, or a publisher's instance write) and removed
     * only after the handle leaves it */
    if (v.ih.ocnt) {
      for (const auto& c : v.ih.ocnt->holders) {
	if (!w.hints.count(presence_ih(i, c))) {
	  return fmt::format("{}'s open count holds {}.{} with no open "
			     "hint", i, c.incarnation, c.handle);
	}
      }
    }
    /* a removed version takes no new holders, so its holders may read
     * what was deferred;  a version rewritten in place takes new opens,
     * which read its new content (readers of the old are the open
     * check's, above) */
    if (v.ih.ocnt && v.ih.ocnt->removed && !v.ih.ocnt->holders.empty()) {
      for (const auto& d : v.ih.ocnt->deferred) {
	if (!w.storage.count(tok(d.manifest))) {
	  return fmt::format("{}'s deferred tail {} collected while its open "
			     "count holds {}", i, tok(d.manifest),
			     fmt::join(ocnt_incs(*v.ih.ocnt), ","));
	}
      }
    }
  }
  if (w.head.hdr) {
    std::set<fid_t> ids;
    int at_head = 0;
    for (const auto& e : w.head.hdr->chunk_sets) {
      if (!ids.insert(e.id).second) {
	return fmt::format("two entries for {}", sname(e.id));
      }
      if (e.state == state::PUBLISHED && e.manifest_at == at::HEAD) {
	++at_head;
      }
      if (cfg.versioned && e.state == state::PUBLISHED) {
	for (const auto& f : w.head.hdr->chunk_sets) {
	  if (f.id != e.id && f.state == state::PUBLISHED &&
	      entry_tail(w, f) == entry_tail(w, e) &&
	      !entry_tail(w, e).empty()) {
	    return fmt::format("two chunk-set entries publish {}",
			       entry_tail(w, e));
	  }
	}
      }
      if (e.state == state::PUBLISHED && e.manifest_at == at::INSTANCE) {
	for (const auto& f : w.head.hdr->chunk_sets) {
	  if (f.id != e.id && f.state == state::PUBLISHED &&
	      f.manifest_at == at::INSTANCE && f.instance == e.instance) {
	    return fmt::format("two entries PUBLISHED at {}", *e.instance);
	  }
	}
      }
    }
    if (at_head > 1) {
      return "two entries PUBLISHED at HEAD";
    }
    if (const auto& c = w.head.hdr->cur_shadow) {
      const auto* e = w.head.hdr->find(*c);
      if (!e || !e->is_shadow()) {
	return fmt::format("cur_shadow {} names no shadow", sname(*c));
      }
    }
  }
  return std::nullopt;
}

std::optional<std::string> check_end(const World& w)
{
  if (w.rec) {
    return rec::check_end(*w.rec);
  }
  if (w.multigw) {
    return multigw::check_end(*w.multigw);
  }
  if (cfg.locks) {
    return lock_check_end(w);
  }
  /* stage 3:  a tag a publish left (a zombie's, placed after its
   * finalize) is harmless:  a change finding it dead removes it (DECISIONS
   * 2026-12-06), so no end check holds them to their publish */
  for (const auto& h : w.hints) {
    return fmt::format("hint left at the end:  {} on {} of {}",
		       h.kind == HintKind::OPEN ? "open" : "publish",
		       h.target == HintTarget::HEAD ? "the head" : h.instance,
		       h.incarnation);
  }
  if (w.head.hdr || !w.head.opens.empty()) {
    /* which entries, and in what state:  enough to tell a drain never
     * sent from an entry nothing settles */
    std::string what;
    if (w.head.hdr) {
      for (const auto& e : w.head.hdr->chunk_sets) {
	what += fmt::format(" {}:{}{}{}", sname(e.id), static_cast<int>(e.state),
			    e.drained ? " drained" : "",
			    e.is_shadow() ? " shadow" : "");
	if (auto o = w.drain_origin.find(e.id); o != w.drain_origin.end()) {
	  what += fmt::format(" (by {})", o->second);
	}
      }
      if (w.head.hdr->cur_shadow) {
	what += fmt::format(" cur {}", sname(*w.head.hdr->cur_shadow));
      }
    }
    return fmt::format("FSIO state left at the end ({} entries, {} "
		       "incarnation records:{})",
		       w.head.hdr ? w.head.hdr->chunk_sets.size() : 0,
		       w.head.opens.size(), what);
  }
  std::set<std::string> left = w.storage;
  left.erase(w.head_tok());
  for (const auto& [i, v] : w.versions) {
    if (v.claim) {
      return fmt::format("placeholder {} left at the end (claim {})", i,
			 *v.claim);
    }
    if (v.ih.ocnt) {
      return fmt::format("{}'s open count left at the end:  incarnations "
			 "{{{}}}, {} deferred", i,
			 fmt::join(ocnt_incs(*v.ih.ocnt), ","),
			 v.ih.ocnt->deferred.size());
    }
    if (v.ih.exists && !v.ih.id_tag.empty()) {
      left.erase(v.tail);
    }
  }
  if (!left.empty()) {
    return fmt::format("leaked:  {}", fmt::join(left, ","));
  }
  for (const auto& [s, n] : w.acked) {
    if (!n) continue;
    bool done = w.published.count(s);
    for (const auto& [to, from] : w.recloned) {
      if (from == s && w.published.count(to)) done = true;
    }
    if (!done) {
      return fmt::format("{} acknowledged writes to {} never published", n,
			 s);
    }
  }
  return std::nullopt;
}

/* hash compaction:  a visited state is kept as the 128-bit hash of its
 * encoding, as Spin and TLC can;  two states colliding would merge, which
 * at these sizes (well under 2^40 states) has negligible probability */
struct StateHash {
  size_t operator()(const XXH128_hash_t& h) const { return h.low64; }
};
struct StateEq {
  bool operator()(const XXH128_hash_t& a, const XXH128_hash_t& b) const {
    return XXH128_isEqual(a, b);
  }
};

struct Explorer {
  std::unordered_set<XXH128_hash_t, StateHash, StateEq> seen;
  /* iterative deepening:  each visited state's hash, with the shallowest
   * depth it was reached at, so a state first reached deep is explored
   * again when reached shallower */
  std::unordered_map<XXH128_hash_t, uint16_t, StateHash, StateEq> seen_at;
  bool shortest = false;
  size_t bound = SIZE_MAX;       // the current pass's depth bound
  bool cut = false;              // a path stopped at the bound this pass
  unsigned passes = 0;
  std::map<std::string, std::vector<std::string>> found;   // first trace
  std::vector<std::string> path;
  uint64_t states = 0, ends = 0;
  uint64_t limit = 50'000'000;
  uint64_t progress = 100'000;
  size_t max_depth = 200;
  bool stop_at_first = false;
  /* FSIO_MODEL_PREFIX:  a vector, one action name per line as traces
   * print them;  step i takes only the action named on line i, then the
   * search goes on from where it leads (or stops, FSIO_MODEL_PREFIX_ONLY) */
  std::vector<std::string> prefix;
  bool prefix_only = false;
  bool prefix_missed = false;
  std::chrono::steady_clock::time_point start =
    std::chrono::steady_clock::now();
  /* FSIO_MODEL_SECONDS:  past it, a run stops as at the state limit */
  std::optional<std::chrono::steady_clock::time_point> deadline;
  bool timed_out = false;
  bool out_of_time() {
    if (deadline && std::chrono::steady_clock::now() >= *deadline) {
      timed_out = true;
    }
    return timed_out;
  }

  void status(const std::string& lead = {}) const {
    using namespace std::chrono;
    double secs = duration<double>(steady_clock::now() - start).count();
    std::cerr << fmt::format("[fsio-model] {}{:.0f}s  {} states ({:.0f}/s)  "
			     "{} ends  depth {}  {} violation kinds\n", lead,
			     secs, states, secs > 0 ? states / secs : 0.0,
			     ends, path.size(), found.size())
	      << std::flush;
  }

  static std::string kind(const std::string& v) {
    auto p = v.find_first_of("0123456789");
    return p == std::string::npos ? v : v.substr(0, p);
  }
  void report(const std::string& v) {
    auto k = kind(v);
    if (!found.count(k)) {
      auto t = path;
      t.push_back("=> " + v);
      std::cerr << fmt::format("[fsio-model] new violation, after {} "
			       "states:  {}\n", states, v);
      for (const auto& step : t) {
	std::cerr << "    " << step << "\n";
      }
      std::cerr << std::flush;
      found[k] = t;
    }
  }

  static std::vector<Action> actions_of(const World& w) {
    std::vector<Action> acts;
    if (w.rec) {
      rec::actions(*w.rec, [&acts](std::string name, rec::Run run,
				   bool failure) {
	acts.push_back(Action{std::move(name), [run = std::move(run)](World& n) {
	  return run(*n.rec);
	}, failure});
      });
      return acts;
    }
    if (w.multigw) {
      multigw::actions(*w.multigw, [&acts](std::string name, multigw::Run run,
				     bool failure) {
	acts.push_back(Action{std::move(name), [run = std::move(run)](World& n) {
	  return run(*n.multigw);
	}, failure});
      });
      return acts;
    }
    if (cfg.locks) {
      for (size_t gi = 0; gi < w.gws.size(); ++gi) {
	lock_actions(w, gi, acts);
      }
      return acts;
    }
    for (size_t gi = 0; gi < w.gws.size(); ++gi) {
      auto first = acts.size();
      if (cfg.versioned) {
	gw_actions_v(w, gi, acts);
      } else {
	gw_actions(w, gi, acts);
      }
      kept_actions(w, gi, acts);
      open_hints(w, gi, acts, first);
      rearm_actions(w, gi, acts);
      resend_actions(w, gi, acts);
    }
    if (cfg.versioned) {
      s3_actions_v(w, acts);
    } else {
      s3_actions(w, acts);
    }
    /* each expirer's, the second's named "expirer2", so a vector's
     * "expirer" stays the first's */
    for (size_t e = 0; e < w.xs.size(); ++e) {
      const auto first = acts.size();
      if (cfg.versioned) {
	expirer_actions_v(w, acts, e);
      } else {
	expirer_actions(w, acts, e);
      }
      for (auto i = first; e > 0 && i < acts.size(); ++i) {
	if (acts[i].name.starts_with("expirer ")) {
	  acts[i].name = fmt::format("expirer{} {}", e + 1,
				     acts[i].name.substr(8));
	}
      }
    }
    drop_open_hints(w, acts);
    gc_actions(w, acts);
    return acts;
  }

  /* FSIO_MODEL_COMMUTE_SAMPLE=N:  at every Nth state, apply each pair of
   * available actions in both orders, and count the pairs that commute:
   * each still available after the other, no violation, the same state.
   * What sleep sets could save */
  uint64_t commute_sample = 0, pairs = 0, commuting = 0;
  std::map<std::string, std::pair<uint64_t, uint64_t>> by_kind;  // pairs, commuting
  static std::string act_kind(const std::string& name) {
    auto sp = name.find(' ');
    auto head = name.substr(0, sp);
    if (head.starts_with("gw")) {
      head = "gw";
    }
    auto rest = sp == std::string::npos ? std::string{} : name.substr(sp + 1);
    return head + " " + rest.substr(0, rest.find(' '));
  }
  static std::optional<World> after(const World& w, const std::string& a,
				    const std::string& b) {
    World n = w;
    for (const auto& name : {a, b}) {
      auto acts = actions_of(n);
      auto i = std::find_if(acts.begin(), acts.end(),
			    [&](const Action& x) { return x.name == name; });
      if (i == acts.end()) return std::nullopt;
      if (i->run(n) || check_state(n)) return std::nullopt;
    }
    return n;
  }
  void measure_commute(const World& w, const std::vector<Action>& acts) {
    for (size_t i = 0; i < acts.size(); ++i) {
      for (size_t j = i + 1; j < acts.size(); ++j) {
	if (acts[i].failure || acts[j].failure) continue;
	auto ab = after(w, acts[i].name, acts[j].name);
	auto ba = after(w, acts[j].name, acts[i].name);
	bool c = ab && ba && ab->key() == ba->key();
	++pairs;
	commuting += c;
	auto k = act_kind(acts[i].name) + " | " + act_kind(acts[j].name);
	auto& [p, q] = by_kind[k];
	++p;
	q += c;
      }
    }
  }

  /* FSIO_MODEL_WALKS:  random walks instead of the search.  A walk takes
   * one available action at a time, a failure with probability fail_p
   * when one is available, else a work action uniformly;  at an end it
   * applies the end checks, then stops or, as often, takes a failure and
   * goes on (recovery after a completed run).  Walk i of seed s draws
   * from its own generator, so FSIO_MODEL_SEED=s FSIO_MODEL_WALK=i
   * replays it alone */
  double fail_p = 0.05;
  uint64_t walks = 0;
  void walk(const World& w0, uint64_t seed, uint64_t i) {
    std::seed_seq ss{seed, i};
    std::mt19937_64 rng(ss);
    auto pick = [&](const std::vector<size_t>& v) {
      return v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng)];
    };
    auto coin = [&](double p) {
      return std::bernoulli_distribution(p)(rng);
    };
    auto found_one = [&](const std::string& v) {
      if (!found.count(kind(v))) {
	std::cerr << fmt::format("[fsio-model] walk {} of seed {}:\n", i, seed);
      }
      report(v);
    };
    World w = w0;
    path.clear();
    ++walks;
    if (cl.on) {
      cl.begin_walk(seed, i);
    }
    for (;;) {
      auto k = w.key();
      if (seen.insert(XXH3_128bits(k.data(), k.size())).second) {
	++states;
      }
      if (path.size() >= max_depth) {
	found_one(fmt::format("walk exceeds {} steps without an end", max_depth));
	return;
      }
      auto acts = actions_of(w);
      std::vector<size_t> work, fail;
      for (size_t j = 0; j < acts.size(); ++j) {
	(acts[j].failure ? fail : work).push_back(j);
      }
      size_t a;
      if (path.size() < prefix.size()) {
	auto j = std::find_if(acts.begin(), acts.end(), [&](const Action& x) {
	  return x.name == prefix[path.size()];
	});
	if (j == acts.end()) {
	  std::cerr << fmt::format("[fsio-model] prefix step {} \"{}\" is not "
				   "available;  the actions are:\n",
				   path.size() + 1, prefix[path.size()]);
	  for (const auto& x : acts) {
	    std::cerr << "    " << x.name << "\n";
	  }
	  std::cerr << std::flush;
	  prefix_missed = true;
	  return;
	}
	a = j - acts.begin();
      } else if (work.empty()) {
	++ends;
	if (auto v = check_end(w)) {
	  found_one(*v);
	  return;
	}
	if (fail.empty() || !coin(0.5)) {
	  return;
	}
	a = pick(fail);
      } else if (!fail.empty() && coin(fail_p)) {
	a = pick(fail);
      } else {
	a = pick(work);
      }
      path.push_back(acts[a].name);
      const auto drained_before = drained_ids(w.head);
      auto v = acts[a].run(w);
      note_tags(w);
      note_unlinked(w);
      note_drains(w, drained_before, acts[a].name);
      if (dump) {
	dump_state(w, acts[a].name);	// FSIO_MODEL_DUMP in a walk too
      }
      if (!v && cl.on) v = cl.take();
      if (!v) v = check_state(w);
      if (v) {
	found_one(*v);
	return;
      }
    }
  }

  /* the livelock check (FSIO_MODEL_LIVELOCK, on by default;  off with
   * SHORTEST):  every explored state must still reach an end state.
   * Tarjan's strongly connected components, run in the search:  per
   * state its DFS index, lowlink, whether it is on the component stack,
   * and whether an end state is reachable from it.  A component that
   * finishes with no end state reachable is a livelock.  States whose
   * successors were not all explored (the state limit, the depth limit,
   * a violation, a prefix step) count as reaching an end:  never
   * reported, never trusted */
  struct Node {
    uint32_t index = 0, low = 0;
    bool on_stack = false, reach = false;
  };
  bool livelock = true;
  std::unordered_map<XXH128_hash_t, Node, StateHash, StateEq> nodes;
  std::vector<XXH128_hash_t> component;
  uint32_t next_index = 0;
  static constexpr uint32_t NO_LOW = UINT32_MAX;
  struct Visit {
    uint32_t low = NO_LOW;       // a lowlink for the caller, if on the stack
    bool reach = true;
  };

  /* a state's successors are done:  if it is its component's root, the
   * component is complete, and stuck if no member reaches an end */
  Visit finish(const XXH128_hash_t& hash, bool lv, uint32_t low, bool reach) {
    if (!lv) {
      return {};
    }
    auto& me = nodes[hash];
    me.low = low;
    me.reach = me.reach || reach;
    if (me.low != me.index) {
      return {me.low, me.reach};       // the component goes on above
    }
    const bool r = me.reach;
    size_t n = 0;
    for (;;) {
      auto h = component.back();
      component.pop_back();
      auto& m = nodes[h];
      m.on_stack = false;
      m.reach = r;
      ++n;
      if (XXH128_isEqual(h, hash)) {
	break;
      }
    }
    if (!r) {
      report(fmt::format("livelock:  {} states from which no end state is "
			 "reachable", n));
    }
    return {NO_LOW, r};
  }

  /* FSIO_MODEL_DUMP=1:  during a prefix, what each step left */
  bool dump = false;
  static void dump_state(const World& w, const std::string& step) {
    if (w.rec) {
      std::cerr << fmt::format("[fsio-model] after {}:\n  {}\n", step,
			       w.rec->show());
      return;
    }
    if (w.multigw) {
      std::cerr << fmt::format("[fsio-model] after {}:\n  {}\n", step,
			       w.multigw->show());
      return;
    }
    std::string s = fmt::format("[fsio-model] after {}:\n  chunk sets:", step);
    if (w.head.hdr) {
      for (const auto& e : w.head.hdr->chunk_sets) {
	s += fmt::format(" {}={}", sname(e.id), static_cast<int>(e.state));
	if (cfg.attrs && e.shadow) {
	  s += fmt::format("[p {} d{:d} u{:d}]",
			   e.shadow->parent_lineage_tag.value_or("-"),
			   e.shadow->data_written, e.shadow->unpriv_written);
	}
	if (e.drained) {
	  s += "d";
	}
	for (const auto& a : e.after) {
	  s += fmt::format("<{}", sname(a));
	}
      }
      if (w.head.hdr->cur_shadow) {
	s += fmt::format("  cur_shadow {}", sname(*w.head.hdr->cur_shadow));
      }
    } else {
      s += " (no header)";
    }
    /* the lock record by byte, and each gateway's queue and clients */
    if (cfg.locks && w.head.lockf) {
      const auto& t = w.head.lockf->table;
      s += fmt::format("\n  waiting:{}  locks:", w.head.lockf->waiting.size());
      for (auto i : w.head.lockf->waiting) {
	s += fmt::format(" gw{}", i);
      }
      for (size_t b = 0; b < LOCK_BYTES; ++b) {
	const auto [cs, ce] = t.coverage().get_containing_range(
	  rgw::fsio::lock_pos::byte(b), rgw::fsio::lock_pos::span(1));
	s += fmt::format(" [{}]", b);
	for (auto j = cs; j != ce; ++j) {
	  for (const auto& [h, n] : j.get_val()) {
	    s += fmt::format("{}.{}{}", h.owner.incarnation, h.owner.n,
			     h.type == rgw::fsio::lock_type::WRITE ? "W" : "R");
	  }
	}
      }
    }
    for (const auto& g : w.gws) {
      if (!cfg.locks || !g.lk) {
	continue;
      }
      s += fmt::format("\n  gw{} queue:", g.inc);
      for (const auto& q : g.lk->waits.requests()) {
	s += fmt::format(" #{} c{} {}[{},{}{}){}", q.id, q.client.client_id,
			 q.type == rgw::fsio::lock_type::WRITE ? "W" : "R",
			 q.range.offset, q.range.length,
			 q.range.to_eof ? " eof" : "", q.notify ? " notify" : "");
      }
      for (size_t ci = 0; ci < g.lk->clients.size(); ++ci) {
	const auto& c = g.lk->clients[ci];
	s += fmt::format("  c{} open {} told", ci + 1, c.open);
	for (size_t b = 0; b < LOCK_BYTES; ++b) {
	  s += fmt::format("{}{}", c.told[b], c.unknown[b] ? "?" : "");
	}
	for (const auto& [id, blk] : c.waiting) {
	  s += fmt::format(" wait#{}{}", id, blk ? "b" : "");
	}
      }
    }
    s += "\n  opens:";
    for (const auto& [i, o] : w.head.opens) {
      for (const auto& [k, ho] : o.handles) {
	for (const auto& [cs, c] : ho.chunk_sets) {
	  s += fmt::format(" {}.{}:{} r{} w{}", i, k, sname(cs), c.readers,
			   c.writers);
	}
      }
    }
    s += fmt::format("\n  storage: {}\n  gc queue:", fmt::join(w.storage, " "));
    for (const auto& q : w.gcq) {
      s += fmt::format(" [{}]", fmt::join(q, ","));
    }
    /* stage 3:  the displacement tags, and the head's publishing claims */
    if (cfg.versioned) {
      s += "\n  tags:";
      for (const auto& [i, v] : w.versions) {
	if (v.ih.displaced_by) {
	  s += fmt::format(" {}<{}", i, *v.ih.displaced_by);
	}
      }
      if (w.head.hdr) {
	for (const auto& e : w.head.hdr->chunk_sets) {
	  if (e.publishing) {
	    s += fmt::format("  {}:{}/{}", sname(e.id), e.publishing->instance,
			     e.publishing->token);
	  }
	}
      }
    }
    /* the versions' open counts, the hints, each gateway's counted set */
    s += "\n  open counts:";
    for (const auto& [i, v] : w.versions) {
      if (v.ih.ocnt) {
	std::vector<std::string> hs;
	for (const auto& h : v.ih.ocnt->holders) {
	  hs.push_back(fmt::format("{}.{}", h.incarnation, h.handle));
	}
	s += fmt::format(" {}{{{}}}{}", i, fmt::join(hs, ","),
			 v.ih.ocnt->removed ? " removed" : "");
      }
    }
    s += "\n  hints:";
    for (const auto& h : w.hints) {
      s += fmt::format(" {}{}{}/{}.{}", h.kind == HintKind::OPEN ? "O" : "U",
		       h.target == HintTarget::HEAD ? "H" : "I", h.instance,
		       h.incarnation, h.handle);
    }
    s += "\n  counted:";
    for (const auto& g : w.gws) {
      s += fmt::format(" gw{}{{{}}}", g.inc, fmt::join(g.counted, ","));
    }
    if (cfg.attrs) {
      auto a = w.head.attrs;
      a.tags.clear();
      a.tags.append(tok(w.head.tags));
      s += fmt::format("\n  attrs:  core {}  lineage {}  oracle {}",
		       fsio_attr::show(fsio_attr::to_oracle(a)),
		       w.head.lineage_tag.value_or("-"),
		       fsio_attr::show(w.oattrs.head));
    }
    std::cerr << s << "\n";
  }

  uint64_t transitions = 0, revisits = 0, background_only = 0;
  Visit dfs(const World& w) {
    if (states >= limit) return {};
    if (out_of_time()) return {};
    if (stop_at_first && !found.empty()) return {};
    if (path.size() >= max_depth) {
      report(fmt::format("path exceeds {} steps:  a cycle drawing new ids",
			 max_depth));
      return {};
    }
    if (path.size() > bound) {
      cut = true;
      return {};
    }
    const bool lv = livelock && !shortest;
    auto k = w.key();
    auto hash = XXH3_128bits(k.data(), k.size());
    if (shortest) {
      auto [i, fresh] = seen_at.try_emplace(hash, path.size());
      if (!fresh) {
	if (i->second <= path.size()) return {};
	i->second = path.size();         // reached shallower:  explore again
      }
    } else if (lv) {
      auto [i, fresh] = nodes.try_emplace(hash);
      if (!fresh) {
	++revisits;
	/* on the stack:  the same component, its reach not yet known;
	 * finished:  its reach is */
	return i->second.on_stack ? Visit{i->second.index, false} :
	  Visit{NO_LOW, i->second.reach};
      }
      i->second.index = i->second.low = next_index++;
      i->second.on_stack = true;
      component.push_back(hash);
    } else if (!seen.insert(hash).second) {
      ++revisits;
      return {};
    }
    uint32_t low = lv ? nodes[hash].index : NO_LOW;
    bool reach = false;
    ++states;
    if (progress && states % progress == 0) {
      status();
    }
    std::vector<Action> acts = actions_of(w);
    /* only the expirer and GC can act:  no gateway or S3 action available */
    if (std::all_of(acts.begin(), acts.end(), [](const Action& a) {
	  return a.failure || a.name.starts_with("expirer") ||
	    a.name.starts_with("gc ");
	}) &&
	std::any_of(acts.begin(), acts.end(),
		    [](const Action& a) { return !a.failure; })) {
      ++background_only;
    }
    if (commute_sample && states % commute_sample == 0) {
      measure_commute(w, acts);
    }
    /* terminal:  nothing left to do but fail.  With no action at all,
     * everyone failed and recovery ran;  with only failures left, the
     * run completed normally, its gateways alive, and the end checks
     * apply to that world too (failures are still explored from it) */
    if (std::all_of(acts.begin(), acts.end(),
		    [](const Action& a) { return a.failure; })) {
      ++ends;
      reach = true;
      if (auto v = check_end(w)) report(*v);
      if (acts.empty()) {
	return finish(hash, lv, low, reach);
      }
    }
    if (path.size() < prefix.size()) {
      const auto& want = prefix[path.size()];
      auto i = std::find_if(acts.begin(), acts.end(),
			    [&](const Action& a) { return a.name == want; });
      if (i == acts.end()) {
	if (!prefix_missed) {
	  std::cerr << fmt::format("[fsio-model] prefix step {} \"{}\" is not "
				   "available;  the actions are:\n",
				   path.size() + 1, want);
	  for (const auto& a : acts) {
	    std::cerr << "    " << a.name << "\n";
	  }
	  std::cerr << std::flush;
	}
	prefix_missed = true;
	return finish(hash, lv, low, true);
      }
      auto a = std::move(*i);
      acts.clear();
      acts.push_back(std::move(a));
      reach = true;                      // its other successors unexplored
    } else if (prefix_only && !prefix.empty()) {
      return finish(hash, lv, low, true);
    }
    for (auto& a : acts) {
      ++transitions;
      World n = w;
      path.push_back(a.name);
      auto v = a.run(n);
      note_tags(n);
      note_unlinked(n);
      note_drains(n, drained_ids(w.head), a.name);
      if (dump && path.size() <= prefix.size()) {
	dump_state(n, a.name);
      }
      if (!v) v = check_state(n);
      if (v) {
	report(*v);
	reach = true;
      } else {
	auto r = dfs(n);
	low = std::min(low, r.low);
	reach = reach || r.reach;
      }
      path.pop_back();
    }
    return finish(hash, lv, low, reach);
  }
};

/* raise the bound until a violation is found, or a pass cuts no path */
void deepen(Explorer& x, const World& w0)
{
  for (x.bound = 0; x.bound < x.max_depth; ++x.bound) {
    ++x.passes;
    x.seen_at.clear();
    x.cut = false;
    x.dfs(w0);
    if (!x.found.empty() || !x.cut || x.states >= x.limit) {
      return;
    }
  }
}

World initial(const std::string& roles, int s3_ops)
{
  World w;
  if (rec::conf.on) {
    w.rec = rec::initial(roles);
    return w;
  }
  if (multigw::conf.on) {
    w.multigw = multigw::initial(roles);
    return w;
  }
  w.storage.insert("C0");
  if (cfg.versioned && cfg.vstart_null) {
    /* versioning just enabled over the head's content:  the null version,
     * on the head itself (§2.5a) */
    w.head.exists = true;
    w.head.olh = true;
    w.head.id_tag = "t0";
    w.head.manifest = tok_bl("C0");
    if (cfg.vattrs) {
      w.head.lineage_tag = "l0";	// an S3 object's:  its tail tag
    }
    Version v;
    v.ih.exists = true;
    v.ih.id_tag = "t0";
    v.ih.manifest = tok_bl("C0");
    v.tail = "C0";
    v.lineage = w.head.lineage_tag.value_or("");
    if (cfg.vattrs) {
      /* the oracle:  C0 an S3 PUT's, then versioning enabled over it */
      oa::apply(w.oattrs, oa::S3Put{"s3", s3_request_v(w), 0});
      oa::apply(w.oattrs, oa::Versioning{});
      v.ih.attrs = fsio_attr::to_core(w.oattrs.head);
      w.head.attrs = v.ih.attrs;
      w.oversion["null"] = "null";
    }
    w.versions["null"] = v;
    w.olh_cur = "null";
  } else if (cfg.versioned && cfg.vstart_none) {
    w.storage.erase("C0");                 // no name yet:  no head, no OLH
    if (cfg.vattrs) {
      oa::apply(w.oattrs, oa::Versioning{});
    }
  } else if (cfg.versioned) {
    w.head.exists = true;                  // the OLH:  no content of its own
    w.head.olh = true;
    if (cfg.create) {
      w.head.id_tag = "o0";                // RGW's OLH carries an ID tag
    }
    Version v;
    v.ih.exists = true;
    v.ih.id_tag = "i0";
    v.ih.manifest = tok_bl("C0");
    v.tail = "C0";
    v.lineage = "l0";
    if (cfg.vattrs) {
      v.ih.attrs.identity = cls_rgw_fsio_identity{0, 0, 0100644};
      /* the oracle:  versioning enabled, C0 an S3 PUT's at epoch 0 */
      oa::apply(w.oattrs, oa::Versioning{});
      oa::apply(w.oattrs, oa::S3Put{"s3", s3_request_v(w), 0, 0});
      v.ih.attrs = fsio_attr::to_core(w.oattrs.head);
      w.oversion["I1"] = w.oattrs.versions.back().id;
      if (cfg.vstart_marker) {
	oa::apply(w.oattrs, oa::S3Delete{0, 1});
	w.marker_epoch = 1;
	w.olh_epoch = 1;
	w.next_epoch = 2;
      }
    }
    w.versions["I1"] = v;
    w.olh_cur = cfg.vstart_marker ? "" : "I1";   // "":  a delete marker
  } else if (cfg.create) {
    w.storage.erase("C0");                 // no name yet:  no head (Z24)
  } else {
    w.head.exists = true;
    w.head.id_tag = "t0";
    w.head.lineage_tag = "l0";
    w.head.manifest = tok_bl("C0");
    if (cfg.attrs) {
      /* C0 an S3 PUT's, setuid, so an unprivileged write has a bit to
       * clear */
      oa::apply(w.oattrs, oa::S3Put{"s3", s3_request(w, 1000, 04755), 0});
      w.head.attrs = fsio_attr::to_core(w.oattrs.head);
    }
  }
  /* a role letter per handle;  "+" joins the next one to the previous
   * gateway, as its second FSIOObject on the head (Z4):  "w+r" is one
   * gateway with a writer handle and a reader handle */
  uint64_t inc = 0, handle = 0;
  for (size_t i = 0; i < roles.size(); ++i) {
    if (roles[i] == '+') {
      continue;
    }
    if (i > 0 && roles[i - 1] == '+') {
      ++handle;
    } else {
      ++inc;
      handle = 1;
    }
    Gw g;
    g.inc = inc;
    g.handle = handle;
    g.role = roles[i];
    if (cfg.locks) {
      g.lk.emplace();
      g.lk->clients.resize(roles[i] - '0');
      g.lk->node = inc;
    }
    w.gws.push_back(g);
  }
  w.s3_budget = s3_ops;
  w.xs.resize(cfg.expirers);
  for (size_t e = 0; e < w.xs.size(); ++e) {
    w.xs[e].inc = Expirer::base(e);
    w.xs[e].crashes = cfg.expirer_crashes;
  }
  if (cfg.expirers > 1 || cfg.reclaim_windows) {
    w.recovs.resize(cfg.expirers);
    for (size_t r = 0; r < w.recovs.size(); ++r) {
      w.recovs[r].inc = Recov::base(r);
    }
  }
  if (cfg.passes) {
    for (const auto& g : w.gws) {
      w.watches.insert(g.inc);
      if (!FSIO_SKIP_CHECK(INCARNATIONS_LISTED)) {
	w.incs.insert(g.inc);
	if (cfg.r4 || cfg.r6_rearm) {
	  w.r4keys[g.inc] = R4Key{};
	}
      }
    }
  }
  return w;
}

int env_int(const char* name, int dflt)
{
  auto v = std::getenv(name);
  return v ? std::atoi(v) : dflt;
}

} // anonymous namespace

TEST(FSIOModel, Explore)
{
  Explorer x;
  x.limit = env_int("FSIO_MODEL_LIMIT", 2'000'000);
  x.progress = env_int("FSIO_MODEL_PROGRESS", 100'000);
  x.max_depth = env_int("FSIO_MODEL_MAX_DEPTH", 200);
  x.stop_at_first = env_int("FSIO_MODEL_STOP_AT_FIRST", 0);
  x.commute_sample = env_int("FSIO_MODEL_COMMUTE_SAMPLE", 0);
  x.livelock = env_int("FSIO_MODEL_LIVELOCK", 1);
  x.dump = env_int("FSIO_MODEL_DUMP", 0);
  if (auto s = env_int("FSIO_MODEL_SECONDS", 0); s > 0) {
    x.deadline = x.start + std::chrono::seconds(s);
  }
  if (std::getenv("FSIO_MODEL_CLUSTER") &&
      std::string(std::getenv("FSIO_MODEL_CLUSTER")) == "1") {
    if (env_int("FSIO_MODEL_WALKS", 0) <= 0 ||
	std::getenv("FSIO_MODEL_SKIP_CHECK")) {
      std::cerr << "FSIO_MODEL_CLUSTER needs FSIO_MODEL_WALKS, and no "
		   "FSIO_MODEL_SKIP_CHECK\n";
      std::exit(2);
    }
    const char* pool = std::getenv("FSIO_MODEL_POOL");
    if (int r = cl.connect(pool ? pool : "fsio-model"); r < 0) {
      std::cerr << fmt::format("FSIO_MODEL_CLUSTER:  connecting returned {}\n",
			       r);
      std::exit(2);
    }
  }
  if (auto c = std::getenv("FSIO_MODEL_SKIP_CHECK")) {
    const std::map<std::string, cls_rgw_fsio_check> checks = {
      {"W5_FINALIZE_RECHECKS_STATE", cls_rgw_fsio_check::W5_FINALIZE_RECHECKS_STATE},
      {"MULTIGW_DECLARE_CHECKS_RETURN", cls_rgw_fsio_check::MULTIGW_DECLARE_CHECKS_RETURN},
      {"MULTIGW_LOCK_NAMES_HANDLE", cls_rgw_fsio_check::MULTIGW_LOCK_NAMES_HANDLE},
      {"MULTIGW_BEFORE_RECLAIM", cls_rgw_fsio_check::MULTIGW_BEFORE_RECLAIM},
      {"MULTIGW_RECLAIM_ONLY_MOVES", cls_rgw_fsio_check::MULTIGW_RECLAIM_ONLY_MOVES},
      {"MULTIGW_NEW_IDENTITY", cls_rgw_fsio_check::MULTIGW_NEW_IDENTITY},
      {"MULTIGW_DEAD_MET", cls_rgw_fsio_check::MULTIGW_DEAD_MET},
      {"MULTIGW_CLEARS_FENCED_ONLY", cls_rgw_fsio_check::MULTIGW_CLEARS_FENCED_ONLY},
      {"MULTIGW_KEEPS_LISTING", cls_rgw_fsio_check::MULTIGW_KEEPS_LISTING},
      {"MULTIGW_NAMES_DATA", cls_rgw_fsio_check::MULTIGW_NAMES_DATA},
      {"MULTIGW_UNLOCK_IS_A_BARRIER", cls_rgw_fsio_check::MULTIGW_UNLOCK_IS_A_BARRIER},
      {"MULTIGW_CLOSE_LOOKS", cls_rgw_fsio_check::MULTIGW_CLOSE_LOOKS},
      {"MULTIGW_MOVED_CLIENT_ENDS", cls_rgw_fsio_check::MULTIGW_MOVED_CLIENT_ENDS},
      {"MULTIGW_GETATTR_HEAD_HOLDS", cls_rgw_fsio_check::MULTIGW_GETATTR_HEAD_HOLDS},
      {"READY_HEAD_UNMOVED", cls_rgw_fsio_check::READY_HEAD_UNMOVED},
      {"MULTIGW_JOIN_WAITS_FOR_HOLD", cls_rgw_fsio_check::MULTIGW_JOIN_WAITS_FOR_HOLD},
      {"MULTIGW_RENAME_UNLINK_GUARDED", cls_rgw_fsio_check::MULTIGW_RENAME_UNLINK_GUARDED},
      {"MULTIGW_RENAME_UNLINK_ID_TAG", cls_rgw_fsio_check::MULTIGW_RENAME_UNLINK_ID_TAG},
      {"MULTIGW_RENAME_READS_KEY", cls_rgw_fsio_check::MULTIGW_RENAME_READS_KEY},
      {"MULTIGW_RENAME_COPY_DST_ID_TAG", cls_rgw_fsio_check::MULTIGW_RENAME_COPY_DST_ID_TAG},
      {"MULTIGW_REMOVE_TAIL_TAG", cls_rgw_fsio_check::MULTIGW_REMOVE_TAIL_TAG},
      {"W6_EXPIRE_TAKES_OVER_PUBLISH", cls_rgw_fsio_check::W6_EXPIRE_TAKES_OVER_PUBLISH},
      {"A29_CLEAR_RECHECKS_CONSTRUCTOR", cls_rgw_fsio_check::A29_CLEAR_RECHECKS_CONSTRUCTOR},
      {"A13_REWRITE_DEFERS", cls_rgw_fsio_check::A13_REWRITE_DEFERS},
      {"JOIN_BINDS_LINKED_PUBLISH", cls_rgw_fsio_check::JOIN_BINDS_LINKED_PUBLISH},
      {"LOST_REPLY_KEEPS_HINT", cls_rgw_fsio_check::LOST_REPLY_KEEPS_HINT},
      {"SETTLE_KEEPS_SIBLING_SEQ", cls_rgw_fsio_check::SETTLE_KEEPS_SIBLING_SEQ},
      {"FINALIZE_RESEND_RETURNS_TO", cls_rgw_fsio_check::FINALIZE_RESEND_RETURNS_TO},
      {"FORGET_REPORTS_DRAIN_BY_STATE", cls_rgw_fsio_check::FORGET_REPORTS_DRAIN_BY_STATE},
      {"W14_PUBLISHING_FREEZES_SIZE", cls_rgw_fsio_check::W14_PUBLISHING_FREEZES_SIZE},
      {"SHARED_TAIL_AFTER_LAST_READER",
       cls_rgw_fsio_check::SHARED_TAIL_AFTER_LAST_READER},
      {"A26_KEEP_TAIL_RECORDS_NO_MANIFEST",
       cls_rgw_fsio_check::A26_KEEP_TAIL_RECORDS_NO_MANIFEST},
      {"W3_FINALIZE_CREATES_TO_PUBLISHING", cls_rgw_fsio_check::W3_FINALIZE_CREATES_TO_PUBLISHING},
      {"W3_RESUMED_FINALIZE_TAKES_OVER", cls_rgw_fsio_check::W3_RESUMED_FINALIZE_TAKES_OVER},
      {"W3_PUBLISHING_TO_RETIRES_FROM", cls_rgw_fsio_check::W3_PUBLISHING_TO_RETIRES_FROM},
      {"W1_SHADOW_STORES_PSEUDO_MANIFEST", cls_rgw_fsio_check::W1_SHADOW_STORES_PSEUDO_MANIFEST},
      {"CUR_SHADOW_SUPERSEDE", cls_rgw_fsio_check::CUR_SHADOW_SUPERSEDE},
      {"CUR_SHADOW_PUBLISH", cls_rgw_fsio_check::CUR_SHADOW_PUBLISH},
      {"CUR_SHADOW_ABANDON", cls_rgw_fsio_check::CUR_SHADOW_ABANDON},
      {"W7_LEAVE_RETURNS_VERSION_READ", cls_rgw_fsio_check::W7_LEAVE_RETURNS_VERSION_READ},
      {"W7_REBIND_WAITS_ON_PUBLISHING", cls_rgw_fsio_check::W7_REBIND_WAITS_ON_PUBLISHING},
      {"W7_PUBLISH_COUNTS_READERS_ONLY", cls_rgw_fsio_check::W7_PUBLISH_COUNTS_READERS_ONLY},
      {"V1_FINALIZE_REQUIRES_ABORTED_CLAIM",
       cls_rgw_fsio_check::V1_FINALIZE_REQUIRES_ABORTED_CLAIM},
      {"W9_HINT_SPARES_WRITTEN_VERSION",
       cls_rgw_fsio_check::W9_HINT_SPARES_WRITTEN_VERSION},
      {"W9_HINT_WAITS_FOR_WRITER", cls_rgw_fsio_check::W9_HINT_WAITS_FOR_WRITER},
      {"V2_COMPLETE_REMOVES_DEAD_WRITERS",
       cls_rgw_fsio_check::V2_COMPLETE_REMOVES_DEAD_WRITERS},
      {"V3_FINALIZER_HINTS_PLACEHOLDER",
       cls_rgw_fsio_check::V3_FINALIZER_HINTS_PLACEHOLDER},
      {"V4_HINT_WAITS_FOR_GRACE", cls_rgw_fsio_check::V4_HINT_WAITS_FOR_GRACE},
      {"V4_PUBLISHER_KEEPS_HINT", cls_rgw_fsio_check::V4_PUBLISHER_KEEPS_HINT},
      {"NULL_IS_HEAD", cls_rgw_fsio_check::NULL_IS_HEAD},
      {"NULL_REMOVAL_RETIRES", cls_rgw_fsio_check::NULL_REMOVAL_RETIRES},
      {"PUBLISH_FOLLOWS_STATE", cls_rgw_fsio_check::PUBLISH_FOLLOWS_STATE},
      {"OPEN_HINT_BEFORE_JOIN", cls_rgw_fsio_check::OPEN_HINT_BEFORE_JOIN},
      {"OPEN_HINT_BEFORE_OCNT", cls_rgw_fsio_check::OPEN_HINT_BEFORE_OCNT},
      {"OPEN_HINT_HELD_UNTIL_RELEASED",
       cls_rgw_fsio_check::OPEN_HINT_HELD_UNTIL_RELEASED},
      {"H1_FAILED_RELEASE_KEEPS_HINT",
       cls_rgw_fsio_check::H1_FAILED_RELEASE_KEEPS_HINT},
      {"H2_HINT_DROPPED_AFTER_GRACE",
       cls_rgw_fsio_check::H2_HINT_DROPPED_AFTER_GRACE},
      {"H3_PUBLISHER_HINTS_READERS",
       cls_rgw_fsio_check::H3_PUBLISHER_HINTS_READERS},
      {"GONE_KEEPS_HINT_ONLY_IF_HELD",
       cls_rgw_fsio_check::GONE_KEEPS_HINT_ONLY_IF_HELD},
      {"HINT_BEFORE_EVERY_OCNT_ADD",
       cls_rgw_fsio_check::HINT_BEFORE_EVERY_OCNT_ADD},
      {"I4_PUBLISHER_NOT_COUNTED",
       cls_rgw_fsio_check::I4_PUBLISHER_NOT_COUNTED},
      {"H3_TRACKING_ONLY_IS_REMOVED",
       cls_rgw_fsio_check::H3_TRACKING_ONLY_IS_REMOVED},
      {"H3_HINT_WAITS_FOR_LIVE_CLAIM",
       cls_rgw_fsio_check::H3_HINT_WAITS_FOR_LIVE_CLAIM},
      {"H3_PUBLISH_HINT_REMOVES_READER_HINTS",
       cls_rgw_fsio_check::H3_PUBLISH_HINT_REMOVES_READER_HINTS},
      {"C1_PUBLISH_COMPARES_TAGS",
       cls_rgw_fsio_check::C1_PUBLISH_COMPARES_TAGS},
      {"OLH_BEGUN_ON_TRACKING_ONLY",
       cls_rgw_fsio_check::OLH_BEGUN_ON_TRACKING_ONLY},
      {"H3_PUBLISHER_CLEANUP_REMOVES_READER_HINTS",
       cls_rgw_fsio_check::H3_PUBLISHER_CLEANUP_REMOVES_READER_HINTS},
      {"W10_RELEASE_ONLY_WITH_LIVE_CLAIM",
       cls_rgw_fsio_check::W10_RELEASE_ONLY_WITH_LIVE_CLAIM},
      {"W10_RELEASE_ABORTS_CLAIM_FIRST",
       cls_rgw_fsio_check::W10_RELEASE_ABORTS_CLAIM_FIRST},
      {"W15_CONSTRUCTOR_MAY_ABANDON",
       cls_rgw_fsio_check::W15_CONSTRUCTOR_MAY_ABANDON},
      {"MOVED_WRITER_READS_JOINED",
       cls_rgw_fsio_check::MOVED_WRITER_READS_JOINED},
      {"OCNT_FORGET_NAMES_SENT", cls_rgw_fsio_check::OCNT_FORGET_NAMES_SENT},
      {"LEAVE_KEEPS_CLOSING_WRITER",
       cls_rgw_fsio_check::LEAVE_KEEPS_CLOSING_WRITER},
      {"REBIND_TO_OWN_BINDING", cls_rgw_fsio_check::REBIND_TO_OWN_BINDING},
      {"REJOIN_KEEPS_UNLINKED", cls_rgw_fsio_check::REJOIN_KEEPS_UNLINKED},
      {"REJOIN_PUBLISHES_FIRST", cls_rgw_fsio_check::REJOIN_PUBLISHES_FIRST},
      {"V_ORDER_KEY_ON_ONE_INSTANCE", cls_rgw_fsio_check::V_ORDER_KEY_ON_ONE_INSTANCE},
      {"V_SETID_CLEAR_BY_KEYS", cls_rgw_fsio_check::V_SETID_CLEAR_BY_KEYS},
      {"V_NO_TARGET_TO_SESSIONS", cls_rgw_fsio_check::V_NO_TARGET_TO_SESSIONS},
      {"V_BUSY_WHILE_DISPLACING", cls_rgw_fsio_check::V_BUSY_WHILE_DISPLACING},
      {"V_LINK_EXPECTS_CURRENT", cls_rgw_fsio_check::V_LINK_EXPECTS_CURRENT},
      {"V_DISPLACED_IS_EXPECTED", cls_rgw_fsio_check::V_DISPLACED_IS_EXPECTED},
      {"V_REWRITE_KEEPS_DISPLACED",
       cls_rgw_fsio_check::V_REWRITE_KEEPS_DISPLACED},
      {"V_EXPIRER_COMPLETES_RETARGET",
       cls_rgw_fsio_check::V_EXPIRER_COMPLETES_RETARGET},
      {"V_JOIN_KEYS_UNCONSTRUCTED", cls_rgw_fsio_check::V_JOIN_KEYS_UNCONSTRUCTED},
      {"V_STALE_TAG_CLEARED", cls_rgw_fsio_check::V_STALE_TAG_CLEARED},
      {"V_EXPIRER_UNDISPLACES_AFTER_FINALIZE",
       cls_rgw_fsio_check::V_EXPIRER_UNDISPLACES_AFTER_FINALIZE},
      {"OVERWRITE_WRITE_ONCE", cls_rgw_fsio_check::OVERWRITE_WRITE_ONCE},
      {"V_IDENTITY_SEQ_GUARD", cls_rgw_fsio_check::V_IDENTITY_SEQ_GUARD},
      {"V_IDENTITY_TRACKED", cls_rgw_fsio_check::V_IDENTITY_TRACKED},
      {"V_IDENTITY_TRACKED_IN_ORDER",
       cls_rgw_fsio_check::V_IDENTITY_TRACKED_IN_ORDER},
      {"MULTI_DRAIN_HEADER_READ", cls_rgw_fsio_check::MULTI_DRAIN_HEADER_READ},
      {"CLOSE_EINVAL_REREADS", cls_rgw_fsio_check::CLOSE_EINVAL_REREADS},
      {"UNLINK_HIDES_NAME", cls_rgw_fsio_check::UNLINK_HIDES_NAME},
      {"UNLINKED_BUILD_NOT_CURRENT", cls_rgw_fsio_check::UNLINKED_BUILD_NOT_CURRENT},
      {"CREATE_OVER_REMOVED_NAME", cls_rgw_fsio_check::CREATE_OVER_REMOVED_NAME},
      {"UNLINK_MARKS_GENERATIONS", cls_rgw_fsio_check::UNLINK_MARKS_GENERATIONS},
      {"UNLINK_REMOVES_HELD_NAME", cls_rgw_fsio_check::UNLINK_REMOVES_HELD_NAME},
      {"FIRST_WRITE_RECORDS_FLAGS", cls_rgw_fsio_check::FIRST_WRITE_RECORDS_FLAGS},
      {"HEAD_KEEPS_EXPIRED_SEQS", cls_rgw_fsio_check::HEAD_KEEPS_EXPIRED_SEQS},
      {"WRITER_BINDING_STAYS_IN_HEADER",
       cls_rgw_fsio_check::WRITER_BINDING_STAYS_IN_HEADER},
      {"PUBLISH_DROPS_KEPT_READERS",
       cls_rgw_fsio_check::PUBLISH_DROPS_KEPT_READERS},
      {"RESUME_RESOLVES_CLAIM", cls_rgw_fsio_check::RESUME_RESOLVES_CLAIM},
      {"RESUME_REPLACES_CLAIM", cls_rgw_fsio_check::RESUME_REPLACES_CLAIM},
      {"Z22_COUNTED_CALL_CHECKS_SEQ",
       cls_rgw_fsio_check::Z22_COUNTED_CALL_CHECKS_SEQ},
      {"Z22_ABANDON_WAITS_FOR_GRACE",
       cls_rgw_fsio_check::Z22_ABANDON_WAITS_FOR_GRACE},
      {"Z22_EXPIRY_KEEPS_SEQ", cls_rgw_fsio_check::Z22_EXPIRY_KEEPS_SEQ},
      {"Z11_EXTENT_CAPS_RUNS", cls_rgw_fsio_check::Z11_EXTENT_CAPS_RUNS},
      {"Z6_INSTANCE_WRITE_DROPS_CLAIM",
       cls_rgw_fsio_check::Z6_INSTANCE_WRITE_DROPS_CLAIM},
      {"Z6_RESOLUTION_TESTS_ID_TAG", cls_rgw_fsio_check::Z6_RESOLUTION_TESTS_ID_TAG},
      {"W20_RELEASE_CHECKS_PUBLISHER",
       cls_rgw_fsio_check::W20_RELEASE_CHECKS_PUBLISHER},
      {"NULL_REMOVAL_BUILDS_FROM_CLONE",
       cls_rgw_fsio_check::NULL_REMOVAL_BUILDS_FROM_CLONE},
      {"OLH_CLEAR_STRIPS", cls_rgw_fsio_check::OLH_CLEAR_STRIPS},
      {"DELEGATED_WRITER_KEEPS_GENERATION",
       cls_rgw_fsio_check::DELEGATED_WRITER_KEEPS_GENERATION},
      {"LOCKF_SEQ", cls_rgw_fsio_check::LOCKF_SEQ},
      {"LOCKF_QUEUE_BLOCKED", cls_rgw_fsio_check::LOCKF_QUEUE_BLOCKED},
      {"LOCKF_OWN_ROWS", cls_rgw_fsio_check::LOCKF_OWN_ROWS},
      {"LOCKF_REBIND_FINDS_DEAD", cls_rgw_fsio_check::LOCKF_REBIND_FINDS_DEAD},
      {"LOCKF_ROWS_HELD", cls_rgw_fsio_check::LOCKF_ROWS_HELD},
      {"LOCKF_RANGE_RECHECK", cls_rgw_fsio_check::LOCKF_RANGE_RECHECK},
      {"MANDATORY_CONFIRM_AFTER_IO",
       cls_rgw_fsio_check::MANDATORY_CONFIRM_AFTER_IO},
      {"MANDATORY_OPEN_READS_LOCKS",
       cls_rgw_fsio_check::MANDATORY_OPEN_READS_LOCKS},
      {"MANDATORY_WAITS_FOR_FENCE",
       cls_rgw_fsio_check::MANDATORY_WAITS_FOR_FENCE},
      {"INCARNATIONS_LISTED", cls_rgw_fsio_check::INCARNATIONS_LISTED},
      {"R4_KEPT_STATE_CARRY", cls_rgw_fsio_check::R4_KEPT_STATE_CARRY},
      {"R4_NLM_RELEASED_WHEN_PEER_ACTED",
       cls_rgw_fsio_check::R4_NLM_RELEASED_WHEN_PEER_ACTED},
      {"R4_GRANT_UNDER_OPEN", cls_rgw_fsio_check::R4_GRANT_UNDER_OPEN},
      {"R4_DROP_AFTER_OPENS", cls_rgw_fsio_check::R4_DROP_AFTER_OPENS},
      {"R4_CARRY_HELD_CHECK", cls_rgw_fsio_check::R4_CARRY_HELD_CHECK},
      {"R4_CARRY_CHECKS_RANGES", cls_rgw_fsio_check::R4_CARRY_CHECKS_RANGES},
      {"R4_SENT_ROWS_ARE_USED",
       cls_rgw_fsio_check::R4_SENT_ROWS_ARE_USED},
      {"R4_DROP_WAKES_ITS_OWN",
       cls_rgw_fsio_check::R4_DROP_WAKES_ITS_OWN},
      {"R4_RECLAIM_ASKS_LIBRGW",
       cls_rgw_fsio_check::R4_RECLAIM_ASKS_LIBRGW},
      {"R4_LOCK_ASKS_LIBRGW", cls_rgw_fsio_check::R4_LOCK_ASKS_LIBRGW},
      {"R4_KEEPS_UNDER_A_CALL", cls_rgw_fsio_check::R4_KEEPS_UNDER_A_CALL},
      {"R4_DOWNGRADE_BY_RECORD", cls_rgw_fsio_check::R4_DOWNGRADE_BY_RECORD},
      {"R4_RECLAIM_TAKES_EVERY_ROW",
       cls_rgw_fsio_check::R4_RECLAIM_TAKES_EVERY_ROW},
      {"LOCKS_END_WITH_LAST_OPEN",
       cls_rgw_fsio_check::LOCKS_END_WITH_LAST_OPEN},
      {"R4_LAST_OPEN_ITS_GENERATION",
       cls_rgw_fsio_check::R4_LAST_OPEN_ITS_GENERATION},
      {"DOWNGRADE_ASKED_AGAIN", cls_rgw_fsio_check::DOWNGRADE_ASKED_AGAIN},
      {"R4_REARM_REJOINS", cls_rgw_fsio_check::R4_REARM_REJOINS},
      {"R4_UNDO_LEAVES_HELD_WRITE",
       cls_rgw_fsio_check::R4_UNDO_LEAVES_HELD_WRITE},
      {"R4_DEADLINE_TAKES_UP", cls_rgw_fsio_check::R4_DEADLINE_TAKES_UP},
      {"R4_UNDO_ONLY_WEAKENS", cls_rgw_fsio_check::R4_UNDO_ONLY_WEAKENS},
      {"R4_DROP_WAITS_FOR_NAMED",
       cls_rgw_fsio_check::R4_DROP_WAITS_FOR_NAMED},
      {"R4_CARRY_COUNTS_CARRIED",
       cls_rgw_fsio_check::R4_CARRY_COUNTS_CARRIED},
      {"RECLAIM_FINDS_OWN", cls_rgw_fsio_check::RECLAIM_FINDS_OWN},
      {"R4_RESUME_NEW_HANDLE", cls_rgw_fsio_check::R4_RESUME_NEW_HANDLE},
      {"R4_WRITER_RESUMES", cls_rgw_fsio_check::R4_WRITER_RESUMES},
      {"R4_WRITER_JOINS_SAME_CONTENT",
       cls_rgw_fsio_check::R4_WRITER_JOINS_SAME_CONTENT},
      {"R6_HELD_ACCESS", cls_rgw_fsio_check::R6_HELD_ACCESS},
      {"R6_END_RECORDS_ACT", cls_rgw_fsio_check::R6_END_RECORDS_ACT},
      {"R6_ENDED_ADOPTED", cls_rgw_fsio_check::R6_ENDED_ADOPTED},
      {"R6_WINDOW_IN_KEY", cls_rgw_fsio_check::R6_WINDOW_IN_KEY},
      {"R6_SUCCESSOR_DECLARES", cls_rgw_fsio_check::R6_SUCCESSOR_DECLARES},
      {"R6_OWN_EXPIRY_LAST", cls_rgw_fsio_check::R6_OWN_EXPIRY_LAST},
      {"R4_NLM_RECLAIM_FROM_LIVE",
       cls_rgw_fsio_check::R4_NLM_RECLAIM_FROM_LIVE},
      {"LOCKF_WAITING_FOLLOWS_OPENS",
       cls_rgw_fsio_check::LOCKF_WAITING_FOLLOWS_OPENS},
      {"EXPIRE_NAMES_HANDLES",
       cls_rgw_fsio_check::EXPIRE_NAMES_HANDLES},
      {"READY_WAITS_FOR_DECLARED",
       cls_rgw_fsio_check::READY_WAITS_FOR_DECLARED},
      {"FENCED_HANDLE_REFUSED", cls_rgw_fsio_check::FENCED_HANDLE_REFUSED},
      {"RECLAIM_FENCES", cls_rgw_fsio_check::RECLAIM_FENCES},
      {"EXPIRY_FENCES", cls_rgw_fsio_check::EXPIRY_FENCES},
    };
    /* one check, or two:  "A,B" */
    std::string names = c;
    auto comma = names.find(',');
    std::vector<std::string> list{names.substr(0, comma)};
    if (comma != std::string::npos) {
      list.push_back(names.substr(comma + 1));
    }
    for (size_t k = 0; k < list.size(); ++k) {
      auto i = checks.find(list[k]);
      ASSERT_NE(i, checks.end()) << "unknown check " << list[k];
      (k == 0 ? cls_rgw_fsio::skipped_check :
       cls_rgw_fsio::also_skipped_check) = i->second;
    }
    std::cout << "skipping check " << c << "\n";
  }
  cfg.crashes = env_int("FSIO_MODEL_CRASHES", 1);
  cfg.zombies = env_int("FSIO_MODEL_ZOMBIES", 1);
  cfg.expirer_crashes = env_int("FSIO_MODEL_EXPIRER_CRASHES", 1);
  cfg.expirers = std::clamp(env_int("FSIO_MODEL_EXPIRERS", 1), 1, 2);
  cfg.resends = env_int("FSIO_MODEL_RESENDS", 1);
  cfg.reopen = env_int("FSIO_MODEL_REOPEN", 0) != 0;
  cfg.keep_tail = env_int("FSIO_MODEL_KEEP_TAIL", 0) != 0;
  cfg.sizes = env_int("FSIO_MODEL_SIZES", 0) != 0;
  cfg.lost_reply = env_int("FSIO_MODEL_LOST_REPLY", 0) != 0;
  cfg.tags = env_int("FSIO_MODEL_TAGS", 0) != 0;
  cfg.create = env_int("FSIO_MODEL_CREATE", 0) != 0;
  cfg.handoff = env_int("FSIO_MODEL_HANDOFF", 0) != 0;
  cfg.discard = env_int("FSIO_MODEL_DISCARD", 0) != 0;
  cfg.attrs = env_int("FSIO_MODEL_ATTRS", 0) != 0;
  cfg.unlink = env_int("FSIO_MODEL_UNLINK", 0) != 0;
  cfg.overwrite = env_int("FSIO_MODEL_OVERWRITE", 0) != 0;
  cfg.deleg = env_int("FSIO_MODEL_DELEG", 0) != 0;
  cfg.rearm = env_int("FSIO_MODEL_REARM", 0) != 0;
  cfg.locks = env_int("FSIO_MODEL_LOCKS", 0) != 0;
  multigw::conf.on = env_int("FSIO_MODEL_MULTIGW", 0) != 0;
  multigw::conf.writes = env_int("FSIO_MODEL_MULTIGW_WRITES", 1);
  multigw::conf.moves = env_int("FSIO_MODEL_MULTIGW_MOVES", 1);
  multigw::conf.v3 = env_int("FSIO_MODEL_MULTIGW_V3", 0) != 0;
  multigw::conf.restarts = env_int("FSIO_MODEL_MULTIGW_RESTARTS", 0);
  multigw::conf.deny = env_int("FSIO_MODEL_MULTIGW_DENY", 0) != 0;
  multigw::conf.deleg = env_int("FSIO_MODEL_MULTIGW_DENY", 0) == 2;
  multigw::conf.change = env_int("FSIO_MODEL_MULTIGW_CHANGE", 0) != 0;
  multigw::conf.attrs = env_int("FSIO_MODEL_MULTIGW_ATTRS", 0);
  multigw::conf.s3_attrs = env_int("FSIO_MODEL_MULTIGW_S3_ATTRS", 0);
  multigw::conf.timed = env_int("FSIO_MODEL_MULTIGW_TIMED", 0);
  multigw::conf.rename = env_int("FSIO_MODEL_MULTIGW_RENAME", 0);
  multigw::conf.rename_puts = env_int("FSIO_MODEL_MULTIGW_RENAME_PUTS", 0);
  multigw::conf.rename_dst = env_int("FSIO_MODEL_MULTIGW_RENAME_DST", 0);
  multigw::conf.remove = env_int("FSIO_MODEL_MULTIGW_REMOVE", 0);
  multigw::conf.crashes = cfg.crashes;
  multigw::conf.cuts = cfg.zombies;
  cfg.lock_ops = env_int("FSIO_MODEL_LOCK_OPS", 2);
  cfg.lock_fails = env_int("FSIO_MODEL_LOCK_FAILS", 0) != 0;
  cfg.lock_lost = env_int("FSIO_MODEL_LOCK_LOST", 0) != 0;
  cfg.lock_windows = env_int("FSIO_MODEL_LOCK_WINDOWS", 0) != 0;
  cfg.lock_delegs = env_int("FSIO_MODEL_LOCK_DELEGS", 0) != 0;
  cfg.lock_mandatory = env_int("FSIO_MODEL_LOCK_MANDATORY", 0) != 0;
  cfg.lock_restart = env_int("FSIO_MODEL_LOCK_RESTART", 1) != 0 &&
    !cfg.lock_mandatory;
  cfg.reclaim_windows = env_int("FSIO_MODEL_RECLAIM_WINDOWS", 0) != 0;
  cfg.lock_failover = cfg.reclaim_windows && !cfg.lock_windows &&
    env_int("FSIO_MODEL_LOCK_FAILOVER", 0) != 0;
  cfg.lock_denies = env_int("FSIO_MODEL_LOCK_DENIES", 0) != 0;
  cfg.lock_writers = cfg.locks && env_int("FSIO_MODEL_LOCK_WRITERS", 0) != 0;
  cfg.open_records = (cfg.lock_restart || cfg.reclaim_windows) &&
    env_int("FSIO_MODEL_OPEN_RECORDS", 0) != 0;
  cfg.passes = cfg.locks && cfg.reclaim_windows &&
    env_int("FSIO_MODEL_PASSES", 0) != 0;
  cfg.r4 = env_int("FSIO_MODEL_R4", 0) != 0;
  cfg.r4_nlm = cfg.r4 && env_int("FSIO_MODEL_R4_NLM", 0) != 0;
  cfg.r4_late = cfg.r4 && env_int("FSIO_MODEL_R4_LATE", 0) != 0;
  cfg.r6_rearm = cfg.passes && !cfg.r4 &&
    env_int("FSIO_MODEL_R6_REARM", 0) != 0;
  ASSERT_FALSE(cfg.r4_nlm && (cfg.lock_delegs || cfg.lock_denies ||
			      cfg.lock_windows))
    << "FSIO_MODEL_R4_NLM:  NLM clients hold byte-range locks only";
  ASSERT_FALSE(cfg.lock_writers &&
	       (cfg.r4 || cfg.lock_mandatory || cfg.resends))
    << "FSIO_MODEL_LOCK_WRITERS:  not with R4, mandatory locks or resends";
  ASSERT_FALSE(cfg.r4 && !cfg.passes)
    << "FSIO_MODEL_R4 needs FSIO_MODEL_LOCKS, _RECLAIM_WINDOWS and _PASSES";
  ASSERT_FALSE(cfg.r4 && cfg.lock_failover &&
	       (cfg.lock_delegs || cfg.lock_denies || cfg.open_records))
    << "FSIO_MODEL_R4 with FSIO_MODEL_LOCK_FAILOVER:  byte-range locks only";
  ASSERT_FALSE(cfg.r4_late && cfg.lock_restart &&
	       (cfg.lock_delegs || cfg.lock_denies))
    << "FSIO_MODEL_R4_LATE with a restart:  byte-range locks only (a "
       "restart's reclaim of a deny or a delegation is one write here, "
       "before its open)";
  if (auto d = std::getenv("FSIO_MODEL_DUP")) {
    for (auto m : ceph::split(d, ",")) {
      cfg.dup.emplace(m);
    }
  }
  cfg.versioned = env_int("FSIO_MODEL_VERSIONED", 0);
  if (cfg.attrs && cfg.versioned) {
    cfg.vattrs = true;
    cfg.attrs = false;
  }
  ASSERT_FALSE(cfg.overwrite && !cfg.attrs && !cfg.vattrs)
    << "FSIO_MODEL_OVERWRITE needs FSIO_MODEL_ATTRS:  the identity is the "
       "oracle's identity";
  ASSERT_FALSE(cfg.handoff && cfg.versioned)
    << "FSIO_MODEL_HANDOFF is unversioned:  the versioned hand-off is the "
       "unit and harness tests'";
  if (auto v = std::getenv("FSIO_MODEL_VSTART")) {
    cfg.vstart_null = std::string(v) == "null";
    cfg.vstart_none = std::string(v) == "none";
    cfg.vstart_marker = std::string(v) == "marker";
  }
  std::string roles(env_int("FSIO_MODEL_OVERWRITEWAYS", 2), 'f');
  if (auto r = std::getenv("FSIO_MODEL_ROLES")) {
    roles = r;
  }
  rec::conf.on = env_int("FSIO_MODEL_REC", 0) != 0;
  rec::conf.crashes = cfg.crashes;
  ASSERT_FALSE(rec::conf.on && multigw::conf.on);
  if (multigw::conf.on || rec::conf.on) {
    ASSERT_FALSE(cl.on || cfg.locks) << "FSIO_MODEL_MULTIGW runs on its own";
    ASSERT_TRUE(!roles.empty() && std::all_of(roles.begin(), roles.end(), [](char c) {
      return c >= '0' && c <= '9';
    })) << "FSIO_MODEL_MULTIGW takes a digit per gateway, its clients";
  }
  if (cfg.locks) {
    ASSERT_FALSE(cl.on) << "FSIO_MODEL_LOCKS is not for the cluster tier";
    ASSERT_TRUE(!roles.empty() && std::all_of(roles.begin(), roles.end(), [](char c) {
      return c >= '1' && c <= '9';
    })) << "FSIO_MODEL_LOCKS takes a digit per gateway, its clients";
  }
  ASSERT_FALSE(cfg.rearm && (cfg.locks || cfg.versioned || cfg.deleg ||
			     roles.find('+') != std::string::npos))
    << "FSIO_MODEL_REARM is unversioned, one handle a gateway, and not with "
       "FSIO_MODEL_LOCKS, whose own rearm is FSIO_MODEL_R4's";
  std::cout << fmt::format("roles {}, s3 ops {}, crashes {}, zombies {}, "
			   "expirer crashes {}{}{}\n", roles,
			   env_int("FSIO_MODEL_S3_OPS", 2), cfg.crashes,
			   cfg.zombies, cfg.expirer_crashes,
			   cfg.expirers > 1 ?
			   fmt::format(", expirers {}", cfg.expirers) : "",
			   cfg.versioned ? ", versioned" : "");
  x.shortest = env_int("FSIO_MODEL_SHORTEST", 0);
  if (auto p = std::getenv("FSIO_MODEL_PREFIX")) {
    /* a trace pasted as is:  leading blanks and its "=>" line ignored */
    std::ifstream f(p);
    ASSERT_TRUE(f) << "cannot read " << p;
    for (std::string l; std::getline(f, l); ) {
      auto b = l.find_first_not_of(" \t");
      if (b == std::string::npos || l.compare(b, 2, "=>") == 0 ||
	  l[b] == '#') {
	continue;
      }
      x.prefix.push_back(l.substr(b));
    }
    x.prefix_only = env_int("FSIO_MODEL_PREFIX_ONLY", 0);
    std::cout << fmt::format("prefix:  {} steps{}\n", x.prefix.size(),
			     x.prefix_only ? ", replayed only" : "");
  }
  if (x.shortest) {
    deepen(x, initial(roles, env_int("FSIO_MODEL_S3_OPS", 2)));
  } else if (auto nw = env_int("FSIO_MODEL_WALKS", 0); nw > 0) {
    const uint64_t seed = env_int("FSIO_MODEL_SEED", 1);
    x.fail_p = std::getenv("FSIO_MODEL_FAIL_P") ?
      std::stod(std::getenv("FSIO_MODEL_FAIL_P")) : 0.05;
    const auto w0 = initial(roles, env_int("FSIO_MODEL_S3_OPS", 2));
    const int only = env_int("FSIO_MODEL_WALK", -1);
    for (uint64_t i = only >= 0 ? only : 0;
	 i < (only >= 0 ? static_cast<uint64_t>(only) + 1 : static_cast<uint64_t>(nw)); ++i) {
      if (x.stop_at_first && !x.found.empty()) break;
      if (x.out_of_time()) break;
      x.walk(w0, seed, i);
      /* the cluster tier's walks run at tens of states a second:  its
       * progress is by walks */
      if (x.progress && x.walks % (cl.on ? 100 : 100000) == 0) {
	x.status(fmt::format("{} of {} walks  ", x.walks, nw));
      }
    }
    x.status();
    if (x.timed_out) {
      std::cout << fmt::format("time limit reached after {} of {} walks\n",
			       x.walks, nw);
    }
    std::cout << fmt::format("{} states (sampled by {} walks, seed {}), {} end "
			     "states, {} kinds of violation\n", x.states,
			     x.walks, seed, x.ends, x.found.size());
    if (cl.on) {
      std::cout << "calls sent to the cluster:\n" << cl.reach();
    }
    for (const auto& [k, t] : x.found) {
      std::cout << "\n--- " << t.back().substr(3) << "\n";
      for (const auto& s : t) {
	std::cout << "    " << s << "\n";
      }
    }
    EXPECT_FALSE(x.prefix_missed) << "the prefix did not apply";
    return;
  } else {
    x.dfs(initial(roles, env_int("FSIO_MODEL_S3_OPS", 2)));
  }
  x.status();
  std::cout << fmt::format("{} transitions, {} to a visited state;  {} "
			   "states where only the expirer and GC act\n",
			   x.transitions, x.revisits, x.background_only);
  if (x.commute_sample) {
    std::cout << fmt::format("{} action pairs sampled, {} commute ({:.1f}%)\n",
			     x.pairs, x.commuting,
			     x.pairs ? 100.0 * x.commuting / x.pairs : 0.0);
    std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> v(
      x.by_kind.begin(), x.by_kind.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) {
      return a.second.first > b.second.first;
    });
    for (size_t i = 0; i < v.size() && i < 25; ++i) {
      std::cout << fmt::format("  {:>8} pairs {:>5.1f}% commute  {}\n",
			       v[i].second.first,
			       100.0 * v[i].second.second / v[i].second.first,
			       v[i].first);
    }
  }
  if (x.states >= x.limit) {
    std::cout << "state limit reached:  the space was not exhausted\n";
  }
  if (x.timed_out) {
    std::cout << "time limit reached:  the space was not exhausted\n";
  }
  std::cout << fmt::format("{} states{}, {} end states, {} kinds of "
			   "violation\n", x.states,
			   x.shortest ? fmt::format(" (over {} passes)",
						    x.passes) : "",
			   x.ends, x.found.size());
  for (const auto& [k, t] : x.found) {
    std::cout << "\n--- " << t.back().substr(3) << "\n";
    for (const auto& s : t) {
      std::cout << "    " << s << "\n";
    }
  }
  EXPECT_FALSE(x.prefix_missed) << "the prefix did not apply";
  EXPECT_TRUE(x.found.empty());
}
