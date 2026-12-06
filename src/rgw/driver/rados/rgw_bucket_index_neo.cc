// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_bucket_index_neo.h"

#include <chrono>
#include <condition_variable>
#include <mutex>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <fmt/ostream.h>

#include "common/async/blocked_completion.h"
#include "common/dout_fmt.h"
#include "common/error_code.h"
#include "neorados/cls/rgw.h"
#include "rgw/async_utils.h"
#include "rgw_bilog.h"
#include "rgw_datalog.h"
#include "rgw_rados.h"
#include "rgw_sal_rados.h"
#include "services/svc_bi_rados.h"
#include "services/svc_zone.h"

#define dout_subsys ceph_subsys_rgw

namespace asio = boost::asio;
namespace sys = boost::system;
namespace nrgw = neorados::cls::rgw;

namespace rgwrados::index {

namespace {

/* guard_reshard()'s and block_while_resharding()'s bounds, and
 * RGWReshardWait's wait */
constexpr int RESHARD_RETRIES = 10;
constexpr auto RESHARD_WAIT = std::chrono::seconds(5);
constexpr auto DRAIN_WAIT = std::chrono::seconds(30);

struct Outstanding {
  std::mutex m;
  std::condition_variable cv;
  uint64_t n = 0;
};
Outstanding outstanding;

/* the shard holding the object's entry, as BucketShard::init() resolves it */
struct Shard {
  neorados::Object oid;
  neorados::IOContext ioc;
  int id = -1;
};

int resolve(const DoutPrefixProvider* dpp, rgw::sal::RadosStore* store,
	    const RGWBucketInfo& info, const rgw_obj& obj, Shard* s)
{
  rgw_rados_ref ref;
  int r = store->svc()->bi_rados->open_bucket_index_shard(
    dpp, info, obj.get_hash_object(), &ref, &s->id);
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: {}: the index shard of {}:  {}", __func__,
		  fmt::streamed(obj), cpp_strerror(-r));
    return r;
  }
  s->oid = neorados::Object{ref.obj.oid};
  s->ioc = neorados::IOContext(ref.ioctx.get_id(), ref.ioctx.get_namespace());
  return 0;
}

/* after a reshard:  the bucket's info and the object's shard anew */
int refresh(const DoutPrefixProvider* dpp, rgw::sal::RadosStore* store,
	    RGWBucketInfo& info, const rgw_obj& obj, Shard* s)
{
  int r = store->getRados()->get_bucket_info(
    store->svc(), info.bucket.tenant, info.bucket.name, info, nullptr,
    null_yield, dpp, store->ctl()->bucket);
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: {}: the bucket info of {} after a "
		  "reshard:  {}", __func__, info.bucket.name, cpp_strerror(-r));
    return r;
  }
  return resolve(dpp, store, info, obj, s);
}

/* block_while_resharding()'s wait:  until the shard is not resharding, the
 * bucket's info then refreshed;  a stuck flag is RGW's reshard machinery's
 * to clear */
asio::awaitable<int> wait_reshard(const DoutPrefixProvider* dpp,
				  rgw::sal::RadosStore* store,
				  RGWBucketInfo& info, const rgw_obj& obj,
				  Shard& s)
{
  auto& rados = store->get_neorados();
  for (int i = 1; i <= RESHARD_RETRIES; ++i) {
    cls_rgw_bucket_instance_entry entry;
    sys::error_code ec;
    neorados::ReadOp op;
    op.exec(nrgw::get_bucket_resharding(&entry, &ec));
    auto [e] = co_await rados.execute(s.oid, s.ioc, std::move(op), nullptr,
				      asio::as_tuple(asio::use_awaitable));
    const int r = ceph::from_error_code(e ? e : ec);
    if (r == -ENOENT || (r == 0 && !entry.resharding())) {
      co_return refresh(dpp, store, info, obj, &s);
    }
    if (r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: {}: the resharding status of {}:  {}",
		    __func__, info.bucket.name, cpp_strerror(-r));
      co_return r;
    }
    ldpp_dout_fmt(dpp, 20, "{}: {} still resharding, try {}", __func__,
		  info.bucket.name, i);
    asio::steady_timer t(co_await asio::this_coro::executor, RESHARD_WAIT);
    co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
  }
  co_return -ERR_BUSY_RESHARDING;
}

/* guard_reshard():  the op on the object's shard, under the resharding
 * guard;  a missing shard re-resolved, a reshard waited out */
