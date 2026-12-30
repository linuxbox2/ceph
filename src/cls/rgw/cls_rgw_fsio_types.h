// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO on RADOS:  the records the fsio_* methods keep on a head, on its
 * clones and instance heads, and in the FSIO state index
 * (FSIO_RADOS_DESIGN.md §2.7).  Included by cls_rgw_types.h. */

#pragma once

#include <compare>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>

#include <fmt/format.h>

#include "common/ceph_time.h"
#include "common/Formatter.h"
#include "include/buffer.h"
#include "include/encoding.h"
#include "rgw/rgw_basic_types.h"
#include "cls_rgw_fsio_id.h"
#include "cls_rgw_fsio_attrs.h"

#define CLS_RGW_ERR_FSIO_BUSY     2310 // also in rgw_common.h, don't change!
#define CLS_RGW_ERR_FSIO_CONFLICT 2311 // also in rgw_common.h, don't change!
/* §3.9 step 3:  the op's mtime is not above the head's;  the reply
 * carries the current one, and the gateway resends at that + 1 ns */
#define CLS_RGW_ERR_FSIO_MTIME    2312
/* §4.7 rule 6 (2026-12-05):  a rejoin would leave a ready shadow with no
 * writer, unpublished:  the caller publishes it first, as its close
 * would, then joins the view as a new write open */
#define CLS_RGW_ERR_FSIO_PUBLISH_FIRST 2313
/* §4.2:  a link_olh whose expectation of the OLH entry's current version
 * no longer holds:  the versioned publish retargets.  Not ECANCELED, which
 * set_olh() answers with repair_olh() and its retries */
#define CLS_RGW_ERR_FSIO_RETARGET 2314
/* FSIO_LOCKING_DESIGN.md §6, §7.5:  an open another gateway's share deny
 * refuses */
#define CLS_RGW_ERR_FSIO_SHARE_DENIED 2316
/* recovery core 1.3:  the caller's handle is fenced on this head (its
 * incarnation's `fenced`):  the gateway's state here is stale */
#define CLS_RGW_ERR_FSIO_FENCED 2317
/* an NFS attribute change, remove or rename while another gateway's client has
 * a delegation of the file (FSIO_LOCKING_DESIGN.md §6.3, (C3), (C9)):  nothing
 * changed;  the caller recalls it, and its client tries again */
#define CLS_RGW_ERR_FSIO_DELEGATED 2318

/* §4.4:  the content a name shows:  the tail tag of published content,
 * the shadow id of a live session that is the view, or none for a removed
 * or unlinked name (rule 7);  an FSIO invalidation carries the one after
 * its change */
struct cls_rgw_fsio_view_token {
  enum class kind : uint8_t { none = 0, published = 1, session = 2 };
  kind k = kind::none;
  std::string tail_tag;			// published
  cls_rgw_fsio_id shadow;		// session

