// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

#ifndef CEPH_RGW_FSIO_LOCKF_H
#define CEPH_RGW_FSIO_LOCKF_H

#include <compare>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>
#include <fmt/format.h>

#include "include/buffer.h"
#include "include/ceph_assert.h"
#include "include/denc.h"
#include "include/encoding.h"
#include "include/function2.hpp"
#include "include/interval_set.h"
#include "common/interval_map.h"

namespace ceph { class Formatter; }

/*
 * FSIO's byte-range lock engine (FSIO_LOCKING_DESIGN.md §5):  portable,
 * the same for every backend -- librgw checks locks with it, and the RADOS
 * object class re-checks with it, so it stays CLS-safe:  no RGW symbol
 * the OSD cannot load (the nm check on libcls_rgw.so).  The stored record
 * is each backend's own (RADOS:  cls_rgw_fsio_lockf.h).
 */

namespace rgw::fsio {

/* the lock table's maps and sets:  small, copied with each plan and decoded
 * with each write, and decoded in order, so contiguous */
template <typename K, typename V>
using lock_map = boost::container::flat_map<K, V>;
template <typename K>
using lock_set = boost::container::flat_set<K>;

/**
 * lock_pos
 *
 * A position in a file's byte-range lock space (FSIO_LOCKING_DESIGN.md
 * §5).  Byte b is position 2b+1 and the boundary before it 2b, so a lock
 * [s, s+len) is [2s+1, 2s+2len), a zero-length lock at L is [2L, 2L+1),
 * and POSIX's to end of file [2s+1, 2^65).  Overlap of these intervals is
 * [MS-FSA]'s overlap formula, zero-length locks included.  Positions reach
 * 2^65, past uint64_t, so a strong type over unsigned __int128:  no
 * implicit conversion from or to integers, only what the interval
 * containers use.  Not std::integral.  CLS-safe.
 */
class lock_pos {
  unsigned __int128 pos = 0;

  explicit constexpr lock_pos(unsigned __int128 v) : pos(v) {}

public:
  constexpr lock_pos() = default;

  /* byte b */
  static constexpr lock_pos byte(uint64_t b) {
    return lock_pos(2 * static_cast<unsigned __int128>(b) + 1);
  }
  /* the boundary before byte b;  boundary(2^64) is end_of_file() */
  static constexpr lock_pos boundary(uint64_t b) {
    return lock_pos(2 * static_cast<unsigned __int128>(b));
  }
  /* past the last byte, 2^64 - 1:  POSIX's "to end of file" */
  static constexpr lock_pos end_of_file() {
    return lock_pos(static_cast<unsigned __int128>(1) << 65);
  }
  /* a length of n positions, for interval arithmetic */
  static constexpr lock_pos span(unsigned __int128 n) {
    return lock_pos(n);
  }

  constexpr bool is_byte() const { return pos & 1; }
  /* the byte this position is;  asserts it is one */
  constexpr uint64_t to_byte() const {
    ceph_assert(is_byte());
    return static_cast<uint64_t>(pos >> 1);
  }
  /* the byte a boundary precedes */
  constexpr uint64_t boundary_byte() const {
    ceph_assert(!is_byte() && pos < end_of_file().pos);
    return static_cast<uint64_t>(pos >> 1);
  }

  constexpr auto operator<=>(const lock_pos&) const = default;
  constexpr bool operator==(const lock_pos&) const = default;

  /* what interval_set and interval_map do with positions and lengths */
  constexpr lock_pos& operator+=(const lock_pos& o) {
    pos += o.pos;
    return *this;
  }
  constexpr lock_pos& operator-=(const lock_pos& o) {
    ceph_assert(pos >= o.pos);
    pos -= o.pos;
    return *this;
  }
  friend constexpr lock_pos operator+(lock_pos a, const lock_pos& b) {
    return a += b;
  }
  friend constexpr lock_pos operator-(lock_pos a, const lock_pos& b) {
    return a -= b;
  }
  /* a non-zero length, as interval_set tests one (`if (len)`);  explicit,
   * so never an implicit conversion */
  constexpr explicit operator bool() const { return pos != 0; }
  /* a zero length compares against 0 in the containers' asserts */
  constexpr bool operator==(int zero) const {
    ceph_assert(zero == 0);
    return pos == 0;
  }
  constexpr bool operator>(int zero) const {
    ceph_assert(zero == 0);
    return pos > 0;
  }

