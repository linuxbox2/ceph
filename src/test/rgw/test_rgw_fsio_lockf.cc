// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/* FSIO_LOCKING_DESIGN.md §3, §5:  the portable lock engine -- lock
 * positions, the coverage map over them that interval_map's aggregation
 * builds, and the lock table */

#include <random>
#include <set>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "common/interval_map.h"
#include "include/buffer.h"
#include "rgw/rgw_fsio_lockf.h"

using namespace rgw::fsio;

namespace {

/* a segment's holders */
struct holders {
  using V = std::set<int>;
  V split(lock_pos, lock_pos, const V& v) const { return v; }
  bool can_merge(const V& a, const V& b) const { return a == b; }
  V merge(V&& a, V&&) const { return std::move(a); }
  void combine(V& into, const V& v) const { into.insert(v.begin(), v.end()); }
  void remove(V& from, const V& v) const {
    for (const int h : v) {
      from.erase(h);
    }
  }
  bool empty(const V& v) const { return v.empty(); }
};
using coverage = interval_map<lock_pos, std::set<int>, holders>;

/* a lock [off, off+len) as lock positions:  a zero-length one is the
 * boundary before `off` */
std::pair<lock_pos, lock_pos> interval(uint64_t off, uint64_t len)
{
  return len == 0 ?
    std::make_pair(lock_pos::boundary(off), lock_pos::span(1)) :
    std::make_pair(lock_pos::byte(off),
		   lock_pos::boundary(off + len) - lock_pos::byte(off));
}

} // anonymous namespace

TEST(FsioLockPos, positions) {
  EXPECT_EQ(lock_pos::byte(0), lock_pos::boundary(0) + lock_pos::span(1));
  EXPECT_LT(lock_pos::boundary(5), lock_pos::byte(5));
  EXPECT_LT(lock_pos::byte(5), lock_pos::boundary(6));
  EXPECT_EQ(7u, lock_pos::byte(7).to_byte());
  EXPECT_EQ(lock_pos::end_of_file(),
	    lock_pos::boundary(std::numeric_limits<uint64_t>::max()) +
	    lock_pos::span(2));
  EXPECT_EQ(lock_pos::end_of_file(), std::numeric_limits<lock_pos>::max());
  EXPECT_EQ("p11", fmt::format("{}", lock_pos::byte(5)));
  EXPECT_EQ("eof", fmt::format("{}", lock_pos::end_of_file()));
  ceph::buffer::list bl;
  encode(lock_pos::end_of_file(), bl);
  lock_pos d;
  auto it = bl.cbegin();
  decode(d, it);
  EXPECT_EQ(lock_pos::end_of_file(), d);
}

/* a set of lock positions sums its lengths past 2^64 */
TEST(FsioLockPos, interval_set_to_end_of_file) {
  static_assert(std::is_same_v<interval_set<lock_pos>::total_size_type,
			       lock_pos>);
  interval_set<lock_pos> s;
  const auto whole = lock_pos::end_of_file() - lock_pos::byte(0);
  s.insert(lock_pos::byte(0), whole);
  EXPECT_EQ(whole, s.size());
  /* POSIX same-owner semantics:  an unlock in the middle splits */
  const auto mid = interval(10, 10);
  s.erase(mid.first, mid.second);
  EXPECT_EQ(2u, s.num_intervals());
  EXPECT_EQ(whole - mid.second, s.size());
}

TEST(FsioLockPos, coverage_to_end_of_file) {
  using S = std::set<int>;
  coverage c;
  /* POSIX:  bytes 10 to end of file;  a zero-length lock at byte 3 */
  c.aggregate_insert(lock_pos::byte(10),
		     lock_pos::end_of_file() - lock_pos::byte(10), S{1});
  c.aggregate_insert(lock_pos::boundary(3), lock_pos::span(1), S{2});
  EXPECT_EQ(2u, c.ext_count());
  EXPECT_EQ(lock_pos::end_of_file(), c.get_end_off());
  /* byte 2^64 - 1 is covered */
  const auto last = lock_pos::byte(std::numeric_limits<uint64_t>::max());
  auto r = c.get_containing_range(last, lock_pos::span(1));
  ASSERT_NE(r.first, r.second);
  EXPECT_EQ(S{1}, r.first.get_val());
  c.aggregate_erase(lock_pos::byte(10),
		    lock_pos::end_of_file() - lock_pos::byte(10), S{1});
  EXPECT_EQ(1u, c.ext_count());
}

/* [MS-FSA] 2.1.4.10:  two byte-range locks overlap when
 * (ByteOffset <= LastByteOffset2) and (LastByteOffset1 >= LockOffset),
 * Last = Offset + Length - 1;  {0, 0} conflicts with nothing.  As
 * lock_pos intervals in the coverage map, over every pair at small
 * offsets and lengths, with the one predicate rule:  two zero-length
 * locks at one point never conflict */
TEST(FsioLockPos, ms_fsa_overlap_exhaustive) {
  using S = std::set<int>;
  auto ms_fsa = [](int64_t o1, int64_t l1, int64_t o2, int64_t l2) {
    if ((o1 == 0 && l1 == 0) || (o2 == 0 && l2 == 0)) {
      return false;
    }
    const int64_t last1 = o1 + l1 - 1, last2 = o2 + l2 - 1;
    return o1 <= last2 && last1 >= o2;
  };
  int pairs = 0;
  for (uint64_t o1 = 0; o1 < 6; ++o1) {
    for (uint64_t l1 = 0; l1 < 5; ++l1) {
      for (uint64_t o2 = 0; o2 < 6; ++o2) {
	for (uint64_t l2 = 0; l2 < 5; ++l2) {
	  coverage c;
	  const auto [a, al] = interval(o1, l1);
	  c.aggregate_insert(a, al, S{1});
	  const auto [b, bl] = interval(o2, l2);
	  auto r = c.get_containing_range(b, bl);
	  const bool zero_pair = l1 == 0 && l2 == 0 && o1 == o2;
	  const bool ours = r.first != r.second && !zero_pair;
	  EXPECT_EQ(ms_fsa(o1, l1, o2, l2), ours)
	    << "{" << o1 << "," << l1 << "} against {" << o2 << "," << l2
	    << "}";
	  ++pairs;
	}
      }
    }
  }
  EXPECT_EQ(900, pairs);
}