  auto operator<=>(const cls_rgw_fsio_view_token&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(static_cast<uint8_t>(k), bl);
    encode(tail_tag, bl);
    encode(shadow, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    uint8_t v;
    decode(v, bl);
    k = static_cast<kind>(v);
    decode(tail_tag, bl);
    decode(shadow, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_view_token> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_view_token)

/* chunk indexes, inclusive (§2.7, Z11) */
struct cls_rgw_fsio_run {
  uint64_t first = 0;
  uint64_t last = 0;
  auto operator<=>(const cls_rgw_fsio_run&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(first, bl);
    encode(last, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(first, bl);
    decode(last, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_run> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_run)

/* who holds FSIO state:  one SAL FSIOObject;  liveness is its
 * incarnation's (design §2.7, Z4) */
struct cls_rgw_fsio_handle {
  uint64_t incarnation = 0;    // the gateway process
  uint64_t handle = 0;         // a per-process counter;  0 is the FSIO expirer

  auto operator<=>(const cls_rgw_fsio_handle&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(handle, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(handle, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_handle> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_handle)

/* incarnations a call names presumed dead, each with the last of its
 * handles meant.  A gateway whose watches lapsed rearms under the same
 * incarnation, and handle numbers only grow, so what it opens after is
 * past the last handle seen before the listing that did not show it */
struct cls_rgw_fsio_expired {
  static constexpr uint64_t EVERY = std::numeric_limits<uint64_t>::max();
  boost::container::flat_map<uint64_t, uint64_t> last;
  /* recovery core 1.6, P7:  those of `last` the caller read declared dead
   * in their keys:  what is cleared of one fences the whole incarnation on
   * the head, since it never serves again */
  boost::container::flat_set<uint64_t> declared;

  cls_rgw_fsio_expired() = default;
  /* every handle of each */
  cls_rgw_fsio_expired(std::initializer_list<uint64_t> incs) {
    for (const auto i : incs) {
      add(i);
    }
  }
  cls_rgw_fsio_expired(const boost::container::flat_set<uint64_t>& incs) {
    for (const auto i : incs) {
      add(i);
    }
  }
  void add(uint64_t incarnation, uint64_t last_handle = EVERY) {
    auto& l = last[incarnation];
    l = std::max(l, last_handle);
  }
  bool contains(uint64_t incarnation) const {
    return last.contains(incarnation);
  }
  bool contains(const cls_rgw_fsio_handle& h) const {
    const auto i = last.find(h.incarnation);
    return i != last.end() && h.handle <= i->second;
  }
  void add_declared(uint64_t incarnation, uint64_t last_handle = EVERY) {
    add(incarnation, last_handle);
    declared.insert(incarnation);
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(last, bl);
    encode(declared, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(last, bl);
    decode(declared, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_expired> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_expired)

struct cls_rgw_fsio_shadow {
  /* reserved runs:  sorted, disjoint, merged when they touch, at most
   * rgw_fsio_extent_max_runs (§3.7, Z11) */
  std::vector<cls_rgw_fsio_run> extent;
  /* versioned:  the version it was built from, beside which its clones
   * are placed, for any handle that drains it (§2.2, 8h) */
  std::string base;
  /* §4.1:  a deferred generation's shadow:  the retired chunk set with
   * the parent object's content */
  std::optional<cls_rgw_fsio_id> parent;
  /* §4.1, mechanism E:  the parent object's lineage tag, set by
   * fsio_construct:  the head's, or the retired chunk-set entry's;  for a
   * new file the created head's */
  std::optional<std::string> parent_lineage_tag;
  /* §3.8, A29:  the handle whose fsio_construct (a create's fsio_join)
   * drew it:  its death alone justifies an abandon */
  cls_rgw_fsio_handle constructor;
  /* §2.7, §4.6:  the session's attribute flags:  a writer wrote data (none,
   * no publish);
   * its size and last data write are its record's (the recovery core 2.1) */
  bool data_written = false;
  /* §4.6, stage 4 (the overwrite access check):  the published object's size when the
   * session was built from it, which fsio_construct's guarded source read
   * gives;  and once a write or truncate of the session started below it,
   * the head's NFS identity then (the overwrite's identity), set once.  An
   * identity with nothing present is a head with none */
  uint64_t parent_size = 0;
  std::optional<cls_rgw_fsio_identity> overwrite_identity;
  /* versioned (increment 6):  the joined version's identity, as the
   * gateway read it under the header's identity_seq, with every later
   * identity change to that version applied:  what overwrite_identity
   * takes, the OLH head holding no identity of its own */
  std::optional<cls_rgw_fsio_identity> tracked_identity;
  /* per attribute ("uid", "gid", "mode"), the instance mtime of the last
   * change applied to it, the read's at construct:  OLH calls may land out
   * of their instance calls' order, which these keep (as stage 3's keys) */
  std::map<std::string, ceph::real_time> tracked_mtimes;
  /* §4.6, D-13 (DECISIONS 2026-12-29):  a fenced finalize made it:  a dead
   * writer's last writes are in it and may be in nobody's record, so its
   * publish has no alias */
  bool finalized = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(extent, bl);
    encode(base, bl);
    encode(parent, bl);
    encode(parent_lineage_tag, bl);
    encode(constructor, bl);
    encode(data_written, bl);
    encode(parent_size, bl);
    encode(overwrite_identity, bl);
    encode(tracked_identity, bl);
    encode(tracked_mtimes, bl);
    encode(finalized, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(extent, bl);
    decode(base, bl);
    decode(parent, bl);
    decode(parent_lineage_tag, bl);
    decode(constructor, bl);
    decode(data_written, bl);
    decode(parent_size, bl);
    decode(overwrite_identity, bl);
    decode(tracked_identity, bl);
    decode(tracked_mtimes, bl);
    decode(finalized, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_shadow> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_shadow)

/* §4.6, stage 4:  the current overwrite:  the overwriting session, and
 * the head's NFS identity when it began overwriting */
struct cls_rgw_fsio_overwrite {
  cls_rgw_fsio_id session;
  cls_rgw_fsio_identity identity;
  bool operator==(const cls_rgw_fsio_overwrite&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(session, bl);
    encode(identity, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(session, bl);
    decode(identity, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_overwrite)

struct cls_rgw_fsio_publishing {
  cls_rgw_fsio_handle publisher;  // a writer, or a fenced finalize's finalizer
  std::string instance;
  std::string token;
  uint64_t olh_epoch = 0;
  std::string identity;           // whose PUT the publish is (§3.5, Z14)
  /* stage 3 (§4.2 step 2, F2):  the version step 3a tags, recorded before
   * it is tagged, so a dead publisher's tag is found and cleared;  set by
   * every versioned publish's leave, empty when it displaces no version
   * (none current, a lost epoch's link):  while set, step 5a rule 2's
   * window is open (DECISIONS 2026-12-06) */
  std::optional<std::string> displaced;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(publisher, bl);
    encode(instance, bl);
    encode(token, bl);
    encode(olh_epoch, bl);
    encode(identity, bl);
    encode(displaced, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(publisher, bl);
    decode(instance, bl);
    decode(token, bl);
    decode(olh_epoch, bl);
    decode(identity, bl);
    decode(displaced, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_publishing> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_publishing)

enum class cls_rgw_fsio_cs_state : uint8_t {
  CONSTRUCTING = 1,
  READY = 2,
  PUBLISHING = 3,
  PUBLISHED = 4,
  RETIRED = 5,
};

enum class cls_rgw_fsio_manifest_at : uint8_t {
  HEAD = 1,
  CLONE = 2,
  SHADOW = 3,
  INSTANCE = 4,
};

struct cls_rgw_fsio_chunk_set {
  cls_rgw_fsio_id id;
  cls_rgw_fsio_cs_state state = cls_rgw_fsio_cs_state::CONSTRUCTING;
  cls_rgw_fsio_manifest_at manifest_at = cls_rgw_fsio_manifest_at::SHADOW;
  std::optional<cls_rgw_fsio_id> clone;
  std::optional<std::string> instance;
  std::optional<cls_rgw_fsio_shadow> shadow;
  std::optional<cls_rgw_fsio_publishing> publishing;
  bool drained = false;
  bool shares_tail = false;              // a tail-keeping write retired it (§3.6)
  /* §3.6, D6 amended:  an NFS unlink retired it:  a session built from it
   * is deferred, never joinable, and publishes at its close */
  bool unlinked = false;
  /* drains only after these have (§3.6) */
  boost::container::flat_set<cls_rgw_fsio_id> after;
  /* §2.2, §4.2:  a hand-off left the last writer's publish uncompleted,
   * nobody holding it:  that writer's identity (8j) */
  std::optional<std::string> uncompleted_publish;
  /* §4.1:  retired, the lineage tag the head carried, a deferred
   * generation's shadow's parent lineage tag */
  std::optional<std::string> lineage_tag;

  bool is_shadow() const {
    return state == cls_rgw_fsio_cs_state::CONSTRUCTING ||
      state == cls_rgw_fsio_cs_state::READY ||
      state == cls_rgw_fsio_cs_state::PUBLISHING;
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(id, bl);
    encode(static_cast<uint8_t>(state), bl);
    encode(static_cast<uint8_t>(manifest_at), bl);
    encode(clone, bl);
    encode(instance, bl);
    encode(shadow, bl);
    encode(publishing, bl);
    encode(drained, bl);
    encode(shares_tail, bl);
    encode(after, bl);
    encode(uncompleted_publish, bl);
    encode(lineage_tag, bl);
    encode(unlinked, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(id, bl);
    uint8_t v;
    decode(v, bl);
    state = static_cast<cls_rgw_fsio_cs_state>(v);
    decode(v, bl);
    manifest_at = static_cast<cls_rgw_fsio_manifest_at>(v);
    decode(clone, bl);
    decode(instance, bl);
    decode(shadow, bl);
    decode(publishing, bl);
    decode(drained, bl);
    decode(shares_tail, bl);
    decode(after, bl);
    decode(uncompleted_publish, bl);
    decode(lineage_tag, bl);
    decode(unlinked, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_chunk_set> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_chunk_set)

struct cls_rgw_fsio_fenced_finalize {
  cls_rgw_fsio_id from;
  cls_rgw_fsio_id to;
  bool timed_out = false;         // a chunk's storage has not answered:  what
                                  // waits on it is answered with an error
                                  // (§4.3a 1.6a, 2026-12-29)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(from, bl);
    encode(to, bl);
    encode(timed_out, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(from, bl);
    decode(to, bl);
    decode(timed_out, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_fenced_finalize> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_fenced_finalize)

struct cls_rgw_fsio_hdr {
  uint64_t nonce = 0;
  uint64_t next_counter = 0;
  std::optional<cls_rgw_fsio_id> cur_shadow;   // the current generation's shadow
  std::string cur_instance;
  std::vector<cls_rgw_fsio_chunk_set> chunk_sets;
  std::vector<cls_rgw_fsio_fenced_finalize> fenced_finalizes;
  std::optional<cls_rgw_fsio_handle> rename_hold;  // the renamer (§6.3, Z4)
  /* versioned (FSIO_LOCKING_DESIGN.md §6.3, (C3);  DECISIONS 2026-12-29):  NFS
   * attribute changes under way to the current version, whose object is
   * another, each by a handle of its own:  no delegation is granted meanwhile */
  boost::container::flat_set<cls_rgw_fsio_handle> attr_changes;
  /* §3.1 step 0, Z24:  a writer's create made the head, which no publish
   * or S3 PUT has yet made an S3 object */
  bool created = false;
  /* §3.8:  the writers an abandon removed, their generation gone:  each
   * one's close ends its last sequence number */
  boost::container::flat_set<cls_rgw_fsio_handle> released;
  /* stage 4 (§4.6), versioned:  bumped by every identity change to the
   * current version (the second fsio_setattrs), which a construct's read
   * of that version's identity is guarded on */
  uint64_t identity_seq = 0;

  cls_rgw_fsio_id draw() { return cls_rgw_fsio_id{next_counter++, nonce}; }
  cls_rgw_fsio_chunk_set* find(const cls_rgw_fsio_id& id);
  const cls_rgw_fsio_chunk_set* find(const cls_rgw_fsio_id& id) const;
  /* the fenced finalize whose from or to is cs */
  cls_rgw_fsio_fenced_finalize* find_finalize(const cls_rgw_fsio_id& cs);
  bool empty() const {
    return chunk_sets.empty() && fenced_finalizes.empty() && !rename_hold &&
      released.empty() && attr_changes.empty();
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(nonce, bl);
    encode(next_counter, bl);
    encode(cur_shadow, bl);
    encode(cur_instance, bl);
    encode(chunk_sets, bl);
    encode(fenced_finalizes, bl);
    encode(rename_hold, bl);
    encode(created, bl);
    encode(released, bl);
    encode(identity_seq, bl);
    encode(attr_changes, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(nonce, bl);
    decode(next_counter, bl);
    decode(cur_shadow, bl);
    decode(cur_instance, bl);
    decode(chunk_sets, bl);
    decode(fenced_finalizes, bl);
    decode(rename_hold, bl);
    decode(created, bl);
    decode(released, bl);
    decode(identity_seq, bl);
    decode(attr_changes, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_hdr> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_hdr)

struct cls_rgw_fsio_counts {
  uint32_t readers = 0;
  uint32_t writers = 0;
  std::string writer_identity;
  uint64_t joined_seq = 0;     // the header's counter when it joined as writer (Z14)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(readers, bl);
    encode(writers, bl);
    encode(writer_identity, bl);
    encode(joined_seq, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(readers, bl);
    decode(writers, bl);
    decode(writer_identity, bl);
    decode(joined_seq, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_counts> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_counts)

/* one handle's FSIO opens on the head */
struct cls_rgw_fsio_handle_opens {
  uint64_t last_seq = 0;       // the newest sequenced call applied (Z22)
  boost::container::flat_map<cls_rgw_fsio_id, cls_rgw_fsio_counts> chunk_sets;
  /* §4.1, S1 (a):  moved by another writer's construction before its own
   * first write, the chunk set it joined, on which it holds one reader
   * count until its next sequenced call:  its gateway still reads there */
  std::optional<cls_rgw_fsio_id> moved_from;
  /* §4.1, C8 (b):  a writer that closed while its session continued, the
   * shadow it holds one reader count on until that shadow is published or
   * discarded, which removes it */
  std::optional<cls_rgw_fsio_id> kept_reader;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(last_seq, bl);
    encode(chunk_sets, bl);
    encode(moved_from, bl);
    encode(kept_reader, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(last_seq, bl);
    decode(chunk_sets, bl);
    decode(moved_from, bl);
    decode(kept_reader, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_handle_opens> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_handle_opens)

/* user.rgw.fsio.m.<incarnation>:  one gateway incarnation's FSIO opens,
 * by handle (Z4) */
struct cls_rgw_fsio_opens {
  boost::container::flat_map<uint64_t, cls_rgw_fsio_handle_opens> handles;
  /* a presumed-dead incarnation's handles whose counts expiry removed:
   * each one's last_seq, kept until its grace has elapsed, so a resend
   * still in flight is answered already applied (§3, Z22) */
  boost::container::flat_map<uint64_t, uint64_t> seqs;
  /* FSIO_LOCKING_DESIGN.md §9 (H-2, DECISIONS 2026-12-28):  by handle, the
   * sequence number of a reclaiming join whose reply never came and which had
   * not applied when its gateway asked (fsio_keep_seq):  it may land at any
   * time, and must change nothing.  Unlike `seqs`, no later call of the
   * handle's and no pass of the gateway's own ends it, only the end of its
   * incarnation's reclaim window */
  boost::container::flat_map<uint64_t, uint64_t> kept_seqs;
  /* FSIO_LOCKING_DESIGN.md §4:  the newest fsio_lockf the incarnation
   * applied.  Here, not in the lock record, so that a resend is answered
   * already applied whoever claims the record now, or if it has gone */
  uint64_t lockf_seq = 0;
  /* R6's grace, (g-a) (DECISIONS 2026-12-17):  a presumed-dead
   * incarnation's open access, the reader and writer counts another
   * incarnation's expiry took from its handles, summed;  held against new
   * share denies and delegations until its reclaim window's end clears it,
   * so nothing is granted against an open its clients may reclaim.
   * Accepted limit (DECISIONS 2026-12-28, (C6)):  counts, naming no client,
   * so a client's reclaim elsewhere takes nothing off them, and another's
   * deny or delegation may be refused until the window's end though that
   * client has since closed the file */
  uint32_t held_readers = 0;
  uint32_t held_writers = 0;
  /* recovery core 1.3:  the highest of its handles fenced here;  every
   * call naming one at or below it is refused, never handle 0.  0, none;
   * cls_rgw_fsio_expired::EVERY, the whole incarnation.  Set by a reclaim
   * from it while presumed dead (step 3a, DECISIONS 2026-12-24), and by an
   * expiry, an abandon or a fenced finalize clearing it (P7, 2026-12-25;
   * the whole incarnation once it is declared dead, 2026-12-26).  Kept
   * until its reclaim window's end clears it with the held access */
  uint64_t fenced = 0;
  /* recovery core 1.4a (DECISIONS 2026-12-28, "A held open"):  the opens
   * this gateway, alive, holds for reclaim, their client gone elsewhere:  each by
   * the client's reclaim key and the open-owner.  Its counts above are the
   * gateway's, not a client's, and stay as they are;  a reclaim takes the
   * entry, and the gateway drops its own access */
  boost::container::flat_set<std::pair<std::string, std::string>> held_for_reclaim;
  /* and the clients whose delegation it holds so (2026-12-29):  under an open of
   * its own, reclaimed after the client's others, so an entry of its own, which
   * goes with the delegation's row */
  boost::container::flat_set<std::string> held_delegs;

  bool holds_access() const {
    return held_readers || held_writers;
  }
  bool idle() const {
    return handles.empty() && seqs.empty() && !holds_access() && !fenced &&
      held_for_reclaim.empty() && held_delegs.empty() && kept_seqs.empty();
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(handles, bl);
    encode(seqs, bl);
    encode(lockf_seq, bl);
    encode(held_readers, bl);
    encode(held_writers, bl);
    encode(fenced, bl);
    encode(held_for_reclaim, bl);
    encode(held_delegs, bl);
    encode(kept_seqs, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(handles, bl);
    decode(seqs, bl);
    decode(lockf_seq, bl);
    decode(held_readers, bl);
    decode(held_writers, bl);
    decode(fenced, bl);
    decode(held_for_reclaim, bl);
    decode(held_delegs, bl);
    decode(kept_seqs, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_opens> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_opens)

/* user.rgw.fsio.gen, on a record clone f(head, r) */
struct cls_rgw_fsio_gen {
  ceph::buffer::list manifest;
  std::string gc_tag;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(manifest, bl);
    encode(gc_tag, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(manifest, bl);
    decode(gc_tag, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_gen> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_gen)

/* §2.7:  content an instance head's removal or rewrite deferred */
struct cls_rgw_fsio_replaced {
  ceph::buffer::list manifest;         // the replaced RGW_ATTR_MANIFEST, opaque
  std::string gc_tag;                  // tail tag, else the ID tag
  cls_rgw_fsio_id clone;               // the sibling f(instance, r)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(manifest, bl);
    encode(gc_tag, bl);
    encode(clone, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(manifest, bl);
    decode(gc_tag, bl);
    decode(clone, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_replaced> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_replaced)

/* user.rgw.fsio.ocnt:  the instance-head open count (§2.5) */
struct cls_rgw_fsio_ocnt {
  /* handles with FSIO opens bound here (Z4) */
  boost::container::flat_set<cls_rgw_fsio_handle> holders;
  std::vector<cls_rgw_fsio_replaced> deferred;
  bool removed = false;                // the version itself is gone

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(holders, bl);
    encode(deferred, bl);
    encode(removed, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(holders, bl);
    decode(deferred, bl);
    decode(removed, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_ocnt> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_ocnt)

/* the FSIO state index (FSIO_RADOS_DESIGN.md §2.7, §4.3):  omap items of
 * the shard objects fsio_state_index.NNNNNNNNNN in the zone's log pool,
 * the shard chosen by the hash of the target's oid */
enum class cls_rgw_fsio_hint_kind : uint8_t {
  OPEN = 1,       // the handle has opens recorded on the target;  or a rename hold
  PUBLISH  = 2,   // one publish's leftovers on the target
  UNCOMPLETED_PUBLISH = 3,  // a publish handed off, nobody holding it (§4.3, 8j)
  /* an NFSv4 client's open state on the target, by its reclaim key and
   * open-owner:  what its open reclaim is checked against (the locking
   * design's §9, R6, DECISIONS 2026-12-12 (B′)) */
  CLIENT_OPEN = 4,
};

enum class cls_rgw_fsio_hint_target : uint8_t {
  HEAD          = 1,  // a head:  the OLH head, in a versioned bucket
  INSTANCE_HEAD = 2,  // a version's instance head
};

struct cls_rgw_fsio_hint {
  cls_rgw_fsio_hint_kind kind = cls_rgw_fsio_hint_kind::OPEN;
  cls_rgw_fsio_hint_target target = cls_rgw_fsio_hint_target::HEAD;
  rgw_bucket bucket;              // to reach the bucket index and the OLH
  rgw_obj_key key;                // the name;  with its instance, for INSTANCE_HEAD
  uint64_t incarnation = 0;       // whose state it covers
  uint64_t handle = 0;            // which of its handles (Z4)
  std::optional<cls_rgw_fsio_id> r;  // PUBLISH on a HEAD:  the leaf clone;
                                     // UNCOMPLETED_PUBLISH:  the shadow (8j)
  std::string client;             // CLIENT_OPEN:  its client's reclaim key
  std::string owner;              // CLIENT_OPEN:  its open-owner

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(static_cast<uint8_t>(kind), bl);
    encode(static_cast<uint8_t>(target), bl);
    encode(bucket, bl);
    encode(key, bl);
    encode(incarnation, bl);
    encode(handle, bl);
    encode(r, bl);
    encode(client, bl);
    encode(owner, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    uint8_t k, t;
    decode(k, bl);
    decode(t, bl);
    kind = static_cast<cls_rgw_fsio_hint_kind>(k);
    target = static_cast<cls_rgw_fsio_hint_target>(t);
    decode(bucket, bl);
    decode(key, bl);
    decode(incarnation, bl);
    decode(handle, bl);
    decode(r, bl);
    decode(client, bl);
    decode(owner, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_hint> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_hint)

/* R6 (inflight/fsio-r6-close.md §4.2;  DECISIONS 2026-12-19):  a dead
 * incarnation's reclaim window:  from when a live gateway finds it dead,
 * its clients may reclaim what it held, until the window's end drops the
 * rest */
enum class cls_rgw_fsio_window_state : uint8_t {
  OPEN = 1,         // run by a live gateway
  SUCCEEDED = 2,    // made no more (2026-12-29);  the driver's use of it to go
  ENDED = 3,        // its rows dropped, or dropping
};

struct cls_rgw_fsio_window {
  cls_rgw_fsio_window_state state = cls_rgw_fsio_window_state::OPEN;
  uint64_t runner = 0;            // the incarnation running it
  uint32_t max_gen = 0;           // the last lock generation it covers (R4)

  bool operator==(const cls_rgw_fsio_window&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(static_cast<uint8_t>(state), bl);
    encode(runner, bl);
    encode(max_gen, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    uint8_t s;
    decode(s, bl);
    state = static_cast<cls_rgw_fsio_window_state>(s);
    decode(runner, bl);
    decode(max_gen, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_window> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_window)

/* who is declaring an incarnation dead, or has:  a window's runner, or
 * its successor from its start;  and up to which lock generation (R4) */
struct cls_rgw_fsio_declared_by {
  static constexpr uint32_t EVERY = 0xffffffff;
  uint64_t writer = 0;
  uint32_t max_gen = 0;

  bool operator==(const cls_rgw_fsio_declared_by&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(writer, bl);
    encode(max_gen, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(writer, bl);
    decode(max_gen, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_declared_by> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_declared_by)

/* an FSIO incarnation not yet declared dead:  a key's value in fsio.incarnations,
 * its reclaim window with it, so the window is there only while a pass
 * can find it */
struct cls_rgw_fsio_incarnation {
  ceph::real_time started;
  std::string node;               // rgw_fsio_node_id;  empty, none
  uint32_t rearms = 0;            // how often it has rearmed
  std::optional<cls_rgw_fsio_declared_by> declared_by;
  std::optional<cls_rgw_fsio_window> window;
  uint64_t window_ver = 0;        // counts the window's changes, its
                                  // removals too
  uint64_t client = 0;            // its RADOS client:  the id its watches
                                  // and calls carry (recovery core step 2)
  uint64_t successor = 0;         // the first, which restarted its window's
                                  // count (2026-12-29)

  bool operator==(const cls_rgw_fsio_incarnation&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(started, bl);
    encode(node, bl);
    encode(rearms, bl);
    encode(declared_by, bl);
    encode(window, bl);
    encode(window_ver, bl);
    encode(client, bl);
    encode(successor, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(started, bl);
    decode(node, bl);
    decode(rearms, bl);
    decode(declared_by, bl);
    decode(window, bl);
    decode(window_ver, bl);
    decode(client, bl);
    decode(successor, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_incarnation> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_incarnation)

/* a CLIENT_OPEN hint's omap key, the class's and the gateway's alike:
 * the incarnation first (the expirer's prefix reads), then the target's
 * oid, the reclaim key and the open-owner in hex (exact:  no two clients'
 * keys meet) */
inline std::string cls_rgw_fsio_client_open_key(uint64_t incarnation,
						const std::string& oid,
						const std::string& client,
						const std::string& owner)
{
  static constexpr char hex[] = "0123456789abcdef";
  auto put = [](std::string& s, uint64_t v, int digits) {
    for (int i = digits - 1; i >= 0; --i) {
      s += hex[(v >> (4 * i)) & 0xf];
    }
  };
  std::string k;
  k.reserve(64 + oid.size() + 2 * (client.size() + owner.size()));
  put(k, incarnation, 16);
  k += '_';
  put(k, 0, 16);
  k += '_';
  k += std::to_string(static_cast<unsigned>(cls_rgw_fsio_hint_kind::CLIENT_OPEN));
  k += '_';
  k += oid;
  for (const auto* v : {&client, &owner}) {
    k += '_';
    for (const unsigned char c : *v) {
      k += hex[c >> 4];
      k += hex[c & 0xf];
    }
  }
  return k;
}

/* FSIO_RADOS_DESIGN.md §8:  the FSIO part of a manifest-form GC entry,
 * opaque to cls_rgw_gc:  the shadow whose chunks f(anchor, id) and
 * shadow head it collects, over its reserved runs */
struct cls_rgw_fsio_gc_shadow {
  cls_rgw_fsio_id id;
  std::vector<cls_rgw_fsio_run> extent;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(id, bl);
    encode(extent, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(id, bl);
    decode(extent, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_gc_shadow)


/* the recovery core 2.3:  a truncate under way, on the record */
struct cls_rgw_fsio_trunc_intent {
  uint64_t size = 0;		// the new size
  uint64_t n = 0;		// its number:  the truncate count it makes

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(size, bl);
    encode(n, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(size, bl);
    decode(n, bl);
    DECODE_FINISH(bl);
  }
  bool operator==(const cls_rgw_fsio_trunc_intent&) const = default;
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_trunc_intent> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_trunc_intent)

/* the recovery core 2.1:  what the shadow's writes changed, on its
 * shadow head (user.rgw.fsio.rec):  its size and modification time,
 * true for every gateway;  the count of truncates finished, and one under
 * way */
struct cls_rgw_fsio_record {
  /* a transition's result:  done;  the truncate count moved;  a truncate
   * under way, to be finished first.  Only DONE changes anything */
  static constexpr uint8_t DONE = 0, STALE = 1, INTENT = 2;
  uint64_t size = 0;
  ceph::real_time mtime;
  uint64_t tc = 0;
  std::optional<cls_rgw_fsio_trunc_intent> intent;
  /* DECISIONS 2026-12-22, W4 row 3:  the handle that recorded into it, and
   * whether another one has since:  the publish alias holds only for its
   * one recorder (A.6) */
  std::optional<cls_rgw_fsio_handle> recorder;
  bool other_recorders = false;
  void recorded_by(const cls_rgw_fsio_handle& h) {
    if (!recorder) {
      recorder = h;
    } else if (*recorder != h) {
      other_recorders = true;
    }
  }
  bool recorded_only_by(const cls_rgw_fsio_handle& h) const {
    return recorder && *recorder == h && !other_recorders;
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(size, bl);
    encode(mtime, bl);
    encode(tc, bl);
    encode(intent, bl);
    encode(recorder, bl);
    encode(other_recorders, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(size, bl);
    decode(mtime, bl);
    decode(tc, bl);
    decode(intent, bl);
    decode(recorder, bl);
    decode(other_recorders, bl);
    DECODE_FINISH(bl);
  }
  bool operator==(const cls_rgw_fsio_record&) const = default;
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_record> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_record)