  /* interval_set's size counter, in this type (interval_set.h) */
  using interval_size_type = lock_pos;

  /* the raw position, for formatting and tests */
  constexpr unsigned __int128 raw() const { return pos; }

  DENC(lock_pos, v, p) {
    uint64_t lo = static_cast<uint64_t>(v.pos);
    uint64_t hi = static_cast<uint64_t>(v.pos >> 64);
    denc(lo, p);
    denc(hi, p);
    if constexpr (!std::is_const_v<std::remove_reference_t<decltype(v)>>) {
      v.pos = (static_cast<unsigned __int128>(hi) << 64) | lo;
    }
  }
};

} // namespace rgw::fsio

WRITE_CLASS_DENC(rgw::fsio::lock_pos)

template <>
class std::numeric_limits<rgw::fsio::lock_pos> {
public:
  static constexpr bool is_specialized = true;
  static constexpr bool is_signed = false;
  static constexpr bool is_integer = false;
  using lock_pos = rgw::fsio::lock_pos;
  static constexpr lock_pos min() noexcept { return lock_pos{}; }
  static constexpr lock_pos lowest() noexcept { return lock_pos{}; }
  /* nothing lies past end of file */
  static constexpr lock_pos max() noexcept { return lock_pos::end_of_file(); }
};

/* the raw position, "p<n>", or "eof":  the containers keep lengths in
 * this type too, which a byte/boundary rendering would misread */
template <>
struct fmt::formatter<rgw::fsio::lock_pos>
  : fmt::formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const rgw::fsio::lock_pos& l, FormatContext& ctx) const {
    if (l == rgw::fsio::lock_pos::end_of_file()) {
      return fmt::format_to(ctx.out(), "eof");
    }
    const auto r = l.raw();
    if (r >> 64) {
      return fmt::format_to(ctx.out(), "p{:#x}{:016x}",
			    static_cast<uint64_t>(r >> 64),
			    static_cast<uint64_t>(r));
    }
    return fmt::format_to(ctx.out(), "p{}", static_cast<uint64_t>(r));
  }
};

namespace rgw::fsio {

inline std::ostream& operator<<(std::ostream& out, const lock_pos& l) {
  return out << fmt::format("{}", l);
}

/* §7.1:  who holds a lock;  RGW_STATE_OWNER_* in rgw_file.h */
enum class lock_owner_type : uint32_t {
  NFS4_LOCK = 1,
  NFS4_OPEN = 2,
  NFS4_CLIENT = 3,
  NLM = 4,
  SMB = 5,
};

/* POSIX's read and write;  [MS-FSA]'s shared and exclusive */
enum class lock_type : uint8_t {
  READ = 1,
  WRITE = 2,
};

/* §3 (DECISIONS 2026-12-10, semantic writes):  a row of the client or
 * owner table, numbered per incarnation -- a client's under its
 * incarnation, an owner's under its client's -- so gateways never take
 * each other's;  n from 1, 0 none */
struct lock_row {
  uint64_t incarnation = 0;
  uint64_t n = 0;