namespace {

/* the holders of the coverage segment containing `p`, if any */
lock_holders holders_at(const lock_table& t, lock_pos p)
{
  for (auto&& i : t.coverage()) {
    if (i.get_off() <= p && p < i.get_off() + i.get_len()) {
      return i.get_val();
    }
  }
  return {};
}

/* a row of incarnation 1, the tests' gateway */
constexpr lock_row lr(uint64_t n) { return {1, n}; }

lock_table with_clients()
{
  lock_table t;
  lock_client c;
  c.owner_type = static_cast<uint32_t>(lock_owner_type::NFS4_CLIENT);
  c.incarnation = 1;
  c.client_id = 7;
  (void)t.add_client(lr(1), c);
  c.owner_type = static_cast<uint32_t>(lock_owner_type::SMB);
  c.client_id = 8;
  (void)t.add_client(lr(2), c);
  return t;
}

constexpr auto R = lock_type::READ;
constexpr auto W = lock_type::WRITE;

lock_range rng(uint64_t off, uint64_t len) { return {off, len, false}; }

} // anonymous namespace

/* POSIX same-owner semantics (§5):  adjacent ranges merge, a lock of the
 * other type over part of a range upgrades or downgrades that part, an
 * unlock splits */
TEST(FsioLockTable, posix_merge_upgrade_split) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(0, 10)));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(10, 10)));
  const auto& o = t.owners().at(lr(3));
  EXPECT_EQ(1u, o.read.num_intervals()) << "adjacent ranges merge";
  EXPECT_EQ(1u, t.coverage().ext_count());
  /* the boundary between the two halves is covered:  a single lock */
  EXPECT_EQ((lock_holders{{{lr(3), R}, 1}}),
	    holders_at(t, lock_pos::boundary(10)));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(5, 10)));
  EXPECT_EQ(2u, o.read.num_intervals());
  EXPECT_EQ(1u, o.write.num_intervals());
  EXPECT_EQ((lock_holders{{{lr(3), W}, 1}}), holders_at(t, lock_pos::byte(5)));
  EXPECT_EQ((lock_holders{{{lr(3), R}, 1}}), holders_at(t, lock_pos::byte(4)));
  EXPECT_TRUE(holders_at(t, lock_pos::boundary(5)).empty())
    << "no boundary is shared between a read and a write range";
  ASSERT_EQ(0, t.posix_unlock(lr(3), rng(8, 4)));
  EXPECT_EQ(2u, o.write.num_intervals()) << "an unlock splits";
  EXPECT_TRUE(holders_at(t, lock_pos::byte(9)).empty());
  ASSERT_EQ(0, t.posix_unlock(lr(3), rng(0, 20)));
  EXPECT_TRUE(t.owners().at(lr(3)).empty());
  EXPECT_TRUE(t.coverage().empty());
}

/* [MS-FSA]'s overlap formula over POSIX locks:  a zero-length lock at the
 * join of two merged POSIX ranges overlaps the merged lock, as it does
 * one lock over both;  at the end of a range, it does not */
TEST(FsioLockTable, zero_length_against_merged_posix) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
  ASSERT_EQ(0, t.add_owner(lr(4), {lr(2), 11, 5, "", true}));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(0, 10)));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(10, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(4), R, rng(10, 0)));
  ASSERT_EQ(0, t.windows_lock(lr(4), R, rng(20, 0)));
  EXPECT_EQ((lock_holders{{{lr(3), W, false}, 1}, {{lr(4), R, true}, 1}}),
	    holders_at(t, lock_pos::boundary(10)));
  EXPECT_EQ((lock_holders{{{lr(4), R, true}, 1}}),
	    holders_at(t, lock_pos::boundary(20)));
}

/* [MS-FSA]:  an owner's locks stack, and an unlock removes the first
 * matching exclusive record, else the last matching shared one */
TEST(FsioLockTable, windows_stack_and_unlock_order) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(2), 11, 5, "", true}));
  ASSERT_EQ(0, t.windows_lock(lr(3), R, rng(0, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(3), W, rng(0, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(3), R, rng(0, 10)));
  EXPECT_EQ((lock_holders{{{lr(3), R}, 2}, {{lr(3), W}, 1}}),
	    holders_at(t, lock_pos::byte(0)));
  ASSERT_EQ(0, t.windows_unlock(lr(3), rng(0, 10)));
  EXPECT_EQ((lock_holders{{{lr(3), R}, 2}}), holders_at(t, lock_pos::byte(0)))
    << "the exclusive record first";
  ASSERT_EQ(0, t.windows_unlock(lr(3), rng(0, 10)));
  ASSERT_EQ(0, t.windows_unlock(lr(3), rng(0, 10)));
  EXPECT_EQ(-ENOENT, t.windows_unlock(lr(3), rng(0, 10)));
  EXPECT_EQ(-ENOENT, t.windows_unlock(lr(3), rng(0, 9))) << "exact match only";
  EXPECT_TRUE(t.coverage().empty());
}

TEST(FsioLockTable, invalid_requests) {
  auto t = with_clients();
  EXPECT_EQ(-EINVAL, t.add_owner(lr(2), {lr(1), 10, 0, "lo", false}))
    << "below next_row";
  EXPECT_EQ(-EINVAL, t.add_owner(lr(3), {lr(9), 10, 0, "lo", false}))
    << "an unknown client";
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
  EXPECT_EQ(-EINVAL, t.add_owner(lr(4), {lr(1), 10, 0, "lo", false}))
    << "the owner exists";
  ASSERT_EQ(0, t.add_owner(lr(4), {lr(2), 11, 5, "", true}));
  EXPECT_EQ(-ENOENT, t.posix_lock(lr(9), R, rng(0, 1)));
  EXPECT_EQ(-EINVAL, t.posix_lock(lr(3), R, rng(0, 0))) << "POSIX length 0";
  EXPECT_EQ(-EINVAL, t.posix_lock(lr(4), R, rng(0, 1))) << "a Windows owner";
  EXPECT_EQ(-EINVAL, t.windows_lock(lr(3), R, rng(0, 1))) << "a POSIX owner";
  EXPECT_EQ(-EINVAL, t.windows_lock(lr(4), R, lock_range{0, 0, true}))
    << "Windows to end of file";
  const auto max = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(-EINVAL, t.windows_lock(lr(4), R, rng(max, 2))) << "past 2^64 - 1";
  EXPECT_EQ(0, t.windows_lock(lr(4), R, rng(max, 1))) << "the last byte";
  EXPECT_EQ(0, t.posix_lock(lr(3), W, rng(max - 1, 2)));
  EXPECT_EQ(lock_pos::end_of_file(), t.coverage().get_end_off());
}

/* the stored form:  ranges as the protocols give them;  decoding rebuilds
 * the coverage map */
TEST(FsioLockTable, encode_round_trip) {
  for (auto& t : lock_table::generate_test_instances()) {
    ceph::buffer::list bl;
    encode(t, bl);
    lock_table d;
    auto it = bl.cbegin();
    decode(d, it);
    EXPECT_EQ(t, d);
    std::vector<std::tuple<lock_pos, lock_pos, lock_holders>> a, b;
    for (auto&& i : t.coverage()) {
      a.emplace_back(i.get_off(), i.get_len(), i.get_val());
    }
    for (auto&& i : d.coverage()) {
      b.emplace_back(i.get_off(), i.get_len(), i.get_val());
    }
    EXPECT_EQ(a, b);
  }
  /* to end of file survives as a flag */
  auto t = lock_table::generate_test_instances().front();
  const auto& w = t.owners().at(lr(3)).write;
  ASSERT_EQ(1u, w.num_intervals());
  EXPECT_EQ(lock_pos::end_of_file(), w.range_end());
}

TEST(FsioLockTable, remove_client_takes_its_owners) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
  ASSERT_EQ(0, t.add_owner(lr(4), {lr(2), 11, 5, "", true}));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(0, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(4), R, rng(5, 10)));
  t.delegs.push_back({lr(1), lock_deleg::READ});
  t.remove_client(lr(1));
  EXPECT_FALSE(t.owners().contains(lr(3)));
  EXPECT_TRUE(t.delegs.empty());
  EXPECT_EQ((lock_holders{{{lr(4), R}, 1}}), holders_at(t, lock_pos::byte(5)));
  EXPECT_TRUE(holders_at(t, lock_pos::byte(0)).empty());
  t.remove_client(lr(2));
  EXPECT_TRUE(t.empty());
  EXPECT_TRUE(t.coverage().empty());
}

