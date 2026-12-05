// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4:  FSIO's message on the control objects, an
 * alternative of a converted_variant beside the cache's, and the reply an
 * FSIO gateway acks a *present* with */

#pragma once

#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "include/buffer.h"
#include "include/encoding.h"
#include "cls/rgw/cls_rgw_fsio_id.h"

namespace ceph { class Formatter; }

/* the content a name shows after a change:  the tail tag of published
 * content, the shadow id of a live session that is the view, or none for
 * a removed or unlinked name (§4.4, rule 7) */
struct rgw_fsio_view_token {
  enum class kind : uint8_t { none = 0, published = 1, session = 2 };
  kind k = kind::none;
  std::string tail_tag;			// published
  cls_rgw_fsio_id shadow;		// session

  auto operator<=>(const rgw_fsio_view_token&) const = default;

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
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_view_token> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_view_token)

/* one object's change:  its handle key, as librgw's fh_key hashes it, and
 * the view after the change;  no token counts as changed */
struct rgw_fsio_change {
  uint64_t bucket_hash = 0;
  uint64_t object_hash = 0;
  uint32_t key_version = 0;		// fh_key's scheme (§3)
  std::optional<rgw_fsio_view_token> token;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(bucket_hash, bl);
    encode(object_hash, bl);
    encode(key_version, bl);
    encode(token, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(bucket_hash, bl);
    decode(object_hash, bl);
    decode(key_version, bl);
    decode(token, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter* f) const;
  static std::list<rgw_fsio_change> generate_test_instances();
};
WRITE_CLASS_ENCODER(rgw_fsio_change)

/* §4.4:  the changes one gateway sends in a window;  with none, a
 * *present*, counted when its sender is an FSIO gateway */
struct rgw_fsio_notify {
  uint64_t origin = 0;			// the sender's incarnation
  bool reliable = false;		// the sender waits for late acks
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

struct RGWCacheNotifyInfo;

namespace rgw::fsio {

/* the control objects' message (§4.4):  the cache's, encoded exactly as
 * before, or FSIO's above the 128 versions converted_variant reserves */
using notify_msg = std::variant<RGWCacheNotifyInfo, rgw_fsio_notify>;

/* FSIO's message, encoded in the envelope */
ceph::buffer::list encode_notify(const rgw_fsio_notify& n);

/* whether a control-object message is FSIO's:  its first byte, the
 * envelope's struct_v, is above the cache's reserved versions;  read
 * without decoding the cache's message */
bool is_fsio_message(const ceph::buffer::list& bl);

/* FSIO's message from the envelope;  throws buffer::error */
rgw_fsio_notify decode_notify(const ceph::buffer::list& bl);

} // namespace rgw::fsio
