// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include <algorithm>
#include <iterator>
#include <utility>

#include <boost/container/flat_map.hpp>

#include "rgw_fsio_lock.h"
#include "rgw_fsio_incarnations.h"

#include <boost/system/errc.hpp>

#include "common/async/blocked_completion.h"
#include "common/dout.h"
#include "common/dout_fmt.h"
#include "common/error_code.h"
#include "neorados/cls/rgw_fsio.h"
#include "rgw_fsio_watch.h"

#define dout_subsys ceph_subsys_rgw

namespace sys = boost::system;

namespace rgw::fsio {

namespace {
/* a read of the lock record:  0 with `bl` empty, none there */
int lockf_read_result(sys::error_code ec)
{
  if (ec == sys::errc::no_such_file_or_directory ||
      ec == sys::errc::no_message_available) {
    return 0;
  }
  return ceph::from_error_code(ec);
}
} // anonymous namespace

void MandatoryLocks::apply(uint64_t n, int r, const ceph::buffer::list& bl)
{
  std::shared_ptr<const lock_table> t;
  if (r == 0 && bl.length()) {
    try {
      cls_rgw_fsio_lockf l;
      auto it = bl.cbegin();
      decode(l, it);
      if (l.table.has_mandatory()) {
	t = std::make_shared<const lock_table>(std::move(l.table));
      }
    } catch (const ceph::buffer::error&) {
      r = -EIO;
    }
  }
  std::lock_guard l{mtx};
  if (r < 0) {
    /* what it might have shown is not known;  a later read may have */
    if (n > applied) {
      unread = true;
      any = true;
    }
    return;
  }
  if (n < applied) {
    return;			// one begun since has applied
  }
  applied = n;
  unread = false;
  table = std::move(t);
  any = table != nullptr;
}

int MandatoryLocks::refresh()
{
  const uint64_t n = ++begun;
  ceph::buffer::list bl;
  sys::error_code ec;
  rados.execute(neorados::Object{oid}, ioc,
		neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl),
		nullptr, ceph::async::use_blocked[ec]);
  const int r = lockf_read_result(ec);
  apply(n, r, bl);
  return r;
}

void MandatoryLocks::confirm(Reply reply)
{
  const uint64_t n = ++begun;
  auto bl = std::make_unique<ceph::buffer::list>();
  auto* out = bl.get();
  rados.execute(
    neorados::Object{oid}, ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", out), nullptr,
    [self = shared_from_this(), n, bl = std::move(bl),
     reply = std::move(reply)](sys::error_code ec) mutable {
      const int r = lockf_read_result(ec);
      self->apply(n, r, *bl);
      if (r < 0) {
	reply(r);
	return;
      }
      std::unique_lock l{self->mtx};
      self->later.push_back(std::move(reply));
      self->drain(l);
    });
}

/* with no drain under way, begins one for those in `later`;  answers those
 * whose I/O is done */
void MandatoryLocks::drain(std::unique_lock<std::mutex>& l)
{
  std::vector<Reply> done;
  for (;;) {
    if (!draining) {
      if (later.empty()) {
	break;
      }
      waiting = std::exchange(later, {});
      /* then the slot turned, then the old one's count read:  release()
       * takes its I/O off first, and then looks at draining */
      draining = true;
      slot = 1 - slot;
    }
    if (admitted[1 - slot] != 0) {
      break;
    }
    draining = false;
    std::move(waiting.begin(), waiting.end(), std::back_inserter(done));
    waiting.clear();
  }
  l.unlock();
  for (auto& r : done) {
    r(0);
  }
}

bool MandatoryLocks::conflicts(uint64_t incarnation, uint64_t open_id,
			       lock_type access, uint64_t ofs,
			       uint64_t length, bool* must_read)
{
  std::shared_ptr<const lock_table> t;
  {
    std::lock_guard l{mtx};
    *must_read = unread;
    t = table;
  }
  return *must_read ||
    (t && t->io_conflict(incarnation, open_id, access, ofs, length));
}

std::optional<uint32_t> MandatoryLocks::admit(uint64_t incarnation,
					      uint64_t open_id,
					      lock_type access, uint64_t ofs,
					      uint64_t length)
{
  for (bool read = false; ; read = true) {
    uint32_t s;
    for (;;) {
      s = slot;
      ++admitted[s];
      if (slot == s) {
	break;
      }
      release(s);			// turned meanwhile
    }
    bool must_read = false;
    if (!any ||
	!conflicts(incarnation, open_id, access, ofs, length, &must_read)) {
      return s;
    }
    /* not admitted while it reads:  a confirm() does not wait for it */
    release(s);
    if (read || refresh() < 0) {
      return std::nullopt;
    }
  }
}

void MandatoryLocks::release(uint32_t s)
{
  if (--admitted[s] == 0 && draining) {
    std::unique_lock l{mtx};
    drain(l);
  }
}

std::shared_ptr<MandatoryLocks> LockCoordinator::mandatory_of(
  const neorados::IOContext& ioc, const std::string& oid)
{
  std::lock_guard l{mandatory_mtx};
  std::erase_if(mandatory, [](const auto& m) { return m.second.expired(); });
  auto& w = mandatory[oid];
  auto m = w.lock();
  if (!m) {
    m = std::make_shared<MandatoryLocks>(rados, ioc, oid);
    w = m;
  }
  return m;
}

