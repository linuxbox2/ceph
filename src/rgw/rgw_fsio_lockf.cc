// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/* FSIO's lock table (FSIO_LOCKING_DESIGN.md §3, §5);  CLS-safe, compiled
 * into cls_rgw and cls_rgw_client alike */

#include "rgw_fsio_lockf.h"

#include <algorithm>
#include <cerrno>
#include <limits>

#include "common/ceph_json.h"

namespace rgw::fsio {

std::optional<lock_row> lock_table::find_owner(const lock_owner& key) const
{
  for (const auto& [row, o] : owners_) {
    if (o.key == key) {
      return row;
    }
  }
  return std::nullopt;
}

namespace {

/* a request's coverage, as a lock over `r` would hold it */
std::pair<lock_pos, lock_pos> request_interval(const lock_range& r,
					       bool windows)
{
  if (windows) {
    return r.windows_interval();
  }
  const auto [start, len] = r.posix_interval();
  return {start + lock_pos::span(1), len - lock_pos::span(1)};
}

bool overlaps(lock_pos a, lock_pos al, lock_pos b, lock_pos bl)
{
  return a < b + bl && b < a + al;
}

/* a POSIX set interval [a, a+l) as the range it was given as */
lock_range posix_range(lock_pos a, lock_pos l)
{
  lock_range r;
  r.offset = a.boundary_byte();
  if (a + l == lock_pos::end_of_file()) {
    r.to_eof = true;
  } else {
    r.length = static_cast<uint64_t>(l.raw() / 2);
  }
  return r;
}

} // anonymous namespace

int lock_table::check(const lock_owner& key, lock_type type,
		      const lock_range& r, lock_check* out) const
{
  if (!r.valid(key.windows) ||
      (type != lock_type::READ && type != lock_type::WRITE)) {
    return -EINVAL;
  }
  *out = {};
  const auto self = find_owner(key);
  const bool zero = key.windows && r.length == 0;
  const auto [off, len] = request_interval(r, key.windows);
  const auto [b, e] = coverage_.get_containing_range(off, len);
  for (auto i = b; i != e; ++i) {
    for (const auto& [h, n] : i.get_val()) {
      if (zero && h.zero_length) {
	continue;
      }
      const bool conflict = self && h.owner == *self ?
	key.windows && type == lock_type::WRITE :
	type == lock_type::WRITE || h.type == lock_type::WRITE;
      if (!conflict) {
	continue;
      }
      out->blockers.insert(h.owner);
      if (!out->first) {
	out->first = lock_conflict{h.owner, h.type,
				   lock_over(h, i.get_off(), i.get_len())};
      }
    }
  }
  return 0;
}

std::optional<lock_conflict> lock_table::io_conflict(
  uint64_t incarnation, uint64_t open_id, lock_type access, uint64_t offset,
  uint64_t length) const
{
  if (length == 0) {
    return std::nullopt;
  }
  /* no byte past 2^64 - 1 */
  length = std::min(length - 1,
		    std::numeric_limits<uint64_t>::max() - offset);
  const auto off = lock_pos::byte(offset);
  const auto len =
    lock_pos::span(2 * static_cast<unsigned __int128>(length) + 1);
  const auto [b, e] = coverage_.get_containing_range(off, len);
  for (auto i = b; i != e; ++i) {
    for (const auto& [h, n] : i.get_val()) {
      const auto& key = owners_.at(h.owner).key;
      if (!key.mandatory) {
	continue;
      }
      const auto c = clients.find(key.row);
      const bool own = key.open_id == open_id && c != clients.end() &&
	c->second.incarnation == incarnation;
      const bool conflict = h.type == lock_type::WRITE ? !own :
	access == lock_type::WRITE && (!own || key.windows);
      if (conflict) {
	return lock_conflict{h.owner, h.type,
			     lock_over(h, i.get_off(), i.get_len())};
      }
    }
  }
  return std::nullopt;
}

bool lock_table::has_mandatory() const
{
  return std::any_of(owners_.begin(), owners_.end(), [](const auto& o) {
    return o.second.key.mandatory;
  });
}

lock_range lock_table::lock_over(const lock_holder& h, lock_pos off,
				 lock_pos len) const
{
  const auto& o = owners_.at(h.owner);
  if (!o.key.windows) {
    const auto& s = h.type == lock_type::READ ? o.read : o.write;
    for (auto i = s.begin(); i != s.end(); ++i) {
      const auto a = i.get_start() + lock_pos::span(1);
      if (overlaps(a, i.get_len() - lock_pos::span(1), off, len)) {
	return posix_range(i.get_start(), i.get_len());
      }
    }
  } else {
    for (const auto& w : o.records) {
      if (w.type != h.type || (w.range.length == 0) != h.zero_length) {
	continue;
      }
      const auto [a, al] = w.range.windows_interval();
      if (overlaps(a, al, off, len)) {
	return w.range;
      }
    }
  }
  return {};
}

void lock_table::took_row(const lock_row& row)
{
  auto& n = next_rows[row.incarnation];
  n = std::max(n, row.n + 1);
}

int lock_table::add_client(const lock_row& row, const lock_client& c)
{
  if (!row.valid() || row.incarnation != c.incarnation ||
      row.n < next_row(row.incarnation).n) {
    return -EINVAL;
  }
  clients[row] = c;
  took_row(row);
  return 0;
}

int lock_table::add_owner(const lock_row& row, const lock_owner& key)
{
  auto c = clients.find(key.row);
  if (!row.valid() || c == clients.end() ||
      row.incarnation != c->second.incarnation ||
      row.n < next_row(row.incarnation).n || find_owner(key)) {
    return -EINVAL;
  }
  owners_[row].key = key;
  took_row(row);
  return 0;
}

void lock_table::cover(const lock_holder& h, lock_pos off, lock_pos len,
		       bool add)
{
  const lock_holders v{{h, 1}};
  if (add) {
    coverage_.aggregate_insert(off, len, v);
  } else {
    coverage_.aggregate_erase(off, len, v);
  }
}

void lock_table::cover_posix(const lock_row& owner, lock_type type, lock_pos start,
			     lock_pos len, bool add)
{
  /* [2s, 2e) covers [2s+1, 2e):  the bytes, and the boundaries between
   * them, where another owner's zero-length lock overlaps */
  cover({owner, type, false}, start + lock_pos::span(1),
	len - lock_pos::span(1), add);
}

int lock_table::posix_change(const lock_row& owner, std::optional<lock_type> type,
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

int lock_table::posix_lock(const lock_row& owner, lock_type type,
			   const lock_range& r)
{
  if (type != lock_type::READ && type != lock_type::WRITE) {
    return -EINVAL;
  }
  return posix_change(owner, type, r);
}

int lock_table::posix_unlock(const lock_row& owner, const lock_range& r)
{
  return posix_change(owner, std::nullopt, r);
}

int lock_table::windows_lock(const lock_row& owner, lock_type type,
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
  cover({owner, type, r.length == 0}, off, len, true);
  return 0;
}

int lock_table::windows_unlock(const lock_row& owner, const lock_range& r)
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
  cover({owner, type, r.length == 0}, off, len, false);
  return 0;
}

int lock_table::windows_retract(const lock_row& owner, lock_type type,
				const lock_range& r)
{
  auto o = owners_.find(owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  if (!o->second.key.windows || !r.valid(true)) {
    return -EINVAL;
  }
  auto& recs = o->second.records;
  const auto i = std::find(recs.rbegin(), recs.rend(), windows_record{r, type});
  if (i == recs.rend()) {
    return -ENOENT;
  }
  recs.erase(std::next(i).base());
  const auto [off, len] = r.windows_interval();
  cover({owner, type, r.length == 0}, off, len, false);
  return 0;
}

void lock_table::cover_owner(const lock_row& row, const owner_locks& o, bool add)
{
  for (const auto t : {lock_type::READ, lock_type::WRITE}) {
    const auto& s = t == lock_type::READ ? o.read : o.write;
    for (auto i = s.begin(); i != s.end(); ++i) {
      cover_posix(row, t, i.get_start(), i.get_len(), add);
    }
  }
  for (const auto& w : o.records) {
    const auto [off, len] = w.range.windows_interval();
    cover({row, w.type, w.range.length == 0}, off, len, add);
  }
}

int lock_table::apply(const lock_op& op)
{
  auto o = owners_.find(op.owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  const bool windows = o->second.key.windows;
  switch (op.op) {
  case lock_op::LOCK:
    return windows ? windows_lock(op.owner, op.type, op.range) :
      posix_lock(op.owner, op.type, op.range);
  case lock_op::UNLOCK:
    return windows ? windows_unlock(op.owner, op.range) :
      posix_unlock(op.owner, op.range);
  case lock_op::RETRACT:
    return windows ? windows_retract(op.owner, op.type, op.range) :
      posix_unlock(op.owner, op.range);
  }
  return -EINVAL;
}

void lock_table::drop_unused()
{
  for (auto o = owners_.begin(); o != owners_.end();) {
    o = o->second.empty() ? owners_.erase(o) : std::next(o);
  }
  lock_set<lock_row> used;
  for (const auto& [row, o] : owners_) {
    used.insert(o.key.row);
  }
  for (const auto& d : delegs) {
    used.insert(d.row);
  }
  for (const auto& n : denies) {
    used.insert(n.row);
  }
  for (auto c = clients.begin(); c != clients.end();) {
    c = used.contains(c->first) ? std::next(c) : clients.erase(c);
  }
}

bool lock_table::consistent() const
{
  for (auto&& i : coverage_) {
    const auto& v = i.get_val();
    for (auto a = v.begin(); a != v.end(); ++a) {
      for (auto b = std::next(a); b != v.end(); ++b) {
	const auto& [x, xn] = *a;
	const auto& [y, yn] = *b;
	if (x.owner != y.owner &&
	    (x.type == lock_type::WRITE || y.type == lock_type::WRITE) &&
	    !(x.zero_length && y.zero_length)) {
	  return false;
	}
      }
    }
  }
  return true;
}

int lock_table::remove_owner(const lock_row& owner)
{
  auto o = owners_.find(owner);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  cover_owner(owner, o->second, false);
  owners_.erase(o);
  return 0;
}

int lock_table::move_owner(const lock_row& from, const lock_row& to,
			   const lock_owner& key)
{
  auto o = owners_.find(from);
  if (o == owners_.end()) {
    return -ENOENT;
  }
  auto locks = o->second;
  if (int r = add_owner(to, key); r < 0) {
    return r;
  }
  (void)remove_owner(from);
  locks.key = key;
  locks.reclaimed_from = from.incarnation;
  cover_owner(to, locks, true);
  owners_[to] = std::move(locks);
  return 0;
}

void lock_table::remove_client(const lock_row& row)
{
  clients.erase(row);
  std::erase_if(delegs, [&row](const auto& d) { return d.row == row; });
  std::erase_if(denies, [&row](const auto& n) { return n.row == row; });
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
    v.push_back(posix_range(i.get_start(), i.get_len()));
  }
  return v;
}

} // anonymous namespace

void lock_table::encode(ceph::buffer::list& bl) const
{
  ENCODE_START(1, 1, bl);
  encode(next_rows, bl);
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
    encode(o.reclaimed_from, bl);
  }
  encode(delegs, bl);
  encode(denies, bl);
  ENCODE_FINISH(bl);
}

