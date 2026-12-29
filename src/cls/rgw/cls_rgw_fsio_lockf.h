// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO locking (FSIO_LOCKING_DESIGN.md §3):  the lock record on a head,
 * user.rgw.fsio.lockf.  One xattr holds the coordinator's claim, the
 * client table, and the whole-file table:  delegations and share denies.
 * Byte-range locks join it later (the plan's L3).  CLS-safe:  this header
 * is compiled into cls_rgw, and includes nothing from RGW. */

#pragma once

#include <compare>
#include <cstdint>
#include <list>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "include/buffer.h"
#include "include/encoding.h"
#include "rgw/rgw_fsio_lockf.h"

namespace ceph { class Formatter; }

/* §4.2 (L5):  a version of the record:  the incarnation that wrote it
 * last, and that write's number.  Unique:  an incarnation numbers its
 * writes from one counter, and incarnations never repeat */
struct cls_rgw_fsio_lockf_version {
  uint64_t incarnation = 0;
  uint64_t seq = 0;

  auto operator<=>(const cls_rgw_fsio_lockf_version&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(seq, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(seq, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_version> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_version)

/* §3:  the record:  its version, the incarnations waiting on others' locks,
 * and the file's lock table (rgw_fsio_lockf.h, portable;  this is its RADOS
 * stored form).  Present only while the table holds something */
struct cls_rgw_fsio_lockf {
  cls_rgw_fsio_lockf_version version;
  /* §4 (L5):  incarnations with a request waiting on another's lock, told
   * when a lock shrinks */
  rgw::fsio::lock_set<uint64_t> waiting;
  rgw::fsio::lock_table table;

  bool empty() const {
    return table.empty();
  }
  bool operator==(const cls_rgw_fsio_lockf&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(version, bl);
    encode(waiting, bl);
    encode(table, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(version, bl);
    decode(waiting, bl);
    decode(table, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf)

/* §6.2:  how an incarnation has the file open, in a mandatory grant's
 * reply (cls_rgw_fsio_lockf_ret::opens) */
inline constexpr uint8_t CLS_RGW_FSIO_OPEN_READER = 1;
inline constexpr uint8_t CLS_RGW_FSIO_OPEN_WRITER = 2;

/* §3:  the record's cap, its encoded size:  a write that grows it past
 * this returns -ENOLCK;  one that shrinks it is never refused */
inline constexpr size_t CLS_RGW_FSIO_LOCKF_MAX_BYTES = 64 * 1024;

/* §4:  a gateway's write:  a delta to its own clients' rows, in a
 * sequenced call (a resend after a lost reply applies nothing twice).  Adds and
 * removes of clients, delegations and denies are idempotent besides;  a
 * removed client row takes its delegations and owners with it, and a
 * client left with neither is dropped */
struct cls_rgw_fsio_lockf_delta {
  /* rows the gateway numbered, each at least its incarnation's next row;
   * clients and owners are added together, in the order of their rows */
  rgw::fsio::lock_map<rgw::fsio::lock_row, rgw::fsio::lock_client> add_clients;
  std::vector<rgw::fsio::lock_row> remove_clients;
  std::vector<rgw::fsio::lock_deleg> add_delegs;
  std::vector<rgw::fsio::lock_deleg> remove_delegs;
  std::vector<rgw::fsio::lock_deny> add_denies;
  std::vector<rgw::fsio::lock_deny> remove_denies;
  /* owners at rows the gateway numbered, of clients in the record;  then
   * the lock ops, in order;  then removals.  An owner left holding nothing
   * is dropped */
  rgw::fsio::lock_map<rgw::fsio::lock_row, rgw::fsio::lock_owner> add_owners;
  std::vector<rgw::fsio::lock_op> lock_ops;
  std::vector<rgw::fsio::lock_row> remove_owners;
  /* §9 (R6, DECISIONS 2026-12-12):  a reclaim's rebind:  each removal of
   * a dead incarnation's deny or delegation must find it, else the write
   * is stale (its reclaim window ended) */
  bool rebind = false;

  cls_rgw_fsio_lockf_delta() = default;
  /* a lock or delegation call's changes, as planned (rgw_fsio_lockf.h) */
  explicit cls_rgw_fsio_lockf_delta(const rgw::fsio::lock_changes& c)
    : add_clients(c.add_clients), add_delegs(c.add_delegs),
      remove_delegs(c.remove_delegs), add_denies(c.add_denies),
      remove_denies(c.remove_denies), add_owners(c.add_owners),
      lock_ops(c.lock_ops), remove_owners(c.remove_owners) {}

  /* applied to `t`:  clients and owners added in the order of their rows,
   * then the lock ops in order, then removals;  idempotent, an add over a
   * different value -EEXIST.  The object class's, and a gateway's to its
   * own copy of a record it wrote */
  int apply_to(rgw::fsio::lock_table& t) const;
  /* whether a lock may have shrunk:  an unlock, a retract, a removal, or
   * a shared lock, which may be a downgrade (§4, L5:  other gateways'
   * waiters are told) */
  bool shrinks() const;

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
    encode(rebind, bl);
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
    decode(rebind, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_delta> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_delta)

/* §9, the open move:  what a reclaimed open brings with it, its share deny and
 * its locks, from the incarnations its fsio_join names dead and any that has
 * given it up:  the client as it is at the caller, the new open's id, its
 * open-owner, and the rows reserved, `rows` from `first_row` */
struct cls_rgw_fsio_open_move {
  rgw::fsio::lock_client client;
  uint64_t open_id = 0;
  std::string open_owner;
  uint64_t first_row = 0;
  uint32_t rows = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(client, bl);
    encode(open_id, bl);
    encode(open_owner, bl);
    encode(first_row, bl);
    encode(rows, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(client, bl);
    decode(open_id, bl);
    decode(open_owner, bl);
    decode(first_row, bl);
    decode(rows, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_open_move> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_open_move)

/* §4.3 (semantic writes, DECISIONS 2026-12-10):  a waiting write's
 * request, the lock it waits to take:  the class lists the caller only
 * while another incarnation's lock blocks it */
struct cls_rgw_fsio_lockf_queue {
  rgw::fsio::lock_owner key;        // its row, if its client has one
  rgw::fsio::lock_type type = rgw::fsio::lock_type::READ;
  rgw::fsio::lock_range range;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(key, bl);
    encode(static_cast<uint8_t>(type), bl);
    encode(range, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(key, bl);
    uint8_t t;
    decode(t, bl);
    type = static_cast<rgw::fsio::lock_type>(t);
    decode(range, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_queue> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_queue)