void LockCoordinator::confirm_mandatory(const std::string& oid,
					MandatoryLocks::Reply reply)
{
  std::shared_ptr<MandatoryLocks> m;
  {
    std::lock_guard l{mandatory_mtx};
    if (auto i = mandatory.find(oid); i != mandatory.end()) {
      m = i->second.lock();
    }
  }
  if (m) {
    m->confirm(std::move(reply));
  } else {
    reply(0);
  }
}

LockPlanned planned(const lock_plan& p)
{
  LockPlanned d;
  if (p.changes) {
    d.delta = cls_rgw_fsio_lockf_delta{*p.changes};
  }
  d.conflict = p.result == -EAGAIN || p.result == -EINPROGRESS;
  d.queued = p.result == -EINPROGRESS;
  d.waits = p.waits ? &*p.waits : nullptr;
  return d;
}

LockPlanned plan_lock_call(const std::optional<cls_rgw_fsio_lockf>& rec,
			   const lock_waits& waits, const lock_request& q,
			   uint64_t incarnation, lock_plan* p)
{
  const auto& t = rec ? rec->table : lock_table{};
  *p = plan_lock(t, waits, q);
  auto others_only = [&] {
    return p->conflict && p->conflict->owner.incarnation != incarnation &&
      p->result == -EAGAIN;
  };
  if (!q.id && others_only()) {
    /* its own rows are exact in the copy:  the grant from them alone */
    auto own = t;
    std::vector<lock_row> theirs;
    for (const auto& [row, o] : own.owners()) {
      if (row.incarnation != incarnation) {
	theirs.push_back(row);
      }
    }
    for (const auto& row : theirs) {
      (void)own.remove_owner(row);
    }
    auto g = plan_lock(std::move(own), waits, q);
    if (g.result == 0 && g.woken.empty()) {
      *p = std::move(g);
      auto d = planned(*p);
      d.refusal_answers = true;
      return d;
    }
    *p = plan_lock(t, waits, q);
  }
  auto d = planned(*p);
  d.refusal_answers = !q.id && p->woken.empty();
  /* queued:  its waiting write is the check, not a read */
  d.conflict = d.conflict && !d.queued;
  /* a grant with WAIT refused:  queued behind the lock the reply names,
   * with no read (the write-up's §11) */
  if (q.id && p->result == 0 && p->woken.empty()) {
    d.on_refusal = [t = t, waits = waits, q, p](const lock_conflict& c) {
      *p = plan_queue(t, waits, q, {c.owner});
      auto e = planned(*p);
      e.conflict = false;		// its waiting write is the check
      e.queue_unchecked = true;
      return e;
    };
  }
  return d;
}

LockPlanned plan_deny_rebind(
  const std::optional<cls_rgw_fsio_lockf>& rec,
  fu2::function_view<bool(const cls_rgw_fsio_lockf&, const lock_deny&)> its)
{
  LockPlanned p;
  p.conflict = true;			// read before it is sent
  if (!rec) {
    return p;
  }
  cls_rgw_fsio_lockf_delta d;
  for (const auto& n : rec->table.denies) {
    if (its(*rec, n)) {
      d.remove_denies.push_back(n);
      p.expired.insert(n.incarnation());
    }
  }
  if (!d.remove_denies.empty()) {
    d.rebind = true;
    p.delta = std::move(d);
  }
  return p;
}

int LockCoordinator::apply(const DoutPrefixProvider* dpp,
			   const neorados::IOContext& ioc,
			   const std::string& oid, const std::string& marker,
			   const cls_rgw_fsio_lockf_delta& delta,
			   const boost::container::flat_set<uint64_t>& handles,
			   cls_rgw_fsio_lockf_ret* ret)
{
  return update(dpp, ioc, oid, marker,
		[&](const std::optional<cls_rgw_fsio_lockf>&) {
		  LockPlanned p{delta};
		  p.handles = handles;
		  return p;
		}, false, ret);
}

std::vector<LockCoordinator::Waiter> LockCoordinator::take_granted(
  const std::string& oid, lock_plan& p)
{
  std::vector<Waiter> v;
  if (!p.waits) {
    return v;
  }
  set_waits(oid, std::move(*p.waits));
  std::lock_guard l{waiters_mtx};
  for (auto id : p.cancelled) {
    waiters_.erase(id);
  }
  for (auto id : p.woken) {
    if (auto wi = waiters_.find(id); wi != waiters_.end()) {
      v.push_back(std::move(wi->second));
      waiters_.erase(wi);
    }
  }
  return v;
}

namespace {
/* whether the record holds a row of `inc`'s:  a client, which every
 * owner, delegation and deny is under */
bool holds_own(const std::optional<cls_rgw_fsio_lockf>& rec, uint64_t inc)
{
  return rec &&
    std::any_of(rec->table.clients.begin(), rec->table.clients.end(),
		[inc](const auto& c) { return c.second.incarnation == inc; });
}

/* the rows of `inc`'s a write adds, kept from every later plan before it
 * is sent:  one whose outcome is not known may still land, and a row
 * planned again over it would be refused EEXIST */
void reserve_rows(std::atomic<uint64_t>& next, uint64_t inc,
		  const cls_rgw_fsio_lockf_delta& d)
{
  auto past = [&](const rgw::fsio::lock_row& row) {
    if (row.incarnation != inc) {
      return;
    }
    for (auto cur = next.load();
	 cur <= row.n && !next.compare_exchange_weak(cur, row.n + 1);) {
    }
  };
  for (const auto& [row, c] : d.add_clients) {
    past(row);
  }
  for (const auto& [row, o] : d.add_owners) {
    past(row);
  }
}
} // anonymous namespace

