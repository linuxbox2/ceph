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
  /* ESTALE:  the record is not the one the delta was made from, so it is
   * read, and the delta made, again;  a race with another depose or
   * emptying costs another round */
  static constexpr int tries = 3;
  for (int t = 0; ; ++t) {
    std::optional<cls_rgw_fsio_lockf> rec;
    if (int r = read(dpp, ioc, oid, &rec); r < 0) {
      return end(r);
    }
    if (t > 0 && rec && rec->claim.incarnation == in.incarnation &&
	rec->last_seq == in.seq) {
      /* the write that took the claim applied, its reply lost;  its resend
       * met the claim it had taken */
      if (ret) {
	*ret = {};
	ret->present = true;
	ret->claim = rec->claim;
	ret->next_row = rec->table.next_row;
	ret->last_seq = rec->last_seq;
	ret->already_applied = true;
      }
      return end(0);
    }
    if (t == tries) {
      return end(-EBUSY);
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
