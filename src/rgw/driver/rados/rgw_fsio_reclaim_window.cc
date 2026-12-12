// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_fsio_reclaim_window.h"

#include <boost/system/errc.hpp>

#include "common/async/blocked_completion.h"
#include "common/dout.h"
#include "common/dout_fmt.h"
#include "common/error_code.h"
#include "include/encoding.h"

#define dout_subsys ceph_subsys_rgw

namespace sys = boost::system;

namespace rgw::fsio {

namespace {

constexpr std::string_view WINDOW_XATTR = "fsio.reclaim_window";

void encode_window(const reclaim_window& w, ceph::buffer::list& bl)
{
  ENCODE_START(1, 1, bl);
  encode(static_cast<uint8_t>(w.state), bl);
  encode(w.runner, bl);
  ENCODE_FINISH(bl);
}

int decode_window(const ceph::buffer::list& bl, reclaim_window* w)
{
  uint8_t s = 0;
  try {
    auto it = bl.cbegin();
    DECODE_START(1, it);
    decode(s, it);
    decode(w->runner, it);
    DECODE_FINISH(it);
    if (s < static_cast<uint8_t>(rw_state::OPEN) ||
	s > static_cast<uint8_t>(rw_state::ENDED)) {
      return -EIO;
    }
    w->state = static_cast<rw_state>(s);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  return 0;
}

/* a version assertion that failed:  the object changed since the read */
bool raced(const sys::error_code& ec)
{
  return ec == sys::errc::result_out_of_range ||
    ec == sys::errc::value_too_large || ec == sys::errc::operation_canceled;
}

/* `w`, the object made exclusively (`ver` none) or asserted at `ver` */
int write(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	  const neorados::IOContext& control, uint64_t incarnation,
	  const reclaim_window& w, std::optional<uint64_t> ver)
{
  const auto oid = reclaim_window_oid(incarnation);
  ceph::buffer::list bl;
  encode_window(w, bl);
  neorados::WriteOp op;
  if (ver) {
    op.assert_version(*ver);
  } else {
    op.create(true);
  }
  op.setxattr(WINDOW_XATTR, std::move(bl));
  sys::error_code ec;
  rados.execute(neorados::Object{oid}, control, std::move(op),
		ceph::async::use_blocked[ec]);
  if (!ec) {
    return 0;
  }
  if (!ver && ec == sys::errc::file_exists) {
    return -EEXIST;
  }
  if (ver && raced(ec)) {
    return -ECANCELED;
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  writing {}:  {}", oid, ec.message());
  return ceph::from_error_code(ec);
}

} // anonymous namespace

int window_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		const neorados::IOContext& control, uint64_t incarnation,
		reclaim_window* w, uint64_t* ver)
{
  ceph::buffer::list bl;
  sys::error_code ec;
  neorados::ReadOp op;
  op.get_xattr(WINDOW_XATTR, &bl);
  rados.execute(neorados::Object{reclaim_window_oid(incarnation)}, control,
		std::move(op), nullptr, ceph::async::use_blocked[ec], ver);
  if (ec == sys::errc::no_such_file_or_directory ||
      ec == sys::errc::no_message_available) {
    return -ENOENT;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  return decode_window(bl, w);
}

int window_open(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		const neorados::IOContext& control, uint64_t incarnation,
		uint64_t runner)
{
  return write(dpp, rados, control, incarnation,
	       reclaim_window{rw_state::OPEN, runner}, std::nullopt);
}

int window_take_over(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		     const neorados::IOContext& control, uint64_t incarnation,
		     uint64_t successor)
{
  for (int t = 0; t < 100; ++t) {
    reclaim_window w;
    uint64_t ver = 0;
    int r = window_read(dpp, rados, control, incarnation, &w, &ver);
    if (r == -ENOENT) {
      r = write(dpp, rados, control, incarnation,
		reclaim_window{rw_state::SUCCEEDED, successor}, std::nullopt);
      if (r != -EEXIST) {
	return r;
      }
      continue;			// opened meanwhile:  taken over below
    }
    if (r < 0) {
      return r;
    }
    if (w.state == rw_state::ENDED) {
      return -ESTALE;
    }
    if (w.state == rw_state::SUCCEEDED && w.runner == successor) {
      return 0;
    }
    r = write(dpp, rados, control, incarnation,
	      reclaim_window{rw_state::SUCCEEDED, successor}, ver);
    if (r != -ECANCELED) {
      return r;
    }
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {} kept changing under its takeover",
		reclaim_window_oid(incarnation));
  return -EBUSY;
}

int window_write(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		 const neorados::IOContext& control, uint64_t incarnation,
		 const reclaim_window& w, uint64_t ver)
{
  return write(dpp, rados, control, incarnation, w, ver);
}

int window_remove(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		  const neorados::IOContext& control, uint64_t incarnation)
{
  neorados::WriteOp op;
  op.remove();
  sys::error_code ec;
  rados.execute(neorados::Object{reclaim_window_oid(incarnation)}, control,
		std::move(op), ceph::async::use_blocked[ec]);
  if (ec && ec != sys::errc::no_such_file_or_directory) {
    return ceph::from_error_code(ec);
  }
  return 0;
}

} // namespace rgw::fsio
