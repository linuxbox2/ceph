// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_fsio_node.h"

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

constexpr std::string_view NODE_XATTR = "fsio.node";

/* the record's stored form:  its incarnations, versioned */
void encode_record(const boost::container::flat_set<uint64_t>& s,
		   ceph::buffer::list& bl)
{
  ENCODE_START(1, 1, bl);
  encode(s, bl);
  ENCODE_FINISH(bl);
}

int decode_record(const ceph::buffer::list& bl,
		  boost::container::flat_set<uint64_t>* s)
{
  try {
    auto it = bl.cbegin();
    DECODE_START(1, it);
    decode(*s, it);
    DECODE_FINISH(it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  return 0;
}

/* the record and the object's version;  `exists` false:  no object */
int read_versioned(neorados::RADOS& rados, const neorados::IOContext& control,
		   const std::string& oid,
		   boost::container::flat_set<uint64_t>* s,
		   uint64_t* ver, bool* exists)
{
  s->clear();
  ceph::buffer::list bl;
  sys::error_code ec;
  neorados::ReadOp op;
  op.stat(nullptr, nullptr);
  op.get_xattr(NODE_XATTR, &bl);
  rados.execute(neorados::Object{oid}, control, std::move(op), nullptr,
		ceph::async::use_blocked[ec], ver);
  if (ec == sys::errc::no_such_file_or_directory) {
    *exists = false;
    return 0;
  }
  *exists = true;
  if (ec == sys::errc::no_message_available) {
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  return decode_record(bl, s);
}

/* `change` applied to the record, written under the version read;  a
 * change that raced is read and applied again */
template <typename F>
int update(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	   const neorados::IOContext& control, const std::string& node, F&& change)
{
  const auto oid = node_oid(node);
  for (int t = 0; t < 100; ++t) {
    boost::container::flat_set<uint64_t> s;
    uint64_t ver = 0;
    bool exists = false;
    if (int r = read_versioned(rados, control, oid, &s, &ver, &exists); r < 0) {
      return r;
    }
    if (!change(s)) {
      return 0;				// nothing to write
    }
    ceph::buffer::list bl;
    encode_record(s, bl);
    neorados::WriteOp op;
    if (exists) {
      op.assert_version(ver);
    } else {
      op.create(true);
    }
    op.setxattr(NODE_XATTR, std::move(bl));
    sys::error_code ec;
    rados.execute(neorados::Object{oid}, control, std::move(op),
		  ceph::async::use_blocked[ec]);
    if (!ec) {
      return 0;
    }
    if (ec != sys::errc::file_exists && ec != sys::errc::result_out_of_range &&
	ec != sys::errc::value_too_large && ec != sys::errc::operation_canceled) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  writing {}:  {}", oid, ec.message());
      return ceph::from_error_code(ec);
    }
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {} kept changing under its updates",
		oid);
  return -EBUSY;
}

} // anonymous namespace

int node_join(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	      const neorados::IOContext& control, const std::string& node,
	      uint64_t incarnation,
	      boost::container::flat_set<uint64_t>* predecessors)
{
  return update(dpp, rados, control, node, [&](auto& s) {
    *predecessors = s;
    predecessors->erase(incarnation);
    return s.insert(incarnation).second;
  });
}

int node_swept(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	       const neorados::IOContext& control, const std::string& node,
	       uint64_t incarnation)
{
  return update(dpp, rados, control, node, [&](auto& s) {
    return s.erase(incarnation) > 0;
  });
}

int node_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	      const neorados::IOContext& control, const std::string& node,
	      boost::container::flat_set<uint64_t>* incarnations)
{
  uint64_t ver = 0;
  bool exists = false;
  return read_versioned(rados, control, node_oid(node), incarnations, &ver,
			&exists);
}

} // namespace rgw::fsio