std::shared_ptr<LockCoordinator::File> LockCoordinator::file_of(
  const std::string& oid)
{
  std::lock_guard l{files_mtx};
  auto& f = files[oid];
  if (!f) {
    f = std::make_shared<File>();
  }
  return f;
}

rgw::fsio::lock_waits LockCoordinator::waits_of(const std::string& oid) const
{
  std::shared_ptr<File> f;
  {
    std::lock_guard l{files_mtx};
    auto i = files.find(oid);
    if (i == files.end()) {
      return {};
    }
    f = i->second;
  }
  return f->waits;			// the caller holds f->mtx
}

std::optional<rgw::fsio::lock_table>
LockCoordinator::unkept_of(const std::string& oid) const
{
  std::shared_ptr<File> f;
  {
    std::lock_guard l{files_mtx};
    auto i = files.find(oid);
    if (i == files.end()) {
      return std::nullopt;
    }
    f = i->second;
  }
  /* the caller holds f->mtx */
  if (!f->known || f->unreleased.empty()) {
    return std::nullopt;
  }
  return f->rec ? f->rec->table : rgw::fsio::lock_table{};
}

void LockCoordinator::set_waits(const std::string& oid,
				rgw::fsio::lock_waits w)
{
  file_of(oid)->waits = std::move(w);	// the caller holds its mutex
}

void LockCoordinator::add_waiter(uint64_t id, Waiter w)
{
  std::lock_guard l{waiters_mtx};
  waiters_[id] = std::move(w);
}

void LockCoordinator::erase_waiter(uint64_t id)
{
  std::lock_guard l{waiters_mtx};
  waiters_.erase(id);
}

int LockCoordinator::update(
  const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
  const std::string& oid, const std::string& marker,
  fu2::function_view<LockPlanned(const std::optional<cls_rgw_fsio_lockf>&)> fn,
  bool releases, cls_rgw_fsio_lockf_ret* ret, fu2::function_view<void(int)> done)
{
  Call me;
  me.fn = fn;
  me.releases = releases;
  me.ret = ret;
  me.done = done;
  auto fp = file_of(oid);
  bool prune;
  {
    auto& f = *fp;
    std::unique_lock l{f.mtx};
    f.ioc = ioc;
    f.marker = marker;
    if (f.writing) {
      /* a write is out:  wait to go in the next batch */
      f.pending.push_back(&me);
      f.cv.wait(l, [&me] { return me.finished; });
    } else {
      f.writing = true;
      std::vector<Call*> batch{&me};
      for (;;) {
	run(dpp, oid, f, l, batch);
	if (f.pending.empty()) {
	  break;
	}
	batch = std::move(f.pending);
	f.pending.clear();
      }
      f.writing = false;
    }
    /* §4 (L5):  kept while it holds something of this gateway's to know;
     * any other file is believed absent, which costs a refusal and a read
     * at most */
    prune = !f.writing && f.known && f.waits.empty() &&
      !holds_own(f.rec, incarnation);
  }
  const int r = me.r;
  const auto& tell = me.tell;
  const auto& applied = me.applied;
  if (prune) {
    /* only if no other call holds it:  a waiter there would lose its
     * queue to an entry made new */
    std::lock_guard l{files_mtx};
    if (auto i = files.find(oid); i != files.end() && i->second == fp &&
	fp.use_count() == 2) {
      files.erase(i);
    }
  }
  ldpp_dout_fmt(dpp, 10, "FSIO:  lock update of {}:  {}", oid, r);
  for (auto inc : tell) {
    ldpp_dout_fmt(dpp, 10, "FSIO:  a lock on {} shrank:  waking incarnation "
		  "{}", oid, inc);
    ++wakes_sent_;
    if (send_wake) {
      send_wake(oid, inc, applied);
    }
  }
  return r;
}

void LockCoordinator::run(const DoutPrefixProvider* dpp,
			  const std::string& oid, File& f,
			  std::unique_lock<std::mutex>& l,
			  std::vector<Call*>& batch)
{
  if (batch.size() > 1 && merged(dpp, oid, f, l, batch)) {
    return;
  }
  for (auto* c : batch) {
    c->r = write(dpp, oid, f, l, c->fn, c->releases, c->ret, &c->tell,
		 &c->applied);
    c->done(c->r);
    c->finished = true;
    f.cv.notify_all();
  }
}

/* tactic 4, a group commit:  every call of the batch planned in turn
 * against the copy as the calls before it leave it, their deltas one
 * write.  Only calls whose plan is a plain write:  new clients and owners,
 * lock ops, owner removals -- delegations and denies apply_to() orders
 * removes before adds, which across calls could reorder them -- no
 * conflict, nothing queued, and the waiting set unchanged or left.  Not,
 * or the write refused:  false, nothing kept, and the batch goes one call
 * at a time */