template <typename MakeOp>
asio::awaitable<int> guarded(const DoutPrefixProvider* dpp,
			     rgw::sal::RadosStore* store, RGWBucketInfo& info,
			     const rgw_obj& obj, Shard& s, MakeOp make_op)
{
  auto& rados = store->get_neorados();
  int r = resolve(dpp, store, info, obj, &s);
  for (int i = 0; r == 0 && i < RESHARD_RETRIES; ++i) {
    neorados::WriteOp op;
    op.assert_exists();			// the shard must exist
    op.exec(nrgw::guard_bucket_resharding(-ERR_BUSY_RESHARDING));
    make_op(op);
    auto [e] = co_await rados.execute(s.oid, s.ioc, std::move(op),
				      asio::as_tuple(asio::use_awaitable));
    r = ceph::from_error_code(e);
    if (r == -ENOENT) {
      r = refresh(dpp, store, info, obj, &s);
      if (r == 0) {
	r = -ENOENT;
	continue;
      }
    } else if (r == -ERR_BUSY_RESHARDING) {
      r = co_await wait_reshard(dpp, store, info, obj, s);
      if (r == 0) {
	r = -ERR_BUSY_RESHARDING;
	continue;
      }
    }
    break;
  }
  co_return r;
}

/* cls_obj_complete_op():  the bucket log by its layout -- in the index with
 * the op, or a FIFO entry flushed first -- the op, then the data log */
asio::awaitable<int> complete_op(const DoutPrefixProvider* dpp,
				 rgw::sal::RadosStore* store,
				 RGWBucketInfo info, rgw_obj obj,
				 RGWModifyOp op_type, std::string tag,
				 rgw_bucket_entry_ver ver,
				 rgw_bucket_dir_entry_meta meta,
				 uint16_t bilog_flags, rgw_zone_set zones_trace,
				 bool log_op)
{
  auto* rados = store->getRados();
  const bool log_data = log_op && store->svc()->zone->need_to_log_data();
  const bool in_index = info.layout.logs.empty() ||
    info.layout.logs.back().layout.type != rgw::BucketLogType::FIFO;
  rgw_bucket_dir_entry ent;
  obj.key.get_index_key(&ent.key);
  ent.meta = meta;
  ent.ver = ver;
  const cls_rgw_obj_key key(ent.key.name, ent.key.instance);
  Shard s;
  if (int r = resolve(dpp, store, info, obj, &s); r < 0) {
    co_return r;
  }
  zones_trace.insert(store->svc()->zone->get_zone().id,
		     rgw_bucket_shard(info.bucket, s.id).get_key());
  if (!in_index && log_data && info.datasync_flag_enabled()) {
    auto batch = rados->get_or_create_fifo_bilog_batch(dpp, info);
    batch.add_maybe_flush(op_type, ent, zones_trace);
    if (int r = co_await batch.co_flush(); r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: {}: the bucket log entry of {}:  {}",
		    __func__, fmt::streamed(obj), cpp_strerror(-r));
      co_return r;
    }
  }
  const bool op_log = in_index && log_data;
  int r = co_await guarded(
    dpp, store, info, obj, s, [&](neorados::WriteOp& op) {
      op.exec(nrgw::bucket_complete(op_type, tag, ver, key, meta, nullptr,
				    op_log, bilog_flags, &zones_trace,
				    obj.key.get_loc()));
    });
  if (r < 0) {
    co_return r;
  }
  /* add_datalog_entry():  a FIFO log's shard by the key's hash */
  if (log_data && !info.layout.logs.empty()) {
    const auto& log = info.layout.logs.back();
    const int shard = log.layout.type == rgw::BucketLogType::FIFO ?
      RGWSI_BucketIndex_RADOS::bucket_shard_index(
	obj.get_hash_object(), log.layout.fifo.num_shards) : s.id;
    try {
      co_await store->svc()->datalog_rados->add_entry(dpp, info, log, shard);
    } catch (const sys::system_error& e) {
      ldpp_dout_fmt(dpp, -1, "ERROR: {}: the data log entry of {}:  {}",
		    __func__, fmt::streamed(obj), e.what());
      co_return ceph::from_error_code(e.code());
    }
  }
  co_return 0;
}

} // anonymous namespace

Update::Update(rgw::sal::RadosStore* store, const RGWBucketInfo& bucket_info,
	       const rgw_obj& obj)
  : store(store), bucket_info(bucket_info), obj(obj)
{
}

