// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/* FSIO's lock table (FSIO_LOCKING_DESIGN.md §3, §5);  CLS-safe, compiled
 * into cls_rgw and cls_rgw_client alike */

#include "rgw_fsio_lockf.h"

#include <algorithm>
#include <cerrno>

#include "common/ceph_json.h"

namespace rgw::fsio {

std::optional<uint64_t> lock_table::find_owner(const lock_owner& key) const
{
  for (const auto& [row, o] : owners_) {
    if (o.key == key) {
      return row;
    }
  }
  return std::nullopt;
}

int lock_table::add_owner(uint64_t row, const lock_owner& key)
{
  if (row < next_row || !clients.contains(key.row) || find_owner(key)) {
    return -EINVAL;
  }
  owners_[row].key = key;
  next_row = row + 1;
  return 0;
}

void lock_table::cover(uint64_t owner, lock_type type, lock_pos off,
		       lock_pos len, bool add)
{
  const lock_holders v{{lock_holder{owner, type}, 1}};
  if (add) {
    coverage_.aggregate_insert(off, len, v);
  } else {
    coverage_.aggregate_erase(off, len, v);
  }
}

void lock_table::cover_posix(uint64_t owner, lock_type type, lock_pos start,
			     lock_pos len, bool add)
{
  /* [2s, 2e) covers [2s+1, 2e):  the bytes, and the boundaries between
   * them, where another owner's zero-length lock overlaps */
  cover(owner, type, start + lock_pos::span(1), len - lock_pos::span(1), add);
}

int lock_table::posix_change(uint64_t owner, std::optional<lock_type> type,
			     const lock_range& r)
{
  auto o = owners_.find(owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  if (o->second.key.windows || !r.valid(false)) {
    return -EINVAL;
  }
  auto& ol = o->second;
  const auto [lo, len] = r.posix_interval();
  const auto hi = lo + len;
  /* the owner's intervals the change can touch -- overlapping, or
   * adjoining and so merged -- come out of the coverage map, and the
   * hull they span goes back in after the change */
  auto hlo = lo;
  auto hhi = hi;
  for (const auto t : {lock_type::READ, lock_type::WRITE}) {
    auto& s = t == lock_type::READ ? ol.read : ol.write;
    for (auto i = s.begin(); i != s.end(); ++i) {
      const auto a = i.get_start();
      const auto b = a + i.get_len();
      if (b < lo || hi < a) {
	continue;
      }
      hlo = std::min(hlo, a);
      hhi = std::max(hhi, b);
      cover_posix(owner, t, a, i.get_len(), false);
    }
  }
  ol.read.erase(lo, len);
  ol.write.erase(lo, len);
  if (type) {
    (*type == lock_type::READ ? ol.read : ol.write).union_insert(lo, len);
  }
  for (const auto t : {lock_type::READ, lock_type::WRITE}) {
    const auto& s = t == lock_type::READ ? ol.read : ol.write;
    for (auto i = s.begin(); i != s.end(); ++i) {
      const auto a = i.get_start();
      if (hlo <= a && a + i.get_len() <= hhi) {
	cover_posix(owner, t, a, i.get_len(), true);
      }
    }
  }
  return 0;
}

int lock_table::posix_lock(uint64_t owner, lock_type type,
			   const lock_range& r)
{
  if (type != lock_type::READ && type != lock_type::WRITE) {
    return -EINVAL;
  }
  return posix_change(owner, type, r);
}

int lock_table::posix_unlock(uint64_t owner, const lock_range& r)
{
  return posix_change(owner, std::nullopt, r);
}

int lock_table::windows_lock(uint64_t owner, lock_type type,
			     const lock_range& r)
{
  auto o = owners_.find(owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  if (!o->second.key.windows || !r.valid(true) ||
      (type != lock_type::READ && type != lock_type::WRITE)) {
    return -EINVAL;
  }
  o->second.records.push_back({r, type});
  const auto [off, len] = r.windows_interval();
  cover(owner, type, off, len, true);
  return 0;
}

int lock_table::windows_unlock(uint64_t owner, const lock_range& r)
{
  auto o = owners_.find(owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  if (!o->second.key.windows || !r.valid(true)) {
    return -EINVAL;
  }
  auto& recs = o->second.records;
  auto i = std::find(recs.begin(), recs.end(),
		     windows_record{r, lock_type::WRITE});
  if (i == recs.end()) {
    auto j = std::find(recs.rbegin(), recs.rend(),
		       windows_record{r, lock_type::READ});
    if (j == recs.rend()) {
      return -ENOENT;
    }
    i = std::next(j).base();
  }
  const auto type = i->type;
  recs.erase(i);
  const auto [off, len] = r.windows_interval();
  cover(owner, type, off, len, false);
  return 0;
}

void lock_table::cover_owner(uint64_t row, const owner_locks& o, bool add)
{
  for (const auto t : {lock_type::READ, lock_type::WRITE}) {
    const auto& s = t == lock_type::READ ? o.read : o.write;
    for (auto i = s.begin(); i != s.end(); ++i) {
      cover_posix(row, t, i.get_start(), i.get_len(), add);
    }
  }
  for (const auto& w : o.records) {
    const auto [off, len] = w.range.windows_interval();
    cover(row, w.type, off, len, add);
  }
}

int lock_table::remove_owner(uint64_t owner)
{
  auto o = owners_.find(owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  cover_owner(owner, o->second, false);
  owners_.erase(o);
  return 0;
}

void lock_table::remove_client(uint64_t row)
{
  clients.erase(row);
  std::erase_if(delegs, [row](const auto& d) { return d.row == row; });
  for (auto o = owners_.begin(); o != owners_.end();) {
    if (o->second.key.row == row) {
      cover_owner(o->first, o->second, false);
      o = owners_.erase(o);
    } else {
      ++o;
    }
  }
}

namespace {

/* a POSIX set as stored:  the ranges the protocols give (§3) */
std::vector<lock_range> posix_ranges(const owner_locks::posix_set& s)
{
  std::vector<lock_range> v;
  for (auto i = s.begin(); i != s.end(); ++i) {
    const auto a = i.get_start();
    const auto b = a + i.get_len();
    lock_range r;
    r.offset = a.boundary_byte();
    if (b == lock_pos::end_of_file()) {
      r.to_eof = true;
    } else {
      r.length = static_cast<uint64_t>(i.get_len().raw() / 2);
    }
    v.push_back(r);
  }
  return v;
}

} // anonymous namespace

void lock_table::encode(ceph::buffer::list& bl) const
{
  ENCODE_START(1, 1, bl);
  encode(next_row, bl);
  encode(clients, bl);
  encode(static_cast<uint32_t>(owners_.size()), bl);
  for (const auto& [row, o] : owners_) {
    encode(row, bl);
    encode(o.key, bl);
    encode(posix_ranges(o.read), bl);
    encode(posix_ranges(o.write), bl);
    encode(static_cast<uint32_t>(o.records.size()), bl);
    for (const auto& w : o.records) {
      encode(w.range, bl);
      encode(static_cast<uint8_t>(w.type), bl);
    }
  }
  encode(delegs, bl);
  encode(denies, bl);
  ENCODE_FINISH(bl);
}

void lock_table::decode(ceph::buffer::list::const_iterator& bl)
{
  using ceph::buffer::malformed_input;
  DECODE_START(1, bl);
  decode(next_row, bl);
  decode(clients, bl);
  owners_.clear();
  coverage_ = lock_coverage{};
  uint32_t n;
  decode(n, bl);
  for (uint32_t k = 0; k < n; ++k) {
    uint64_t row;
    lock_owner key;
    std::vector<lock_range> read, write;
    decode(row, bl);
    decode(key, bl);
    decode(read, bl);
    decode(write, bl);
    owner_locks o;
    o.key = key;
    for (auto [s, rs] : {std::pair{&o.read, &read},
			 std::pair{&o.write, &write}}) {
      for (const auto& r : *rs) {
	if (key.windows || !r.valid(false)) {
	  throw malformed_input("lock_table: an invalid POSIX range");
	}
	const auto [a, l] = r.posix_interval();
	s->union_insert(a, l);
      }
    }
    uint32_t m;
    decode(m, bl);
    for (uint32_t j = 0; j < m; ++j) {
      windows_record w;
      uint8_t t;
      decode(w.range, bl);
      decode(t, bl);
      w.type = static_cast<lock_type>(t);
      if (!key.windows || !w.range.valid(true) ||
	  (w.type != lock_type::READ && w.type != lock_type::WRITE)) {
	throw malformed_input("lock_table: an invalid Windows lock");
      }
      o.records.push_back(w);
    }
    if (row >= next_row || owners_.contains(row)) {
      throw malformed_input("lock_table: an invalid owner row");
    }
    owners_[row] = std::move(o);
  }
  decode(delegs, bl);
  decode(denies, bl);
  DECODE_FINISH(bl);
  for (const auto& [row, o] : owners_) {
    cover_owner(row, o, true);
  }
}

void lock_client::dump(ceph::Formatter *f) const
{
  encode_json("owner_type", owner_type, f);
  encode_json("incarnation", incarnation, f);
  encode_json("client_id", client_id, f);
  encode_json("client", client, f);
  encode_json("client_owner", client_owner, f);
}

std::list<lock_client> lock_client::generate_test_instances()
{
  std::list<lock_client> o;
  lock_client i;
  i.owner_type = static_cast<uint32_t>(lock_owner_type::NFS4_CLIENT);
  i.incarnation = 1;
  i.client_id = 2;
  i.client_owner = "Linux NFSv4.1 host";
  o.push_back(std::move(i));
  lock_client n;
  n.owner_type = static_cast<uint32_t>(lock_owner_type::NLM);
  n.incarnation = 1;
  n.client = "host.example";
  o.push_back(std::move(n));
  o.emplace_back();
  return o;
}

void lock_deleg::dump(ceph::Formatter *f) const
{
  encode_json("row", row, f);
  encode_json("type", static_cast<int>(type), f);
}

std::list<lock_deleg> lock_deleg::generate_test_instances()
{
  std::list<lock_deleg> o;
  o.push_back(lock_deleg{1, lock_deleg::WRITE});
  o.emplace_back();
  return o;
}

void lock_deny::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
  encode_json("open_id", open_id, f);
  encode_json("deny", static_cast<int>(deny), f);
}

std::list<lock_deny> lock_deny::generate_test_instances()
{
  std::list<lock_deny> o;
  o.push_back(lock_deny{1, 2, lock_deny::WRITE_MAND});
  o.emplace_back();
  return o;
}

void lock_range::dump(ceph::Formatter *f) const
{
  encode_json("offset", offset, f);
  encode_json("length", length, f);
  encode_json("to_eof", to_eof, f);
}

std::list<lock_range> lock_range::generate_test_instances()
{
  std::list<lock_range> o;
  o.push_back(lock_range{10, 5, false});
  o.push_back(lock_range{20, 0, true});
  o.emplace_back();
  return o;
}

void lock_owner::dump(ceph::Formatter *f) const
{
  encode_json("row", row, f);
  encode_json("open_id", open_id, f);
  encode_json("owner_id", owner_id, f);
  encode_json("owner", owner, f);
  encode_json("windows", windows, f);
}

std::list<lock_owner> lock_owner::generate_test_instances()
{
  std::list<lock_owner> o;
  o.push_back(lock_owner{1, 2, 0, "lockowner", false});
  o.push_back(lock_owner{1, 3, 7, "", true});
  o.emplace_back();
  return o;
}

void lock_table::dump(ceph::Formatter *f) const
{
  encode_json("next_row", next_row, f);
  f->open_array_section("clients");
  for (const auto& [row, c] : clients) {
    f->open_object_section("client");
    encode_json("row", row, f);
    encode_json("client", c, f);
    f->close_section();
  }
  f->close_section();
  f->open_array_section("owners");
  for (const auto& [row, o] : owners_) {
    f->open_object_section("owner");
    encode_json("row", row, f);
    encode_json("key", o.key, f);
    encode_json("read", posix_ranges(o.read), f);
    encode_json("write", posix_ranges(o.write), f);
    f->open_array_section("records");
    for (const auto& w : o.records) {
      f->open_object_section("record");
      encode_json("range", w.range, f);
      encode_json("type", static_cast<int>(w.type), f);
      f->close_section();
    }
    f->close_section();
    f->close_section();
  }
  f->close_section();
  encode_json("delegs", delegs, f);
  encode_json("denies", denies, f);
}

std::list<lock_table> lock_table::generate_test_instances()
{
  std::list<lock_table> o;
  lock_table t;
  const auto c = lock_client::generate_test_instances();
  t.clients[1] = c.front();
  t.clients[2] = *std::next(c.begin());
  t.next_row = 3;
  t.add_owner(3, lock_owner{1, 2, 0, "lockowner", false});
  t.posix_lock(3, lock_type::READ, lock_range{0, 10, false});
  t.posix_lock(3, lock_type::WRITE, lock_range{100, 0, true});
  t.add_owner(4, lock_owner{2, 3, 7, "", true});
  t.windows_lock(4, lock_type::READ, lock_range{20, 0, false});
  t.windows_lock(4, lock_type::WRITE, lock_range{30, 5, false});
  t.delegs.push_back({1, lock_deleg::READ});
  t.denies.push_back({1, 3, lock_deny::WRITE});
  o.push_back(std::move(t));
  o.emplace_back();
  return o;
}

} // namespace rgw::fsio
