// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include <iterator>
#include <utility>

#include "rgw_fsio_lock.h"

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

int LockCoordinator::apply(const DoutPrefixProvider* dpp,
			   const neorados::IOContext& ioc,
			   const std::string& oid, const std::string& marker,
			   const cls_rgw_fsio_lockf_delta& delta,
			   cls_rgw_fsio_lockf_ret* ret)
{
  return update(dpp, ioc, oid, marker,
		[&delta](const std::optional<cls_rgw_fsio_lockf>&) {
		  return std::make_optional(delta);
		}, ret);
}

int LockCoordinator::update(
  const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
  const std::string& oid, const std::string& marker,
  fu2::function_view<std::optional<cls_rgw_fsio_lockf_delta>(
    const std::optional<cls_rgw_fsio_lockf>&)> fn,
  cls_rgw_fsio_lockf_ret* ret, fu2::function_view<void(int)> done)
{
  std::lock_guard l{update_mtx};
  auto end = [&](int r) {
    ldpp_dout_fmt(dpp, 10, "FSIO:  lock update of {}:  {}", oid, r);
    done(r);
    return r;
  };
  cls_rgw_fsio_lockf_op in;
  in.incarnation = rados.instance_id();
  in.marker = marker;
  /* ESTALE:  not applied (a resend of one that was is answered so), the
   * record not the one the delta was made from:  it is read, and the delta
   * made, again;  a race with another depose or emptying costs another
   * round */
  static constexpr int tries = 3;
  for (int t = 0; t < tries; ++t) {
    std::optional<cls_rgw_fsio_lockf> rec;
    if (int r = read(dpp, ioc, oid, &rec); r < 0) {
      return end(r);
    }
    auto delta = fn(rec);
    if (!delta) {
      return end(0);
    }
    in.delta = std::move(*delta);
    in.epoch = 0;
    in.depose.reset();
    in.depose_seq = 0;
    if (rec) {
      const auto& c = rec->claim;
      if (c.incarnation == in.incarnation) {
	in.epoch = c.epoch;
      } else if (live(c.incarnation)) {
	ldpp_dout_fmt(dpp, 10, "FSIO:  the lock record on {} is claimed by "
		      "live incarnation {}:  EBUSY", oid, c.incarnation);
	return end(-EBUSY);
      } else {
	ldpp_dout_fmt(dpp, 5, "FSIO:  deposing dead coordinator {} (epoch {}) "
		      "of {}", c.incarnation, c.epoch, oid);
	in.depose = c;
	in.depose_seq = rec->last_seq;
      }
    }
    in.seq = ++last_seq;
    if (lease) {
      if (int e = lease(dpp); e < 0) {
	return end(e);
      }
    }
    cls_rgw_fsio_lockf_ret r;
    sys::error_code ec;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::lockf(in, &r));
    rados.execute(neorados::Object{oid}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
    const int e = ceph::from_error_code(ec);
    if (e == 0) {
      if (ret) {
	*ret = r;
      }
      return end(0);
    }
    if (e == -CLS_RGW_ERR_FSIO_CONFLICT) {
      return end(-EAGAIN);	// §7.3:  the record's re-check refused it
    }
    if (e != -ESTALE) {
      return end(e);
    }
  }
  return end(-EBUSY);
}

int LockCoordinator::read(const DoutPrefixProvider* dpp,
			  const neorados::IOContext& ioc,
			  const std::string& oid,
			  std::optional<cls_rgw_fsio_lockf>* out)
{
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
		      std::set<uint64_t>* out)
{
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
      out->insert(static_cast<uint64_t>(w.watcher_id));
    }
  }
  return 0;
}

} // namespace rgw::fsio