int Update::prepare(const DoutPrefixProvider* dpp, RGWModifyOp op_type,
		    optional_yield y)
{
  op = op_type;
  if (optag.empty()) {
    append_rand_alpha(dpp->get_cct(), optag, optag, 32);
  }
  const cls_rgw_obj_key key(obj.key.get_index_key_name(), obj.key.instance);
  auto make_op = [&](neorados::WriteOp& o) {
    o.exec(nrgw::bucket_prepare(op, optag, key, obj.key.get_loc()));
  };
  /* the first attempt as one call on the caller's wait:  the coroutine,
   * with its hop to the RADOS executor and back, only for what it is
   * for, a missing shard re-resolved or a reshard waited out */
  Shard s;
  int r = resolve(dpp, store, bucket_info, obj, &s);
  if (r == 0) {
    neorados::WriteOp o;
    o.assert_exists();			// the shard must exist
    o.exec(nrgw::guard_bucket_resharding(-ERR_BUSY_RESHARDING));
    make_op(o);
    sys::error_code ec;
    auto& rados = store->get_neorados();
    if (y) {
      rados.execute(s.oid, s.ioc, std::move(o), y.get_yield_context()[ec]);
    } else {
      maybe_warn_about_blocking(dpp);
      rados.execute(s.oid, s.ioc, std::move(o), ceph::async::use_blocked[ec]);
    }
    r = ceph::from_error_code(ec);
  }
  if (r == -ENOENT || r == -ERR_BUSY_RESHARDING) {
    auto run = [this, dpp, &make_op]() -> asio::awaitable<int> {
      Shard s;
      co_return co_await guarded(dpp, store, bucket_info, obj, s, make_op);
    };
    if (int e = rgw::run_coro(dpp, store->get_neorados().get_executor(),
			      run(), r, "index prepare", y); e < 0) {
      r = e;
    }
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 1, "{}: the index prepare of {}:  {}", __func__,
		  fmt::streamed(obj),
		  cpp_strerror(-r));
    return r;
  }
  prepared = true;
  return 0;
}

void Update::complete(const DoutPrefixProvider* dpp, int64_t pool,
		      uint64_t epoch, const rgw_bucket_dir_entry_meta& meta,
		      bool log_op)
{
  if (!prepared) {
    return;
  }
  rgw_bucket_entry_ver ver;
  ver.pool = pool;
  ver.epoch = epoch;
  send(dpp, op, ver, meta, log_op);
}

void Update::cancel(const DoutPrefixProvider* dpp, bool log_op)
{
  if (!prepared) {
    return;
  }
  rgw_bucket_entry_ver ver;
  ver.pool = -1;
  send(dpp, CLS_RGW_OP_CANCEL, ver, rgw_bucket_dir_entry_meta{}, log_op);
  prepared = false;
}

/* the complete or cancel, on the RADOS executor;  counted until it ends,
 * for drain_completions() */
void Update::send(const DoutPrefixProvider* dpp, RGWModifyOp op_type,
		  const rgw_bucket_entry_ver& ver,
		  const rgw_bucket_dir_entry_meta& meta, bool log_op)
{
  {
    std::lock_guard l(outstanding.m);
    ++outstanding.n;
  }
  /* the coroutine holds copies:  it outlives this object and its caller's
   * prefix provider */
  auto cct = dpp->get_cct();
  asio::co_spawn(
    store->get_neorados().get_executor(),
    [store = store, info = bucket_info, obj = obj, op = op_type, tag = optag,
     ver, meta, flags = bilog_flags, trace = zones_trace, log_op,
     cct]() -> asio::awaitable<void> {
      const DoutPrefix p(cct, dout_subsys, "rgw index complete (neorados): ");
      int r = co_await complete_op(&p, store, info, obj, op, tag, ver, meta,
				   flags, trace, log_op);
      if (r < 0) {
	ldpp_dout_fmt(&p, 0, "ERROR: the index {} of {}:  {};  left to "
		      "dir-suggest", op == CLS_RGW_OP_CANCEL ? "cancel" :
		      "complete", fmt::streamed(obj), cpp_strerror(-r));
      }
    },
    [](std::exception_ptr) {
      std::lock_guard l(outstanding.m);
      if (--outstanding.n == 0) {
	outstanding.cv.notify_all();
      }
    });
}

void drain_completions(const DoutPrefixProvider* dpp)
{
  std::unique_lock l(outstanding.m);
  if (!outstanding.cv.wait_for(l, DRAIN_WAIT,
			       [] { return outstanding.n == 0; })) {
    ldpp_dout_fmt(dpp, 0, "WARNING: {}: {} index completes still running, "
		  "left to dir-suggest", __func__, outstanding.n);
  }
}

} // namespace rgwrados::index
