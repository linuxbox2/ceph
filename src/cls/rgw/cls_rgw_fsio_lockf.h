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
#include <string>
#include <vector>

#include "include/buffer.h"
#include "include/encoding.h"

namespace ceph { class Formatter; }

/* §7.1:  who holds a lock;  RGW_LOCK_OWNER_* in rgw_file.h */
enum class cls_rgw_fsio_owner_type : uint32_t {
  NFS4_LOCK = 1,
  NFS4_OPEN = 2,
  NFS4_CLIENT = 3,
  NLM = 4,
  SMB = 5,
};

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

/* §3:  a row of the client table;  delegations name their client by row */
struct cls_rgw_fsio_lockf_client {
  uint32_t owner_type = 0;         // cls_rgw_fsio_owner_type
  uint64_t incarnation = 0;        // the gateway the client reached
  uint64_t client_id = 0;          // as issued (v4:  the clientid)
  std::string client_owner;        // the long-form identity (v4:  co_ownerid)

  auto operator<=>(const cls_rgw_fsio_lockf_client&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(owner_type, bl);
    encode(incarnation, bl);
    encode(client_id, bl);
    encode(client_owner, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(owner_type, bl);
    decode(incarnation, bl);
    decode(client_id, bl);
    decode(client_owner, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_client> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_client)

/* §6:  a delegation, held by a client row */
struct cls_rgw_fsio_lockf_deleg {
  static constexpr uint8_t READ = 1, WRITE = 2;   // RGW_DELEG_READ, _WRITE
  uint64_t row = 0;
  uint8_t type = 0;

  auto operator<=>(const cls_rgw_fsio_lockf_deleg&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(row, bl);
    encode(type, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(row, bl);
    decode(type, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_deleg> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_deleg)

/* §6, §7.5:  a share deny, written only for an open that denies
 * something;  keyed by its open */
struct cls_rgw_fsio_lockf_deny {
  /* RGW_OPEN_FLAG_DENY_READ, _DENY_WRITE, _DENY_WRITE_MAND */
  static constexpr uint8_t READ = 1, WRITE = 2, WRITE_MAND = 4;
  uint64_t incarnation = 0;
  uint64_t open_id = 0;
  uint8_t deny = 0;

  auto operator<=>(const cls_rgw_fsio_lockf_deny&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(open_id, bl);
    encode(deny, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(open_id, bl);
    decode(deny, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_deny> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_deny)

/* §3:  the record.  Present only while it holds something:  emptied, it
 * goes, its claim with it (§4.2) */
struct cls_rgw_fsio_lockf {
  cls_rgw_fsio_lockf_claim claim;
  uint64_t next_row = 1;           // row ids never reused within a record
  std::map<uint64_t, cls_rgw_fsio_lockf_client> clients;   // by row
  std::vector<cls_rgw_fsio_lockf_deleg> delegs;
  std::vector<cls_rgw_fsio_lockf_deny> denies;

  bool empty() const {
    return clients.empty() && delegs.empty() && denies.empty();
  }
  bool operator==(const cls_rgw_fsio_lockf&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(claim, bl);
    encode(next_row, bl);
    encode(clients, bl);
    encode(delegs, bl);
    encode(denies, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(claim, bl);
    decode(next_row, bl);
    decode(clients, bl);
    decode(delegs, bl);
    decode(denies, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf)

/* §4:  a coordinator's write:  its claim, and a delta.  Adds and removes
 * are idempotent (a resend after a lost reply applies nothing twice);  a
 * removed client row takes its delegations with it */
struct cls_rgw_fsio_lockf_delta {
  /* rows the coordinator chose, each at least the record's next_row */
  std::map<uint64_t, cls_rgw_fsio_lockf_client> add_clients;
  std::vector<uint64_t> remove_clients;
  std::vector<cls_rgw_fsio_lockf_deleg> add_delegs;
  std::vector<cls_rgw_fsio_lockf_deleg> remove_delegs;
  std::vector<cls_rgw_fsio_lockf_deny> add_denies;
  std::vector<cls_rgw_fsio_lockf_deny> remove_denies;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(add_clients, bl);
    encode(remove_clients, bl);
    encode(add_delegs, bl);
    encode(remove_delegs, bl);
    encode(add_denies, bl);
    encode(remove_denies, bl);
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
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<cls_rgw_fsio_lockf_delta> generate_test_instances();
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_lockf_delta)