bool LockCoordinator::merged(const DoutPrefixProvider* dpp,
			     const std::string& oid, File& f,
			     std::unique_lock<std::mutex>& l,
			     std::vector<Call*>& batch)
{
  const uint64_t inc = incarnation;
  /* failed releases kept:  write() carries them, one call at a time */
  if (!f.known || !f.unreleased.empty()) {
    return false;
  }
  const auto saved_waits = f.waits;
  auto give_up = [&] {
    f.waits = saved_waits;
    return false;
  };
  cls_rgw_fsio_lockf staged = f.rec.value_or(cls_rgw_fsio_lockf{});
  auto& n = staged.table.next_rows[inc];
  n = std::max(n, next_row_n.load());
  cls_rgw_fsio_lockf_op in;
  in.incarnation = inc;
  in.marker = f.marker;
  for (auto* c : batch) {
    const std::optional<cls_rgw_fsio_lockf> st{staged};
    auto p = c->fn(st);
    if (!p.delta || p.conflict || p.queued || p.on_refusal ||
	!p.expired.empty()) {
      return give_up();
    }
    const auto& d = *p.delta;
    if (!d.remove_clients.empty() || !d.add_delegs.empty() ||
	!d.remove_delegs.empty() || !d.add_denies.empty() ||
	!d.remove_denies.empty() || d.apply_to(staged.table) < 0) {
      return give_up();
    }
    if (p.waits) {
      f.waits = *p.waits;		// the next call's plan sees its queue
    }
    in.delta.add_clients.insert(d.add_clients.begin(), d.add_clients.end());
    in.delta.add_owners.insert(d.add_owners.begin(), d.add_owners.end());
    in.delta.lock_ops.insert(in.delta.lock_ops.end(), d.lock_ops.begin(),
			     d.lock_ops.end());
    in.delta.remove_owners.insert(in.delta.remove_owners.end(),
				  d.remove_owners.begin(),
				  d.remove_owners.end());
    in.handles.insert(p.handles.begin(), p.handles.end());
  }
  /* the waiting set:  left, if nothing waits on another gateway's lock;
   * entering it is a write of its own */
  const bool listed = f.rec && f.rec->waiting.contains(inc);
  const bool others = std::any_of(
    f.waits.requests().begin(), f.waits.requests().end(), [&](const auto& q) {
      return std::any_of(q.blockers.begin(), q.blockers.end(),
			 [&](const auto& b) { return b.incarnation != inc; });
    });
  if (others && !listed) {
    return give_up();
  }
  in.waiting = listed && !others ? -1 : 0;
  in.seq = ++last_seq;
  if (lease) {
    if (int e = lease(dpp); e < 0) {
      return give_up();
    }
  }
  reserve_rows(next_row_n, inc, in.delta);
  cls_rgw_fsio_lockf_ret r;
  sys::error_code ec;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::lockf(in, &r));
  l.unlock();
  if (int ie = inject_write_error.exchange(0); ie < 0) {
    ec = sys::error_code(-ie, sys::system_category());	// a test's
  } else {
    rados.execute(neorados::Object{oid}, f.ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
  }
  if (int ie = inject_reply_lost.exchange(0); ie < 0) {
    ec = sys::error_code(-ie, sys::system_category());	// a test's
  }
  l.lock();
  const int e = ceph::from_error_code(ec);
  if (e < 0 && e != -CLS_RGW_ERR_FSIO_CONFLICT && e != -ESTALE &&
      e != -CLS_RGW_ERR_FSIO_FENCED && e != -EBADF) {
    /* applied or not, not known:  each call is answered so, as alone;  a
     * release's removals kept for the re-check */
    f.known = false;
    f.waits = saved_waits;
    if (e != -ENOENT &&
	std::any_of(batch.begin(), batch.end(),
		    [](const Call* c) { return c->releases; })) {
      keep_unreleased(f, in.delta, in.expired, in.handles);	// the head gone:  its state too
    }
    for (auto* c : batch) {
      c->r = e;
      c->done(e);
      c->finished = true;
    }
    f.cv.notify_all();
    return true;
  }
  if (e < 0 || r.refused) {
    return give_up();			// one at a time;  a fenced or closed handle's alone
  }
  ldpp_dout_fmt(dpp, 10, "FSIO:  {} lock calls on {} in one write",
		batch.size(), oid);
  ++merged_writes_;
  merged_calls_ += batch.size();
  if (in.delta.shrinks()) {
    auto& tell = batch.front()->tell;
    if (r.already_applied || r.waiting_overflow) {
      /* read after the write, not with it, which needs no atomicity:  a
       * waiter the write found listed still has the file open (its request
       * comes under an open), so it is among these;  one that queued since
       * found the lock shrunk, the class serializing the two (§4.3);  the
       * others re-check and find nothing to do */
      (void)open_incarnations(dpp, f.ioc, oid, &tell);
    } else {
      tell = r.waiting;
    }
    tell.erase(inc);
    batch.front()->applied = in.delta;
  }
  if (r.already_applied) {
    f.known = false;			// read at the next call
  } else {
    staged.version = {inc, in.seq};
    if (in.waiting < 0) {
      staged.waiting.erase(inc);
    }
    for (auto want = staged.table.next_row(inc).n, cur = next_row_n.load();
	 cur < want && !next_row_n.compare_exchange_weak(cur, want);) {
    }
    f.rec = std::move(staged);
  }
  f.waits = saved_waits;		// each call's done keeps its queue
  for (auto* c : batch) {
    if (c->ret) {
      *c->ret = r;
    }
    c->r = 0;
    c->done(0);
    c->finished = true;
  }
  f.cv.notify_all();
  return true;
}

