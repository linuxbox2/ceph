// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4:  FSIO's message on the control objects, an
 * alternative of a converted_variant beside the cache's, and the reply an
 * FSIO gateway acks a *present* with */

#pragma once

#include <chrono>
#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "include/buffer.h"
#include "include/function2.hpp"
#include "include/encoding.h"
#include "cls/rgw/cls_rgw_fsio_types.h"

namespace ceph { class Formatter; }

/* one object's change:  its handle key, as librgw's fh_key hashes it, and
 * the view after the change;  no token counts as changed */
struct rgw_fsio_change {
  uint64_t bucket_hash = 0;
  uint64_t object_hash = 0;
  uint32_t key_version = 0;		// fh_key's scheme (§3)
  std::optional<cls_rgw_fsio_view_token> token;
  /* an NFS client's call made it:  the receiver recalls the read
   * delegations its mounts granted, as it does not for an S3 write
   * (FSIO_LOCKING_DESIGN.md §6.3) */
  bool nfs = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(bucket_hash, bl);
    encode(object_hash, bl);
    encode(key_version, bl);
    encode(token, bl);
    encode(nfs, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(bucket_hash, bl);
    decode(object_hash, bl);
    decode(key_version, bl);
    decode(token, bl);
    decode(nfs, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_change> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_change)

/* §4.4:  the changes one gateway sends in a window;  with none, a
 * *present*, counted when its sender is an FSIO gateway.  `reliable`
 * makes it a barrier event:  its sender's barrier, which returns once
 * every receiver has acked it, and a receiver acks it only after applying
 * everything that reached it before, in order */
struct rgw_fsio_notify {
  uint64_t origin = 0;			// the sender's incarnation
  bool reliable = false;		// a barrier event (below)
  bool present = false;
  bool counted = false;			// present:  from an FSIO gateway
  std::vector<rgw_fsio_change> changes;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(origin, bl);
    encode(reliable, bl);
    encode(present, bl);
    encode(counted, bl);
    encode(changes, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(origin, bl);
    decode(reliable, bl);
    decode(present, bl);
    decode(counted, bl);
    decode(changes, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_notify> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_notify)

/* the ack an FSIO gateway gives every *present* (Y5):  its incarnation;
 * an S3-only instance acks with the empty reply */
struct rgw_fsio_present_ack {
  uint64_t instance = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(instance, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(instance, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_present_ack> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_present_ack)

/* FSIO_LOCKING_DESIGN.md §4.3:  a message to one gateway's inbox, the
 * object fsio.inbox.<incarnation> it alone watches.  RECALL:  return a
 * delegation, the client's on the object (§7.4) */
struct rgw_fsio_lock_msg {
  static constexpr uint8_t RECALL = 1;
  /* §6.2:  the mandatory locks of the head `key` (its oid) changed;
   * answered once the receiver checks its I/O against them */
  static constexpr uint8_t MANDATORY = 2;
  /* §4 (L5):  a lock on the head `key` (its oid) shrank:  the receiver
   * checks its waiting requests again */
  static constexpr uint8_t WAKE = 3;
  uint8_t type = 0;
  uint64_t origin = 0;			// the sender's incarnation
  std::string bucket;			// the bucket's full name, as fh_key hashes it
  std::string key;			// the object's name
  uint64_t client_id = 0;		// RECALL:  whose delegation
  /* WAKE:  the releasing write's delta, encoded (the driver's
   * cls_rgw_fsio_lockf_delta), so the waiter re-checks without a read;
   * empty, none */
  ceph::buffer::list delta;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(type, bl);
    encode(origin, bl);
    encode(bucket, bl);
    encode(key, bl);
    encode(client_id, bl);
    encode(delta, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(type, bl);
    decode(origin, bl);
    decode(bucket, bl);
    decode(key, bl);
    decode(client_id, bl);
    decode(delta, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_lock_msg> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_lock_msg)

/* the receiver's ack:  0 taken, else a negative errno */
struct rgw_fsio_lock_reply {
  int32_t result = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(result, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(result, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_lock_reply> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_lock_reply)

struct RGWCacheNotifyInfo;

namespace rgw::fsio {

/* the control objects' message (§4.4):  the cache's, encoded exactly as
 * before, or FSIO's above the 128 versions converted_variant reserves */
using notify_msg = std::variant<RGWCacheNotifyInfo, rgw_fsio_notify>;

/* §4.4:  the receiver of other gateways' changes, a librgw process's,
 * which the driver calls from its watch:  it must not block there (the
 * up-calls are queued, never made on librados's watch finisher) */
class Receiver {
public:
  /* a barrier event's ack, which the receiver owns */
  using Ack = fu2::unique_function<void()>;
  virtual ~Receiver() = default;
  /* another gateway's changes, applied in the order they arrive;  a
   * barrier event's `ack` is called once it and everything before it
   * are applied, its up-calls made;  empty for any other message */
  virtual void changes(const rgw_fsio_notify& n, Ack ack) = 0;
  /* this gateway's own changes, for its other mounts (DECISIONS
   * 2026-12-07):  applied in the same order as other gateways', to every
   * mount but `origin_mount` (0:  every mount);  `ack`, when given, once
   * it and everything before it are applied */
  virtual void local(const rgw_fsio_notify& n, uint64_t origin_mount,
		     Ack ack) = 0;
  /* whether cached attributes may be trusted:  not from a lost watch
   * until this gateway's *present* is acked (F12);  trusted again, every
   * handle is invalidated, the changes sent meanwhile being lost (§4.6) */
  virtual void trusted(bool t) = 0;
};

/* FSIO_LOCKING_DESIGN.md §4.3:  what a gateway's inbox delivers to, a
 * librgw process's lock events */
class InboxSink {
public:
  virtual ~InboxSink() = default;
  /* a message, from the incarnation `notifier_id` names;  returns at once,
   * the reply's result:  0 taken, else a negative errno */
  virtual int handle(const rgw_fsio_lock_msg& m, uint64_t notifier_id) = 0;
  /* a MANDATORY:  returns at once too, and calls `reply` with the result
   * when it can be given */
  virtual void handle_mandatory(const rgw_fsio_lock_msg& m,
				fu2::unique_function<void(int)> reply) {
    reply(-EINVAL);
  }
  /* §4 (L5):  the driver's work, run on the sink's thread in order with
   * its events:  a WAKE's;  -ESHUTDOWN when it no longer runs any */
  virtual int run(fu2::unique_function<void()> work) {
    return -ENOTSUP;
  }
  /* `tick` run on the sink's thread every `period`, replacing any before:
   * the waiters' periodic re-check */
  virtual void every(std::chrono::seconds period,
		     fu2::unique_function<void()> tick) {}
};

/* FSIO's message, encoded in the envelope */
ceph::buffer::list encode_notify(const rgw_fsio_notify& n);

/* whether a control-object message is FSIO's:  its first byte, the
 * envelope's struct_v, is above the cache's reserved versions;  read
 * without decoding the cache's message */
bool is_fsio_message(const ceph::buffer::list& bl);

/* FSIO's message from the envelope;  throws buffer::error */
rgw_fsio_notify decode_notify(const ceph::buffer::list& bl);

} // namespace rgw::fsio