/* the coverage map against a byte-by-byte model, over random POSIX locks
 * and unlocks by three owners:  byte b's holders are the owners holding
 * it;  the boundary before b, those holding b-1 and b in the same type
 * (the interior of one of their locks) */
TEST(FsioLockTable, posix_coverage_against_byte_model) {
  constexpr uint64_t N = 24;
  std::mt19937 rnd(20261209);
  auto t = with_clients();
  for (uint64_t o = 3; o < 6; ++o) {
    ASSERT_EQ(0, t.add_owner(lr(o), {lr(1), o, 0, "lo", false}));
  }
  /* model[o][b]:  0 none, else the lock_type */
  std::map<uint64_t, std::vector<int>> model;
  for (uint64_t o = 3; o < 6; ++o) {
    model[o].assign(N, 0);
  }
  for (int step = 0; step < 4000; ++step) {
    const uint64_t o = 3 + rnd() % 3;
    const uint64_t off = rnd() % N;
    const uint64_t len = 1 + rnd() % (N - off);
    const int op = rnd() % 3;
    if (op == 2) {
      ASSERT_EQ(0, t.posix_unlock(lr(o), rng(off, len)));
    } else {
      ASSERT_EQ(0, t.posix_lock(lr(o), op ? W : R, rng(off, len)));
    }
    for (uint64_t b = off; b < off + len; ++b) {
      model[o][b] = op == 2 ? 0 : static_cast<int>(op ? W : R);
    }
    for (uint64_t b = 0; b < N; ++b) {
      lock_holders byte_h, bound_h;
      for (uint64_t k = 3; k < 6; ++k) {
	if (const int m = model[k][b]) {
	  byte_h[{lr(k), static_cast<lock_type>(m)}] = 1;
	  if (b > 0 && model[k][b - 1] == m) {
	    bound_h[{lr(k), static_cast<lock_type>(m)}] = 1;
	  }
	}
      }
      ASSERT_EQ(byte_h, holders_at(t, lock_pos::byte(b)))
	<< "step " << step << " byte " << b;
      ASSERT_EQ(bound_h, holders_at(t, lock_pos::boundary(b)))
	<< "step " << step << " boundary " << b;
    }
  }
}

/*
 * Every valid POSIX range, by translation.  Positions are affine in the
 * byte (b to 2b+1, its boundary to 2b), so translating ranges by d
 * translates their positions by 2d, and overlap, coalescing and splitting
 * -- which depend only on order and adjacency -- are unchanged.  A window
 * of small offsets and lengths therefore stands for each of its
 * translates;  only the two ends of the space are not translates of the
 * interior:  offset 0, and the top, where boundary(2^64) is end of file
 * and an overflow could occur.  So the same exhaustive checks run on a
 * window at each end:  validity, the positions, the stored form, per-byte
 * and per-boundary coverage, overlap against [MS-FSA]'s formula, and the
 * same-owner algebra (coalesce, split, upgrade).
 */