int LockCoordinator::write(
  const DoutPrefixProvider* dpp, const std::string& oid, File& f,
  std::unique_lock<std::mutex>& l,
  fu2::function_view<LockPlanned(const std::optional<cls_rgw_fsio_lockf>&)> fn,
  bool releases, cls_rgw_fsio_lockf_ret* ret, lock_set<uint64_t>* tell,
  cls_rgw_fsio_lockf_delta* applied)
{
  const uint64_t inc = incarnation;
  bool fresh = false;		// read in this call
  auto reread = [&] {
    fresh = true;
    const int r = read(dpp, f.ioc, oid, &f.rec);
    f.known = r == 0;
    return r;
  };
  if (!f.known) {
    if (int r = reread(); r < 0) {
      return r;
    }
  }
  /* semantic writes (DECISIONS 2026-12-10):  no version condition.  A
   * grant refused (another owner's lock in the record, the copy stale or a
   * race), or a waiting write no longer blocked (ESTALE):  read, and plan
   * again.  An acquisition gives up after a few;  a release never does */
  static constexpr int tries = 3;
  std::optional<LockPlanned> next;	// a refused grant's queueing
  for (int t = 0;;) {
    if (!f.rec) {
      f.rec.emplace();			// an empty copy:  as an absent record
    }
    auto& n = f.rec->table.next_rows[inc];
    n = std::max(n, next_row_n.load());
    /* (k1), R4:  failed releases kept go first in the write, so the call
     * is planned against the copy as they leave it */
    std::optional<cls_rgw_fsio_lockf> kept_applied;
    if (!f.unreleased.empty()) {
      kept_applied = f.rec;
      for (const auto& d : f.unreleased) {
	(void)d.apply_to(kept_applied->table);
      }
    }
    const auto& from = kept_applied ? kept_applied : f.rec;
    auto p = next ? std::move(*next) : fn(from);
    next.reset();
    if (p.conflict && !fresh) {
      if (int r = reread(); r < 0) {
	return r;
      }
      continue;
    }
    const auto& waits = p.waits ? *p.waits : f.waits;
    cls_rgw_fsio_lockf_op in;
    in.incarnation = inc;
    in.marker = f.marker;
    /* the record's waiting set:  a write queueing a request another
     * gateway's lock blocks enters it, carrying the request, whatever the
     * copy says;  so does one leaving such a request waiting while the
     * copy does not list it (an emptied record took the set with it:  a
     * wake reads first, so it sees that);  one leaving no such request
     * leaves it, if the copy lists it */
    const auto& tab = from ? from->table : lock_table{};
    const bool listed = f.rec && f.rec->waiting.contains(inc);
    auto blocked_elsewhere = [&](const lock_request& q) {
      return std::any_of(q.blockers.begin(), q.blockers.end(),
			 [&](const auto& b) {
			   return b.incarnation != inc && tab.owners().contains(b);
			 });
    };
    /* entering, it carries every request it leaves waiting that another
     * gateway's lock blocks, each of which the class checks:  carrying
     * one, a release that freed another went unseen (2026-12-20);  the
     * one just queued behind a refusal's blocker, whatever the copy says */
    const bool queues = p.queued && !waits.empty() &&
      (p.queue_unchecked || blocked_elsewhere(waits.requests().back()));
    if (queues || !listed) {
      for (const auto& q : waits.requests()) {
	if (blocked_elsewhere(q) ||
	    (queues && &q == &waits.requests().back())) {
	  in.queue.push_back(cls_rgw_fsio_lockf_queue{q.key, q.type, q.range});
	}
      }
    }
    /* leaving is lenient where entering is strict:  a blocker of another
     * gateway's the copy lacks -- a refusal names one the copy never held
     * -- still holds it in the set;  staying too long costs a WAKE,
     * leaving too soon strands a waiter */
    auto any_other_blocker = [&] {
      return std::any_of(waits.requests().begin(), waits.requests().end(),
			 [&](const auto& q) {
			   return std::any_of(q.blockers.begin(), q.blockers.end(),
					      [&](const auto& b) {
						return b.incarnation != inc;
					      });
			 });
    };
    if (!in.queue.empty()) {
      in.waiting = 1;
    } else if (listed && !any_other_blocker()) {
      in.waiting = -1;
    }
    in.earlier = f.unreleased;
    in.expired = f.unreleased_expired;
    for (const auto& hs : f.unreleased_handles) {
      in.handles.insert(hs.begin(), hs.end());
    }
    in.handles.insert(p.handles.begin(), p.handles.end());
    const size_t carried = in.earlier.size();
    if (!p.delta && in.waiting <= 0 && in.earlier.empty()) {
      return 0;
    }
    if (p.delta) {
      in.delta = std::move(*p.delta);
      in.expired.insert(p.expired.begin(), p.expired.end());
      in.reclaims_from = p.reclaims_from;
    }
    in.seq = ++last_seq;
    if (lease) {
      if (int e = lease(dpp); e < 0) {
	if (releases) {
	  f.known = false;
	  keep_unreleased(f, in.delta, in.expired, p.handles);	// for the re-check
	}
	return e == -EAGAIN ? -EBUSY : e;	// no conflict:  asked again
      }
    }
    reserve_rows(next_row_n, inc, in.delta);
    cls_rgw_fsio_lockf_ret r;
    sys::error_code ec;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::lockf(in, &r));
    l.unlock();				// calls arriving meanwhile queue
    if (int ie = inject_write_error.exchange(0); ie < 0) {
      ec = sys::error_code(-ie, sys::system_category());	// a test's
    } else {
      rados.execute(neorados::Object{oid}, f.ioc, std::move(op),
		    ceph::async::use_blocked[ec]);
    }
    if (int ie = inject_reply_lost.exchange(0); ie < 0) {
      ec = sys::error_code(-ie, sys::system_category());	// a test's
    }
    l.lock();
    int e = ceph::from_error_code(ec);
    /* the kept deltas it carried:  applied once the exec returns and its
     * grant was not refused ((f1):  a refusal applies none);  or the head
     * gone, and its state with it */
    if (carried && ((e == 0 && !r.refused) || e == -ENOENT)) {
      f.unreleased.erase(f.unreleased.begin(), f.unreleased.begin() + carried);
      f.unreleased_handles.erase(f.unreleased_handles.begin(),
				 f.unreleased_handles.begin() + carried);
      if (f.unreleased.empty()) {
	f.unreleased_expired.clear();
      }
    }
    if (e == 0 && r.refused) {
      ldpp_dout_fmt(dpp, 10, "FSIO:  a grant on {} refused, another owner's "
		    "lock in the record", oid);
      /* the class's answer, authoritative:  a lock without WAIT is told
       * the conflict at once, no read and no retry */
      if (p.refusal_answers) {
	if (ret) {
	  *ret = r;
	}
	return -EAGAIN;
      }
      if (p.on_refusal && r.conflict) {
	next = p.on_refusal(*r.conflict);	// queued, no read
	next->handles.insert(p.handles.begin(), p.handles.end());
	continue;
      }
      e = -ESTALE;			// planned from a stale copy, or a race
    } else if (e == 0) {
      /* §4.3:  a lock shrank:  those the record listed when the write
       * applied are woken (the reply's);  a resend, or a set too large for
       * the reply, every incarnation with the file open */
      const bool shrank = in.delta.shrinks() ||
	std::any_of(in.earlier.begin(), in.earlier.end(),
		    [](const auto& d) { return d.shrinks(); });
      if (shrank) {
	if (r.already_applied || r.waiting_overflow) {
	  /* read after the write, needing no atomicity, as in merged() */
	  (void)open_incarnations(dpp, f.ioc, oid, tell);
	} else {
	  tell->insert(r.waiting.begin(), r.waiting.end());
	}
	tell->erase(inc);
	/* the narrow push carries one delta;  with kept ones before it,
	 * none, and the woken read */
	*applied = in.earlier.empty() ? in.delta : cls_rgw_fsio_lockf_delta{};
      }
      /* the copy:  its own delta applied, as the object class applied it;
       * other gateways' rows as last read.  A resend's:  not known */
      if (r.already_applied) {
	(void)reread();
      } else {
	auto l = f.rec.value_or(cls_rgw_fsio_lockf{});
	bool ok = true;
	for (const auto& d : in.earlier) {
	  ok = ok && d.apply_to(l.table) == 0;
	}
	if (!ok || in.delta.apply_to(l.table) < 0) {
	  (void)reread();
	} else {
	  l.version = {inc, in.seq};
	  if (in.waiting > 0) {
	    l.waiting.insert(inc);
	  } else if (in.waiting < 0) {
	    l.waiting.erase(inc);
	  }
	  for (auto e : in.expired) {
	    /* the class keeps one with an open on the head;  of the copy's
	     * set only this gateway's own place is read */
	    l.waiting.erase(e);
	  }
	  for (auto want = l.table.next_row(inc).n, cur = next_row_n.load();
	       cur < want && !next_row_n.compare_exchange_weak(cur, want);) {
	  }
	  f.rec = std::move(l);
	}
      }
      if (ret) {
	*ret = r;
      }
      return 0;
    }
    if (e == -CLS_RGW_ERR_FSIO_CONFLICT) {
      return -EAGAIN;		// §7.3:  the record's re-check refused it
    }
    if (e == -CLS_RGW_ERR_FSIO_FENCED || e == -EBADF) {
      /* recovery core 1.3 (B6):  a handle it carries was fenced by a
       * reclaim elsewhere, or (g3) no handle it names is open here, which
       * a write adding lock state needs;  nothing applied.  The kept
       * releases, if any, go alone, which no fence prevents, and the call
       * is planned again;  else the call's own, its caller's */
      if (carried) {
	resend_unreleased(dpp, oid, f, l, tell);
	continue;
      }
      ldpp_dout_fmt(dpp, 1, "FSIO:  a lock write on {} carries a fenced "
		    "handle", oid);
      return e;
    }
    if (e != -ESTALE) {
      f.known = false;		// applied or not, not known
      if (releases && e != -ENOENT) {
	keep_unreleased(f, in.delta, in.expired, p.handles);	// the head gone:  its state too
      }
      return e;
    }
    if (!releases && ++t == tries) {
      ldpp_dout_fmt(dpp, 10, "FSIO:  the lock record on {} contended:  "
		    "EBUSY", oid);
      return -EBUSY;
    }
    if (int r = reread(); r < 0) {
      return r;
    }
  }
}