  auto operator<=>(const lock_row&) const = default;
  bool valid() const { return n != 0; }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(incarnation, bl);
    encode(n, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(incarnation, bl);
    decode(n, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_row> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_row)

/* §3:  a row of the client table;  owners and delegations name their
 * client by row */
struct lock_client {
  uint32_t owner_type = 0;         // lock_owner_type
  uint64_t incarnation = 0;        // the gateway the client reached
  uint64_t client_id = 0;          // as issued (v4:  the clientid);  SMB's
                                   // numeric client part
  std::string client;              // NLM caller name;  SMB opaque part
  std::string client_owner;        // the long-form identity (v4:  co_ownerid)

  auto operator<=>(const lock_client&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(owner_type, bl);
    encode(incarnation, bl);
    encode(client_id, bl);
    encode(client, bl);
    encode(client_owner, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(owner_type, bl);
    decode(incarnation, bl);
    decode(client_id, bl);
    decode(client, bl);
    decode(client_owner, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_client> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_client)

/* §9 (DECISIONS 2026-12-28, "SMB now"):  whether what `c` holds can be
 * reclaimed once its gateway is declared dead:  it gave a reclaim key, or is
 * NLM's, whose caller name serves as one */
inline bool can_reclaim(const lock_client& c) {
  return c.owner_type == static_cast<uint32_t>(lock_owner_type::NLM) ?
    !c.client.empty() : !c.client_owner.empty();
}

/* the name a client's reclaim is matched by:  NLM's caller name, else the
 * long-form identity */
inline const std::string& reclaim_key(const lock_client& c) {
  return c.owner_type == static_cast<uint32_t>(lock_owner_type::NLM) ?
    c.client : c.client_owner;
}

/* §6:  a delegation, held by a client row */
struct lock_deleg {
  static constexpr uint8_t READ = 1, WRITE = 2;   // RGW_DELEG_READ, _WRITE
  lock_row row;
  uint8_t type = 0;

  auto operator<=>(const lock_deleg&) const = default;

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
  static std::list<lock_deleg> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_deleg)

/* §6, §7.5:  a share deny, kept only for an open that denies something;
 * keyed by its client's row and its open, with its open-owner, which a
 * reclaim retires it by (DECISIONS 2026-12-11, 2026-12-12 (B′)) */
struct lock_deny {
  /* RGW_OPEN_FLAG_DENY_READ, _DENY_WRITE, _DENY_WRITE_MAND */
  static constexpr uint8_t READ = 1, WRITE = 2, WRITE_MAND = 4;
  lock_row row;                    // the client's, of its incarnation
  uint64_t open_id = 0;
  uint8_t deny = 0;
  std::string owner;               // its open-owner (open_owner4)
  uint64_t reclaimed_from = 0;     // as owner_locks'

  auto operator<=>(const lock_deny&) const = default;
  uint64_t incarnation() const { return row.incarnation; }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(row, bl);
    encode(open_id, bl);
    encode(deny, bl);
    encode(owner, bl);
    encode(reclaimed_from, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(row, bl);
    decode(open_id, bl);
    decode(deny, bl);
    decode(owner, bl);
    decode(reclaimed_from, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_deny> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_deny)

/* §3:  a range as the protocols give it.  POSIX:  length > 0, or to end
 * of file;  [MS-FSA]:  length may be 0, never to end of file.  The last
 * byte covered is at most 2^64 - 1 */
struct lock_range {
  uint64_t offset = 0;
  uint64_t length = 0;
  bool to_eof = false;

  auto operator<=>(const lock_range&) const = default;

  bool valid(bool windows) const {
    if (to_eof) {
      return !windows && length == 0;
    }
    if (length == 0) {
      return windows;
    }
    return length - 1 <= std::numeric_limits<uint64_t>::max() - offset;
  }
  /* POSIX:  the range as [boundary before its first byte, boundary after
   * its last), so an owner's adjacent ranges coalesce */
  std::pair<lock_pos, lock_pos> posix_interval() const {
    const auto start = lock_pos::boundary(offset);
    if (to_eof) {
      return {start, lock_pos::end_of_file() - start};
    }
    return {start, lock_pos::span(2 * static_cast<unsigned __int128>(length))};
  }
  /* [MS-FSA]:  the range's bytes, or the boundary a zero-length lock is */
  std::pair<lock_pos, lock_pos> windows_interval() const {
    if (length == 0) {
      return {lock_pos::boundary(offset), lock_pos::span(1)};
    }
    return {lock_pos::byte(offset),
	    lock_pos::span(2 * static_cast<unsigned __int128>(length) - 1)};
  }

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(offset, bl);
    encode(length, bl);
    encode(to_eof, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(offset, bl);
    decode(length, bl);
    decode(to_eof, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_range> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_range)

/* §7.1, §7.2:  who holds byte-range locks:  a client's lock owner under
 * one open, with POSIX's or [MS-FSA]'s semantics */
struct lock_owner {
  lock_row row;                    // the client's
  uint64_t open_id = 0;            // the open the locks come under
  uint64_t owner_id = 0;           // NLM svid;  SMB lock key
  std::string owner;               // lock_owner4/open_owner4;  SMB opaque
  bool windows = false;            // RGW_LOCK_WINDOWS
  bool mandatory = false;          // RGW_LOCK_MANDATORY:  they block I/O too
  /* §9, the open move:  the open-owner of the open they come under, by which
   * a reclaimed open takes its own locks with it */
  std::string open_owner;

  auto operator<=>(const lock_owner&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(row, bl);
    encode(open_id, bl);
    encode(owner_id, bl);
    encode(owner, bl);
    encode(windows, bl);
    encode(mandatory, bl);
    encode(open_owner, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(row, bl);
    decode(open_id, bl);
    decode(owner_id, bl);
    decode(owner, bl);
    decode(windows, bl);
    decode(mandatory, bl);
    decode(open_owner, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_owner> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_owner)

/* [MS-FSA]:  one lock as granted;  an unlock must match it */
struct windows_record {
  lock_range range;
  lock_type type = lock_type::READ;

  auto operator<=>(const windows_record&) const = default;
};

/* §5:  an owner's locks.  POSIX:  read and write sets, disjoint, in
 * lock_range::posix_interval()'s coordinates;  [MS-FSA]:  the records,
 * in list order (the unlock rule depends on it) */
struct owner_locks {
  using posix_set = interval_set<lock_pos, std::map, false>;

  lock_owner key;
  posix_set read;
  posix_set write;
  std::vector<windows_record> records;
  uint64_t reclaimed_from = 0;     // the incarnation a reclaiming open moved
                                   // them from (§9);  0, taken here

  bool operator==(const owner_locks&) const = default;
  bool empty() const {
    return read.empty() && write.empty() && records.empty();
  }
};

/* a coverage map segment's holder:  an owner row, in one lock type,
 * and whether by a zero-length [MS-FSA] lock (two zero-length locks at
 * one point never conflict, and the segment alone cannot tell such a
 * lock from a range with the point inside it);  counted, since [MS-FSA]
 * locks of one owner stack */
struct lock_holder {
  lock_row owner;
  lock_type type = lock_type::READ;
  bool zero_length = false;

  auto operator<=>(const lock_holder&) const = default;
};
using lock_holders = lock_map<lock_holder, uint32_t>;

struct lock_coverage_policy {
  lock_holders split(lock_pos, lock_pos, const lock_holders& v) const {
    return v;
  }
  bool can_merge(const lock_holders& a, const lock_holders& b) const {
    return a == b;
  }
  lock_holders merge(lock_holders&& a, lock_holders&&) const {
    return std::move(a);
  }
  void combine(lock_holders& into, const lock_holders& v) const {
    for (const auto& [h, n] : v) {
      into[h] += n;
    }
  }
  void remove(lock_holders& from, const lock_holders& v) const {
    for (const auto& [h, n] : v) {
      if (auto i = from.find(h); i != from.end()) {
	if (i->second <= n) {
	  from.erase(i);
	} else {
	  i->second -= n;
	}
      }
    }
  }
  bool empty(const lock_holders& v) const { return v.empty(); }
};
/* §5:  every owner's locks over the file;  derived, never stored */
using lock_coverage = interval_map<lock_pos, lock_holders,
				   lock_coverage_policy>;

/* one change to an owner's locks, as a coordinator's write carries it
 * (the RADOS record's delta;  a sequenced call, so applied once):  a
 * lock or an unlock, with the owner's semantics, POSIX or [MS-FSA] */
struct lock_op {
  static constexpr uint8_t LOCK = 1, UNLOCK = 2;
  /* §6.2:  a lock just granted, taken back:  [MS-FSA], the last of `type`
   * over the range, where an unlock would take an exclusive one first;
   * POSIX, the range unlocked, what it had replaced there not restored */
  static constexpr uint8_t RETRACT = 3;
  uint8_t op = LOCK;
  lock_row owner;
  lock_type type = lock_type::READ;  // LOCK's
  lock_range range;

  auto operator<=>(const lock_op&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(op, bl);
    encode(owner, bl);
    encode(static_cast<uint8_t>(type), bl);
    encode(range, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(op, bl);
    decode(owner, bl);
    uint8_t t;
    decode(t, bl);
    type = static_cast<lock_type>(t);
    decode(range, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_op> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_op)

/* §7.3:  one lock a request conflicts with */
struct lock_conflict {
  lock_row owner;
  lock_type type = lock_type::READ;
  lock_range range;

  auto operator<=>(const lock_conflict&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(owner, bl);
    encode(static_cast<uint8_t>(type), bl);
    encode(range, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(owner, bl);
    uint8_t t;
    decode(t, bl);
    type = static_cast<lock_type>(t);
    decode(range, bl);
    DECODE_FINISH(bl);
  }
  void dump(ceph::Formatter *f) const;
  static std::list<lock_conflict> generate_test_instances();
};
WRITE_CLASS_ENCODER(lock_conflict)

/* a request checked against the table:  the owners whose locks block it
 * (the wait edges, §5), and one of their conflicting locks;  none, the
 * request may be granted */
struct lock_check {
  lock_set<lock_row> blockers;
  std::optional<lock_conflict> first;

  bool clear() const { return blockers.empty(); }
};

/*
 * lock_table
 *
 * One file's locks, shares and delegations (FSIO_LOCKING_DESIGN.md §3,
 * §5):  the client table, the owners and their locks, the whole-file
 * table (delegations, denies), and the coverage map derived from the
 * owners.  Row ids, clients' and owners' alike, are numbered per
 * incarnation and never reused within a table.  The structure only:  whether a lock may be granted is the
 * engine's conflict test, over coverage().  Mutators return 0, -EINVAL
 * for an invalid range or the wrong owner semantics, -ENOENT for an
 * unknown owner;  none asserts, since the object class runs them
 */
class lock_table {
public:
  /* per incarnation, its next row's n;  absent:  1 */
  lock_map<uint64_t, uint64_t> next_rows;
  lock_map<lock_row, lock_client> clients;   // by row
  std::vector<lock_deleg> delegs;
  std::vector<lock_deny> denies;

  bool empty() const {
    return clients.empty() && owners_.empty() && delegs.empty() &&
      denies.empty();
  }
  bool operator==(const lock_table& o) const {
    return next_rows == o.next_rows && clients == o.clients &&
      owners_ == o.owners_ && delegs == o.delegs && denies == o.denies;
  }

  const lock_map<lock_row, owner_locks>& owners() const { return owners_; }
  const lock_coverage& coverage() const { return coverage_; }
  std::optional<lock_row> find_owner(const lock_owner& key) const;
  /* `incarnation`'s next row */
  lock_row next_row(uint64_t incarnation) const {
    auto i = next_rows.find(incarnation);
    return {incarnation, i == next_rows.end() ? 1 : i->second};
  }

  /* whether `key` may hold `type` over `r` (§5, [MS-FSA] 2.1.4.10):
   * another owner's lock conflicts when either is WRITE (exclusive);
   * a POSIX owner's own locks never do (it replaces them);  an [MS-FSA]
   * owner's own locks do when the request is exclusive;  a zero-length
   * request never conflicts with a zero-length lock.  `key` may hold
   * nothing yet.  -EINVAL for a range invalid for its semantics */
  int check(const lock_owner& key, lock_type type, const lock_range& r,
	    lock_check* out) const;

  /* §6.2:  I/O on `length` bytes at `offset`, under `incarnation`'s open
   * `open_id`:  the mandatory lock it conflicts with, if any ([MS-FSA]
   * 2.1.4.10).  An exclusive lock blocks every other open's reads and
   * writes;  a shared lock every open's writes, but its own only if its
   * owner is [MS-FSA]'s.  Advisory locks block nothing.  Whether a read is
   * checked at all is the caller's */
  std::optional<lock_conflict> io_conflict(uint64_t incarnation,
					   uint64_t open_id, lock_type access,
					   uint64_t offset,
					   uint64_t length) const;
  /* an owner's locks are mandatory:  without, io_conflict() finds none */
  bool has_mandatory() const;

  /* a new client at `row`, of its incarnation, at least its next row */
  int add_client(const lock_row& row, const lock_client& c);
  /* a new owner at `row`, of its client's incarnation, at least its next
   * row, of a client in the table */
  int add_owner(const lock_row& row, const lock_owner& key);
  /* POSIX same-owner semantics:  `type` over the range replaces what the
   * owner held there (upgrade, downgrade), merging with what it adjoins;
   * an unlock splits */
  int posix_lock(const lock_row& owner, lock_type type, const lock_range& r);
  int posix_unlock(const lock_row& owner, const lock_range& r);
  /* [MS-FSA]:  a lock appends a record;  an unlock removes the first
   * matching exclusive record, else the last matching shared one, and
   * returns -ENOENT when none matches */
  int windows_lock(const lock_row& owner, lock_type type, const lock_range& r);
  int windows_unlock(const lock_row& owner, const lock_range& r);
  int windows_retract(const lock_row& owner, lock_type type, const lock_range& r);
  /* `op` on its owner, by the owner's semantics;  as the mutators */
  int apply(const lock_op& op);
  /* the owner and all its locks */
  int remove_owner(const lock_row& owner);
  /* §9, the open move:  `from`'s locks, whole and in their order, under `key`
   * at `to`, a new row of its client's incarnation;  they keep where from
   * (reclaimed_from) */
  int move_owner(const lock_row& from, const lock_row& to,
                 const lock_owner& key);
  /* owners left holding no lock, gone;  then clients left with no owner,
   * no delegation and no deny */
  void drop_unused();
  /* no two owners' held locks conflict:  the invariant every grant keeps,
   * and the object class's re-check (§4) */
  bool consistent() const;
  /* the client, its delegations and denies, and its owners with their
   * locks */
  void remove_client(const lock_row& row);

  void encode(ceph::buffer::list& bl) const;
  /* rebuilds the coverage map;  an invalid range is malformed input */
  void decode(ceph::buffer::list::const_iterator& bl);
  void dump(ceph::Formatter *f) const;
  static std::list<lock_table> generate_test_instances();

private:
  lock_map<lock_row, owner_locks> owners_;   // by row
  lock_coverage coverage_;

  void cover(const lock_holder& h, lock_pos off, lock_pos len, bool add);
  /* one of `h`'s locks over the segment [off, off+len) */
  lock_range lock_over(const lock_holder& h, lock_pos off,
		       lock_pos len) const;
  /* a POSIX set interval's coverage:  its bytes and interior boundaries */
  void cover_posix(const lock_row& owner, lock_type type, lock_pos start,
		   lock_pos len, bool add);
  int posix_change(const lock_row& owner, std::optional<lock_type> type,
		   const lock_range& r);
  void cover_owner(const lock_row& row, const owner_locks& o, bool add);
  void took_row(const lock_row& row);
};
WRITE_CLASS_ENCODER(lock_table)

/* a lock request waiting (§5, §7.2's RGW_LOCK_WAIT):  memory-only */
struct lock_request {
  uint64_t id = 0;                 // the caller's
  lock_owner key;
  lock_type type = lock_type::READ;
  lock_range range;
  lock_set<lock_row> blockers;     // owner rows, from lock_table::check()
  lock_client client;              // key.row is its row when last checked, or none
  bool notify = false;             // told when it could be granted, not granted
  uint64_t handle = 0;             // the FSIO handle it was made on (B6)

  bool operator==(const lock_request&) const = default;
};

/*
 * lock_waits
 *
 * One file's waiting lock requests, in arrival order, each with the
 * owners that block it (wait edges point at owners, not locks, §5).  A
 * request is granted as soon as no held lock conflicts, whatever earlier
 * waiters wait for (DECISIONS 2026-12-09, (a)).  Memory-only:  never
 * stored.
 */
class lock_waits {
public:
  /* -EEXIST for an id already waiting */
  int enqueue(lock_request r);
  /* the request, gone;  false when not waiting */
  bool cancel(uint64_t id);
  const lock_request* find(uint64_t id) const;
  const std::vector<lock_request>& requests() const { return queue; }
  bool empty() const { return queue.empty(); }

  /* after `owner`'s locks shrank (unlock, downgrade, removal):  the
   * requests it blocked, re-checked against `t` in arrival order, each
   * by its client's row in `t` now.  A
   * clear one is handed to `grant`, which applies it to `t` (so later
   * ones are checked against it) and returns 0, and leaves the queue;
   * `grant` failing leaves it waiting, its blockers unchanged.  One still blocked
   * keeps its place, with its new blockers.  Returns the granted ids, in
   * order */
  std::vector<uint64_t> wake(
    lock_table& t, lock_row owner,
    fu2::function_view<int(lock_table&, const lock_request&)> grant);

private:
  std::vector<lock_request> queue;
};

/* what a lock or delegation call changes in the file's table:  clients and
 * owners at rows from their incarnation's next row, then the lock ops in
 * order, then removals */
struct lock_changes {
  lock_map<lock_row, lock_client> add_clients;
  lock_map<lock_row, lock_owner> add_owners;
  std::vector<lock_op> lock_ops;
  std::vector<lock_row> remove_owners;
  std::vector<lock_deleg> add_delegs;
  std::vector<lock_deleg> remove_delegs;
  std::vector<lock_deny> add_denies;
  std::vector<lock_deny> remove_denies;
};

/*
 * lock_plan
 *
 * A lock call decided against the table and the waiting requests as they
 * were read (§5):  plain data, so that the caller may write `changes`
 * first, and keep `waits` and call back `woken` only once they are
 * written.  Nothing to write:  no `changes`;  the queue unchanged:  no
 * `waits`.
 */
struct lock_plan {
  int result = 0;                  // the call's, if the write succeeds
  std::optional<lock_changes> changes;
  std::optional<lock_waits> waits;
  std::vector<uint64_t> woken;     // granted in `changes`, or (notify) told
  std::vector<uint64_t> cancelled; // removed from the queue, not called back
  std::optional<lock_conflict> conflict;
};

/* §5, (a):  the waiters `owner`'s shrinking unblocks, granted into `t`
 * and `d` -- a notify waiter only told, nothing granted;  their ids
 * appended to `woken`;  a waiter still blocked has its blockers renewed.
 * A rebind's shrinking of a dead owner (§9, R6) re-checks this way too */
void wake_into(lock_table& t, lock_changes& d, lock_waits& w,
	       const lock_row& owner, std::vector<uint64_t>& woken);

/* `q`'s lock, its key.row ignored:  granted;  or a conflict, -EAGAIN, or
 * with an id, queued, -EINPROGRESS.  A grant may shrink what its owner
 * held (a downgrade), and wakes whom that unblocks */
lock_plan plan_lock(lock_table t, const lock_waits& w, lock_request q);
/* `client`'s owner `key` (its row ignored) unlocks `r`;  [MS-FSA]:
 * -ENOENT for an owner holding nothing */
lock_plan plan_unlock(lock_table t, const lock_waits& w,
		      const lock_client& client, lock_owner key,
		      const lock_range& r);
/* `client`'s lock of `type` over `r`, just granted, taken back
 * (lock_op::RETRACT) */
lock_plan plan_retract(lock_table t, const lock_waits& w,
		       const lock_client& client, lock_owner key,
		       lock_type type, const lock_range& r);
/* every lock and waiting request of `incarnation`'s open `open_id` */
lock_plan plan_release(lock_table t, const lock_waits& w,
		       uint64_t incarnation, uint64_t open_id);
/* §4.3:  `q` queued behind `blockers`, as a refused grant names them:
 * -EINPROGRESS;  its key's row, its client's in `t` if any */
lock_plan plan_queue(const lock_table& t, const lock_waits& w,
		     lock_request q, lock_set<lock_row> blockers);
/* §4 (L5):  another gateway's locks shrank:  every waiting request
 * checked again against `t`, granted or told as a release here would */
lock_plan plan_wake(lock_table t, const lock_waits& w);
/* whether a request in `w` waits on a lock of another incarnation than
 * `incarnation`'s, by `t` */
bool waits_on_others(const lock_table& t, const lock_waits& w,
		     uint64_t incarnation);
/* `client`'s delegation becomes `type`, replacing what it holds:  one per
 * client and file;  0 returns it */
/* (C7):  one that `client` has already, asked for through another open than the
 * one it came by (`holder` false), or of the other type, is declined, -EAGAIN:
 * no delegation, the open valid without (FSIO_LOCKING_DESIGN.md §6.3) */
lock_plan plan_deleg(const lock_table& t, const lock_client& client,
		     uint8_t type, bool holder = true);
/* §7.5:  `client`'s open `open_id`, of open-owner `owner`, denies
 * `deny`, replacing what it denied;  0 denies nothing.  Under the
 * client's row, made if it has none */
lock_plan plan_deny(const lock_table& t, const lock_client& client,
		    uint64_t open_id, uint8_t deny,
		    const std::string& owner = {});

} // namespace rgw::fsio

#endif // CEPH_RGW_FSIO_LOCKF_H
