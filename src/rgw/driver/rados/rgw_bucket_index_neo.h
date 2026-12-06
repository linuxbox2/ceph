// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* A bucket index entry's update around a head write, as
 * RGWRados::Bucket::UpdateIndex makes it, dispatched through neorados:
 * the prepare synchronous, the complete and the cancel asynchronous on the
 * RADOS executor, as RGW's own are.  Each op is guarded on resharding:  a
 * missing shard re-resolves it, a reshard in progress is waited out, both
 * bounded as guard_reshard() bounds them.  The shard and the bucket log's
 * layout are RGW's computation;  the FIFO bucket log and the data log are
 * their neorados forms.  The prepare waits on the request's coroutine
 * when given one, as radosgw's front end gives it.  Meant for RGW's own
 * writers too, and to move to a shared location with them. */

#pragma once

#include <cstdint>
#include <list>
#include <string>

#include "cls/rgw/cls_rgw_types.h"
#include "common/async/yield_context.h"
#include "rgw_common.h"

class DoutPrefixProvider;
namespace rgw::sal { class RadosStore; }

namespace rgwrados::index {

class Update {
  rgw::sal::RadosStore* store;
  RGWBucketInfo bucket_info;		// refreshed by a reshard
  rgw_obj obj;
  std::string optag;
  RGWModifyOp op = CLS_RGW_OP_ADD;
  uint16_t bilog_flags = 0;
  rgw_zone_set zones_trace;
  bool prepared = false;
  void send(const DoutPrefixProvider* dpp, RGWModifyOp op_type,
	    const rgw_bucket_entry_ver& ver,
	    const rgw_bucket_dir_entry_meta& meta, bool log_op);

public:
  Update(rgw::sal::RadosStore* store, const RGWBucketInfo& bucket_info,
	 const rgw_obj& obj);

  /* the op tag, drawn by prepare():  the head write's new ID tag */
  const std::string& tag() const { return optag; }

  int prepare(const DoutPrefixProvider* dpp, RGWModifyOp op,
	      optional_yield y = null_yield);
  /* returns at once;  a failure is logged and left to the listing's
   * dir-suggest, as RGW's completion manager leaves one.  `epoch` is the
   * head write's object version, `pool` the head's pool */
  void complete(const DoutPrefixProvider* dpp, int64_t pool, uint64_t epoch,
		const rgw_bucket_dir_entry_meta& meta, bool log_op);
  /* returns at once, as complete() and RGW's own cancel
   * (cls_obj_complete_cancel(), an aio op):  a failure is logged and
   * left to the listing's dir-suggest */
  void cancel(const DoutPrefixProvider* dpp, bool log_op);
};

/* the completes still running, waited for at shutdown, bounded */
void drain_completions(const DoutPrefixProvider* dpp);

} // namespace rgwrados::index