int LockCoordinator::wake(const DoutPrefixProvider* dpp,
			  const std::string& oid,
			  const cls_rgw_fsio_lockf_delta* delta)
{
  neorados::IOContext ioc;
  std::string marker;
  std::shared_ptr<File> fp;
  {
    std::lock_guard l{files_mtx};
    if (auto i = files.find(oid); i != files.end()) {
      fp = i->second;
    }
  }
  {
    if (!fp) {
      ++wakes_idle_;
      return 0;
    }
    auto& f = *fp;
    std::lock_guard l{f.mtx};
    if (f.waits.empty()) {
      ++wakes_idle_;
      return 0;
    }
    ioc = f.ioc;
    marker = f.marker;
    /* the narrow push (the write-up's §10):  the releasing write's delta,
     * applied to the copy -- its sender's rows only;  one that does not
     * apply, or none, and the record is read */
    if (delta && f.known) {
      auto l = f.rec.value_or(cls_rgw_fsio_lockf{});
      if (delta->apply_to(l.table) == 0) {
	f.rec = std::move(l);
      } else {
	f.known = false;
      }
    } else {
      f.known = false;
    }
  }
  lock_plan p;
  std::vector<Waiter> grants;
  const int r = update(
    dpp, ioc, oid, marker,
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      const auto waits = waits_of(oid);
      p = plan_wake(rec ? rec->table : lock_table{}, waits);
      auto d = planned(p);
      /* B6:  the handles of the requests it grants */
      for (const auto id : p.woken) {
	if (const auto* q = waits.find(id)) {
	  d.handles.insert(q->handle);
	}
      }
      /* a request still waiting may be waiting on a copy stale elsewhere:
       * read before concluding so (and a wake that reads sees an emptied
       * record, §4.3) */
      d.conflict = p.waits && !p.waits->empty();
      return d;
    }, false, nullptr,
    [&](int e) {
      if (e == 0) {
	grants = take_granted(oid, p);
      }
    });
  for (auto& g : grants) {
    g();
  }
  return r;
}

