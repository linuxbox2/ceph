// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The fsio_* CLS methods' inputs and replies (FSIO_RADOS_DESIGN.md §2.7,
 * §8).  Each method decodes its input, loads the head's FSIO records,
 * runs the transition in cls_rgw_fsio.cc, stores what changed, applies
 * the effects and encodes its reply.  Every reply has a fixed maximum
 * within osd_max_write_op_reply_len, which FSIO requires at 128 bytes
 * (§2.7 rule 4, W18). */

#pragma once

#include <cstddef>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include "include/encoding.h"
#include "include/rados/cls_traits.hpp"

/* every fsio_* reply's cap:  osd_max_write_op_reply_len as FSIO requires it */
inline constexpr size_t CLS_RGW_FSIO_REPLY_MAX_BYTES = 128;
#include "cls/rgw/cls_rgw_ops.h"
#include "cls/rgw/cls_rgw_fsio_attrs.h"
#include "cls/rgw/cls_rgw_fsio_lockf.h"

/* the claim a versioned publish or finalize carries (§4.2) */
struct cls_rgw_fsio_intent {
  std::string instance;
  std::string token;
  uint64_t now_epoch = 0;        // ignored:  the OSD's is used (§4.2, X31)
  std::string displaced;         // stage 3:  the version step 3a tags (F2)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(instance, bl);
    encode(token, bl);
    encode(now_epoch, bl);
    encode(displaced, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(instance, bl);
    decode(token, bl);
    decode(now_epoch, bl);
    decode(displaced, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_intent> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_intent)

/* fsio_join */
struct cls_rgw_fsio_join_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  bool writer = false;
  uint64_t nonce = 0;
  uint64_t counter_seed = 0;
  cls_rgw_fsio_expired expired;
  std::string instance;          // versioned:  the instance the OLH named
  std::string marker;            // the bucket's, to name a head clone (§2.7)
  std::string identity;          // a writer:  its NFS open's (§3.5, Y16)
  uint8_t create = 0;            // a writer:  cls_rgw_fsio::create_mode (§3.1 step 0)
  bool absent = false;           // with create:  a delete marker is current (§3.1, 8i)
  /* with create:  its own attributes, applied as the name is created,
   * and the gateway's time (A.1, §7) */
  std::optional<cls_rgw_fsio_change> creation;
  ceph::real_time now;
  /* stage 3 (§3.5):  versioned, the lineage tag of the instance joined,
   * which the gateway read with it:  a writer's records before its first
   * write are keyed by it */
  std::optional<std::string> lineage_tag;
  /* §7.5:  a write through the global open:  bypasses DENY_WRITE, not
   * DENY_WRITE_MAND */
  bool bypass_deny_write = false;
  /* §9 (R6):  an open reclaim's client (its reclaim key):  its own
   * delegation, held by an incarnation in `expired`, does not refuse it */
  std::string reclaim_client;
  std::optional<cls_rgw_fsio_open_move> move;	// locking design §9

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    encode(writer, bl);
    encode(nonce, bl);
    encode(counter_seed, bl);
    encode(expired, bl);
    encode(instance, bl);
    encode(marker, bl);
    encode(identity, bl);
    encode(create, bl);
    encode(absent, bl);
    encode(creation, bl);
    encode(now, bl);
    encode(lineage_tag, bl);
    encode(bypass_deny_write, bl);
    encode(reclaim_client, bl);
    encode(move, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    decode(writer, bl);
    decode(nonce, bl);
    decode(counter_seed, bl);
    decode(expired, bl);
    decode(instance, bl);
    decode(marker, bl);
    decode(identity, bl);
    decode(create, bl);
    decode(absent, bl);
    decode(creation, bl);
    decode(now, bl);
    decode(lineage_tag, bl);
    decode(bypass_deny_write, bl);
    decode(reclaim_client, bl);
    decode(move, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_join_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_join_op)

/* fsio_overwrite (§4.6, stage 4):  a write of the session starting at
 * `offset`, after the handle's first;  not sequenced:  its effect is set
 * once (DECISIONS 2026-12-07) */
struct cls_rgw_fsio_overwrite_op {
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_id cs;
  uint64_t offset = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(cs, bl);
    encode(offset, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(cs, bl);
    decode(offset, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_overwrite_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_overwrite_op)

struct cls_rgw_fsio_overwrite_ret {
  bool overwriting = false;      // the session records it overwriting
  uint64_t parent_size = 0;      // the session's parent size

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(overwriting, bl);
    encode(parent_size, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(overwriting, bl);
    decode(parent_size, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_overwrite_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_overwrite_ret)

/* fsio_writer_identity (§3.5, Y16) */
struct cls_rgw_fsio_identity_op {
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_id cs;
  std::string identity;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(cs, bl);
    encode(identity, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(cs, bl);
    decode(identity, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_identity_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_identity_op)

struct cls_rgw_fsio_join_ret {
  cls_rgw_fsio_id bound;
  bool construct = false;
  bool already_applied = false;
  /* §3.1:  what the joining gateway needs, as the join saw it */
  uint8_t state = 0;             // cls_rgw_fsio_cs_state:  the bound chunk set's
  bool others = false;           // another handle bound here (Z4)
  std::optional<cls_rgw_fsio_run> last_run;   // extent's highest run (Y23)
  /* FSIO_LOCKING_DESIGN.md §6:  the head holds a lock record */
  bool lockf = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(bound, bl);
    encode(construct, bl);
    encode(already_applied, bl);
    encode(state, bl);
    encode(others, bl);
    encode(last_run, bl);
    encode(lockf, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(bound, bl);
    decode(construct, bl);
    decode(already_applied, bl);
    decode(state, bl);
    decode(others, bl);
    decode(last_run, bl);
    decode(lockf, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_join_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_join_ret)

/* fsio_construct (§4.1):  a writer's first data write builds its shadow */
struct cls_rgw_fsio_construct_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  cls_rgw_fsio_id cs;            // the chunk set its writer open is bound to
  cls_rgw_fsio_expired expired;
  std::string marker;            // the bucket's, to name a head clone (§2.7)
  /* §4.6:  the data write's caller;  an older caller's is privileged */
  bool privileged = true;
  /* stage 3 (§3.5):  versioned, the lineage tag of the instance the
   * writer joined, which the gateway read with it:  the session's parent
   * lineage tag, which the OLH head cannot read */
  std::optional<std::string> parent_lineage_tag;
  /* stage 4 (§4.6):  the data write's offset, none for a construct
   * without one;  and the published object's size, from the source read
   * the op's guard ties to the head, recorded on a shadow it builds */
  std::optional<uint64_t> offset;
  uint64_t parent_size = 0;
  /* versioned (increment 6):  the joined version's identity as read, and
   * the OLH header's identity_seq read before it:  moved since,
   * ECANCELED */
  std::optional<cls_rgw_fsio_identity> start_identity;
  std::optional<uint64_t> identity_seq;
  ceph::real_time start_mtime;		// the version's mtime as read
  /* the writer holds a write delegation:  it builds from the generation
   * it joined (FSIO_LOCKING_DESIGN.md §6.3) */
  bool delegated = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    encode(cs, bl);
    encode(expired, bl);
    encode(marker, bl);
    encode(privileged, bl);
    encode(parent_lineage_tag, bl);
    encode(offset, bl);
    encode(parent_size, bl);
    encode(start_identity, bl);
    encode(identity_seq, bl);
    encode(start_mtime, bl);
    encode(delegated, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    decode(cs, bl);
    decode(expired, bl);
    decode(marker, bl);
    decode(privileged, bl);
    decode(parent_lineage_tag, bl);
    decode(offset, bl);
    decode(parent_size, bl);
    decode(start_identity, bl);
    decode(identity_seq, bl);
    decode(start_mtime, bl);
    decode(delegated, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_construct_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_construct_op)

struct cls_rgw_fsio_construct_ret {
  cls_rgw_fsio_id bound;         // the shadow the writer open is now bound to
  bool construct = false;        // the caller builds it, then fsio_ready
  bool already_applied = false;
  /* a deferred generation's shadow:  the leaf clone f(head, r) to clone
   * into its shadow head (F5) */
  std::optional<cls_rgw_fsio_id> clone_from;
  uint8_t state = 0;             // cls_rgw_fsio_cs_state:  the shadow's
  bool others = false;
  std::optional<cls_rgw_fsio_run> last_run;
  std::optional<cls_rgw_fsio_id> drained;   // for the caller to send (§3.4)
  bool setid = false;            // the conditional clear has a bit (§4.6)
  bool view_switched = false;    // its session became the view (§4.4)
  /* stage 4:  the session's parent size, and whether it overwrites */
  uint64_t parent_size = 0;
  bool overwriting = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(bound, bl);
    encode(construct, bl);
    encode(already_applied, bl);
    encode(clone_from, bl);
    encode(state, bl);
    encode(others, bl);
    encode(last_run, bl);
    encode(drained, bl);
    encode(setid, bl);
    encode(view_switched, bl);
    encode(parent_size, bl);
    encode(overwriting, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(bound, bl);
    decode(construct, bl);
    decode(already_applied, bl);
    decode(clone_from, bl);
    decode(state, bl);
    decode(others, bl);
    decode(last_run, bl);
    decode(drained, bl);
    decode(setid, bl);
    decode(view_switched, bl);
    decode(parent_size, bl);
    decode(overwriting, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_construct_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_construct_ret)

/* fsio_setattrs (§3.9):  an rgw_file attribute change on an unversioned
 * head, in the head op the gateway's index prepare and complete surround;
 * the op's client mtime is `mtime` too (the OSD applies the op's) */
/* §3.9:  the object an fsio_setattrs call is made on */
enum class cls_rgw_fsio_setattrs_target : uint8_t {
  HEAD,           // an unversioned head, or a null version's (§2.5a)
  INSTANCE_HEAD,  // a version's instance head:  its fields (stage 3)
  OLH_HEAD,       // the OLH head:  a live session's `changes` (stage 3)
};

struct cls_rgw_fsio_setattrs_op {
  std::string expected_id_tag;   // the guard:  the handle's (A.2, A.3)
  std::string id_tag;            // the index prepare's, RGW_ATTR_ID_TAG's
                                 // bytes;  empty on a tracking-only head
  cls_rgw_fsio_change change;
  bool creation = false;         // a create's own setattr:  no chown clear
  ceph::real_time mtime;         // must exceed the head's (step 3)
  /* the gateway's clock, for the time fields it sets (ctime, §4.6, A.4);
   * the head's RADOS mtime is `mtime`, an in-place change's + 1 ns (§2.2) */
  ceph::real_time now;
  /* §4.6, A.8:  the conditional setid clear for the session of this
   * shadow, in place of `change` */
  std::optional<cls_rgw_fsio_id> clear_setid;
  /* RFC 8276, for every user-metadata name the change sets (§7) */
  static constexpr uint8_t XATTR_CREATE = 1, XATTR_REPLACE = 2;
  uint8_t xattr_flags = 0;
  cls_rgw_fsio_setattrs_target target = cls_rgw_fsio_setattrs_target::HEAD;
  /* OLH_HEAD (stage 3, §3.9):  the instance the first call wrote, which
   * the gateway read as current, that call's resulting mtime (the order
   * key) and that version's lineage tag */
  std::string instance;
  ceph::real_time instance_mtime;
  std::optional<std::string> current_lineage_tag;
  /* stage 3:  a displacement tag the gateway found dead, removed by the
   * change instead of waited on (DECISIONS 2026-12-06) */
  std::optional<std::string> stale_tag;

  /* recovery core 1.3 (B6):  the handle whose session the change is
   * part of, the conditional setid clear's;  none, a change no open makes,
   * which no fence refuses (FSIO invariant 16a).  OLH_HEAD:  the change's own
   * handle, whose `attr_changes` entry goes with it */
  std::optional<cls_rgw_fsio_handle> caller;
  /* the incarnation asking, whose own clients' delegations are its to check;
   * another's refuses the change (FSIO_LOCKING_DESIGN.md §6.3, (C3)) */
  uint64_t gateway = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(expected_id_tag, bl);
    encode(id_tag, bl);
    encode(change, bl);
    encode(creation, bl);
    encode(mtime, bl);
    encode(clear_setid, bl);
    encode(xattr_flags, bl);
    encode(now, bl);
    encode(static_cast<uint8_t>(target), bl);
    encode(instance, bl);
    encode(instance_mtime, bl);
    encode(current_lineage_tag, bl);
    encode(stale_tag, bl);
    encode(caller, bl);
    encode(gateway, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(expected_id_tag, bl);
    decode(id_tag, bl);
    decode(change, bl);
    decode(creation, bl);
    decode(mtime, bl);
    decode(clear_setid, bl);
    decode(xattr_flags, bl);
    decode(now, bl);
    uint8_t t;
    decode(t, bl);
    target = static_cast<cls_rgw_fsio_setattrs_target>(t);
    decode(instance, bl);
    decode(instance_mtime, bl);
    decode(current_lineage_tag, bl);
    decode(stale_tag, bl);
    decode(caller, bl);
    decode(gateway, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_setattrs_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_setattrs_op)

/* fixed size:  with CLS_RGW_ERR_FSIO_MTIME, the head's current mtime
 * (a failed write returns its output, PrimaryLogPG.cc:4486-4488) */
struct cls_rgw_fsio_setattrs_ret {
  ceph::real_time mtime;
  /* on success, the view after it, for the invalidation (§4.4) */
  std::optional<cls_rgw_fsio_view_token> token;
  /* OLH_HEAD:  a live session's record took the change;  else the
   * gateway resolves the current version again (§3.9) */
  bool found = true;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(mtime, bl);
    encode(token, bl);
    encode(found, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(mtime, bl);
    decode(token, bl);
    decode(found, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_setattrs_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_setattrs_ret)

/* fsio_s3_setattrs (§3.9, DECISIONS 2026-12-05):  an S3 or Swift in-place
 * attribute writer on a file head in an FSIO bucket, the head's xattrs
 * written as given, guarded on the values the write was computed from */
struct cls_rgw_fsio_s3_setattrs_op {
  /* the guard set (A.1):  each as the op read it, an absent one empty */
  std::map<std::string, ceph::buffer::list> expected;
  std::map<std::string, ceph::buffer::list> set;
  std::set<std::string> remove;
  /* Swift POST (A.2):  the request's user metadata replaces the head's,
   * the S3 Files POSIX metadata exempt */
  bool prefix_replace = false;
  std::string id_tag;            // the index prepare's, RGW_ATTR_ID_TAG's bytes
  /* a logged write moves the mtime strictly (step 3);  an unlogged one
   * (GET's replication status, restore's status) is sent with a zero op
   * mtime and moves none */
  bool log_op = true;
  ceph::real_time mtime;
  /* the guard set's mtime, for a write that depends on it (GET's
   * replication status, which is_sync_completed() compared):  any other
   * fails ECANCELED */
  std::optional<ceph::real_time> expected_mtime;
  /* stage 3:  a displacement tag RGW found dead (DECISIONS 2026-12-06) */
  std::optional<std::string> stale_tag;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(expected, bl);
    encode(set, bl);
    encode(remove, bl);
    encode(prefix_replace, bl);
    encode(id_tag, bl);
    encode(log_op, bl);
    encode(mtime, bl);
    encode(expected_mtime, bl);
    encode(stale_tag, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(expected, bl);
    decode(set, bl);
    decode(remove, bl);
    decode(prefix_replace, bl);
    decode(id_tag, bl);
    decode(log_op, bl);
    decode(mtime, bl);
    decode(expected_mtime, bl);
    decode(stale_tag, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_s3_setattrs_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_s3_setattrs_op)

/* fixed size:  with CLS_RGW_ERR_FSIO_MTIME the head's current mtime;
 * with ENOENT, whether the head is tracking-only (step 5:  the caller
 * cancels its index prepare and returns 404);  on success the view after
 * it, for the invalidation (§4.4) */
struct cls_rgw_fsio_s3_setattrs_ret {
  ceph::real_time mtime;
  bool tracking_only = false;
  std::optional<cls_rgw_fsio_view_token> token;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(mtime, bl);
    encode(tracking_only, bl);
    encode(token, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(mtime, bl);
    decode(tracking_only, bl);
    decode(token, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_s3_setattrs_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_s3_setattrs_ret)

/* fsio_ready's reply:  a deferred generation's parent, drained once its
 * shadow is ready, for the constructor to send (§4.1, F5) */
struct cls_rgw_fsio_ready_ret {
  std::optional<cls_rgw_fsio_id> drained;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(drained, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(drained, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_ready_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_ready_ret)

/* fsio_ready, fsio_extend */
struct cls_rgw_fsio_runs_op {
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_id cs;
  std::vector<cls_rgw_fsio_run> runs;   // ready:  the runs cloned;  extend:  one
  /* ready:  the head's time the constructor took into the record, which
   * the head must still have (2026-12-22, N-7);  zero, none taken */
  ceph::real_time mtime;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(cs, bl);
    encode(runs, bl);
    encode(mtime, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(cs, bl);
    decode(runs, bl);
    decode(mtime, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_runs_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_runs_op)

/* fsio_leave */
struct cls_rgw_fsio_leave_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  cls_rgw_fsio_id cs;
  bool writer = false;
  cls_rgw_fsio_expired expired;
  std::optional<cls_rgw_fsio_intent> intent;
  bool handoff = false;          // a writer's:  its publish handed off (§3.4, 8j)
  bool discard = false;          // a writer's:  its publish refused (§3.4, 8h)
  /* §4.1, C8 (b):  a reader's:  the count its closed writer kept */
  bool kept = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    encode(cs, bl);
    encode(writer, bl);
    encode(expired, bl);
    encode(intent, bl);
    encode(handoff, bl);
    encode(discard, bl);
    encode(kept, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    decode(cs, bl);
    decode(writer, bl);
    decode(expired, bl);
    decode(intent, bl);
    decode(handoff, bl);
    decode(discard, bl);
    decode(kept, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_leave_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_leave_op)

struct cls_rgw_fsio_leave_ret {
  bool already_applied = false;
  bool publishing = false;
  bool abandoned = false;
  uint64_t olh_epoch = 0;
  std::string instance;          // at most OBJ_INSTANCE_LEN, 32 bytes
  std::optional<cls_rgw_fsio_id> drained;
  /* the chunk set it applied to:  a writer's moved since it named it
   * (§3.4, S1 (a)) */
  cls_rgw_fsio_id left;
  /* §4.1, C8 (b):  a writer that was not the last stays bound to the
   * shadow as a reader until its publish */
  bool kept = false;
  bool held = false;		// its incarnation's access held (leave_out's)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(already_applied, bl);
    encode(publishing, bl);
    encode(abandoned, bl);
    encode(olh_epoch, bl);
    encode(instance, bl);
    encode(drained, bl);
    encode(left, bl);
    encode(kept, bl);
    encode(held, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(already_applied, bl);
    decode(publishing, bl);
    decode(abandoned, bl);
    decode(olh_epoch, bl);
    decode(instance, bl);
    decode(drained, bl);
    decode(left, bl);
    decode(kept, bl);
    decode(held, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_leave_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_leave_ret)

/* the recovery core 2.2, 2.3:  on a shadow's shadow head.  fsio_record:
 * the size if it grew, and the time forward by at least `steps`
 * nanoseconds, under the truncate count `tc` the data was sent with.
 * fsio_trunc_begin:  a truncate's intent, to `size`.  fsio_trunc_done:
 * truncate `n` finished, its size set and the count raised;  done already,
 * nothing changes */
struct cls_rgw_fsio_record_op {
  uint64_t tc = 0;
  uint64_t size = 0;
  ceph::real_time mtime;
  uint64_t steps = 1;
  uint64_t n = 0;		// fsio_trunc_done's
  /* the handle sending it, which the record names (W4 row 3);  none, a
   * caller that records as nobody */
  std::optional<cls_rgw_fsio_handle> caller;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(tc, bl);
    encode(size, bl);
    encode(mtime, bl);
    encode(steps, bl);
    encode(n, bl);
    encode(caller, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(tc, bl);
    decode(size, bl);
    decode(mtime, bl);
    decode(steps, bl);
    decode(n, bl);
    decode(caller, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_record_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_record_op)

/* the record after the call;  `result`:  0 done;  STALE, the truncate count
 * moved and nothing changed;  INTENT, a truncate is under way, to be
 * finished first, and nothing changed */
struct cls_rgw_fsio_record_ret {
  static constexpr uint8_t DONE = cls_rgw_fsio_record::DONE;
  static constexpr uint8_t STALE = cls_rgw_fsio_record::STALE;
  static constexpr uint8_t INTENT = cls_rgw_fsio_record::INTENT;
  uint8_t result = DONE;
  cls_rgw_fsio_record record;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(result, bl);
    encode(record, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(result, bl);
    decode(record, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_record_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_record_ret)

/* the recovery core 2.3 [P10]:  on a data object of a shadow:  truncate `n`
 * cuts it to `length`, made if it is not there, emptied but never removed;
 * the object keeps the number, and truncate `n` again, or an older one,
 * changes nothing */
struct cls_rgw_fsio_cut_op {
  uint64_t n = 0;
  uint64_t length = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(n, bl);
    encode(length, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(n, bl);
    decode(length, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_cut_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_cut_op)

/* fsio_truncate (§3.3):  the size and mtime ftruncate() set */
struct cls_rgw_fsio_truncate_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;              // a sequenced call (§2.2, Z22)
  cls_rgw_fsio_id cs;
  uint64_t size = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    encode(cs, bl);
    encode(size, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    decode(cs, bl);
    decode(size, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_truncate_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_truncate_op)

struct cls_rgw_fsio_truncate_ret {
  bool already_applied = false;
  bool view = false;             // §4.4:  the shadow is the name's view

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(already_applied, bl);
    encode(view, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(already_applied, bl);
    decode(view, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_truncate_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_truncate_ret)

/* fsio_rebind */
struct cls_rgw_fsio_rebind_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  cls_rgw_fsio_id from;
  cls_rgw_fsio_id to;
  uint32_t readers = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    encode(from, bl);
    encode(to, bl);
    encode(readers, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    decode(from, bl);
    decode(to, bl);
    decode(readers, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_rebind_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_rebind_op)

/* a reply of flags only:  rebind (already applied), the instance head's
 * open-count calls (drained, removed) */
struct cls_rgw_fsio_flags_ret {
  bool already_applied = false;
  bool drained = false;
  bool removed = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(already_applied, bl);
    encode(drained, bl);
    encode(removed, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(already_applied, bl);
    decode(drained, bl);
    decode(removed, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_flags_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_flags_ret)

/* fsio_forget's reply:  a chunk set the removal let drain (§3.4, §3.6) */
struct cls_rgw_fsio_forget_ret {
  std::optional<cls_rgw_fsio_id> drained;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(drained, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(drained, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_forget_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_forget_ret)

/* fsio_ocnt_add's reply:  on a version that is gone, nothing added, and
 * whether the count holds the caller's handle (§3, §4.3) */
struct cls_rgw_fsio_ocnt_add_ret {
  bool gone = false;
  bool held = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(gone, bl);
    encode(held, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(gone, bl);
    decode(held, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_ocnt_add_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_ocnt_add_ret)

/* fsio_rebind's reply */
struct cls_rgw_fsio_rebind_ret {
  bool already_applied = false;
  std::optional<cls_rgw_fsio_id> drained;   // a retired chunk set it emptied

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(already_applied, bl);
    encode(drained, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(already_applied, bl);
    decode(drained, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_rebind_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_rebind_ret)

/* fsio_rejoin (§4.7 rule 6):  a write open before its first write, and
 * its readers, to what a writer's join binds now */
struct cls_rgw_fsio_rejoin_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  cls_rgw_fsio_id cs;            // the chunk set its writer open is bound to
  cls_rgw_fsio_id rcs;           // its readers'
  uint32_t readers = 0;
  cls_rgw_fsio_expired expired;
  std::string instance;          // versioned:  the version the OLH names
  std::optional<std::string> lineage_tag;   // stage 3:  as the join op's

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    encode(cs, bl);
    encode(rcs, bl);
    encode(readers, bl);
    encode(expired, bl);
    encode(instance, bl);
    encode(lineage_tag, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    decode(cs, bl);
    decode(rcs, bl);
    decode(readers, bl);
    decode(expired, bl);
    decode(instance, bl);
    decode(lineage_tag, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_rejoin_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_rejoin_op)

/* fsio_rejoin's reply:  as a join's, and what the move emptied */
struct cls_rgw_fsio_rejoin_ret {
  cls_rgw_fsio_id bound;
  bool already_applied = false;
  uint8_t state = 0;             // cls_rgw_fsio_cs_state:  the bound chunk set's
  bool others = false;           // another handle bound here (Z4)
  std::optional<cls_rgw_fsio_run> last_run;   // extent's highest run (Y23)
  std::optional<cls_rgw_fsio_id> drained;     // a chunk set it emptied (§3.4)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(bound, bl);
    encode(already_applied, bl);
    encode(state, bl);
    encode(others, bl);
    encode(last_run, bl);
    encode(drained, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(bound, bl);
    decode(already_applied, bl);
    decode(state, bl);
    decode(others, bl);
    decode(last_run, bl);
    decode(drained, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_rejoin_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_rejoin_ret)

/* fsio_publish_release, fsio_forget:  a handle and a chunk set */
struct cls_rgw_fsio_cs_op {
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_id cs;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(cs, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(cs, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_cs_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_cs_op)

/* fsio_retarget (stage 3, §4.2, G2):  the version a versioned publish now
 * displaces, recorded before the publish tags it */
struct cls_rgw_fsio_retarget_op {
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_id cs;
  std::string displaced;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(cs, bl);
    encode(displaced, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(cs, bl);
    decode(displaced, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_retarget_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_retarget_op)

/* fsio_fenced_finalize */
struct cls_rgw_fsio_finalize_op {
  cls_rgw_fsio_handle finalizer;
  cls_rgw_fsio_id from;
  cls_rgw_fsio_expired expired;
  std::optional<cls_rgw_fsio_intent> intent;
  std::string aborted;           // the claim the caller aborted (§3.7, V1)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(finalizer, bl);
    encode(from, bl);
    encode(expired, bl);
    encode(intent, bl);
    encode(aborted, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(finalizer, bl);
    decode(from, bl);
    decode(expired, bl);
    decode(intent, bl);
    decode(aborted, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_finalize_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_finalize_op)

struct cls_rgw_fsio_finalize_ret {
  cls_rgw_fsio_id to;
  bool carried = false;          // live writers were carried over to it:  an
                                 // intent the call named is not recorded

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(to, bl);
    encode(carried, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(to, bl);
    decode(carried, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_finalize_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_finalize_ret)

/* fsio_expire */
struct cls_rgw_fsio_expire_op {
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_expired expired;
  std::optional<cls_rgw_fsio_id> clear;   // an abandoned construction (§3.8)
  std::optional<cls_rgw_fsio_id> uncompleted;  // an uncompleted publish to take (§3.8, 8j)
  std::optional<cls_rgw_fsio_intent> intent;   // with it, versioned:  the claim
  /* R6's grace, (g-a):  the reclaim window of each incarnation in
   * `expired` has ended:  its held open access is cleared, and no open
   * expired */
  bool end = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(expired, bl);
    encode(clear, bl);
    encode(uncompleted, bl);
    encode(intent, bl);
    encode(end, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(expired, bl);
    decode(clear, bl);
    decode(uncompleted, bl);
    decode(intent, bl);
    decode(end, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_expire_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_expire_op)

/* §3.8, Y20:  two flags, never the chunk sets, which the expirer reads
 * from the header */
struct cls_rgw_fsio_expire_ret {
  bool drained = false;          // a chunk set drained:  send and forget
  bool finalize = false;         // a shadow needs a fenced finalize

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(drained, bl);
    encode(finalize, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(drained, bl);
    decode(finalize, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_expire_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_expire_ret)

/* fsio_drop_seqs */
struct cls_rgw_fsio_drop_seqs_op {
  uint64_t incarnation = 0;
  uint64_t last_handle = cls_rgw_fsio_expired::EVERY;	// the last of its meant

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(last_handle, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(last_handle, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_drop_seqs_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_drop_seqs_op)

/* fsio_hold_for_reclaim (recovery core 1.4a, step 4;  DECISIONS 2026-12-28, "A held
 * open"):  the caller's gateway, alive, lists its open for `client`, by its
 * open-owner, as held for reclaim, or, its client's time over, takes it off */
struct cls_rgw_fsio_hold_for_reclaim_op {
  cls_rgw_fsio_handle caller;
  std::string client;
  std::string owner;
  bool add = true;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(client, bl);
    encode(owner, bl);
    encode(add, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(client, bl);
    decode(owner, bl);
    decode(add, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_hold_for_reclaim_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_hold_for_reclaim_op)

/* fsio_finalize_done (design §3.7, §4.3a 1.6a, 2026-12-29):  every chunk of
 * `to` is cloned, and a truncate under way finished.  With a live writer
 * carried over, `to` is ready, and its last writer's close publishes it;
 * none left, the finalizer is to publish it.  `timed_out`, only that what
 * waits on the finalize is to be answered with an error */
struct cls_rgw_fsio_finalize_done_op {
  cls_rgw_fsio_handle finalizer;
  cls_rgw_fsio_id to;
  bool timed_out = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(finalizer, bl);
    encode(to, bl);
    encode(timed_out, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(finalizer, bl);
    decode(to, bl);
    decode(timed_out, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_finalize_done_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_finalize_done_op)

struct cls_rgw_fsio_finalize_done_ret {
  bool publish = false;
  std::optional<cls_rgw_fsio_id> drained;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(publish, bl);
    encode(drained, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(publish, bl);
    decode(drained, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_finalize_done_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_finalize_done_ret)

/* fsio_keep_seq (locking design §9, H-2):  the caller's reclaiming join `seq`
 * was never answered:  whether it applied, in cls_rgw_fsio_flags_ret, and if
 * not, it changes nothing whenever it lands */
struct cls_rgw_fsio_keep_seq_op {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(caller, bl);
    encode(seq, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(caller, bl);
    decode(seq, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_keep_seq_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_keep_seq_op)

/* the instance head's open count:  fsio_ocnt_add, fsio_ocnt_remove,
 * fsio_ocnt_expire, fsio_ocnt_forget (§2.5) */
struct cls_rgw_fsio_ocnt_op {
  cls_rgw_fsio_handle holder;    // add, remove
  cls_rgw_fsio_expired expired;    // expire
  std::vector<cls_rgw_fsio_id> sent;	// forget:  the deferred entries sent

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(holder, bl);
    encode(expired, bl);
    encode(sent, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(holder, bl);
    decode(expired, bl);
    decode(sent, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_ocnt_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_ocnt_op)

/* fsio_remove_version */
struct cls_rgw_fsio_remove_version_op {
  cls_rgw_fsio_id r;
  std::string marker;            // to name the leaf clone (§2.7)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(r, bl);
    encode(marker, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(r, bl);
    decode(marker, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_remove_version_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_remove_version_op)

struct cls_rgw_fsio_remove_version_ret {
  bool keep_tail = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(keep_tail, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(keep_tail, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_remove_version_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_remove_version_ret)

/* fsio_replace_head:  replaces cls_rgw_remove_obj wherever RGW replaces
 * a head in an FSIO-enabled bucket (design §3), in RGW's own compound op */
struct cls_rgw_fsio_replace_op {
  uint8_t mode = 0;              // cls_rgw_fsio::replace_mode
  cls_rgw_fsio_id r;             // the leaf clone's id, drawn by the caller
  std::string expected_id_tag;   // delete:  the ID tag the caller read (Z7)
  /* publish:  the publisher;  the holds:  the renamer;  an unlink, or a
   * supersede with `nfs`:  the gateway asking */
  cls_rgw_fsio_handle caller;
  cls_rgw_fsio_id shadow;        // publish
  bool versioned = false;        // publish:  the standalone call on the OLH
  bool complete = false;         // versioned publish:  for a dead publisher
  cls_rgw_fsio_expired expired;    // with complete
  std::list<std::string> keep_attr_prefixes;  // as cls_rgw_remove_obj's
  std::string marker;            // the bucket's, to name the leaf clone (§2.7)
  bool keep_tail = false;        // supersede:  the new object reuses the tail (Y2)
  ceph::buffer::list tags;       // not read:  a publish keeps the
                                 // parent object's tags (§3.5, A.1)
  /* unversioned publish:  the tags the publisher evaluated policy with;
   * ECANCELED if the publish would keep others (§3.5, C1) */
  std::optional<ceph::buffer::list> expected_tags;
  /* unversioned publish:  the published ACL's owner, and its time, the
   * gateway's (§3.5, §4.6, A.4) */
  std::string owner;
  ceph::real_time now;
  /* unversioned publish:  the session's last data write, its record's
   * time (the recovery core 2.1);  none, nothing written */
  std::optional<ceph::real_time> last_write;
  /* unlink:  a rename's, whose hold it requires (P-7) */
  std::optional<cls_rgw_fsio_handle> renamer;
  bool nfs = false;              // supersede:  an NFS rename's over the name

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(mode, bl);
    encode(r, bl);
    encode(expected_id_tag, bl);
    encode(caller, bl);
    encode(shadow, bl);
    encode(versioned, bl);
    encode(complete, bl);
    encode(expired, bl);
    encode(keep_attr_prefixes, bl);
    encode(marker, bl);
    encode(keep_tail, bl);
    encode(tags, bl);
    encode(expected_tags, bl);
    encode(owner, bl);
    encode(now, bl);
    encode(last_write, bl);
    encode(renamer, bl);
    encode(nfs, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(mode, bl);
    decode(r, bl);
    decode(expected_id_tag, bl);
    decode(caller, bl);
    decode(shadow, bl);
    decode(versioned, bl);
    decode(complete, bl);
    decode(expired, bl);
    decode(keep_attr_prefixes, bl);
    decode(marker, bl);
    decode(keep_tail, bl);
    decode(tags, bl);
    decode(expected_tags, bl);
    decode(owner, bl);
    decode(now, bl);
    decode(last_write, bl);
    decode(renamer, bl);
    decode(nfs, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_replace_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_replace_op)

struct cls_rgw_fsio_replace_ret {
  bool keep_tail = false;        // else the caller collects the replaced chain
  bool born_drained = false;     // publish:  the replaced content named only by the hint
  std::optional<cls_rgw_fsio_id> drained;
  /* the view after it, for the invalidation (§4.4):  a session still the
   * view, or none for a removal;  a supersede or a publish leaving the new
   * object the view carries none here, its tail tag being the writer's */
  std::optional<cls_rgw_fsio_view_token> token;
  /* a publish (A.5):  the head's RADOS mtime before it */
  ceph::real_time prior_mtime;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(keep_tail, bl);
    encode(born_drained, bl);
    encode(drained, bl);
    encode(token, bl);
    encode(prior_mtime, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(keep_tail, bl);
    decode(born_drained, bl);
    decode(drained, bl);
    decode(token, bl);
    decode(prior_mtime, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_replace_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_replace_ret)

/* a key of fsio.incarnations:  the incarnation, then its live lock
 * generation (0 until R4) */
inline std::string cls_rgw_fsio_incarnation_key(uint64_t incarnation,
						uint32_t generation = 0)
{
  return fmt::format("{:016x}_{:08x}", incarnation, generation);
}

/* fsio_inc_*:  a change to one key of fsio.incarnations, made only if the
 * key is still as the caller read it (R6, §4.2) */
struct cls_rgw_fsio_inc_op {
  uint64_t incarnation = 0;      // the key
  uint32_t generation = 0;
  uint64_t actor = 0;            // who makes the change
  uint32_t rearms = 0;           // open, end, remove:  as read
  uint64_t window_ver = 0;       // adopt, end, remove:  as read
  uint32_t max_gen = 0;          // open:  the last generation it covers

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(generation, bl);
    encode(actor, bl);
    encode(rearms, bl);
    encode(window_ver, bl);
    encode(max_gen, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(generation, bl);
    decode(actor, bl);
    decode(rearms, bl);
    decode(window_ver, bl);
    decode(max_gen, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_inc_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_inc_op)

/* the key as the change leaves it */
struct cls_rgw_fsio_inc_ret {
  uint32_t rearms = 0;
  uint64_t window_ver = 0;
  std::optional<cls_rgw_fsio_declared_by> declared_by;
  bool key_removed = false;      // remove:  not only the window

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(rearms, bl);
    encode(window_ver, bl);
    encode(declared_by, bl);
    encode(key_removed, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(rearms, bl);
    decode(window_ver, bl);
    decode(declared_by, bl);
    decode(key_removed, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_inc_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_inc_ret)

/* fsio_inc_add (recovery core step 2;  DECISIONS 2026-12-23):  a new
 * incarnation's key.  Its id is the next number of the sequence kept in
 * fsio.incarnations' omap header, started at `seed` when there is none,
 * an arbitrary point, so a remade object does not reissue old ids;  none
 * is used twice, and 0 never */
struct cls_rgw_fsio_inc_add_op {
  cls_rgw_fsio_incarnation rec;
  uint64_t seed = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(rec, bl);
    encode(seed, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(rec, bl);
    decode(seed, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_inc_add_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_inc_add_op)

struct cls_rgw_fsio_inc_add_ret {
  uint64_t incarnation = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_inc_add_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_inc_add_ret)

/* fsio_state_index_add, fsio_state_index_remove:  the hint and its target's
 * oid;  the class builds the omap key from both,
 * {incarnation:016x}_{handle:016x}_{kind}_{target oid}[_{r}] (§2.7) */
struct cls_rgw_fsio_hint_op {
  cls_rgw_fsio_hint hint;
  std::string oid;
  /* a removal:  -ENOENT if the hint is absent (an open reclaim's guarded
   * retire, R6), where a release succeeds */
  bool must_exist = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(hint, bl);
    encode(oid, bl);
    encode(must_exist, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(hint, bl);
    decode(oid, bl);
    decode(must_exist, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_hint_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_hint_op)

/* fsio_state_index_list:  a shard's hints after `marker`, at most `max`,
 * those naming `bucket` or held by `incarnation` when given */
struct cls_rgw_fsio_hint_list_op {
  std::string marker;
  uint32_t max = 0;
  std::optional<rgw_bucket> bucket;
  std::optional<uint64_t> incarnation;
  bool uncompleted = false;      // the uncompleted-publish hints instead (§4.3, 8j)

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(marker, bl);
    encode(max, bl);
    encode(bucket, bl);
    encode(incarnation, bl);
    encode(uncompleted, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(marker, bl);
    decode(max, bl);
    decode(bucket, bl);
    decode(incarnation, bl);
    decode(uncompleted, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_hint_list_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_hint_list_op)

/* the next call starts after `marker`, the last key the class read:  with
 * a filter, a call may read past many hints and return few or none */
struct cls_rgw_fsio_hint_list_ret {
  std::vector<cls_rgw_fsio_hint> hints;
  std::string marker;
  bool truncated = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(hints, bl);
    encode(marker, bl);
    encode(truncated, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(hints, bl);
    decode(marker, bl);
    decode(truncated, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_hint_list_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_hint_list_ret)

/* fsio_stat (§4.7 rules 13, 15;  Z3):  the view GETATTR shows of a name
 * when it is FSIO's:  `view` NONE is the S3 object path's, with the
 * current shadow's size and time when `cs` names it;  otherwise
 * the head's xattrs as the view's attributes would leave them (the
 * session's live attributes, Z3), the session's size and last write,
 * and the head's RADOS mtime */
struct cls_rgw_fsio_stat_op {
  std::optional<cls_rgw_fsio_id> session;	// the caller's own
  bool versioned = false;
  bool xattrs = false;		// the head's xattrs over the S3 object too

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(session, bl);
    encode(versioned, bl);
    encode(xattrs, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(session, bl);
    decode(versioned, bl);
    decode(xattrs, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_stat_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_stat_op)

struct cls_rgw_fsio_stat_ret {
  uint8_t view = 0;			// cls_rgw_fsio::stat_view_kind
  bool data_written = false;
  bool live = false;
  ceph::real_time head_mtime;
  std::string id_tag;			// the head's:  none on a tracking-only one
  std::string tail_tag;
  std::map<std::string, ceph::buffer::list> xattrs;	// no FSIO records
  /* stage 4 (§4.6):  the current overwrite, read with the attributes */
  std::optional<cls_rgw_fsio_overwrite> overwrite;
  /* the recovery core 2.5:  the shadow whose record holds the size and
   * time, and the version it was built from (versioned);  none, the
   * object's own */
  std::optional<cls_rgw_fsio_id> cs;
  std::string base;
  /* the client with a write delegation, by its gateway's incarnation (0 none)
   * and its id there:  asked for what it has written (FSIO_LOCKING_DESIGN.md
   * §6.3, (C8)) */
  uint64_t deleg_incarnation = 0;
  uint64_t deleg_client = 0;
  bool deleg_held = false;		// for reclaim:  nobody to ask

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(view, bl);
    encode(data_written, bl);
    encode(live, bl);
    encode(head_mtime, bl);
    encode(id_tag, bl);
    encode(tail_tag, bl);
    encode(xattrs, bl);
    encode(overwrite, bl);
    encode(cs, bl);
    encode(base, bl);
    encode(deleg_incarnation, bl);
    encode(deleg_client, bl);
    encode(deleg_held, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(view, bl);
    decode(data_written, bl);
    decode(live, bl);
    decode(head_mtime, bl);
    decode(id_tag, bl);
    decode(tail_tag, bl);
    decode(xattrs, bl);
    decode(overwrite, bl);
    decode(cs, bl);
    decode(base, bl);
    decode(deleg_incarnation, bl);
    decode(deleg_client, bl);
    decode(deleg_held, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_stat_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_stat_ret)

/* fsio_lockf (FSIO_LOCKING_DESIGN.md §4):  a gateway's write of the lock
 * record:  a delta to its own clients' rows (semantic writes, DECISIONS
 * 2026-12-10:  no version condition) */
struct cls_rgw_fsio_lockf_op {
  uint64_t incarnation = 0;      // the caller, origin-checked
  cls_rgw_fsio_lockf_delta delta;
  int8_t waiting = 0;            // the caller enters the record's waiting
                                 // set (1), leaves it (-1), or neither
  /* with waiting 1:  every request it leaves waiting that another
   * incarnation's lock blocks, each of which that lock must still block */
  std::vector<cls_rgw_fsio_lockf_queue> queue;
  std::string marker;            // the bucket's, for the head's effects
  uint64_t seq = 0;              // a sequenced call, the caller's:  one not
                                 // newer than its last applied is a resend
  /* §9 (R1):  incarnations the caller presumes dead:  the delta may remove
   * their rows, and they leave the waiting set */
  boost::container::flat_set<uint64_t> expired;
  /* (k1), R4:  deltas applied first, in order, each against the table the
   * ones before it left:  the caller's unapplied releases (failed writes'
   * removals and unlocks, oldest first);  `delta`, the call's own, last.
   * A refused grant applies none of them ((f1)) */
  std::vector<cls_rgw_fsio_lockf_delta> earlier;
  /* R6's grace, (g-a):  the dead incarnations whose client the call is a
   * reclaim of:  the deny or delegation `delta` adds is one it held there,
   * beside that incarnation's opens, so their held access does not
   * conflict with it.  Not `expired`, which any write may name */
  boost::container::flat_set<uint64_t> reclaims_from;
  /* recovery core 1.3 (B6):  the caller's handles whose requests the call
   * carries, `delta`'s and `earlier`'s;  one fenced, a call that adds lock
   * state returns FENCED, nothing applied */
  boost::container::flat_set<uint64_t> handles;
  /* §9 (2026-12-29):  live gateways that hold for reclaim the state of the NLM
   * client whose reclaim this is:  `delta` unlocks there what it locks here;
   * no longer held, ESTALE */
  boost::container::flat_set<uint64_t> held_from;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(delta, bl);
    encode(waiting, bl);
    encode(queue, bl);
    encode(marker, bl);
    encode(seq, bl);
    encode(expired, bl);
    encode(earlier, bl);
    encode(reclaims_from, bl);
    encode(handles, bl);
    encode(held_from, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(delta, bl);
    decode(waiting, bl);
    decode(queue, bl);
    decode(marker, bl);
    decode(seq, bl);
    decode(expired, bl);
    decode(earlier, bl);
    decode(reclaims_from, bl);
    decode(handles, bl);
    decode(held_from, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_op)

struct cls_rgw_fsio_lockf_ret {
  bool present = false;          // the record remains
  cls_rgw_fsio_lockf_version version;  // its version, if present
  bool already_applied = false;  // a resend:  nothing changed
  /* a grant another owner's lock conflicts with:  nothing applied, the
   * call not counted (a resend is judged again);  one such lock */
  bool refused = false;
  std::optional<rgw::fsio::lock_conflict> conflict;
  /* the waiting set as the write found it:  whom a shrinking write wakes;
   * too large for the reply, none and `waiting_overflow` */
  rgw::fsio::lock_set<uint64_t> waiting;
  bool waiting_overflow = false;
  /* a write granting a mandatory lock (§6.2):  the other incarnations with
   * the file open as it applied, OPEN_READER and OPEN_WRITER bits, whom the
   * grant is confirmed by;  too large for the reply, none and
   * `opens_overflow`, and the caller reads them -- as it does after a
   * resend, answered already applied before they are listed */
  static constexpr uint8_t OPEN_READER = CLS_RGW_FSIO_OPEN_READER;
  static constexpr uint8_t OPEN_WRITER = CLS_RGW_FSIO_OPEN_WRITER;
  rgw::fsio::lock_map<uint64_t, uint8_t> opens;
  bool opens_overflow = false;
  /* and a fenced finalize under way (§3.7):  the dead writers it removed
   * are not among them, and may write until their chunks are fenced */
  bool finalizing = false;
  /* whether the caller's record remains:  an open here, or an NLM lock
   * (§4.5, N1).  Not, and its open hint may go */
  bool held = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(present, bl);
    encode(version, bl);
    encode(already_applied, bl);
    encode(refused, bl);
    encode(conflict, bl);
    encode(waiting, bl);
    encode(waiting_overflow, bl);
    encode(opens, bl);
    encode(opens_overflow, bl);
    encode(finalizing, bl);
    encode(held, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(present, bl);
    decode(version, bl);
    decode(already_applied, bl);
    decode(refused, bl);
    decode(conflict, bl);
    decode(waiting, bl);
    decode(waiting_overflow, bl);
    decode(opens, bl);
    decode(opens_overflow, bl);
    decode(finalizing, bl);
    decode(held, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_ret)

/* fsio_olh_clear (design §2.2, DECISIONS 2026-12-08):  clear_olh()'s and
 * olh_cancel_modification()'s remove of an OLH head in a bucket FSIO
 * serves:  their guards, then the head removed, or, holding FSIO state,
 * stripped to tracking-only */
struct cls_rgw_fsio_olh_clear_op {
  std::string olh_tag;             // RGW_ATTR_OLH_ID_TAG, as read
  /* clear_olh()'s RGW_ATTR_OLH_VER;  none:  olh_cancel_modification()'s
   * guard, an empty RGW_ATTR_OLH_INFO */
  std::optional<uint64_t> olh_ver;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(olh_tag, bl);
    encode(olh_ver, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(olh_tag, bl);
    decode(olh_ver, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_olh_clear_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_olh_clear_op)

/* fsio_rename_check (inflight/fsio-rename.md V-3):  appended to a
 * versioned rename's delete-marker init-modification on the OLH head:
 * CLS_RGW_ERR_FSIO_CONFLICT unless the rename hold names `renamer`;
 * changes nothing */
struct cls_rgw_fsio_rename_check_op {
  cls_rgw_fsio_handle renamer;
  /* not a rename's own:  the gateway of an NFS remove, or a rename over the
   * name, which another gateway's client's delegation refuses
   * (FSIO_LOCKING_DESIGN.md §6.3, (C9)) */
  uint64_t gateway = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(renamer, bl);
    encode(gateway, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(renamer, bl);
    decode(gateway, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_rename_check_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_rename_check_op)

struct cls_rgw_fsio_olh_clear_ret {
  bool stripped = false;           // kept as a tracking-only head

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(stripped, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(stripped, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_olh_clear_ret> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_olh_clear_ret)

namespace cls::rgw::method {
constexpr auto fsio_join = ClsMethod<RdWrTag, ClassId>("fsio_join");
constexpr auto fsio_construct = ClsMethod<RdWrTag, ClassId>("fsio_construct");
constexpr auto fsio_setattrs = ClsMethod<RdWrTag, ClassId>("fsio_setattrs");
constexpr auto fsio_s3_setattrs =
  ClsMethod<RdWrTag, ClassId>("fsio_s3_setattrs");
constexpr auto fsio_ready = ClsMethod<RdWrTag, ClassId>("fsio_ready");
constexpr auto fsio_extend = ClsMethod<RdWrTag, ClassId>("fsio_extend");
constexpr auto fsio_truncate = ClsMethod<RdWrTag, ClassId>("fsio_truncate");
constexpr auto fsio_leave = ClsMethod<RdWrTag, ClassId>("fsio_leave");
constexpr auto fsio_rebind = ClsMethod<RdWrTag, ClassId>("fsio_rebind");
constexpr auto fsio_rejoin = ClsMethod<RdWrTag, ClassId>("fsio_rejoin");
constexpr auto fsio_publish_release =
  ClsMethod<RdWrTag, ClassId>("fsio_publish_release");
constexpr auto fsio_retarget = ClsMethod<RdWrTag, ClassId>("fsio_retarget");
constexpr auto fsio_fenced_finalize =
  ClsMethod<RdWrTag, ClassId>("fsio_fenced_finalize");
constexpr auto fsio_expire = ClsMethod<RdWrTag, ClassId>("fsio_expire");
constexpr auto fsio_forget = ClsMethod<RdWrTag, ClassId>("fsio_forget");
constexpr auto fsio_drop_seqs = ClsMethod<RdWrTag, ClassId>("fsio_drop_seqs");
constexpr auto fsio_writer_identity =
  ClsMethod<RdWrTag, ClassId>("fsio_writer_identity");
constexpr auto fsio_overwrite = ClsMethod<RdWrTag, ClassId>("fsio_overwrite");
constexpr auto fsio_ocnt_add = ClsMethod<RdWrTag, ClassId>("fsio_ocnt_add");
constexpr auto fsio_ocnt_remove = ClsMethod<RdWrTag, ClassId>("fsio_ocnt_remove");
constexpr auto fsio_ocnt_expire = ClsMethod<RdWrTag, ClassId>("fsio_ocnt_expire");
constexpr auto fsio_ocnt_forget = ClsMethod<RdWrTag, ClassId>("fsio_ocnt_forget");
constexpr auto fsio_remove_version =
  ClsMethod<RdWrTag, ClassId>("fsio_remove_version");
constexpr auto fsio_replace_head =
  ClsMethod<RdWrTag, ClassId>("fsio_replace_head");
constexpr auto fsio_state_index_add =
  ClsMethod<RdWrTag, ClassId>("fsio_state_index_add");
constexpr auto fsio_state_index_remove =
  ClsMethod<RdWrTag, ClassId>("fsio_state_index_remove");
constexpr auto fsio_state_index_list =
  ClsMethod<RdTag, ClassId>("fsio_state_index_list");
constexpr auto fsio_inc_add = ClsMethod<RdWrTag, ClassId>("fsio_inc_add");
constexpr auto fsio_hold_for_reclaim = ClsMethod<RdWrTag, ClassId>("fsio_hold_for_reclaim");
constexpr auto fsio_finalize_done = ClsMethod<RdWrTag, ClassId>("fsio_finalize_done");
constexpr auto fsio_keep_seq = ClsMethod<RdWrTag, ClassId>("fsio_keep_seq");
constexpr auto fsio_inc_open = ClsMethod<RdWrTag, ClassId>("fsio_inc_open");
constexpr auto fsio_inc_succeed =
  ClsMethod<RdWrTag, ClassId>("fsio_inc_succeed");
constexpr auto fsio_inc_adopt = ClsMethod<RdWrTag, ClassId>("fsio_inc_adopt");
constexpr auto fsio_inc_end = ClsMethod<RdWrTag, ClassId>("fsio_inc_end");
constexpr auto fsio_inc_remove = ClsMethod<RdWrTag, ClassId>("fsio_inc_remove");
constexpr auto fsio_inc_rearm = ClsMethod<RdWrTag, ClassId>("fsio_inc_rearm");
constexpr auto fsio_stat = ClsMethod<RdTag, ClassId>("fsio_stat");
constexpr auto fsio_lockf = ClsMethod<RdWrTag, ClassId>("fsio_lockf");
constexpr auto fsio_olh_clear = ClsMethod<RdWrTag, ClassId>("fsio_olh_clear");
constexpr auto fsio_rename_check =
  ClsMethod<RdTag, ClassId>("fsio_rename_check");
constexpr auto fsio_record = ClsMethod<RdWrTag, ClassId>("fsio_record");
constexpr auto fsio_trunc_begin =
  ClsMethod<RdWrTag, ClassId>("fsio_trunc_begin");
constexpr auto fsio_trunc_done = ClsMethod<RdWrTag, ClassId>("fsio_trunc_done");
constexpr auto fsio_cut = ClsMethod<RdWrTag, ClassId>("fsio_cut");
}