void lock_table::decode(ceph::buffer::list::const_iterator& bl)
{
  using ceph::buffer::malformed_input;
  DECODE_START(1, bl);
  decode(next_rows, bl);
  decode(clients, bl);
  for (const auto& [row, c] : clients) {
    if (!row.valid() || row.incarnation != c.incarnation ||
	row.n >= next_row(row.incarnation).n) {
      throw malformed_input("lock_table: an invalid client row");
    }
  }
  owners_.clear();
  coverage_ = lock_coverage{};
  uint32_t n;
  decode(n, bl);
  for (uint32_t k = 0; k < n; ++k) {
    lock_row row;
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
    decode(o.reclaimed_from, bl);
    if (!row.valid() || row.n >= next_row(row.incarnation).n ||
	owners_.contains(row)) {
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

namespace {

std::optional<lock_row> client_row(const lock_table& t, const lock_client& c)
{
  for (const auto& [row, rc] : t.clients) {
    if (rc == c) {
      return row;
    }
  }
  return std::nullopt;
}

} // anonymous namespace

int lock_waits::enqueue(lock_request r)
{
  if (find(r.id)) {
    return -EEXIST;
  }
  queue.push_back(std::move(r));
  return 0;
}

bool lock_waits::cancel(uint64_t id)
{
  return std::erase_if(queue, [id](const auto& q) { return q.id == id; }) > 0;
}

const lock_request* lock_waits::find(uint64_t id) const
{
  auto i = std::find_if(queue.begin(), queue.end(),
			[id](const auto& q) { return q.id == id; });
  return i == queue.end() ? nullptr : &*i;
}

std::vector<uint64_t> lock_waits::wake(
  lock_table& t, lock_row owner,
  fu2::function_view<int(lock_table&, const lock_request&)> grant)
{
  std::vector<uint64_t> granted;
  for (auto i = queue.begin(); i != queue.end();) {
    if (!i->blockers.contains(owner)) {
      ++i;
      continue;
    }
    /* its client may have gained a row since, or lost it and gained
     * another:  by a stale one its own locks would be another owner's */
    i->key.row = client_row(t, i->client).value_or(lock_row{});
    lock_check c;
    if (t.check(i->key, i->type, i->range, &c) < 0) {
      ++i;				// enqueued valid;  never here
      continue;
    }
    if (!c.clear()) {
      i->blockers = std::move(c.blockers);
      ++i;
      continue;
    }
    if (grant(t, *i) < 0) {
      ++i;
      continue;
    }
    granted.push_back(i->id);
    i = queue.erase(i);
  }
  return granted;
}

namespace {

/* the owner's row, its client and it added to `t` and `d` when new, at
 * the client's incarnation's next rows */
lock_row stage_owner(lock_table& t, lock_changes& d, const lock_client& c,
		     lock_owner key)
{
  auto row = client_row(t, c);
  if (!row) {
    row = t.next_row(c.incarnation);
    (void)t.add_client(*row, c);	// a fresh row of its incarnation
    d.add_clients[*row] = c;
  }
  key.row = *row;
  if (auto o = t.find_owner(key)) {
    return *o;
  }
  const auto orow = t.next_row(c.incarnation);
  (void)t.add_owner(orow, key);		// a fresh row, a known client
  d.add_owners[orow] = key;
  return orow;
}

} // anonymous namespace

/* §5, (a):  the waiters `owner`'s shrinking unblocks, granted into `t`
 * and `d` -- a notify waiter only told, nothing granted;  their ids
 * appended to `woken`.  A grant may itself shrink what its owner held (a
 * downgrade), so each owner granted to is taken in turn */
void wake_into(lock_table& t, lock_changes& d, lock_waits& w,
	       const lock_row& owner, std::vector<uint64_t>& woken)
{
  std::vector<lock_row> shrank{owner};
  for (size_t i = 0; i < shrank.size(); ++i) {
    auto ids = w.wake(t, shrank[i], [&](lock_table& tt, const lock_request& q) {
      if (q.notify) {
	return 0;			// told, not granted:  it asks again
      }
      const auto orow = stage_owner(tt, d, q.client, q.key);
      const lock_op op{lock_op::LOCK, orow, q.type, q.range};
      if (int e = tt.apply(op); e < 0) {
	return e;
      }
      d.lock_ops.push_back(op);
      shrank.push_back(orow);
      return 0;
    });
    woken.insert(woken.end(), ids.begin(), ids.end());
  }
}


lock_plan plan_lock(lock_table t, const lock_waits& w, lock_request q)
{
  lock_plan p;
  q.key.row = client_row(t, q.client).value_or(lock_row{});
  lock_check chk;
  if (int e = t.check(q.key, q.type, q.range, &chk); e < 0) {
    p.result = e;
    return p;
  }
  if (!chk.clear()) {
    p.conflict = chk.first;
    if (!q.id) {
      p.result = -EAGAIN;
      return p;
    }
    auto staged = w;
    q.blockers = std::move(chk.blockers);
    if (int e = staged.enqueue(std::move(q)); e < 0) {
      p.result = e;
      return p;
    }
    p.waits = std::move(staged);
    p.result = -EINPROGRESS;
    return p;
  }
  lock_changes d;
  const auto orow = stage_owner(t, d, q.client, q.key);
  d.lock_ops.push_back({lock_op::LOCK, orow, q.type, q.range});
  if (int e = t.apply(d.lock_ops.back()); e < 0) {
    p.result = e;
    return p;
  }
  /* the owner's own lock may have shrunk what it held (a downgrade) */
  p.waits = w;
  wake_into(t, d, *p.waits, orow, p.woken);
  p.changes = std::move(d);
  return p;
}

namespace {
lock_plan plan_removal(lock_table t, const lock_waits& w,
		       const lock_client& client, lock_owner key, uint8_t op,
		       lock_type type, const lock_range& r)
{
  lock_plan p;
  key.row = client_row(t, client).value_or(lock_row{});
  const auto orow = t.find_owner(key);
  if (!orow) {
    p.result = key.windows ? -ENOENT : 0;	// POSIX:  nothing held there
    return p;
  }
  lock_changes d;
  d.lock_ops.push_back({op, *orow, type, r});
  if (int e = t.apply(d.lock_ops.back()); e < 0) {
    p.result = e;
    return p;
  }
  p.waits = w;
  wake_into(t, d, *p.waits, *orow, p.woken);
  p.changes = std::move(d);
  return p;
}

} // anonymous namespace

lock_plan plan_unlock(lock_table t, const lock_waits& w,
		      const lock_client& client, lock_owner key,
		      const lock_range& r)
{
  return plan_removal(std::move(t), w, client, std::move(key),
		      lock_op::UNLOCK, lock_type::READ, r);
}

lock_plan plan_retract(lock_table t, const lock_waits& w,
		       const lock_client& client, lock_owner key,
		       lock_type type, const lock_range& r)
{
  return plan_removal(std::move(t), w, client, std::move(key),
		      lock_op::RETRACT, type, r);
}

lock_plan plan_release(lock_table t, const lock_waits& w,
		       uint64_t incarnation, uint64_t open_id)
{
  lock_plan p;
  p.waits = w;
  /* its queued requests, gone:  no GRANT after the close */
  for (const auto& q : w.requests()) {
    if (q.key.open_id == open_id) {
      p.cancelled.push_back(q.id);
    }
  }
  for (auto id : p.cancelled) {
    p.waits->cancel(id);
  }
  std::vector<lock_row> released;
  for (const auto& [row, ol] : t.owners()) {
    auto ci = t.clients.find(ol.key.row);
    if (ol.key.open_id == open_id && ci != t.clients.end() &&
	ci->second.incarnation == incarnation) {
      released.push_back(row);
    }
  }
  if (released.empty()) {
    return p;
  }
  lock_changes d;
  for (auto row : released) {
    d.remove_owners.push_back(row);
    (void)t.remove_owner(row);
  }
  for (auto row : released) {
    wake_into(t, d, *p.waits, row, p.woken);
  }
  p.changes = std::move(d);
  return p;
}

lock_plan plan_queue(const lock_table& t, const lock_waits& w,
		     lock_request q, lock_set<lock_row> blockers)
{
  lock_plan p;
  q.key.row = client_row(t, q.client).value_or(lock_row{});
  q.blockers = std::move(blockers);
  auto staged = w;
  if (int e = staged.enqueue(std::move(q)); e < 0) {
    p.result = e;
    return p;
  }
  p.waits = std::move(staged);
  p.result = -EINPROGRESS;
  return p;
}

lock_plan plan_wake(lock_table t, const lock_waits& w)
{
  lock_plan p;
  lock_set<lock_row> blockers;
  for (const auto& q : w.requests()) {
    blockers.insert(q.blockers.begin(), q.blockers.end());
  }
  p.waits = w;
  lock_changes d;
  for (auto row : blockers) {
    wake_into(t, d, *p.waits, row, p.woken);
  }
  if (!d.lock_ops.empty()) {
    p.changes = std::move(d);
  }
  return p;
}

bool waits_on_others(const lock_table& t, const lock_waits& w,
		     uint64_t incarnation)
{
  for (const auto& q : w.requests()) {
    for (const auto& row : q.blockers) {
      if (row.incarnation != incarnation && t.owners().contains(row)) {
	return true;
      }
    }
  }
  return false;
}

lock_plan plan_deleg(const lock_table& t, const lock_client& client,
		     uint8_t type, bool holder)
{
  lock_plan p;
  auto row = client_row(t, client);
  std::optional<lock_deleg> held;
  for (const auto& d : t.delegs) {
    if (row && d.row == *row) {
      held = d;
    }
  }
  if (type && held && (!holder || held->type != type)) {
    p.result = -EAGAIN;			// (C7)
    return p;
  }
  if (type == (held ? held->type : 0)) {
    return p;				// held, or returned, already
  }
  lock_changes d;
  if (held) {
    d.remove_delegs.push_back(*held);
  }
  if (type) {
    if (!row) {
      row = t.next_row(client.incarnation);
      d.add_clients[*row] = client;
    }
    d.add_delegs.push_back({*row, type});
  }
  p.changes = std::move(d);
  return p;
}

lock_plan plan_deny(const lock_table& t, const lock_client& client,
		    uint64_t open_id, uint8_t deny, const std::string& owner)
{
  lock_plan p;
  auto row = client_row(t, client);
  std::optional<lock_deny> held;
  for (const auto& n : t.denies) {
    if (row && n.row == *row && n.open_id == open_id) {
      held = n;
    }
  }
  if (deny == (held ? held->deny : 0)) {
    return p;				// denied, or not, already
  }
  lock_changes d;
  if (held) {
    d.remove_denies.push_back(*held);
  }
  if (deny) {
    if (!row) {
      row = t.next_row(client.incarnation);
      d.add_clients[*row] = client;
    }
    d.add_denies.push_back({*row, open_id, deny, owner,
			    held ? held->reclaimed_from : 0});
  }
  p.changes = std::move(d);
  return p;
}

void lock_row::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
  encode_json("n", n, f);
}

std::list<lock_row> lock_row::generate_test_instances()
{
  std::list<lock_row> o;
  o.push_back(lock_row{1, 2});
  o.emplace_back();
  return o;
}

void lock_conflict::dump(ceph::Formatter *f) const
{
  encode_json("owner", owner, f);
  encode_json("type", static_cast<int>(type), f);
  encode_json("range", range, f);
}

std::list<lock_conflict> lock_conflict::generate_test_instances()
{
  std::list<lock_conflict> o;
  o.push_back(lock_conflict{{1, 3}, lock_type::WRITE, {10, 5, false}});
  o.emplace_back();
  return o;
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
  o.push_back(lock_deleg{{1, 1}, lock_deleg::WRITE});
  o.emplace_back();
  return o;
}

void lock_deny::dump(ceph::Formatter *f) const
{
  encode_json("row", row, f);
  encode_json("open_id", open_id, f);
  encode_json("deny", static_cast<int>(deny), f);
  encode_json("owner", owner, f);
  encode_json("reclaimed_from", reclaimed_from, f);
}

std::list<lock_deny> lock_deny::generate_test_instances()
{
  std::list<lock_deny> o;
  o.push_back(lock_deny{{1, 1}, 2, lock_deny::WRITE_MAND, "oo", 3});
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

void lock_op::dump(ceph::Formatter *f) const
{
  encode_json("op", static_cast<int>(op), f);
  encode_json("owner", owner, f);
  encode_json("type", static_cast<int>(type), f);
  encode_json("range", range, f);
}

std::list<lock_op> lock_op::generate_test_instances()
{
  std::list<lock_op> o;
  o.push_back(lock_op{lock_op::LOCK, {1, 3}, lock_type::WRITE, {10, 5, false}});
  o.push_back(lock_op{lock_op::UNLOCK, {1, 3}, lock_type::READ, {0, 0, true}});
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
  encode_json("mandatory", mandatory, f);
  encode_json("open_owner", open_owner, f);
}

std::list<lock_owner> lock_owner::generate_test_instances()
{
  std::list<lock_owner> o;
  o.push_back(lock_owner{{1, 1}, 2, 0, "lockowner", false});
  o.push_back(lock_owner{{1, 1}, 3, 7, "", true, true});
  o.emplace_back();
  return o;
}

void lock_table::dump(ceph::Formatter *f) const
{
  encode_json("next_rows", next_rows, f);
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
    encode_json("reclaimed_from", o.reclaimed_from, f);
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
  t.add_client({1, 1}, c.front());
  t.add_client({1, 2}, *std::next(c.begin()));
  t.add_owner({1, 3}, lock_owner{{1, 1}, 2, 0, "lockowner", false});
  t.posix_lock({1, 3}, lock_type::READ, lock_range{0, 10, false});
  t.posix_lock({1, 3}, lock_type::WRITE, lock_range{100, 0, true});
  t.add_owner({1, 4}, lock_owner{{1, 2}, 3, 7, "", true});
  t.windows_lock({1, 4}, lock_type::READ, lock_range{20, 0, false});
  t.windows_lock({1, 4}, lock_type::WRITE, lock_range{30, 5, false});
  t.delegs.push_back({{1, 1}, lock_deleg::READ});
  t.denies.push_back({{1, 1}, 3, lock_deny::WRITE});
  o.push_back(std::move(t));
  o.emplace_back();
  return o;
}

} // namespace rgw::fsio
