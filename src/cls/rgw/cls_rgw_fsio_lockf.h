// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO locking (FSIO_LOCKING_DESIGN.md §3):  the lock record on a head,
 * user.rgw.fsio.lockf.  One xattr holds the coordinator's claim, the
 * client table, and the whole-file table:  delegations and share denies.
 * Byte-range locks join it later (the plan's L3).  CLS-safe:  this header
 * is compiled into cls_rgw, and includes nothing from RGW. */

#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <list>
#include <map>
#include <string>
#include <vector>

#include "include/buffer.h"
#include "include/encoding.h"
#include "rgw/rgw_fsio_lockf.h"

namespace ceph { class Formatter; }

/* §4.2:  the coordinator of record;  a write is fenced on both members,
 * since an epoch may restart once the record goes, and an incarnation
 * never repeats */
struct cls_rgw_fsio_lockf_claim {
  uint64_t incarnation = 0;
  uint64_t epoch = 0;

  auto operator<=>(const cls_rgw_fsio_lockf_claim&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(epoch, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(epoch, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_claim> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_claim)

/* §3:  the record:  the coordinator's claim, and the file's lock table
 * (rgw_fsio_lockf.h, portable;  this is its RADOS stored form).  Present
 * only while the table holds something:  emptied, it goes, its claim with
 * it (§4.2) */
struct cls_rgw_fsio_lockf {
  cls_rgw_fsio_lockf_claim claim;
  /* the newest sequenced write the claim applied:  one not newer is a
   * resend, applied already;  a new claim or epoch starts again */
  uint64_t last_seq = 0;
  rgw::fsio::lock_table table;

  bool empty() const {
    return table.empty();
  }
  bool operator==(const cls_rgw_fsio_lockf&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(claim, bl);
    encode(last_seq, bl);
    encode(table, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(claim, bl);
    decode(last_seq, bl);
    decode(table, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf)

/* §3:  the record's cap, its encoded size:  a write that grows it past
 * this returns -ENOLCK;  one that shrinks it is never refused */
inline constexpr size_t CLS_RGW_FSIO_LOCKF_MAX_BYTES = 64 * 1024;

/* §4:  a coordinator's write:  its claim, and a delta, in a sequenced
 * call (a resend after a lost reply applies nothing twice).  Adds and
 * removes of clients, delegations and denies are idempotent besides;  a
 * removed client row takes its delegations and owners with it, and a
 * client left with neither is dropped */
struct cls_rgw_fsio_lockf_delta {
  /* rows the coordinator chose, each at least the record's next_row;
   * clients and owners are added together, in the order of their rows */
  std::map<uint64_t, rgw::fsio::lock_client> add_clients;
  std::vector<uint64_t> remove_clients;
  std::vector<rgw::fsio::lock_deleg> add_delegs;
  std::vector<rgw::fsio::lock_deleg> remove_delegs;
  std::vector<rgw::fsio::lock_deny> add_denies;
  std::vector<rgw::fsio::lock_deny> remove_denies;
  /* owners at rows the coordinator chose, each at least next_row, of
   * clients in the record;  then the lock ops, in order;  then removals.
   * An owner left holding nothing is dropped */
  std::map<uint64_t, rgw::fsio::lock_owner> add_owners;
  std::vector<rgw::fsio::lock_op> lock_ops;
  std::vector<uint64_t> remove_owners;

  cls_rgw_fsio_lockf_delta() = default;
  /* a lock or delegation call's changes, as planned (rgw_fsio_lockf.h) */
  explicit cls_rgw_fsio_lockf_delta(const rgw::fsio::lock_changes& c)
    : add_clients(c.add_clients), add_delegs(c.add_delegs),
      remove_delegs(c.remove_delegs), add_owners(c.add_owners),
      lock_ops(c.lock_ops), remove_owners(c.remove_owners) {}

  /* nothing added:  done already where there is no record */
  bool only_removes() const {
    return add_clients.empty() && add_delegs.empty() && add_denies.empty() &&
      add_owners.empty() &&
      std::all_of(lock_ops.begin(), lock_ops.end(), [](const auto& o) {
	return o.op == rgw::fsio::lock_op::UNLOCK;
      });
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(add_clients, bl);
    encode(remove_clients, bl);
    encode(add_delegs, bl);
    encode(remove_delegs, bl);
    encode(add_denies, bl);
    encode(remove_denies, bl);
    encode(add_owners, bl);
    encode(lock_ops, bl);
    encode(remove_owners, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(add_clients, bl);
    decode(remove_clients, bl);
    decode(add_delegs, bl);
    decode(remove_delegs, bl);
    decode(add_denies, bl);
    decode(remove_denies, bl);
    decode(add_owners, bl);
    decode(lock_ops, bl);
    decode(remove_owners, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_delta> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_delta)
