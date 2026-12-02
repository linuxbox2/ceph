// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The bucket index's cls_rgw calls as neorados ops:  the prepare, the
 * complete (and its cancel), the resharding guard and the resharding
 * status, encoding the structs cls_rgw_client.cc's librados forms encode */

#pragma once

#include <list>
#include <string>

#include <boost/system/error_code.hpp>
#include <boost/system/errc.hpp>

#include "include/neorados/RADOS.hpp"
#include "cls/rgw/cls_rgw_ops.h"

namespace neorados::cls::rgw {

namespace m = ::cls::rgw::method;

/* the op fails with `err` while the shard is resharding */
[[nodiscard]] inline auto guard_bucket_resharding(int err)
{
  cls_rgw_guard_bucket_resharding_op call;
  call.ret_err = err;
  buffer::list bl;
  encode(call, bl);
  return ClsWriteOp{[bl = std::move(bl)](WriteOp& op) {
    op.exec(m::guard_bucket_resharding, bl);
  }};
}

[[nodiscard]] inline auto bucket_prepare(RGWModifyOp op_type,
					 const std::string& tag,
					 const cls_rgw_obj_key& key,
					 const std::string& locator)
{
  rgw_cls_obj_prepare_op call;
  call.op = op_type;
  call.tag = tag;
  call.key = key;
  call.locator = locator;
  buffer::list bl;
  encode(call, bl);
  return ClsWriteOp{[bl = std::move(bl)](WriteOp& op) {
    op.exec(m::bucket_prepare_op, bl);
  }};
}

/* the complete, or with CLS_RGW_OP_CANCEL the prepare's cancel */
[[nodiscard]] inline auto bucket_complete(
  RGWModifyOp op_type, const std::string& tag,
  const rgw_bucket_entry_ver& ver, const cls_rgw_obj_key& key,
  const rgw_bucket_dir_entry_meta& meta,
  const std::list<cls_rgw_obj_key>* remove_objs, bool log_op,
  uint16_t bilog_flags, const rgw_zone_set* zones_trace,
  const std::string& locator)
{
  rgw_cls_obj_complete_op call;
  call.op = op_type;
  call.op_tag = tag;
  call.key = key;
  call.ver = ver;
  call.meta = meta;
  call.log_op = log_op;
  call.bilog_flags = bilog_flags;
  call.locator = locator;
  if (remove_objs) {
    call.remove_objs = *remove_objs;
  }
  if (zones_trace) {
    call.zones_trace = *zones_trace;
  }
  buffer::list bl;
  encode(call, bl);
  return ClsWriteOp{[bl = std::move(bl)](WriteOp& op) {
    op.exec(m::bucket_complete_op, bl);
  }};
}

/* the shard's resharding status */
[[nodiscard]] inline auto get_bucket_resharding(
  cls_rgw_bucket_instance_entry* entry, boost::system::error_code* ec)
{
  buffer::list bl;
  encode(cls_rgw_get_bucket_resharding_op{}, bl);
  return ClsReadOp{[bl = std::move(bl), entry, ec](ReadOp& op) {
    op.exec(m::get_bucket_resharding, bl,
	    [entry, ec](boost::system::error_code e, const buffer::list& out) {
	      if (!e) {
		try {
		  cls_rgw_get_bucket_resharding_ret ret;
		  auto it = out.cbegin();
		  decode(ret, it);
		  *entry = std::move(ret.new_instance);
		} catch (const ceph::buffer::error&) {
		  e = make_error_code(boost::system::errc::bad_message);
		}
	      }
	      if (ec) {
		*ec = e;
	      }
	    });
  }};
}

} // namespace neorados::cls::rgw