namespace {

using u128 = unsigned __int128;
constexpr uint64_t K = 6;		// offsets in a window
constexpr uint64_t L = 6;		// lengths 0 .. L-1, and to end of file
constexpr uint64_t MAX = std::numeric_limits<uint64_t>::max();
constexpr u128 TOP = static_cast<u128>(1) << 64;

std::vector<lock_range> window_ranges(uint64_t base)
{
  std::vector<lock_range> v;
  for (uint64_t k = 0; k < K; ++k) {
    const uint64_t off = base + k;
    for (uint64_t len = 0; len < L; ++len) {
      v.push_back({off, len, false});
    }
    v.push_back({off, 0, true});
  }
  return v;
}

/* POSIX validity, stated independently in 128 bits */
bool posix_valid(const lock_range& r)
{
  if (r.to_eof) {
    return r.length == 0;
  }
  return r.length > 0 && static_cast<u128>(r.offset) + r.length <= TOP;
}

bool holds(const lock_range& r, uint64_t b)
{
  return r.offset <= b &&
    (r.to_eof ||
     static_cast<u128>(b) < static_cast<u128>(r.offset) + r.length);
}

/* the bytes a window's ranges can reach, and the last byte */
std::vector<uint64_t> window_bytes(uint64_t base)
{
  boost::container::flat_set<uint64_t> s{MAX};
  for (u128 b = base; b < static_cast<u128>(base) + K + L && b < TOP; ++b) {
    s.insert(static_cast<uint64_t>(b));
  }
  if (base > 0) {
    s.insert(base - 1);
  }
  return {s.begin(), s.end()};
}

/* [MS-FSA] 2.1.4.10, in 128 bits;  {0, 0} conflicts with nothing */
bool ms_fsa_overlap(u128 o1, u128 last1, u128 o2, u128 l2)
{
  if (o2 == 0 && l2 == 0) {
    return false;
  }
  using s128 = __int128;
  const s128 last2 = static_cast<s128>(o2 + l2) - 1;
  return static_cast<s128>(o1) <= last2 &&
    static_cast<s128>(last1) >= static_cast<s128>(o2);
}

void check_window(uint64_t base)
{
  const auto ranges = window_ranges(base);
  const auto bytes = window_bytes(base);
  int valid = 0, pairs = 0;
  for (const auto& r : ranges) {
    SCOPED_TRACE(fmt::format("{{{},{},{}}}", r.offset, r.length, r.to_eof));
    ASSERT_EQ(posix_valid(r), r.valid(false));
    if (!r.valid(false)) {
      continue;
    }
    ++valid;
    /* positions */
    const auto [start, len] = r.posix_interval();
    EXPECT_EQ(2 * static_cast<u128>(r.offset), start.raw());
    const u128 end = r.to_eof ? 2 * TOP :
      2 * (static_cast<u128>(r.offset) + r.length);
    EXPECT_EQ(end, (start + len).raw());
    EXPECT_TRUE(start < start + len);
    EXPECT_LE(start + len, lock_pos::end_of_file());
    /* the stored form */
    auto t = with_clients();
    ASSERT_EQ(0, t.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
    ASSERT_EQ(0, t.posix_lock(lr(3), W, r));
    {
      ceph::buffer::list bl;
      encode(t, bl);
      lock_table d;
      auto it = bl.cbegin();
      decode(d, it);
      ASSERT_EQ(t, d);
      const auto& w = d.owners().at(lr(3)).write;
      ASSERT_EQ(1u, w.num_intervals());
      EXPECT_EQ(start, w.range_start());
      EXPECT_EQ(start + len, w.range_end());
    }
    /* per-byte and per-boundary coverage */
    for (const auto b : bytes) {
      EXPECT_EQ(holds(r, b), !holders_at(t, lock_pos::byte(b)).empty())
	<< "byte " << b;
      const bool interior = b > 0 && holds(r, b - 1) && holds(r, b);
      EXPECT_EQ(interior, !holders_at(t, lock_pos::boundary(b)).empty())
	<< "boundary " << b;
    }
    /* overlap with another owner's [MS-FSA] lock, zero-length included */
    const u128 last1 = r.to_eof ? TOP - 1 :
      static_cast<u128>(r.offset) + r.length - 1;
    for (const auto& w : ranges) {
      if (!w.valid(true)) {
	continue;
      }
      auto u = t;
      ASSERT_EQ(0, u.add_owner(lr(4), {lr(2), 11, 5, "", true}));
      ASSERT_EQ(0, u.windows_lock(lr(4), R, w));
      bool both = false;
      for (auto&& i : u.coverage()) {
	const auto& h = i.get_val();
	both |= h.contains({lr(3), W, false}) &&
	  h.contains({lr(4), R, w.length == 0});
      }
      EXPECT_EQ(ms_fsa_overlap(r.offset, last1, w.offset, w.length), both)
	<< "against [MS-FSA] {" << w.offset << "," << w.length << "}";
    }
    /* the same-owner algebra:  a second range, as a lock of the same
     * type, an unlock, and an upgrade */
    for (const auto& r2 : ranges) {
      if (!r2.valid(false)) {
	continue;
      }
      ++pairs;
      for (const int op : {0, 1, 2}) {
	auto u = with_clients();
	ASSERT_EQ(0, u.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
	ASSERT_EQ(0, u.posix_lock(lr(3), R, r));
	if (op == 0) {
	  ASSERT_EQ(0, u.posix_lock(lr(3), R, r2));
	} else if (op == 1) {
	  ASSERT_EQ(0, u.posix_unlock(lr(3), r2));
	} else {
	  ASSERT_EQ(0, u.posix_lock(lr(3), W, r2));
	}
	auto model = [&](uint64_t b) -> int {
	  if (holds(r2, b)) {
	    return op == 0 ? static_cast<int>(R) :
	      op == 1 ? 0 : static_cast<int>(W);
	  }
	  return holds(r, b) ? static_cast<int>(R) : 0;
	};
	for (const auto b : bytes) {
	  lock_holders byte_h, bound_h;
	  if (const int m = model(b)) {
	    byte_h[{lr(3), static_cast<lock_type>(m)}] = 1;
	    if (b > 0 && model(b - 1) == m) {
	      bound_h[{lr(3), static_cast<lock_type>(m)}] = 1;
	    }
	  }
	  ASSERT_EQ(byte_h, holders_at(u, lock_pos::byte(b)))
	    << "op " << op << " with {" << r2.offset << "," << r2.length
	    << "," << r2.to_eof << "} byte " << b;
	  ASSERT_EQ(bound_h, holders_at(u, lock_pos::boundary(b)))
	    << "op " << op << " with {" << r2.offset << "," << r2.length
	    << "," << r2.to_eof << "} boundary " << b;
	}
	/* coalesced:  no two intervals of one set adjoin */
	const auto& ol = u.owners().at(lr(3));
	for (const auto* s : {&ol.read, &ol.write}) {
	  std::optional<lock_pos> prev_end;
	  for (auto i = s->begin(); i != s->end(); ++i) {
	    if (prev_end) {
	      EXPECT_LT(*prev_end, i.get_start());
	    }
	    prev_end = i.get_start() + i.get_len();
	  }
	}
      }
    }
  }
  /* every offset in the window has a valid range */
  EXPECT_GE(valid, static_cast<int>(K));
  EXPECT_GT(pairs, 0);
}

} // anonymous namespace

TEST(FsioLockRange, bottom_of_space) {
  check_window(0);
}

TEST(FsioLockRange, top_of_space) {
  /* offsets 2^64 - K .. 2^64 - 1:  ranges ending at 2^64, to end of file
   * from the last bytes, and lengths that would pass 2^64 - 1 */
  check_window(MAX - (K - 1));
}

/*
 * L2:  the conflict check.  Every pair of one held lock and one request,
 * each POSIX or [MS-FSA], READ or WRITE, by another owner or (same
 * semantics) the same one, over both windows' ranges (the translation
 * argument above), against [MS-FSA]'s overlap formula and the type rules
 * stated independently
 */
namespace {

/* [MS-FSA] 2.1.4.10 for two ranges, in 128 bits:  Last = Offset + Length
 * - 1, to end of file last byte 2^64 - 1;  {0, 0} conflicts with nothing */
bool fsa_overlap(const lock_range& a, const lock_range& b)
{
  using s128 = __int128;
  auto last = [](const lock_range& r) -> s128 {
    return r.to_eof ? static_cast<s128>(TOP) - 1 :
      static_cast<s128>(r.offset) + r.length - 1;
  };
  if ((a.offset == 0 && a.length == 0 && !a.to_eof) ||
      (b.offset == 0 && b.length == 0 && !b.to_eof)) {
    return false;
  }
  return static_cast<s128>(a.offset) <= last(b) &&
    last(a) >= static_cast<s128>(b.offset);
}

/* the type rules:  §5's table */
bool type_conflict(bool same, bool windows, lock_type held, lock_type req)
{
  if (same) {
    return windows && req == W;
  }
  return req == W || held == W;
}

int grant_into(lock_table& t, const lock_request& q)
{
  auto row = t.find_owner(q.key);
  if (!row) {
    row = t.next_row(q.key.row.incarnation);
    if (int r = t.add_owner(*row, q.key); r < 0) {
      return r;
    }
  }
  return q.key.windows ? t.windows_lock(*row, q.type, q.range) :
    t.posix_lock(*row, q.type, q.range);
}

/* a POSIX range reaching 2^64 is the same lock as to end of file from
 * its offset, and the table reports and stores it so;  an [MS-FSA]
 * record is kept as given */
lock_range canonical(const lock_range& r)
{
  if (!r.to_eof && r.length > 0 &&
      static_cast<u128>(r.offset) + r.length == TOP) {
    return {r.offset, 0, true};
  }
  return r;
}

const lock_owner POSIX_A{lr(1), 10, 0, "a", false};
const lock_owner POSIX_B{lr(1), 10, 0, "b", false};
const lock_owner SMB_A{lr(2), 11, 5, "", true};
const lock_owner SMB_B{lr(2), 11, 6, "", true};

void check_rules_window(uint64_t base)
{
  const auto ranges = window_ranges(base);
  int checks = 0, conflicts = 0;
  for (const bool hw : {false, true}) {
    for (const auto ht : {R, W}) {
      for (const auto& hr : ranges) {
	if (!hr.valid(hw)) {
	  continue;
	}
	auto t = with_clients();
	const auto& hkey = hw ? SMB_A : POSIX_A;
	ASSERT_EQ(0, t.add_owner(lr(3), hkey));
	ASSERT_EQ(0, hw ? t.windows_lock(lr(3), ht, hr) : t.posix_lock(lr(3), ht, hr));
	for (const bool rw : {false, true}) {
	  for (const bool same : {false, true}) {
	    if (same && rw != hw) {
	      continue;			// one owner has one semantics
	    }
	    const auto& rkey = same ? hkey : rw ? SMB_B : POSIX_B;
	    for (const auto rt : {R, W}) {
	      for (const auto& rr : ranges) {
		lock_check c;
		if (!rr.valid(rw)) {
		  ASSERT_EQ(-EINVAL, t.check(rkey, rt, rr, &c));
		  continue;
		}
		ASSERT_EQ(0, t.check(rkey, rt, rr, &c));
		const bool want = fsa_overlap(hr, rr) &&
		  type_conflict(same, rw, ht, rt);
		++checks;
		ASSERT_EQ(want, !c.clear())
		  << "held " << (hw ? "smb " : "posix ") << int(ht) << " {"
		  << hr.offset << "," << hr.length << "," << hr.to_eof
		  << "} requested " << (rw ? "smb " : "posix ") << int(rt)
		  << (same ? " same" : " other") << " {" << rr.offset << ","
		  << rr.length << "," << rr.to_eof << "}";
		if (want) {
		  ++conflicts;
		  EXPECT_EQ(lock_set<lock_row>{lr(3)}, c.blockers);
		  ASSERT_TRUE(c.first);
		  EXPECT_EQ((lock_conflict{lr(3), ht, hw ? hr : canonical(hr)}),
			    *c.first);
		}
	      }
	    }
	  }
	}
      }
    }
  }
  EXPECT_GT(conflicts, 0);
  EXPECT_LT(conflicts, checks);
}

} // anonymous namespace

TEST(FsioLockCheck, rules_bottom_of_space) {
  check_rules_window(0);
}

TEST(FsioLockCheck, rules_top_of_space) {
  check_rules_window(MAX - (K - 1));
}

TEST(FsioLockCheck, every_blocking_owner) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.add_owner(lr(4), SMB_A));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(0, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(4), R, rng(5, 10)));
  lock_check c;
  ASSERT_EQ(0, t.check(POSIX_B, W, rng(0, 20), &c));
  EXPECT_EQ((lock_set<lock_row>{lr(3), lr(4)}), c.blockers);
  ASSERT_EQ(0, t.check(POSIX_B, R, rng(0, 20), &c));
  EXPECT_TRUE(c.clear()) << "shared over shared";
  /* zero-length:  a zero-length request at a zero-length lock's point is
   * clear, at a range's interior point blocked */
  ASSERT_EQ(0, t.windows_lock(lr(4), W, rng(30, 0)));
  ASSERT_EQ(0, t.check(SMB_B, W, rng(30, 0), &c));
  EXPECT_TRUE(c.clear());
  ASSERT_EQ(0, t.windows_lock(lr(4), W, rng(40, 10)));
  ASSERT_EQ(0, t.check(SMB_B, R, rng(45, 0), &c));
  EXPECT_EQ(lock_set<lock_row>{lr(4)}, c.blockers);
  EXPECT_EQ((lock_conflict{lr(4), W, rng(40, 10)}), *c.first);
}

