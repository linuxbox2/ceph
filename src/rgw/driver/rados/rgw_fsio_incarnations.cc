// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_fsio_incarnations.h"

#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>
#include <boost/system/errc.hpp>
#include <fmt/format.h>

#include "common/async/blocked_completion.h"
#include "common/dout.h"
#include "common/dout_fmt.h"
#include "common/error_code.h"
#include "include/random.h"
#include "neorados/cls/rgw_fsio.h"

#define dout_subsys ceph_subsys_rgw

namespace sys = boost::system;

namespace rgw::fsio {

int incarnation_create(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		       const neorados::IOContext& control,
		       const incarnation_record& rec, uint64_t* incarnation)
{
  cls_rgw_fsio_inc_add_op in{rec, ceph::util::generate_random_number<uint64_t>()};
  cls_rgw_fsio_inc_add_ret ret;
  sys::error_code ec, cec;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_add(in, &ret, &cec));
  rados.execute(neorados::Object{incarnations_oid}, control, std::move(op),
		ceph::async::use_blocked[ec]);
  if (!ec) {
    ec = cec;
  }
  if (ec) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  a new incarnation in {}:  {}",
		  incarnations_oid, ec.message());
    return ceph::from_error_code(ec);
  }
  *incarnation = ret.incarnation;
  return 0;
}

int incarnation_add(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		    const neorados::IOContext& control, uint64_t incarnation,
		    const incarnation_record& rec)
{
  boost::container::flat_map<std::string, ceph::buffer::list> kv;
  encode(rec, kv[cls_rgw_fsio_incarnation_key(incarnation)]);
  neorados::WriteOp op;
  op.create(false);
  op.set_omap(kv);
  sys::error_code ec;
  rados.execute(neorados::Object{incarnations_oid}, control, std::move(op),
		ceph::async::use_blocked[ec]);
  if (ec) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  adding incarnation {} to {}:  {}",
		  incarnation, incarnations_oid, ec.message());
    return ceph::from_error_code(ec);
  }
  return 0;
}

int incarnation_remove(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		       const neorados::IOContext& control, uint64_t incarnation)
{
  neorados::WriteOp op;
  op.rm_omap_keys({cls_rgw_fsio_incarnation_key(incarnation)});
  sys::error_code ec;
  rados.execute(neorados::Object{incarnations_oid}, control, std::move(op),
		ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory) {
    return 0;
  }
  if (ec) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  removing incarnation {} from {}:  "
		  "{}", incarnation, incarnations_oid, ec.message());
    return ceph::from_error_code(ec);
  }
  return 0;
}

int incarnations_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control,
		      std::map<uint64_t, incarnation_record>* incs)
{
  incs->clear();
  std::optional<std::string> after;
  for (bool more = true; more; ) {
    boost::container::flat_map<std::string, ceph::buffer::list> kv;
    neorados::ReadOp op;
    op.get_omap_vals(after, std::nullopt, 1000, &kv, &more);
    sys::error_code ec;
    rados.execute(neorados::Object{incarnations_oid}, control, std::move(op),
		  nullptr, ceph::async::use_blocked[ec]);
    if (ec == sys::errc::no_such_file_or_directory) {
      return 0;
    }
    if (ec) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  reading {}:  {}", incarnations_oid,
		    ec.message());
      return ceph::from_error_code(ec);
    }
    for (auto& [k, v] : kv) {
      uint64_t inc = 0;
      try {
	inc = std::stoull(k, nullptr, 16);
      } catch (const std::exception&) {
	continue;
      }
      incarnation_record rec;
      try {
	auto it = v.cbegin();
	decode(rec, it);
      } catch (const ceph::buffer::error&) {
	ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {}'s key {} does not decode",
		      incarnations_oid, k);
	return -EIO;
      }
      (*incs)[inc] = std::move(rec);
    }
    if (!kv.empty()) {
      after = kv.rbegin()->first;
    }
  }
  return 0;
}

