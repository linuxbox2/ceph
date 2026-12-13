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

#define dout_subsys ceph_subsys_rgw

namespace sys = boost::system;

namespace rgw::fsio {

namespace {

std::string key_of(uint64_t incarnation)
{
  return fmt::format("{:016x}", incarnation);
}

} // anonymous namespace

int incarnation_add(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		    const neorados::IOContext& control, uint64_t incarnation,
		    const incarnation_record& rec)
{
  boost::container::flat_map<std::string, ceph::buffer::list> kv;
  encode(rec, kv[key_of(incarnation)]);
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
  op.rm_omap_keys({key_of(incarnation)});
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

} // namespace rgw::fsio