/* `q` with its client, the one at its key's row */
lock_request waiter(const lock_table& t, lock_request q)
{
  q.client = t.clients.at(q.key.row);
  return q;
}

/* (a):  a request is granted as soon as no held lock conflicts, whatever
 * earlier waiters wait for */
TEST(FsioLockWaits, granted_past_an_earlier_waiter) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(0, 10)));
  lock_waits q;
  lock_check c;
  ASSERT_EQ(0, t.check(POSIX_B, W, rng(0, 10), &c));
  ASSERT_EQ(lock_set<lock_row>{lr(3)}, c.blockers);
  ASSERT_EQ(0, q.enqueue(waiter(t, {1, POSIX_B, W, rng(0, 10), c.blockers})));
  /* a reader past the waiting writer */
  const lock_owner reader{lr(1), 10, 0, "c", false};
  ASSERT_EQ(0, t.check(reader, R, rng(0, 10), &c));
  EXPECT_TRUE(c.clear());
  ASSERT_EQ(0, grant_into(t, {2, reader, R, rng(0, 10), {}}));
  const lock_row reader_row = *t.find_owner(reader);
  /* the first reader goes:  the writer is still blocked, now by the
   * second */
  ASSERT_EQ(0, t.posix_unlock(lr(3), rng(0, 10)));
  EXPECT_TRUE(q.wake(t, lr(3), grant_into).empty());
  EXPECT_EQ(lock_set<lock_row>{reader_row}, q.find(1)->blockers);
  ASSERT_EQ(0, t.posix_unlock(reader_row, rng(0, 10)));
  EXPECT_EQ(std::vector<uint64_t>{1}, q.wake(t, reader_row, grant_into));
  EXPECT_TRUE(q.empty());
  lock_check after;
  ASSERT_EQ(0, t.check(reader, R, rng(0, 10), &after));
  EXPECT_FALSE(after.clear()) << "the writer holds it";
}