int incarnation_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		     const neorados::IOContext& control, uint64_t incarnation,
		     incarnation_record* rec)
{
  const auto key = cls_rgw_fsio_incarnation_key(incarnation);
  boost::container::flat_map<std::string, ceph::buffer::list> kv;
  neorados::ReadOp op;
  op.get_omap_vals_by_keys({key}, &kv);
  sys::error_code ec;
  rados.execute(neorados::Object{incarnations_oid}, control, std::move(op),
		nullptr, ceph::async::use_blocked[ec]);
  if (ec && ec != sys::errc::no_such_file_or_directory) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  reading {}'s key {}:  {}",
		  incarnations_oid, key, ec.message());
    return ceph::from_error_code(ec);
  }
  const auto i = kv.find(key);
  if (ec || i == kv.end()) {
    return -ENOENT;
  }
  try {
    auto it = i->second.cbegin();
    decode(*rec, it);
  } catch (const ceph::buffer::error&) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {}'s key {} does not decode",
		  incarnations_oid, key);
    return -EIO;
  }
  return 0;
}

namespace {

cls_rgw_fsio_inc_op change(uint64_t incarnation, const incarnation_record& rec,
			   uint64_t actor)
{
  cls_rgw_fsio_inc_op in;
  in.incarnation = incarnation;
  in.actor = actor;
  in.rearms = rec.rearms;
  in.window_ver = rec.window_ver;
  return in;
}

/* `what`, for the log:  an error the key's state accounts for is its
 * caller's to act on */
int send(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	 const neorados::IOContext& control, uint64_t incarnation,
	 neorados::WriteOp op, const char* what)
{
  sys::error_code ec;
  rados.execute(neorados::Object{incarnations_oid}, control, std::move(op),
		ceph::async::use_blocked[ec]);
  const int r = ceph::from_error_code(ec);
  if (r < 0 && r != -ENOENT && r != -ECANCELED && r != -EEXIST &&
      r != -ESTALE) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {} incarnation {}'s reclaim window:  "
		  "{}", what, incarnation, ec.message());
  }
  return r;
}

} // anonymous namespace

int incarnation_rearm(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control, uint64_t incarnation,
		      std::optional<cls_rgw_fsio_declared_by>* declared)
{
  cls_rgw_fsio_inc_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_rearm(change(incarnation, {},
						    incarnation), &ret));
  if (int r = send(dpp, rados, control, incarnation, std::move(op),
		   "rearming over"); r < 0) {
    return r;
  }
  *declared = ret.declared_by;
  return 0;
}

int window_open(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		const neorados::IOContext& control, uint64_t incarnation,
		const incarnation_record& rec, uint64_t runner)
{
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_open(change(incarnation, rec, runner)));
  return send(dpp, rados, control, incarnation, std::move(op), "opening");
}

int window_succeed(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		   const neorados::IOContext& control, uint64_t incarnation,
		   uint64_t successor)
{
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_succeed(
	    change(incarnation, {}, successor)));
  return send(dpp, rados, control, incarnation, std::move(op), "taking over");
}

int window_adopt(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		 const neorados::IOContext& control, uint64_t incarnation,
		 const incarnation_record& rec, uint64_t runner)
{
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_adopt(change(incarnation, rec, runner)));
  return send(dpp, rados, control, incarnation, std::move(op), "adopting");
}

int window_end(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	       const neorados::IOContext& control, uint64_t incarnation,
	       incarnation_record* rec, uint64_t runner)
{
  cls_rgw_fsio_inc_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_end(change(incarnation, *rec, runner),
					   &ret));
  if (int r = send(dpp, rados, control, incarnation, std::move(op), "ending");
      r < 0) {
    return r;
  }
  rec->window_ver = ret.window_ver;
  rec->declared_by = ret.declared_by;
  if (rec->window) {
    rec->window->state = cls_rgw_fsio_window_state::ENDED;
  }
  return 0;
}

int window_remove(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		  const neorados::IOContext& control, uint64_t incarnation,
		  const incarnation_record& rec, uint64_t runner)
{
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::inc_remove(
	    change(incarnation, rec, runner)));
  return send(dpp, rados, control, incarnation, std::move(op), "removing");
}

} // namespace rgw::fsio