void LockCoordinator::keep_unreleased(File& f,
				      const cls_rgw_fsio_lockf_delta& d,
			   const boost::container::flat_set<uint64_t>& expired,
			   const boost::container::flat_set<uint64_t>& handles)
{
  cls_rgw_fsio_lockf_delta r;
  r.remove_clients = d.remove_clients;
  r.remove_delegs = d.remove_delegs;
  r.remove_denies = d.remove_denies;
  r.remove_owners = d.remove_owners;
  for (const auto& op : d.lock_ops) {
    if (op.op != rgw::fsio::lock_op::LOCK) {
      r.lock_ops.push_back(op);		// an unlock or a retract
    }
  }
  if (!r.remove_clients.empty() || !r.remove_delegs.empty() ||
      !r.remove_denies.empty() || !r.remove_owners.empty() ||
      !r.lock_ops.empty()) {
    f.unreleased.push_back(std::move(r));
    f.unreleased_handles.push_back(handles);
    f.unreleased_expired.insert(expired.begin(), expired.end());
  }
}

void LockCoordinator::resend_unreleased(const DoutPrefixProvider* dpp,
					const std::string& oid, File& f,
					std::unique_lock<std::mutex>& l,
					lock_set<uint64_t>* tell)
{
  auto kept = std::move(f.unreleased);
  auto kept_handles = std::move(f.unreleased_handles);
  const auto kept_expired = std::move(f.unreleased_expired);
  f.unreleased.clear();
  f.unreleased_handles.clear();
  f.unreleased_expired.clear();
  for (size_t i = 0; i < kept.size(); ++i) {
    cls_rgw_fsio_lockf_delta applied;
    (void)write(
      dpp, oid, f, l, [&](const std::optional<cls_rgw_fsio_lockf>&) {
	LockPlanned p{kept[i]};
	p.expired = kept_expired;
	p.handles = kept_handles[i];
	return p;
      }, true, nullptr, tell, &applied);
  }
}

size_t LockCoordinator::unreleased() const
{
  /* a file's mutex is never taken under files_mtx */
  std::vector<std::shared_ptr<File>> all;
  {
    std::lock_guard l{files_mtx};
    for (const auto& [oid, f] : files) {
      all.push_back(f);
    }
  }
  size_t n = 0;
  for (const auto& f : all) {
    std::lock_guard fl{f->mtx};
    n += f->unreleased.size();
  }
  return n;
}

bool LockCoordinator::holds_rows() const
{
  std::vector<std::shared_ptr<File>> all;
  {
    std::lock_guard l{files_mtx};
    for (const auto& [oid, f] : files) {
      all.push_back(f);
    }
  }
  for (const auto& f : all) {
    std::lock_guard fl{f->mtx};
    if (!f->known || !f->unreleased.empty() ||
	holds_own(f->rec, incarnation)) {
      return true;
    }
  }
  return false;
}