TEST(FsioLockWaits, arrival_order_and_regrant_checks) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(0, 10)));
  lock_waits q;
  const lock_owner c1{lr(1), 10, 0, "c1", false}, c2{lr(1), 10, 0, "c2", false};
  ASSERT_EQ(0, q.enqueue(waiter(t, {7, c1, W, rng(0, 5), {lr(3)}})));
  ASSERT_EQ(0, q.enqueue(waiter(t, {8, c2, W, rng(2, 5), {lr(3)}})));
  EXPECT_EQ(-EEXIST, q.enqueue(waiter(t, {7, c2, R, rng(0, 1), {lr(3)}})));
  ASSERT_EQ(0, t.posix_unlock(lr(3), rng(0, 10)));
  /* the first is granted;  the second, checked after it, now waits on it */
  EXPECT_EQ(std::vector<uint64_t>{7}, q.wake(t, lr(3), grant_into));
  ASSERT_TRUE(q.find(8));
  EXPECT_EQ(lock_set<lock_row>{*t.find_owner(c1)}, q.find(8)->blockers);
}

TEST(FsioLockWaits, downgrade_wakes_readers) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(0, 10)));
  lock_waits q;
  ASSERT_EQ(0, q.enqueue(waiter(t, {1, POSIX_B, R, rng(0, 10), {lr(3)}})));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(0, 10)));
  EXPECT_EQ(std::vector<uint64_t>{1}, q.wake(t, lr(3), grant_into));
}

TEST(FsioLockWaits, cancel_and_failed_grant) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(0, 10)));
  lock_waits q;
  ASSERT_EQ(0, q.enqueue(waiter(t, {1, POSIX_B, R, rng(0, 10), {lr(3)}})));
  ASSERT_EQ(0, q.enqueue(waiter(t, {2, SMB_B, R, rng(0, 10), {lr(3)}})));
  ASSERT_EQ(0, t.posix_unlock(lr(3), rng(0, 10)));
  /* a grant that fails leaves its request waiting, unchanged */
  auto refuse = [](lock_table&, const lock_request& r) {
    return r.id == 1 ? -ENOLCK : 0;
  };
  EXPECT_EQ(std::vector<uint64_t>{2}, q.wake(t, lr(3), refuse));
  ASSERT_TRUE(q.find(1));
  EXPECT_EQ(lock_set<lock_row>{lr(3)}, q.find(1)->blockers);
  EXPECT_TRUE(q.cancel(1));
  EXPECT_FALSE(q.cancel(1));
  EXPECT_TRUE(q.empty());
}

namespace {

/* `p`'s changes written to `t` as the object class writes them */
void write_plan(lock_table& t, const lock_plan& p)
{
  if (!p.changes) {
    return;
  }
  for (const auto& [row, c] : p.changes->add_clients) {
    ASSERT_EQ(0, t.add_client(row, c));
  }
  for (const auto& [row, key] : p.changes->add_owners) {
    ASSERT_EQ(0, t.add_owner(row, key));
  }
  for (const auto& op : p.changes->lock_ops) {
    ASSERT_EQ(0, t.apply(op));
  }
  for (auto row : p.changes->remove_owners) {
    ASSERT_EQ(0, t.remove_owner(row));
  }
  t.drop_unused();
}

} // anonymous namespace

/* a waiter is checked by its client's row as it is at the wakeup, so its
 * own locks don't block it:  its client had no row when it was queued, or
 * had one, dropped with its last lock, and then gained another */
TEST(FsioLockPlan, a_waiters_own_lock_never_blocks_it) {
  for (const bool had_row : {false, true}) {
    SCOPED_TRACE(had_row);
    lock_client ca, cb;
    ca.owner_type = cb.owner_type =
      static_cast<uint32_t>(lock_owner_type::NFS4_CLIENT);
    ca.incarnation = cb.incarnation = 1;
    ca.client_id = 1;
    cb.client_id = 2;
    const lock_owner a{{}, 1, 0, "o", false}, b{{}, 2, 0, "o", false};
    lock_table t;
    lock_waits w;
    auto run = [&](lock_plan p) {
      write_plan(t, p);
      if (p.waits) {
	w = std::move(*p.waits);
      }
      return p;
    };
    ASSERT_EQ(0, run(plan_lock(t, w, {0, a, R, rng(0, 10), {}, ca})).result);
    if (had_row) {
      ASSERT_EQ(0, run(plan_lock(t, w, {0, b, R, rng(50, 1), {}, cb})).result);
    }
    ASSERT_EQ(-EINPROGRESS,
	      run(plan_lock(t, w, {9, b, W, rng(0, 10), {}, cb})).result);
    const auto queued_row = w.find(9)->key.row;
    EXPECT_EQ(had_row, queued_row.valid());
    if (had_row) {
      ASSERT_EQ(0, run(plan_unlock(t, w, cb, b, rng(50, 1))).result);
      ASSERT_FALSE(t.clients.contains(queued_row)) << "dropped";
    }
    ASSERT_EQ(0, run(plan_lock(t, w, {0, b, R, rng(0, 10), {}, cb})).result);
    ASSERT_FALSE(t.clients.contains(queued_row)) << "at another row";
    const auto p = run(plan_unlock(t, w, ca, a, rng(0, 10)));
    EXPECT_EQ(std::vector<uint64_t>{9}, p.woken);
    EXPECT_TRUE(w.empty());
    ASSERT_EQ(1u, t.owners().size()) << "one owner, its read lock upgraded";
    EXPECT_TRUE(t.owners().begin()->second.read.empty());
    EXPECT_FALSE(t.owners().begin()->second.write.empty());
  }
}

