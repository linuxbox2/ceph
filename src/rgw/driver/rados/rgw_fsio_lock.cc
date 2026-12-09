// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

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

int LockCoordinator::apply(const DoutPrefixProvider* dpp,
			   const neorados::IOContext& ioc,
			   const std::string& oid, const std::string& marker,
			   const cls_rgw_fsio_lockf_delta& delta,
			   cls_rgw_fsio_lockf_ret* ret)
{
  std::lock_guard l{update_mtx};
  return apply_locked(dpp, ioc, oid, marker, delta, ret);
}

int LockCoordinator::apply_locked(const DoutPrefixProvider* dpp,
				  const neorados::IOContext& ioc,
				  const std::string& oid,
				  const std::string& marker,
				  const cls_rgw_fsio_lockf_delta& delta,
				  cls_rgw_fsio_lockf_ret* ret)
{
  cls_rgw_fsio_lockf_op in;
  in.incarnation = rados.instance_id();
  in.marker = marker;
  in.delta = delta;
  in.seq = ++last_seq;
  {
    std::lock_guard l{mtx};
    if (auto i = epochs.find(oid); i != epochs.end()) {
      in.epoch = i->second;
    }
  }
  /* a stale claim is resolved by one read:  taken up, deposed, or busy;
   * a race with another depose or emptying costs another round */
  static constexpr int tries = 3;
  for (int t = 0; t < tries; ++t) {
    if (lease) {
      if (int e = lease(dpp); e < 0) {
	return e;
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
      std::lock_guard l{mtx};
      if (r.present) {
	epochs[oid] = r.claim.epoch;
      } else {
	epochs.erase(oid);
      }
      if (ret) {
	*ret = r;
      }
      return 0;
    }
    if (e == -CLS_RGW_ERR_FSIO_CONFLICT) {
      return -EAGAIN;		// §7.3:  the record's re-check refused it
    }
    if (e != -ESTALE) {
      return e;
    }
    std::optional<cls_rgw_fsio_lockf> rec;
    if (int rr = read(dpp, ioc, oid, &rec); rr < 0) {
      return rr;
    }
    in.depose.reset();
    in.epoch = 0;
    if (!rec) {
      continue;			// emptied meanwhile:  the claim is free
    }
    const auto& c = rec->claim;
    if (c.incarnation == in.incarnation) {
      in.epoch = c.epoch;	// our own claim, at an epoch we had not cached
      continue;
    }
    if (live(c.incarnation)) {
      ldpp_dout_fmt(dpp, 10, "FSIO:  the lock record on {} is claimed by "
		    "live incarnation {}:  EBUSY", oid, c.incarnation);
      return -EBUSY;
    }
    ldpp_dout_fmt(dpp, 5, "FSIO:  deposing dead coordinator {} (epoch {}) "
		  "of {}", c.incarnation, c.epoch, oid);
    in.depose = c;
  }
  return -EBUSY;
}

int LockCoordinator::update(
  const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
  const std::string& oid, const std::string& marker,
  fu2::function_view<std::optional<cls_rgw_fsio_lockf_delta>(
    const std::optional<cls_rgw_fsio_lockf>&)> fn,
  cls_rgw_fsio_lockf_ret* ret, fu2::function_view<void(int)> done)
{
  std::lock_guard l{update_mtx};
  std::optional<cls_rgw_fsio_lockf> rec;
  if (int r = read(dpp, ioc, oid, &rec); r < 0) {
    done(r);
    return r;
  }
  const auto delta = fn(rec);
  if (!delta) {
    done(0);
    return 0;
  }
  const int r = apply_locked(dpp, ioc, oid, marker, *delta, ret);
  ldpp_dout_fmt(dpp, 10, "FSIO:  lock update of {}:  {}", oid, r);
  done(r);
  return r;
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

std::optional<uint64_t> LockCoordinator::cached(const std::string& oid)
{
  std::lock_guard l{mtx};
  if (auto i = epochs.find(oid); i != epochs.end()) {
    return i->second;
  }
  return std::nullopt;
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