void LockCoordinator::forget_copies()
{
  std::vector<std::shared_ptr<File>> all;
  {
    std::lock_guard l{files_mtx};
    for (const auto& [oid, f] : files) {
      all.push_back(f);
    }
  }
  for (const auto& f : all) {
    std::lock_guard fl{f->mtx};
    if (holds_own(f->rec, incarnation)) {
      f->known = false;
    }
  }
}

void LockCoordinator::recheck(const DoutPrefixProvider* dpp)
{
  /* every file with a waiting request:  the copy kept here may be what is
   * stale;  and every file with a failed release, retried */
  std::vector<std::pair<std::string, std::shared_ptr<File>>> all;
  {
    std::lock_guard l{files_mtx};
    all.assign(files.begin(), files.end());
  }
  std::vector<std::string> oids;
  struct Retry {
    std::string oid;
    neorados::IOContext ioc;
    std::string marker;
  };
  std::vector<Retry> retries;
  for (const auto& [oid, f] : all) {
    std::lock_guard l{f->mtx};
    if (!f->waits.empty()) {
      oids.push_back(oid);
    }
    if (!f->unreleased.empty() && !f->writing) {
      retries.push_back({oid, f->ioc, f->marker});
    }
  }
  for (auto& rt : retries) {
    /* (k1), R4:  one exec carrying the file's kept releases, no call of
     * its own;  kept until an exec carrying them returns */
    (void)update(dpp, rt.ioc, rt.oid, rt.marker,
		 [](const std::optional<cls_rgw_fsio_lockf>&) {
		   return LockPlanned{};
		 }, true);
  }
  for (const auto& oid : oids) {
    (void)wake(dpp, oid);
  }
}

int LockCoordinator::open_incarnations(const DoutPrefixProvider* dpp,
				       const neorados::IOContext& ioc,
				       const std::string& oid,
				       lock_set<uint64_t>* out)
{
  boost::container::flat_map<std::string, ceph::buffer::list> attrs;
  sys::error_code ec;
  rados.execute(neorados::Object{oid}, ioc,
		neorados::ReadOp{}.get_xattrs(&attrs), nullptr,
		ceph::async::use_blocked[ec]);
  if (ec) {
    return ceph::from_error_code(ec);
  }
  static const std::string opens = "user.rgw.fsio.m.";
  for (const auto& [k, v] : attrs) {
    if (k.starts_with(opens)) {
      out->insert(std::stoull(k.substr(opens.size()), nullptr, 16));
    }
  }
  return 0;
}

int LockCoordinator::read(const DoutPrefixProvider* dpp,
			  const neorados::IOContext& ioc,
			  const std::string& oid,
			  std::optional<cls_rgw_fsio_lockf>* out)
{
  ++reads_;
  if (int ie = inject_read_error.exchange(0); ie < 0) {
    out->reset();
    return ie;				// a test's
  }
  ceph::buffer::list bl;
  sys::error_code ec, xec;
  neorados::ReadOp op;
  op.get_xattr("user.rgw.fsio.lockf", &bl, &xec);
  rados.execute(neorados::Object{oid}, ioc, std::move(op), nullptr,
		ceph::async::use_blocked[ec]);
  out->reset();
  if (ec == sys::errc::no_such_file_or_directory ||
      xec == sys::errc::no_message_available ||
      ec == sys::errc::no_message_available) {
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  try {
    auto it = bl.cbegin();
    decode(out->emplace(), it);
  } catch (const ceph::buffer::error& e) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cannot decode the lock record on "
		  "{}:  {}", oid, e.what());
    return -EIO;
  }
  return 0;
}

int live_incarnations(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control_ioc, int n,
		      boost::container::flat_set<uint64_t>* out)
{
  boost::container::flat_set<uint64_t> clients;
  for (int i = 0; i < n; ++i) {
    std::vector<neorados::ObjWatcher> watchers;
    neorados::ReadOp op;
    op.list_watchers(&watchers, nullptr);
    sys::error_code ec;
    rados.execute(neorados::Object{Watch::oid(i)}, control_ioc,
		  std::move(op), nullptr, ceph::async::use_blocked[ec]);
    if (ec == sys::errc::no_such_file_or_directory) {
      continue;
    }
    if (ec) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  the watchers of {}:  {}", Watch::oid(i),
		    ec.message());
      return ceph::from_error_code(ec);
    }
    for (const auto& w : watchers) {
      clients.insert(static_cast<uint64_t>(w.watcher_id));
    }
  }
  /* recovery core step 2:  a watch names a RADOS client;  the key says
   * whose incarnation it is.  A key with declared_by is never live,
   * whatever its client's watches show (recovery core 1.1:  declared dead
   * is final):  a process that took a new incarnation (P1) watches through
   * the same client, and so may a hung one its replacement declared */
  std::map<uint64_t, incarnation_record> incs;
  if (int r = incarnations_read(dpp, rados, control_ioc, &incs); r < 0) {
    return r;
  }
  for (const auto& [inc, rec] : incs) {
    if (clients.contains(rec.client) && !rec.declared_by) {
      out->insert(inc);
    }
  }
  return 0;
}

} // namespace rgw::fsio