/* a waiter's grant that downgrades what its owner held wakes whom that
 * unblocks, in the same plan */
TEST(FsioLockPlan, a_granted_downgrade_wakes_in_turn) {
  lock_client ca, cb;
  ca.owner_type = cb.owner_type =
    static_cast<uint32_t>(lock_owner_type::NFS4_CLIENT);
  ca.incarnation = cb.incarnation = 1;
  ca.client_id = 1;
  cb.client_id = 2;
  const lock_owner a{{}, 1, 0, "o", false}, b{{}, 2, 0, "o", false};
  lock_table t;
  lock_waits w;
  auto run = [&](lock_plan p) {
    write_plan(t, p);
    if (p.waits) {
      w = std::move(*p.waits);
    }
    return p;
  };
  ASSERT_EQ(0, run(plan_lock(t, w, {0, a, W, rng(0, 1), {}, ca})).result);
  ASSERT_EQ(-EINPROGRESS,
	    run(plan_lock(t, w, {1, b, R, rng(0, 2), {}, cb})).result);
  ASSERT_EQ(0, run(plan_lock(t, w, {0, b, W, rng(1, 2), {}, cb})).result);
  ASSERT_EQ(-EINPROGRESS,
	    run(plan_lock(t, w, {2, a, R, rng(0, 2), {}, ca})).result);
  const auto p = run(plan_unlock(t, w, cb, b, rng(0, 2)));
  EXPECT_EQ((std::vector<uint64_t>{2, 1}), p.woken)
    << "a's read, and then b's, which a's write had blocked";
  EXPECT_TRUE(w.empty());
  EXPECT_TRUE(t.consistent());
  EXPECT_EQ(2u, holders_at(t, lock_pos::byte(0)).size()) << "both read it";
}

/* §6.2, [MS-FSA] 2.1.4.10:  which I/O a mandatory lock blocks */
TEST(FsioLockIo, mandatory_rules) {
  auto t = with_clients();			// both of incarnation 1
  const lock_owner smb{lr(2), 11, 5, "", true, true};
  const lock_owner posix{lr(1), 12, 0, "p", false, true};
  ASSERT_EQ(0, t.add_owner(lr(3), smb));
  ASSERT_EQ(0, t.windows_lock(lr(3), W, rng(10, 10)));
  EXPECT_TRUE(t.has_mandatory());
  /* exclusive:  another open's reads and writes, not its own */
  EXPECT_FALSE(t.io_conflict(1, 11, R, 10, 10));
  EXPECT_FALSE(t.io_conflict(1, 11, W, 10, 10));
  EXPECT_TRUE(t.io_conflict(1, 99, R, 19, 1));
  const auto c = t.io_conflict(1, 99, W, 0, 11);
  ASSERT_TRUE(c);
  EXPECT_EQ((lock_conflict{lr(3), W, rng(10, 10)}), *c);
  EXPECT_TRUE(t.io_conflict(2, 11, W, 10, 1))
    << "another gateway's open of the same number";
  EXPECT_FALSE(t.io_conflict(1, 99, W, 0, 10)) << "up to it";
  EXPECT_FALSE(t.io_conflict(1, 99, W, 20, 10)) << "past it";
  EXPECT_FALSE(t.io_conflict(1, 99, W, 12, 0)) << "no bytes";
  /* shared:  no reads;  every open's writes, an [MS-FSA] owner's own too */
  ASSERT_EQ(0, t.windows_lock(lr(3), R, rng(40, 10)));
  EXPECT_FALSE(t.io_conflict(1, 99, R, 40, 10));
  EXPECT_TRUE(t.io_conflict(1, 99, W, 40, 1));
  EXPECT_TRUE(t.io_conflict(1, 11, W, 49, 1)) << "its own";
  /* a POSIX owner's own shared lock does not block it */
  ASSERT_EQ(0, t.add_owner(lr(4), posix));
  ASSERT_EQ(0, t.posix_lock(lr(4), R, rng(60, 10)));
  EXPECT_FALSE(t.io_conflict(1, 12, W, 60, 10));
  EXPECT_TRUE(t.io_conflict(1, 11, W, 60, 10));
  /* a zero-length lock blocks I/O across its point, not up to it */
  ASSERT_EQ(0, t.windows_lock(lr(3), W, rng(80, 0)));
  EXPECT_TRUE(t.io_conflict(1, 99, W, 79, 2));
  EXPECT_FALSE(t.io_conflict(1, 99, W, 70, 10));
  EXPECT_FALSE(t.io_conflict(1, 99, W, 80, 10));
  /* the last byte, and I/O reaching past it */
  ASSERT_EQ(0, t.windows_lock(lr(3), W, rng(MAX, 1)));
  EXPECT_TRUE(t.io_conflict(1, 99, W, MAX, 1));
  EXPECT_TRUE(t.io_conflict(1, 99, W, MAX - 1, 100));
  EXPECT_FALSE(t.io_conflict(1, 99, W, MAX - 1, 1));
}

/* a lock taken back is the one just granted:  a shared lock over the
 * owner's own exclusive one, which an unlock would take instead */
TEST(FsioLockIo, retract_takes_the_lock_just_granted) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(2), 11, 5, "", true, true}));
  ASSERT_EQ(0, t.windows_lock(lr(3), W, rng(0, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(3), R, rng(0, 10)));
  auto u = t;
  ASSERT_EQ(0, t.apply({lock_op::RETRACT, lr(3), R, rng(0, 10)}));
  EXPECT_EQ((std::vector<windows_record>{{rng(0, 10), W}}),
	    t.owners().at(lr(3)).records);
  EXPECT_TRUE(t.io_conflict(1, 99, R, 0, 1)) << "still exclusive";
  ASSERT_EQ(0, u.apply({lock_op::UNLOCK, lr(3), R, rng(0, 10)}));
  EXPECT_EQ((std::vector<windows_record>{{rng(0, 10), R}}),
	    u.owners().at(lr(3)).records) << "[MS-FSA]'s unlock";
  EXPECT_EQ(-ENOENT, t.apply({lock_op::RETRACT, lr(3), R, rng(0, 10)}));
  ASSERT_EQ(0, t.add_owner(lr(4), {lr(1), 12, 0, "p", false, true}));
  ASSERT_EQ(0, t.posix_lock(lr(4), R, rng(20, 10)));
  ASSERT_EQ(0, t.apply({lock_op::RETRACT, lr(4), R, rng(20, 10)}));
  EXPECT_TRUE(t.owners().at(lr(4)).empty());
}

/* advisory locks block no I/O, beside a mandatory one or alone */
TEST(FsioLockIo, advisory_blocks_nothing) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), {lr(1), 10, 0, "lo", false}));
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(0, 100)));
  EXPECT_FALSE(t.has_mandatory());
  EXPECT_FALSE(t.io_conflict(1, 99, W, 0, 100));
  ASSERT_EQ(0, t.add_owner(lr(4), {lr(2), 11, 5, "", true, true}));
  ASSERT_EQ(0, t.windows_lock(lr(4), W, rng(200, 10)));
  EXPECT_TRUE(t.has_mandatory());
  EXPECT_FALSE(t.io_conflict(1, 99, W, 0, 200));
  EXPECT_TRUE(t.io_conflict(1, 99, W, 0, 201));
  ASSERT_EQ(0, t.remove_owner(lr(4)));
  EXPECT_FALSE(t.has_mandatory());
  /* the flag is the owner's, and stored */
  ASSERT_EQ(0, t.add_owner(lr(5), {lr(2), 11, 5, "", true, true}));
  ASSERT_EQ(0, t.windows_lock(lr(5), W, rng(0, 1)));
  ceph::buffer::list bl;
  encode(t, bl);
  lock_table d;
  auto it = bl.cbegin();
  decode(d, it);
  EXPECT_EQ(t, d);
  EXPECT_TRUE(d.has_mandatory());
}

/* L3a:  the invariant the object class re-checks, and lock_op */
TEST(FsioLockTable, consistent) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.add_owner(lr(4), SMB_A));
  ASSERT_EQ(0, t.posix_lock(lr(3), R, rng(0, 10)));
  ASSERT_EQ(0, t.windows_lock(lr(4), R, rng(5, 10)));
  EXPECT_TRUE(t.consistent()) << "shared over shared";
  ASSERT_EQ(0, t.windows_lock(lr(4), W, rng(20, 0)));
  ASSERT_EQ(0, t.add_owner(lr(5), SMB_B));
  ASSERT_EQ(0, t.windows_lock(lr(5), W, rng(20, 0)));
  EXPECT_TRUE(t.consistent()) << "two zero-length locks at one point";
  ASSERT_EQ(0, t.windows_lock(lr(4), W, rng(30, 5)));
  ASSERT_EQ(0, t.windows_lock(lr(4), R, rng(30, 5)));
  EXPECT_TRUE(t.consistent()) << "one owner's locks stack";
  /* the table's mutators grant without checking:  a conflicting grant
   * leaves it inconsistent */
  ASSERT_EQ(0, t.posix_lock(lr(3), W, rng(8, 1)));
  EXPECT_FALSE(t.consistent());
  ASSERT_EQ(0, t.posix_unlock(lr(3), rng(8, 1)));
  EXPECT_TRUE(t.consistent());
  ASSERT_EQ(0, t.windows_lock(lr(5), R, rng(32, 0)));
  EXPECT_FALSE(t.consistent()) << "a zero-length lock inside an exclusive";
}

TEST(FsioLockTable, lock_op_by_the_owners_semantics) {
  auto t = with_clients();
  ASSERT_EQ(0, t.add_owner(lr(3), POSIX_A));
  ASSERT_EQ(0, t.add_owner(lr(4), SMB_A));
  ASSERT_EQ(0, t.apply({lock_op::LOCK, lr(3), W, rng(0, 10)}));
  ASSERT_EQ(0, t.apply({lock_op::LOCK, lr(4), R, rng(20, 5)}));
  ASSERT_EQ(0, t.apply({lock_op::LOCK, lr(4), R, rng(20, 5)}));
  EXPECT_EQ(2u, t.owners().at(lr(4)).records.size()) << "[MS-FSA] stacks";
  ASSERT_EQ(0, t.apply({lock_op::UNLOCK, lr(3), R, rng(2, 2)}));
  EXPECT_EQ(2u, t.owners().at(lr(3)).write.num_intervals()) << "POSIX splits";
  EXPECT_EQ(-ENOENT, t.apply({lock_op::UNLOCK, lr(4), R, rng(21, 1)}))
    << "[MS-FSA] unlocks exactly";
  EXPECT_EQ(-ENOENT, t.apply({lock_op::LOCK, lr(9), R, rng(0, 1)}));
  EXPECT_EQ(-EINVAL, t.apply({7, lr(3), R, rng(0, 1)})) << "no such op";
  ASSERT_EQ(0, t.apply({lock_op::UNLOCK, lr(3), R, rng(0, 10)}));
  t.drop_unused();
  EXPECT_FALSE(t.owners().contains(lr(3)));
  EXPECT_TRUE(t.owners().contains(lr(4)));
}

/* a delegation's return is its own:  the client's row is the table's to
 * drop, once neither a lock nor a delegation uses it */
TEST(FsioLockPlan, deleg_takes_declines_and_returns) {
  lock_table t;
  const auto c = lock_client::generate_test_instances().front();
  auto p = plan_deleg(t, c, lock_deleg::READ);
  ASSERT_TRUE(p.changes);
  EXPECT_EQ((lock_map<lock_row, lock_client>{{lr(1), c}}), p.changes->add_clients);
  EXPECT_EQ((std::vector<lock_deleg>{{lr(1), lock_deleg::READ}}),
	    p.changes->add_delegs);
  ASSERT_EQ(0, t.add_client(lr(1), c));
  t.delegs.push_back({lr(1), lock_deleg::READ});
  EXPECT_FALSE(plan_deleg(t, c, lock_deleg::READ).changes) << "held already";
  /* (C7) */
  p = plan_deleg(t, c, lock_deleg::WRITE);
  EXPECT_EQ(-EAGAIN, p.result) << "the other type";
  EXPECT_FALSE(p.changes);
  for (const auto type : {lock_deleg::READ, lock_deleg::WRITE}) {
    p = plan_deleg(t, c, type, false);
    EXPECT_EQ(-EAGAIN, p.result) << "through another open";
    EXPECT_FALSE(p.changes);
  }
  p = plan_deleg(t, c, 0);
  ASSERT_TRUE(p.changes);
  EXPECT_EQ((std::vector<lock_deleg>{{lr(1), lock_deleg::READ}}),
	    p.changes->remove_delegs);
  EXPECT_TRUE(p.changes->add_delegs.empty());
  t.delegs.clear();
  EXPECT_FALSE(plan_deleg(t, c, 0).changes) << "returned already";
  t.drop_unused();
  EXPECT_TRUE(t.empty());
}
