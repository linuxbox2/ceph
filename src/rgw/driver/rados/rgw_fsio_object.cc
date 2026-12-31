// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_fsio_object.h"

#include <charconv>
#include <future>
#include <algorithm>
#include <fmt/ranges.h>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include <boost/system/error_code.hpp>

#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw/cls_rgw_fsio_head_attrs.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "cls/rgw/cls_rgw_ops.h"
#include "common/async/blocked_completion.h"
#include "common/dout.h"
#include "common/error_code.h"
#include "common/dout_fmt.h"
#include "common/random_string.h"
#include "include/random.h"
#include "neorados/cls/rgw_fsio.h"
#include "rgw/async_utils.h"
#include "rgw_acl_s3.h"
#include "rgw_bucket_encryption.h"
#include "rgw_aio_throttle.h"
#include "cls/rgw/cls_rgw_fsio_head_attrs.h"
#include "rgw_bucket_index_neo.h"
#include "rgw_bucket_logging.h"
#include "rgw_bucket_logging_types.h"
#include "rgw_bucket_sync.h"
#include "rgw_fsio_incarnations.h"
#include "rgw_fsio_state_index.h"
#include "rgw_fsio_lock.h"
#include "rgw_obj_manifest.h"
#include "rgw_op.h"
#include "rgw_object_expirer_core.h"
#include "rgw_object_ownership.h"
#include "rgw_perf_counters.h"
#include "rgw_rados.h"
#include "services/svc_zone.h"
#include "rgw_sal_rados.h"
#include "rgw_tag.h"
#include "rgw_tools.h"

#define dout_subsys ceph_subsys_rgw

namespace sys = boost::system;

namespace rgw::sal {

cls_rgw_fsio_change fsio_change_of(const FSIOAttrSet& set,
				   const std::set<std::string>& remove);

/* §3.9:  the head op of an fsio_setattrs (below) */
int fsio_setattrs_on_head(const DoutPrefixProvider* dpp, RadosStore* store,
			  const RGWBucketInfo& info, const std::string& name,
			  cls_rgw_fsio_setattrs_op in, std::string* id_tag,
			  ceph::real_time* mtime, uint64_t origin = 0);
/* the same op on the object `key` names:  a head, or (stage 3) a
 * version's instance head, `in.target` saying which */
int fsio_setattrs_on(const DoutPrefixProvider* dpp, RadosStore* store,
		     const RGWBucketInfo& info, const rgw_obj_key& key,
		     cls_rgw_fsio_setattrs_op in, std::string* id_tag,
		     ceph::real_time* mtime, uint64_t origin = 0);
/* stage 3 (§3.9):  the OLH head's call, a change into the live sessions'
 * records;  `found` whether one took it */
int fsio_setattrs_olh(const DoutPrefixProvider* dpp, RadosStore* store,
		      const RGWBucketInfo& info, const std::string& name,
		      cls_rgw_fsio_setattrs_op in, bool* found,
		      uint64_t origin = 0);

/* stage 3 (§3.9, DECISIONS 2026-12-06):  the version an attribute call on
 * an object is made on, by what its OLH names:  the head itself (no OLH,
 * or the null version), a version's instance head, or none (a delete
 * marker);  for an instance, what a view and a guard need of it */
struct VersionTarget {
  enum class Kind : uint8_t { HEAD, INSTANCE, MARKER };
  Kind kind = Kind::HEAD;
  std::string instance;
  std::string id_tag;
  std::string tail_tag;
  std::optional<std::string> lineage_tag;
  ceph::real_time mtime;
  boost::container::flat_map<std::string, ceph::buffer::list> xattrs;
  /* the OLH head holds FSIO state:  a change also needs the OLH call
   * (DECISIONS 2026-12-06;  a session begun later is unreplaced) */
  bool olh_fsio = false;
  /* the head itself because the OLH names the null version (§2.5a) */
  bool null_current = false;
};
int resolve_version(const DoutPrefixProvider* dpp, RadosStore* store,
		    const RGWBucketInfo& info, const std::string& name,
		    VersionTarget* out);
std::string displaced_of(const DoutPrefixProvider* dpp, RadosStore* store,
			 const RGWBucketInfo& info, const std::string& name,
			 const VersionTarget& vt);
std::optional<std::string> stale_tag_of(
  const DoutPrefixProvider* dpp, RadosStore* store, const RGWBucketInfo& info,
  const std::string& name,
  const boost::container::flat_map<std::string, ceph::buffer::list>& x);
int fsio_log_journal(const DoutPrefixProvider* dpp, RadosStore* store,
		     Bucket* bucket, const rgw_obj_key& key,
		     const std::string& op, const std::string& etag,
		     uint64_t size);

/* §4.5:  one call's chunk operations in flight together, at most a window
 * of them;  it completes when the last does, keeping the error of the
 * piece at the lowest offset */
struct RadosFSIOObject::IoBatch {
  ceph::mutex lock = ceph::make_mutex("RadosFSIOObject::IoBatch");
  ceph::condition_variable cond;
  unsigned outstanding = 0;
  int first = 0;
  uint64_t first_bad = std::numeric_limits<uint64_t>::max();

  void start(uint64_t window) {
    std::unique_lock l{lock};
    cond.wait(l, [&] { return outstanding < window; });
    ++outstanding;
  }
  void done(uint64_t ofs, int r) {
    std::lock_guard l{lock};
    if (r < 0 && ofs < first_bad) {
      first_bad = ofs;
      first = r;
    }
    --outstanding;
    cond.notify_all();
  }
  void wait() {
    std::unique_lock l{lock};
    cond.wait(l, [&] { return outstanding == 0; });
  }
};

namespace {
/* §3.7:  an op's check of the chunk write fence, ECANCELED where it is */
ceph::buffer::list fence_check()
{
  rgw_cls_obj_check_attrs_prefix fence;
  fence.check_prefix = "user.rgw.fsio.fence";
  fence.fail_if_exist = true;
  ceph::buffer::list bl;
  encode(fence, bl);
  return bl;
}
ceph::mono_time join_deadline(const DoutPrefixProvider* dpp)
{
  return ceph::mono_clock::now() +
    dpp->get_cct()->_conf.get_val<std::chrono::seconds>("rgw_fsio_join_wait");
}
/* the FSIO prefix, RGW's manifest and cls_refcount's tags:  what every
 * FSIO clone drops (§2.4, plan §6.7, X16) */
const std::vector<std::string> CLONE_DROPS{"user.rgw.fsio.", RGW_ATTR_MANIFEST,
					   "refcount"};
/* a finalize's, of a shadow's own chunks (§3.7 step 3a):  the fence alone of
 * FSIO's, each chunk keeping its truncate number, and the shadow head its
 * pseudo-manifest and its record, a truncate under way with it */
const std::vector<std::string> RECLONE_DROPS{"user.rgw.fsio.fence",
					     RGW_ATTR_MANIFEST, "refcount"};
bool is_null(const std::string& instance)
{
  return instance.empty() || instance == "null";
}
/* recovery core 1.2:  the incarnations with an opens record among a head's
 * attributes (user.rgw.fsio.m.<incarnation>), less `self` */
bc::flat_set<uint64_t> recorded_incarnations(
  const bc::flat_map<std::string, ceph::buffer::list>& attrs, uint64_t self)
{
  static constexpr std::string_view prefix = "user.rgw.fsio.m.";
  bc::flat_set<uint64_t> incs;
  for (auto i = attrs.lower_bound(std::string(prefix));
       i != attrs.end() && i->first.starts_with(prefix); ++i) {
    const auto hex = std::string_view(i->first).substr(prefix.size());
    uint64_t inc = 0;
    const auto [end, ec] = std::from_chars(hex.data(), hex.data() + hex.size(),
					   inc, 16);
    if (ec == std::errc() && end == hex.data() + hex.size() && inc != self) {
      incs.insert(inc);
    }
  }
  return incs;
}
} // anonymous namespace

int RadosFSIOObject::leased()
{
  if (expiring && target == h.incarnation) {
    return 0;			// its own pass, rearming
  }
  auto* rados = store->getRados();
  uint64_t unset = std::numeric_limits<uint64_t>::max();
  lease_gen.compare_exchange_strong(unset, rados->fsio_lease_gen());
  DoutPrefix p(store->ctx(), dout_subsys, "rgw fsio: ");
  const int r = rados->fsio_lease(&p, lease_gen.load());
  if (r == -ESTALE) {
    stale = true;
  }
  return r;
}

namespace {

/* recovery core 1.2 (DECISIONS 2026-12-30):  a call on `name`'s head was refused
 * BUSY:  a rename's hold there whose gateway is declared dead, or has no key,
 * cleared, by the pass over the head for it.  Whether one was:  the call is then
 * tried again */
bool clear_dead_hold(const DoutPrefixProvider* dpp, RadosStore* store,
		     const RGWBucketInfo& info, const std::string& name,
		     const std::string& head_oid,
		     const neorados::IOContext& head_ioc);
/* FSIO_LOCKING_DESIGN.md §6.3 (C3):  an NFS attribute change of `name`, refused by
 * another gateway's client's delegation:  recalled, and the client that made the
 * change told to try again, -EAGAIN */
int recall_refusing(const DoutPrefixProvider* dpp, RadosStore* store,
		    const RGWBucketInfo& info, const std::string& name,
		    const std::string& head_oid,
		    const neorados::IOContext& head_ioc);

} // anonymous namespace

int RadosFSIOObject::exec(const std::string& oid,
			  const neorados::IOContext& ioc, neorados::WriteOp op)
{
  if (int r = leased(); r < 0) {
    return r;
  }
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{oid}, ioc, std::move(op),
				ceph::async::use_blocked[ec]);
  const int r = ceph::from_error_code(ec);
  if (r == -CLS_RGW_ERR_FSIO_FENCED) {
    /* recovery core 1.3:  a reclaim elsewhere fenced this handle here */
    stale = true;
    return -ESTALE;
  }
  return r;
}

int RadosFSIOObject::exec_head(const std::string& oid,
			       const neorados::IOContext& ioc,
			       neorados::WriteOp op)
{
  op.set_mtime(ceph::real_time{});
  return exec(oid, ioc, std::move(op));
}

const char* RadosFSIOObject::phase_name(Phase p)
{
  static constexpr const char* names[] = {
    "hint_in", "join", "construct", "ready", "extend", "write", "attrs",
    "report", "leave", "pub_hint", "prepare", "head_write", "cleanup",
    "hint_out"};
  return names[size_t(p)];
}

#ifdef WITH_RGW_FSIO_PHASES
RadosFSIOObject::Timed::~Timed()
{
  const auto d = ceph::mono_clock::now() - t0;
  std::lock_guard l{o.state_lock};
  o.phases_.t[size_t(p)] += d;
  ++o.phases_.calls[size_t(p)];
}

void RadosFSIOObject::phase_busy(ceph::timespan slept)
{
  std::lock_guard l{state_lock};
  ++phases_.busy;
  phases_.slept += slept;
}

void RadosFSIOObject::phase_retry()
{
  std::lock_guard l{state_lock};
  ++phases_.publish_retries;
}

std::optional<RadosFSIOObject::Phases> RadosFSIOObject::phases() const
{
  std::lock_guard l{state_lock};
  return phases_;
}

void RadosFSIOObject::log_phases(const DoutPrefixProvider* dpp)
{
  if (!dpp->get_cct()->_conf->subsys.should_gather(ceph_subsys_rgw, 5)) {
    return;
  }
  const auto p = *phases();
  auto us = [&p] (Phase ph) {
    return std::chrono::duration<double, std::micro>(p.t[size_t(ph)]).count();
  };
  double total = 0;
  std::string parts;
  for (size_t i = 0; i < size_t(Phase::n); ++i) {
    const auto ph = Phase(i);
    double v = us(ph);
    /* the nested ones out of their outer phase */
    if (ph == Phase::construct) {
      v -= us(Phase::ready);
    } else if (ph == Phase::write) {
      v -= us(Phase::extend);
    }
    total += v;
    parts += fmt::format(" {} {:.0f}", phase_name(ph), v);
  }
  ldpp_dout_fmt(dpp, 5, "FSIO session {} {}:  {:.0f} us;{} (busy {}, slept {:.0f} us, "
		"head write retries {})", head_oid, wcs.to_str(), total, parts,
		p.busy, std::chrono::duration<double, std::micro>(p.slept).count(),
		p.publish_retries);
}
#else
std::optional<RadosFSIOObject::Phases> RadosFSIOObject::phases() const
{
  return std::nullopt;
}
#endif

cls_rgw_fsio_hint_op RadosFSIOObject::open_op(bool on_instance) const
{
  cls_rgw_fsio_hint_op in;
  in.hint.kind = cls_rgw_fsio_hint_kind::OPEN;
  in.hint.target = on_instance ? cls_rgw_fsio_hint_target::INSTANCE_HEAD
			       : cls_rgw_fsio_hint_target::HEAD;
  in.hint.bucket = info.bucket;
  in.hint.key = on_instance ? rgw_obj_key(key.name, inst) : rgw_obj_key(key.name);
  in.hint.incarnation = h.incarnation;
  in.hint.handle = h.handle;
  in.oid = on_instance ? inst_oid : head_oid;
  return in;
}

cls_rgw_fsio_hint_op RadosFSIOObject::publish_op(const cls_rgw_fsio_id& r) const
{
  cls_rgw_fsio_hint_op in;
  in.hint.kind = cls_rgw_fsio_hint_kind::PUBLISH;
  in.hint.target = cls_rgw_fsio_hint_target::HEAD;
  in.hint.bucket = info.bucket;
  in.hint.key = rgw_obj_key(key.name);
  in.hint.incarnation = h.incarnation;
  in.hint.handle = h.handle;
  in.hint.r = r;
  in.oid = head_oid;
  return in;
}

std::string RadosFSIOObject::hint_shard(const DoutPrefixProvider* dpp,
					const std::string& oid) const
{
  const auto shards = static_cast<uint32_t>(
    dpp->get_cct()->_conf.get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  return rgw::fsio::state_index_shard_oid(rgw::fsio::state_index_shard(oid, shards));
}

int RadosFSIOObject::unhint_both(const DoutPrefixProvider* dpp,
				 const cls_rgw_fsio_id& r)
{
  Timed timed{*this, Phase::hint_out};	// plan 9g
  /* both on the head's shard;  the publish hint first, as when apart */
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::state_index_remove(publish_op(r)));
  op.exec(neorados::cls::rgw_fsio::state_index_remove(open_op(false)));
  ++n_hint_ops;
  int e = exec(hint_shard(dpp, head_oid), store->getRados()->fsio_state_index_ioc(),
	       std::move(op));
  if (e < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  removing the publish hint for {} and "
		  "the open hint of {}.{} on {}:  {}", r.to_str(),
		  h.incarnation, h.handle, head_oid, cpp_strerror(-e));
  }
  return e;
}

int RadosFSIOObject::open_hint(const DoutPrefixProvider* dpp, bool add,
				   bool on_instance)
{
  if (!add && !on_instance && access_held) {
    return 0;			// R6's grace:  its window's end needs it
  }
  Timed timed{*this, add ? Phase::hint_in : Phase::hint_out};	// plan 9g
  const auto in = open_op(on_instance);
  const auto shard = hint_shard(dpp, in.oid);
  neorados::WriteOp op;
  if (add) {
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
  } else {
    op.exec(neorados::cls::rgw_fsio::state_index_remove(in));
  }
  ++n_hint_ops;
  int r = exec(shard, store->getRados()->fsio_state_index_ioc(), std::move(op));
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {} the open hint of {}.{} on "
		  "{}:  {}", (add ? "adding" : "removing"), h.incarnation,
		  h.handle, in.oid, cpp_strerror(-r));
  }
  return r;
}

int RadosFSIOObject::read_source(const DoutPrefixProvider* dpp,
				 const std::string& oid,
				 const neorados::IOContext& ioc, Source* src)
{
  *src = Source{};
  src->oid = oid;
  /* every xattr, not the two by name:  a head without one (a created or
   * tracking-only head, §2.2) would fail the whole op with ENODATA */
  neorados::ReadOp op;
  boost::container::flat_map<std::string, ceph::buffer::list> attrs;
  op.get_xattrs(&attrs);
  op.stat(&src->head_size, &src->mtime);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{oid}, ioc, std::move(op),
				nullptr, ceph::async::use_blocked[ec]);
  if (ec) {
    return ceph::from_error_code(ec);
  }
  src->incarnations = recorded_incarnations(attrs, h.incarnation);
  /* §3.5:  before the tags are moved out below */
  src->lineage_tag = fsio_lineage_tag(attrs);
  src->identity = cls_rgw_fsio::load_head_attrs(
    std::map<std::string, ceph::buffer::list>(attrs.begin(), attrs.end()))
    .fields.identity;
  const auto crypt = attrs.lower_bound(RGW_ATTR_CRYPT_PREFIX);
  if (attrs.contains(RGW_ATTR_COMPRESSION) ||
      (crypt != attrs.end() && crypt->first.starts_with(RGW_ATTR_CRYPT_PREFIX))) {
    src->declined = "compressed or encrypted";
  } else if (attrs.contains(RGW_ATTR_USER_MANIFEST) ||
	     attrs.contains(RGW_ATTR_SLO_MANIFEST)) {
    src->declined = "a Swift large-object manifest";
  }
  if (auto i = attrs.find(RGW_ATTR_ID_TAG); i != attrs.end()) {
    src->id_tag = std::move(i->second);
  }
  if (auto i = attrs.find(RGW_ATTR_TAIL_TAG); i != attrs.end()) {
    src->tail_tag = std::move(i->second);
  }
  if (auto i = attrs.find(RGW_ATTR_MANIFEST); i != attrs.end()) {
    src->manifest = std::move(i->second);
  }
  /* the object's size is the manifest's;  an object without one is its
   * head */
  src->size = src->head_size;
  if (src->manifest.length()) {
    try {
      RGWObjManifest m;
      auto it = src->manifest.cbegin();
      decode(m, it);
      src->size = m.get_obj_size();
      if (!src->declined && m.is_tier_type_s3()) {
	src->declined = "a cloud-tiered stub";
      }
    } catch (const ceph::buffer::error& e) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  undecodable manifest on {}:  {}",
		    oid, e.what());
      return -EIO;
    }
  }
  return 0;
}

int RadosFSIOObject::read_olh(const DoutPrefixProvider* dpp, Olh* olh)
{
  ceph::buffer::list info_bl;
  neorados::ReadOp op;
  sys::error_code info_ec, tag_ec, ver_ec;
  op.get_xattr(RGW_ATTR_OLH_INFO, &info_bl, &info_ec);
  op.get_xattr(RGW_ATTR_OLH_ID_TAG, &olh->id_tag, &tag_ec);
  op.get_xattr(RGW_ATTR_OLH_VER, &olh->ver, &ver_ec);
  bc::flat_map<std::string, ceph::buffer::list> attrs;
  op.get_xattrs(&attrs);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				std::move(op), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_message_available) {
    return -ENOENT;		// no OLH attributes:  the head is the object's
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  if (info_ec || !info_bl.length()) {
    return -ENOENT;		// no OLH:  the head is the object's
  }
  olh->incarnations = recorded_incarnations(attrs, h.incarnation);
  try {
    RGWOLHInfo oi;
    auto it = info_bl.cbegin();
    decode(oi, it);
    if (oi.removed) {
      olh->removed = true;	// a delete marker:  no current version
      return 0;
    }
    olh->instance = oi.target.key.instance;
  } catch (const ceph::buffer::error& e) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  undecodable OLH info on {}:  {}",
		  head_oid, e.what());
    return -EIO;
  }
  return 0;
}

int RadosFSIOObject::ocnt_add(const DoutPrefixProvider* dpp)
{
  rgw_raw_obj raw;
  store->getRados()->obj_to_raw(info.placement_rule,
				rgw_obj(info.bucket, rgw_obj_key(key.name, inst)),
				&raw);
  inst_oid = raw.oid;
  try {
    inst_ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
				   ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  /* §4.3:  the hint before every ocnt_add */
  if (int r = open_hint(dpp, true, true); r < 0) {
    return r;
  }
  inst_hinted = true;
  cls_rgw_fsio_ocnt_op in;
  in.holder = h;
  cls_rgw_fsio_ocnt_add_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::ocnt_add(in, &ret));
  int r = exec_head(inst_oid, inst_ioc, std::move(op));
  if (r == 0 && !ret.gone) {
    counted = true;
    /* the content it is counted for, by the tag a deferred record names
     * it with (gc_tag_of(), E5):  its tail tag, else its ID tag */
    ceph::buffer::list idt, tailt;
    neorados::ReadOp rop;
    sys::error_code e1, e2, ec;
    rop.get_xattr(RGW_ATTR_ID_TAG, &idt, &e1);
    rop.get_xattr(RGW_ATTR_TAIL_TAG, &tailt, &e2);
    store->get_neorados().execute(neorados::Object{inst_oid}, inst_ioc,
				  std::move(rop), nullptr,
				  ceph::async::use_blocked[ec]);
    counted_tail_tag = tailt;
    counted_gc_tag = tailt.length() ? tailt.to_str() : idt.to_str();
    return 0;
  }
  /* §4.3:  a version gone keeps the hint only if the count holds the
   * handle (a publisher's instance write counted it);  the open fails
   * either way */
  if (r < 0 || !ret.held) {
    open_hint(dpp, false, true);
    inst_hinted = false;
  }
  return r < 0 ? r : -ENOENT;
}

int RadosFSIOObject::ocnt_remove(const DoutPrefixProvider* dpp)
{
  if (counted) {
    cls_rgw_fsio_ocnt_op in;
    in.holder = h;
    cls_rgw_fsio_flags_ret ret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::ocnt_remove(in, &ret));
    if (int r = exec_head(inst_oid, inst_ioc, std::move(op)); r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_ocnt_remove on {}:  {}",
		    inst_oid, cpp_strerror(-r));
      return r;
    }
    counted = false;
    if (ret.drained) {
      if (int d = drain_count(dpp); d < 0) {
	return d;
      }
    } else if (ret.left) {
      (void)drop_dead_readers(dpp);
    }
  }
  if (inst_hinted) {
    open_hint(dpp, false, true);
    inst_hinted = false;
  }
  return 0;
}

int RadosFSIOObject::join(const DoutPrefixProvider* dpp, bool writer,
			  Source* src, FSIOGeometry* g,
			  cls_rgw_fsio_join_ret* ret)
{
  Timed timed{*this, Phase::join};	// plan 9g
  /* §4.1, W13:  a join that must wait (§3.1 step 5) is retried with
   * backoff, for at most rgw_fsio_join_wait */
  const auto wait = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_join_wait");
  const auto until = ceph::mono_clock::now() + wait;
  auto backoff = std::chrono::milliseconds(50);
  static constexpr int tries = 10;	// of S3 writes landing in between
  bool looked = false;			// at whose rename hold refuses it
  /* (a), 2026-12-07:  a reader joining while the handle's write session
   * is built leaves the count on the version that session joined, which
   * its clone and its publish read;  the reader then reads what its
   * writer reads (open()) */
  const bool pinned = !writer && writing && constructed && counted;
  for (int t = 0; t < tries; ) {
    neorados::WriteOp op;
    std::string instance;
    bool absent = false;
    Olh olh;
    int r = info.versioned() ? read_olh(dpp, &olh) : -ENOENT;
    if (r < 0 && r != -ENOENT) {
      return r;
    }
    const bool read_olh_head = r == 0;
    if (r == 0 && olh.removed) {
      /* §3.1 step 0, §4.1, 8i:  a delete marker:  the name has no current
       * version;  only a writer's create joins, absent, guarded by the
       * OLH it read, so a version linked since fails it.  A name being
       * created over it exists from its create (§3.1, 2026-11-25):  any
       * open joins it, under the same guard */
      if (!writer || !create) {
	cls_rgw_fsio_hdr hdr;
	if (read_header(dpp, &hdr) < 0 || !hdr.created) {
	  return -ENOENT;
	}
      } else {
	absent = true;
      }
      if (counted && !pinned) {
	if (int u = ocnt_remove(dpp); u < 0) {
	  return u;
	}
      }
      *src = Source{};
      src->oid = head_oid;
      op.cmpxattr(RGW_ATTR_OLH_ID_TAG, neorados::cmp_op::eq, olh.id_tag);
      op.cmpxattr(RGW_ATTR_OLH_VER, neorados::cmp_op::eq, olh.ver);
    } else if (r == 0 && !is_null(olh.instance)) {
      /* §2.5:  count on the instance the OLH names;  a relink since the
       * last try moved it, so the old count comes off first */
      std::string soid = inst_oid;
      neorados::IOContext sioc = inst_ioc;
      if (pinned) {
	if (inst != olh.instance) {
	  if (int e = instance_obj(olh.instance, &soid, &sioc); e < 0) {
	    return e;
	  }
	}
      } else {
	if (counted && inst != olh.instance) {
	  if (int u = ocnt_remove(dpp); u < 0) {
	    return u;
	  }
	}
	if (!counted) {
	  inst = olh.instance;
	  if (int c = ocnt_add(dpp); c < 0) {
	    return c;
	  }
	}
	soid = inst_oid;
	sioc = inst_ioc;
      }
      instance = olh.instance;
      if (int s = read_source(dpp, soid, sioc, src); s < 0) {
	return s;
      }
      /* §6.2:  declined before the join, so it leaves no state */
      if (int e = source_geometry(dpp, *src, g); e < 0) {
	return e;
      }
      /* §3.1:  versioned, the OLH's ID tag and version are the guard */
      op.cmpxattr(RGW_ATTR_OLH_ID_TAG, neorados::cmp_op::eq, olh.id_tag);
      op.cmpxattr(RGW_ATTR_OLH_VER, neorados::cmp_op::eq, olh.ver);
    } else {
      /* unversioned, or the null version (§2.5a), joined as a head is */
      if (r == 0) {
	instance = "null";
	/* the null version is the head's:  a count on an instance this
	 * handle joined before (a rejoin, a second open after a version
	 * became the null one) comes off, as for a delete marker, so the
	 * handle's joined version is not left naming it */
	if (counted && !pinned) {
	  if (int u = ocnt_remove(dpp); u < 0) {
	    return u;
	  }
	}
      }
      int s = read_source(dpp, head_oid, head_ioc, src);
      if (s < 0 && s != -ENOENT) {
	return s;
      }
      /* §2.2:  no head, or a tracking-only one (no ID tag, no manifest):
       * the name has no S3 object;  a writer's create joins it, with no
       * guard, since it read no tag (§3.1 step 0, Z24), and so does any
       * open of a name being created, which the join decides from the
       * header (§3.1 step 1, 2026-11-25) */
      if (s == -ENOENT || (!src->id_tag.length() && !src->manifest.length())) {
	if (s == -ENOENT && (!writer || !create)) {
	  return -ENOENT;
	}
	if (s == -ENOENT) {
	  *src = Source{};
	  src->oid = head_oid;
	}
      } else {
	/* §6.2:  declined before the join, so it leaves no state */
	if (int e = source_geometry(dpp, *src, g); e < 0) {
	  return e;
	}
	if (src->id_tag.length()) {
	  op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, src->id_tag);
	}
      }
    }
    cls_rgw_fsio_join_op in;
    in.caller = h;
    in.seq = seq + 1;		// taken only if the call applies
    in.writer = writer;
    in.bypass_deny_write = writer && bypass_deny_write;
    in.nonce = ceph::util::generate_random_number<uint64_t>();
    /* §6.8:  a new shadow's id sorts after the published one's */
    in.counter_seed = g->max_counter() + 1;
    in.instance = instance;
    in.marker = info.bucket.marker;
    if (reclaim) {
      in.reclaim_client = reclaim->client;	// §9 (R6)
      in.expired.last = reclaim->from;
    }
    /* stage 3 (§3.5):  versioned, the joined version's lineage, keying a
     * writer's records before its first write */
    if (!instance.empty() && instance != "null") {
      in.lineage_tag = src->lineage_tag;
    }
    if (writer) {
      in.identity = identity;	// §3.5 item 6, Y16
      in.create = create;
      in.absent = absent;
      if (create && creation) {
	in.creation = creation;
	in.now = ceph::real_clock::now();
      }
    }
    if (auto co = store->getRados()->fsio_lock_coordinator; co && !mandatory) {
      mandatory = co->mandatory_of(head_ioc, head_oid);
    }
    op.exec(neorados::cls::rgw_fsio::join(in, ret));
    r = exec_head(head_oid, head_ioc, std::move(op));
    if (r == -ECANCELED) {
      ++t;
      continue;			// an S3 write or a relink landed:  read again
    }
    if (r == -CLS_RGW_ERR_FSIO_SHARE_DENIED) {
      /* §6, §7.5:  another gateway's share deny:  refused, not waited
       * on */
      ldpp_dout_fmt(dpp, 10, "FSIO:  {} of {}:  share denied",
		    writer ? "writer" : "reader", head_oid);
      return -ETXTBSY;
    }
    if (r == -CLS_RGW_ERR_FSIO_CONFLICT) {
      /* FSIO_LOCKING_DESIGN.md §6:  another gateway's client holds a
       * delegation this open conflicts with:  recalled, the open answered
       * EAGAIN (NFS4ERR_DELAY) */
      recall_conflicting(dpp, writer);
      return -EAGAIN;
    }
    if (r == -CLS_RGW_ERR_FSIO_BUSY && !std::exchange(looked, true) &&
	clear_dead_hold(dpp, store, info, key.name, head_oid, head_ioc)) {
      continue;
    }
    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
      /* the shadow is being constructed or published:  the whole wait,
       * a last try at its end */
      const auto now = ceph::mono_clock::now();
      if (now >= until) {
	ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_join on {} waited {}s:  EAGAIN",
		      head_oid, wait.count());
	return -EAGAIN;
      }
      phase_busy(std::min<ceph::timespan>(backoff, until - now));
      std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
      backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
      continue;
    }
    if (r < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_join as {} of {} by {}.{}:  {}",
		    (writer ? "writer" : "reader"), head_oid, h.incarnation,
		    h.handle, cpp_strerror(-r));
      return r;
    }
    seq = in.seq;
    /* the head as read before the join:  one recorded since is a late
     * landing, which the next join finds (FSIO invariant 16a) */
    clear_dead_records(dpp, read_olh_head ? olh.incarnations :
				  src->incarnations);
    if (ret->lockf && mandatory) {
      (void)mandatory->refresh();	// §6.2;  failed, its I/O reads it
    }
    if (writer) {
      /* the create was this join's:  a later write session on the handle
       * joins the name it made (§3.1 step 1) */
      create = 0;
      creation.reset();
    }
    return 0;
  }
  return -EAGAIN;
}

int RadosFSIOObject::find_deferred(const DoutPrefixProvider* dpp,
				   cls_rgw_fsio_replaced* rec)
{
  ceph::buffer::list bl;
  neorados::ReadOp op;
  op.get_xattr("user.rgw.fsio.ocnt", &bl, nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{inst_oid}, inst_ioc,
				std::move(op), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec) {
    return ceph::from_error_code(ec);
  }
  cls_rgw_fsio_ocnt oc;
  try {
    auto it = bl.cbegin();
    decode(oc, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  for (const auto& d : oc.deferred) {
    if (d.gc_tag == counted_gc_tag) {
      *rec = d;
      return 0;
    }
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the content {} counted on {} is "
		"neither the instance head's nor deferred", counted_gc_tag,
		inst_oid);
  return -ENOENT;
}

int RadosFSIOObject::source_geometry(const DoutPrefixProvider* dpp,
				     const Source& src, FSIOGeometry* g)
{
  if (src.declined) {
    ldpp_dout_fmt(dpp, 0, "FSIO:  {} is {}, which is not served (design "
		  "§6.1, §6.2)", src.oid, src.declined);
    return -ENXIO;
  }
  return make_geometry(dpp, src.manifest, g);
}

int RadosFSIOObject::make_geometry(const DoutPrefixProvider* dpp,
				   const ceph::buffer::list& manifest,
				   FSIOGeometry* g)
{
  const auto& zone = *store->svc()->zone;
  return FSIOGeometry::make(dpp, manifest, zone.get_zonegroup(),
			    zone.get_zone_params(), g);
}

int RadosFSIOObject::clone_chunks(const DoutPrefixProvider* dpp,
				  const FSIOGeometry& g,
				  const std::string& skip_oid,
				  const cls_rgw_fsio_id& id,
				  std::vector<cls_rgw_fsio_run>* runs)
{
  /* §4.1:  the clones in flight together, rgw_fsio_clone_window of them;
   * EEXIST is a resend's, done */
  auto aio = rgw::make_throttle(
    dpp->get_cct()->_conf.get_val<uint64_t>("rgw_fsio_clone_window"),
    null_yield);
  int first = 0;
  auto settle = [&] (rgw::AioResultList&& done) {
    for (auto& d : done) {
      if (d.result < 0 && d.result != -EEXIST && !first) {
	first = d.result;
	ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cloning {} for {}:  {}", d.obj.oid,
		      id.to_str(), cpp_strerror(-first));
      }
    }
    done.clear_and_dispose(std::default_delete<rgw::AioResultEntry>{});
  };
  std::map<rgw_pool, neorados::IOContext> iocs;
  /* the head's chunk always, a zero-length object's too */
  uint64_t ofs = 0;
  do {
    const FSIOChunk c = g.locate(dpp, ofs);
    ofs = c.ofs + c.capacity;
    if (c.hole) {
      continue;				// the shadow's too, and not reserved
    }
    if (!runs->empty() && runs->back().last + 1 == c.index) {
      runs->back().last = c.index;
    } else {
      runs->push_back({c.index, c.index});
    }
    /* the content's chunk, f(anchor, its id) when published (§6.4) */
    const rgw_raw_obj raw = FSIOGeometry::named(c, info.bucket.marker,
						std::nullopt);
    if (raw.oid == skip_oid) {
      continue;
    }
    /* a zero-length object's data chunk holds nothing, and an FSIO
     * publish's was never written */
    if (g.size() == 0) {
      continue;
    }
    auto ioc = iocs.find(raw.pool);
    if (ioc == iocs.end()) {
      try {
	ioc = iocs.emplace(raw.pool, rgw::init_iocontext(
			     dpp, store->get_neorados(), raw.pool,
			     rgw::create, ceph::async::use_blocked)).first;
      } catch (const sys::system_error& e) {
	first = ceph::from_error_code(e.code());
	break;
      }
    }
    auto cioc = ioc->second;
    if (!raw.loc.empty()) {
      cioc.set_key(raw.loc);
    }
    neorados::WriteOp op;
    op.clone_to(FSIOGeometry::named(c, info.bucket.marker, id).oid,
		CLONE_DROPS);
    settle(aio->get(raw, rgw::Aio::neorados_op(store->get_neorados(), cioc,
					       std::move(op), null_yield),
		    1, 0));
  } while (ofs < g.size() && !first);
  settle(aio->drain());
  return first;
}

int RadosFSIOObject::construct(const DoutPrefixProvider* dpp,
			       const Source& src, const cls_rgw_fsio_id& id)
{
  Timed timed{*this, Phase::construct};	// plan 9g
  shadow_head_role = src.head_size ? 'd' : 'a';	// the clone it makes (§2.4)
  const auto& marker = info.bucket.marker;
  const FSIOGeometry* g = &wgeo;
  FSIOGeometry deferred;
  cls_rgw_fsio_replaced rec;
  uint64_t size = src.size;
  if (counted) {
    /* §4.1 step 1:  the join on the OLH only allocated the shadow;  the
     * gateway clones the instance head, guarded by the tail tag read with
     * the count:  an attribute change sets a new ID tag but leaves the
     * content */
    neorados::WriteOp op;
    op.cmpxattr(RGW_ATTR_TAIL_TAG, neorados::cmp_op::eq, counted_tail_tag);
    op.clone_to(cls_rgw_fsio_clone_name(marker, src.head_size ? 'd' : 'a',
					id, inst_oid),
		CLONE_DROPS, {{"user.rgw.fsio.pm", src.manifest}});
    int r = exec_head(inst_oid, inst_ioc, std::move(op));
    if (r == -ECANCELED) {
      /* the version was rewritten or removed since the count:  its content
       * is the deferred record's, kept on the sibling f(instance, r), which
       * never changes */
      if (int d = find_deferred(dpp, &rec); d < 0) {
	return d;
      }
      auto sioc = inst_ioc;
      sioc.set_key(inst_oid);
      const auto sibling = cls_rgw_fsio_clone_name(marker, 'G', rec.clone,
						   inst_oid);
      uint64_t sib_size = 0;
      {
	neorados::ReadOp sop;
	sop.stat(&sib_size, nullptr);
	sys::error_code ec;
	store->get_neorados().execute(neorados::Object{sibling}, sioc,
				      std::move(sop), nullptr,
				      ceph::async::use_blocked[ec]);
	if (ec) {
	  return ceph::from_error_code(ec);
	}
      }
      neorados::WriteOp sop;
      sop.clone_to(cls_rgw_fsio_clone_name(marker, sib_size ? 'd' : 'a', id,
					   inst_oid),
		   CLONE_DROPS, {{"user.rgw.fsio.pm", rec.manifest}});
      r = exec_head(sibling, sioc, std::move(sop));
      if (int e = make_geometry(dpp, rec.manifest, &deferred); e < 0) {
	return e;
      }
      g = &deferred;
      size = deferred.size();
    }
    if (r < 0 && r != -EEXIST) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cloning the instance head {} for "
		    "{}:  {}", inst_oid, id.to_str(), cpp_strerror(-r));
      return r;
    }
  }
  std::vector<cls_rgw_fsio_run> runs;
  if (int r = clone_chunks(dpp, *g, counted ? inst_oid : head_oid, id, &runs);
      r < 0) {
    return r;
  }
  if (int r = init_record(dpp, size, src.mtime); r < 0) {
    return r;
  }
  cls_rgw_fsio_runs_op in;
  in.caller = h;
  in.cs = id;
  in.runs = runs;
  in.mtime = src.mtime;
  cls_rgw_fsio_ready_ret rret;
  int r;
  for (int tries = 0; ; ++tries) {
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::ready(in, &rret));
    {
      Timed timed{*this, Phase::ready};	// plan 9g
      r = exec_head(head_oid, head_ioc, std::move(op));
    }
    if (r != -CLS_RGW_ERR_FSIO_MTIME || tries > 0) {
      break;
    }
    /* the change value (2026-12-22, N-7):  an S3 change in place moved
     * the head since the record took its time:  the record takes the
     * head's time now, once;  moved again, the caller abandons the shadow
     * and the client tries again (EAGAIN) */
    neorados::ReadOp sop;
    sop.stat(nullptr, &in.mtime);
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				  std::move(sop), nullptr,
				  ceph::async::use_blocked[ec]);
    if (ec) {
      r = ceph::from_error_code(ec);
      break;
    }
    if (r = init_record(dpp, size, in.mtime); r < 0) {
      break;
    }
  }
  if (r == 0) {
    know(runs);
    if (rret.drained) {
      drain(dpp, *rret.drained);	// §4.1, F5:  a parent no longer held
    }
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_ready of {} on {}:  {}",
		  id.to_str(), head_oid, cpp_strerror(-r));
  }
  return r;
}

int RadosFSIOObject::ioc_for(const DoutPrefixProvider* dpp,
			     const rgw_raw_obj& raw, neorados::IOContext* ioc)
{
  std::optional<neorados::IOContext> found;
  {
    std::lock_guard l{state_lock};
    if (auto i = iocs.find(raw.pool); i != iocs.end()) {
      found = i->second;
    }
  }
  if (!found) {
    /* §4.5:  the pool's lookup, or its creation, outside the lock */
    try {
      found = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
				  rgw::create, ceph::async::use_blocked);
    } catch (const sys::system_error& e) {
      return ceph::from_error_code(e.code());
    }
    std::lock_guard l{state_lock};
    iocs.try_emplace(raw.pool, *found);
  }
  *ioc = *found;
  if (!raw.loc.empty()) {
    ioc->set_key(raw.loc);
  }
  return 0;
}

int RadosFSIOObject::read_header(const DoutPrefixProvider* dpp,
				 cls_rgw_fsio_hdr* hdr)
{
  ceph::buffer::list bl;
  neorados::ReadOp op;
  op.get_xattr("user.rgw.fsio.hdr", &bl, nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				std::move(op), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec) {
    return ceph::from_error_code(ec);
  }
  try {
    auto it = bl.cbegin();
    decode(*hdr, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  return 0;
}

int RadosFSIOObject::sequenced(const DoutPrefixProvider* dpp,
			       fu2::function_view<void(neorados::WriteOp&)> build)
{
  int r = 0;
  for (int i = 0; i < (twice ? 2 : 1); ++i) {
    neorados::WriteOp op;
    build(op);
    r = exec_head(head_oid, head_ioc, std::move(op));
    if (r < 0) {
      return r;
    }
  }
  ++seq;
  return r;
}

rgw_raw_obj RadosFSIOObject::shadow_chunk(uint64_t ofs) const
{
  return FSIOGeometry::named(wgeo.locate(&*ndp, ofs), info.bucket.marker,
			     wcs);
}

namespace {
/* a debug line's list of xattr names */
std::string xattr_names(const std::map<std::string, ceph::buffer::list>& x)
{
  std::string n;
  for (const auto& [k, v] : x) {
    n += n.empty() ? k : "," + k;
  }
  return n;
}
} // anonymous namespace

int RadosFSIOObject::stat_view(const DoutPrefixProvider* dpp,
			       struct stat* st, Attrs* attrs, FSIOView* view,
			       uint32_t flags)
{
  int sr;
  for (bool again = false; ; again = true) {
    std::optional<cls_rgw_fsio_id> session, other;
    {
      std::lock_guard l{state_lock};
      if (writing && constructed) {
	session = wcs;
      }
    }
    if (!session) {
      return -ENOTSUP;
    }
    auto b = store->get_bucket(info);
    auto obj = b->get_object(key);
    /* Part 2, item 5:  an update of this handle's under way may be in the
     * record as read, or not:  that one is waited for, and the newer of the two
     * taken.  Neither a write nor an update waits for this */
    auto newest = [this, &other](const cls_rgw_fsio_id& of,
				 cls_rgw_fsio_record& rec) {
      std::unique_lock l{state_lock};
      if (!(of == wcs)) {
	other = of;
	return;
      }
      rec_cond.wait(l, [this, want = rec_begun] { return rec_over >= want; });
      if (rec_of == of && rec_mtime > rec.mtime) {
	rec.size = rec_size;
	rec.mtime = rec_mtime;
      }
    };
    sr = static_cast<RadosObject*>(obj.get())->stat_fsio_view(
      dpp, st, attrs, view, session, flags, newest);
    if (sr < 0 || !other || again) {
      break;
    }
    /* §3.7, 2026-12-29:  the head names another shadow than the one this
     * handle writes:  if a finalize has moved its writer there, it follows,
     * and its own writes are the session's again.  One look, no wait */
    FinalizeMove to;
    if (follow_finalize_move(dpp, *session, ceph::mono_time::min(), &to) < 0 ||
	to != FinalizeMove::MOVED) {
      break;
    }
  }
  if (sr < 0 || !info.versioned()) {
    return sr;
  }
  /* rule 13, Z3:  versioned, fsio_stat gives no session view, and the
   * version the OLH names need not be the one the session joined:  the
   * session's live attributes, as fgetattrs() composes them */
  boost::container::flat_map<std::string, ceph::buffer::list> x;
  if (int r = versioned_live_attrs(dpp, &x); r < 0) {
    return r;
  }
  const std::map<std::string, ceph::buffer::list> xa(x.begin(), x.end());
  struct stat ls = *st;
  uint8_t present = 0;
  cls_rgw_fsio::nfs_stat(cls_rgw_fsio::load_head_attrs(xa),
			 xa.count(std::string(rgw::unix_fields::ATTR_TYPE)),
			 ceph::real_clock::from_timespec(st->st_mtim), &ls,
			 &present);
  st->st_mode = ls.st_mode;
  st->st_uid = ls.st_uid;
  st->st_gid = ls.st_gid;
  st->st_atim = ls.st_atim;
  st->st_ctim = ls.st_ctim;		// mtime:  the session's hint
  if (view) {
    view->has_uid = present & cls_rgw_fsio_identity::UID;
    view->has_gid = present & cls_rgw_fsio_identity::GID;
    view->has_mode = present & cls_rgw_fsio_identity::MODE;
  }
  if (attrs) {
    *attrs = xa;
  }
  return 0;
}

std::optional<FSIOWritten> RadosFSIOObject::written(
  const std::string& session) const
{
  std::lock_guard l{state_lock};
  if (!writing || !constructed ||
      (!session.empty() && !writes_session(session))) {
    return std::nullopt;
  }
  FSIOWritten w;
  if (rec_of == wcs) {
    w.record_size = rec_size;
    w.record_mtime = rec_mtime;
    w.recorded = rec_updated;
  }
  w.unrecorded = unrec;
  w.end = hwm;
  w.last = wmtime;
  return w;
}

int RadosFSIOObject::fstat(struct stat* st, uint32_t flags)
{
  bool via_kept = false;
  *st = {};
  st->st_mode = S_IFREG;
  st->st_nlink = 1;
  ceph::real_time mtime;
  bool fenced_too = false;
  for (int t = 0; ; ++t) {
    if (!reading && !writing) {
      /* §4.1, C8 (b):  a closed writer's own writes, until the publish */
      if (!kept) {
	return -EBADF;
      }
      if (int r = check_kept(&*ndp, &via_kept); r < 0) {
	return r;
      }
      if (!via_kept) {
	return -EBADF;
      }
    }
    if (!(via_kept || (writing && constructed) || reader_on_shadow)) {
      st->st_size = rgeo.size();
      mtime = rmtime;
      break;
    }
    /* the recovery core 2.5:  the record, which every gateway reads;  a
     * writer's own writes not recorded yet too [10].  A reader on the
     * shadow, its handle's or a creation's, as its reads see it (preadv());
     * a closed writer's own writes, recorded at its close (§4.1, C8 (b)) */
    const auto was = write_binding();
    int r = reread_record(&*ndp, nullptr, fenced_too);
    if (r == -ECANCELED && t < 3) {
      if (r = read_refused(&*ndp, was, &fenced_too); r < 0) {
	return r;
      }
      continue;
    }
    if (r < 0 && r != -ENOENT) {
      ldpp_dout_fmt(&*ndp, 1, "FSIO:  the record of {} on {}:  {}",
		    was.to_str(), head_oid, cpp_strerror(-r));
    }
    std::lock_guard l{state_lock};
    const bool own = writing && constructed && unrec;
    st->st_size = std::max(rec_size, own ? hwm : 0);
    mtime = std::max(rec_mtime, own ? wmtime : ceph::real_time{});
    break;
  }
  st->st_mtim = ceph::real_clock::to_timespec(mtime);
  st->st_blksize = 4096;
  st->st_blocks = (st->st_size + 511) / 512;
  return 0;
}

int RadosFSIOObject::hold(const DoutPrefixProvider* dpp, BindingId* id)
{
  Quiesce quiesced{this};			// §4.5
  if (!reading || reader_on_shadow || counted || info.versioned()) {
    return -ENOTSUP;
  }
  const BindingId b = next_held++;
  {
    std::lock_guard l{state_lock};
    held.emplace(b, Content{cs, rgeo, seg_oid, seg_tag, seg_moved, rmtime});
  }
  /* the view's reader joins again at the handle's next open
   * (revalidate()), the held one still counted */
  reading = false;
  *id = b;
  return 0;
}

int RadosFSIOObject::merge(const DoutPrefixProvider* dpp, BindingId id)
{
  Quiesce quiesced{this};			// §4.5
  auto it = held.find(id);
  if (it == held.end()) {
    return -EBADF;
  }
  if (!reading && !writing) {
    /* the view has no reader:  the held one becomes it, then follows */
    {
      std::lock_guard l{state_lock};
      cs = it->second.cs;
      rgeo = it->second.geo;
      seg_oid = it->second.seg_oid;
      seg_tag = it->second.seg_tag;
      seg_moved = it->second.seg_moved;
      rmtime = it->second.mtime;
      held.erase(it);
    }
    reading = true;
    return revalidate(dpp, 0);
  }
  return release(dpp, id);		// the view's reader is the one kept
}

int RadosFSIOObject::release(const DoutPrefixProvider* dpp, BindingId id)
{
  Quiesce quiesced{this};			// §4.5
  auto it = held.find(id);
  if (it == held.end()) {
    return -EBADF;
  }
  const auto c = it->second.cs;
  {
    std::lock_guard l{state_lock};
    held.erase(it);
  }
  cls_rgw_fsio_leave_ret ret;
  if (int r = leave(dpp, c, false, &ret); r < 0 && r != -EINVAL) {
    return r;
  } else if (r == 0 && ret.drained) {
    return drain(dpp, *ret.drained);
  }
  return 0;
}

int RadosFSIOObject::preadv_held(BindingId id, const struct iovec* iov,
				 int iovcnt, uint64_t ofs,
				 uint64_t* bytes_read, uint32_t flags)
{
  *bytes_read = 0;
  io_begin();
  struct End { RadosFSIOObject* o; ~End() { o->io_end(); } } end_io{this};
  Content* hc = nullptr;
  {
    std::lock_guard l{state_lock};
    auto it = held.find(id);
    if (it == held.end()) {
      return -EBADF;
    }
    hc = &it->second;
  }
  return read_from(&*ndp, iov, iovcnt, ofs, bytes_read, false, hc->geo,
		   hc->geo.size(), hc);
}

int RadosFSIOObject::fstat_held(BindingId id, struct stat* st,
				uint32_t flags)
{
  std::lock_guard l{state_lock};
  auto it = held.find(id);
  if (it == held.end()) {
    return -EBADF;
  }
  *st = {};
  st->st_mode = S_IFREG;
  st->st_nlink = 1;
  st->st_size = it->second.geo.size();
  st->st_mtim = ceph::real_clock::to_timespec(it->second.mtime);
  st->st_blksize = 4096;
  st->st_blocks = (st->st_size + 511) / 512;
  return 0;
}

int RadosFSIOObject::shadow_head_of(const DoutPrefixProvider* dpp,
				   std::string* oid, neorados::IOContext* ioc)
{
  const auto& base = counted ? inst_oid : head_oid;
  *ioc = counted ? inst_ioc : head_ioc;
  ioc->set_key(base);
  char role = shadow_head_role.load();
  /* 'a' first:  an 'a' object exists only as a shadow head (the head had
   * no inline data), while f(head, id, 'd') is also data chunk 0's clone */
  for (const char r : {'a', 'd'}) {
    if (role) {
      break;
    }
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(info.bucket.marker, r, wcs,
					       base)},
      *ioc, neorados::ReadOp{}.stat(nullptr, nullptr), nullptr,
      ceph::async::use_blocked[ec]);
    if (!ec) {
      role = r;
      shadow_head_role = r;
    }
  }
  if (!role) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no shadow head for {} on {}",
		  wcs.to_str(), base);
    return -EIO;
  }
  *oid = cls_rgw_fsio_clone_name(info.bucket.marker, role, wcs, base);
  return 0;
}

int RadosFSIOObject::record_call(
  const DoutPrefixProvider* dpp,
  fu2::function_view<void(neorados::WriteOp&)> f)
{
  std::string oid;
  neorados::IOContext ioc;
  if (int r = shadow_head_of(dpp, &oid, &ioc); r < 0) {
    return r;
  }
  neorados::WriteOp op;
  f(op);
  if (int r = exec(oid, ioc, std::move(op)); r < 0) {
    ldpp_dout_fmt(dpp, r == -ECANCELED ? 1 : 0, "{}FSIO:  the record of {} on "
		  "{}:  {}", r == -ECANCELED ? "" : "ERROR: ", wcs.to_str(), oid,
		  cpp_strerror(-r));
    return r;
  }
  return 0;
}

int RadosFSIOObject::update_record(
  const DoutPrefixProvider* dpp,
  fu2::function_view<void(neorados::WriteOp&)> f,
  fu2::function_view<void()> done)
{
  {
    std::lock_guard l{state_lock};
    ++rec_begun;
  }
  const int r = record_call(dpp, f);
  if (record_hook) {
    record_hook();			// test only
  }
  std::lock_guard l{state_lock};
  if (r == 0) {
    done();
  }
  rec_over = rec_begun;			// one at a time:  this one
  rec_cond.notify_all();
  return r;
}

int RadosFSIOObject::init_record(const DoutPrefixProvider* dpp,
				 uint64_t size, ceph::real_time mtime)
{
  /* a new shadow's shadow head, which no other writer reaches before
   * its fsio_ready:  set, not updated */
  cls_rgw_fsio_record rec;
  rec.size = size;
  rec.mtime = mtime;
  ceph::buffer::list bl;
  encode(rec, bl);
  {
    std::lock_guard l{state_lock};
    rec_tc = 0;
    unrec = 0;
    rec_of = wcs;
    rec_size = size;
    rec_mtime = mtime;
    rec_updated = false;
  }
  return record_call(dpp, [&](neorados::WriteOp& op) {
    op.setxattr("user.rgw.fsio.rec", std::move(bl));
  });
}

int RadosFSIOObject::reread_record(const DoutPrefixProvider* dpp,
				   cls_rgw_fsio_record* out, bool fenced_too)
{
  const auto of = write_binding();
  cls_rgw_fsio_record rec;
  if (int r = read_record_of(dpp, of, &rec, fenced_too); r < 0) {
    return r;
  }
  std::lock_guard l{state_lock};
  if (of == wcs) {
    heard_record(of, rec);
  }
  if (out) {
    *out = std::move(rec);
  }
  return 0;
}

int RadosFSIOObject::read_record_of(const DoutPrefixProvider* dpp,
				    const cls_rgw_fsio_id& of,
				    cls_rgw_fsio_record* rec, bool fenced_too)
{
  /* both roles, not shadow_head_role:  a reader's binding moves without it */
  const auto& base = counted ? inst_oid : head_oid;
  neorados::IOContext ioc = counted ? inst_ioc : head_ioc;
  ioc.set_key(base);
  for (const char role : {'a', 'd'}) {
    ceph::buffer::list bl;
    neorados::ReadOp op;
    if (!fenced_too) {
      op.exec(::cls::rgw::method::obj_check_attrs_prefix, fence_check());
    }
    op.get_xattr("user.rgw.fsio.rec", &bl);
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(info.bucket.marker, role, of,
					       base)},
      ioc, std::move(op), nullptr, ceph::async::use_blocked[ec]);
    if (ec == sys::errc::no_such_file_or_directory ||
	ec == sys::errc::no_message_available) {
      continue;
    }
    if (ec) {
      return ceph::from_error_code(ec);
    }
    try {
      auto it = bl.cbegin();
      decode(*rec, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    return 0;
  }
  return -ENOENT;
}

int RadosFSIOObject::finish_truncate(const DoutPrefixProvider* dpp,
				     const cls_rgw_fsio_trunc_intent& t)
{
  if (int r = cut_chunks(dpp, t.size, t.n); r < 0) {
    return r;
  }
  cls_rgw_fsio_record_ret ret;
  return update_record(dpp, [&](neorados::WriteOp& op) {
    cls_rgw_fsio_record_op in;
    in.caller = h;			// W4 row 3:  the record names it
    in.n = t.n;
    in.mtime = ceph::real_clock::now();
    op.exec(neorados::cls::rgw_fsio::trunc_done(in, &ret));
  }, [&] { heard_record(wcs, ret.record); });
}

int RadosFSIOObject::record_barrier(const DoutPrefixProvider* dpp)
{
  const auto until = join_deadline(dpp);
  for (;;) {
    cls_rgw_fsio_id was;
    int r;
    {
      Quiesce quiesced{this};			// §4.5:  no write between
      std::lock_guard rl{record_lock};
      was = wcs;
      r = record_barrier_locked(dpp);
    }
    if (!refused(r)) {
      return r;
    }
    if (r = follow_refused(dpp, was, until, r); r < 0) {
      return r;
    }
  }
}

int RadosFSIOObject::record_barrier_locked(const DoutPrefixProvider* dpp)
{
  if (!writing || !constructed) {
    return 0;
  }
  static constexpr int tries = 4;	// each a truncate landing between
  for (int t = 0; t < tries; ++t) {
    cls_rgw_fsio_record_op in;
    in.caller = h;			// W4 row 3:  the record names it
    uint64_t seen_unrec;
    {
      std::lock_guard l{state_lock};
      if (!unrec) {
	return 0;			// nothing written since the last
      }
      seen_unrec = unrec;
      in.tc = rec_tc;
      in.size = hwm;
      in.mtime = wmtime;
      in.steps = unrec + 1;
    }
    cls_rgw_fsio_record_ret ret;
    if (int r = update_record(dpp, [&](neorados::WriteOp& op) {
	  op.exec(neorados::cls::rgw_fsio::record(in, &ret));
	}, [&] {
	  if (ret.result == cls_rgw_fsio_record_ret::DONE) {
	    last_record = ceph::mono_clock::now();
	    unrec -= std::min(unrec, seen_unrec);
	    heard_record(wcs, ret.record);
	  }
	}); r < 0) {
      return r;
    }
    if (ret.result == cls_rgw_fsio_record_ret::DONE) {
      return 0;
    }
    if (ret.result == cls_rgw_fsio_record_ret::INTENT) {
      if (int r = finish_truncate(dpp, *ret.record.intent); r < 0) {
	return r;
      }
      continue;
    }
    /* STALE:  a truncate finished since its data was sent:  what is left
     * of its writes is at the chunk of its high-water mark */
    uint64_t end = ret.record.size;
    if (in.size > 0) {
      const FSIOChunk c = wgeo.locate(dpp, in.size - 1);
      const rgw_raw_obj raw = FSIOGeometry::named(c, info.bucket.marker, wcs);
      neorados::IOContext ioc;
      if (int r = ioc_for(dpp, raw, &ioc); r < 0) {
	return r;
      }
      uint64_t len = 0;
      sys::error_code ec;
      store->get_neorados().execute(neorados::Object{raw.oid}, ioc,
				    neorados::ReadOp{}.stat(&len, nullptr),
				    nullptr, ceph::async::use_blocked[ec]);
      if (ec && ec != sys::errc::no_such_file_or_directory) {
	return ceph::from_error_code(ec);
      }
      if (!ec) {
	end = std::max(end, c.ofs + len);
      }
    }
    std::lock_guard l{state_lock};
    hwm = hwm == in.size ? end : std::max(hwm, end);
    rec_tc = ret.record.tc;
    heard_record(wcs, ret.record);
  }
  return -EAGAIN;
}

int RadosFSIOObject::ftruncate(const DoutPrefixProvider* dpp, uint64_t size,
			       uint32_t flags)
{
  const auto until = join_deadline(dpp);
  for (;;) {
    /* none until it has a shadow:  the errors before are not a finalize's */
    cls_rgw_fsio_id on;
    int r = ftruncate_once(dpp, size, &on);
    if (!refused(r) || on == cls_rgw_fsio_id{}) {
      return r;
    }
    /* from its start again:  the new shadow's record has this truncate's
     * intent if it was made, finished there as another's is */
    if (r = follow_refused(dpp, on, until, r); r < 0) {
      return r;
    }
  }
}

int RadosFSIOObject::ftruncate_once(const DoutPrefixProvider* dpp,
				    uint64_t size, cls_rgw_fsio_id* on)
{
  Quiesce quiesced{this};			// §4.5
  if (!writing) {
    return -EBADF;
  }
  /* §4.1:  a size change is a data write */
  if (int r = ensure_constructed(dpp); r < 0) {
    return r;
  }
  *on = wcs;
  std::lock_guard rl{record_lock};
  /* the recovery core 2.3, step 1:  the intent on the record;  another's
   * under way is finished first [P9] */
  cls_rgw_fsio_record_ret rret;
  for (int t = 0; ; ++t) {
    int r = record_call(dpp, [&](neorados::WriteOp& op) {
      cls_rgw_fsio_record_op in;
      in.caller = h;			// W4 row 3:  the record names it
      in.size = size;
      op.exec(neorados::cls::rgw_fsio::trunc_begin(in, &rret));
    });
    if (r < 0) {
      return r;
    }
    if (rret.result == cls_rgw_fsio_record_ret::DONE) {
      break;
    }
    if (t == 3) {
      return -EAGAIN;
    }
    if (int f = finish_truncate(dpp, *rret.record.intent); f < 0) {
      return f;
    }
  }
  const auto intent = *rret.record.intent;
  /* step 2:  the cuts;  step 3 below, after the head's own record */
  if (int r = cut_chunks(dpp, size, intent.n); r < 0) {
    return r;
  }
  /* then the head's call, only when the session needs it (DECISIONS
   * 2026-12-22, W4 row 5):  its first overwrite below the parent's size,
   * and whether the session is the name's view.  The first data write's
   * is the construct's, made above (ensure_constructed()) */
  auto mtime = ceph::real_clock::now();
  {
    /* past what this handle's writes not recorded have shown (2.4), its clock
     * behind the record's or not */
    std::lock_guard l{state_lock};
    if (rec_of == wcs) {
      mtime = std::max(mtime, rec_mtime + std::chrono::nanoseconds(unrec + 1));
    }
  }
  const bool head_call = size < parent_size && !overwriting;
  cls_rgw_fsio_truncate_ret ret;
  if (head_call) {
    int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
      cls_rgw_fsio_truncate_op in;
      in.caller = h;
      in.seq = seq + 1;
      in.cs = wcs;
      in.size = size;
      op.exec(neorados::cls::rgw_fsio::truncate(in, &ret));
    });
    if (r < 0) {
      ldpp_dout_fmt(dpp, refused(r) ? 1 : 0, "FSIO:  fsio_truncate of {} on "
		    "{}:  {}", wcs.to_str(), head_oid, cpp_strerror(-r));
      return r;
    }
  } else {
    ret.view = true;		// other gateways learn the size, as a barrier's
  }
  cls_rgw_fsio_record_ret dret;
  if (int d = update_record(dpp, [&](neorados::WriteOp& op) {
	cls_rgw_fsio_record_op in;
	in.caller = h;			// W4 row 3:  the record names it
	in.n = intent.n;
	in.mtime = mtime;
	op.exec(neorados::cls::rgw_fsio::trunc_done(in, &dret));
      }, [&] {
	rec_tc = intent.n;
	unrec = 0;		// recorded exactly, past whatever it wrote
	heard_record(wcs, dret.record);
	hwm = size;
	wmtime = mtime;
      }); d < 0) {
    return d;
  }
  if (ret.already_applied) {
    /* §3.3:  applied, its reply lost:  the size and time are the record's,
     * set above */
    ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_truncate of {} was applied, its reply "
		  "lost", wcs.to_str());
    if (ret.view) {
      notify_session(wcs);
    }
    return 0;
  }
  if (size < parent_size) {
    overwriting = true;			// stage 4:  fsio_truncate recorded it
  }
  if (ret.view) {
    notify_session(wcs);
  }
  return 0;
}

int RadosFSIOObject::cut_chunks(const DoutPrefixProvider* dpp, uint64_t size,
			       uint64_t n)
{
  const auto fence_bl = fence_check();
  auto chunk_op = [&] (const FSIOChunk& c, auto&& body) -> int {
    const rgw_raw_obj raw = FSIOGeometry::named(c, info.bucket.marker, wcs);
    neorados::IOContext ioc;
    if (int r = ioc_for(dpp, raw, &ioc); r < 0) {
      return r;
    }
    neorados::WriteOp op;
    op.exec(::cls::rgw::method::obj_check_attrs_prefix, fence_bl);
    body(op);
    int r = exec(raw.oid, ioc, std::move(op));
    if (r == -ECANCELED) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  truncating chunk {} ({}) of {}:  it is "
		    "fenced", c.index, raw.oid, wcs.to_str());
    }
    return r;
  };
  /* the chunk holding the new end;  of a zero size, the head's */
  const FSIOChunk end = wgeo.locate(dpp, size ? size - 1 : 0);
  if (int r = reserve(dpp, end.index); r < 0) {
    return r;
  }
  /* §3.3, the recovery core 2.3 [P10]:  down, every reserved chunk past the
   * end is emptied, made if absent, never removed, and keeps truncate n's
   * number, so that it again, or an older one, late, cuts nothing written
   * since.  The shadow's extent covers every writer's reservations, and no
   * chunk exists outside it (§3.7) */
  cls_rgw_fsio_hdr hdr;
  if (int r = read_header(dpp, &hdr); r < 0) {
    return r;
  }
  std::vector<cls_rgw_fsio_run> extent;
  for (const auto& e : hdr.chunk_sets) {
    if (e.id == wcs && e.shadow) {
      extent = e.shadow->extent;
    }
  }
  uint64_t last = 0;
  for (const auto& run : extent) {
    last = std::max(last, run.last);
  }
  auto in_extent = [&] (uint64_t i) {
    for (const auto& run : extent) {
      if (run.first <= i && i <= run.last) {
	return true;
      }
    }
    return false;
  };
  for (FSIOChunk c = wgeo.locate(dpp, end.ofs + end.capacity);
       c.index <= last; c = wgeo.locate(dpp, c.ofs + c.capacity)) {
    if (!in_extent(c.index)) {
      continue;
    }
    int r = chunk_op(c, [n] (neorados::WriteOp& op) {
      op.exec(neorados::cls::rgw_fsio::cut(cls_rgw_fsio_cut_op{n, 0}));
    });
    if (r < 0) {
      return r;
    }
  }
  /* the end's chunk cut, or made and extended (§2.7);  the head clone is
   * never removed */
  if (int r = chunk_op(end, [&] (neorados::WriteOp& op) {
	op.exec(neorados::cls::rgw_fsio::cut(
		  cls_rgw_fsio_cut_op{n, size - std::min(size, end.ofs)}));
      }); r < 0) {
    return r;
  }
  return 0;
}

int RadosFSIOObject::find_moved_segment(const DoutPrefixProvider* dpp,
					Content* hc)
{
  const auto& marker = info.bucket.marker;
  const std::string& so = hc ? hc->seg_oid : seg_oid;
  auto& smoved = hc ? hc->seg_moved : seg_moved;
  if (counted && !hc) {
    /* §4.1 step 1, as construction:  a rewrite deferred it to the sibling */
    cls_rgw_fsio_replaced rec;
    if (int r = find_deferred(dpp, &rec); r < 0) {
      return r;
    }
    std::lock_guard l{state_lock};
    seg_moved = cls_rgw_fsio_clone_name(marker, 'G', rec.clone, seg_oid);
    return 0;
  }
  /* §2.3:  an overwrite or a removal made the generation's leaf clone;
   * the published read's binding:  a reader's, or a writer's not yet
   * constructed (§4.1:  it reads what it joined) */
  const auto& bound = hc ? hc->cs : reading ? cs : wcs;
  cls_rgw_fsio_hdr hdr;
  if (int r = read_header(dpp, &hdr); r < 0) {
    return r;
  }
  for (const auto& e : hdr.chunk_sets) {
    if (e.id == bound && e.manifest_at == cls_rgw_fsio_manifest_at::CLONE &&
	e.clone) {
      std::lock_guard l{state_lock};
      smoved = cls_rgw_fsio_clone_name(marker, 'G', *e.clone, so);
      return 0;
    }
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the head segment of {} moved from {}, "
		"but its chunk set names no clone", bound.to_str(), so);
  return -EIO;
}

int RadosFSIOObject::read_piece(const DoutPrefixProvider* dpp,
				const FSIOChunk& c, bool shadow, uint64_t off,
				uint64_t len, ceph::buffer::list* bl,
				Content* hc)
{
  const std::string& so = hc ? hc->seg_oid : seg_oid;
  const ceph::buffer::list& stag = hc ? hc->seg_tag : seg_tag;
  const auto& smoved = hc ? hc->seg_moved : seg_moved;
  rgw_raw_obj raw = FSIOGeometry::named(
    c, info.bucket.marker,
    shadow ? std::optional<cls_rgw_fsio_id>{wcs} : std::nullopt);
  const bool segment = !shadow && c.index == 0 && raw.oid == so;
  for (int t = 0; t < 2; ++t) {
    std::optional<std::string> moved;
    {
      std::lock_guard l{state_lock};
      moved = smoved;
    }
    if (segment && moved) {
      raw.oid = *moved;
      raw.loc = so;
    }
    neorados::IOContext ioc;
    if (int r = ioc_for(dpp, raw, &ioc); r < 0) {
      return r;
    }
    neorados::ReadOp op;
    /* the tail tag, which only a content write moves:  an attribute
     * change sets a new ID tag, and no clone holds the segment then */
    if (segment && !moved && stag.length()) {
      op.cmpxattr(RGW_ATTR_TAIL_TAG, neorados::cmp_op::eq, stag);
    }
    op.read(off, len, bl);
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{raw.oid}, ioc,
				  std::move(op), nullptr,
				  ceph::async::use_blocked[ec]);
    int r = ceph::from_error_code(ec);
    if (segment && !moved && (r == -ECANCELED || r == -ENOENT)) {
      if (int m = find_moved_segment(dpp, hc); m < 0) {
	return m;
      }
      std::lock_guard l{state_lock};
      ldpp_dout_fmt(dpp, 1, "FSIO:  the head segment of {} moved to {} ({})",
		    so, *smoved, cpp_strerror(-r));
      bl->clear();
      continue;
    }
    return r;
  }
  return -EIO;
}

int RadosFSIOObject::preadv(const struct iovec* iov, int iovcnt, uint64_t ofs,
			    uint64_t* bytes_read, uint32_t flags)
{
  *bytes_read = 0;
  const DoutPrefixProvider* dpp = &*ndp;
  bool fenced_too = false;
  for (int t = 0; t < 4; ++t) {
    bool via_kept = false;
    if (!reading && !writing) {
      /* §4.1, C8 (b):  a closed writer's own writes, until the publish */
      if (!kept) {
	return -EBADF;
      }
      if (int r = check_kept(dpp, &via_kept); r < 0) {
	return r;
      }
      if (!via_kept) {
	return -EBADF;
      }
    }
    cls_rgw_fsio_id was;
    {
      io_begin();
      struct End { RadosFSIOObject* o; ~End() { o->io_end(); } } end_io{this};
      const bool shadow = (writing && constructed) || reader_on_shadow ||
	via_kept;
      const FSIOGeometry& g = shadow ? wgeo : rgeo;
      uint64_t end;
      {
	std::lock_guard l{state_lock};
	end = shadow ? std::max(rec_size, hwm) : g.size();
	was = wcs;
      }
      const int r = read_from(dpp, iov, iovcnt, ofs, bytes_read, shadow, g, end,
			      nullptr, fenced_too);
      if (r != -ECANCELED) {
	return r;
      }
    }
    if (int r = read_refused(dpp, was, &fenced_too); r < 0) {
      return r;
    }
  }
  return -EAGAIN;
}

int RadosFSIOObject::read_from(const DoutPrefixProvider* dpp,
			       const struct iovec* iov, int iovcnt,
			       uint64_t ofs, uint64_t* bytes_read, bool shadow,
			       const FSIOGeometry& g, uint64_t end,
			       Content* hc, bool fenced_too)
{
  const std::string& so = hc ? hc->seg_oid : seg_oid;
  uint64_t total = 0;
  for (int i = 0; i < iovcnt; ++i) {
    total += iov[i].iov_len;
  }
  const uint64_t want = ofs >= end ? 0 : std::min(total, end - ofs);
  int vi = 0;
  uint64_t vo = 0;
  auto put = [&] (const char* p, uint64_t n) {	// p null:  zeros
    while (n) {
      const uint64_t k = std::min<uint64_t>(n, iov[vi].iov_len - vo);
      char* dst = static_cast<char*>(iov[vi].iov_base) + vo;
      if (p) {
	memcpy(dst, p, k);
	p += k;
      } else {
	memset(dst, 0, k);
      }
      n -= k;
      vo += k;
      if (vo == iov[vi].iov_len) {
	++vi;
	vo = 0;
      }
    }
  };
  /* §4.5:  every piece out together, into its own buffer;  the head
   * segment's piece, which has the moved-name retry, read in turn */
  struct Piece {
    FSIOChunk c;
    uint64_t pos = 0, len = 0;
    ceph::buffer::list bl;
    int r = 0;
  };
  std::vector<Piece> pieces;
  for (uint64_t pos = ofs; pos < ofs + want; ) {
    const FSIOChunk c = g.locate(dpp, pos);
    const uint64_t len = std::min(c.ofs + c.capacity, ofs + want) - pos;
    pieces.push_back(Piece{c, pos, len});
    pos += len;
  }
  const uint64_t window = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_io_window");
  auto b = std::make_shared<IoBatch>();
  const bool check = shadow && !fenced_too;
  const auto fence_bl = check ? fence_check() : ceph::buffer::list{};
  std::vector<Piece*> in_turn;
  for (auto& p : pieces) {
    const rgw_raw_obj raw = FSIOGeometry::named(
      p.c, info.bucket.marker,
      shadow ? std::optional<cls_rgw_fsio_id>{wcs} : std::nullopt);
    if (!shadow && p.c.index == 0 && raw.oid == so) {
      in_turn.push_back(&p);
      continue;
    }
    if (!shadow && p.c.hole) {
      continue;				// zeros, below
    }
    neorados::IOContext ioc;
    if (p.r = ioc_for(dpp, raw, &ioc); p.r < 0) {
      continue;
    }
    neorados::ReadOp op;
    if (check) {
      op.exec(::cls::rgw::method::obj_check_attrs_prefix, fence_bl);
    }
    op.read(p.pos - p.c.ofs, p.len, &p.bl);
    b->start(window);
    store->get_neorados().execute(
      neorados::Object{raw.oid}, ioc, std::move(op), nullptr,
      [b, pp = &p] (sys::error_code ec) {
	pp->r = ceph::from_error_code(ec);
	b->done(pp->pos, pp->r);
      });
  }
  for (auto* p : in_turn) {
    p->r = read_piece(dpp, p->c, shadow, p->pos - p->c.ofs, p->len, &p->bl,
		      hc);
  }
  b->wait();
  if (check && std::any_of(pieces.begin(), pieces.end(), [](const auto& p) {
	return p.r == -ECANCELED;
      })) {
    return -ECANCELED;			// §3.7:  fenced:  the head decides
  }
  for (auto& p : pieces) {
    const FSIOChunk& c = p.c;
    const uint64_t len = p.len;
    auto& bl = p.bl;
    const int r = p.r;
    if (shadow ? r == -ENOENT : c.hole) {
      bl.clear();		// zeros:  the content's manifest says so (Z11)
    } else if (r < 0 || (!shadow && bl.length() < len)) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  reading chunk {} ({}) of {}:  {}",
		    c.index, c.anchor.oid, head_oid,
		    (r < 0 ? cpp_strerror(-r) : "short"));
      return -EIO;
    }
    for (const auto& buf : bl.buffers()) {
      put(buf.c_str(), buf.length());
    }
    put(nullptr, len - bl.length());	// the rest of a short shadow chunk
  }
  *bytes_read = want;
  return 0;
}

void RadosFSIOObject::know(const std::vector<cls_rgw_fsio_run>& runs)
{
  known.insert(known.end(), runs.begin(), runs.end());
  std::sort(known.begin(), known.end());
  std::vector<cls_rgw_fsio_run> merged;
  for (const auto& r : known) {
    if (!merged.empty() && r.first <= merged.back().last + 1) {
      merged.back().last = std::max(merged.back().last, r.last);
    } else {
      merged.push_back(r);
    }
  }
  known.swap(merged);
}

int RadosFSIOObject::reserve(const DoutPrefixProvider* dpp, uint64_t index)
{
  auto held = [this, index] {
    for (const auto& r : known) {
      if (r.first <= index && index <= r.last) {
	return true;
      }
    }
    return false;
  };
  {
    std::lock_guard l{state_lock};
    if (held()) {
      return 0;
    }
  }
  /* §4.5:  one fsio_extend at a time;  a call that waited here finds the
   * run another reserved */
  std::lock_guard x{extend_lock};
  /* §3.7:  an append extends the highest run by its own length, between
   * rgw_fsio_extent_reserve and extent_reserve_max;  a far write adds a run
   * of rgw_fsio_extent_reserve */
  static constexpr uint64_t extent_reserve_max = 256;
  const uint64_t base = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_extent_reserve");
  cls_rgw_fsio_run run{index, index + base - 1};
  {
    std::lock_guard l{state_lock};
    if (held()) {
      return 0;
    }
    if (!known.empty() && index == known.back().last + 1) {
      const uint64_t len = known.back().last - known.back().first + 1;
      run.last = index + std::min(std::max(len, base), extent_reserve_max) - 1;
    }
  }
  cls_rgw_fsio_runs_op in;
  in.caller = h;
  in.cs = wcs;
  in.runs = {run};
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::extend(in));
  int r;
  {
    Timed timed{*this, Phase::extend};	// plan 9g
    r = exec_head(head_oid, head_ioc, std::move(op));
  }
  if (r == -CLS_RGW_ERR_FSIO_BUSY) {
    /* §3.7:  the shadow is publishing:  a fenced finalize froze its extent;
     * as a fenced chunk (follow_finalize_move()) */
    ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_extend of {} on {}:  its extent is "
		  "frozen", wcs.to_str(), head_oid);
    return r;
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_extend of {} on {}:  {}",
		  wcs.to_str(), head_oid, cpp_strerror(-r));
    return r;
  }
  std::lock_guard l{state_lock};
  ++n_extends;
  know({run});
  return 0;
}

void RadosFSIOObject::io_begin()
{
  std::unique_lock l{state_lock};
  const auto self = std::this_thread::get_id();
  io_cond.wait(l, [this, self] {
    return (quiesce_wanted == 0 && quiesce_depth == 0) ||
      quiesce_owner == self;
  });
  ++in_flight;
}

RadosFSIOObject::Quiesce::Quiesce(RadosFSIOObject* o) : o(o)
{
  std::unique_lock l{o->state_lock};
  const auto self = std::this_thread::get_id();
  if (o->quiesce_depth > 0 && o->quiesce_owner == self) {
    ++o->quiesce_depth;
    return;
  }
  ++o->quiesce_wanted;
  o->io_cond.wait(l, [o] {
    return o->quiesce_depth == 0 && o->in_flight == 0;
  });
  --o->quiesce_wanted;
  o->quiesce_depth = 1;
  o->quiesce_owner = self;
  if (o->quiesce_hook) {
    l.unlock();
    o->quiesce_hook();		// test only
  }
}

RadosFSIOObject::Quiesce::~Quiesce()
{
  std::lock_guard l{o->state_lock};
  if (--o->quiesce_depth == 0) {
    o->quiesce_owner = std::thread::id{};
    o->io_cond.notify_all();
  }
}

void RadosFSIOObject::io_end()
{
  std::lock_guard l{state_lock};
  if (--in_flight == 0) {
    io_cond.notify_all();
  }
}

void RadosFSIOObject::send_chunk(uint64_t index, const rgw_raw_obj& raw,
				 const neorados::IOContext& ioc,
				 std::vector<Pending> writes)
{
  /* the gateway's own lease, before each data write too (step 3a,
   * DECISIONS 2026-12-24):  cut off, it sends none once the lease is out,
   * which narrows what can land after a reclaim elsewhere takes over */
  if (int r = leased(); r < 0) {
    chunk_done(index, raw, ioc, std::move(writes), r);
    return;
  }
  const auto fence_bl = fence_check();
  neorados::WriteOp op;
  op.exec(::cls::rgw::method::obj_check_attrs_prefix, fence_bl);
  /* in arrival order, which the OSD keeps within an op;  contiguous
   * ascending writes joined */
  uint64_t off = 0;
  ceph::buffer::list run;
  for (auto& w : writes) {
    if (run.length() && w.off == off + run.length()) {
      run.append(w.data);
      continue;
    }
    if (run.length()) {
      op.write(off, std::move(run));
      run.clear();
    }
    off = w.off;
    run.append(w.data);
  }
  if (run.length()) {
    op.write(off, std::move(run));
  }
  ++n_chunk_writes;
  auto ws = std::make_shared<std::vector<Pending>>(std::move(writes));
  store->get_neorados().execute(
    neorados::Object{raw.oid}, ioc, std::move(op),
    [this, index, raw, ioc, ws] (sys::error_code ec) {
      chunk_done(index, raw, ioc, std::move(*ws), ceph::from_error_code(ec));
    });
}

void RadosFSIOObject::chunk_done(uint64_t index, const rgw_raw_obj& raw,
				 const neorados::IOContext& ioc,
				 std::vector<Pending> writes, int r)
{
  /* the queue first:  once its calls are released the handle may go, and
   * with no next op nothing here touches it after */
  std::vector<Pending> next;
  {
    std::lock_guard q{queue_lock};
    auto i = chunkq.find(index);
    auto& waiting = i->second.waiting;
    if (waiting.empty()) {
      chunkq.erase(i);
    } else {
      const auto n = std::min<size_t>(
	waiting.size(),
	store->ctx()->_conf.get_val<uint64_t>("rgw_fsio_coalesce_extents"));
      next.assign(std::make_move_iterator(waiting.begin()),
		  std::make_move_iterator(waiting.begin() + n));
      waiting.erase(waiting.begin(), waiting.begin() + n);
    }
  }
  for (auto& w : writes) {
    w.batch->done(w.pos, r);
  }
  /* the next op's calls still wait on it, so the handle is still here */
  if (!next.empty()) {
    send_chunk(index, raw, ioc, std::move(next));
  }
}

int RadosFSIOObject::pwritev(const struct iovec* iov, int iovcnt,
			     uint64_t ofs, uint64_t* bytes_written,
			     uint32_t flags)
{
  *bytes_written = 0;
  if (!writing) {
    return -EBADF;
  }
  const DoutPrefixProvider* dpp = &*ndp;
  ceph::buffer::list all;
  for (int i = 0; i < iovcnt; ++i) {
    all.append(static_cast<const char*>(iov[i].iov_base), iov[i].iov_len);
  }
  const auto until = join_deadline(dpp);
  uint64_t pos = ofs;
  int r;
  for (;;) {
    cls_rgw_fsio_id on;
    r = write_once(dpp, all, ofs, &pos, &on);
    if (!refused(r) || on == cls_rgw_fsio_id{}) {
      break;
    }
    /* from its first byte refused */
    if (r = follow_refused(dpp, on, until, r); r < 0) {
      break;
    }
  }
  *bytes_written = pos - ofs;
  if (r < 0) {
    return r;
  }
  /* DECISIONS 2026-12-22, W4 row 1:  while another handle is bound to the
   * session, a batched record update at most every
   * rgw_fsio_record_interval, so other gateways see the file grow:  a
   * barrier the gateway takes itself, of the writes done so far;  never
   * behind a record update or truncate already running */
  const auto interval = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_record_interval");
  io_begin();
  struct End { RadosFSIOObject* o; ~End() { o->io_end(); } } end_io{this};
  bool due;
  {
    std::lock_guard l{state_lock};
    due = others && unrec && ceph::mono_clock::now() - last_record >= interval;
  }
  if (due) {
    std::unique_lock rl{record_lock, std::try_to_lock};
    if (rl.owns_lock()) {
      if (int e = record_barrier_locked(dpp); e < 0) {
	ldpp_dout_fmt(dpp, 1, "FSIO:  a periodic record update on {} failed:  "
		      "{}", wcs.to_str(), cpp_strerror(-e));
      }
    }
  }
  return 0;
}

int RadosFSIOObject::write_once(const DoutPrefixProvider* dpp,
				const ceph::buffer::list& all, uint64_t ofs,
				uint64_t* from, cls_rgw_fsio_id* on)
{
  /* §4.1:  the first data write builds the shadow */
  if (int r = ensure_constructed(dpp, *from); r < 0) {
    return r;
  }
  /* stage 4:  a later write below the parent's size, durable on the head
   * before this write replies */
  *on = write_binding();
  if (int r = overwrite_first(dpp, *from, *on); r < 0) {
    return r;
  }
  io_begin();
  struct End { RadosFSIOObject* o; ~End() { o->io_end(); } } end_io{this};
  if (!writing) {
    *on = {};
    return -EBADF;
  }
  *on = wcs;				// it stays while this is in flight
  Timed timed{*this, Phase::write};	// plan 9g
  const uint64_t window = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_io_window");
  /* §4.5:  every piece out together;  the submission stops at a piece it
   * cannot send, and the call reports its longest successful prefix */
  auto b = std::make_shared<IoBatch>();
  const uint64_t end = ofs + all.length();
  uint64_t sent = *from;
  int r = 0;
  uint64_t failed_chunk = 0;
  for (uint64_t pos = *from; pos < end; ) {
    const FSIOChunk c = wgeo.locate(dpp, pos);
    const uint64_t len = std::min(c.ofs + c.capacity, end) - pos;
    if (r = reserve(dpp, c.index); r < 0) {
      failed_chunk = c.index;
      break;
    }
    const rgw_raw_obj raw = FSIOGeometry::named(c, info.bucket.marker, wcs);
    neorados::IOContext ioc;
    if (r = ioc_for(dpp, raw, &ioc); r < 0) {
      failed_chunk = c.index;
      break;
    }
    Pending w{pos - c.ofs, {}, b, pos};
    w.data.substr_of(all, pos - ofs, len);
    b->start(window);
    /* §4.5:  out at once if the chunk has no write op in flight;  else
     * it waits for that op, and goes out with the others waiting */
    bool now = false;
    {
      std::lock_guard q{queue_lock};
      auto& cq = chunkq[c.index];
      if (!cq.sending) {
	cq.sending = true;
	now = true;
      } else {
	cq.waiting.push_back(std::move(w));
      }
    }
    if (now) {
      std::vector<Pending> one;
      one.push_back(std::move(w));
      send_chunk(c.index, raw, ioc, std::move(one));
    }
    pos += len;
    sent = pos;
  }
  b->wait();
  const uint64_t good = std::min(sent, b->first_bad);
  if (b->first_bad < sent) {
    r = b->first;
    failed_chunk = wgeo.locate(dpp, b->first_bad).index;
  }
  if (good > *from) {
    std::lock_guard l{state_lock};
    hwm = std::max(hwm, good);
    ++unrec;
    wmtime = ceph::real_clock::now();
  }
  *from = good;
  if (r < 0) {
    /* ECANCELED, §3.7:  the chunk write fence:  a fenced finalize took the
     * shadow over (follow_finalize_move()) */
    ldpp_dout_fmt(dpp, refused(r) ? 1 : 0, "{}FSIO:  writing chunk {} of {}:  "
		  "{}", refused(r) ? "" : "ERROR: ", failed_chunk, wcs.to_str(),
		  cpp_strerror(-r));
  }
  return r;
}

int RadosFSIOObject::open(const DoutPrefixProvider* dpp, bool writer,
			  const rgw_owner* who)
{
  if (writer && must_encrypt) {
    ldpp_dout_fmt(dpp, 0, "FSIO:  the bucket of {} encrypts its objects:  not "
		  "opened to write (design §6.1)", head_oid);
    return -ENXIO;
  }
  if (writer && who) {
    identity = to_string(*who);
  }
  /* §4.3:  the hint first, so the expirer can always reach the state the
   * join records */
  if (!hinted) {
    if (int r = open_hint(dpp, true, false); r < 0) {
      return r;
    }
    hinted = true;
  }
  if (!ndp) {
    ndp.emplace(dpp->get_cct(), dout_subsys);
  }
  Source src;
  FSIOGeometry g;
  cls_rgw_fsio_join_ret ret;
  if (int r = join(dpp, writer, &src, &g, &ret); r < 0) {
    if (!reading && !writing) {
      ocnt_remove(dpp);
      open_hint(dpp, false, false);
      hinted = false;
    }
    return r;
  }
  ldpp_dout_fmt(dpp, 10, "FSIO:  {} joined {} as {}:  state {}{}{}", head_oid,
		ret.bound.to_str(), writer ? "writer" : "reader", ret.state,
		ret.construct ? ", to construct" : "",
		ret.others ? ", others bound" : "");
  if (!writer) {
    cs = ret.bound;
    rgeo = g;
    rmtime = src.mtime;
    seg_oid = src.oid;
    seg_tag = src.tail_tag;
    seg_moved.reset();
    reading = true;
    if (!writing) {
      binding = Binding::PUBLISHED;
    }
    /* (a), 2026-12-07:  versioned, the reader of a handle whose write
     * session is built, counted on no version of its own, reads what its
     * writer reads (W12, R6):  bound to the session's shadow */
    if (info.versioned() && writing && constructed && cs != wcs) {
      cls_rgw_fsio_rebind_ret rb;
      const auto until = join_deadline(dpp);
      while (!(cs == wcs)) {
	const auto was = wcs;
	int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
	  cls_rgw_fsio_rebind_op rin;
	  rin.caller = h;
	  rin.seq = seq + 1;
	  rin.from = cs;
	  rin.to = was;
	  rin.readers = 1;
	  op.exec(neorados::cls::rgw_fsio::rebind(rin, &rb));
	});
	if (r == 0) {
	  cs = was;
	  break;
	}
	ldpp_dout_fmt(dpp, refused(r) ? 1 : 0, "FSIO:  fsio_rebind of {} to {}:"
		      "  {}", cs.to_str(), was.to_str(), cpp_strerror(-r));
	if (!refused(r)) {
	  return r;
	}
	if (r = follow_refused(dpp, was, until, r); r < 0) {
	  return r;
	}
      }
      reader_on_shadow = false;
      if (rb.drained) {
	if (int d = drain(dpp, *rb.drained); d < 0) {
	  return d;
	}
      }
      return 0;
    }
    /* §3.1, 2026-11-25:  a name being created has only its shadow,
     * which the reader reads as a follower does;  and D4:  a new open
     * joins the session with data written, another gateway's too, which
     * it reads as a follower does, not the published content
     * (unversioned:  a versioned reader bound to a publishing shadow
     * reads the version through its instance head, §3.1 step 4) */
    /* publishing, a finalize's (§3.7):  the session still, read from the
     * shadow it is cloned from;  any other publish's readers have joined the
     * published content */
    const auto rs = static_cast<cls_rgw_fsio_cs_state>(ret.state);
    const bool session = rs == cls_rgw_fsio_cs_state::READY ||
      rs == cls_rgw_fsio_cs_state::PUBLISHING;
    if (!counted && !writing &&
	((!src.id_tag.length() && !src.manifest.length()) || session)) {
      ceph::buffer::list pm;
      cls_rgw_fsio_record rec;
      int rr = -ENOENT;
      if (int r = shadow_head_read(dpp, cs, &pm, &rec, &rr); r < 0) {
	return r;
      }
      if (rr < 0 && rr != -ENOENT) {
	return rr;
      }
      if (int r = make_geometry(dpp, pm, &wgeo); r < 0) {
	return r;
      }
      wcs = cs;
      publish_session();
      reader_on_shadow = true;
      binding = Binding::SHADOW;
    }
    return 0;
  }
  wcs = ret.bound;
  publish_session();
  /* §4.5:  the end of this handle's writes is its session's;  a handle an
   * earlier session's open kept open starts afresh, the session's size
   * from its record */
  hwm = 0;
  shadow_head_role = 0;			// plan 9g:  a new shadow's clone
  parent_size = 0;			// stage 4:  its construct's
  overwriting = false;
  /* §4.1:  bound to the generation it joined;  its first data write
   * builds the shadow.  Until then it reads that content, as a reader */
  const auto st = static_cast<cls_rgw_fsio_cs_state>(ret.state);
  constructed = st == cls_rgw_fsio_cs_state::CONSTRUCTING ||
    st == cls_rgw_fsio_cs_state::READY ||
    st == cls_rgw_fsio_cs_state::PUBLISHING;
  first_written = false;
  if (!constructed) {
    std::optional<cls_rgw_fsio_id> drained;
    if (reading && cs != wcs) {
      /* one view per instance:  the handle's reader, on content the join
       * found superseded, reads what its writer reads (W12, R6);  it
       * follows the shadow when the writer constructs it */
      cls_rgw_fsio_rebind_ret rb;
      int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
	cls_rgw_fsio_rebind_op rin;
	rin.caller = h;
	rin.seq = seq + 1;
	rin.from = cs;
	rin.to = wcs;
	rin.readers = 1;
	op.exec(neorados::cls::rgw_fsio::rebind(rin, &rb));
      });
      if (r < 0) {
	ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_rebind of {} to {}:  {}",
		      cs.to_str(), wcs.to_str(), cpp_strerror(-r));
      } else {
	cs = wcs;
	reader_on_shadow = false;
	drained = rb.drained;
      }
    }
    if (!reading || cs == wcs) {
      rgeo = g;
      rmtime = src.mtime;
      seg_oid = src.oid;
      seg_tag = src.tail_tag;
      seg_moved.reset();
    }
    {
      std::lock_guard l{state_lock};
      published.reset();		// A.5:  a new session's
    }
    writing = true;
    publish_session();
    binding = Binding::PUBLISHED;
    return drained ? drain(dpp, *drained) : 0;
  }
  wgeo = g;
  known.clear();
  if (ret.last_run) {
    know({*ret.last_run});
  }
  /* the recovery core 2.2:  a session's writes are recorded under the
   * truncate count the record has when it joins */
  {
    cls_rgw_fsio_record rec;
    const int r = reread_record(dpp, &rec);
    if (r < 0 && r != -ENOENT) {
      return r;
    }
    std::lock_guard l{state_lock};
    rec_tc = r == 0 ? rec.tc : 0;
    unrec = 0;
    others = ret.others;		// W4 row 1:  the shared-file cadence,
    last_record = ceph::mono_clock::now();	// from its binding
  }
  writing = true;
  publish_session();
  binding = Binding::SHADOW;
  /* Z24:  a writer joined a name with no S3 object:  a created head */
  const bool created = !counted && !src.id_tag.length() &&
    !src.manifest.length();
  created_head = created;
  if (ret.construct) {
    int r = created ? construct_created(dpp, wcs) : construct(dpp, src, wcs);
    if (r < 0) {
      return abandon(dpp, src);
    }
  } else if (created) {
    /* another create's shadow:  its layout is its shadow head's */
    ceph::buffer::list pm;
    if (int r = shadow_pm(dpp, wcs, &pm); r < 0) {
      return r;
    }
    if (int r = make_geometry(dpp, pm, &wgeo); r < 0) {
      return r;
    }
  }
  return 0;
}

void RadosFSIOObject::set_create(uint8_t mode, const Object::FSIOCreateSpec* spec)
{
  create = mode;
  if (!spec) {
    return;
  }
  if (spec->attrs) {
    create_attrs.insert(spec->attrs->begin(), spec->attrs->end());
  }
  /* A.1, §7:  the creation's attributes, in the creating join */
  if (spec->set) {
    creation = fsio_change_of(*spec->set, {});
  }
  if (spec->times && spec->times[1].tv_nsec != UTIME_OMIT) {
    wmtime = ceph::real_clock::from_timespec(spec->times[1]);
  }
}

int RadosFSIOObject::fresh_layout(const DoutPrefixProvider* dpp,
				  ceph::buffer::list* pm)
{
  auto* rados = store->getRados();
  const rgw_obj obj(info.bucket, key);
  rgw_pool pool;
  if (!rados->get_obj_data_pool(info.placement_rule, obj, &pool)) {
    return -EIO;
  }
  uint64_t chunk = 0, alignment = 0;
  if (int r = rados->get_max_chunk_size(pool, &chunk, dpp, &alignment); r < 0) {
    return r;
  }
  uint64_t stripe = 0;
  rados->get_max_aligned_size(dpp->get_cct()->_conf->rgw_obj_stripe_size,
			      alignment, &stripe);
  RGWObjManifest m;
  m.set_trivial_rule(0, stripe);
  RGWObjManifest::generator gen;
  if (int r = gen.create_begin(dpp->get_cct(), &m, info.placement_rule,
			       nullptr, info.bucket, obj); r < 0) {
    return r;
  }
  m.set_obj_size(0);
  encode(m, *pm);
  return 0;
}

int RadosFSIOObject::construct_created(const DoutPrefixProvider* dpp,
				       const cls_rgw_fsio_id& id)
{
  Timed timed{*this, Phase::construct};	// plan 9g
  shadow_head_role = 'a';			// attributes only (§3.1 step 7)
  ceph::buffer::list pm;
  if (int r = fresh_layout(dpp, &pm); r < 0) {
    return r;
  }
  if (int r = make_geometry(dpp, pm, &wgeo); r < 0) {
    return r;
  }
  /* §3.1 step 7:  role 'a', attributes only;  EEXIST is a resend's */
  neorados::WriteOp op;
  op.create(true);
  op.setxattr("user.rgw.fsio.pm", pm);
  for (const auto& [k, v] : create_attrs) {
    op.setxattr(k, v);
  }
  auto aioc = head_ioc;
  aioc.set_key(head_oid);
  const auto shadow_head_oid = cls_rgw_fsio_clone_name(info.bucket.marker, 'a', id,
						head_oid);
  if (int r = exec(shadow_head_oid, aioc, std::move(op)); r < 0 && r != -EEXIST) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  writing {}:  {}", shadow_head_oid,
		  cpp_strerror(-r));
    return r;
  }
  if (int r = init_record(dpp, 0, ceph::real_clock::is_zero(wmtime) ?
			  ceph::real_clock::now() : wmtime); r < 0) {
    return r;
  }
  cls_rgw_fsio_runs_op in;
  in.caller = h;
  in.cs = id;
  /* §3.2, 2026-11-25:  the run its first write would reserve */
  const uint64_t base = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_extent_reserve");
  in.runs = {cls_rgw_fsio_run{0, base - 1}};
  neorados::WriteOp rop;
  rop.exec(neorados::cls::rgw_fsio::ready(in));
  int rr;
  {
    Timed timed{*this, Phase::ready};	// plan 9g
    rr = exec_head(head_oid, head_ioc, std::move(rop));
  }
  if (int r = rr; r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_ready of {} on {}:  {}",
		  id.to_str(), head_oid, cpp_strerror(-r));
    return r;
  }
  std::lock_guard l{state_lock};
  know(in.runs);
  return 0;
}

int RadosFSIOObject::shadow_pm(const DoutPrefixProvider* dpp,
			       const cls_rgw_fsio_id& id,
			       ceph::buffer::list* pm)
{
  auto aioc = head_ioc;
  aioc.set_key(head_oid);
  for (const char role : {'a', 'd'}) {
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(info.bucket.marker, role, id,
					       head_oid)},
      aioc, neorados::ReadOp{}.get_xattr("user.rgw.fsio.pm", pm), nullptr,
      ceph::async::use_blocked[ec]);
    if (!ec) {
      return 0;
    }
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no shadow head for {} on {}",
		id.to_str(), head_oid);
  return -EIO;
}

int RadosFSIOObject::shadow_head_read(const DoutPrefixProvider* dpp,
				      const cls_rgw_fsio_id& id,
				      ceph::buffer::list* pm,
				      cls_rgw_fsio_record* rec, int* rr)
{
  if (counted) {
    /* versioned:  the record is read by the instance's name */
    if (int r = shadow_pm(dpp, id, pm); r < 0) {
      return r;
    }
    *rr = reread_record(dpp, rec);
    return 0;
  }
  auto aioc = head_ioc;
  aioc.set_key(head_oid);
  for (const char role : {'a', 'd'}) {
    boost::container::flat_map<std::string, ceph::buffer::list> xa;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(info.bucket.marker, role, id,
					       head_oid)},
      aioc, neorados::ReadOp{}.get_xattrs(&xa), nullptr,
      ceph::async::use_blocked[ec]);
    if (ec) {
      continue;
    }
    auto p = xa.find("user.rgw.fsio.pm");
    if (p == xa.end()) {
      continue;
    }
    *pm = std::move(p->second);
    auto r = xa.find("user.rgw.fsio.rec");
    if (r == xa.end()) {
      *rr = -ENOENT;
      return 0;
    }
    try {
      auto it = r->second.cbegin();
      decode(*rec, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    std::lock_guard l{state_lock};
    heard_record(id, *rec);
    *rr = 0;
    return 0;
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no shadow head for {} on {}",
		id.to_str(), head_oid);
  return -EIO;
}

int RadosFSIOObject::abandon(const DoutPrefixProvider* dpp, const Source& src)
{
  /* §3.4, W15:  what the expirer does for a dead constructor:  every
   * chunk construction would have cloned, the clones made so far among
   * them (ENOENT for the rest), and the shadow head;  construction's
   * pseudo-manifest is the source's */
  const uint64_t last = wgeo.locate(dpp, std::max<uint64_t>(wgeo.size(), 1) - 1).index;
  collect_shadow(dpp, wcs, {cls_rgw_fsio_run{0, last}}, &src.manifest);
  cls_rgw_fsio_leave_ret ret;
  int r = leave(dpp, wcs, true, &ret);
  writing = false;
  publish_session();
  publish_session();
  if (r == 0 && !ret.abandoned) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_leave of the constructing {} "
		  "did not abandon it", wcs.to_str());
  }
  /* a deferred generation's shadow:  its parent, nothing else holding it,
   * drains */
  if (r == 0 && ret.drained) {
    drain(dpp, *ret.drained);
  }
  ldpp_dout_fmt(dpp, 1, "FSIO:  construction of {} on {} failed;  abandoned",
		wcs.to_str(), head_oid);
  if (!reading) {
    ocnt_remove(dpp);
    /* a failed fsio_leave keeps the hint, for the pass (H1) */
    if (r == 0) {
      open_hint(dpp, false, false);
      hinted = false;
    }
  }
  return -EAGAIN;
}

int RadosFSIOObject::construct_deferred(const DoutPrefixProvider* dpp,
					const cls_rgw_fsio_id& r,
					const cls_rgw_fsio_id& id, Source* src)
{
  Timed timed{*this, Phase::construct};	// plan 9g
  const auto& marker = info.bucket.marker;
  auto lioc = head_ioc;
  lioc.set_key(head_oid);
  const auto leaf = cls_rgw_fsio_clone_name(marker, 'G', r, head_oid);
  /* the leaf clone's record, the content's manifest, and its own size:
   * the head segment it holds */
  ceph::buffer::list gen_bl;
  uint64_t leaf_size = 0;
  {
    neorados::ReadOp op;
    op.get_xattr("user.rgw.fsio.gen", &gen_bl, nullptr);
    op.stat(&leaf_size, &src->mtime);
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{leaf}, lioc, std::move(op),
				  nullptr, ceph::async::use_blocked[ec]);
    if (ec) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  reading the leaf clone {} for {}:  {}",
		    leaf, id.to_str(), ec.message());
      return ceph::from_error_code(ec);
    }
  }
  cls_rgw_fsio_gen gen;
  try {
    auto it = gen_bl.cbegin();
    decode(gen, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  src->oid = leaf;
  src->manifest = gen.manifest;
  src->head_size = leaf_size;
  shadow_head_role = leaf_size ? 'd' : 'a';
  if (int e = make_geometry(dpp, gen.manifest, &wgeo); e < 0) {
    return e;
  }
  src->size = wgeo.size();
  neorados::WriteOp op;
  op.clone_to(cls_rgw_fsio_clone_name(marker, leaf_size ? 'd' : 'a', id,
				      head_oid),
	      CLONE_DROPS, {{"user.rgw.fsio.pm", gen.manifest}});
  if (int e = exec(leaf, lioc, std::move(op)); e < 0 && e != -EEXIST) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cloning the leaf clone {} for {}:  {}",
		  leaf, id.to_str(), cpp_strerror(-e));
    return e;
  }
  /* its chunks, the head's excepted:  that is the leaf clone, cloned above */
  std::vector<cls_rgw_fsio_run> runs;
  if (int e = clone_chunks(dpp, wgeo, head_oid, id, &runs); e < 0) {
    return e;
  }
  cls_rgw_fsio_runs_op in;
  in.caller = h;
  in.cs = id;
  in.runs = runs;
  if (int r = init_record(dpp, src->size, src->mtime); r < 0) {
    return r;
  }
  neorados::WriteOp rop;
  cls_rgw_fsio_ready_ret rret;
  rop.exec(neorados::cls::rgw_fsio::ready(in, &rret));
  int rr;
  {
    Timed timed{*this, Phase::ready};	// plan 9g
    rr = exec_head(head_oid, head_ioc, std::move(rop));
  }
  if (rr < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_ready of {} on {}:  {}",
		  id.to_str(), head_oid, cpp_strerror(-rr));
    return rr;
  }
  know(runs);
  if (rret.drained) {
    drain(dpp, *rret.drained);		// §4.1, F5:  its parent, no longer held
  }
  return 0;
}

int RadosFSIOObject::first_write(const DoutPrefixProvider* dpp,
				  std::optional<uint64_t> offset)
{
  /* §3.5:  fsio_construct on the shadow the writer is bound to builds
   * nothing:  it records the first write, durable before the write is
   * acknowledged */
  const auto wait = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_join_wait");
  const auto until = ceph::mono_clock::now() + wait;
  auto backoff = std::chrono::milliseconds(50);
  cls_rgw_fsio_construct_ret ret;
  for (;;) {
    cls_rgw_fsio_construct_op in;
    in.caller = h;
    in.seq = seq + 1;
    in.cs = wcs;
    in.marker = info.bucket.marker;
    in.delegated = write_delegated.load();
    in.offset = offset;
    ret = cls_rgw_fsio_construct_ret{};
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::construct(in, &ret));
    int r = exec_head(head_oid, head_ioc, std::move(op));
    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
      const auto now = ceph::mono_clock::now();
      if (now >= until) {
	return -EAGAIN;
      }
      std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
      backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
      continue;
    }
    if (r < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  the first write's fsio_construct of {} on "
		    "{} by {}.{}:  {}", wcs.to_str(), head_oid, h.incarnation,
		    h.handle, cpp_strerror(-r));
      return r;
    }
    seq = in.seq;
    break;
  }
  if (!ret.construct && ret.bound != wcs) {
    /* its writer moved by a finalize since (§3.7), which the call waited for:
     * under the caller's Quiesce */
    if (int m = move_writer(dpp, ret.bound); m < 0) {
      return m;
    }
  }
  if (ret.construct || ret.bound != wcs) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the first write's fsio_construct of "
		  "{} on {} bound {}", wcs.to_str(), head_oid,
		  ret.bound.to_str());
    return -EIO;
  }
  if (ret.drained) {
    if (int d = drain(dpp, *ret.drained); d < 0) {
      return d;
    }
  }
  /* the view switched, or the write began overwriting what another
   * gateway may show */
  if (ret.view_switched || (ret.overwriting && !overwriting)) {
    notify_session(ret.bound);
  }
  overwriting = ret.overwriting;
  parent_size = ret.parent_size;
  {
    std::lock_guard l{state_lock};
    others = ret.others;		// W4 row 1:  the shared-file cadence,
    last_record = ceph::mono_clock::now();	// from its binding
  }
  first_written = true;
  return 0;
}

/* §4.6, stage 4 (the overwrite access check):  a write after the handle's first,
 * starting below the session's parent size, records the session
 * overwriting before it replies;  the CLS decides, against the head, and
 * sets the overwrite's identity once (DECISIONS 2026-12-07:  not sequenced) */
int RadosFSIOObject::overwrite_first(const DoutPrefixProvider* dpp,
				     uint64_t offset, const cls_rgw_fsio_id& on)
{
  if (overwriting || offset >= parent_size) {
    return 0;
  }
  cls_rgw_fsio_overwrite_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::overwrite(
	    cls_rgw_fsio_overwrite_op{h, on, offset}, &ret));
  if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
    ldpp_dout_fmt(dpp, refused(r) ? 1 : 0, "FSIO:  fsio_overwrite of {} on {}:  "
		  "{}", on.to_str(), head_oid, cpp_strerror(-r));
    return r;
  }
  /* the session began overwriting the content another gateway may
   * show:  its cached view must learn of the current overwrite */
  if (ret.overwriting && !overwriting) {
    notify_session(on);
  }
  overwriting = ret.overwriting;
  parent_size = ret.parent_size;
  return 0;
}

/* §4.4:  a change to a session that is the name's view reaches the
 * other gateways, coalesced:  a first write whose construct made it the
 * view, in place of the published content or a removal (2026-12-04), and
 * a truncate of it (2026-12-05) */
void RadosFSIOObject::notify_session(const cls_rgw_fsio_id& session)
{
  cls_rgw_fsio_view_token t;
  t.k = cls_rgw_fsio_view_token::kind::session;
  t.shadow = session;
  store->getRados()->fsio_notify_change(info.bucket, key.name, t, origin);
}

int RadosFSIOObject::ensure_constructed(const DoutPrefixProvider* dpp,
					std::optional<uint64_t> offset)
{
  if (constructed && first_written) {
    return 0;
  }
  /* the shadow built moves the writer's binding and its readers' (rule
   * 2);  the quiesce before construct_lock, the order a binding change
   * holding it and calling here (ftruncate()) takes them in */
  Quiesce quiesced{this};
  std::lock_guard cl{construct_lock};
  if (constructed && first_written) {
    return 0;			// another write of this handle's built it
  }
  if (constructed) {
    return first_write(dpp, offset);
  }
  /* §4.1, W13:  a construction under way is waited for, as a join waits */
  const auto wait = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_join_wait");
  const auto until = ceph::mono_clock::now() + wait;
  auto backoff = std::chrono::milliseconds(50);
  static constexpr int tries = 10;	// of S3 writes landing in between
  cls_rgw_fsio_construct_ret ret;
  Source src;
  for (int t = 0; ; ) {
    if (t == tries) {
      return -EAGAIN;
    }
    /* the content it may build from, read under the guard as the join's:
     * a write landing in between fails the op, and the next try reads
     * again.  Versioned, the instance head's own clone is guarded
     * (construct()) */
    src = Source{};
    neorados::WriteOp op;
    if (!counted) {
      if (int s = read_source(dpp, head_oid, head_ioc, &src); s < 0) {
	return s;
      }
      if (src.tail_tag.length()) {
	op.cmpxattr(RGW_ATTR_TAIL_TAG, neorados::cmp_op::eq, src.tail_tag);
      } else if (src.id_tag.length()) {
	op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, src.id_tag);
      }
    }
    /* stage 4, versioned (increment 6):  the OLH header's identity_seq,
     * then the version's identity:  a change between moves the sequence,
     * and the construct returns ECANCELED for another read */
    std::optional<uint64_t> identity_seq;
    if (counted) {
      cls_rgw_fsio_hdr hdr;
      if (int r = read_header(dpp, &hdr); r == 0) {
	identity_seq = hdr.identity_seq;
      }
      if (int s = read_source(dpp, inst_oid, inst_ioc, &src); s < 0) {
	return s;
      }
    }
    cls_rgw_fsio_construct_op in;
    in.caller = h;
    in.seq = seq + 1;		// taken only if the call applies
    in.cs = wcs;
    in.marker = info.bucket.marker;
    in.delegated = write_delegated.load();
    /* stage 3 (§3.5):  versioned, the instance it joined is the session's
     * parent, whose lineage tag the OLH head cannot read */
    if (counted) {
      in.parent_lineage_tag = src.lineage_tag;
      in.start_identity = src.identity;
      in.identity_seq = identity_seq;
      in.start_mtime = src.mtime;
    }
    in.parent_size = src.size;	// stage 4:  read under the op's guard
    in.offset = offset;
    ldpp_dout_fmt(dpp, 10, "FSIO:  construct {} from {}:  counted {}, parent "
		  "lineage {}", key.name, src.oid, counted,
		  in.parent_lineage_tag ? fmt::format("'{}' ({} bytes)",
		    *in.parent_lineage_tag, in.parent_lineage_tag->size()) :
		  std::string("none"));
    ret = cls_rgw_fsio_construct_ret{};
    op.exec(neorados::cls::rgw_fsio::construct(in, &ret));
    int r = exec_head(head_oid, head_ioc, std::move(op));
    if (r == -ECANCELED) {
      ++t;
      continue;
    }
    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
      const auto now = ceph::mono_clock::now();
      if (now >= until) {
	ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_construct on {} waited {}s:  EAGAIN",
		      head_oid, wait.count());
	return -EAGAIN;
      }
      phase_busy(std::min<ceph::timespan>(backoff, until - now));
      std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
      backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
      continue;
    }
    if (r < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_construct of {} on {} by {}.{}:  {}",
		    wcs.to_str(), head_oid, h.incarnation, h.handle,
		    cpp_strerror(-r));
      return r;
    }
    seq = in.seq;
    break;
  }
  if (ret.drained) {
    /* §3.4:  a chunk set the move left with nothing bound */
    if (int d = drain(dpp, *ret.drained); d < 0) {
      return d;
    }
  }
  wcs = ret.bound;
  publish_session();
  const bool began_overwrite = ret.overwriting && !overwriting;
  overwriting = ret.overwriting;
  parent_size = ret.construct ? src.size		// versioned too (increment 6)
			       : ret.parent_size;
  if (ret.view_switched || began_overwrite) {
    notify_session(ret.bound);
  }
  if (ret.construct) {
    if (src.manifest.length()) {
      if (int e = make_geometry(dpp, src.manifest, &wgeo); e < 0) {
	return abandon(dpp, src);
      }
      /* §6.1:  put there since the open, which this write was to move to */
      if (src.declined && !ret.clone_from) {
	(void)abandon(dpp, src);
	return -ENXIO;
      }
    }
    int r = ret.clone_from ? construct_deferred(dpp, *ret.clone_from, wcs, &src)
			   : construct(dpp, src, wcs);
    if (r < 0) {
      return abandon(dpp, src);
    }
  } else {
    /* a shadow another writer of the generation built:  its layout is its
     * shadow head's */
    /* the recovery core 2.2:  its writes recorded under the record's
     * truncate count as it joins, none of them sent yet;  read with the
     * pseudo-manifest */
    ceph::buffer::list pm;
    cls_rgw_fsio_record rec;
    int rr = -ENOENT;
    if (int r = shadow_head_read(dpp, wcs, &pm, &rec, &rr); r < 0) {
      return r;
    }
    if (int r = make_geometry(dpp, pm, &wgeo); r < 0) {
      return r;
    }
    if (rr < 0 && rr != -ENOENT) {
      return rr;
    } else if (rr == 0) {
      std::lock_guard l{state_lock};
      rec_tc = rec.tc;
    }
    std::lock_guard l{state_lock};
    if (ret.last_run) {
      know({*ret.last_run});
    }
  }
  {
    std::lock_guard l{state_lock};
    others = ret.others;		// W4 row 1:  the shared-file cadence,
    last_record = ceph::mono_clock::now();	// from its binding
  }
  constructed = true;
  first_written = true;
  publish_session();
  binding = Binding::SHADOW;
  return follow_own_shadow(dpp);
}

int RadosFSIOObject::adopt_shadow(const DoutPrefixProvider* dpp,
				  const cls_rgw_fsio_id& id)
{
  ceph::buffer::list pm;
  if (int r = shadow_pm(dpp, id, &pm); r < 0) {
    return r;
  }
  if (int r = make_geometry(dpp, pm, &wgeo); r < 0) {
    return r;
  }
  wcs = id;
  constructed = true;
  publish_session();
  binding = Binding::SHADOW;
  return 0;
}

/* §4.7 rule 6 (2026-12-05):  what a writer's join binds now, if that is
 * not where it is:  the current shadow, else the published content --
 * versioned, the version the OLH names.  Moved with fsio_rejoin, its
 * reader with it;  never once it has constructed, which construct_lock
 * orders against its first write.  Versioned, the handle is counted on
 * the new version first and its count on the old one removed once it
 * moved, so it is never bound to a version it is not counted on */
int RadosFSIOObject::rejoin(const DoutPrefixProvider* dpp)
{
  std::lock_guard cl{construct_lock};
  if (!writing || constructed) {
    return 0;
  }
  Olh olh;
  bool via_olh = false;
  if (info.versioned()) {
    if (int r = read_olh(dpp, &olh); r == 0) {
      via_olh = true;
      if (olh.removed) {
	return 0;		// a delete marker:  nothing to follow
      }
    } else if (r != -ENOENT) {
      return r;
    }
  }
  {
    cls_rgw_fsio_hdr hdr;
    if (int r = read_header(dpp, &hdr); r == -ENOENT || r == -ENODATA) {
      return 0;
    } else if (r < 0) {
      return r;
    }
    bool current = false;
    if (hdr.cur_shadow) {
      current = *hdr.cur_shadow == wcs;
    } else {
      for (const auto& c : hdr.chunk_sets) {
	current |= c.id == wcs && c.state == cls_rgw_fsio_cs_state::PUBLISHED;
      }
    }
    /* the OLH names another version:  an instance not the one counted,
     * or the null version while an instance is counted */
    if (via_olh && (is_null(olh.instance) ? counted : olh.instance != inst)) {
      current = false;
    }
    if (current && (!reading || cs == wcs)) {
      return 0;
    }
  }
  /* the instance count it held before the move, once it took another */
  struct Count {
    std::string inst, oid;
    neorados::IOContext ioc;
    bool counted = false, hinted = false;
    ceph::buffer::list tail_tag;
    std::string gc_tag;
  };
  auto take = [this] {
    return Count{std::exchange(inst, {}), std::exchange(inst_oid, {}),
		 inst_ioc, std::exchange(counted, false),
		 std::exchange(inst_hinted, false),
		 std::exchange(counted_tail_tag, {}),
		 std::exchange(counted_gc_tag, {})};
  };
  auto put = [this](Count&& c) {
    inst = std::move(c.inst);
    inst_oid = std::move(c.oid);
    inst_ioc = std::move(c.ioc);
    counted = c.counted;
    inst_hinted = c.hinted;
    counted_tail_tag = std::move(c.tail_tag);
    counted_gc_tag = std::move(c.gc_tag);
  };
  std::optional<Count> old;
  /* a failure after a new count:  that count off, the old one back */
  auto restore = [&] {
    if (old) {
      ocnt_remove(dpp);
      put(std::move(*old));
      old.reset();
    }
  };
  const auto wait = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_join_wait");
  const auto until = ceph::mono_clock::now() + wait;
  auto backoff = std::chrono::milliseconds(50);
  static constexpr int tries = 10;	// of S3 writes landing in between
  bool reread = false;			// after publishing first
  for (int t = 0; t < tries; ) {
    /* the content it may bind, read under the guard as a join's */
    Source src;
    FSIOGeometry g;
    neorados::WriteOp op;
    std::string instance;
    if (via_olh && (t > 0 || std::exchange(reread, false))) {
      /* a relink since the last try:  follow it */
      if (int r = read_olh(dpp, &olh); r < 0 || olh.removed) {
	restore();
	return r < 0 && r != -ENOENT ? r : 0;
      }
    }
    if (via_olh && !is_null(olh.instance)) {
      if (olh.instance != inst) {
	/* counted on the new version first;  an intermediate one taken on
	 * an earlier try comes off */
	if (old) {
	  ocnt_remove(dpp);
	} else {
	  old = take();
	}
	inst = olh.instance;
	if (int c = ocnt_add(dpp); c < 0) {
	  restore();
	  return c == -ENOENT ? 0 : c;	// the version gone:  it stays
	}
      }
      if (int r = read_source(dpp, inst_oid, inst_ioc, &src); r < 0) {
	restore();
	return r;
      }
      if (int e = source_geometry(dpp, src, &g); e < 0) {
	restore();
	return e;
      }
      op.cmpxattr(RGW_ATTR_OLH_ID_TAG, neorados::cmp_op::eq, olh.id_tag);
      op.cmpxattr(RGW_ATTR_OLH_VER, neorados::cmp_op::eq, olh.ver);
      instance = inst;
    } else {
      /* unversioned, or the null version (§2.5a), joined as a head is;
       * a version it was counted on comes off once it moved */
      if (via_olh && counted && !old) {
	old = take();
      }
      if (int r = read_source(dpp, head_oid, head_ioc, &src); r == -ENOENT) {
	restore();
	return 0;			// no head:  nothing to follow
      } else if (r < 0) {
	restore();
	return r;
      }
      if (src.id_tag.length() || src.manifest.length()) {
	if (int e = source_geometry(dpp, src, &g); e < 0) {
	  restore();
	  return e;
	}
	if (src.id_tag.length()) {
	  op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, src.id_tag);
	}
      }
      if (via_olh) {
	instance = "null";
      }
    }
    cls_rgw_fsio_rejoin_op in;
    in.caller = h;
    in.seq = seq + 1;		// taken only if the call applies
    in.cs = wcs;
    in.rcs = cs;
    in.readers = reading ? 1 : 0;
    in.instance = instance;
    if (!instance.empty() && instance != "null") {
      in.lineage_tag = src.lineage_tag;	// stage 3, as the join's
    }
    cls_rgw_fsio_rejoin_ret ret;
    op.exec(neorados::cls::rgw_fsio::rejoin(in, &ret));
    int r = exec_head(head_oid, head_ioc, std::move(op));
    if (r == -ECANCELED) {
      ++t;
      continue;			// an S3 write or a relink landed:  read again
    }
    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
      const auto now = ceph::mono_clock::now();
      if (now >= until) {
	ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_rejoin on {} waited {}s:  EAGAIN",
		      head_oid, wait.count());
	restore();
	return -EAGAIN;
      }
      phase_busy(std::min<ceph::timespan>(backoff, until - now));
      std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
      backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
      continue;
    }
    if (r == -ENOENT) {
      restore();
      return 0;			// a removed name:  it keeps what it joined
    }
    if (r == -CLS_RGW_ERR_FSIO_PUBLISH_FIRST) {
      /* rule 6 (2026-12-05):  the last writer of a session with data
       * written, which S1 (a) moved it into:  that session published as
       * its close would publish it, then a new write open joins the view,
       * with the identity it had;  its readers follow at the caller's
       * follow_own_shadow() */
      restore();
      ldpp_dout_fmt(dpp, 10, "FSIO:  {}:  the rejoin publishes {} first",
		    head_oid, wcs.to_str());
      if (int e = end_write(dpp, WRITE_FLAG_NONE); e < 0) {
	return e;
      }
      if (int o = open(dpp, true, nullptr); o < 0) {
	return o;
      }
      if (!reading) {
	return 0;
      }
      /* its readers next, to where the new write open joined:  the rejoin
       * again, the writer not moving */
      reread = true;
      ++t;
      continue;
    }
    if (r < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  fsio_rejoin of {} on {} by {}.{}:  {}",
		    wcs.to_str(), head_oid, h.incarnation, h.handle,
		    cpp_strerror(-r));
      restore();
      return r;
    }
    seq = in.seq;
    if (reading) {
      cs = ret.bound;
    }
    if (static_cast<cls_rgw_fsio_cs_state>(ret.state) ==
	cls_rgw_fsio_cs_state::READY) {
      /* the current session:  joined as a join of it is, not written */
      if (int a = adopt_shadow(dpp, ret.bound); a < 0) {
	return a;
      }
      /* the recovery core 2.2:  as a join, under the record's truncate
       * count */
      cls_rgw_fsio_record rec;
      const int rr = reread_record(dpp, &rec);
      if (rr < 0 && rr != -ENOENT) {
	return rr;
      }
      {
	std::lock_guard l{state_lock};
	known.clear();
	if (ret.last_run) {
	  know({*ret.last_run});
	}
	if (rr == 0) {
	  rec_tc = rec.tc;
	}
	others = ret.others;		// W4 row 1:  the shared-file cadence,
	last_record = ceph::mono_clock::now();	// from its binding
      }
      first_written = false;
      reader_on_shadow = reading;
    } else {
      wcs = ret.bound;
      publish_session();
      rgeo = g;
      rmtime = src.mtime;
      seg_oid = src.oid;
      seg_tag = src.tail_tag;
      seg_moved.reset();
      reader_on_shadow = false;
      binding = Binding::PUBLISHED;
    }
    ldpp_dout_fmt(dpp, 10, "FSIO:  {} rejoined {}{}", head_oid,
		  ret.bound.to_str(), instance.empty() ? "" : " at " + instance);
    if (old) {
      /* moved:  the old version's count comes off now */
      auto fresh = take();
      put(std::move(*old));
      old.reset();
      if (int u = ocnt_remove(dpp); u < 0) {
	ldpp_dout_fmt(dpp, 1, "FSIO:  removing the count on {} after a rejoin:  {}",
		      inst, cpp_strerror(-u));
      }
      put(std::move(fresh));
    }
    return ret.drained ? drain(dpp, *ret.drained) : 0;
  }
  restore();
  return -EAGAIN;
}

int RadosFSIOObject::look_finalize_move(const DoutPrefixProvider* dpp,
				  const cls_rgw_fsio_id& was, FinalizeMove* to,
				  cls_rgw_fsio_id* at)
{
  *to = FinalizeMove::GONE;
  /* the header and this gateway's opens, of one moment */
  bc::flat_map<std::string, ceph::buffer::list> x;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{head_oid}, head_ioc, neorados::ReadOp{}.get_xattrs(&x),
    nullptr, ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory) {
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  const auto hi = x.find("user.rgw.fsio.hdr");
  const auto mi = x.find(fmt::format("user.rgw.fsio.m.{:016x}", h.incarnation));
  if (hi == x.end() || mi == x.end()) {
    return 0;
  }
  cls_rgw_fsio_hdr hdr;
  cls_rgw_fsio_opens opens;
  try {
    auto it = hi->second.cbegin();
    decode(hdr, it);
    it = mi->second.cbegin();
    decode(opens, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  const auto o = opens.handles.find(h.handle);
  if (o == opens.handles.end()) {
    return 0;
  }
  const auto& sets = o->second.chunk_sets;
  const auto w = std::find_if(sets.begin(), sets.end(), [](const auto& c) {
    return c.second.writers > 0;
  });
  if (w == sets.end()) {
    return 0;
  }
  *at = w->first;
  if (*at == was) {
    *to = FinalizeMove::STAYS;
    return 0;
  }
  for (const auto& ff : hdr.fenced_finalizes) {
    if (ff.to == *at) {
      *to = ff.timed_out ? FinalizeMove::TIMED_OUT : FinalizeMove::RUNNING;
      return 0;
    }
  }
  *to = std::any_of(hdr.chunk_sets.begin(), hdr.chunk_sets.end(),
		    [at](const auto& c) {
		      return c.id == *at &&
			c.state == cls_rgw_fsio_cs_state::READY;
		    }) ? FinalizeMove::MOVED : FinalizeMove::STAYS;
  return 0;
}

int RadosFSIOObject::follow_finalize_move(const DoutPrefixProvider* dpp,
				    const cls_rgw_fsio_id& was,
				    ceph::mono_time until, FinalizeMove* to)
{
  auto backoff = std::chrono::milliseconds(50);
  int lost = 0;
  for (;;) {
    auto elsewhere = [this, &was] { return !(wcs == was); };
    {
      std::lock_guard l{state_lock};
      if (elsewhere()) {
	*to = FinalizeMove::MOVED;		// another call of the handle's moved it
	return 0;
      }
    }
    /* no longer this gateway's to wait for, or to move */
    if (int r = leased(); r < 0) {
      return r;
    }
    cls_rgw_fsio_id at;
    if (int r = look_finalize_move(dpp, was, to, &at); r < 0) {
      return r;
    }
    if (*to == FinalizeMove::MOVED) {
      {
	/* one whose close waits here, or publishes, moves it itself:  that is
	 * waited for, not what it does after */
	std::unique_lock l{state_lock};
	io_cond.wait(l, [&] {
	  return elsewhere() || quiesce_depth == 0 ||
	    quiesce_owner == std::this_thread::get_id();
	});
	if (elsewhere()) {
	  return 0;
	}
      }
      Quiesce quiesced{this};
      if (elsewhere() || !writing || !constructed) {
	return 0;			// not constructed:  its next call follows
      }
      int r = move_writer(dpp, at);
      if (r != -EINVAL) {
	return r;
      }
      if (++lost == 10) {
	return -EIO;
      }
      *to = FinalizeMove::RUNNING;		// moved again since it was read
    }
    if (*to != FinalizeMove::RUNNING) {
      return 0;
    }
    const auto now = ceph::mono_clock::now();
    if (now >= until) {
      return 0;
    }
    std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
    backoff = std::min(backoff * 2, std::chrono::milliseconds(500));
  }
}

int RadosFSIOObject::move_writer(const DoutPrefixProvider* dpp,
				 const cls_rgw_fsio_id& to)
{
  const auto from = wcs;
  const bool reads = reading && cs == from;
  /* the record before the binding:  written() has them of one shadow */
  cls_rgw_fsio_record rec;
  const int rr = read_record_of(dpp, to, &rec, true);
  if (rr < 0 && rr != -ENOENT) {
    return rr;
  }
  /* with its reads, if they are the shadow's, the count that held the old one
   * for them goes */
  cls_rgw_fsio_rebind_ret rb;
  const int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
    cls_rgw_fsio_rebind_op in;
    in.caller = h;
    in.seq = seq + 1;
    in.from = from;
    in.to = to;
    in.readers = reads ? 1 : 0;
    op.exec(neorados::cls::rgw_fsio::rebind(in, &rb));
  });
  if (r < 0 && (reads || r != -EINVAL)) {
    return r;				// EINVAL, no reader:  nothing held there
  }
  {
    std::lock_guard l{state_lock};
    wcs = to;
    if (reads) {
      cs = to;
    }
    /* rec_tc stays:  what it has written and not recorded was sent under it, and
     * the record's update finds a truncate since (STALE) */
    if (rr == 0) {
      heard_record(to, rec);
    }
    earlier_ids.push_back(from.to_str());
    publish_session();
    io_cond.notify_all();
  }
  if (reading && cs == wcs) {
    reader_on_shadow = true;
  }
  ldpp_dout_fmt(dpp, 1, "FSIO:  {}.{}'s writer on {} moved from {} to {}, a "
		"finalize's", h.incarnation, h.handle, head_oid, from.to_str(),
		to.to_str());
  if (r == 0 && rb.drained) {
    if (int d = drain(dpp, *rb.drained); d < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  {} on {} not drained:  {}",
		    rb.drained->to_str(), head_oid, cpp_strerror(-d));
    }
  }
  return 0;
}

int RadosFSIOObject::follow_refused(const DoutPrefixProvider* dpp,
				    const cls_rgw_fsio_id& was,
				    ceph::mono_time until, int r)
{
  FinalizeMove to;
  if (int e = follow_finalize_move(dpp, was, until, &to); e < 0) {
    return e;
  }
  switch (to) {
  case FinalizeMove::MOVED:
    return 0;
  case FinalizeMove::RUNNING:
    return -EAGAIN;
  default:
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {}.{} can no longer write {} on {}:  "
		  "{}", h.incarnation, h.handle, was.to_str(), head_oid,
		  to == FinalizeMove::TIMED_OUT ? "its finalize timed out" :
		  cpp_strerror(-r));
    return to == FinalizeMove::STAYS && r == -EINVAL ? r : -EIO;
  }
}

int RadosFSIOObject::leave_writer(const DoutPrefixProvider* dpp,
				  cls_rgw_fsio_leave_ret* ret,
				  const cls_rgw_fsio_intent* intent,
				  bool discard,
				  const cls_rgw_fsio_expired* expired)
{
  for (;;) {
    const auto was = wcs;
    int r = leave(dpp, was, true, ret, intent, false, discard, false, expired);
    if (r != -CLS_RGW_ERR_FSIO_BUSY) {
      return r;
    }
    /* moved, or timed out, which lets it go:  again */
    FinalizeMove to;
    if (r = follow_finalize_move(dpp, was, ceph::mono_time::max(), &to); r < 0) {
      return r;
    }
    if (to == FinalizeMove::STAYS || to == FinalizeMove::GONE) {
      return -EIO;
    }
  }
}

int RadosFSIOObject::read_refused(const DoutPrefixProvider* dpp,
				  const cls_rgw_fsio_id& was, bool* fenced_too)
{
  *fenced_too = false;
  if (writing && constructed) {
    FinalizeMove to;
    if (int r = follow_finalize_move(dpp, was, ceph::mono_time::min(), &to); r < 0) {
      return r;
    }
    if (to == FinalizeMove::GONE) {
      return -EIO;
    }
    /* nobody writes it now, and no write to the new one is acknowledged until
     * that is ready */
    *fenced_too = to != FinalizeMove::MOVED;
    return 0;
  }
  if (!reading) {
    bool live = false;			// a closed writer's, kept
    if (int r = check_kept(dpp, &live); r < 0) {
      return r;
    }
    return live ? 0 : -EBADF;
  }
  cls_rgw_fsio_hdr hdr;
  if (int r = read_header(dpp, &hdr);
      r < 0 && r != -ENOENT && r != -ENODATA) {
    return r;
  }
  *fenced_too = std::any_of(
    hdr.fenced_finalizes.begin(), hdr.fenced_finalizes.end(),
    [&was](const auto& ff) { return ff.from == was; });
  return *fenced_too ? 0 : revalidate(dpp, 0);
}

/* W12:  a read open after the handle's first */
int RadosFSIOObject::revalidate(const DoutPrefixProvider* dpp, uint32_t flags)
{
  Quiesce quiesced{this};			// §4.5:  a rebind moves what reads bind to
  if (!reading) {
    if (!writing && kept) {
      bool live = false;
      if (int r = check_kept(dpp, &live); r < 0) {
	return r;
      }
      if (live) {
	return 0;		// C8 (b):  its reads are the kept shadow's
      }
    }
    /* FSIO_LOCKING_DESIGN.md §6.3:  a write delegation holds its
     * proposal against what it joined, never following the view */
    if (before_first_write() && !write_delegated) {
      /* rule 6:  the writer to the view first, as a new open would */
      if (int r = rejoin(dpp); r < 0) {
	return r;
      }
    }
    if (writing && !constructed) {
      /* a writer not yet constructed reads the content it joined (§4.1),
       * the view once it has rejoined:  its reader joins, then binds
       * there too (round 26), and the writer's view stays */
      const auto geo = rgeo;
      const auto mt = rmtime;
      const auto so = seg_oid;
      const auto st = seg_tag;
      const auto sm = seg_moved;
      if (int r = open(dpp, false, nullptr); r < 0) {
	return r;
      }
      if (cs != wcs) {
	cls_rgw_fsio_rebind_ret rb;
	int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
	  cls_rgw_fsio_rebind_op rin;
	  rin.caller = h;
	  rin.seq = seq + 1;
	  rin.from = cs;
	  rin.to = wcs;
	  rin.readers = 1;
	  op.exec(neorados::cls::rgw_fsio::rebind(rin, &rb));
	});
	if (r < 0) {
	  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_rebind of {} to {}:  {}",
			cs.to_str(), wcs.to_str(), cpp_strerror(-r));
	  return r;
	}
	cs = wcs;
	reader_on_shadow = false;
	if (rb.drained) {
	  if (int d = drain(dpp, *rb.drained); d < 0) {
	    return d;
	  }
	}
      }
      rgeo = geo;
      rmtime = mt;
      seg_oid = so;
      seg_tag = st;
      seg_moved = sm;
      return 0;
    }
    if (int r = open(dpp, false, nullptr); r < 0) {
      return r;
    }
    return follow_own_shadow(dpp);
  }
  if (writing) {
    if (before_first_write() && !write_delegated) {
      /* rule 6:  a writer before its first write follows the view (not
       * a write delegation's, §6.3 of the locking design) */
      if (int r = rejoin(dpp); r < 0) {
	return r;
      }
    }
    return follow_own_shadow(dpp);
  }
  /* no writer here:  bound to the published content still? */
  cls_rgw_fsio_hdr hdr;
  if (int r = read_header(dpp, &hdr);
      r < 0 && r != -ENOENT && r != -ENODATA) {
    return r;
  }
  /* §4.7 rule 7, best effort:  another gateway's live session with data
   * written is followed, its reported size the follower's end */
  const cls_rgw_fsio_chunk_set* cur = nullptr;
  if (hdr.cur_shadow) {
    for (const auto& c : hdr.chunk_sets) {
      /* one a finalize clones is the session's until that is done;
       * versioned, nothing is bound to it then, but may stay */
      const bool cloned = c.state == cls_rgw_fsio_cs_state::PUBLISHING &&
	(!info.versioned() || cs == c.id) &&
	std::any_of(hdr.fenced_finalizes.begin(), hdr.fenced_finalizes.end(),
		    [&c](const auto& ff) { return ff.from == c.id; });
      if (c.id == *hdr.cur_shadow && c.shadow && c.shadow->data_written &&
	  (c.state == cls_rgw_fsio_cs_state::READY || cloned)) {
	cur = &c;
      }
    }
  }
  if (cur) {
    if (cs != cur->id) {
      ceph::buffer::list pm;
      if (int r = shadow_pm(dpp, cur->id, &pm); r < 0) {
	return r;
      }
      FSIOGeometry g;
      if (int r = make_geometry(dpp, pm, &g); r < 0) {
	return r;
      }
      cls_rgw_fsio_rebind_ret rb;
      int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
	cls_rgw_fsio_rebind_op rin;
	rin.caller = h;
	rin.seq = seq + 1;
	rin.from = cs;
	rin.to = cur->id;
	rin.readers = 1;
	op.exec(neorados::cls::rgw_fsio::rebind(rin, &rb));
      });
      if (r < 0) {
	return r;			// the reader stays where it was
      }
      cs = wcs = cur->id;
      wgeo = g;
      reader_on_shadow = true;
      if (rb.drained) {
	if (int d = drain(dpp, *rb.drained); d < 0) {
	  return d;
	}
      }
    }
    if (int r = reread_record(dpp); r < 0 && r != -ENOENT) {
      return r;
    }
    return 0;
  }
  for (const auto& c : hdr.chunk_sets) {
    if (c.id == cs && c.state == cls_rgw_fsio_cs_state::PUBLISHED &&
	!reader_on_shadow) {
      /* versioned:  each version keeps its published entry, so the one
       * bound is still the view only while the OLH names its version;  a
       * delete marker current keeps the reader on its content (rule 8) */
      if (!info.versioned() || !c.instance) {
	return 0;
      }
      Olh olh;
      if (int r = read_olh(dpp, &olh); r < 0 || olh.removed ||
	  olh.instance == *c.instance ||
	  (is_null(olh.instance) && is_null(*c.instance))) {
	return 0;
      }
      ldpp_dout_fmt(dpp, 10, "FSIO:  a reader of {} version {} moves to {}",
		    key.name, *c.instance, olh.instance);
      break;
    }
  }
  /* it moved -- or the session it followed was published or ended:  the
   * handle's readers to the published content (R6), the new binding
   * before the old is given up */
  const auto old = cs;
  const bool old_on_shadow = reader_on_shadow;
  reading = false;
  reader_on_shadow = false;
  if (int r = open(dpp, false, nullptr); r < 0) {
    reading = true;
    reader_on_shadow = old_on_shadow;
    return r;
  }
  cls_rgw_fsio_leave_ret ret;
  if (int r = leave(dpp, old, false, &ret); r < 0 && r != -EINVAL) {
    return r;
  } else if (r == 0 && ret.drained) {
    return drain(dpp, *ret.drained);
  }
  return 0;
}

int RadosFSIOObject::follow_own_shadow(const DoutPrefixProvider* dpp)
{
  if (!reading || !constructed) {
    return 0;
  }
  if (cs == wcs) {
    /* joined onto it already (a creation's reader):  its reads, and fstat,
     * are the shadow's */
    reader_on_shadow = true;
    return 0;
  }
  cls_rgw_fsio_rebind_ret ret;
  int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
    cls_rgw_fsio_rebind_op in;
    in.caller = h;
    in.seq = seq + 1;
    in.from = cs;
    in.to = wcs;
    in.readers = 1;
    op.exec(neorados::cls::rgw_fsio::rebind(in, &ret));
  });
  if (r == -EINVAL) {
    /* its writer moved by a finalize (§3.7), which the handle has not followed */
    FinalizeMove to;
    if (follow_finalize_move(dpp, wcs, ceph::mono_time::min(), &to) == 0 &&
	to == FinalizeMove::MOVED) {
      return follow_own_shadow(dpp);
    }
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_rebind of {} to {}:  {}",
		  cs.to_str(), wcs.to_str(), cpp_strerror(-r));
    return 0;			// the reader stays where it was
  }
  cs = wcs;
  reader_on_shadow = true;
  if (ret.drained) {
    return drain(dpp, *ret.drained);
  }
  return 0;
}

int RadosFSIOObject::begin_write(const DoutPrefixProvider* dpp, uint32_t flags,
				 const rgw_owner* writer)
{
  Quiesce quiesced{this};			// §4.5:  a rebind moves what reads bind to
  /* §7.5:  the global open's writer passes DENY_WRITE */
  bypass_deny_write = flags & WRITE_FLAG_BYPASS_DENY_WRITE;
  if (writing) {
    /* §3.5 item 6:  another write open, another identity:  recorded at
     * once, not sequenced (idempotent by its effect) */
    if (const auto who = writer ? to_string(*writer) : identity;
	who != identity) {
      const auto until = join_deadline(dpp);
      for (;;) {
	const auto was = wcs;
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::writer_identity(
		  cls_rgw_fsio_identity_op{h, was, who}));
	int r = exec_head(head_oid, head_ioc, std::move(op));
	if (r == 0) {
	  break;
	}
	ldpp_dout_fmt(dpp, refused(r) ? 1 : 0, "FSIO:  fsio_writer_identity on "
		      "{}:  {}", head_oid, cpp_strerror(-r));
	if (!constructed || !refused(r)) {
	  return r;
	}
	if (r = follow_refused(dpp, was, until, r); r < 0) {
	  return r;
	}
      }
      identity = who;
    }
    return 0;
  }
  if (int r = open(dpp, true, writer); r < 0) {
    return r;
  }
  return follow_own_shadow(dpp);
}

int RadosFSIOObject::begin_create(const DoutPrefixProvider* dpp, bool excl,
				  const rgw_owner* writer,
				  const Object::FSIOCreateSpec* spec)
{
  bypass_deny_write = false;		// §7.5:  a create is no global write
  if (writing && constructed) {
    return begin_write(dpp, WRITE_FLAG_NONE, writer);
  }
  set_create(static_cast<uint8_t>(excl ? cls_rgw_fsio::create_mode::EXCLUSIVE
				       : cls_rgw_fsio::create_mode::UNCHECKED),
	     spec);
  if (!writing) {
    return begin_write(dpp, WRITE_FLAG_NONE, writer);
  }
  /* D4:  a writer that has not written moves to the creation, the view:
   * the creating join first, then its count on the removed content */
  Quiesce quiesced{this};			// §4.5
  const auto old = wcs;
  writing = false;
  publish_session();
  publish_session();
  if (int r = open(dpp, true, writer); r < 0) {
    writing = true;
    publish_session();
    return r;
  }
  if (old != wcs) {
    cls_rgw_fsio_leave_ret ret;
    if (int r = leave(dpp, old, true, &ret); r < 0 && r != -EINVAL) {
      return r;
    } else if (r == 0 && ret.drained) {
      if (int d = drain(dpp, *ret.drained); d < 0) {
	return d;
      }
    }
  }
  return follow_own_shadow(dpp);
}

int RadosFSIOObject::leave(const DoutPrefixProvider* dpp,
			   const cls_rgw_fsio_id& id, bool writer,
			   cls_rgw_fsio_leave_ret* ret,
			   const cls_rgw_fsio_intent* intent, bool handoff,
			   bool discard, bool kept,
			   const cls_rgw_fsio_expired* expired)
{
  Timed timed{*this, Phase::leave};	// plan 9g
  int r = sequenced(dpp, [&] (neorados::WriteOp& op) {
    cls_rgw_fsio_leave_op in;
    in.caller = h;
    in.seq = seq + 1;
    in.cs = id;
    in.writer = writer;
    in.handoff = handoff;
    in.discard = discard;
    in.kept = kept;
    if (intent) {
      in.intent = *intent;	// §4.2 step 2:  the claim, the epoch returned
    }
    if (expired) {
      in.expired = *expired;
    }
    op.exec(neorados::cls::rgw_fsio::leave(in, ret));
  });
  if (r == 0 && ret) {
    access_held = ret->held;
  }
  if (r < 0 && r != -EINVAL) {
    ldpp_dout_fmt(dpp, r == -CLS_RGW_ERR_FSIO_BUSY ? 1 : 0,
		  "FSIO:  fsio_leave as {} of {} by {}.{}:  {}",
		  (writer ? "writer" : "reader"), head_oid, h.incarnation,
		  h.handle, cpp_strerror(-r));
  }
  return r;
}

int RadosFSIOObject::keeps_hint(const DoutPrefixProvider* dpp, bool* keep)
{
  *keep = false;
  ceph::buffer::list bl;
  neorados::ReadOp op;
  op.get_xattr(fmt::format("user.rgw.fsio.m.{:016x}", h.incarnation), &bl,
	       nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				std::move(op), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec) {
    /* no record:  nothing of the incarnation's is left on the head */
    return (ec == sys::errc::no_such_file_or_directory ||
	    ec == sys::errc::no_message_available) ? 0
						   : ceph::from_error_code(ec);
  }
  cls_rgw_fsio_opens rec;
  try {
    auto it = bl.cbegin();
    decode(rec, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  /* opens it no longer holds still counted, or its last sequence number
   * kept by expiry with none counted:  others are taking its state over
   * while its incarnation is presumed dead */
  if (auto o = rec.handles.find(h.handle); o != rec.handles.end()) {
    for (const auto& [id, c] : o->second.chunk_sets) {
      if ((c.readers && !reading) || (c.writers && !writing)) {
	*keep = true;
      }
    }
  }
  if (rec.seqs.count(h.handle)) {
    *keep = true;
  }
  /* R6's grace, (g-a):  its access held:  the hint leads its reclaim
   * window's end to this head */
  access_held = rec.holds_access();
  *keep |= access_held;
  return 0;
}

int RadosFSIOObject::collect_shadow(const DoutPrefixProvider* dpp,
				    const cls_rgw_fsio_id& id,
				    const std::vector<cls_rgw_fsio_run>& extent,
				    const ceph::buffer::list* given,
				    const std::string& version)
{
  if (given && given->length()) {
    return store->getRados()->send_manifest_to_gc(
      dpp, *given, rgw_obj(info.bucket, key),
      cls_rgw_fsio_gc_shadow{id, extent}, id.to_str(), null_yield);
  }
  /* its pseudo-manifest, on its shadow head:  the head's data chunk
   * when the head holds data, else the attributes-only clone (§2.4) */
  const auto& marker = info.bucket.marker;
  std::string base = head_oid;
  auto aioc = head_ioc;
  if (!is_null(version)) {
    if (int r = instance_obj(version, &base, &aioc); r < 0) {
      return r;
    }
  }
  aioc.set_key(base);
  ceph::buffer::list pm;
  sys::error_code ec;
  for (const char role : {'a', 'd'}) {
    neorados::ReadOp op;
    op.get_xattr("user.rgw.fsio.pm", &pm, nullptr);
    ec.clear();
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(marker, role, id, base)},
      aioc, std::move(op), nullptr, ceph::async::use_blocked[ec]);
    if (!ec) {
      break;
    }
  }
  if (ec || !pm.length()) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no pseudo-manifest for {} on {}",
		  id.to_str(), base);
    return -EIO;
  }
  return store->getRados()->send_manifest_to_gc(
    dpp, pm, rgw_obj(info.bucket, key), cls_rgw_fsio_gc_shadow{id, extent},
    id.to_str(), null_yield);
}

int RadosFSIOObject::drain(const DoutPrefixProvider* dpp, cls_rgw_fsio_id id)
{
  Timed timed{*this, Phase::cleanup};	// plan 9g
  std::optional<cls_rgw_fsio_id> next = id;
  for (;;) {
    cls_rgw_fsio_hdr hdr;
    if (int r = read_header(dpp, &hdr); r < 0) {
      return !next && (r == -ENOENT || r == -ENODATA) ? 0 : r;
    }
    /* §3.4:  the reply named one drain;  a call's lazy expiry may have
     * drained more, which the header shows */
    if (!next) {
      for (const auto& c : hdr.chunk_sets) {
	if (c.drained) {
	  next = c.id;
	  break;
	}
      }
      if (!next) {
	return 0;
      }
    }
    id = *next;
    const cls_rgw_fsio_chunk_set* e = nullptr;
    for (const auto& c : hdr.chunk_sets) {
      if (c.id == id) {
	e = &c;
      }
    }
    if (e && e->manifest_at == cls_rgw_fsio_manifest_at::CLONE && e->clone) {
      /* §2.3:  the generation's record, then its leaf clone */
      if (int r = collect_leaf(dpp, *e->clone); r < 0) {
	return r;
      }
    } else if (e && e->manifest_at == cls_rgw_fsio_manifest_at::SHADOW &&
	       e->shadow) {
      if (int r = collect_shadow(dpp, id, e->shadow->extent, nullptr,
				 e->shadow->base); r < 0) {
	return r;
      }
    }
    /* INSTANCE:  its tail is a live version's (§2.5);  none, nothing */
    cls_rgw_fsio_forget_ret ret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::forget(cls_rgw_fsio_cs_op{h, id}, &ret));
    if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_forget of {} on {}:  {}",
		    id.to_str(), head_oid, cpp_strerror(-r));
      return r;
    }
    next = ret.drained;		// §3.6:  a shared tail's holder, drained now
  }
}

int RadosFSIOObject::drain_count(const DoutPrefixProvider* dpp)
{
  ceph::buffer::list bl;
  neorados::ReadOp op;
  op.get_xattr("user.rgw.fsio.ocnt", &bl, nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{inst_oid}, inst_ioc,
				std::move(op), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec) {
    return 0;			// gone with the version:  nothing to send
  }
  cls_rgw_fsio_ocnt oc;
  try {
    auto it = bl.cbegin();
    decode(oc, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  const rgw_obj inst_obj(info.bucket, rgw_obj_key(key.name, inst));
  rgw_raw_obj raw;
  store->getRados()->obj_to_raw(info.placement_rule, inst_obj, &raw);
  for (const auto& d : oc.deferred) {
    librados::IoCtx ioctx;
    if (int r = rgw_init_ioctx(dpp, store->getRados()->get_rados_handle(),
			       raw.pool, ioctx); r < 0) {
      return r;
    }
    ioctx.locator_set_key(inst_oid);
    store->getRados()->fsio_collect_replaced(
      dpp, ioctx,
      cls_rgw_fsio_clone_name(info.bucket.marker, 'G', d.clone, inst_oid),
      inst_obj, d.manifest, d.gc_tag, null_yield);
  }
  /* §3.4:  any failure counts as done;  only what it sent is forgotten */
  neorados::WriteOp fop;
  cls_rgw_fsio_ocnt_op in;
  in.holder = h;
  for (const auto& d : oc.deferred) {
    in.sent.push_back(d.clone);
  }
  fop.exec(neorados::cls::rgw_fsio::ocnt_forget(in));
  (void)exec_head(inst_oid, inst_ioc, std::move(fop));
  return 0;
}

void RadosFSIOObject::recall_conflicting(const DoutPrefixProvider* dpp,
					 bool writer)
{
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{head_oid}, head_ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl), nullptr,
    ceph::async::use_blocked[ec]);
  if (ec) {
    return;				// returned meanwhile
  }
  cls_rgw_fsio_lockf l;
  try {
    auto it = bl.cbegin();
    decode(l, it);
  } catch (const ceph::buffer::error&) {
    return;
  }
  recall_conflicting(dpp, l.table, writer);
}

bool RadosFSIOObject::recall_conflicting(const DoutPrefixProvider* dpp,
					 const rgw::fsio::lock_table& t,
					 bool writer)
{
  bool recalled = false;
  auto co = store->getRados()->fsio_lock_coordinator;
  for (const auto& d : t.delegs) {
    const auto c = t.clients.find(d.row);
    if (c == t.clients.end() || c->second.incarnation == h.incarnation) {
      continue;
    }
    /* §9 (R6):  a holder not live has no one to answer:  not sent */
    if (co && !co->is_live(c->second.incarnation)) {
      continue;
    }
    if (d.type == rgw::fsio::lock_deleg::WRITE || writer) {
      store->getRados()->fsio_recall(dpp, info.bucket, key.name,
				     c->second.incarnation,
				     c->second.client_id);
      recalled = true;
    }
  }
  return recalled;
}

namespace {

using rgw::fsio::lock_table;

/* §7.1:  a lock owner's client in the record:  a v4 lock or open owner's
 * is its v4 client, whose row its delegations share */
rgw::fsio::lock_client lock_client_of(
  const rgw::sal::Object::FSIOObject::LockClient& c, uint64_t incarnation)
{
  using t = rgw::fsio::lock_owner_type;
  rgw::fsio::lock_client l;
  const auto type = static_cast<t>(c.owner_type);
  l.owner_type = (type == t::NFS4_LOCK || type == t::NFS4_OPEN) ?
    static_cast<uint32_t>(t::NFS4_CLIENT) : c.owner_type;
  l.incarnation = incarnation;
  l.client_id = c.client_id;
  l.client = c.client;
  l.client_owner = c.client_owner;
  return l;
}

/* the head's lock record, read:  absent, nullopt;  with it, in the same
 * read, every incarnation's opens there */
int read_lockf(RadosStore* store, const std::string& oid,
	       const neorados::IOContext& ioc,
	       std::optional<cls_rgw_fsio_lockf>* rec,
	       bc::flat_map<uint64_t, cls_rgw_fsio_opens>* opens)
{
  static constexpr std::string_view prefix = "user.rgw.fsio.m.";
  rec->reset();
  opens->clear();
  boost::container::flat_map<std::string, ceph::buffer::list> attrs;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{oid}, ioc, neorados::ReadOp{}.get_xattrs(&attrs), nullptr,
    ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory) {
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  try {
    for (const auto& [k, v] : attrs) {
      auto it = v.cbegin();
      if (k == "user.rgw.fsio.lockf") {
	decode(rec->emplace(), it);
      } else if (k.starts_with(prefix)) {
	decode((*opens)[std::stoull(k.substr(prefix.size()), nullptr, 16)],
	       it);
      }
    }
  } catch (const std::exception&) {
    rec->reset();
    return -EIO;
  }
  return 0;
}

int read_lockf(RadosStore* store, const std::string& oid,
	       const neorados::IOContext& ioc,
	       std::optional<cls_rgw_fsio_lockf>* rec)
{
  rec->reset();
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{oid}, ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl), nullptr,
    ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory ||
      ec == sys::errc::no_message_available) {
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  try {
    auto it = bl.cbegin();
    decode(rec->emplace(), it);
  } catch (const ceph::buffer::error&) {
    rec->reset();
    return -EIO;
  }
  return 0;
}

/* §9 (R3):  whether an owner held through a predecessor is the one a
 * reclaim names:  the same client -- a v4 client by its long-form
 * identity, its clientid new since the restart;  an NLM client by its
 * caller name -- and the same owner, whatever its open.  An SMB client
 * reclaims no lock by itself:  they move with its open, in their order
 * (§9) */
bool reclaims(const rgw::fsio::lock_client& dead,
	      const rgw::fsio::lock_owner& dk,
	      const rgw::fsio::lock_client& want,
	      const rgw::fsio::lock_owner& wk)
{
  using t = rgw::fsio::lock_owner_type;
  if (dead.owner_type != want.owner_type || dk.owner != wk.owner ||
      dk.owner_id != wk.owner_id || dk.windows != wk.windows) {
    return false;
  }
  switch (static_cast<t>(want.owner_type)) {
  case t::NFS4_LOCK:
  case t::NFS4_OPEN:
  case t::NFS4_CLIENT:
    return !want.client_owner.empty() && dead.client_owner == want.client_owner;
  case t::NLM:
    return !want.client.empty() && dead.client == want.client;
  default:
    return false;
  }
}

/* the owner's key;  its row is the plan's to find */
rgw::fsio::lock_owner key_of(
  const rgw::sal::Object::FSIOObject::LockOwner& o)
{
  return {{}, o.open_id, o.owner_id, o.owner, o.windows, o.mandatory};
}

} // anonymous namespace

int RadosFSIOObject::deleg(const DoutPrefixProvider* dpp,
			   const LockClient& client, uint32_t type)
{
  using deleg_t = rgw::fsio::lock_deleg;
  auto coordinator = store->getRados()->fsio_lock_coordinator;
  ldpp_dout_fmt(dpp, 10, "FSIO:  delegation {} for client {} on {}", type,
		client.client_id, head_oid);
  if (!coordinator) {
    return -EBUSY;			// no coordinator in this gateway
  }
  const uint8_t want = type == DELEG_WRITE ? deleg_t::WRITE :
    type == DELEG_READ ? deleg_t::READ : 0;
  const auto me = lock_client_of(client, h.incarnation);
  /* §9 (R6, DECISIONS 2026-12-12):  its client's own delegation, held by
   * a dead incarnation it may reclaim from, moved here in the grant's
   * write, guarded:  gone (its window ended, an S3 PUT outranked it), the
   * grant is planned afresh */
  std::optional<rgw::fsio::lock_deleg> moved;
  if (want != 0 && !client.client_owner.empty()) {
    std::optional<cls_rgw_fsio_lockf> read;
    if (int r = read_lockf(store, head_oid, head_ioc, &read); r < 0) {
      return r;
    }
    if (read) {
      for (const auto& dg : read->table.delegs) {
	const auto c = read->table.clients.find(dg.row);
	if (dg.row.incarnation != h.incarnation &&
	    c != read->table.clients.end() &&
	    c->second.owner_type == me.owner_type &&
	    c->second.client_owner == me.client_owner) {
	  bc::flat_set<uint64_t> auth;
	  if (reclaim_authority(dpp, {dg.row.incarnation}, &auth) == 0 &&
	      auth.contains(dg.row.incarnation)) {
	    moved = dg;
	  }
	  break;
	}
      }
    }
  }
  auto grant = [&](bool move) {
    return lock_update(*coordinator,
      dpp,
      [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
	auto p = rgw::fsio::planned(rgw::fsio::plan_deleg(
	  rec ? rec->table : lock_table{}, me, want));
	if (move) {
	  /* planned from the record as the write read it, this gateway's
	   * kept releases applied:  the delegation gone there, a grant */
	  p.conflict = true;
	  if (p.delta && rec &&
	      std::find(rec->table.delegs.begin(), rec->table.delegs.end(),
			*moved) != rec->table.delegs.end()) {
	    p.delta->remove_delegs.push_back(*moved);
	    p.delta->rebind = true;
	    p.expired.insert(moved->row.incarnation);
	    p.reclaims_from.insert(moved->row.incarnation);
	  }
	}
	return p;
      }, want == 0);
  };
  if (moved) {
    const int r = grant(true);
    ldpp_dout_fmt(dpp, 10, "FSIO:  client {}'s delegation on {} moved from "
		  "incarnation {}:  {}", client.client_id, head_oid,
		  moved->row.incarnation, r);
    if (r != -ESTALE) {
      return r == -CLS_RGW_ERR_FSIO_BUSY ? -EBUSY : r;	// its client asks again
    }
  }
  int r = grant(false);
  if (r == -CLS_RGW_ERR_FSIO_BUSY &&
      clear_dead_hold(dpp, store, info, key.name, head_oid, head_ioc)) {
    r = grant(false);
  }
  /* §6.3:  a rename holds the file, or its current version is changing:  none
   * is granted now */
  return r == -CLS_RGW_ERR_FSIO_BUSY ? -EAGAIN : r;
}

int RadosFSIOObject::share(const DoutPrefixProvider* dpp,
			   const LockClient& client, uint64_t open_id,
			   uint8_t deny, const std::string& owner,
			   const rgw::sal::Object::FSIOReclaim* reclaim)
{
  auto coordinator = store->getRados()->fsio_lock_coordinator;
  ldpp_dout_fmt(dpp, 10, "FSIO:  share deny {} for open {} on {}", deny,
		open_id, head_oid);
  if (!coordinator) {
    return -EBUSY;			// no coordinator in this gateway
  }
  /* §7.5:  the open's deny replaced, under its client's row;  the
   * record's re-check judges it against other gateways' opens:  a
   * conflict is -EAGAIN there */
  const int r = lock_update(*coordinator,
    dpp,
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      auto p = rgw::fsio::planned(rgw::fsio::plan_deny(
	rec ? rec->table : rgw::fsio::lock_table{},
	lock_client_of(client, h.incarnation), open_id, deny, owner));
      if (reclaim) {
	for (const auto& [inc, last] : reclaim->from) {
	  p.reclaims_from.insert(inc);
	}
      }
      return p;
    }, deny == 0);
  return r == -EAGAIN ? -ETXTBSY : r;
}

int RadosFSIOObject::lock(const DoutPrefixProvider* dpp, const LockOwner& o,
			  uint8_t type, const rgw::fsio::lock_range& r,
			  uint64_t wait_id, bool notify, LockGranted granted,
			  rgw::fsio::lock_conflict* conflict)
{
  auto co = store->getRados()->fsio_lock_coordinator;
  if (!co) {
    return -EBUSY;
  }
  const rgw::fsio::lock_request q{wait_id, key_of(o),
				  static_cast<rgw::fsio::lock_type>(type), r, {},
				  lock_client_of(o.client, h.incarnation),
				  notify, h.handle};
  rgw::fsio::lock_plan p;
  std::vector<fu2::unique_function<void()>> grants;
  cls_rgw_fsio_lockf_ret ret;
  /* §9 (R3, R6):  a reclaim's candidates come from the record as read:
   * the copy here holds only this gateway's own rows (absent for a file it
   * holds nothing on), never a dead incarnation's.  Its plan has the write
   * read the record again (`conflict`).  `preds`:  the dead incarnations
   * it may reclaim from (reclaim_authority) */
  bc::flat_set<uint64_t> preds;
  std::optional<cls_rgw_fsio_lockf> read;
  /* a reclaim tried again after an error finds the range under its own
   * row here, as strongly held:  the first try applied, its reply lost,
   * and it is reclaimed (R4 round 15, (r1)) */
  auto held_here = [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
    if (!rec) {
      return false;
    }
    const auto [start, len] = q.range.posix_interval();
    for (const auto& [row, ol] : rec->table.owners()) {
      const auto c = rec->table.clients.find(ol.key.row);
      if (row.incarnation != h.incarnation ||
	  ol.key.open_id != q.key.open_id || c == rec->table.clients.end() ||
	  !reclaims(c->second, ol.key, q.client, q.key)) {
	continue;
      }
      auto held = ol.write;
      if (q.type == rgw::fsio::lock_type::READ) {
	held.union_of(ol.read);
      }
      if (held.contains(start, len)) {
	return true;
      }
    }
    return false;
  };
  if (o.reclaim) {
    if (int e = read_lockf(store, head_oid, head_ioc, &read); e < 0) {
      return e;
    }
    bc::flat_set<uint64_t> cands;
    if (read) {
      for (const auto& [row, ol] : read->table.owners()) {
	const auto c = read->table.clients.find(ol.key.row);
	if (c != read->table.clients.end() &&
	    reclaims(c->second, ol.key, q.client, q.key)) {
	  cands.insert(row.incarnation);
	}
      }
    }
    if (int e = reclaim_authority(dpp, cands, &preds);
	e < 0 || preds.empty()) {
      const int r = held_here(read) ? 0 : e < 0 ? e : -ESRCH;
      ldpp_dout_fmt(dpp, 10, "FSIO:  reclaim on {}:  {}", head_oid,
		    r == 0 ? "reclaimed already" : r == -ESRCH ?
		    "nothing of its to reclaim:  -ESRCH" : "not yet");
      return r;
    }
  }
  /* a downgrade:  it gives up part of a write lock its owner holds */
  bool downgrade = false;
  auto plan = [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
    auto lp = rgw::fsio::plan_lock_call(rec, co->waits_of(head_oid), q,
					h.incarnation, &p);
    if (rec && p.changes && !q.key.windows &&
	q.type == rgw::fsio::lock_type::READ) {
      const auto& owners = rec->table.owners();
      const auto [start, len] = q.range.posix_interval();
      if (auto i = owners.find(p.changes->lock_ops.front().owner);
	  i != owners.end()) {
	for (const auto& [ws, wl] : i->second.write) {
	  downgrade |= ws < start + len && start < ws + wl;
	}
      }
    }
    return lp;
  };
  size_t pred_owners = 0, matched = 0;	// the reclaim's, for its log
  std::vector<std::string> seen;
  auto call = [&] { return lock_update(*co,
    dpp,
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      /* §6:  no other gateway's write delegation is here:  the open this
       * lock comes under broke it (fsio_join recalls one, D1b), and while
       * the open stands none is granted.  The record's re-check keeps
       * the state, whatever the order */
      if (preds.empty()) {
	return plan(rec);
      }
      /* §9 (R3, R6, DECISIONS 2026-12-12):  a reclaim rebinds one range:
       * the owner it held through a dead predecessor -- matched by the
       * client's long-form identity or NLM caller name, and the owner --
       * gives up the reclaimed range, which the same write grants under
       * the client's own (review C2);  its other ranges stay its, held
       * until reclaimed or its window ends.  No such owner holds the
       * range:  nothing to reclaim (-ESRCH, librgw's RGW_ERR_NO_GRACE),
       * never a fresh grant */
      auto mine = rec ? rec : std::make_optional<cls_rgw_fsio_lockf>();
      const auto src = mine;
      std::vector<rgw::fsio::lock_row> dead;
      bc::flat_set<uint64_t> gone;
      std::map<uint64_t, bool> live;	// presence's verdict, once each
      auto is_dead = [&](uint64_t inc) {
	auto [i, added] = live.try_emplace(inc, false);
	if (added) {
	  i->second = co->is_live(inc);
	}
	return !i->second;
      };
      pred_owners = matched = 0;
      seen.clear();
      for (const auto& [row, ol] : src->table.owners()) {
	seen.push_back(fmt::format("{}.{}(client {}.{}):{}", row.incarnation,
				   row.n, ol.key.row.incarnation, ol.key.row.n,
				   preds.contains(row.incarnation) ?
				   (is_dead(row.incarnation) ? "dead" : "live") :
				   "-"));
	if (!preds.contains(row.incarnation) || !is_dead(row.incarnation)) {
	  continue;
	}
	++pred_owners;
	const auto c = src->table.clients.find(ol.key.row);
	if (c != src->table.clients.end() &&
	    reclaims(c->second, ol.key, q.client, q.key)) {
	  dead.push_back(row);
	  gone.insert(row.incarnation);
	}
      }
      matched = dead.size();
      /* the matched owners holding the whole range */
      const auto [start, len] = q.range.posix_interval();
      std::vector<rgw::fsio::lock_row> holding;
      for (const auto& row : dead) {
	const auto& ol = src->table.owners().at(row);
	auto held = ol.read;
	held.union_of(ol.write);
	if (held.contains(start, len)) {
	  holding.push_back(row);
	}
      }
      if (holding.empty()) {
	p = {};
	p.result = held_here(src) ? 0 : -ESRCH;
	rgw::fsio::LockPlanned none;
	none.conflict = true;		// read before concluding so
	return none;
      }
      for (const auto& row : holding) {
	(void)mine->table.posix_unlock(row, q.range);
      }
      mine->table.drop_unused();
      auto lp = rgw::fsio::plan_lock_call(mine, co->waits_of(head_oid), q,
					  h.incarnation, &p);
      /* §5 (R6):  this gateway's requests queued behind the dead owners
       * re-checked against the table as the rebind leaves it:  granted,
       * or their blockers renewed to name what holds them now -- else a
       * release of the reclaimed range wakes none of them */
      if (lp.delta && p.changes) {
	auto after = mine->table;
	if (cls_rgw_fsio_lockf_delta{*p.changes}.apply_to(after) == 0) {
	  if (!p.waits) {
	    p.waits = co->waits_of(head_oid);
	  }
	  const auto before = p.woken.size();
	  for (const auto& row : holding) {
	    rgw::fsio::wake_into(after, *p.changes, *p.waits, row, p.woken);
	  }
	  lp.delta = cls_rgw_fsio_lockf_delta{*p.changes};
	  lp.waits = &*p.waits;
	  if (p.woken.size() > before) {
	    lp.refusal_answers = false;
	  }
	}
      }
      if (lp.delta) {
	std::vector<rgw::fsio::lock_op> unlocks;
	for (const auto& row : holding) {
	  unlocks.push_back({rgw::fsio::lock_op::UNLOCK, row,
			     rgw::fsio::lock_type::READ, q.range});
	}
	lp.delta->lock_ops.insert(lp.delta->lock_ops.begin(), unlocks.begin(),
				  unlocks.end());
	lp.expired = gone;
      }
      lp.conflict = true;
      return lp;
    }, false, &ret,
    [&](int e) {
      if (e < 0) {
	return;
      }
      if (p.result == -EINPROGRESS) {
	co->add_waiter(wait_id, std::move(granted));
      }
      grants = co->take_granted(head_oid, p);
    }); };
  int rr = call();
  /* a reclaim whose write failed, applied or not, is planned again from the
   * record before it is answered:  ganesha ends a failed LOCK's new lock
   * state, whose close would release what the write took, and the client's
   * next try comes under another open */
  if (o.reclaim && rr < 0 && rr != -EAGAIN && rr != -EBUSY && rr != -ESTALE) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  reclaim on {}:  its write returned {}:  "
		  "once more, from the record", head_oid, cpp_strerror(-rr));
    rr = call();
  }
  /* a downgrade whose write failed, applied or not, is never answered with
   * the failure:  its client would go on relying on a write lock another's
   * read may have followed.  Once more, from the record;  then -EBUSY, and
   * the client asks again.  The class's own answers applied nothing */
  auto unknown = [](int r) {
    return r < 0 && r != -EAGAIN && r != -EBUSY && r != -ENOENT &&
      r != -ENOLCK && r != -EINVAL && r != -EPERM && r != -EEXIST &&
      r != -ESTALE;			// fenced (B6)
  };
  if (downgrade && unknown(rr)) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  downgrade on {}:  its write returned {}:  "
		  "once more, from the record", head_oid, cpp_strerror(-rr));
    rr = call();
    if (unknown(rr)) {
      rr = -EBUSY;
    }
  }
  if (conflict && rr == -EAGAIN && ret.conflict) {
    *conflict = *ret.conflict;		// the class's refusal's
  } else if (conflict && p.conflict) {
    *conflict = *p.conflict;
  }
  for (auto& g : grants) {
    g();
  }
  if (o.reclaim) {
    ldpp_dout_fmt(dpp, 16, "FSIO:  reclaim on {}:  predecessors {}, their "
		  "owners {} (dead), matched {}, record read {}, owners [{}]:  "
		  "{}", head_oid, fmt::join(preds, ","), pred_owners, matched,
		  read.has_value(), fmt::join(seen, " "), rr < 0 ? rr : p.result);
  }
  if (rr == 0 && p.result == 0 && o.mandatory) {
    if (int e = confirm_mandatory(dpp, &ret); e < 0) {
      (void)remove_lock(dpp, o, rgw::fsio::lock_op::RETRACT, type, r);
      return e;
    }
  }
  ldpp_dout_fmt(dpp, 10, "FSIO:  lock {} [{}, {}) for open {} on {}:  {}",
		type, r.offset,
		r.to_eof ? std::string("eof") : fmt::format("+{}", r.length),
		o.open_id, head_oid, rr < 0 ? rr : p.result);
  return rr < 0 ? rr : p.result;
}

std::optional<uint32_t> RadosFSIOObject::io_admit(uint64_t open_id,
						  uint8_t access,
						  uint64_t ofs,
						  uint64_t length)
{
  if (!mandatory) {
    return 0;
  }
  return mandatory->admit(h.incarnation, open_id,
			  static_cast<rgw::fsio::lock_type>(access), ofs,
			  length);
}

void RadosFSIOObject::io_release(uint32_t admitted)
{
  if (mandatory) {
    mandatory->release(admitted);
  }
}

int RadosFSIOObject::confirm_mandatory(const DoutPrefixProvider* dpp,
				       const cls_rgw_fsio_lockf_ret* ret)
{
  auto* rados = store->getRados();
  /* this process's I/O, as another gateway's */
  auto own = std::make_shared<std::promise<int>>();
  auto done = own->get_future();
  mandatory->confirm([own](int r) { own->set_value(r); });
  if (done.wait_for(std::chrono::seconds(5)) != std::future_status::ready ||
      done.get() < 0) {
    return -EBUSY;
  }
  /* who has it open as the lock was written -- an open since then found
   * the lock record, and read it:  the write's reply's list;  too large for
   * the reply, or a resend's reply (answered already applied, before the
   * class lists them), read.  The read follows the write and needs no
   * atomicity with it (§6.2):  every open of the write's time that remains
   * is in it;  one closed since does no more I/O on that open;  one opened
   * since read the lock record before any I/O, and confirms needlessly;  a
   * takeover since, having removed a dead writer's open, shows in the same
   * read's header (`finalizing`) */
  rgw::fsio::lock_map<uint64_t, uint8_t> who;
  /* a fenced finalize under way has removed its dead writers' opens, and
   * their late writes land until it has fenced every chunk (§3.7) */
  bool finalizing = false;
  if (ret && !ret->opens_overflow && !ret->already_applied &&
      !rados->fsio_lock_coordinator->inject_opens_unlisted.exchange(false)) {
    who = ret->opens;
    finalizing = ret->finalizing;
  } else {
    boost::container::flat_map<std::string, ceph::buffer::list> attrs;
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				  neorados::ReadOp{}.get_xattrs(&attrs), nullptr,
				  ceph::async::use_blocked[ec]);
    if (ec) {
      return -EBUSY;
    }
    static const std::string opens = "user.rgw.fsio.m.";
    for (const auto& [k, v] : attrs) {
      if (k == "user.rgw.fsio.hdr") {
	cls_rgw_fsio_hdr hdr;
	try {
	  auto it = v.cbegin();
	  decode(hdr, it);
	} catch (const ceph::buffer::error&) {
	  return -EBUSY;
	}
	finalizing = !hdr.fenced_finalizes.empty();
	continue;
      }
      if (!k.starts_with(opens)) {
	continue;
      }
      const auto inc = std::stoull(k.substr(opens.size()), nullptr, 16);
      if (inc == h.incarnation) {
	continue;
      }
      cls_rgw_fsio_opens o;
      try {
	auto it = v.cbegin();
	decode(o, it);
      } catch (const ceph::buffer::error&) {
	return -EBUSY;
      }
      uint8_t bits = 0;
      for (const auto& [hdl, ho] : o.handles) {
	for (const auto& [id, c] : ho.chunk_sets) {
	  bits |= (c.readers ? cls_rgw_fsio_lockf_ret::OPEN_READER : 0) |
	    (c.writers ? cls_rgw_fsio_lockf_ret::OPEN_WRITER : 0);
	}
      }
      if (bits) {
	who[inc] = bits;
      }
    }
  }
  if (finalizing) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  a dead writer of {} is being taken over, "
		  "its chunks not yet fenced:  a mandatory lock not confirmed",
		  head_oid);
    return -EBUSY;
  }
  for (const auto& [inc, bits] : who) {
    if (rados->fsio_send_mandatory(dpp, head_oid, inc) == 0) {
      continue;
    }
    /* a writer's late writes end only when it is taken over, its chunks
     * fenced and its open removed;  a dead reader changes nothing */
    if ((bits & cls_rgw_fsio_lockf_ret::OPEN_WRITER) ||
	rados->fsio_lock_coordinator->is_live(inc)) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  incarnation {} has {} open and did not "
		    "confirm its mandatory locks", inc, head_oid);
      return -EBUSY;
    }
  }
  return 0;
}

int RadosFSIOObject::unlock(const DoutPrefixProvider* dpp, const LockOwner& o,
			    const rgw::fsio::lock_range& r)
{
  return remove_lock(dpp, o, rgw::fsio::lock_op::UNLOCK, 0, r);
}

int RadosFSIOObject::remove_lock(const DoutPrefixProvider* dpp,
				 const LockOwner& o, uint8_t op, uint8_t type,
				 const rgw::fsio::lock_range& r)
{
  auto co = store->getRados()->fsio_lock_coordinator;
  if (!co) {
    return -EBUSY;
  }
  const auto c = lock_client_of(o.client, h.incarnation);
  rgw::fsio::lock_plan p;
  std::vector<fu2::unique_function<void()>> grants;
  const int rr = lock_update(*co,
    dpp,
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      auto plan = [&](lock_table t) {
	return op == rgw::fsio::lock_op::RETRACT ?
	  rgw::fsio::plan_retract(std::move(t), co->waits_of(head_oid), c,
				  key_of(o),
				  static_cast<rgw::fsio::lock_type>(type), r) :
	  rgw::fsio::plan_unlock(std::move(t), co->waits_of(head_oid), c,
				 key_of(o), r);
      };
      p = plan(rec ? rec->table : lock_table{});
      /* (k1), R4 (w1):  nothing to remove only because a failed release
       * kept, carried first in this write, removes it:  done */
      if (p.result == -ENOENT) {
	if (auto u = co->unkept_of(head_oid); u && plan(*u).result == 0) {
	  p = rgw::fsio::lock_plan{};
	}
      }
      return rgw::fsio::planned(p);
    }, true, nullptr,
    [&](int e) {
      if (e == 0) {
	grants = co->take_granted(head_oid, p);
      }
    });
  for (auto& g : grants) {
    g();
  }
  return rr < 0 ? rr : p.result;
}

int RadosFSIOObject::lock_test(const DoutPrefixProvider* dpp,
			       const LockOwner& o, uint8_t type,
			       const rgw::fsio::lock_range& r,
			       rgw::fsio::lock_conflict* conflict)
{
  /* §7.2:  from a read of the record, no coordinator needed */
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{head_oid}, head_ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl), nullptr,
    ceph::async::use_blocked[ec]);
  lock_table tab;
  if (!ec) {
    cls_rgw_fsio_lockf l;
    try {
      auto it = bl.cbegin();
      decode(l, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    tab = std::move(l.table);
  } else if (ec != sys::errc::no_such_file_or_directory &&
	     ec != sys::errc::no_message_available) {
    return ceph::from_error_code(ec);
  }
  /* plan_lock()'s answer, with no id to queue and nothing written */
  const auto p = rgw::fsio::plan_lock(
    std::move(tab), {}, {0, key_of(o), static_cast<rgw::fsio::lock_type>(type),
			 r, {}, lock_client_of(o.client, h.incarnation)});
  if (conflict && p.conflict) {
    *conflict = *p.conflict;
  }
  return p.result;
}

int RadosFSIOObject::lock_cancel(const DoutPrefixProvider* dpp,
				 uint64_t wait_id)
{
  auto co = store->getRados()->fsio_lock_coordinator;
  if (!co) {
    return -ENOENT;
  }
  int result = -ENOENT;
  (void)lock_update(*co,
    dpp,
    [&](const std::optional<cls_rgw_fsio_lockf>&) {
      return rgw::fsio::LockPlanned{};
    }, false, nullptr,
    [&](int) {
      auto w = co->waits_of(head_oid);
      if (w.cancel(wait_id)) {
	co->set_waits(head_oid, std::move(w));
	co->erase_waiter(wait_id);
	result = 0;
      }
    });
  return result;
}

int RadosFSIOObject::lock_release(const DoutPrefixProvider* dpp,
				  uint64_t open_id)
{
  auto co = store->getRados()->fsio_lock_coordinator;
  if (!co) {
    return 0;
  }
  rgw::fsio::lock_plan p;
  std::vector<fu2::unique_function<void()>> grants;
  const int rr = lock_update(*co,
    dpp,
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      p = rgw::fsio::plan_release(rec ? rec->table : lock_table{},
				  co->waits_of(head_oid), h.incarnation,
				  open_id);
      return rgw::fsio::planned(p);
    }, true, nullptr,
    [&](int e) {
      if (e == 0) {
	grants = co->take_granted(head_oid, p);
      }
    });
  for (auto& g : grants) {
    g();
  }
  return rr;
}

void RadosFSIOObject::set_expiring(uint64_t t, bool live, bool graced,
				   uint64_t last_handle)
{
  expiring = true;
  target = t;
  target_live = live;
  target_graced = graced;
  target_last = last_handle;
  /* never opened:  the prefix open() sets for the calls that take no dpp
   * (preadv(), through the publish's ETag read;  instance_obj()) */
  ndp.emplace(store->ctx(), dout_subsys);
}

int RadosFSIOObject::judge(const DoutPrefixProvider* dpp,
			   cls_rgw_fsio_hdr* hdr)
{
  spared = false;
  judged.reset();
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{head_oid}, head_ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.hdr", &bl, nullptr), nullptr,
    ceph::async::use_blocked[ec]);
  if (ec) {
    /* no header, no publishing record:  nothing spared */
    return ceph::from_error_code(ec);
  }
  cls_rgw_fsio_hdr d;
  try {
    auto it = bl.cbegin();
    decode(d, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  if (expiring && !target_live &&
      !(target == h.incarnation ? target_graced : target_window_over)) {
    spared = std::any_of(
      d.chunk_sets.begin(), d.chunk_sets.end(), [this](const auto& c) {
	return c.state == cls_rgw_fsio_cs_state::PUBLISHING && c.publishing &&
	  of_target(c.publishing->publisher) &&
	  !c.publishing->instance.empty();
      });
    judged = std::move(bl);
  }
  if (hdr) {
    *hdr = std::move(d);
  }
  return 0;
}

void RadosFSIOObject::guard_judged(neorados::WriteOp& op) const
{
  if (judged) {
    op.cmpxattr("user.rgw.fsio.hdr", neorados::cmp_op::eq, *judged);
  }
}

int RadosFSIOObject::expire_own_head(const DoutPrefixProvider* dpp,
				     bool* cleared)
{
  *cleared = true;
  /* recovery core 1.1:  another incarnation only presumed dead is left
   * alone, its opens, constructions, shadows and lock rows, until it is
   * declared dead, when it is fenced to its last handle and cleared (1.6,
   * P7) */
  if (target != h.incarnation && !target_declared) {
    *cleared = false;
    return 0;
  }
  if (int r = judge(dpp); r < 0 && r != -ENOENT && r != -ENODATA) {
    return r;
  }
  cls_rgw_fsio_expire_op in;
  in.caller = h;
  in.expired = gone();
  cls_rgw_fsio_expire_ret ret;
  neorados::WriteOp op;
  guard_judged(op);
  op.exec(neorados::cls::rgw_fsio::expire(in, &ret));
  if (int r = exec_head(head_oid, head_ioc, std::move(op)); r == -ENOENT) {
    return 0;				// the head gone, the state with it
  } else if (r == -ECANCELED) {
    *cleared = false;			// the header moved:  a later pass's
    return 0;
  } else if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_expire of incarnation {} on "
		  "{}:  {}", target, head_oid, cpp_strerror(-r));
    return r;
  }
  cls_rgw_fsio_hdr hdr;
  if (int r = judge(dpp, &hdr); r == 0) {
    for (const auto& c : hdr.chunk_sets) {
      if (c.drained) {
	if (int d = drain(dpp, c.id); d < 0) {
	  return d;
	}
      }
    }
    /* step 5:  a ready shadow, or one its incarnation was publishing (taken
     * over by the expire above):  the fenced finalize, which rechecks that
     * every writer is this incarnation's;  a finalize under way, resumed.
     * Another incarnation's ready shadow waits until that incarnation is
     * declared dead (FSIO invariant 18);  a publish under way is finished
     * at once */
    const bool publish_ready = target == h.incarnation || target_declared;
    std::vector<cls_rgw_fsio_id> candidates;
    for (const auto& c : hdr.chunk_sets) {
      if ((c.state == cls_rgw_fsio_cs_state::READY && publish_ready) ||
	  (c.state == cls_rgw_fsio_cs_state::PUBLISHING && c.publishing &&
	   passes(c.publishing->publisher))) {
	candidates.push_back(c.id);
      }
    }
    for (const auto& ff : hdr.fenced_finalizes) {
      if (std::find(candidates.begin(), candidates.end(), ff.from) ==
	  candidates.end()) {
	candidates.push_back(ff.from);
      }
    }
    for (const auto& from : candidates) {
      /* the header's by id:  cls_rgw_fsio_hdr::find() is the core's */
      const cls_rgw_fsio_chunk_set* e = nullptr;
      for (const auto& c : hdr.chunk_sets) {
	if (c.id == from) {
	  e = &c;
	}
      }
      const bool finalizing = std::any_of(
	hdr.fenced_finalizes.begin(), hdr.fenced_finalizes.end(),
	[&](const cls_rgw_fsio_fenced_finalize& ff) { return ff.from == from; });
      const bool claimed = e && e->state == cls_rgw_fsio_cs_state::PUBLISHING &&
	e->publishing && !e->publishing->instance.empty() && !finalizing;
      if (int f = claimed ? resolve_own(dpp, from) : finalize_own(dpp, from);
	  f < 0) {
	return f;
      }
    }
    /* steps 3-4:  the constructions it abandoned, once its grace has
     * elapsed (§3.8:  before it a resent join may still land);  then its
     * writers bound to them, now bound to no shadow, expire too */
    cls_rgw_fsio_hdr h2;
    bool abandoned = false;
    if (!target_graced) {
      *cleared = false;
    } else if (int r = read_header(dpp, &h2); r == 0) {
      for (const auto& c : h2.chunk_sets) {
	if (c.state == cls_rgw_fsio_cs_state::CONSTRUCTING && c.shadow &&
	    of_target(c.shadow->constructor)) {
	  if (int a = abandon_own(dpp, c.id, c.shadow->extent, c.shadow->base);
	      a < 0) {
	    return a;
	  }
	  abandoned = true;
	}
      }
    }
    if (abandoned) {
      neorados::WriteOp again;
      again.exec(neorados::cls::rgw_fsio::expire(in, nullptr));
      if (int r = exec_head(head_oid, head_ioc, std::move(again));
	  r < 0 && r != -ENOENT) {
	return r;
      }
    }
  } else if (r != -ENOENT && r != -ENODATA) {
    return r;
  }
  /* step 10 with R (DECISIONS 2026-12-11, 2026-12-12):  another
   * incarnation's lock state, at its takeover:  its waiting listing goes,
   * and what no client can reclaim;  the rest stays, held for reclaim or a
   * window's end (DECISIONS 2026-12-28, "SMB now"), and past it goes too,
   * the head met with no hint leading there included ((43a-3),
   * 2026-12-28).  Its own pass (a
   * lapse) is R4's.  Every pass until its hint goes, so a zombie's late lock
   * write is undone too */
  if (target != h.incarnation) {
    if (int r = drop_dead_locks(dpp, target_window_over); r < 0) {
      return r;
    }
  }
  /* step 6 waits for grace (H2):  a late call may still land;  another
   * incarnation's, for its window's end (recovery core 1.6, P8) */
  if (!target_graced ||
      (target != h.incarnation && !target_window_over)) {
    *cleared = false;
    return 0;
  }
  cls_rgw_fsio_drop_seqs_op dop;
  dop.incarnation = target;
  dop.last_handle = target_last;
  neorados::WriteOp dw;
  dw.exec(neorados::cls::rgw_fsio::drop_seqs(dop));
  if (int r = exec_head(head_oid, head_ioc, std::move(dw));
      r < 0 && r != -ENOENT) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_drop_seqs of incarnation {} "
		  "on {}:  {}", target, head_oid, cpp_strerror(-r));
    return r;
  }
  if (target_window_over && target != h.incarnation) {
    if (int r = end_held(dpp); r < 0) {
      return r;
    }
  }
  /* its opens record gone with its last count, and no shadow left that
   * its incarnation publishes or finalizes (a versioned one:  increment
   * 3b) */
  ceph::buffer::list bl;
  neorados::ReadOp rop;
  rop.get_xattr(fmt::format("user.rgw.fsio.m.{:016x}", target), &bl,
		nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				std::move(rop), nullptr,
				ceph::async::use_blocked[ec]);
  *cleared = !!ec;			// ENODATA, or the head gone
  /* and no lock rows of its left:  the hint leads whatever ends their
   * window to this head */
  if (*cleared) {
    rgw::fsio::lock_table t;
    if (int r = lock_record(dpp, &t); r < 0) {
      return r;
    }
    *cleared = std::none_of(t.clients.begin(), t.clients.end(),
			    [this](const auto& c) {
			      return c.first.incarnation == target;
			    });
  }
  if (*cleared && read_header(dpp, &hdr) == 0) {
    for (const auto& c : hdr.chunk_sets) {
      if (c.state == cls_rgw_fsio_cs_state::PUBLISHING && c.publishing &&
	  passes(c.publishing->publisher)) {
	*cleared = false;
      }
    }
  }
  return 0;
}

int RadosFSIOObject::lock_record(const DoutPrefixProvider* dpp,
				 rgw::fsio::lock_table* t)
{
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{head_oid}, head_ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl), nullptr,
    ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory ||
      ec == sys::errc::no_message_available) {
    *t = {};
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  cls_rgw_fsio_lockf l;
  try {
    auto it = bl.cbegin();
    decode(l, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  *t = std::move(l.table);
  return 0;
}

int RadosFSIOObject::reclaim_authority(const DoutPrefixProvider* dpp,
				       const bc::flat_set<uint64_t>& cands,
				       bc::flat_set<uint64_t>* auth)
{
  auto* rados = store->getRados();
  const auto preds = rados->fsio_preds();
  auto co = rados->fsio_lock_coordinator;
  for (const auto inc : cands) {
    if (inc == h.incarnation) {
      continue;
    }
    /* its watch not yet lapsed:  reclaimed again later, never a conflict,
     * which ends a client's reclaim (DECISIONS 2026-12-12) */
    if (co && co->is_live(inc)) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  reclaim on {}:  incarnation {} still "
		    "listed:  -EBUSY", head_oid, inc);
      return -EBUSY;
    }
    if (preds.contains(inc)) {
      auth->insert(inc);		// this gateway's predecessor (R3)
      continue;
    }
    std::optional<cls_rgw_fsio_window> w;
    const int r = rados->fsio_window(dpp, inc, &w);
    if (r == -ENOENT) {
      continue;				// ended:  nothing of it reclaimed
    }
    if (r == 0 && !w) {
      /* its rows here, no window yet:  it opens once the incarnation's
       * grace has passed (R6) */
      ldpp_dout_fmt(dpp, 1, "FSIO:  reclaim on {}:  incarnation {}'s reclaim "
		    "window not yet open:  -EBUSY", head_oid, inc);
      return -EBUSY;
    }
    if (r < 0) {
      return r;
    }
    if (w->state == cls_rgw_fsio_window_state::OPEN ||
	(w->state == cls_rgw_fsio_window_state::SUCCEEDED &&
	 w->runner == h.incarnation)) {
      auth->insert(inc);
    }
    /* ENDED, or its successor's elsewhere:  nothing of it reclaimed here */
  }
  return 0;
}

int RadosFSIOObject::reclaim_hold(const DoutPrefixProvider* dpp, bool removal)
{
  std::optional<cls_rgw_fsio_lockf> rec;
  if (int r = read_lockf(store, head_oid, head_ioc, &rec); r < 0) {
    return r == -ENOENT ? 0 : r;
  }
  if (!rec) {
    return 0;
  }
  auto* rados = store->getRados();
  auto co = rados->fsio_lock_coordinator;
  bc::flat_set<uint64_t> incs;
  for (const auto& [row, c] : rec->table.clients) {
    if (row.incarnation != h.incarnation && rgw::fsio::can_reclaim(c)) {
      incs.insert(row.incarnation);
    }
  }
  for (const auto inc : incs) {
    if (!co || co->is_live(inc)) {
      continue;			// a live gateway's:  as ever
    }
    std::optional<cls_rgw_fsio_window> w;
    const int r = rados->fsio_window(dpp, inc, &w);
    if (r == 0 &&
	(!w || w->state != cls_rgw_fsio_window_state::ENDED)) {
      ldpp_dout_fmt(dpp, 10, "FSIO:  {} holds incarnation {}'s lock state, "
		    "its reclaim window not ended:  -EBUSY", head_oid, inc);
      return -EBUSY;
    }
  }
  if (removal && recall_conflicting(dpp, rec->table, true)) {
    ldpp_dout_fmt(dpp, 10, "FSIO:  removal of {}:  another gateway's "
		  "delegation recalled:  -EAGAIN", head_oid);
    return -EAGAIN;
  }
  return 0;
}

namespace {
/* inflight/fsio-rename.md:  the hold's own call on the head */
cls_rgw_fsio_replace_op hold_op(cls_rgw_fsio::replace_mode mode,
				const cls_rgw_fsio_handle& h,
				const std::string& marker)
{
  cls_rgw_fsio_replace_op in;
  in.mode = static_cast<uint8_t>(mode);
  in.caller = h;
  in.marker = marker;
  return in;
}
} // anonymous namespace

int RadosFSIOObject::rename_hold(const DoutPrefixProvider* dpp)
{
  /* P-3.1:  listed first, so a dead renamer's hold is found */
  if (int r = open_hint(dpp, true, false); r < 0) {
    return r;
  }
  rename_hinted = true;
  auto drop_hint = [&] {
    if (open_hint(dpp, false, false) == 0) {
      rename_hinted = false;
    }
  };
  /* P-3.2:  its own key, as each pass reads it:  declared dead, it takes
   * no hold, which nothing would then release */
  std::optional<cls_rgw_fsio_window> w;
  if (int r = store->getRados()->fsio_window(dpp, h.incarnation, &w); r < 0) {
    drop_hint();
    return r == -ENOENT ? -EAGAIN : r;
  }
  /* P-3.3, design 6.3 step 1:  BUSY while a writer is there, retried as a
   * join waits, then EPERM */
  const auto wait = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_join_wait");
  const auto until = ceph::mono_clock::now() + wait;
  bool looked = false;			// at whose hold refuses this one
  auto backoff = std::chrono::milliseconds(50);
  for (;;) {
    cls_rgw_fsio_replace_ret ret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::replace_head(
      hold_op(cls_rgw_fsio::replace_mode::RENAME_HOLD, h, info.bucket.marker),
      &ret));
    int r = exec_head(head_oid, head_ioc, std::move(op));
    if (r == -CLS_RGW_ERR_FSIO_BUSY && !std::exchange(looked, true) &&
	clear_dead_hold(dpp, store, info, key.name, head_oid, head_ioc)) {
      continue;
    }
    const auto now = ceph::mono_clock::now();
    if (r == -CLS_RGW_ERR_FSIO_BUSY && now < until) {
      std::this_thread::sleep_for(std::min<ceph::timespan>(backoff,
							   until - now));
      backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
      continue;
    }
    if (r == -CLS_RGW_ERR_FSIO_BUSY) {
      r = -EPERM;
    } else if (r == -CLS_RGW_ERR_FSIO_DELEGATED) {
      recall_conflicting(dpp, true);	// granted since reclaim_hold() looked
      r = -EAGAIN;
    }
    if (r < 0) {
      drop_hint();
      return r;
    }
    rename_held = true;
    return 0;
  }
}

int RadosFSIOObject::rename_release(const DoutPrefixProvider* dpp)
{
  /* P-3.6:  retried;  the hint stays until it succeeds, so that if this
   * gateway dies first the expirer releases the hold (P-3.7) */
  if (rename_held) {
    int r = 0;
    auto backoff = std::chrono::milliseconds(50);
    for (int t = 0; t < 5; ++t) {
      cls_rgw_fsio_replace_ret ret;
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::replace_head(
	hold_op(cls_rgw_fsio::replace_mode::RELEASE_HOLD, h,
		info.bucket.marker), &ret));
      r = exec_head(head_oid, head_ioc, std::move(op));
      if (r == 0 || r == -ENOENT) {	// ENOENT:  the head gone with it
	break;
      }
      std::this_thread::sleep_for(backoff);
      backoff *= 2;
    }
    if (r < 0 && r != -ENOENT) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  releasing the rename hold of "
		    "{}.{} on {}:  {}", h.incarnation, h.handle, head_oid,
		    cpp_strerror(-r));
      return r;
    }
    rename_held = false;
  }
  if (rename_hinted) {
    if (int r = open_hint(dpp, false, false); r < 0) {
      return r;
    }
    rename_hinted = false;
  }
  return 0;
}

void RadosFSIOObject::rename_unlink(FSIORenameUnlink* u) const
{
  u->incarnation = h.incarnation;
  u->handle = h.handle;
}

namespace {

/* the incarnations `t` has a delegation of client `want`'s at that proves an
 * open of its:  one to read proves none to write (locking design §9, (C1)) */
bc::flat_set<uint64_t> delegated_at(const rgw::fsio::lock_table& t,
				    const rgw::fsio::lock_client& want,
				    bool writer)
{
  bc::flat_set<uint64_t> at;
  for (const auto& d : t.delegs) {
    const auto c = t.clients.find(d.row);
    if (c != t.clients.end() && reclaims(c->second, {}, want, {}) &&
	(!writer || d.type == rgw::fsio::lock_deleg::WRITE)) {
      at.insert(d.row.incarnation);
    }
  }
  return at;
}

} // anonymous namespace

int RadosFSIOObject::reclaim_open(const DoutPrefixProvider* dpp,
				  const LockClient& client,
				  const std::string& owner, bool writer,
				  bc::flat_map<uint64_t, uint64_t>* from,
				  bc::flat_set<uint64_t>* recorded,
				  bool* delegated)
{
  *delegated = false;
  auto* rados = store->getRados();
  auto co = rados->fsio_lock_coordinator;
  if (!co || client.client_owner.empty()) {
    return co ? -ESRCH : -EBUSY;
  }
  const auto want = lock_client_of(client, h.incarnation);
  /* the incarnations its open may be recorded at
   * (RGWRados::fsio_reclaim_candidates) */
  bc::flat_set<uint64_t> cands;
  if (int r = rados->fsio_reclaim_candidates(dpp, &cands); r < 0) {
    return r;
  }
  /* which hold its CLIENT_OPEN hint on this head (B′) */
  const auto shard = hint_shard(dpp, head_oid);
  boost::container::flat_set<std::string> keys;
  std::map<std::string, uint64_t> inc_of;
  for (const auto i : cands) {
    auto k = cls_rgw_fsio_client_open_key(i, head_oid, client.client_owner,
					  owner);
    inc_of[k] = i;
    keys.insert(std::move(k));
  }
  bc::flat_set<uint64_t> held;
  if (!keys.empty()) {
    boost::container::flat_map<std::string, ceph::buffer::list> vals;
    neorados::ReadOp op;
    op.get_omap_vals_by_keys(keys, &vals);
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{shard},
				  rados->fsio_state_index_ioc(), std::move(op),
				  nullptr, ceph::async::use_blocked[ec]);
    if (ec && ec != sys::errc::no_such_file_or_directory) {
      return ceph::from_error_code(ec);
    }
    for (const auto& [k, v] : vals) {
      held.insert(inc_of[k]);
    }
  }
  /* its open-owner's denies held by a dead incarnation, and the handles
   * each has open here, read before reclaim_authority() finds it dead */
  std::optional<cls_rgw_fsio_lockf> read;	// as lock()'s reclaim
  bc::flat_map<uint64_t, cls_rgw_fsio_opens> opens;
  if (int r = read_lockf(store, head_oid, head_ioc, &read, &opens); r < 0) {
    return r;
  }
  auto its = [&](const cls_rgw_fsio_lockf& rec,
		 const rgw::fsio::lock_deny& n) {
    if (n.incarnation() == h.incarnation || n.owner != owner) {
      return false;
    }
    const auto c = rec.table.clients.find(n.row);
    return c != rec.table.clients.end() &&
      reclaims(c->second, {}, want, {});
  };
  bc::flat_set<uint64_t> denied;
  if (read) {
    for (const auto& n : read->table.denies) {
      if (its(*read, n)) {
	denied.insert(n.incarnation());
      }
    }
  }
  bc::flat_set<uint64_t> all = held;
  all.insert(denied.begin(), denied.end());
  bc::flat_set<uint64_t> auth;
  if (int r = reclaim_authority(dpp, all, &auth); r < 0) {
    return r;
  }
  /* its recorded open:  its hint, retired once the open is made
   * (retire_client_open), so a reclaim retried after -EAGAIN finds it */
  bc::flat_set<uint64_t> rec;
  for (const auto i : auth) {
    if (held.contains(i)) {
      rec.insert(i);
    }
  }
  bool found = !rec.empty();
  /* its denies, rebound:  gone, the window ended */
  size_t removed = 0;
  int r = 0;
  if (std::any_of(auth.begin(), auth.end(),
		  [&](uint64_t i) { return denied.contains(i); })) {
    r = lock_update(*co,
      dpp,
      [&](const std::optional<cls_rgw_fsio_lockf>& now) {
	auto p = rgw::fsio::plan_deny_rebind(
	  now, [&](const cls_rgw_fsio_lockf& rec,
		   const rgw::fsio::lock_deny& n) {
	    return its(rec, n) && auth.contains(n.incarnation());
	  });
	removed = p.delta ? p.delta->remove_denies.size() : 0;
	return p;
      });	/* not a release:  failed, it is not kept, and the client's
		 * retry finds the deny still there to rebind */
    if (r == -ESTALE) {
      r = -ESRCH;		// the window ended meanwhile
    } else if (r == 0 && removed) {
      found = true;
    }
  }
  ldpp_dout_fmt(dpp, 16, "FSIO:  open reclaim on {}:  recorded at {}, denies "
		"at {}, authorized {}, denies removed {}:  {}", head_oid,
		fmt::join(held, ","), fmt::join(denied, ","),
		fmt::join(auth, ","), removed, r < 0 ? r : found ? 0 : -ESRCH);
  if (r < 0) {
    return r;
  }
  if (!found && read) {
    /* (C1):  the client closed the file, or opened it by itself under its
     * delegation:  that is the record, moved here already by an earlier
     * reclaim or not yet */
    auto at = delegated_at(read->table, want, writer);
    if (at.erase(h.incarnation)) {
      *delegated = true;
    } else if (!at.empty()) {
      bc::flat_set<uint64_t> its_auth;
      if (int e = reclaim_authority(dpp, at, &its_auth); e < 0) {
	return e;
      }
      *delegated = !its_auth.empty();
      auth.insert(its_auth.begin(), its_auth.end());
    }
    found = *delegated;
    ldpp_dout_fmt(dpp, 16, "FSIO:  open reclaim on {}:  {} by its client's "
		  "delegation", head_oid, found ? "proved" : "not proved");
  }
  if (!found) {
    return -ESRCH;
  }
  from->clear();
  for (const auto i : auth) {
    const auto o = opens.find(i);
    (*from)[i] = o == opens.end() || o->second.handles.empty() ? 0 :
      o->second.handles.rbegin()->first;
  }
  *recorded = std::move(rec);
  return 0;
}

int RadosFSIOObject::drop_dead_locks(const DoutPrefixProvider* dpp, bool all)
{
  const uint64_t dead = target;
  /* the takeover's removals, as planned from a record:  none, nothing to
   * write */
  auto plan = [dead, all](const std::optional<cls_rgw_fsio_lockf>& rec) {
    rgw::fsio::LockPlanned p;
    if (!rec) {
      return p;
    }
    cls_rgw_fsio_lockf_delta d;
    /* what a client can reclaim is held for it until its window's end;  a
     * client's row takes its locks, denies and delegations with it */
    for (const auto& dg : rec->table.delegs) {
      if (all && dg.row.incarnation == dead) {
	d.remove_delegs.push_back(dg);
      }
    }
    for (const auto& [row, c] : rec->table.clients) {
      if (row.incarnation == dead &&
	  (all || !rgw::fsio::can_reclaim(c))) {
	d.remove_clients.push_back(row);
      }
    }
    if (d.remove_delegs.empty() && d.remove_clients.empty() &&
	!rec->waiting.contains(dead)) {
      return p;
    }
    p.delta = std::move(d);
    p.expired = {dead};
    return p;
  };
  return remove_dead(dpp, plan, fmt::format(
    "incarnation {}'s rows{}", dead, all ? " (all)" : ""));
}

int RadosFSIOObject::end_held(const DoutPrefixProvider* dpp)
{
  cls_rgw_fsio_expire_op in;
  in.caller = h;
  in.expired.add(target);
  in.end = true;
  cls_rgw_fsio_expire_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::expire(in, &ret));
  if (int r = exec_head(head_oid, head_ioc, std::move(op));
      r < 0 && r != -ENOENT) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  incarnation {}'s held access on {}:  {}",
		  target, head_oid, cpp_strerror(-r));
    return r;
  }
  return 0;
}

/* the record to plan a removal from.  A pass's:  with the target's opens
 * in the same read;  one past the last handle the pass knew, and the
 * target has rearmed:  the rows there may be its new ones, taken under it,
 * and nothing is removed (`rearmed`).  None past it, and every row read is
 * a dead generation's, named by its own id */
int RadosFSIOObject::read_dead(const DoutPrefixProvider* dpp,
			       std::optional<cls_rgw_fsio_lockf>* rec,
			       bool* rearmed)
{
  *rearmed = false;
  if (!expiring || target_last == cls_rgw_fsio_expired::EVERY) {
    return read_lockf(store, head_oid, head_ioc, rec);
  }
  bc::flat_map<uint64_t, cls_rgw_fsio_opens> opens;
  if (int r = read_lockf(store, head_oid, head_ioc, rec, &opens); r < 0) {
    return r;
  }
  const auto o = opens.find(target);
  *rearmed = o != opens.end() && !o->second.handles.empty() &&
    o->second.handles.rbegin()->first > target_last;
  if (*rearmed) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  incarnation {} has rearmed:  its handle {} "
		  "on {} is past {}, its lock state kept", target,
		  o->second.handles.rbegin()->first, head_oid, target_last);
  }
  return 0;
}

int RadosFSIOObject::lock_update(
  rgw::fsio::LockCoordinator& co, const DoutPrefixProvider* dpp,
  fu2::function_view<rgw::fsio::LockPlanned(
    const std::optional<cls_rgw_fsio_lockf>&)> fn,
  bool releases, cls_rgw_fsio_lockf_ret* ret,
  fu2::function_view<void(int)> done)
{
  const int r = co.update(
    dpp, head_ioc, head_oid, info.bucket.marker,
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      auto p = fn(rec);
      p.handles.insert(h.handle);
      return p;
    }, releases, ret, done);
  /* fenced (B6), or its handle no longer open on the head ((g3)) */
  if (r == -CLS_RGW_ERR_FSIO_FENCED || r == -EBADF) {
    stale = true;			// as exec()'s
    return -ESTALE;
  }
  return r;
}

int RadosFSIOObject::remove_dead(
  const DoutPrefixProvider* dpp,
  fu2::function_view<rgw::fsio::LockPlanned(
    const std::optional<cls_rgw_fsio_lockf>&)> plan,
  const std::string& what)
{
  auto* rados = store->getRados();
  if (auto co = rados->fsio_lock_coordinator) {
    /* planned from the record as read:  the copy here holds only this
     * gateway's own rows, never a dead incarnation's */
    std::optional<cls_rgw_fsio_lockf> read;
    bool rearmed;
    if (int r = read_dead(dpp, &read, &rearmed); r < 0 || rearmed) {
      return r;
    }
    size_t rows = 0;
    const int r = co->update(
      dpp, head_ioc, head_oid, info.bucket.marker,
      [&](const std::optional<cls_rgw_fsio_lockf>&) {
	auto p = plan(read);
	rows = p.delta ? p.delta->remove_clients.size() +
	  p.delta->remove_delegs.size() : 0;
	return p;
      }, true);
    std::vector<std::string> held;	// the record as read, for the log
    if (read) {
      for (const auto& [row, c] : read->table.clients) {
	held.push_back(fmt::format("{}.{}", row.incarnation, row.n));
      }
    }
    ldpp_dout_fmt(dpp, 16, "FSIO:  {} on {} dropped:  {} planned, record "
		  "read {} (clients {}, owners {}, denies {}):  {}", what,
		  head_oid, rows, read.has_value(), fmt::join(held, ","),
		  read ? read->table.owners().size() : 0,
		  read ? read->table.denies.size() : 0, r);
    return r;
  }
  /* no coordinator (an S3 gateway, the harness):  the write is its own,
   * numbered from the gateway's own counter;  numbered and sent under one
   * mutex, as the class takes a lower number than the head's last from
   * this incarnation for a resend;  removals only, so never refused */
  std::optional<cls_rgw_fsio_lockf> rec;
  bool rearmed;
  if (int r = read_dead(dpp, &rec, &rearmed); r < 0 || rearmed) {
    return r;
  }
  auto p = plan(rec);
  if (!p.delta) {
    return 0;
  }
  if (int r = leased(); r < 0) {
    return r;
  }
  cls_rgw_fsio_lockf_op in;
  in.incarnation = h.incarnation;
  in.delta = std::move(*p.delta);
  in.expired = p.expired;
  in.marker = info.bucket.marker;
  std::lock_guard l{rados->fsio_direct_lockf_mtx};
  in.seq = ++rados->fsio_expirer_lockf_seq;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::lockf(in, nullptr));
  if (int r = exec_head(head_oid, head_ioc, std::move(op));
      r < 0 && r != -ENOENT) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the drop of {} on {}:  {}", what,
		  head_oid, cpp_strerror(-r));
    return r;
  }
  return 0;
}

sys::error_code RadosFSIOObject::read_version(
  const std::string& oid, const neorados::IOContext& ioc,
  boost::container::flat_map<std::string, ceph::buffer::list>* attrs)
{
  if (fail_version_reads > 0) {
    --fail_version_reads;
    return sys::errc::make_error_code(sys::errc::io_error);
  }
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{oid}, ioc,
				neorados::ReadOp{}.get_xattrs(attrs), nullptr,
				ceph::async::use_blocked[ec]);
  return ec;
}

int RadosFSIOObject::resolve_own(const DoutPrefixProvider* dpp,
				 const cls_rgw_fsio_id& from)
{
  cls_rgw_fsio_intent intent;
  uint64_t epoch = 0;
  {
    cls_rgw_fsio_hdr hdr;
    if (int r = judge(dpp, &hdr); r < 0) {
      return r == -ENOENT || r == -ENODATA ? 0 : r;
    }
    bool found = false;
    for (const auto& c : hdr.chunk_sets) {
      if (c.id == from && c.state == cls_rgw_fsio_cs_state::PUBLISHING &&
	  c.publishing && !c.publishing->instance.empty() &&
	  passes(c.publishing->publisher)) {
	intent.instance = c.publishing->instance;
	intent.token = c.publishing->token;
	intent.displaced = c.publishing->displaced.value_or("");
	epoch = c.publishing->olh_epoch;
	found = true;
      }
    }
    if (!found) {
      return 0;
    }
  }
  std::string ioid;
  neorados::IOContext iioc;
  if (int r = instance_obj(intent.instance, &ioid, &iioc); r < 0) {
    return r;
  }
  boost::container::flat_map<std::string, ceph::buffer::list> ia;
  const auto ec = read_version(ioid, iioc, &ia);
  if (ec && ec != sys::errc::no_such_file_or_directory) {
    /* not known whether it was written:  the data is this publish's alone,
     * and a later pass reads again (DECISIONS 2026-12-28) */
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  reading {}, a dead gateway's version:  "
		  "{};  its publish kept for a later pass", ioid, ec.message());
    return ceph::from_error_code(ec);
  }
  const auto claim = ia.find("user.rgw.fsio.claim");
  /* the ID tag first (Z6):  written, whatever its claim */
  if (ia.count(RGW_ATTR_ID_TAG)) {
    /* written:  completed, its attributes computed against the version
     * current now (DECISIONS 2026-12-06), linked under the validity fence,
     * which retargets and rewrites if it moved (DECISIONS 2026-12-08) */
    {
      std::string aoid;
      neorados::IOContext aioc;
      ceph::buffer::list pm;
      if (int r = bind_shadow(dpp, from, &aoid, &aioc, &pm); r < 0) {
	return r;
      }
    }
    writing = true;
    constructed = true;
    Prepared p;
    int r = prepare_publish(dpp, &p);
    ceph::buffer::list tags = p.clone_tags;
    if (r == 0) {
      r = versioned_publish_attrs(dpp, intent.displaced, &p, &tags);
    }
    if (r == 0) {
      /* the link expects what its attributes were derived from:  the
       * recorded displaced version;  none recorded, a marker or nothing,
       * as it is now unless a version is current */
      rgw_bucket_olh_current expect;
      if (!intent.displaced.empty()) {
	expect.exists = true;
	expect.key = cls_rgw_obj_key(key.name, intent.displaced == "null" ?
				     std::string{} : intent.displaced);
      } else if (auto c = olh_current(dpp); c &&
		 (!c->exists || c->delete_marker)) {
	expect = *c;
      }
      p.expect = expect;
      boost::container::flat_map<std::string, ceph::buffer::list> ha;
      sys::error_code hec;
      store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				    neorados::ReadOp{}.get_xattrs(&ha), nullptr,
				    ceph::async::use_blocked[hec]);
      r = hec ? ceph::from_error_code(hec) :
	add_declared_kept_readers(dpp, ha, from, &p.declared);
    }
    if (r == 0) {
      const auto until = ceph::mono_clock::now() +
	dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
	  "rgw_fsio_publish_wait");
      r = complete_versioned(dpp, intent, epoch, until, p, tags);
    }
    writing = false;
    constructed = false;
    linking.reset();			// the pass's:  redone by the next
    return r;
  }
  if (!ec && claim != ia.end() && claim->second.to_str() == intent.token) {
    /* not written:  its claim aborted, so no instance write can follow
     * (V1), then the finalize */
    ceph::buffer::list token, aborted;
    token.append(intent.token);
    aborted.append("aborted");
    neorados::WriteOp op;
    op.cmpxattr("user.rgw.fsio.claim", neorados::cmp_op::eq, token);
    op.setxattr("user.rgw.fsio.claim", std::move(aborted));
    if (int r = exec_head(ioid, iioc, std::move(op)); r < 0 && r != -ECANCELED) {
      return r;
    }
    return finalize_own(dpp, from, intent.instance);
  }
  if (!ec && claim != ia.end() && claim->second.to_str() == "aborted") {
    return finalize_own(dpp, from, intent.instance);
  }
  /* written, then removed:  absent, or tracking-only (H3) */
  cls_rgw_fsio_replace_op in;
  in.mode = static_cast<uint8_t>(cls_rgw_fsio::replace_mode::PUBLISH);
  in.caller = h;
  in.shadow = from;
  in.versioned = true;
  in.complete = true;
  in.expired = gone();
  in.marker = info.bucket.marker;
  cls_rgw_fsio_replace_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::replace_head(in, &ret));
  if (int r = exec_head(head_oid, head_ioc, std::move(op));
      r < 0 && r != -CLS_RGW_ERR_FSIO_CONFLICT) {
    return r;
  }
  if (!intent.displaced.empty()) {
    undisplace(dpp, intent, intent.displaced);
  }
  if (ret.drained) {
    return drain(dpp, *ret.drained);
  }
  return 0;
}

int RadosFSIOObject::resolve_publish_hint(const DoutPrefixProvider* dpp,
					  const cls_rgw_fsio_hint& hint,
					  bool* drop)
{
  *drop = false;
  cls_rgw_fsio_hdr hdr;
  const int hr = read_header(dpp, &hdr);
  if (hr < 0 && hr != -ENOENT && hr != -ENODATA) {
    return hr;
  }
  if (hint.target == cls_rgw_fsio_hint_target::HEAD) {
    /* W21, Z2:  a chunk-set entry naming the leaf clone owns it;  else
     * one that exists was born drained, and is sent */
    if (!hint.r) {
      *drop = true;
      return 0;
    }
    for (const auto& c : hdr.chunk_sets) {
      if (c.clone && *c.clone == *hint.r) {
	*drop = true;
	return 0;
      }
    }
    uint64_t len = 0;
    sys::error_code ec;
    auto aioc = head_ioc;
    aioc.set_key(head_oid);
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(info.bucket.marker, 'G', *hint.r,
					       head_oid)},
      aioc, neorados::ReadOp{}.stat(&len, nullptr), nullptr,
      ceph::async::use_blocked[ec]);
    if (!ec) {
      collect_leaf(dpp, *hint.r);
    }
    *drop = true;
    return 0;
  }
  /* W9, on the instance head;  cases 4 and 5 wait for the incarnation's
   * grace (H3d, H3e, V4):  before it a zombie may still write its readers'
   * hints or create the placeholder */
  const auto& inst = hint.key.instance;
  for (const auto& c : hdr.chunk_sets) {
    if ((c.instance && *c.instance == inst) ||
	(c.publishing && c.publishing->instance == inst)) {
      return 0;				// 1:  a chunk-set entry owns it
    }
  }
  std::string ioid;
  neorados::IOContext iioc;
  if (int r = instance_obj(inst, &ioid, &iioc); r < 0) {
    return r;
  }
  boost::container::flat_map<std::string, ceph::buffer::list> ia;
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{ioid}, iioc,
				neorados::ReadOp{}.get_xattrs(&ia), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory) {
    *drop = target_graced;		// 5:  no instance head
    return 0;
  }
  if (ec) {
    return ceph::from_error_code(ec);
  }
  const auto claim = ia.find("user.rgw.fsio.claim");
  if (claim == ia.end()) {
    *drop = true;			// 2:  the publish happened
    return 0;
  }
  if (claim->second.to_str() != "aborted") {
    /* 3:  a live claim:  while the incarnation holds a writer open on the
     * head, its leave could still freeze a shadow onto it */
    ceph::buffer::list bl;
    sys::error_code oec;
    store->get_neorados().execute(
      neorados::Object{head_oid}, head_ioc,
      neorados::ReadOp{}.get_xattr(
	fmt::format("user.rgw.fsio.m.{:016x}", target), &bl, nullptr),
      nullptr, ceph::async::use_blocked[oec]);
    if (!oec) {
      return 0;
    }
  } else if (!target_graced) {
    return 0;				// 4, before grace
  } else {
    /* 4:  aborted:  the open hints the publisher wrote for its readers
     * on this instance head go first (H3d, H3e) */
    cls_rgw_fsio_hint_list_op lop;
    const auto shard = hint_shard(dpp, ioid);
    cls_rgw_fsio_hint_list_ret lret;
    neorados::ReadOp lrop;
    lrop.exec(neorados::cls::rgw_fsio::state_index_list(lop, &lret));
    sys::error_code lec;
    store->get_neorados().execute(neorados::Object{shard},
				  store->getRados()->fsio_state_index_ioc(),
				  std::move(lrop), nullptr,
				  ceph::async::use_blocked[lec]);
    for (const auto& x : lret.hints) {
      if (x.kind == cls_rgw_fsio_hint_kind::OPEN &&
	  x.target == cls_rgw_fsio_hint_target::INSTANCE_HEAD &&
	  x.key == hint.key) {
	cls_rgw_fsio_hint_op rin;
	rin.hint = x;
	rin.oid = ioid;
	neorados::WriteOp rop;
	rop.exec(neorados::cls::rgw_fsio::state_index_remove(rin));
	exec(shard, store->getRados()->fsio_state_index_ioc(), std::move(rop));
      }
    }
  }
  /* the placeholder deleted, guarded on the claim read */
  neorados::WriteOp op;
  op.cmpxattr("user.rgw.fsio.claim", neorados::cmp_op::eq,
	      ceph::buffer::list(claim->second));
  op.remove();
  if (int r = exec(ioid, iioc, std::move(op));
      r < 0 && r != -ENOENT && r != -ECANCELED) {
    return r;
  }
  *drop = true;
  return 0;
}

int RadosFSIOObject::bind_shadow(const DoutPrefixProvider* dpp,
				 const cls_rgw_fsio_id& cs, std::string* aoid,
				 neorados::IOContext* aioc,
				 ceph::buffer::list* pm,
				 std::optional<ceph::mono_time> until)
{
  wcs = cs;
  counted = false;			// the last candidate's, on this head
  inst.clear();
  shadow_head_role = 0;
  if (info.versioned()) {
    cls_rgw_fsio_hdr hdr;
    if (int r = read_header(dpp, &hdr); r < 0) {
      return r;
    }
    for (const auto& c : hdr.chunk_sets) {
      if (c.id == cs && c.shadow && !c.shadow->base.empty() &&
	  c.shadow->base != "null") {
	inst = c.shadow->base;
	if (int r = instance_obj(inst, &inst_oid, &inst_ioc); r < 0) {
	  return r;
	}
	counted = true;
      }
    }
  }
  boost::container::flat_map<std::string, ceph::buffer::list> ax;
  if (int r = shadow_head(dpp, aoid, aioc, &ax, until); r < 0) {
    return r;
  }
  *pm = ax["user.rgw.fsio.pm"];
  return make_geometry(dpp, *pm, &wgeo);
}

int RadosFSIOObject::abandon_own(const DoutPrefixProvider* dpp,
				 const cls_rgw_fsio_id& cs,
				 const std::vector<cls_rgw_fsio_run>& extent,
				 const std::string& base)
{
  int r = collect_shadow(dpp, cs, extent, nullptr, base);
  if (r == -EIO) {
    /* no shadow head yet:  the source's manifest names the same
     * chunks;  none (a new file's), nothing was cloned */
    std::string soid = head_oid;
    auto sioc = head_ioc;
    if (!base.empty() && base != "null") {
      if (int e = instance_obj(base, &soid, &sioc); e < 0) {
	return e;
      }
    }
    ceph::buffer::list m;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{soid}, sioc,
      neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &m), nullptr,
      ceph::async::use_blocked[ec]);
    r = !ec && m.length() ? collect_shadow(dpp, cs, extent, &m, base) : 0;
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the GC entries of the abandoned {} "
		  "on {}:  {}", cs.to_str(), head_oid, cpp_strerror(-r));
    return r;
  }
  cls_rgw_fsio_expire_op in;
  in.caller = h;
  in.expired = gone();
  in.clear = cs;
  cls_rgw_fsio_expire_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::expire(in, &ret));
  const int e = exec_head(head_oid, head_ioc, std::move(op));
  if (e < 0 && e != -CLS_RGW_ERR_FSIO_CONFLICT && e != -ENOENT) {
    return e;
  }
  if (e == 0) {
    /* the abandoned session ended:  the head's invalidation, as a
     * discard sends it, so an ended overwrite does not linger (work plan
     * step 10, stage 4's addition) */
    store->getRados()->fsio_notify_change(info.bucket, key.name,
					  std::nullopt, origin);
  }
  if (ret.drained) {
    cls_rgw_fsio_hdr hdr;
    if (read_header(dpp, &hdr) == 0) {
      for (const auto& c : hdr.chunk_sets) {
	if (c.drained) {
	  if (int d = drain(dpp, c.id); d < 0) {
	    return d;
	  }
	}
      }
    }
  }
  return 0;
}

int RadosFSIOObject::resolve_uncompleted(const DoutPrefixProvider* dpp,
					 const cls_rgw_fsio_hint& hint,
					 bool* drop)
{
  *drop = false;
  if (!hint.r) {
    *drop = true;
    return 0;
  }
  const auto cs = *hint.r;
  auto entry = [&](cls_rgw_fsio_hdr* hdr) -> const cls_rgw_fsio_chunk_set* {
    if (read_header(dpp, hdr) < 0) {
      return nullptr;
    }
    for (const auto& c : hdr->chunk_sets) {
      if (c.id == cs) {
	return &c;
      }
    }
    return nullptr;
  };
  if (int r = judge(dpp); r < 0 && r != -ENOENT && r != -ENODATA) {
    return r;
  }
  cls_rgw_fsio_hdr hdr;
  const auto* e = entry(&hdr);
  if (!e || e->state == cls_rgw_fsio_cs_state::PUBLISHED) {
    *drop = true;
    return 0;
  }
  if (e->state == cls_rgw_fsio_cs_state::RETIRED) {
    if (e->drained) {
      if (int r = drain(dpp, cs); r < 0) {
	return r;
      }
    }
  } else if (e->state == cls_rgw_fsio_cs_state::PUBLISHING && e->publishing &&
	     passes(e->publishing->publisher)) {
    if (int r = e->publishing->instance.empty() ? finalize_own(dpp, cs) :
	  resolve_own(dpp, cs); r < 0) {
      return r;
    }
  } else if (e->state == cls_rgw_fsio_cs_state::READY &&
	     e->uncompleted_publish) {
    /* taken, then published as it is:  no zombie writer to fence, the
     * hand-off left none (8j) */
    std::optional<cls_rgw_fsio_intent> intent;
    if (info.versioned()) {
      cls_rgw_fsio_intent i;
      if (int r = place(dpp, &i); r < 0) {
	return r;
      }
      intent = i;
    }
    cls_rgw_fsio_expire_op in;
    in.caller = h;
    in.expired = gone();
    in.uncompleted = cs;
    in.intent = intent;
    neorados::WriteOp op;
    guard_judged(op);
    op.exec(neorados::cls::rgw_fsio::expire(in, nullptr));
    if (int r = exec_head(head_oid, head_ioc, std::move(op));
	r == -CLS_RGW_ERR_FSIO_CONFLICT || r == -ECANCELED) {
      if (intent) {
	unplace(dpp, *intent, intent->token);
      }
      return 0;				// a writer bound since:  its close's
    } else if (r < 0) {
      return r;
    }
    std::string aoid;
    neorados::IOContext aioc;
    ceph::buffer::list pm;
    if (int r = bind_shadow(dpp, cs, &aoid, &aioc, &pm); r < 0) {
      return r;
    }
    writing = true;
    constructed = true;
    int r = 0;
    if (intent) {
      uint64_t epoch = 0;
      cls_rgw_fsio_hdr h2;
      if (const auto* t = entry(&h2); t && t->publishing) {
	epoch = t->publishing->olh_epoch;
      }
      r = publish_versioned(dpp, *intent, epoch);
    } else {
      r = publish(dpp);
      if (auto u = std::exchange(unhint, std::nullopt)) {
	publish_hint(dpp, false, *u);
      }
    }
    writing = false;
    constructed = false;
    if (r < 0) {
      return r;
    }
  }
  /* gone or published now:  the hint goes;  else a later pass's */
  cls_rgw_fsio_hdr after;
  const auto* a = entry(&after);
  *drop = !a || a->state == cls_rgw_fsio_cs_state::PUBLISHED;
  return 0;
}

namespace {

/* §3.7 steps 2, 3:  the chunks of a shadow being finalized, each fenced, then
 * cloned to the new shadow, a window of them at once.  One whose op fails is
 * sent again, after a wait, until `limit` has passed since its first;  one
 * whose op has no reply has the same limit (DECISIONS 2026-12-29).  Shared by
 * the ops in flight, which outlast the finalize if one gets no reply */
struct ChunkMoves : std::enable_shared_from_this<ChunkMoves> {
  struct Move {
    std::string oid, to;
    neorados::IOContext ioc;
    uint64_t n = 0;			// in the order begun
  };
  neorados::RADOS& rados;
  /* before each op, as exec() */
  fu2::unique_function<int()> leased;
  const uint64_t window;
  const ceph::timespan limit;
  int fail_ops;				// test only:  the next so many fail
  ceph::mutex lock = ceph::make_mutex("rgw fsio ChunkMoves");
  ceph::condition_variable cond;
  uint64_t outstanding = 0, next = 0;
  std::map<uint64_t, ceph::mono_time> unfinished;	// when each was begun
  std::vector<Move> failed;		// to be sent again
  int last_error = 0;			// a chunk's
  int stopped = 0;			// the lease's:  no op after it
  bool gave_up = false;			// a chunk's limit has passed

  ChunkMoves(neorados::RADOS& rados, fu2::unique_function<int()> leased,
	     uint64_t window, ceph::timespan limit, int fail_ops)
    : rados(rados), leased(std::move(leased)), window(window), limit(limit),
      fail_ops(fail_ops) {}

  /* false, no more to be sent */
  bool start(Move m) {
    {
      std::unique_lock l{lock};
      if (!wait(l, [this] { return outstanding < window; })) {
	return false;
      }
      m.n = next++;
      unfinished.emplace(m.n, ceph::mono_clock::now());
      ++outstanding;
    }
    fence(std::move(m), 0);
    return true;
  }
  /* 0, every chunk done;  ETIMEDOUT, one not within its limit;  or the
   * lease's error */
  int finish() {
    ceph::timespan backoff = std::chrono::milliseconds(50);
    std::unique_lock l{lock};
    while (wait(l, [this] { return outstanding == 0; })) {
      if (failed.empty()) {
	return 0;
      }
      const auto until = ceph::mono_clock::now() + backoff;
      if (!wait(l, [&] { return ceph::mono_clock::now() >= until; }, until)) {
	break;
      }
      backoff = std::min<ceph::timespan>(backoff * 2, std::chrono::seconds(5));
      for (auto& m : std::exchange(failed, {})) {
	if (!wait(l, [this] { return outstanding < window; })) {
	  break;
	}
	++outstanding;
	l.unlock();
	fence(std::move(m), 0);
	l.lock();
      }
    }
    return stopped ? stopped : -ETIMEDOUT;
  }

private:
  /* until `pred`, looked at again at `at`;  false, stopped, or the chunk begun
   * first and not done is past its limit */
  template <typename Pred>
  bool wait(std::unique_lock<ceph::mutex>& l, Pred pred,
	    std::optional<ceph::mono_time> at = std::nullopt) {
    for (;;) {
      if (stopped || gave_up) {
	return false;
      }
      if (pred()) {
	return true;
      }
      const auto now = ceph::mono_clock::now();
      ceph::mono_time until = now + limit;
      if (!unfinished.empty()) {
	until = unfinished.begin()->second + limit;
	if (now >= until) {
	  gave_up = true;
	  return false;
	}
      }
      cond.wait_for(l, (at ? std::min(*at, until) : until) - now);
    }
  }
  void done(Move m, int r) {
    std::lock_guard l{lock};
    if (r < 0) {
      last_error = r;
      failed.push_back(std::move(m));
    } else {
      unfinished.erase(m.n);
    }
    --outstanding;
    cond.notify_all();
  }
  template <typename F>
  void send(Move m, neorados::WriteOp op, F&& then) {
    {
      std::unique_lock l{lock};
      int r = stopped;
      if (gave_up) {
	r = -ETIMEDOUT;			// nobody waits for it
      } else if (!r) {
	r = stopped = leased();
      }
      if (!r && fail_ops > 0) {
	--fail_ops;
	r = -EIO;
      }
      if (r < 0) {
	l.unlock();
	done(std::move(m), r);
	return;
      }
    }
    const neorados::Object oid{m.oid};
    const auto ioc = m.ioc;
    rados.execute(oid, ioc, std::move(op),
		  [self = shared_from_this(), m = std::move(m),
		   then = std::forward<F>(then)] (sys::error_code ec) mutable {
		    then(std::move(m), ceph::from_error_code(ec));
		  });
  }
  static void set_fence(neorados::WriteOp& op, std::string_view v) {
    ceph::buffer::list bl;
    bl.append(v);
    op.setxattr("user.rgw.fsio.fence", std::move(bl));
  }
  void fence(Move m, int tries) {
    if (tries == 3) {
      done(std::move(m), -EAGAIN);	// still changing
      return;
    }
    neorados::WriteOp op;
    op.assert_exists();
    set_fence(op, "data");
    send(std::move(m), std::move(op), [this, tries](Move m, int r) {
      if (r == -ENOENT) {
	hole(std::move(m), tries);
      } else if (r < 0) {
	done(std::move(m), r);
      } else {
	clone(std::move(m));
      }
    });
  }
  /* absent:  made, fenced, and never cloned.  EEXIST, a late write has made
   * it since:  fenced again */
  void hole(Move m, int tries) {
    neorados::WriteOp op;
    op.create(true);
    set_fence(op, "hole");
    send(std::move(m), std::move(op), [this, tries](Move m, int r) {
      if (r == -EEXIST) {
	fence(std::move(m), tries + 1);
      } else {
	done(std::move(m), r);
      }
    });
  }
  void clone(Move m) {
    neorados::WriteOp op;
    op.clone_to(m.to, RECLONE_DROPS);
    send(std::move(m), std::move(op), [this](Move m, int r) {
      done(std::move(m), r == -EEXIST ? 0 : r);	// one a finalize before made
    });
  }
};

} // anonymous namespace

namespace {

/* its opens on a head were made under its key, so no key now is one
 * removed:  declared dead, as declared_by in it says */
int add_if_declared(const DoutPrefixProvider* dpp, RadosStore* store,
		    const neorados::IOContext& control, uint64_t inc,
		    cls_rgw_fsio_expired* expired)
{
  rgw::fsio::incarnation_record k;
  const int r = rgw::fsio::incarnation_read(dpp, store->get_neorados(),
					    control, inc, &k);
  if (r == -ENOENT || (r == 0 && k.declared_by)) {
    expired->add_declared(inc);
    return 0;
  }
  return r;
}

/* the pass over `name`'s head for a dead gateway, as its open hint led there
 * would run:  its opens fenced and removed, a shadow it alone writes published,
 * its rename hold released;  its window over, its locks and held access gone
 * with its record */
int expire_on_head(const DoutPrefixProvider* dpp, RadosStore* store,
		   const RGWBucketInfo& info, const std::string& name,
		   const std::string& head_oid, uint64_t inc, bool window_over)
{
  auto* rados = store->getRados();
  const auto shards = static_cast<uint32_t>(dpp->get_cct()->_conf.get_val<
    uint64_t>("rgw_fsio_state_index_num_shards"));
  cls_rgw_fsio_hint hint;
  hint.bucket = info.bucket;
  hint.key = rgw_obj_key(name);
  hint.incarnation = inc;
  return rados->fsio_expire_hint(
    dpp, rgw::fsio::state_index_shard_oid(
      rgw::fsio::state_index_shard(head_oid, shards)), hint,
    {rados->fsio_incarnation(), 0}, cls_rgw_fsio_expired::EVERY, false, true,
    window_over, true);
}

int recall_refusing(const DoutPrefixProvider* dpp, RadosStore* store,
		    const RGWBucketInfo& info, const std::string& name,
		    const std::string& head_oid,
		    const neorados::IOContext& head_ioc)
{
  RadosFSIOObject o(store, info, rgw_obj_key(name), head_oid, head_ioc,
		    {store->getRados()->fsio_incarnation(), 0});
  o.recall_conflicting(dpp, true);
  return -EAGAIN;
}

bool clear_dead_hold(const DoutPrefixProvider* dpp, RadosStore* store,
		     const RGWBucketInfo& info, const std::string& name,
		     const std::string& head_oid,
		     const neorados::IOContext& head_ioc)
{
  auto* rados = store->getRados();
  if (!rados->fsio_control_ioc) {
    return false;
  }
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{head_oid}, head_ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.hdr", &bl), nullptr,
    ceph::async::use_blocked[ec]);
  cls_rgw_fsio_hdr hdr;
  try {
    auto it = bl.cbegin();
    if (!ec) {
      decode(hdr, it);
    }
  } catch (const ceph::buffer::error&) {
    return false;
  }
  if (!hdr.rename_hold ||
      hdr.rename_hold->incarnation == rados->fsio_incarnation()) {
    return false;
  }
  const auto owner = hdr.rename_hold->incarnation;
  rgw::fsio::incarnation_record k;
  const int e = rgw::fsio::incarnation_read(dpp, store->get_neorados(),
					    *rados->fsio_control_ioc, owner, &k);
  if (e != -ENOENT && (e < 0 || !k.declared_by)) {
    return false;
  }
  const int r = expire_on_head(dpp, store, info, name, head_oid, owner,
			       e == -ENOENT);
  ldpp_dout_fmt(dpp, 1, "FSIO:  the rename hold of incarnation {} on {}, {}:  "
		"cleared{}", owner, head_oid,
		e == -ENOENT ? "its key gone" : "declared dead",
		r < 0 ? fmt::format(":  {}", cpp_strerror(-r)) : "");
  return r == 0;
}

} // anonymous namespace

int RadosFSIOObject::add_declared_writers(const DoutPrefixProvider* dpp,
					  const cls_rgw_fsio_id& from,
					  cls_rgw_fsio_expired* expired)
{
  auto* rados = store->getRados();
  if (target_live || spared || !rados->fsio_control_ioc) {
    return 0;
  }
  std::optional<cls_rgw_fsio_lockf> rec;
  bc::flat_map<uint64_t, cls_rgw_fsio_opens> opens;
  if (int r = read_lockf(store, head_oid, head_ioc, &rec, &opens); r < 0) {
    return r;
  }
  for (const auto& [inc, o] : opens) {
    if (inc == target || inc == h.incarnation) {
      continue;
    }
    const bool writes = std::any_of(
      o.handles.begin(), o.handles.end(), [&](const auto& ho) {
	const auto c = ho.second.chunk_sets.find(from);
	return c != ho.second.chunk_sets.end() && c->second.writers;
      });
    if (!writes) {
      continue;
    }
    if (int r = add_if_declared(dpp, store, *rados->fsio_control_ioc, inc,
				expired); r < 0) {
      return r;
    }
  }
  return 0;
}

int RadosFSIOObject::add_declared_kept_readers(
  const DoutPrefixProvider* dpp,
  const boost::container::flat_map<std::string, ceph::buffer::list>& attrs,
  const cls_rgw_fsio_id& shadow, cls_rgw_fsio_expired* expired)
{
  auto* rados = store->getRados();
  if (!rados->fsio_control_ioc) {
    return 0;
  }
  static constexpr std::string_view prefix = "user.rgw.fsio.m.";
  for (const auto& [k, v] : attrs) {
    if (!k.starts_with(prefix)) {
      continue;
    }
    const auto inc = std::stoull(k.substr(prefix.size()), nullptr, 16);
    if (inc == h.incarnation) {
      continue;
    }
    cls_rgw_fsio_opens o;
    try {
      auto it = v.cbegin();
      decode(o, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    if (std::none_of(o.handles.begin(), o.handles.end(), [&](const auto& ho) {
	  return ho.second.kept_reader == shadow;
	})) {
      continue;
    }
    if (int r = add_if_declared(dpp, store, *rados->fsio_control_ioc, inc,
				expired); r < 0) {
      return r;
    }
  }
  return 0;
}

void RadosFSIOObject::clear_dead_records(const DoutPrefixProvider* dpp,
					 const bc::flat_set<uint64_t>& incarnations)
{
  auto* rados = store->getRados();
  if (!rados->fsio_control_ioc) {
    return;
  }
  for (const auto inc : incarnations) {
    if (!rados->fsio_key_maybe_gone(inc)) {
      continue;
    }
    /* the last pass's read suggests it;  the key itself decides, since one
     * may be added after a higher one was read */
    rgw::fsio::incarnation_record k;
    if (rgw::fsio::incarnation_read(dpp, store->get_neorados(),
				    *rados->fsio_control_ioc, inc, &k) !=
	-ENOENT) {
      continue;
    }
    /* as declared dead, its window over (1.2) */
    const int r = expire_on_head(dpp, store, info, key.name, head_oid, inc, true);
    ldpp_dout_fmt(dpp, 1, "FSIO:  incarnation {} on {}, its key gone:  its "
		  "record cleared{}", inc, head_oid,
		  r < 0 ? fmt::format(":  {}", cpp_strerror(-r)) : "");
  }
}

int RadosFSIOObject::finalize_own(const DoutPrefixProvider* dpp,
				  const cls_rgw_fsio_id& from,
				  const std::string& aborted)
{
  /* the dead publisher's displacement tag, which `from`'s publishing
   * fields name until the call replaces them, and whether a finalize of
   * `from` is under way */
  std::optional<cls_rgw_fsio_intent> tag;
  bool finalizing = false;
  {
    cls_rgw_fsio_hdr hdr;
    if (int r = judge(dpp, &hdr); r < 0) {
      return r == -ENOENT || r == -ENODATA ? 0 : r;
    }
    for (const auto& c : hdr.chunk_sets) {
      if (c.id == from && c.publishing &&
	  !c.publishing->displaced.value_or("").empty()) {
	tag.emplace();
	tag->token = c.publishing->token;
	tag->displaced = *c.publishing->displaced;
      }
    }
    finalizing = std::any_of(
      hdr.fenced_finalizes.begin(), hdr.fenced_finalizes.end(),
      [&](const cls_rgw_fsio_fenced_finalize& ff) { return ff.from == from; });
  }
  /* versioned (§3.7 step 1, V3):  the claim first, a publish hint on the
   * new instance head and its placeholder;  a finalize under way keeps
   * its new shadow's claim */
  std::optional<cls_rgw_fsio_intent> placed_intent;
  if (info.versioned() && !finalizing) {
    cls_rgw_fsio_intent i;
    if (int r = place(dpp, &i); r < 0) {
      return r;
    }
    placed_intent = i;
  }
  /* 1:  the call, which removes the dead writers and draws the new shadow,
   * or, called again, takes a finalize under way over */
  cls_rgw_fsio_finalize_op in;
  in.finalizer = h;
  in.from = from;
  in.expired = gone();
  if (int r = add_declared_writers(dpp, from, &in.expired); r < 0) {
    if (placed_intent) {
      unplace(dpp, *placed_intent, placed_intent->token);
    }
    return r;
  }
  in.intent = placed_intent;
  in.aborted = aborted;
  cls_rgw_fsio_finalize_ret ret;
  neorados::WriteOp op;
  guard_judged(op);
  op.exec(neorados::cls::rgw_fsio::fenced_finalize(in, &ret));
  if (int r = exec_head(head_oid, head_ioc, std::move(op));
      r == -CLS_RGW_ERR_FSIO_CONFLICT || r == -ECANCELED) {
    if (placed_intent) {
      unplace(dpp, *placed_intent, placed_intent->token);
    }
    return 0;
  } else if (r == -CLS_RGW_ERR_FSIO_BUSY) {
    /* a live finalizer under way, another gateway's expirer (§3.7:  the
     * takeover rule):  its to finish (DECISIONS 2026-12-12, overlap) */
    if (placed_intent) {
      unplace(dpp, *placed_intent, placed_intent->token);
    }
    ldpp_dout_fmt(dpp, 1, "FSIO:  finalizing {} on {}:  a live finalizer is "
		  "under way", from.to_str(), head_oid);
    return 0;
  } else if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_fenced_finalize of {} on {}:  "
		  "{}", from.to_str(), head_oid, cpp_strerror(-r));
    return r;
  }
  const auto to = ret.to;
  if (ret.moved_writers && placed_intent) {
    /* live writers, moved to it:  the last one's close publishes, under its
     * own claim, and the call recorded none (§3.7 step 4) */
    unplace(dpp, *placed_intent, placed_intent->token);
    placed_intent.reset();
  }
  /* the dead publisher's tag cleared:  the call replaced its fields */
  if (tag) {
    undisplace(dpp, *tag, tag->displaced);
  }
  ldpp_dout_fmt(dpp, 1, "FSIO:  finalizing {} on {} as {}", from.to_str(),
		head_oid, to.to_str());
  if (finalize_hook) {
    finalize_hook();
  }
  /* the old shadow's geometry, from its shadow head's pseudo-manifest,
   * and its extent, frozen by the call */
  const auto& marker = info.bucket.marker;
  std::string aoid;
  neorados::IOContext aioc;
  ceph::buffer::list pm;
  auto finalize_done = [&](bool timed_out, cls_rgw_fsio_finalize_done_ret* dr) {
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::finalize_done(
	      cls_rgw_fsio_finalize_done_op{h, to, timed_out}, dr));
    return exec_head(head_oid, head_ioc, std::move(op));
  };
  auto record_timeout = [&] {
    if (!ret.moved_writers) {
      return;
    }
    /* the writers it moved are not to wait for the pass that goes on */
    if (int r = finalize_done(true, nullptr); r < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  recording that the finalize of {} on {} "
		    "timed out:  {}", from.to_str(), head_oid,
		    cpp_strerror(-r));
    }
  };
  const auto limit = std::chrono::duration_cast<ceph::timespan>(
    dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
      "rgw_fsio_reclaim_window"));
  /* the shadow head is one of the objects to be fenced and cloned, with a
   * chunk's limit:  a read of it that fails is sent again until then
   * (DECISIONS 2026-12-30) */
  const auto until = ceph::mono_clock::now() + limit;
  ceph::timespan backoff = std::chrono::milliseconds(50);
  for (;;) {
    const int r = bind_shadow(dpp, from, &aoid, &aioc, &pm, until);
    if (r == 0) {
      break;
    }
    if (const auto now = ceph::mono_clock::now();
	r != -ETIMEDOUT && now < until) {
      std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
      backoff = std::min<ceph::timespan>(backoff * 2, std::chrono::seconds(5));
      if (int l = leased(); l < 0) {
	return l;			// another pass's
      }
      cls_rgw_fsio_hdr hdr;
      if (int e = read_header(dpp, &hdr); e < 0) {
	return e == -ENOENT || e == -ENODATA ? 0 : e;
      }
      if (std::none_of(hdr.fenced_finalizes.begin(), hdr.fenced_finalizes.end(),
		       [&](const cls_rgw_fsio_fenced_finalize& ff) {
			 return ff.from == from;
		       })) {
	return 0;			// done since, by another pass
      }
      continue;
    }
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  finalizing {} on {}:  its shadow head "
		  "not read within {}s:  {}", from.to_str(), head_oid,
		  std::chrono::duration_cast<std::chrono::seconds>(limit).count(),
		  cpp_strerror(-r));
    record_timeout();
    return -ETIMEDOUT;
  }
  std::vector<cls_rgw_fsio_run> extent;
  {
    cls_rgw_fsio_hdr hdr;
    if (int r = read_header(dpp, &hdr); r < 0) {
      return r;
    }
    for (const auto& e : hdr.chunk_sets) {
      if (e.id == from && e.shadow) {
	extent = e.shadow->extent;
      }
    }
  }
  uint64_t last = 0;
  for (const auto& run : extent) {
    last = std::max(last, run.last);
  }
  /* 2, 3:  each chunk fenced, then recloned unless a fenced hole.  The shadow
   * head, inline as chunk 0 or apart (Y29), carries the old shadow's
   * pseudo-manifest, and its record as it is once fenced (the recovery core
   * 2.1) */
  const auto window = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_io_window");
  auto* rados = store->getRados();
  auto moves = std::make_shared<ChunkMoves>(
    store->get_neorados(),
    [rados, own = expiring && target == h.incarnation, gen = lease_gen.load(),
     cct = store->ctx()] {
      if (own) {
	return 0;			// as leased()
      }
      DoutPrefix p(cct, dout_subsys, "rgw fsio: ");
      return rados->fsio_lease(&p, gen);
    }, window, limit, std::exchange(fail_chunk_ops, 0));
  bool head_done = false;
  int mr = 0;
  for (FSIOChunk c = wgeo.locate(dpp, 0); !extent.empty() && c.index <= last;
       c = wgeo.locate(dpp, c.ofs + c.capacity)) {
    const bool in_extent = std::any_of(
      extent.begin(), extent.end(), [&](const cls_rgw_fsio_run& run) {
	return run.first <= c.index && c.index <= run.last;
      });
    if (!in_extent) {
      continue;
    }
    const rgw_raw_obj raw = FSIOGeometry::named(c, marker, from);
    neorados::IOContext ioc;
    if (mr = ioc_for(dpp, raw, &ioc); mr < 0) {
      break;
    }
    head_done = head_done || raw.oid == aoid;
    if (!moves->start({raw.oid, FSIOGeometry::named(c, marker, to).oid, ioc})) {
      break;
    }
  }
  if (!head_done && mr == 0) {
    const auto& base = counted ? inst_oid : head_oid;
    moves->start({aoid, cls_rgw_fsio_clone_name(marker, shadow_head_role, to,
						base), aioc});
  }
  if (int r = moves->finish(); r < 0) {
    mr = r;
  }
  if (mr < 0) {
    {
      std::lock_guard l{moves->lock};
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  recloning the chunks of {} on {}:  "
		    "{};  {} not done, the last error {}", from.to_str(),
		    head_oid, cpp_strerror(-mr), moves->unfinished.size(),
		    moves->last_error);
    }
    if (mr == -ETIMEDOUT) {
      record_timeout();
    }
    return mr;
  }
  if (ret.moved_writers) {
    /* 3a:  ready, for its live writers;  or, each let go since, this
     * finalizer's to publish */
    cls_rgw_fsio_finalize_done_ret dr;
    if (int r = finalize_done(false, &dr); r == -CLS_RGW_ERR_FSIO_CONFLICT) {
      return 0;				// another finalizer's now
    } else if (r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_finalize_done of {} on {}:  {}",
		    to.to_str(), head_oid, cpp_strerror(-r));
      return r;
    }
    if (!dr.publish) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  the finalize of {} on {} is done:  {} goes "
		    "on with its live writers", from.to_str(), head_oid,
		    to.to_str());
      notify_session(to);
      return dr.drained ? drain(dpp, *dr.drained) : 0;
    }
  }
  /* 4:  the new shadow published as its publisher, through the ordinary
   * publish, which reads it as the writer's own:  its chunks, its
   * shadow head, its size over the holes;  versioned, §4.2's under
   * the claim the call recorded */
  wcs = to;
  writing = true;
  constructed = true;
  int r = 0;
  std::optional<cls_rgw_fsio_intent> ti;
  uint64_t epoch = 0;
  auto recorded_claim = [&] {
    cls_rgw_fsio_hdr hdr;
    if (int e = read_header(dpp, &hdr); e < 0) {
      return e;
    }
    for (const auto& c : hdr.chunk_sets) {
      if (c.id == to && c.publishing && !c.publishing->instance.empty()) {
	ti.emplace();
	ti->instance = c.publishing->instance;
	ti->token = c.publishing->token;
	ti->displaced = c.publishing->displaced.value_or("");
	epoch = c.publishing->olh_epoch;
      }
    }
    return 0;
  };
  if (info.versioned()) {
    r = recorded_claim();
    if (r == 0 && !ti) {
      /* the writers moved to it let go, in this pass or before it, so that it
       * publishes after all:  a claim of its own now, which the call again
       * records (§3.7 step 4) */
      cls_rgw_fsio_intent i;
      if (r = place(dpp, &i); r == 0) {
	in.intent = i;
	in.aborted.clear();
	neorados::WriteOp cop;
	cop.exec(neorados::cls::rgw_fsio::fenced_finalize(in, nullptr));
	if (r = exec_head(head_oid, head_ioc, std::move(cop)); r < 0) {
	  unplace(dpp, i, i.token);
	} else {
	  r = recorded_claim();
	}
      }
    }
  }
  if (r == 0) {
    r = ti ? publish_versioned(dpp, *ti, epoch) : publish(dpp);
  }
  writing = false;
  constructed = false;
  if (auto u = std::exchange(unhint, std::nullopt)) {
    publish_hint(dpp, false, *u);
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  publishing the finalize of {} as "
		  "{}:  {}", from.to_str(), to.to_str(), cpp_strerror(-r));
  }
  return r;
}

int RadosFSIOObject::expire_own_instance(const DoutPrefixProvider* dpp,
					 const std::string& instance)
{
  inst = instance;
  if (int r = instance_obj(instance, &inst_oid, &inst_ioc); r < 0) {
    return r;
  }
  cls_rgw_fsio_ocnt_op in;
  in.expired = gone();
  cls_rgw_fsio_flags_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::ocnt_expire(in, &ret));
  if (int r = exec_head(inst_oid, inst_ioc, std::move(op)); r == -ENOENT) {
    return 0;				// the version gone, its count with it
  } else if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_ocnt_expire of incarnation {} "
		  "on {}:  {}", target, inst_oid, cpp_strerror(-r));
    return r;
  }
  return ret.drained ? drain_count(dpp) : ret.left ? drop_dead_readers(dpp) : 0;
}

int RadosFSIOObject::look_at_readers(const DoutPrefixProvider* dpp,
				     const std::string& instance)
{
  ndp.emplace(store->ctx(), dout_subsys);	// never opened:  instance_obj()'s
  inst = instance;
  if (int r = instance_obj(instance, &inst_oid, &inst_ioc); r < 0) {
    return r;
  }
  return drop_dead_readers(dpp);
}

int RadosFSIOObject::drop_dead_readers(const DoutPrefixProvider* dpp)
{
  auto* rados = store->getRados();
  if (!rados->fsio_control_ioc) {
    return 0;
  }
  ceph::buffer::list bl;
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{inst_oid}, inst_ioc,
    neorados::ReadOp{}.get_xattr("user.rgw.fsio.ocnt", &bl), nullptr,
    ceph::async::use_blocked[ec]);
  if (ec) {
    return ec == sys::errc::no_such_file_or_directory ||
      ec == sys::errc::no_message_available ? 0 : ceph::from_error_code(ec);
  }
  cls_rgw_fsio_ocnt oc;
  try {
    auto it = bl.cbegin();
    decode(oc, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  if (oc.holders.empty()) {
    return drain_count(dpp);
  }
  bc::flat_set<uint64_t> owners;
  for (const auto& c : oc.holders) {
    if (c.incarnation != rados->fsio_incarnation()) {
      owners.insert(c.incarnation);
    }
  }
  cls_rgw_fsio_ocnt_op in;
  for (const auto inc : owners) {
    if (int r = add_if_declared(dpp, store, *rados->fsio_control_ioc, inc,
				&in.expired); r < 0) {
      return r;
    }
  }
  if (in.expired.last.empty()) {
    return 0;
  }
  cls_rgw_fsio_flags_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::ocnt_expire(in, &ret));
  const int r = exec_head(inst_oid, inst_ioc, std::move(op));
  ldpp_dout_fmt(dpp, 1, "FSIO:  the readers of {} dead gateway{} taken out of {}'s "
		"open count:  {}", in.expired.last.size(),
		in.expired.last.size() > 1 ? "s" : "", inst_oid, r);
  if (r < 0) {
    return r == -ENOENT ? 0 : r;
  }
  return ret.drained ? drain_count(dpp) : 0;
}

RadosFSIOObject::~RadosFSIOObject()
{
  if (stale) {
    return;			// its state the pass's (§4.3)
  }
  if (!reading && !writing) {
    if (kept) {
      /* §4.1, C8 (b):  the handle released:  its kept binding with it */
      const DoutPrefix dp(store->ctx(), dout_subsys, "rgw fsio: ");
      end_kept(&dp);
    }
    return;
  }
  const DoutPrefix dp(store->ctx(), dout_subsys, "rgw fsio: ");
  ldpp_dout_fmt(&dp, 0, "ERROR: {}: destroyed while open, closing {}",
		__func__, key);
  if (perfcounter) {
    perfcounter->inc(l_rgw_fsio_destroyed_open);
  }
  close(&dp, CLOSE_FLAG_NONE);
}

int RadosFSIOObject::close(const DoutPrefixProvider* dpp, uint32_t flags)
{
  Quiesce quiesced{this};			// §4.5
  /* D3:  the held bindings' readers, given up with the handle */
  while (!held.empty()) {
    if (int r = release(dpp, held.begin()->first); r < 0) {
      return r;
    }
  }
  int uncompleted = 0;
  if (writing) {
    const uint32_t wflags = (flags & CLOSE_FLAG_DISCARD) ? WRITE_FLAG_DISCARD
							  : WRITE_FLAG_NONE;
    if (int r = end_write(dpp, wflags); r == -EAGAIN) {
      /* §4.2, 8j:  nobody is left to retry this publish:  handed off */
      if (int e = handoff(dpp); e < 0) {
	return e;
      }
      uncompleted = r;
    } else if (r == -EDQUOT || (r == -EIO && !writing)) {
      uncompleted = r;			// discarded, or its writer let go by a
					// finalize timed out:  the close goes on
    } else if (r < 0) {
      return r;
    }
  }
  if (!reading) {
    /* §4.1, C8 (b):  the handle released:  its kept binding with it */
    if (kept && !writing) {
      if (int k = end_kept(dpp); k < 0) {
	return k;
      }
    }
    return uncompleted;
  }
  cls_rgw_fsio_leave_ret ret;
  int r = leave(dpp, cs, false, &ret);
  if (r < 0 && r != -EINVAL) {
    return r;
  }
  reading = false;
  const bool lost = r == -EINVAL || ret.already_applied;
  /* §2.5, W7:  the version its content became, which a publisher's
   * instance write counted it on */
  if (r == 0 && !ret.instance.empty() && !is_null(ret.instance) &&
      ret.instance != inst) {
    if (int c = leave_count(dpp, ret.instance); c < 0) {
      return c;
    }
  }
  if (r == 0 && ret.drained) {
    if (int d = drain(dpp, *ret.drained); d < 0) {
      return d;
    }
  }
  /* §2.5:  off the instance's count once it holds no open bound to it */
  if (!writing) {
    if (int u = ocnt_remove(dpp); u < 0) {
      return u;
    }
  }
  bool keep = false;
  if (lost) {
    /* §3, Z22:  any work the head hands back first, then the hint goes
     * only if the head holds nothing of this handle's */
    cls_rgw_fsio_hdr hdr;
    if (read_header(dpp, &hdr) == 0) {
      for (const auto& c : hdr.chunk_sets) {
	if (c.drained) {
	  drain(dpp, c.id);	// and every other the header shows
	  break;
	}
      }
    }
    if (int k = keeps_hint(dpp, &keep); k < 0) {
      return k;
    }
  }
  if (keep || writing) {
    return uncompleted;
  }
  if (kept) {
    return end_kept(dpp) < 0 ? -EIO : uncompleted;	// the hint with it
  }
  hinted = false;
  if (int p = open_hint(dpp, false, false); p < 0) {
    return p;
  }
  return uncompleted;
}

int RadosFSIOObject::check_kept(const DoutPrefixProvider* dpp, bool* live)
{
  *live = false;
  if (!kept) {
    return 0;
  }
  /* while its shadow publishes, the use waits, as a join does, then reads
   * the head the publish wrote:  a versioned publish's linked content is
   * the new version's, which its kept count does not hold (C8 (b), 1) */
  const auto wait = dpp->get_cct()->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_join_wait");
  const auto until = ceph::mono_clock::now() + wait;
  auto backoff = std::chrono::milliseconds(50);
  for (;;) {
    cls_rgw_fsio_hdr hdr;
    if (int r = read_header(dpp, &hdr);
	r < 0 && r != -ENOENT && r != -ENODATA) {
      return r;
    }
    /* a finalize of it dropped the count (§3.7):  the binding ends */
    if (std::any_of(hdr.fenced_finalizes.begin(), hdr.fenced_finalizes.end(),
		    [this](const auto& ff) { return ff.from == *kept; })) {
      return end_kept(dpp);
    }
    bool publishing = false;
    for (const auto& c : hdr.chunk_sets) {
      if (c.id == *kept && c.shadow) {
	if (c.state == cls_rgw_fsio_cs_state::READY) {
	  *live = true;
	  return 0;
	}
	publishing = c.state == cls_rgw_fsio_cs_state::PUBLISHING;
      }
    }
    if (!publishing) {
      return end_kept(dpp);
    }
    const auto now = ceph::mono_clock::now();
    if (now >= until) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  the kept binding's shadow {} on {} "
		    "publishing past {}s:  EAGAIN", kept->to_str(), head_oid,
		    wait.count());
      return -EAGAIN;
    }
    std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
    backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
  }
}

int RadosFSIOObject::end_kept(const DoutPrefixProvider* dpp)
{
  const auto k = std::exchange(kept, std::nullopt);
  if (!k) {
    return 0;
  }
  cls_rgw_fsio_leave_ret ret;
  int r = leave(dpp, *k, false, &ret, nullptr, false, false, true);
  if (r < 0 && r != -EINVAL) {
    return r;
  }
  if (r == 0 && ret.drained) {
    if (int d = drain(dpp, *ret.drained); d < 0) {
      return d;
    }
  }
  /* EINVAL:  the head holds nothing of the handle's, since the kept leave
   * ends a sequence number a publish left */
  if (reading || writing) {
    return 0;			// it holds more
  }
  hinted = false;
  return open_hint(dpp, false, false);
}

int RadosFSIOObject::publish_hint(const DoutPrefixProvider* dpp, bool add,
				  const cls_rgw_fsio_id& r)
{
  Timed timed{*this, add ? Phase::pub_hint : Phase::cleanup};	// plan 9g
  const auto in = publish_op(r);
  neorados::WriteOp op;
  if (add) {
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
  } else {
    op.exec(neorados::cls::rgw_fsio::state_index_remove(in));
  }
  ++n_hint_ops;
  int e = exec(hint_shard(dpp, in.oid), store->getRados()->fsio_state_index_ioc(),
	       std::move(op));
  if (e < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {} the publish hint for {} on {}:  {}",
		  (add ? "adding" : "removing"), r.to_str(), head_oid,
		  cpp_strerror(-e));
  }
  return e;
}

int RadosFSIOObject::collect_leaf(const DoutPrefixProvider* dpp,
				  const cls_rgw_fsio_id& r)
{
  const auto leaf = cls_rgw_fsio_clone_name(info.bucket.marker, 'G', r,
					     head_oid);
  auto lioc = head_ioc;
  lioc.set_key(head_oid);
  ceph::buffer::list bl;
  neorados::ReadOp op;
  op.get_xattr("user.rgw.fsio.gen", &bl, nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{leaf}, lioc, std::move(op),
				nullptr, ceph::async::use_blocked[ec]);
  cls_rgw_fsio_gen gen;
  if (!ec) {
    try {
      auto it = bl.cbegin();
      decode(gen, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
  }
  rgw_raw_obj raw;
  store->getRados()->obj_to_raw(info.placement_rule,
				rgw_obj(info.bucket, key), &raw);
  librados::IoCtx ioctx;
  if (int e = rgw_init_ioctx(dpp, store->getRados()->get_rados_handle(),
			     raw.pool, ioctx); e < 0) {
    return e;
  }
  ioctx.locator_set_key(head_oid);
  return store->getRados()->fsio_collect_replaced(
    dpp, ioctx, leaf, rgw_obj(info.bucket, key), gen.manifest, gen.gc_tag,
    null_yield);
}

int RadosFSIOObject::scan_chunks(const DoutPrefixProvider* dpp, Scan* scan)
{
  *scan = {};
  const FSIOChunk* top = nullptr;	// the last chunk
  std::vector<uint64_t> below;		// the indexes found under it, descending
  cls_rgw_fsio_hdr hdr;
  if (int r = read_header(dpp, &hdr); r < 0) {
    return r;
  }
  std::vector<cls_rgw_fsio_run> extent;
  for (const auto& e : hdr.chunk_sets) {
    if (e.id == wcs && e.shadow) {
      extent = e.shadow->extent;
    }
  }
  uint64_t last = 0;
  for (const auto& run : extent) {
    last = std::max(last, run.last);
  }
  auto reserved = [&extent](uint64_t i) {
    return std::any_of(extent.begin(), extent.end(), [i](const auto& run) {
      return run.first <= i && i <= run.last;
    });
  };
  std::vector<FSIOChunk> chunks;
  for (FSIOChunk c = wgeo.locate(dpp, 0); c.index <= last;
       c = wgeo.locate(dpp, c.ofs + c.capacity)) {
    if (reserved(c.index)) {
      chunks.push_back(c);
    }
  }
  /* plan 9g:  every candidate chunk's stat in flight together, as a
   * call's pieces are (§4.5);  then the size is the end of the highest one
   * written that is not a fenced hole */
  struct Stat {
    FSIOChunk c;
    uint64_t len = 0;
    int r = 0;
  };
  std::vector<Stat> stats;
  for (const auto& c : chunks) {
    stats.push_back(Stat{c});
  }
  const uint64_t window = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_io_window");
  auto b = std::make_shared<IoBatch>();
  for (auto& st : stats) {
    const rgw_raw_obj raw = FSIOGeometry::named(st.c, info.bucket.marker, wcs);
    neorados::IOContext ioc;
    if (st.r = ioc_for(dpp, raw, &ioc); st.r < 0) {
      continue;
    }
    b->start(window);
    store->get_neorados().execute(
      neorados::Object{raw.oid}, ioc, neorados::ReadOp{}.stat(&st.len, nullptr),
      nullptr, [b, sp = &st] (sys::error_code ec) {
	sp->r = ceph::from_error_code(ec);
	b->done(sp->c.ofs, sp->r);
      });
  }
  b->wait();
  for (auto st = stats.rbegin(); st != stats.rend(); ++st) {
    const FSIOChunk* c = &st->c;
    const uint64_t len = st->len;
    if (st->r == -ENOENT) {
      continue;			// never written, or truncated away
    }
    if (st->r < 0) {
      return st->r;
    }
    const rgw_raw_obj raw = FSIOGeometry::named(*c, info.bucket.marker, wcs);
    neorados::IOContext ioc;
    if (int r = ioc_for(dpp, raw, &ioc); r < 0) {
      return r;
    }
    if (len == 0) {
      /* an empty chunk may be a fenced hole (§3.7);  a separate read,
       * since a missing attribute fails the whole op (ENODATA) */
      ceph::buffer::list fence;
      sys::error_code fec;
      store->get_neorados().execute(
	neorados::Object{raw.oid}, ioc,
	neorados::ReadOp{}.get_xattr("user.rgw.fsio.fence", &fence), nullptr,
	ceph::async::use_blocked[fec]);
      if (!fec && fence.length()) {
	continue;
      }
    }
    if (len == 0 && c->index != 0) {
      /* the recovery core 2.3:  an empty chunk is no data:  passed over
       * when the end is looked for, a hole below it, and gone with the
       * publish, which no manifest names.  The head clone is never one */
      scan->emptied.push_back(*c);
      continue;
    }
    if (!top) {
      top = c;
      scan->size = c->ofs + len;
      continue;
    }
    below.push_back(c->index);
    if (len < c->capacity) {
      scan->cut.push_back(*c);
    }
  }
  if (!top || below.size() == top->index) {
    return 0;
  }
  /* the rest below the last are holes */
  bool inside = true;
  auto ends = [&] {
    if (inside && !scan->holes.empty()) {
      scan->inside.push_back(scan->holes.holes.back());
    }
    inside = true;
  };
  bool open = false;
  for (FSIOChunk c = wgeo.locate(dpp, 0); c.index < top->index;
       c = wgeo.locate(dpp, c.ofs + c.capacity)) {
    if (!below.empty() && below.back() == c.index) {
      below.pop_back();
      if (std::exchange(open, false)) {
	ends();
      }
      continue;
    }
    scan->holes.add(c.ofs, c.capacity);
    open = true;
    inside = inside && reserved(c.index);
    /* its source had one, and a truncate empties a chunk, never removes it
     * (the recovery core 2.3):  lost.  Published as zeros, not failed */
    if (!c.hole && c.ofs < wgeo.size()) {
      ++scan->lost;
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  chunk {} of {} on {}, which its "
		    "source had, is missing:  published as zeros", c.index,
		    wcs.to_str(), head_oid);
    }
  }
  if (open) {
    ends();
  }
  return 0;
}

void RadosFSIOObject::fill_holes(const DoutPrefixProvider* dpp, Scan* scan)
{
  const size_t most = holes_max_bytes;
  size_t bytes = scan->holes.encoded().size();
  if (bytes <= most) {
    return;
  }
  auto& in = scan->inside;
  std::stable_sort(in.begin(), in.end(), [](const auto& a, const auto& b) {
    return a.len > b.len;			// the shortest last
  });
  while (bytes > most && !in.empty()) {
    /* as many as the excess is worth, at what a hole takes now */
    const size_t each = std::max<size_t>(bytes / scan->holes.holes.size(), 1);
    std::vector<uint64_t> gone;
    for (size_t n = (bytes - most) / each + 1; n && !in.empty(); --n) {
      const auto h = in.back();
      in.pop_back();
      gone.push_back(h.ofs);
      for (uint64_t ofs = h.ofs; ofs < h.end(); ) {
	scan->cut.push_back(wgeo.locate(dpp, ofs));
	ofs = scan->cut.back().ofs + scan->cut.back().capacity;
      }
    }
    std::sort(gone.begin(), gone.end());
    std::erase_if(scan->holes.holes, [&gone](const auto& h) {
      return std::binary_search(gone.begin(), gone.end(), h.ofs);
    });
    bytes = scan->holes.encoded().size();
  }
  ldpp_dout_fmt(dpp, 5, "FSIO:  {} on {}:  its holes past {} bytes of its "
		"manifest, the shortest made chunks:  {} left, {} chunks to make "
		"whole", wcs.to_str(), head_oid, most, scan->holes.holes.size(),
		scan->cut.size());
}

int RadosFSIOObject::make_whole(const DoutPrefixProvider* dpp,
				const std::vector<FSIOChunk>& cut)
{
  const auto fence_bl = fence_check();
  const uint64_t window = dpp->get_cct()->_conf.get_val<uint64_t>(
    "rgw_fsio_io_window");
  std::vector<int> res(cut.size(), 0);
  auto b = std::make_shared<IoBatch>();
  for (size_t i = 0; i < cut.size(); ++i) {
    const auto& c = cut[i];
    const rgw_raw_obj raw = FSIOGeometry::named(c, info.bucket.marker, wcs);
    neorados::IOContext ioc;
    if (res[i] = ioc_for(dpp, raw, &ioc); res[i] < 0) {
      continue;
    }
    neorados::WriteOp op;
    op.exec(::cls::rgw::method::obj_check_attrs_prefix, fence_bl);
    op.create(false);
    op.truncate(c.capacity);
    b->start(window);
    store->get_neorados().execute(
      neorados::Object{raw.oid}, ioc, std::move(op),
      [b, ofs = c.ofs, r = &res[i]] (sys::error_code ec) {
	*r = ceph::from_error_code(ec);
	b->done(ofs, *r);
      });
  }
  b->wait();
  for (size_t i = 0; i < cut.size(); ++i) {
    if (res[i] < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  making chunk {} of {} whole:  {}",
		    cut[i].index, wcs.to_str(), cpp_strerror(-res[i]));
      return res[i];
    }
  }
  return 0;
}

namespace {

/* an object's xattrs, waited for until `until`:  ETIMEDOUT, no reply by then.
 * `lost`, a test's:  not sent */
int xattrs_until(neorados::RADOS& rados, const std::string& oid,
		 const neorados::IOContext& ioc, ceph::mono_time until,
		 bool lost, bc::flat_map<std::string, ceph::buffer::list>* out)
{
  /* the read's, which may have its reply after the caller has gone */
  struct Read {
    ceph::mutex lock = ceph::make_mutex("rgw fsio xattrs_until");
    ceph::condition_variable cond;
    bool done = false;
    sys::error_code ec;
    bc::flat_map<std::string, ceph::buffer::list> xattrs;
  };
  auto rd = std::make_shared<Read>();
  if (!lost) {
    rados.execute(neorados::Object{oid}, ioc,
		  neorados::ReadOp{}.get_xattrs(&rd->xattrs), nullptr,
		  [rd] (sys::error_code ec) {
		    std::lock_guard l{rd->lock};
		    rd->ec = ec;
		    rd->done = true;
		    rd->cond.notify_all();
		  });
  }
  std::unique_lock l{rd->lock};
  while (!rd->done) {
    const auto now = ceph::mono_clock::now();
    if (now >= until) {
      return -ETIMEDOUT;
    }
    rd->cond.wait_for(l, until - now);
  }
  *out = std::move(rd->xattrs);
  return ceph::from_error_code(rd->ec);
}

} // anonymous namespace

int RadosFSIOObject::shadow_head(
  const DoutPrefixProvider* dpp, std::string* oid, neorados::IOContext* ioc,
  boost::container::flat_map<std::string, ceph::buffer::list>* xattrs,
  std::optional<ceph::mono_time> until)
{
  if (fail_attrs > 0) {
    --fail_attrs;
    return -EIO;		// test:  fail_attr_read()
  }
  const auto& marker = info.bucket.marker;
  const auto& base = counted ? inst_oid : head_oid;
  auto aioc = counted ? inst_ioc : head_ioc;
  aioc.set_key(base);
  /* plan 9g:  the role its construction recorded first;  probed, and
   * recorded, only when unknown */
  const char known_role = shadow_head_role;
  const char other = known_role == 'a' ? 'd' : 'a';
  for (const char role : {known_role ? known_role : 'd', other}) {
    boost::container::flat_map<std::string, ceph::buffer::list> x;
    const auto name = cls_rgw_fsio_clone_name(marker, role, wcs, base);
    sys::error_code ec;
    ++n_clone_reads;
    int r;
    if (until) {
      r = xattrs_until(store->get_neorados(), name, aioc, *until, lose_attrs,
		       &x);
      if (r == -ETIMEDOUT) {
	return r;
      }
    } else {
      store->get_neorados().execute(neorados::Object{name}, aioc,
				    neorados::ReadOp{}.get_xattrs(&x), nullptr,
				    ceph::async::use_blocked[ec]);
      r = ceph::from_error_code(ec);
    }
    if (r == 0 && x.count("user.rgw.fsio.pm")) {
      shadow_head_role = role;
      if (oid) {
	*oid = name;
      }
      if (ioc) {
	*ioc = aioc;
      }
      if (xattrs) {
	*xattrs = std::move(x);
      }
      return 0;
    }
  }
  ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no shadow head for {} on {}",
		wcs.to_str(), base);
  return -EIO;
}

namespace {
/* FSIO's own records, never a client's attribute (§2.6) */
bool fsio_record(const std::string& name)
{
  return name.starts_with("user.rgw.fsio.");
}
} // anonymous namespace

/* §7, A.1:  the attribute calls act on the object, not the session:
 * the head (in a versioned bucket the version it counted), every value
 * exact -- an NFS-set user-metadata value is stored with S3's terminator,
 * one stripped here (§4.6, R9) */
int RadosFSIOObject::fgetattrs(const DoutPrefixProvider* dpp, Attrs& attrs,
			       uint32_t flags)
{
  boost::container::flat_map<std::string, ceph::buffer::list> x;
  /* stage 3:  a versioned writer's session, joined on a version */
  const bool session = info.versioned() && writing && constructed;
  /* versioned, no session of its own (a reader, a writer before its
   * first write):  the version the OLH names, whose attributes every
   * change writes at once (§3.9), not the one its open is bound to;  with
   * a delete marker current, the bound one's */
  VersionTarget vt;
  const bool current = !session && counted && info.versioned() &&
    resolve_version(dpp, store, info, key.name, &vt) == 0 &&
    vt.kind != VersionTarget::Kind::MARKER && !vt.xattrs.empty();
  if (session) {
    if (int r = versioned_live_attrs(dpp, &x); r < 0) {
      return r;
    }
  } else if (current) {
    x = std::move(vt.xattrs);
  } else if (counted) {
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{inst_oid}, inst_ioc, neorados::ReadOp{}.get_xattrs(&x),
      nullptr, ceph::async::use_blocked[ec]);
    if (ec) {
      return ceph::from_error_code(ec);
    }
  } else {
    /* the head's, or the view fsio_stat chooses:  the writer's own
     * session's live attributes (§4.7 rule 13, Z3), a removed name's
     * session's, a creation's (rule 15) */
    cls_rgw_fsio_stat_op in;
    {
      std::lock_guard l{state_lock};
      if (writing && constructed) {
	in.session = wcs;
      }
    }
    in.versioned = info.versioned();
    in.xattrs = true;
    cls_rgw_fsio_stat_ret ret;
    sys::error_code ec;
    neorados::ReadOp op;
    op.exec(neorados::cls::rgw_fsio::stat(in, &ret));
    store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				  std::move(op), nullptr,
				  ceph::async::use_blocked[ec]);
    if (ec) {
      return ceph::from_error_code(ec);
    }
    ldpp_dout_fmt(dpp, 10, "fgetattrs {}:  session {} view {} xattrs {}",
		  key.name,
		  in.session ? in.session->to_str() : std::string("none"),
		  int(ret.view), xattr_names(ret.xattrs));
    for (auto& [k, v] : ret.xattrs) {
      x[k] = std::move(v);
    }
  }
  attrs.clear();
  for (auto& [k, v] : x) {
    if (fsio_record(k)) {
      continue;
    }
    if (k.starts_with(RGW_ATTR_META_PREFIX) && v.length() &&
	v[v.length() - 1] == '\0') {
      ceph::buffer::list exact;
      v.splice(0, v.length() - 1, &exact);
      v = std::move(exact);
    }
    attrs[k] = std::move(v);
  }
  return 0;
}

int RadosFSIOObject::joined_attrs(
  const DoutPrefixProvider* dpp,
  boost::container::flat_map<std::string, ceph::buffer::list>* x)
{
  x->clear();
  if (!counted) {
    /* versioned, joined on the null version:  the head's own */
    if (!info.versioned()) {
      return -ENOENT;
    }
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{head_oid}, head_ioc, neorados::ReadOp{}.get_xattrs(x),
      nullptr, ceph::async::use_blocked[ec]);
    if (!ec && x->count(RGW_ATTR_ID_TAG)) {
      return 0;
    }
    x->clear();
    /* removed since the join (§2.5a):  its attributes on its leaf clone,
     * the null version's sibling (DECISIONS 2026-12-08, (b')):  the
     * retired entry its session was built from, or, unbuilt, the one its
     * writer is bound to */
    cls_rgw_fsio_hdr hdr;
    if (read_header(dpp, &hdr) < 0) {
      return -ENOENT;
    }
    /* the header's entry by id:  cls_rgw_fsio_hdr::find() is the core's,
     * which librgw does not link */
    auto entry = [&hdr](const cls_rgw_fsio_id& id) -> const cls_rgw_fsio_chunk_set* {
      auto i = std::find_if(hdr.chunk_sets.begin(), hdr.chunk_sets.end(),
			    [&id](const auto& c) { return c.id == id; });
      return i == hdr.chunk_sets.end() ? nullptr : &*i;
    };
    const cls_rgw_fsio_chunk_set* e = entry(wcs);
    if (e && e->shadow && e->shadow->parent) {
      e = entry(*e->shadow->parent);
    }
    if (!e || e->state != cls_rgw_fsio_cs_state::RETIRED || !e->clone) {
      return -ENOENT;
    }
    auto sioc = head_ioc;
    sioc.set_key(head_oid);
    const auto sibling = cls_rgw_fsio_clone_name(info.bucket.marker, 'G',
						 *e->clone, head_oid);
    ec.clear();
    store->get_neorados().execute(
      neorados::Object{sibling}, sioc, neorados::ReadOp{}.get_xattrs(x),
      nullptr, ceph::async::use_blocked[ec]);
    if (ec) {
      x->clear();
      return -ENOENT;
    }
    return 0;
  }
  sys::error_code ec;
  store->get_neorados().execute(
    neorados::Object{inst_oid}, inst_ioc, neorados::ReadOp{}.get_xattrs(x),
    nullptr, ceph::async::use_blocked[ec]);
  if (!ec && x->count(RGW_ATTR_ID_TAG)) {
    return 0;
  }
  if (ec && ec != sys::errc::no_such_file_or_directory) {
    return ceph::from_error_code(ec);
  }
  /* removed since the join:  the head recreated with its open count
   * alone, the attributes on its sibling f(instance, r) (§2.5) */
  cls_rgw_fsio_replaced rec;
  if (int d = find_deferred(dpp, &rec); d < 0) {
    return d;
  }
  auto sioc = inst_ioc;
  sioc.set_key(inst_oid);
  const auto sibling = cls_rgw_fsio_clone_name(info.bucket.marker, 'G',
					       rec.clone, inst_oid);
  x->clear();
  ec.clear();
  store->get_neorados().execute(
    neorados::Object{sibling}, sioc, neorados::ReadOp{}.get_xattrs(x),
    nullptr, ceph::async::use_blocked[ec]);
  return ceph::from_error_code(ec);
}

int RadosFSIOObject::versioned_live_attrs(
  const DoutPrefixProvider* dpp,
  boost::container::flat_map<std::string, ceph::buffer::list>* x)
{
  /* the version the writer joined:  its session's parent */
  boost::container::flat_map<std::string, ceph::buffer::list> px;
  if (int r = joined_attrs(dpp, &px); r < 0 && r != -ENOENT) {
    return r;			// ENOENT:  a creation, no version joined
  }
  VersionTarget cur;
  if (int r = resolve_version(dpp, store, info, key.name, &cur); r < 0) {
    return r;
  }
  /* the OLH head's replaced-content records (§2.2) */
  std::map<std::string, cls_rgw_fsio_replaced_attrs> records;
  {
    ceph::buffer::list ra;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{head_oid}, head_ioc,
      neorados::ReadOp{}.get_xattr("user.rgw.fsio.ra", &ra), nullptr,
      ceph::async::use_blocked[ec]);
    if (!ec && ra.length()) {
      try {
	using ceph::decode;
	auto it = ra.cbegin();
	decode(records, it);
      } catch (const ceph::buffer::error& e) {
	return -EIO;
      }
    }
  }
  auto fields = [](const auto& xa) {
    auto a = cls_rgw_fsio::load_head_attrs(
      std::map<std::string, ceph::buffer::list>(xa.begin(), xa.end())).fields;
    auto t = xa.find(RGW_ATTR_TAGS);
    a.tags = t == xa.end() ? ceph::buffer::list{} : t->second;
    return a;
  };
  auto parent = fsio_lineage_tag(px);
  if (!counted) {
    /* joined on the null version:  the session's own, the head's content
     * replaced or gone since */
    cls_rgw_fsio_hdr hdr;
    if (int r = read_header(dpp, &hdr); r < 0) {
      return r;
    }
    for (const auto& e : hdr.chunk_sets) {
      if (e.id == wcs && e.shadow) {
	parent = e.shadow->parent_lineage_tag;
      }
    }
  }
  cls_rgw_fsio::attr_state s;
  const bool object = cur.kind != VersionTarget::Kind::MARKER;
  s.object = object;
  if (object) {
    s.head = fields(cur.xattrs);
    s.lineage_tag = cur.lineage_tag;
  }
  s.replaced = std::move(records);
  /* the head may hold a later null version by now:  its record then */
  const bool joined = parent && fsio_lineage_tag(px) == parent;
  if (joined) {
    s.replaced[*parent].parent_attrs = fields(px);
  }
  s.sessions[wcs].parent_lineage_tag = parent;
  cls_rgw_fsio::attrs_versioned_no_target(s, wcs);
  const auto live = cls_rgw_fsio::attrs_live(s, wcs);
  ldpp_dout_fmt(dpp, 10, "FSIO:  {}'s live view on {}:  joined {} ({} "
		"xattrs, lineage {}), current {} (lineage {}), records {}, "
		"replaced {}", key.name, wcs.to_str(), inst, px.size(),
		parent.value_or("none"),
		cur.kind == VersionTarget::Kind::MARKER ? std::string("marker")
							: cur.instance,
		cur.lineage_tag.value_or("none"), s.replaced.size(),
		live.replaced);
  /* the source's own xattrs, the composed attributes over them */
  *x = live.replaced && joined ? px : cur.xattrs;
  const auto base = cls_rgw_fsio::load_head_attrs(
    std::map<std::string, ceph::buffer::list>(x->begin(), x->end()));
  for (auto& [k, v] : cls_rgw_fsio::store_head_attrs(base, live.attrs)) {
    if (v) {
      (*x)[k] = std::move(*v);
    } else {
      x->erase(k);
    }
  }
  return 0;
}

int RadosFSIOObject::fgetattr(const DoutPrefixProvider* dpp,
			      const std::string& name, buffer::list& dest,
			      uint32_t flags)
{
  if (fsio_record(name)) {
    return -ENODATA;
  }
  Attrs attrs;
  if (int r = fgetattrs(dpp, attrs, flags); r < 0) {
    return r;
  }
  auto i = attrs.find(name);
  if (i == attrs.end()) {
    return -ENODATA;
  }
  dest = i->second;
  return 0;
}

int RadosFSIOObject::fsetattrs(const DoutPrefixProvider* dpp,
			       const FSIOAttrSet& set,
			       const std::set<std::string>& remove,
			       const struct rgw_call_ctx* ctx, FSIOView& guard,
			       struct stat* st_out, uint64_t* change_out,
			       uint32_t flags)
{
  Timed timed{*this, Phase::attrs};	// plan 9g
  std::unique_ptr<Bucket> bucket;
  if (int r = store->load_bucket(dpp, info.bucket, &bucket, null_yield);
      r < 0) {
    return r;
  }
  auto* fd = bucket->fsio();
  if (!fd) {
    return -ENOTSUP;
  }
  int r = fd->setattrs(dpp, key, set, remove, ctx, guard, st_out, change_out,
		       flags);
  return r;
}

/* the name-by-name calls:  user metadata only, guarded on the object as
 * read now (exact values, computed from nothing cached);  in a versioned
 * bucket, on the version its OLH names (stage 3) */
int RadosFSIOObject::head_change(const DoutPrefixProvider* dpp,
				 const FSIOAttrSet& set,
				 const std::set<std::string>& remove)
{
  for (const auto& [k, v] : set.xattrs) {
    if (!k.starts_with(RGW_ATTR_META_PREFIX) || fsio_record(k)) {
      return -EINVAL;
    }
  }
  for (const auto& k : remove) {
    if (!k.starts_with(RGW_ATTR_META_PREFIX) || fsio_record(k)) {
      return -EINVAL;
    }
  }
  std::unique_ptr<Bucket> bucket;
  if (int r = store->load_bucket(dpp, info.bucket, &bucket, null_yield);
      r < 0) {
    return r;
  }
  auto* fd = bucket->fsio();
  if (!fd) {
    return -ENOTSUP;
  }
  struct stat st{};
  FSIOView guard;
  if (int r = fd->stat_view(dpp, key, &st, nullptr, &guard, 0); r < 0) {
    return r;
  }
  int r = fd->setattrs(dpp, key, set, remove, nullptr, guard, nullptr,
		       nullptr, 0);
  return r;
}

int RadosFSIOObject::fsetattrs(const DoutPrefixProvider* dpp, Attrs& attrs,
			       uint32_t flags)
{
  FSIOAttrSet set;
  set.xattrs = attrs;
  return head_change(dpp, set, {});
}

int RadosFSIOObject::fsetattr(const DoutPrefixProvider* dpp,
			      const std::string& name,
			      const buffer::list& val, uint32_t flags)
{
  FSIOAttrSet set;
  set.xattrs[name] = val;
  return head_change(dpp, set, {});
}

int RadosFSIOObject::fremovexattr(const DoutPrefixProvider* dpp,
				  const std::string& name, uint32_t flags)
{
  return head_change(dpp, {}, {name});
}

int RadosFSIOObject::prepare_publish(const DoutPrefixProvider* dpp,
				     Prepared* p)
{
  Timed timed{*this, Phase::prepare};	// plan 9g
  /* 2:  the size from the chunks, final while the shadow is publishing;
   * the attributes and the pseudo-manifest from its shadow head, the
   * source instance's in a versioned bucket (§4.1) */
  Scan scan;
  if (int e = scan_chunks(dpp, &scan); e < 0) {
    return e;
  }
  n_lost = scan.lost;
  /* the recovery core 2.3:  chunks a truncate emptied past the end:  no
   * manifest names them.  Nobody writes the shadow while it publishes;
   * one a dead writer's late write makes again is waste, swept later */
  for (const auto& c : scan.emptied) {
    const rgw_raw_obj raw = FSIOGeometry::named(c, info.bucket.marker, wcs);
    neorados::IOContext ioc;
    if (int r = ioc_for(dpp, raw, &ioc); r < 0) {
      return r;
    }
    if (int r = exec(raw.oid, ioc, neorados::WriteOp{}.remove());
	r < 0 && r != -ENOENT) {
      return r;
    }
  }
  fill_holes(dpp, &scan);
  if (int e = make_whole(dpp, scan.cut); e < 0) {
    return e;
  }
  const uint64_t size = scan.size;
  boost::container::flat_map<std::string, ceph::buffer::list> xattrs;
  if (int r = shadow_head(dpp, nullptr, nullptr, &xattrs); r < 0) {
    return r;
  }
  /* 3:  the manifest:  the pseudo-manifest under the shadow's id */
  RGWObjManifest& m = p->m;
  try {
    auto it = xattrs["user.rgw.fsio.pm"].cbegin();
    decode(m, it);
  } catch (const ceph::buffer::error&) {
    return -EIO;
  }
  m.set_fsio(wcs, std::move(scan.holes));
  m.set_obj_size(size);
  /* the head segment's chunk holds the object up to max_head_size, as a
   * PUT's head does:  the parent's head size, kept from the pseudo-
   * manifest, would leave the head iterator's next stripe naming that
   * chunk again from its start (get_obj_iterate():  a copy, an S3 GET) */
  m.set_head_size(std::min(size, m.get_max_head_size()));
  p->size = size;
  /* the publishing identity:  the publishing record's, which the freeze
   * copied from the freezing handle's write open (§3.5, Z14, Y16) */
  std::string who;
  bool written = false, finalized = false;
  {
    cls_rgw_fsio_hdr hdr;
    if (int e = read_header(dpp, &hdr); e < 0) {
      return e;
    }
    for (const auto& e : hdr.chunk_sets) {
      if (e.id == wcs && e.publishing) {
	who = e.publishing->identity;
      }
      if (e.id == wcs && e.shadow) {
	p->parent_lineage_tag = e.shadow->parent_lineage_tag;
	written = e.shadow->data_written;
	finalized = e.shadow->finalized;
      }
    }
    p->publisher = who;
  }
  /* the bucket as it is now:  its owner and its ownership setting */
  std::unique_ptr<rgw::sal::Bucket> bucket;
  if (int e = store->load_bucket(dpp, info.bucket, &bucket, null_yield);
      e < 0) {
    return e;
  }
  p->bowner = bucket->get_info().owner;
  /* the owner and ACL a PUT by the publishing identity without ACL
   * headers gets:  the bucket's ownership setting decides (§3.5, X14) */
  ACLOwner writer, bowner;
  writer.id = who.empty() ? p->bowner : parse_owner(who);
  bowner.id = p->bowner;
  std::string why;
  if (int e = rgw::s3::create_canned_acl(
	writer, bowner, rgw::s3::get_object_ownership(bucket->get_attrs()),
	"", p->policy, why); e < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the publish's ACL for {}:  {}",
		  head_oid, why);
    return e;
  }
  /* the attribute set:  the clone's, as copy_obj() handles a source's,
   * less FSIO's records, the tags (fsio_replace_head or the instance
   * write writes them, C1, Z15), and what names or derives from the
   * replaced content (Z26;  §6.1:  a publish is uncompressed) */
  static const std::set<std::string> dropped{
    RGW_ATTR_MANIFEST, RGW_ATTR_ID_TAG, RGW_ATTR_TAIL_TAG, "refcount",
    RGW_ATTR_LINEAGE_TAG,		// R5:  a publish is new content
    RGW_ATTR_PG_VER, RGW_ATTR_SOURCE_ZONE, RGW_ATTR_TAGS,
    RGW_ATTR_ETAG, RGW_ATTR_CKSUM, RGW_ATTR_BLAKE3, RGW_ATTR_SHARE_MANIFEST,
    RGW_ATTR_COMPRESSION,
    RGW_ATTR_CLOUD_TIER_TYPE, RGW_ATTR_RESTORE_STATUS, RGW_ATTR_RESTORE_TYPE,
    RGW_ATTR_RESTORE_TIME, RGW_ATTR_RESTORE_EXPIRY_DATE,
    RGW_ATTR_RESTORE_VERSIONED_EPOCH,
    /* a published object is not appendable:  an S3 append writes under
     * the manifest's prefix and would merge into the pseudo-manifest's
     * rules, naming clones never written (as copy_obj() copies the data
     * of an appendable source) */
    RGW_ATTR_APPEND_PART_NUM};
  auto& attrs = p->attrs;
  for (auto& [k, v] : xattrs) {
    if (k.starts_with("user.rgw.fsio.") || dropped.count(k)) {
      continue;
    }
    attrs[k] = v;
  }
  RGWRados::erase_copy_source_attrs(attrs,
				    bucket->get_info().versioning_enabled());
  /* the tags the content had, for a tracking-only head (Z15) */
  if (auto t = xattrs.find(RGW_ATTR_TAGS); t != xattrs.end()) {
    p->clone_tags = t->second;
  }
  if (int e = store->get_sync_policy_handler(dpp, std::nullopt, info.bucket,
					     &p->sync, null_yield); e < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the sync policy for {}:  {}",
		  info.bucket, cpp_strerror(-e));
    return e;
  }
  p->policy.encode(attrs[RGW_ATTR_ACL]);
  /* the strict publish mtime (A.5;  DECISIONS 2026-12-22, W4):  max(now,
   * its last write + 1 ns, the record's + 1 ns), and above the head's by the
   * CLS head write's check and resend;  S3's Last-Modified is the
   * publish's (A.4) */
  ceph::real_time recorded;		// the recovery core 2.4:  past the record
  if (auto i = xattrs.find("user.rgw.fsio.rec"); i != xattrs.end()) {
    try {
      cls_rgw_fsio_record rec;
      auto it = i->second.cbegin();
      decode(rec, it);
      recorded = rec.mtime;
      /* a finalize's shadow has a dead writer's writes too, which its record
       * may not (D-13) */
      p->sole_recorder = rec.recorded_only_by(h) && !finalized;
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
  }
  /* §3.5, A.4:  the session's last data write, its record's time */
  if (written && !ceph::real_clock::is_zero(recorded)) {
    p->last_write = recorded;
  }
  p->mtime = std::max({ceph::real_clock::now(),
		       wmtime + std::chrono::nanoseconds(1),
		       recorded + std::chrono::nanoseconds(1)});
  /* the ETag by the SAL's rule (§3.5, E1):  the content's MD5, read
   * through this handle up to the scanned size;  under rgw_non_md5_etag,
   * RGW's opaque form with the shadow's id */
  std::string etag;
  if (dpp->get_cct()->_conf->rgw_non_md5_etag) {
    const auto ts = ceph::real_clock::to_timespec(p->mtime);
    etag = rgw_make_opaque_etag(
      wcs.to_str(), uint64_t(ts.tv_sec) * 1000000000ull + ts.tv_nsec);
  } else {
    {
      std::lock_guard l{state_lock};
      rec_size = size;		// what the reads below may reach
    }
    if (int e = rgw::sal::fsio_content_md5(dpp, *this, size, &etag); e < 0) {
      return e;
    }
  }
  attrs[RGW_ATTR_ETAG].append(etag);
  return 0;
}

/* the sync policy's decision for tags as they will be kept (§3.5, C1) */
int RadosFSIOObject::replication_status(const DoutPrefixProvider* dpp,
					const Prepared& p,
					const ceph::buffer::list& tags,
					std::map<std::string, ceph::buffer::list>* attrs)
{
  RGWObjTags obj_tags;
  if (tags.length()) {
    try {
      auto ti = tags.cbegin();
      obj_tags.decode(ti);
    } catch (const ceph::buffer::error&) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  undecodable tags on {}", head_oid);
      return -EIO;
    }
  }
  attrs->erase(RGW_ATTR_OBJ_REPLICATION_STATUS);
  if (p.sync && p.sync->bucket_exports_object(key.name, obj_tags)) {
    (*attrs)[RGW_ATTR_OBJ_REPLICATION_STATUS].append("PENDING");
  }
  return 0;
}

int RadosFSIOObject::publish(const DoutPrefixProvider* dpp)
{
  /* 1:  the hint first, naming the leaf clone the replaced content will
   * be kept under (§3.5) */
  const cls_rgw_fsio_id r{ceph::util::generate_random_number<uint64_t>(),
			  ceph::util::generate_random_number<uint64_t>()};
  if (int e = publish_hint(dpp, true, r); e < 0) {
    return e;
  }
  Prepared p;
  if (int e = prepare_publish(dpp, &p); e < 0) {
    publish_hint(dpp, false, r);
    return e;
  }
  auto& m = p.m;
  auto& attrs = p.attrs;
  /* §3.5, §4.6:  the CLS head write writes the head's attributes, the
   * attribute core's;  RGW's write, after it, must not */
  std::erase_if(attrs, [](const auto& a) {
    return cls_rgw_fsio::is_head_attr(a.first);
  });
  const auto size = p.size;
  auto mtime = p.mtime;
  const auto& policy = p.policy;
  const auto& bowner_id = p.bowner;
  const auto& marker = info.bucket.marker;
  auto aioc = head_ioc;
  aioc.set_key(head_oid);
  const auto until = ceph::mono_clock::now() +
    dpp->get_cct()->_conf.get_val<std::chrono::seconds>("rgw_fsio_publish_wait");
  /* 4:  the head write, atomic so it sets the ID tag and carries the
   * guard;  ECANCELED is an S3 write since RGW read the head, or a tag
   * write since this try read the tags:  read again and publish over it,
   * last writer wins (§3.5) */
  fsio_publish_spec spec{h, wcs, r};
  spec.owner = to_string(policy.get_owner().id);
  spec.now = ceph::real_clock::now();
  spec.last_write = p.last_write;
  cls_rgw_fsio_replace_ret ret;
  int w = -ECANCELED;
  for (int t = 0; t < 3 && w == -ECANCELED; ++t) {
    /* §3.5, C1:  the tags the publish will keep, by the CLS's rule, so
     * the replication status is decided on them;  the head write fails
     * with ECANCELED if they changed */
    {
      boost::container::flat_map<std::string, ceph::buffer::list> ha;
      sys::error_code ec;
      store->get_neorados().execute(
	neorados::Object{head_oid}, head_ioc,
	neorados::ReadOp{}.get_xattrs(&ha), nullptr,
	ceph::async::use_blocked[ec]);
      if (ec) {
	publish_hint(dpp, false, r);
	return ceph::from_error_code(ec);
      }
      const auto ht = ha.find(RGW_ATTR_TAGS);
      std::map<std::string, cls_rgw_fsio_replaced_attrs> replaced;
      if (auto ra = ha.find("user.rgw.fsio.ra"); ra != ha.end()) {
	try {
	  auto i = ra->second.cbegin();
	  ceph::decode(replaced, i);
	} catch (const ceph::buffer::error&) {
	  publish_hint(dpp, false, r);
	  return -EIO;
	}
      }
      spec.expected_tags = fsio_publish_tags(
	fsio_lineage_tag(ha),
	ht != ha.end() ? ht->second : ceph::buffer::list{}, replaced,
	p.parent_lineage_tag);
      spec.declared = {};
      if (int e = add_declared_kept_readers(dpp, ha, wcs, &spec.declared); e < 0) {
	publish_hint(dpp, false, r);
	return e;
      }
    }
    if (int e = replication_status(dpp, p, *spec.expected_tags, &attrs);
	e < 0) {
      publish_hint(dpp, false, r);
      return e;
    }
    if (tags_read) {
      tags_read(*spec.expected_tags);
    }
    w = publish_wait(dpp, until, [&] {
      RGWObjectCtx octx(store);
      const rgw_obj obj(info.bucket, key);
      octx.set_atomic(obj, true);
      RGWRados::Object target(store->getRados(), info, octx, obj);
      target.set_fsio_origin(origin);
      RGWRados::Object::Write wr(&target);
      const std::string tag = gen_rand_alphanumeric(dpp->get_cct(), 32);
      wr.meta.manifest = &m;
      wr.meta.flags = PUT_OBJ_CREATE;
      /* as RGW's PUT:  in a suspended bucket the head write links the
       * null version, over a delete marker too (§2.5a, 8i);  in an
       * unversioned one it is no versioned op */
      wr.meta.olh_epoch = 0;
      wr.meta.set_mtime = mtime;
      wr.meta.mtime = &mtime;
      wr.meta.ptag = &tag;
      wr.meta.modify_tail = true;	// a content write:  a new tail tag
      wr.meta.owner = policy.get_owner();
      wr.meta.bucket_owner = bowner_id;
      wr.meta.fsio_publish = &spec;
      wr.meta.fsio_published = &ret;
      req_context rctx{dpp, null_yield, nullptr};
      jspan_context trace(false, false);
      int r = wr.write_meta(size, size, attrs, rctx, trace);
      if (r == 0 && wr.meta.canceled) {
	/* RGW returns a head write its op failed with ECANCELED as a lost
	 * race, 0;  for the publish it did not apply */
	r = -ECANCELED;
      }
      return r;
    });
  }
  if (w == 0 && created_head) {
    /* §4.4, A.5:  a file's first publish lists it:  its directory's
     * entries changed, for the other gateways */
    const auto slash = key.name.rfind('/');
    store->getRados()->fsio_notify_change(
      info.bucket, slash == std::string::npos ? std::string_view{} :
      std::string_view{key.name}.substr(0, slash), std::nullopt, origin);
  }
  if (w == 0 && lose_reply) {
    w = -ETIMEDOUT;		// test:  applied, its reply lost
  }
  if (w == -ETIMEDOUT || w == -ECONNRESET) {
    /* 5, W21:  no reply to read:  decide as the expirer would for this
     * hint.  A chunk-set entry naming r owns the replaced content;  else
     * a leaf clone f(head, r) that exists was born drained */
    cls_rgw_fsio_hdr hdr;
    bool owned = false;
    if (read_header(dpp, &hdr) == 0) {
      for (const auto& e : hdr.chunk_sets) {
	owned = owned || (e.clone && *e.clone == r);
      }
    }
    if (!owned) {
      uint64_t len = 0;
      sys::error_code ec;
      store->get_neorados().execute(
	neorados::Object{cls_rgw_fsio_clone_name(marker, 'G', r, head_oid)},
	aioc, neorados::ReadOp{}.stat(&len, nullptr), nullptr,
	ceph::async::use_blocked[ec]);
      if (!ec) {
	collect_leaf(dpp, r);
      }
    }
    /* whether it published:  the head's manifest names this shadow */
    ceph::buffer::list mbl;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{head_oid}, head_ioc,
      neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &mbl), nullptr,
      ceph::async::use_blocked[ec]);
    bool published = false;
    if (!ec) {
      try {
	RGWObjManifest hm;
	auto it = mbl.cbegin();
	decode(hm, it);
	const auto& rules = hm.get_rules();
	published = !rules.empty() && rules.begin()->second.fsio == wcs;
      } catch (const ceph::buffer::error&) {}
    }
    publish_hint(dpp, false, r);
    ldpp_dout_fmt(dpp, 1, "FSIO:  the publish of {} on {} had no reply:  {}",
		  wcs.to_str(), head_oid,
		  (published ? "published" : "not published"));
    if (published) {
      log_publish(dpp, {}, &p);		// no reply:  no alias (A.5)
    }
    return published ? 0 : -EAGAIN;
  }
  if (w < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the publish of {} on {}:  {}",
		  wcs.to_str(), head_oid, cpp_strerror(-w));
    publish_hint(dpp, false, r);
    /* the tries or the wait spent:  the caller may try again (W13) */
    return (w == -ECANCELED || w == -ERR_BUSY_RESHARDING || w == -EAGAIN)
      ? -EAGAIN : w;
  }
  /* 5:  the replaced content's GC after the reply, when it was born
   * drained;  a retired chunk-set entry owns it otherwise (§2.2) */
  if (ret.born_drained) {
    collect_leaf(dpp, r);
  }
  log_publish(dpp, {}, &p);
  {
    std::lock_guard l{state_lock};
    published = FSIOPublished{mtime, ret.prior_mtime, p.sole_recorder};
  }
  if (ret.drained) {
    drain(dpp, *ret.drained);
    publish_hint(dpp, false, r);
  } else {
    unhint = r;			// §4.3:  with the open hint, if it goes next
  }
  return 0;
}

int RadosFSIOObject::instance_obj(const std::string& instance,
				  std::string* oid, neorados::IOContext* ioc)
{
  rgw_raw_obj raw;
  store->getRados()->obj_to_raw(info.placement_rule,
				rgw_obj(info.bucket, rgw_obj_key(key.name, instance)),
				&raw);
  *oid = raw.oid;
  try {
    *ioc = rgw::init_iocontext(&*ndp, store->get_neorados(), raw.pool,
			       ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  return 0;
}

int RadosFSIOObject::instance_hint(const DoutPrefixProvider* dpp, bool add,
				   cls_rgw_fsio_hint_kind kind,
				   const std::string& instance,
				   const cls_rgw_fsio_handle& who)
{
  cls_rgw_fsio_hint_op in;
  in.hint.kind = kind;
  in.hint.target = cls_rgw_fsio_hint_target::INSTANCE_HEAD;
  in.hint.bucket = info.bucket;
  in.hint.key = rgw_obj_key(key.name, instance);
  in.hint.incarnation = who.incarnation;
  in.hint.handle = who.handle;
  neorados::IOContext ioc;
  if (int r = instance_obj(instance, &in.oid, &ioc); r < 0) {
    return r;
  }
  const auto shards = static_cast<uint32_t>(
    dpp->get_cct()->_conf.get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  neorados::WriteOp op;
  if (add) {
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
  } else {
    op.exec(neorados::cls::rgw_fsio::state_index_remove(in));
  }
  int r = exec(rgw::fsio::state_index_shard_oid(
		 rgw::fsio::state_index_shard(in.oid, shards)),
	       store->getRados()->fsio_state_index_ioc(), std::move(op));
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  {} a hint of {}.{} on {}:  {}",
		  (add ? "adding" : "removing"), who.incarnation, who.handle,
		  in.oid, cpp_strerror(-r));
  }
  return r;
}

int RadosFSIOObject::shadow_readers(const DoutPrefixProvider* dpp,
				    const cls_rgw_fsio_id& id,
				    bc::flat_set<cls_rgw_fsio_handle>* readers,
				    cls_rgw_fsio_expired* declared)
{
  boost::container::flat_map<std::string, ceph::buffer::list> attrs;
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				neorados::ReadOp{}.get_xattrs(&attrs), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec) {
    return ceph::from_error_code(ec);
  }
  static const std::string opens = "user.rgw.fsio.m.";
  for (const auto& [k, v] : attrs) {
    if (!k.starts_with(opens)) {
      continue;
    }
    cls_rgw_fsio_opens o;
    try {
      auto it = v.cbegin();
      decode(o, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    const auto inc = std::stoull(k.substr(opens.size()), nullptr, 16);
    for (const auto& [hdl, ho] : o.handles) {
      auto c = ho.chunk_sets.find(id);
      /* §4.1, C8 (b):  a closed writer's kept count is no reader:  the
       * publish removes it */
      const uint32_t own = c == ho.chunk_sets.end() ? 0 :
	c->second.readers - (ho.kept_reader == id ? 1 : 0);
      if (own) {
	readers->insert(cls_rgw_fsio_handle{inc, hdl});	// readers only (W7)
      }
    }
  }
  return add_declared_kept_readers(dpp, attrs, id, declared);
}

int RadosFSIOObject::place(const DoutPrefixProvider* dpp,
			   cls_rgw_fsio_intent* intent)
{
  rgw_obj_key k(key.name);
  store->getRados()->gen_rand_obj_instance_name(&k);
  intent->instance = k.instance;
  intent->token = gen_rand_alphanumeric(dpp->get_cct(), 24);
  /* stage 3 (§4.2 step 2, F2):  the version the publish displaces, the
   * one the OLH names now, recorded by the leave before step 3a tags it */
  intent->displaced.clear();
  {
    VersionTarget vt;
    if (resolve_version(dpp, store, info, key.name, &vt) == 0) {
      intent->displaced = displaced_of(dpp, store, info, key.name, vt);
    }
  }
  placed = intent->instance;
  if (int r = instance_hint(dpp, true, cls_rgw_fsio_hint_kind::PUBLISH,
			    intent->instance, h); r < 0) {
    return r;
  }
  std::string oid;
  neorados::IOContext ioc;
  int r = instance_obj(intent->instance, &oid, &ioc);
  if (r == 0) {
    /* §4.2 step 1, Z9:  absent to S3 (tracking-only), not in the index */
    ceph::buffer::list claim;
    claim.append(intent->token);
    neorados::WriteOp op;
    op.create(true);
    op.setxattr("user.rgw.fsio.claim", std::move(claim));
    r = exec_head(oid, ioc, std::move(op));
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the placeholder for {} of {}:  {}",
		  intent->instance, head_oid, cpp_strerror(-r));
    instance_hint(dpp, false, cls_rgw_fsio_hint_kind::PUBLISH,
		  intent->instance, h);
  }
  return r;
}

void RadosFSIOObject::unplace(const DoutPrefixProvider* dpp,
			      const cls_rgw_fsio_intent& intent,
			      const std::string& claim)
{
  std::string oid;
  neorados::IOContext ioc;
  if (instance_obj(intent.instance, &oid, &ioc) == 0) {
    ceph::buffer::list c;
    c.append(claim);
    neorados::WriteOp op;
    op.cmpxattr("user.rgw.fsio.claim", neorados::cmp_op::eq, c);
    op.remove();
    exec(oid, ioc, std::move(op));	// gone or not held:  nothing to do
  }
  instance_hint(dpp, false, cls_rgw_fsio_hint_kind::PUBLISH, intent.instance,
		h);
}

void RadosFSIOObject::cleanup_versioned(const DoutPrefixProvider* dpp,
					const cls_rgw_fsio_intent& intent,
			      const bc::flat_set<cls_rgw_fsio_handle>& readers)
{
  /* V4:  while a chunk-set entry names the instance the placeholder is
   * the expirer's to resolve, and the publish hint stays (H1).  So where
   * the head cannot be read:  the placeholder gone, resolve_own() takes the
   * version for one written and removed, and its data goes */
  cls_rgw_fsio_hdr hdr;
  const int r = fail_release ? -EIO : read_header(dpp, &hdr);
  if (r < 0 && r != -ENOENT && r != -ENODATA) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  {} not read:  the placeholder of {} and its "
		  "hint kept:  {}", head_oid, intent.instance, cpp_strerror(-r));
    return;
  }
  for (const auto& e : hdr.chunk_sets) {
    if ((e.instance && *e.instance == intent.instance) ||
	(e.publishing && e.publishing->instance == intent.instance)) {
      return;
    }
  }
  for (const auto& r : readers) {		// H3f:  first its readers' hints
    instance_hint(dpp, false, cls_rgw_fsio_hint_kind::OPEN,
		  intent.instance, r);
  }
  unplace(dpp, intent, "aborted");
}

int RadosFSIOObject::release_versioned(const DoutPrefixProvider* dpp,
				       const cls_rgw_fsio_intent& intent,
			      const bc::flat_set<cls_rgw_fsio_handle>& readers)
{
  std::string oid;
  neorados::IOContext ioc;
  if (int r = instance_obj(intent.instance, &oid, &ioc); r < 0) {
    return r;
  }
  /* W10:  its own claim aborted first, so no instance write can follow */
  ceph::buffer::list token, aborted;
  token.append(intent.token);
  aborted.append("aborted");
  neorados::WriteOp op;
  op.cmpxattr("user.rgw.fsio.claim", neorados::cmp_op::eq, token);
  op.setxattr("user.rgw.fsio.claim", std::move(aborted));
  if (int r = exec_head(oid, ioc, std::move(op)); r == 0) {
    neorados::WriteOp rop;
    rop.exec(neorados::cls::rgw_fsio::publish_release(
	       cls_rgw_fsio_cs_op{h, wcs}));
    if (int e = fail_release ? -EIO :
	exec_head(head_oid, head_ioc, std::move(rop)); e < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_publish_release of {}:  {}",
		    wcs.to_str(), cpp_strerror(-e));
    }
  }
  /* aborted already:  the expirer owns the shadow, and this cleans up */
  cleanup_versioned(dpp, intent, readers);
  return 0;
}

int RadosFSIOObject::publish_versioned(const DoutPrefixProvider* dpp,
				       const cls_rgw_fsio_intent& intent_in,
				       uint64_t epoch)
{
  auto intent = intent_in;		// step 3a may move what it displaces
  std::string ioid;
  neorados::IOContext iioc;
  if (int r = instance_obj(intent.instance, &ioid, &iioc); r < 0) {
    return r;
  }
  /* 3:  the readers bound to the shadow, each hinted on the new instance
   * head before the open count names it (H3) */
  bc::flat_set<cls_rgw_fsio_handle> readers;
  Prepared p;
  int e = shadow_readers(dpp, wcs, &readers, &p.declared);
  for (auto i = readers.begin(); e == 0 && i != readers.end(); ++i) {
    e = instance_hint(dpp, true, cls_rgw_fsio_hint_kind::OPEN,
		      intent.instance, *i);
  }
  if (e == 0) {
    e = prepare_publish(dpp, &p);
  }
  /* 3a (stage 3):  the displacement tag, then the attributes, by the
   * attribute core, from the displaced version, the version the session
   * joined and the session's record (§3.5's table) */
  bool tagged = false;
  if (e == 0 && !intent.displaced.empty()) {
    e = displace(dpp, intent, intent.displaced);
    tagged = e == 0;
  }
  /* the version current as the attributes are read with it:  the link's
   * expectation (§4.2), which must name the version they are read from */
  if (e == 0) {
    e = settle_displaced(dpp, intent, &p, &tagged);
  }
  ceph::buffer::list tags = p.clone_tags;
  if (e == 0) {
    e = versioned_publish_attrs(dpp, intent.displaced, &p, &tags);
  }
  if (e == 0) {
    e = replication_status(dpp, p, tags, &p.attrs);
  }
  if (e < 0) {
    if (tagged) {
      undisplace(dpp, intent, intent.displaced);
    }
    release_versioned(dpp, intent, readers);
    return e;
  }
  /* 4:  the instance write is the publish:  guarded by the claim, its post
   * ops the claim's removal, the open count and the tags (§3, Z6) */
  fsio_instance_spec ispec;
  ispec.token = intent.token;
  ispec.tags = tags;
  if (!readers.empty()) {
    cls_rgw_fsio_ocnt n;
    n.holders = readers;
    encode(n, ispec.ocnt.emplace());
  }
  const auto until = ceph::mono_clock::now() +
    dpp->get_cct()->_conf.get_val<std::chrono::seconds>("rgw_fsio_publish_wait");
  const rgw_obj obj(info.bucket, rgw_obj_key(key.name, intent.instance));
  int w = 0;
  if (lose_instance != 2) {
    w = publish_wait(dpp, until, [&] {
      RGWObjectCtx octx(store);
      octx.set_atomic(obj, true);
      RGWRados::Object target(store->getRados(), info, octx, obj);
      target.set_fsio_origin(origin);
      RGWRados::Object::Write wr(&target);
      const std::string tag = gen_rand_alphanumeric(dpp->get_cct(), 32);
      wr.meta.manifest = &p.m;
      wr.meta.flags = PUT_OBJ_CREATE;
      wr.meta.set_mtime = p.mtime;
      wr.meta.mtime = &p.mtime;
      wr.meta.ptag = &tag;
      wr.meta.modify_tail = true;	// a content write:  a new tail tag
      wr.meta.owner = p.policy.get_owner();
      wr.meta.bucket_owner = p.bowner;
      wr.meta.fsio_instance = &ispec;
      req_context rctx{dpp, null_yield, nullptr};
      jspan_context trace(false, false);
      int r = wr.write_meta(p.size, p.size, p.attrs, rctx, trace);
      if (r == 0 && wr.meta.canceled) {
	r = -ECANCELED;		// the claim not held, or no placeholder
      }
      return r;
    });
  }
  if (lose_instance) {
    w = -ETIMEDOUT;		// test:  its reply lost
  }
  if (w < 0) {
    /* the instance head decides:  the claim still the token, not written,
     * so it releases;  an ID tag, written, so it completes;  otherwise
     * the claim was aborted and the expirer owns the shadow (§4.2) */
    boost::container::flat_map<std::string, ceph::buffer::list> ia;
    const auto ec = read_version(ioid, iioc, &ia);
    const auto c = ia.find("user.rgw.fsio.claim");
    if (!ec && c != ia.end() && c->second.to_str() == intent.token) {
      if (tagged) {
	undisplace(dpp, intent, intent.displaced);
      }
      release_versioned(dpp, intent, readers);
      /* not written:  the caller may try again (W13) */
      return (w == -ERR_BUSY_RESHARDING || w == -EAGAIN || w == -ETIMEDOUT)
	? -EAGAIN : w;
    }
    if (ec || !ia.count(RGW_ATTR_ID_TAG)) {
      cleanup_versioned(dpp, intent, readers);
      return w;
    }
  }
  if (instance_written) {
    instance_written();
  }
  return complete_versioned(dpp, intent, epoch, until, p, tags);
}

int RadosFSIOObject::displace(const DoutPrefixProvider* dpp,
			      const cls_rgw_fsio_intent& intent,
			      const std::string& inst)
{
  std::string oid;
  neorados::IOContext ioc;
  if (int r = instance_obj(inst, &oid, &ioc); r < 0) {
    return r;
  }
  ceph::buffer::list token;
  token.append(intent.token);
  for (int t = 0; t < 5; ++t) {
    boost::container::flat_map<std::string, ceph::buffer::list> x;
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{oid}, ioc,
				  neorados::ReadOp{}.get_xattrs(&x), nullptr,
				  ceph::async::use_blocked[ec]);
    if (ec == sys::errc::no_such_file_or_directory) {
      return 0;				// removed since:  nothing to displace
    }
    if (ec) {
      return ceph::from_error_code(ec);
    }
    /* the tag it replaces:  none, or a dead publish's (DECISIONS
     * 2026-12-06) */
    ceph::buffer::list was;
    if (auto d = x.find("user.rgw.fsio.displaced_by"); d != x.end()) {
      /* G6:  another publish displaces it;  a resend of this one's, done */
      if (d->second.contents_equal(token)) {
	return 0;
      }
      if (!stale_tag_of(dpp, store, info, key.name, x)) {
	return -CLS_RGW_ERR_FSIO_BUSY;
      }
      was = d->second;
    }
    auto i = x.find(RGW_ATTR_ID_TAG);
    if (i == x.end()) {
      return 0;				// tracking-only:  no version to hold
    }
    /* G1:  guarded on its ID tag, so it never creates or reveals a head;
     * an absent displaced_by compares as empty */
    ceph::buffer::list idt;
    idt.append(gen_rand_alphanumeric(dpp->get_cct(), 32));
    idt.append('\0');			// as RGW writes RGW_ATTR_ID_TAG
    neorados::WriteOp op;
    op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, i->second);
    op.cmpxattr("user.rgw.fsio.displaced_by", neorados::cmp_op::eq, was);
    op.setxattr("user.rgw.fsio.displaced_by", ceph::buffer::list(token));
    op.setxattr(RGW_ATTR_ID_TAG, std::move(idt));
    const int r = exec_head(oid, ioc, std::move(op));
    if (r == -ECANCELED) {
      continue;				// changed since the read:  read again
    }
    return r;
  }
  return -CLS_RGW_ERR_FSIO_BUSY;
}

int RadosFSIOObject::settle_displaced(const DoutPrefixProvider* dpp,
				      cls_rgw_fsio_intent& intent,
				      Prepared* p, bool* tagged)
{
  for (int t = 0; t < 3; ++t) {
    p->expect = olh_current(dpp);
    if (!p->expect) {
      return -EIO;			// logged
    }
    std::string want;
    if (!p->expect->exists) {
      /* no OLH entry:  the head itself, a plain null version if it holds
       * content (written while suspended), else no version */
      VersionTarget vt;
      if (int r = resolve_version(dpp, store, info, key.name, &vt); r < 0) {
	return r;
      }
      want = displaced_of(dpp, store, info, key.name, vt);
    } else {
      if (p->expect->delete_marker) {
	VersionTarget vt;
	vt.kind = VersionTarget::Kind::MARKER;
	want = displaced_of(dpp, store, info, key.name, vt);
      } else {
	want = p->expect->key.instance.empty() ? std::string("null") :
	  p->expect->key.instance;
      }
    }
    if (want == intent.displaced) {
      return 0;
    }
    ldpp_dout_fmt(dpp, 5, "FSIO:  {} of {} displaces {}, not {}, linked "
		  "since its leave", intent.instance, head_oid,
		  want.empty() ? "no version" : want, intent.displaced);
    if (*tagged) {
      undisplace(dpp, intent, intent.displaced);
      *tagged = false;
    }
    /* G2:  recorded before tagged */
    cls_rgw_fsio_retarget_op rin;
    rin.caller = h;
    rin.cs = wcs;
    rin.displaced = want;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::retarget(rin));
    if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
      return r;
    }
    intent.displaced = want;
    if (!want.empty()) {
      /* held by another publish (G6):  BUSY, never linked over a version
       * its attributes were not derived from (DECISIONS 2026-12-08) */
      if (int r = displace(dpp, intent, want); r < 0) {
	return r;
      }
      *tagged = true;
    }
  }
  return 0;
}

std::optional<rgw_bucket_olh_current> RadosFSIOObject::olh_current(
  const DoutPrefixProvider* dpp)
{
  rgw_bucket_olh_entry e;
  rgw_bucket_olh_current c;		// nothing current (DECISIONS 2026-12-08)
  if (int r = store->getRados()->bi_get_olh(
	dpp, info, rgw_obj(info.bucket, rgw_obj_key(key.name)), &e,
	null_yield); r == -ENOENT) {
    return c;
  } else if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the OLH entry of {}:  {}", key.name,
		  cpp_strerror(-r));
    return std::nullopt;
  }
  if (!e.exists) {
    return c;
  }
  c.exists = true;
  c.key = e.key;
  c.delete_marker = e.delete_marker;
  return c;
}

void RadosFSIOObject::undisplace(const DoutPrefixProvider* dpp,
				 const cls_rgw_fsio_intent& intent,
				 const std::string& inst)
{
  std::string oid;
  neorados::IOContext ioc;
  if (instance_obj(inst, &oid, &ioc) < 0) {
    return;
  }
  ceph::buffer::list token;
  token.append(intent.token);
  neorados::WriteOp op;
  op.cmpxattr("user.rgw.fsio.displaced_by", neorados::cmp_op::eq, token);
  op.rmxattr("user.rgw.fsio.displaced_by");
  if (int r = exec_head(oid, ioc, std::move(op));
      r < 0 && r != -ECANCELED && r != -ENOENT && r != -ENODATA) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  clearing the displacement tag on {} "
		  "of {}:  {}", inst, head_oid, cpp_strerror(-r));
  }
}

int RadosFSIOObject::versioned_publish_attrs(const DoutPrefixProvider* dpp,
					     const std::string& displaced,
					     Prepared* p,
					     ceph::buffer::list* tags)
{
  auto read = [&](const std::string& oid, const neorados::IOContext& ioc,
		  boost::container::flat_map<std::string, ceph::buffer::list>* x) {
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{oid}, ioc,
				  neorados::ReadOp{}.get_xattrs(x), nullptr,
				  ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  };
  /* the version the session joined (its parent), read once, from its
   * sibling once removed (§2.5) */
  boost::container::flat_map<std::string, ceph::buffer::list> px, dx;
  if (int r = joined_attrs(dpp, &px); r < 0 && r != -ENOENT) {
    return r;
  }
  if (!displaced.empty()) {
    std::string oid;
    neorados::IOContext ioc;
    if (int r = instance_obj(displaced, &oid, &ioc); r < 0) {
      return r;
    }
    sys::error_code ec;
    ceph::real_time dm;
    neorados::ReadOp op;
    op.get_xattrs(&dx);
    op.stat(nullptr, &dm);
    store->get_neorados().execute(neorados::Object{oid}, ioc, std::move(op),
				  nullptr, ceph::async::use_blocked[ec]);
    if (ec) {
      dx.clear();
    } else {
      p->displaced_mtime = dm;
    }
  }
  std::map<std::string, cls_rgw_fsio_replaced_attrs> records;
  {
    ceph::buffer::list ra;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{head_oid}, head_ioc,
      neorados::ReadOp{}.get_xattr("user.rgw.fsio.ra", &ra), nullptr,
      ceph::async::use_blocked[ec]);
    if (!ec && ra.length()) {
      try {
	using ceph::decode;
	auto it = ra.cbegin();
	decode(records, it);
      } catch (const ceph::buffer::error&) {
	return -EIO;
      }
    }
  }
  auto fields = [](const auto& xa) {
    auto a = cls_rgw_fsio::load_head_attrs(
      std::map<std::string, ceph::buffer::list>(xa.begin(), xa.end())).fields;
    auto t = xa.find(RGW_ATTR_TAGS);
    a.tags = t == xa.end() ? ceph::buffer::list{} : t->second;
    return a;
  };
  cls_rgw_fsio::attr_state s;
  /* a delete marker current counts as no version (2026-11-30, as a DELETE
   * unversioned):  the version it tagged is held, not the base */
  const bool marker = p->expect && p->expect->delete_marker;
  if (dx.count(RGW_ATTR_ID_TAG) && !marker) {
    s.object = true;
    s.head = fields(dx);
    s.lineage_tag = fsio_lineage_tag(dx);
  }
  s.replaced = std::move(records);
  const auto& parent = p->parent_lineage_tag;
  /* the head may hold a later null version by now:  its record then */
  const bool joined = parent && fsio_lineage_tag(px) == parent;
  if (joined) {
    s.replaced[*parent].parent_attrs = fields(px);
  }
  auto& sa = s.sessions[wcs];
  sa.parent_lineage_tag = parent;
  sa.last_write = p->last_write;
  cls_rgw_fsio::attrs_versioned_no_target(s, wcs);
  const auto displaced_lineage = s.lineage_tag;
  const auto out = cls_rgw_fsio::attrs_publish(s, wcs, p->publisher, p->mtime,
					       std::string{});
  const auto base = cls_rgw_fsio::load_head_attrs(p->attrs);
  for (auto& [k, v] : cls_rgw_fsio::store_head_attrs(base, out.attrs)) {
    if (v) {
      p->attrs[k] = std::move(*v);
    } else {
      p->attrs.erase(k);
    }
  }
  /* the tags the instance write's post op writes (§3.5, C1) */
  *tags = out.attrs.tags;
  p->attrs.erase(RGW_ATTR_TAGS);
  /* a session joined on the null version cloned the OLH head's xattrs:
   * the OLH's own are not the version's */
  std::erase_if(p->attrs, [](const auto& kv) {
    return kv.first.starts_with(RGW_ATTR_OLH_PREFIX);
  });
  ldpp_dout_fmt(dpp, 10, "FSIO:  the versioned publish of {} over {}:  "
		"replaced {}, parent {}, joined read {} ({} xattrs), displaced "
		"read {} ({} xattrs, lineage {}), records {}, mode {}",
		wcs.to_str(), displaced.empty() ? "no version" : displaced,
		out.replaced, parent.value_or("none"), counted, px.size(),
		!dx.empty(), dx.size(),
		displaced_lineage.value_or("none"), s.replaced.size(),
		out.attrs.identity.has(cls_rgw_fsio_identity::MODE) ?
		  fmt::format("{:o}", out.attrs.identity.mode) : "none");
  return 0;
}

void RadosFSIOObject::log_publish(const DoutPrefixProvider* dpp,
				  const std::string& instance,
				  const Prepared* p)
{
  std::unique_ptr<Bucket> bucket;
  int r = store->load_bucket(dpp, info.bucket, &bucket, null_yield);
  if (r == 0 && !bucket->get_attrs().count(RGW_ATTR_BUCKET_LOGGING)) {
    return;
  }
  if (r == 0) {
    const rgw_obj_key k(key.name, instance);
    std::string etag;
    uint64_t size = 0;
    if (p) {
      if (auto e = p->attrs.find(RGW_ATTR_ETAG); e != p->attrs.end()) {
	etag = e->second.to_str();
      }
      size = p->size;
    } else if (auto o = bucket->get_object(k);
	       o->load_obj_state(dpp, null_yield, true) == 0) {
      if (auto e = o->get_attrs().find(RGW_ATTR_ETAG);
	  e != o->get_attrs().end()) {
	etag = e->second.to_str();
      }
      size = o->get_size();
    }
    r = fsio_log_journal(dpp, store, bucket.get(), k, "REST.PUT.OBJECT", etag,
			 size);
  }
  /* the publish's writes were acknowledged:  it cannot be denied */
  if (r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the logging record for the publish "
		  "of {} on {}:  {}", wcs.to_str(), head_oid, r);
    perfcounter->inc(l_rgw_fsio_publish_log_failed);
  }
}

int RadosFSIOObject::complete_versioned(const DoutPrefixProvider* dpp,
					const cls_rgw_fsio_intent& intent_in,
					uint64_t epoch, ceph::mono_time until,
					Prepared& pr, ceph::buffer::list& tr)
{
  Prepared* const p = &pr;
  ceph::buffer::list* const tags = &tr;
  /* a retarget changes the version displaced (§4.2) */
  auto intent = intent_in;
  std::string ioid;
  neorados::IOContext iioc;
  /* written, not linked:  kept for the next end_write(), with its
   * attributes, so its link expects what they were derived from (W10) */
  auto keep = [&] {
    linking.emplace(Linking{intent, epoch, std::move(pr), std::move(tr)});
  };
  if (int r = instance_obj(intent.instance, &ioid, &iioc); r < 0) {
    keep();
    return r;
  }
  const rgw_obj obj(info.bucket, rgw_obj_key(key.name, intent.instance));
  ldpp_dout_fmt(dpp, 10, "FSIO:  {}'s session {} links {}", key.name,
		wcs.to_str(), intent.instance);
  /* 5:  the link at the recorded epoch, retried, never released;  a
   * version removed before it leaves a phantom entry, unlinked (Z34) */
  /* whether the instance head is still the version it wrote */
  auto written = [&] {
    ceph::buffer::list idt;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{ioid}, iioc,
      neorados::ReadOp{}.get_xattr(RGW_ATTR_ID_TAG, &idt), nullptr,
      ceph::async::use_blocked[ec]);
    return !ec;
  };
  /* stage 3 (§4.2):  with the publish's attributes in hand, the link
   * expects the version it displaces still current;  another linked
   * meanwhile, it retargets:  its tag moved to the version now current
   * (recorded first, G2), the attributes computed again against it and
   * rewritten on the published instance, guarded on what the instance
   * write left (a change made to it since is read, not overwritten), then
   * linked again.  Every link carries its expectation:  one made over a
   * version its attributes were not derived from would skip a version
   * sequenced before it.  The retargets end because a version linked
   * after the publish's epoch was drawn is sequenced after it;  only a
   * version with an earlier epoch, linked after step 3a (clock skew, a
   * publish in flight), moves it, and those are few:  bounded by `until`,
   * then BUSY (DECISIONS 2026-12-08).  A taken-over publish (CONFLICT)
   * is the expirer's:  not kept */
  int l = 0;
  bool taken_over = false;
  for (;;) {
    if (!p->expect) {
      l = -EIO;				// the OLH entry unread:  logged
      break;
    }
    const auto expect = *p->expect;
    l = publish_wait(dpp, until, [&] {
      RGWObjectCtx lctx(store);
      return store->getRados()->set_olh(dpp, lctx, info, obj, false, nullptr,
					epoch, ceph::real_time(), false,
					null_yield, nullptr, false, false,
					&expect);
    });
    if (l != -CLS_RGW_ERR_FSIO_RETARGET) {
      break;
    }
    if (ceph::mono_clock::now() >= until) {
      l = -CLS_RGW_ERR_FSIO_BUSY;
      break;
    }
    VersionTarget now;
    if (int r = resolve_version(dpp, store, info, key.name, &now); r < 0) {
      l = r;
      break;
    }
    std::string next = displaced_of(dpp, store, info, key.name, now);
    /* only while its epoch would still make it current (§4.2):  lost to a
     * later version, it is linked non-current with the attributes it was
     * published with, holding nothing */
    {
      rgw_bucket_olh_entry cur;
      if (store->getRados()->bi_get_olh(
	    dpp, info, rgw_obj(info.bucket, rgw_obj_key(key.name)), &cur,
	    null_yield) == 0 &&
	  (epoch < cur.epoch ||
	   (epoch == cur.epoch && intent.instance < cur.key.instance))) {
	undisplace(dpp, intent, intent.displaced);
	cls_rgw_fsio_retarget_op rin;
	rin.caller = h;
	rin.cs = wcs;
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::retarget(rin));
	if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
	  l = r;
	  taken_over = r == -CLS_RGW_ERR_FSIO_CONFLICT;
	  break;
	}
	intent.displaced.clear();
	/* linked non-current, still expecting the later version:  if it
	 * goes first, this publish may be current again, and retargets */
	rgw_bucket_olh_current later;
	later.exists = cur.exists;
	if (cur.exists) {
	  later.key = cur.key;
	  later.delete_marker = cur.delete_marker;
	}
	p->expect = later;
	continue;
      }
    }
    ldpp_dout_fmt(dpp, 5, "FSIO:  {} of {} retargets from {} to {}",
		  intent.instance, head_oid, intent.displaced,
		  next.empty() ? "no version" : next);
    ++retargets;
    undisplace(dpp, intent, intent.displaced);
    {
      cls_rgw_fsio_retarget_op rin;
      rin.caller = h;
      rin.cs = wcs;
      rin.displaced = next;
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::retarget(rin));
      if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
	l = r;
	taken_over = r == -CLS_RGW_ERR_FSIO_CONFLICT;
	break;
      }
    }
    intent.displaced = next;
    bool tagged = false;
    if (!next.empty()) {
      /* held by another publish (G6):  BUSY, kept;  its expectation is
       * still the version it was derived from, so the next attempt
       * retargets again */
      if (int r = displace(dpp, intent, next); r < 0) {
	l = r;
	break;
      }
      tagged = true;
    }
    /* the expectation read with the attributes, whichever version (or
     * none) they are now derived from */
    if (int r = settle_displaced(dpp, intent, p, &tagged); r < 0) {
      l = r;
      break;
    }
    /* the attributes again, against the version now current, over what
     * the instance write left */
    const auto was = p->attrs;
    const auto was_tags = *tags;
    if (int r = versioned_publish_attrs(dpp, intent.displaced, p, tags);
	r < 0) {
      l = r;
      break;
    }
    neorados::WriteOp op;
    auto acl = was.find(RGW_ATTR_ACL);
    op.cmpxattr(RGW_ATTR_ACL, neorados::cmp_op::eq,
		acl == was.end() ? ceph::buffer::list{} : acl->second);
    op.cmpxattr(RGW_ATTR_TAGS, neorados::cmp_op::eq, was_tags);
    for (const auto& [k, v] : p->attrs) {
      if (auto w = was.find(k); w == was.end() || !w->second.contents_equal(v)) {
	op.setxattr(k, ceph::buffer::list(v));
      }
    }
    for (const auto& [k, v] : was) {
      if (!p->attrs.count(k)) {
	op.rmxattr(k);
      }
    }
    if (tags->length()) {
      op.setxattr(RGW_ATTR_TAGS, ceph::buffer::list(*tags));
    } else if (was_tags.length()) {
      op.rmxattr(RGW_ATTR_TAGS);
    }
    if (int r = exec_head(ioid, iioc, std::move(op)); r < 0) {
      /* a change made to the published version since:  kept, its
       * attributes not rewritten */
      ldpp_dout_fmt(dpp, 1, "FSIO:  the retarget's rewrite of {}:  {};  "
		    "kept", intent.instance, cpp_strerror(-r));
    }
  }
  /* Z34:  removed since its write, the index entry with it:  link_olh
   * returns ENOENT;  nothing to link, the publish completes */
  if ((l < 0 && l != -ENOENT) || (l == -ENOENT && written())) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  linking {} of {}:  {}",
		  intent.instance, head_oid, cpp_strerror(-l));
    if (!taken_over) {
      keep();				// written:  never released (W10)
    } else {
      publish_taken_over(dpp, intent.instance);
    }
    return (l == -ERR_BUSY_RESHARDING || l == -EAGAIN) ? -EAGAIN : l;
  }
  if (l == 0 && !written()) {
    /* Z34:  a link that succeeded over a version removed since:  its
     * entry goes, as the removal's did */
    RGWObjectCtx uctx(store);
    if (int u = leased(); u < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  unlinking the removed {}:  {}",
		    intent.instance, cpp_strerror(-u));
    } else if (int u = store->getRados()->unlink_obj_instance(
	  dpp, uctx, info, obj, 0, null_yield, 0, false); u < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  unlinking the removed {}:  {}",
		    intent.instance, cpp_strerror(-u));
    }
  }
  if (linked) {
    linked();
  }
  /* 6 (stage 3):  the displacement tag cleared once linked, before
   * fsio_publish removes the publishing fields that name it:  a crash
   * between leaves it where the expirer finds it */
  if (!intent.displaced.empty()) {
    undisplace(dpp, intent, intent.displaced);
  }
  /* 6:  fsio_publish on the OLH head:  the shadow published at INSTANCE */
  cls_rgw_fsio_replace_op in;
  in.mode = static_cast<uint8_t>(cls_rgw_fsio::replace_mode::PUBLISH);
  in.caller = h;
  in.shadow = wcs;
  in.versioned = true;
  in.marker = info.bucket.marker;
  if (expiring) {
    /* the pass's:  its own incarnation's publish, which removes that
     * incarnation's writer opens with it (§4.2, V2) */
    in.complete = true;
    in.expired = gone();
  }
  for (const auto inc : p->declared.declared) {
    in.expired.add_declared(inc);
  }
  cls_rgw_fsio_replace_ret ret;
  if (int r = publish_wait(dpp, until, [&] {
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::replace_head(in, &ret));
	return exec_head(head_oid, head_ioc, std::move(op));
      }); r < 0) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_publish of {} on {}:  {}",
		  wcs.to_str(), head_oid, cpp_strerror(-r));
    if (r != -CLS_RGW_ERR_FSIO_CONFLICT) {
      keep();				// keeps its hint (H1)
    } else {
      publish_taken_over(dpp, intent.instance);	// the expirer's (F2)
    }
    return (r == -ERR_BUSY_RESHARDING || r == -EAGAIN) ? -EAGAIN : r;
  }
  instance_hint(dpp, false, cls_rgw_fsio_hint_kind::PUBLISH, intent.instance,
		h);
  log_publish(dpp, intent.instance, p);
  {
    std::lock_guard l{state_lock};
    published = FSIOPublished{p->mtime, p->displaced_mtime,
			      p->sole_recorder};
  }
  if (ret.drained) {
    drain(dpp, *ret.drained);
  }
  return 0;
}

void RadosFSIOObject::publish_taken_over(const DoutPrefixProvider* dpp,
					 const std::string& instance)
{
  ldpp_dout_fmt(dpp, 1, "FSIO:  the publish of {} on {} was taken over",
		wcs.to_str(), head_oid);
  instance_hint(dpp, false, cls_rgw_fsio_hint_kind::PUBLISH, instance, h);
  writing = false;
  publish_session();
  publish_session();
  if (!reading) {
    ocnt_remove(dpp);
    hinted = false;
    open_hint(dpp, false, false);
  }
}

int RadosFSIOObject::handoff(const DoutPrefixProvider* dpp)
{
  /* §4.3:  the hint first, keyed by the head and the shadow, so the
   * expirer always reaches the uncompleted publish */
  const auto shards = static_cast<uint32_t>(
    dpp->get_cct()->_conf.get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  const auto shard = rgw::fsio::state_index_shard_oid(
    rgw::fsio::state_index_shard(head_oid, shards));
  cls_rgw_fsio_leave_ret ret;
  for (;;) {
    const auto was = wcs;
    cls_rgw_fsio_hint_op in;
    in.hint.kind = cls_rgw_fsio_hint_kind::UNCOMPLETED_PUBLISH;
    in.hint.target = cls_rgw_fsio_hint_target::HEAD;
    in.hint.bucket = info.bucket;
    in.hint.key = rgw_obj_key(key.name);
    in.hint.incarnation = h.incarnation;
    in.hint.handle = h.handle;
    in.hint.r = was;
    in.oid = head_oid;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
    if (int r = exec(shard, store->getRados()->fsio_state_index_ioc(),
		     std::move(op)); r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the uncompleted-publish hint for {} "
		    "on {}:  {}", was.to_str(), head_oid, cpp_strerror(-r));
      return r;
    }
    int r = leave(dpp, was, true, &ret, nullptr, true);
    if (r == 0) {
      break;
    }
    if (r != -CLS_RGW_ERR_FSIO_BUSY && r != -CLS_RGW_ERR_FSIO_CONFLICT) {
      return r;			// the hint stays, as a failed release's (H1)
    }
    /* its writer moved by a finalize (§3.7):  once that is done, the hand-off is
     * of the new shadow, its hint first;  timed out, the leave lets it go */
    const int refusal = r;
    FinalizeMove to;
    if (r = follow_finalize_move(dpp, was, ceph::mono_time::max(), &to); r < 0) {
      return r;
    }
    if (to == FinalizeMove::STAYS || to == FinalizeMove::GONE) {
      return refusal == -CLS_RGW_ERR_FSIO_BUSY ? -EIO : refusal;
    }
    if (to == FinalizeMove::MOVED) {
      neorados::WriteOp rop;
      rop.exec(neorados::cls::rgw_fsio::state_index_remove(in));
      (void)exec(shard, store->getRados()->fsio_state_index_ioc(),
		 std::move(rop));	// left, the pass removes it
    }
  }
  ldpp_dout_fmt(dpp, 1, "FSIO:  the publish of {} on {} handed off",
		wcs.to_str(), head_oid);
  /* a written version's publish hint:  the uncompleted-publish hint
   * leads the expirer to it now */
  if (linking) {
    instance_hint(dpp, false, cls_rgw_fsio_hint_kind::PUBLISH,
		  linking->intent.instance, h);
    linking.reset();
  }
  writing = false;
  publish_session();
  publish_session();
  if (ret.drained) {
    drain(dpp, *ret.drained);
  }
  if (!reading) {
    ocnt_remove(dpp);
    hinted = false;
    return open_hint(dpp, false, false);
  }
  return 0;
}

int RadosFSIOObject::publish_wait(const DoutPrefixProvider* dpp,
				  ceph::mono_time until,
				  fu2::function_view<int()> call)
{
  Timed timed{*this, Phase::head_write};	// plan 9g
  auto backoff = std::chrono::milliseconds(50);
  for (;;) {
    int r;
    if (busy_calls > 0) {
      --busy_calls;
      r = -ERR_BUSY_RESHARDING;	// test:  busy_publish_calls()
    } else if (r = leased(); r == 0) {
      r = call();			// the lease checked before each (§4.3)
    }
    if (r != -ERR_BUSY_RESHARDING && r != -EAGAIN) {
      return r;
    }
    const auto now = ceph::mono_clock::now();
    if (now >= until) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  a publish call on {} still busy at the "
		    "end of rgw_fsio_publish_wait", head_oid);
      return r;
    }
    phase_retry();
    std::this_thread::sleep_for(std::min<ceph::timespan>(backoff, until - now));
    backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
  }
}

int RadosFSIOObject::leave_count(const DoutPrefixProvider* dpp,
				 const std::string& instance)
{
  std::string oid;
  neorados::IOContext ioc;
  if (int r = instance_obj(instance, &oid, &ioc); r < 0) {
    return r;
  }
  cls_rgw_fsio_ocnt_op in;
  in.holder = h;
  cls_rgw_fsio_flags_ret ret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::ocnt_remove(in, &ret));
  if (int r = exec_head(oid, ioc, std::move(op)); r < 0 && r != -ENOENT) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_ocnt_remove on {}:  {}", oid,
		  cpp_strerror(-r));
    return r;
  }
  /* content that S3 has replaced there since, this handle's own version apart */
  if (ret.drained || ret.left) {
    RadosFSIOObject o(store, info, key, head_oid, head_ioc, {h.incarnation, 0});
    if (int r = o.look_at_readers(dpp, instance); r < 0) {
      return r;				// the hint leads the expirer to it
    }
  }
  /* its hint goes once it is off the count (§4.3) */
  return instance_hint(dpp, false, cls_rgw_fsio_hint_kind::OPEN, instance,
		       h);
}

bool RadosFSIOObject::quota_exceeded(const DoutPrefixProvider* dpp,
				     uint64_t size)
{
  std::unique_ptr<Bucket> b;
  if (int r = store->load_bucket(dpp, info.bucket, &b, null_yield); r < 0) {
    return false;			// the publish's own errors answer it
  }
  /* as RGWOp::init_quota() for the bucket's owner */
  RGWQuota owner, quota;
  if (int r = get_owner_quota_info(dpp, null_yield, store, b->get_owner(),
				   owner); r < 0) {
    /* the bucket's own quota still holds */
    ldpp_dout_fmt(dpp, 1, "FSIO:  the quota of {}'s owner:  {}", head_oid,
		  cpp_strerror(-r));
    owner = RGWQuota{};
  }
  store->get_quota(quota);
  if (b->get_info().quota.enabled) {
    quota.bucket_quota = b->get_info().quota;
  } else if (owner.bucket_quota.enabled) {
    quota.bucket_quota = owner.bucket_quota;
  }
  if (owner.user_quota.enabled) {
    quota.user_quota = owner.user_quota;
  }
  const int r = b->check_quota(dpp, quota, size, null_yield);
  ldpp_dout_fmt(dpp, 10, "FSIO:  quota for {} at its close:  {} bytes, bucket "
		"quota {} (max_size {}), owner quota {}:  {}", head_oid, size,
		quota.bucket_quota.enabled, quota.bucket_quota.max_size,
		quota.user_quota.enabled, r);
  if (r < 0) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  {} of {} bytes is over quota:  its writes "
		  "are discarded (design §4.2 item 5)", head_oid, size);
    return true;
  }
  return false;
}

int RadosFSIOObject::end_write(const DoutPrefixProvider* dpp, uint32_t flags)
{
  Quiesce quiesced{this};			// §4.5:  the publish reads hwm
  if (!writing) {
    return 0;
  }
  /* the end of a write session, once its publish completed */
  auto finished = [&] (const std::optional<cls_rgw_fsio_id>& drained) {
    writing = false;
    publish_session();
    publish_session();
    /* §4.3:  a publish hint not yet removed goes before a drain, and with
     * the open hint when the handle then holds nothing */
    auto pending = std::exchange(unhint, std::nullopt);
    if (drained) {
      if (pending) {
	publish_hint(dpp, false, *pending);
	pending.reset();
      }
      if (int d = drain(dpp, *drained); d < 0) {
	return d;
      }
    }
    if (!reading && !kept) {
      ocnt_remove(dpp);
      hinted = false;
      const int r = pending ? unhint_both(dpp, *pending)
			    : open_hint(dpp, false, false);
      log_phases(dpp);
      return r;
    }
    if (!reading) {
      ocnt_remove(dpp);		// §4.3:  the kept count keeps the open hint
    }
    if (pending) {
      publish_hint(dpp, false, *pending);
    }
    log_phases(dpp);
    return 0;
  };
  if (linking) {
    /* W10:  written, not linked:  steps 5-6 again, never a second
     * instance;  kept again if they do not complete */
    auto k = std::move(*linking);
    linking.reset();
    const auto until = ceph::mono_clock::now() +
      dpp->get_cct()->_conf.get_val<std::chrono::seconds>("rgw_fsio_publish_wait");
    if (int p = complete_versioned(dpp, k.intent, k.epoch, until, k.p,
				   k.tags); p < 0) {
      return p;
    }
    return finished(std::nullopt);
  }
  if (!constructed) {
    /* §4.1:  never constructed, so nothing written:  its leave, and
     * nothing to publish or discard.  Moved since its open (S1 (a)), it
     * may be the last writer of a shadow another built:  the leave's
     * left names it, and it publishes that shadow */
    cls_rgw_fsio_leave_ret ret;
    if (int r = leave_writer(dpp, &ret); r < 0 && r != -EINVAL) {
      return r;
    }
    if (!ret.publishing) {
      if (ret.kept) {
	kept = ret.left;		// §4.1, C8 (b)
      }
      return finished(ret.drained);
    }
    if (int a = adopt_shadow(dpp, ret.left); a < 0) {
      return a;
    }
    std::unique_ptr<rgw::sal::Bucket> b;
    if (int r = store->load_bucket(dpp, info.bucket, &b, null_yield); r < 0) {
      return r;
    }
    if (!b->get_info().versioning_enabled()) {
      if (int p = publish(dpp); p < 0) {
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::publish_release(
		  cls_rgw_fsio_cs_op{h, wcs}));
	(void)exec_head(head_oid, head_ioc, std::move(op));
	return p;
      }
      return finished(ret.drained);
    }
    /* §4.2:  a versioned publish needs the claim its leave did not carry:
     * the shadow released, its writer open restored, then the close as
     * its own below */
    if (ret.drained) {
      if (int d = drain(dpp, *ret.drained); d < 0) {
	return d;
      }
    }
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::publish_release(
	      cls_rgw_fsio_cs_op{h, wcs}));
    if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_publish_release of {}:  {}",
		    wcs.to_str(), cpp_strerror(-r));
      return r;
    }
  }
  /* §4.2 item 5 (2026-12-21):  quota is checked at the close, as an S3
   * PUT's is at its end:  over it, the writes are discarded, as a refused
   * publish's are, and the close returns EDQUOT.  If other writers are
   * still bound, they keep the shadow, and their last close is checked */
  bool over_quota = false;
  if (!(flags & WRITE_FLAG_DISCARD)) {
    uint64_t size;
    {
      std::lock_guard l{state_lock};
      size = std::max(hwm, rec_size);
    }
    if (quota_exceeded(dpp, size)) {
      over_quota = true;
      flags |= WRITE_FLAG_DISCARD;
    }
  }
  /* the recovery core 2.2:  a close is a barrier:  what it wrote recorded
   * before its leave.  A discarding one too (DECISIONS 2026-12-22, W4 row
   * 3):  if other writers keep the shadow, they publish its bytes, and the
   * record must name it, so their publish alias does not hold */
  for (;;) {
    const auto was = wcs;
    int r;
    {
      std::lock_guard rl{record_lock};
      r = record_barrier_locked(dpp);
    }
    if (refused(r)) {
      /* §3.7:  a finalize under way is waited for until it is done or timed
       * out.  Timed out, the leave lets the writer go, and the close fails */
      const int refusal = r;
      FinalizeMove to;
      if (r = follow_finalize_move(dpp, was, ceph::mono_time::max(), &to); r == 0) {
	if (to == FinalizeMove::MOVED) {
	  continue;
	}
	if (to == FinalizeMove::STAYS && refusal == -EINVAL) {
	  r = refusal;
	} else if (to != FinalizeMove::TIMED_OUT) {
	  r = -EIO;
	}
      }
    }
    if (r == 0) {
      break;
    }
    if (!(flags & WRITE_FLAG_DISCARD)) {
      return r;
    }
    ldpp_dout_fmt(dpp, 1, "FSIO:  a discarding close's record update on {} "
		  "failed:  {}", wcs.to_str(), cpp_strerror(-r));
    break;
  }
  if (flags & WRITE_FLAG_DISCARD) {
    /* §3.4, §3.5 item 4, 8h:  its publish refused before its leave:  the
     * shadow retired if this was its last writer, else left to the
     * writers still bound;  no size report, claim or publish hint.  A
     * version already written was completed above, never discarded.  It
     * names the declared-dead incarnations whose kept reader the retire
     * drops, which fences them (P7, DECISIONS 2026-12-27) */
    cls_rgw_fsio_expired declared;
    {
      boost::container::flat_map<std::string, ceph::buffer::list> ha;
      sys::error_code ec;
      store->get_neorados().execute(
	neorados::Object{head_oid}, head_ioc,
	neorados::ReadOp{}.get_xattrs(&ha), nullptr,
	ceph::async::use_blocked[ec]);
      if (ec) {
	return ceph::from_error_code(ec);
      }
      if (int e = add_declared_kept_readers(dpp, ha, wcs, &declared); e < 0) {
	return e;
      }
    }
    cls_rgw_fsio_leave_ret ret;
    const int r = leave_writer(dpp, &ret, nullptr, true, &declared);
    if (r < 0 && r != -EINVAL) {
      return r;
    }
    if (r == 0) {
      /* stage 4 (§4.6):  a discard ends the session as a publish does:
       * the other gateways re-read the head, so a lifted read gate does
       * not linger until their attributes expire */
      store->getRados()->fsio_notify_change(info.bucket, key.name,
					    std::nullopt, origin);
    }
    const int d = finished(ret.drained);
    return over_quota ? -EDQUOT : d;
  }
  /* §4.2:  versioning enabled at the close makes the publish a new
   * version, its claim placed before the leave;  suspended, the null
   * version is written in place (§2.5a) */
  std::unique_ptr<rgw::sal::Bucket> bucket;
  if (int r = store->load_bucket(dpp, info.bucket, &bucket, null_yield);
      r < 0) {
    return r;
  }
  std::optional<cls_rgw_fsio_intent> intent;
  if (bucket->get_info().versioning_enabled()) {
    intent.emplace();
    if (int r = place(dpp, &*intent); r < 0) {
      return r;
    }
  }
  cls_rgw_fsio_leave_ret ret;
  if (int r = leave_writer(dpp, &ret, intent ? &*intent : nullptr); r < 0) {
    if (intent) {
      unplace(dpp, *intent, intent->token);
    }
    return r;
  }
  /* §3.7:  a writer moved by a finalize, its gateway not having found out,
   * leaves the new shadow, which it publishes, or which its count is kept on.
   * Neither, the finalize had timed out:  what this close was to have
   * published is the finalizer's */
  bool lost = false;
  if (!ret.already_applied && !(ret.left == wcs)) {
    if (ret.publishing || ret.kept) {
      cls_rgw_fsio_record rec;
      const int rr = read_record_of(dpp, ret.left, &rec, true);
      std::lock_guard l{state_lock};
      earlier_ids.push_back(wcs.to_str());
      wcs = ret.left;
      if (rr == 0) {
	heard_record(wcs, rec);
      }
      publish_session();
      io_cond.notify_all();
    } else {
      lost = true;
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the finalize of {} on {} timed out:  "
		    "its writer's close fails", wcs.to_str(), head_oid);
    }
  }
  if (intent && !ret.publishing) {
    unplace(dpp, *intent, intent->token);	// another writer remains
  }
  if (intent && ret.publishing) {
    /* §4.2:  the versioned publish releases or completes itself */
    if (int p = publish_versioned(dpp, *intent, ret.olh_epoch); p < 0) {
      return p;
    }
  } else if (ret.publishing) {
    /* §3.4, §4.2:  the last writer froze the shadow, and publishes it */
    if (int p = publish(dpp); p < 0) {
      /* a publisher that cannot proceed releases:  the shadow ready
       * again, its open kept, for a later try */
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::publish_release(
		cls_rgw_fsio_cs_op{h, wcs}));
      if (int r = exec_head(head_oid, head_ioc, std::move(op)); r < 0) {
	ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  fsio_publish_release of {}:  {}",
		      wcs.to_str(), cpp_strerror(-r));
      }
      return p;
    }
  }
  if (ret.kept) {
    kept = ret.left;			// §4.1, C8 (b)
  } else if (ret.already_applied) {
    /* its reply lost:  a kept count, or the last sequence number a
     * publish left when it removed one, from its record;  ended by the
     * kept leave at the binding's next use (§4.1, C8 (b)) */
    kept_from_record(dpp);
  }
  const int d = finished(ret.drained);
  if (reading && reader_on_shadow && !(cs == wcs)) {
    /* its reader still on the shadow the finalize replaced:  as at its next
     * read open */
    if (int r = revalidate(dpp, 0); r < 0) {
      ldpp_dout_fmt(dpp, 1, "FSIO:  the reader of {} on {} stays there:  {}",
		    cs.to_str(), head_oid, cpp_strerror(-r));
    }
  }
  return lost ? -EIO : d;
}

void RadosFSIOObject::kept_from_record(const DoutPrefixProvider* dpp)
{
  ceph::buffer::list bl;
  neorados::ReadOp op;
  op.get_xattr(fmt::format("user.rgw.fsio.m.{:016x}", h.incarnation), &bl,
	       nullptr);
  sys::error_code ec;
  store->get_neorados().execute(neorados::Object{head_oid}, head_ioc,
				std::move(op), nullptr,
				ceph::async::use_blocked[ec]);
  if (ec) {
    return;
  }
  cls_rgw_fsio_opens rec;
  try {
    auto it = bl.cbegin();
    decode(rec, it);
  } catch (const ceph::buffer::error&) {
    return;
  }
  if (auto o = rec.handles.find(h.handle); o != rec.handles.end()) {
    if (o->second.kept_reader) {
      kept = o->second.kept_reader;
    }
    return;
  }
  if (!rec.seqs.count(h.handle)) {
    return;
  }
  /* emptied into its last sequence number by the publish that removed a
   * kept count:  not a fenced finalize's taking of its open, whose hint
   * stays for the expirer (H1) */
  cls_rgw_fsio_hdr hdr;
  if (read_header(dpp, &hdr) < 0) {
    return;
  }
  for (const auto& c : hdr.chunk_sets) {
    if (c.id == wcs && c.state != cls_rgw_fsio_cs_state::PUBLISHED) {
      return;
    }
  }
  for (const auto& ff : hdr.fenced_finalizes) {
    if (ff.from == wcs || ff.to == wcs) {
      return;
    }
  }
  kept = wcs;
}

/* §6.1:  whether an S3 PUT to the bucket that asks for no encryption is
 * encrypted all the same (rgw_s3_prepare_encrypt()) */
static bool fsio_must_encrypt(const DoutPrefixProvider* dpp, Bucket& bucket)
{
  if (!dpp->get_cct()->_conf->rgw_crypt_default_encryption_key.empty()) {
    return true;
  }
  const auto& attrs = bucket.get_attrs();
  const auto i = attrs.find(RGW_ATTR_BUCKET_ENCRYPTION_POLICY);
  if (i == attrs.end()) {
    return false;
  }
  RGWBucketEncryptionConfig conf;
  try {
    auto it = i->second.cbegin();
    decode(conf, it);
  } catch (const ceph::buffer::error&) {
    return true;			// not known:  as if it does
  }
  return conf.has_rule() && !conf.sse_algorithm().empty();
}

Object::FSIOResult RadosObject::get_fsio_handle(const DoutPrefixProvider* dpp,
						uint32_t flags,
						const FSIOCreateSpec* spec,
						const rgw_owner* writer,
						const FSIOReclaim* reclaim)
{
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  /* §3.1 step 0, Z24:  a create is a writer's;  in a versioned bucket,
   * of a name with no OLH or a delete marker (8i) */
  const bool create = flags & FSIOObject::OPEN_FLAG_CREATE;
  if ((flags & FSIOObject::OPEN_FLAG_TRUNC) &&
      !(flags & FSIOObject::OPEN_FLAG_WRITE)) {
    return FSIOResult{-EINVAL, nullptr};
  }
  /* a read-only create (POSIX O_RDONLY|O_CREAT):  where the name is
   * absent, the create as a writer's, exclusive so it never rewrites
   * content, published empty at once;  then a reader bound to the name */
  if (create && !(flags & FSIOObject::OPEN_FLAG_WRITE)) {
    const uint32_t rflags =
      flags & ~(FSIOObject::OPEN_FLAG_CREATE | FSIOObject::OPEN_FLAG_EXCL);
    const bool excl = flags & FSIOObject::OPEN_FLAG_EXCL;
    if (!excl) {
      auto rd = get_fsio_handle(dpp, rflags, nullptr, writer);
      if (std::get<0>(rd) != -ENOENT) {
        return rd;
      }
    }
    auto [r, w] = get_fsio_handle(
      dpp, rflags | FSIOObject::OPEN_FLAG_WRITE |
      FSIOObject::OPEN_FLAG_CREATE | FSIOObject::OPEN_FLAG_EXCL, spec, writer);
    if (r == -EEXIST && !excl) {
      /* created by another between the two:  read it */
      return get_fsio_handle(dpp, rflags, nullptr, writer);
    }
    if (r < 0) {
      return FSIOResult{r, nullptr};
    }
    if (int r = w->close(dpp, 0); r < 0) {
      return FSIOResult{r, nullptr};
    }
    return get_fsio_handle(dpp, rflags, nullptr, writer);
  }
  /* the head, by name:  the OLH in a versioned bucket */
  rgw_raw_obj raw;
  rados->obj_to_raw(info.placement_rule,
		    rgw_obj(info.bucket, rgw_obj_key(get_key().name)), &raw);
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
			      rgw::create, ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return FSIOResult{ceph::from_error_code(e.code()), nullptr};
  }
  const cls_rgw_fsio_handle h{rados->fsio_incarnation(),
			      rados->fsio_next_handle++};
  auto hdl = std::make_unique<RadosFSIOObject>(
    store, info, rgw_obj_key(get_key().name), raw.oid, std::move(ioc), h);
  if (create) {
    hdl->set_create(static_cast<uint8_t>(
		      (flags & FSIOObject::OPEN_FLAG_EXCL)
		      ? cls_rgw_fsio::create_mode::EXCLUSIVE
		      : cls_rgw_fsio::create_mode::UNCHECKED), spec);
  }
  hdl->bypass_deny_write = flags & FSIOObject::OPEN_FLAG_BYPASS_DENY_WRITE;
  hdl->must_encrypt = fsio_must_encrypt(dpp, *bucket);
  hdl->set_reclaim(reclaim);
  if (int r = hdl->open(dpp, flags & FSIOObject::OPEN_FLAG_WRITE, writer);
      r < 0) {
    return FSIOResult{r, nullptr};
  }
  /* the create's size, else an O_TRUNC:  the writer's ftruncate (§3.3) */
  int64_t size = -1;
  if (create && spec && spec->size >= 0) {
    size = spec->size;
  } else if (flags & FSIOObject::OPEN_FLAG_TRUNC) {
    size = 0;
  }
  if (size >= 0) {
    if (int r = hdl->ftruncate(dpp, size, 0); r < 0) {
      hdl->close(dpp, FSIOObject::CLOSE_FLAG_DISCARD);
      return FSIOResult{r, nullptr};
    }
  }
  return FSIOResult{0, std::move(hdl)};
}

void RadosStore::set_fsio_lock_sink(rgw::fsio::InboxSink* s)
{
  getRados()->fsio_set_lock_sink(s);
}

void RadosStore::set_fsio_receiver(rgw::fsio::Receiver* r)
{
  getRados()->fsio_set_receiver(r);
}

int RadosStore::fsio_barrier(const DoutPrefixProvider* dpp)
{
  auto* rados = getRados();
  return rados->fsio_notifier ? rados->fsio_notifier->barrier(dpp) : 0;
}

/* "fsio-inspect", {bucket, name}:  the name's FSIO state on its head (the
 * OLH in a versioned bucket), for tests.  out["shadow"] is the current
 * shadow's state, "none", "constructing", "ready" or "publishing";
 * out["held"] is "1" while an open record counts an open on the head or
 * a hint in the state index names the name in the head's index shard, else "0".  An
 * instance head's own counts and hints are not shown.  -ENOTSUP where the
 * bucket's gate declines:  it has no FSIO state to show */
int RadosStore::driver_hint(const DoutPrefixProvider* dpp,
			    const std::string& hint,
			    const std::map<std::string, std::string>& params,
			    std::map<std::string, std::string>* out)
{
  /* R6 (DECISIONS 2026-12-13), for the two-gateway test:  hold=1 holds
   * the expirer's timer passes (a pass running finishes first), hold=0
   * lets them run;  out["passes"], the passes finished, and out["listed"],
   * the incarnations the watchers list */
  if (hint == "fsio-expirer") {
    auto* rados = getRados();
    if (!out || !rados->fsio_control_ioc) {
      return -ENOENT;
    }
    if (const auto h = params.find("hold"); h != params.end()) {
      rados->fsio_expirer_hold(h->second == "1");
    }
    bc::flat_set<uint64_t> live;
    if (int r = rgw::fsio::live_incarnations(
	  dpp, get_neorados(), *rados->fsio_control_ioc,
	  ctx()->_conf->rgw_num_control_oids, &live); r < 0) {
      return r;
    }
    (*out)["passes"] = std::to_string(rados->fsio_expirer_passes.load());
    (*out)["listed"] = std::to_string(live.size());
    return 0;
  }
  /* §4.4 (C):  the present protocol's count and F12's acked, for the
   * two-gateway test */
  if (hint == "fsio-presence") {
    auto* rados = getRados();
    if (!out || !rados->fsio_presence) {
      return -ENOENT;
    }
    /* trust=0:  as if its watches were lost (F12);  trust=1:  set again,
     * its *present* sent */
    if (const auto t = params.find("trust"); t != params.end()) {
      const bool lost = t->second == "0";
      rados->fsio_presence->set_drop_changes(lost);
      rados->fsio_presence->set_enabled(!lost);
    }
    (*out)["others"] = std::to_string(rados->fsio_presence->others());
    (*out)["acked"] = rados->fsio_presence->present_acked() ? "1" : "0";
    if (rados->fsio_notifier) {	// §4.4:  the coalescing, for a test
      (*out)["batched"] = std::to_string(rados->fsio_notifier->batched());
      (*out)["replaced"] = std::to_string(rados->fsio_notifier->replaced());
    }
    return 0;
  }
  /* §3.9, step 4's race tests:  {bucket, name, attr, value} arms a
   * one-shot change of attr to value on the name's head, written by the
   * next routed S3 attribute write on it after the op's read;  {bucket,
   * name} alone answers whether the name's change is still armed
   * (out["armed"]), so a test sees its own fire;  with neither,
   * out["fired"] is how many have fired */
  if (hint == "fsio-s3-race") {
    auto* rados = getRados();
    const auto a = params.find("attr");
    const auto b = params.find("bucket");
    const auto n = params.find("name");
    if (b == params.end() && n == params.end() && a == params.end()) {
      if (!out) {
	return -EINVAL;
      }
      std::lock_guard l{rados->fsio_race_lock};
      (*out)["fired"] = std::to_string(rados->fsio_races_fired);
      return 0;
    }
    if (b == params.end() || n == params.end()) {
      return -EINVAL;
    }
    std::unique_ptr<Bucket> bucket;
    if (int r = load_bucket(dpp, rgw_bucket(std::string(), b->second),
			    &bucket, null_yield); r < 0) {
      return r;
    }
    if (!bucket->have_fsio()) {
      return -ENOTSUP;
    }
    const auto& info = bucket->get_info();
    rgw_raw_obj raw;
    rados->obj_to_raw(info.placement_rule,
		      rgw_obj(info.bucket, rgw_obj_key(n->second)), &raw);
    if (a == params.end()) {
      if (!out) {
	return -EINVAL;
      }
      std::lock_guard l{rados->fsio_race_lock};
      (*out)["armed"] = rados->fsio_races.count(raw.oid) ? "1" : "0";
      return 0;
    }
    const auto v = params.find("value");
    if (v == params.end()) {
      return -EINVAL;
    }
    RGWRados::FsioS3Race race{a->second, {}};
    race.value.append(v->second);
    std::lock_guard l{rados->fsio_race_lock};
    rados->fsio_races[raw.oid] = std::move(race);
    rados->fsio_race_armed = true;
    return 0;
  }
  /* tests, in any bucket:  {bucket, name[, instance], attr, value[,
   * count]} arms a change of attr to value and a new ID tag on the
   * object's head, written before each of its next count head writes is
   * sent, a whole head or set_attrs()'s attributes
   * (RGWRados::head_write_race());  {bucket, name[, instance]} alone
   * answers whether it is still armed (out["armed"]) */
  if (hint == "head-write-race") {
    auto* rados = getRados();
    const auto b = params.find("bucket");
    const auto n = params.find("name");
    if (b == params.end() || n == params.end()) {
      return -EINVAL;
    }
    std::unique_ptr<Bucket> bucket;
    if (int r = load_bucket(dpp, rgw_bucket(std::string(), b->second),
			    &bucket, null_yield); r < 0) {
      return r;
    }
    rgw_obj_key key(n->second);
    if (const auto i = params.find("instance"); i != params.end()) {
      key.instance = i->second;
    }
    const auto& info = bucket->get_info();
    rgw_raw_obj raw;
    rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &raw);
    const auto a = params.find("attr");
    if (a == params.end()) {
      if (!out) {
	return -EINVAL;
      }
      std::lock_guard l{rados->head_write_race_lock};
      (*out)["armed"] = rados->head_write_races.count(raw.oid) ? "1" : "0";
      return 0;
    }
    const auto v = params.find("value");
    if (v == params.end()) {
      return -EINVAL;
    }
    RGWRados::HeadWriteRace race;
    race.attr = a->second;
    race.value.append(v->second);
    if (const auto c = params.find("count"); c != params.end()) {
      race.count = std::stoi(c->second);
    }
    std::lock_guard l{rados->head_write_race_lock};
    rados->head_write_races[raw.oid] = std::move(race);
    rados->head_write_race_armed = true;
    return 0;
  }
  if (hint != "fsio-inspect") {
    return -ENOTSUP;
  }
  const auto b = params.find("bucket");
  const auto n = params.find("name");
  if (!out || b == params.end() || n == params.end()) {
    return -EINVAL;
  }
  std::unique_ptr<Bucket> bucket;
  if (int r = load_bucket(dpp, rgw_bucket(std::string(), b->second), &bucket,
			  null_yield); r < 0) {
    return r;
  }
  if (!bucket->have_fsio()) {
    return -ENOTSUP;
  }
  const auto& info = bucket->get_info();
  rgw_raw_obj raw;
  rados->obj_to_raw(info.placement_rule,
		    rgw_obj(info.bucket, rgw_obj_key(n->second)), &raw);
  boost::container::flat_map<std::string, ceph::buffer::list> attrs;
  sys::error_code ec;
  try {
    auto ioc = rgw::init_iocontext(dpp, neorados, raw.pool,
				   ceph::async::use_blocked);
    neorados.execute(neorados::Object{raw.oid}, ioc,
		     neorados::ReadOp{}.get_xattrs(&attrs, nullptr), nullptr,
		     ceph::async::use_blocked[ec]);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  if (ec && ec != sys::errc::no_such_file_or_directory) {
    return ceph::from_error_code(ec);
  }
  std::string shadow = "none";
  bool held = false;
  for (const auto& [k, v] : attrs) {
    try {
      auto it = v.cbegin();
      if (k == "user.rgw.fsio.hdr") {
	cls_rgw_fsio_hdr hdr;
	decode(hdr, it);
	for (const auto& e : hdr.chunk_sets) {
	  if (!hdr.cur_shadow || e.id != *hdr.cur_shadow) {
	    continue;
	  }
	  switch (e.state) {
	  case cls_rgw_fsio_cs_state::CONSTRUCTING: shadow = "constructing"; break;
	  case cls_rgw_fsio_cs_state::READY:        shadow = "ready"; break;
	  case cls_rgw_fsio_cs_state::PUBLISHING:   shadow = "publishing"; break;
	  default: break;
	  }
	}
      } else if (k.starts_with("user.rgw.fsio.m.")) {
	cls_rgw_fsio_opens rec;
	decode(rec, it);
	for (const auto& [h, o] : rec.handles) {
	  for (const auto& [cs, cnt] : o.chunk_sets) {
	    held |= cnt.readers > 0 || cnt.writers > 0;
	  }
	}
      }
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
  }
  if (!held) {
    const auto shards = static_cast<uint32_t>(
      ctx()->_conf.get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
    cls_rgw_fsio_hint_list_op in;
    in.bucket = info.bucket;
    cls_rgw_fsio_hint_list_ret ret;
    neorados::ReadOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_list(in, &ret));
    neorados.execute(
      neorados::Object{rgw::fsio::state_index_shard_oid(
	  rgw::fsio::state_index_shard(raw.oid, shards))},
      rados->fsio_state_index_ioc(), std::move(op), nullptr,
      ceph::async::use_blocked[ec]);
    if (ec && ec != sys::errc::no_such_file_or_directory) {
      return ceph::from_error_code(ec);
    }
    for (const auto& h : ret.hints) {
      held |= h.key.name == n->second;
    }
  }
  (*out)["shadow"] = shadow;
  (*out)["held"] = held ? "1" : "0";
  return 0;
}

/* §3.9, §7:  an rgw_file attribute change in the attribute core's terms:
 * an explicit mtime's set time the gateway's (§4.6);  an NFS-set value
 * stored with S3's terminator (§4.6, R9) */
cls_rgw_fsio_change fsio_change_of(const FSIOAttrSet& set,
				   const std::set<std::string>& remove)
{
  cls_rgw_fsio_change c;
  c.uid = set.uid;
  c.gid = set.gid;
  c.mode = set.mode;
  if (set.mtime) {
    c.mtime = set.mtime;
    c.mtime_set = ceph::real_clock::now();
    c.mtime_server = set.mtime_server;
  }
  c.atime = set.atime;
  for (const auto& [name, v] : set.xattrs) {
    auto stored = v.to_str();
    stored.push_back('\0');
    c.user_meta[name] = std::move(stored);
  }
  for (const auto& name : remove) {
    c.user_meta[name] = std::nullopt;
  }
  return c;
}

FSIODriver* RadosBucket::fsio()
{
  if (!have_fsio()) {
    return nullptr;
  }
  if (!fsio_slot.d) {
    fsio_slot.d = std::make_shared<RadosFSIODriver>(store, this);
  }
  return fsio_slot.d.get();
}

Object::FSIOResult RadosFSIODriver::open(const DoutPrefixProvider* dpp,
					 const rgw_obj_key& key, uint32_t flags,
					 const Object::FSIOCreateSpec* spec,
					 const rgw_owner* writer,
					 const Object::FSIOReclaim* reclaim)
{
  auto obj = bucket->get_object(key);
  auto res = static_cast<RadosObject*>(obj.get())->get_fsio_handle(
    dpp, flags, spec, writer, reclaim);
  if (auto& h = std::get<1>(res)) {
    h->set_reclaim(nullptr);	// the open's join alone
  }
  if (auto& h = std::get<1>(res)) {
    h->set_origin(origin);	// its changes' notifications skip its mount
  }
  return res;
}

int RadosFSIODriver::reclaim_hold(const DoutPrefixProvider* dpp,
				  const rgw_obj_key& key, bool removal)
{
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj head;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &head);
  /* no pool yet (the zone's first object makes it):  nothing is held */
  if (rados->get_rados_handle()->pool_lookup(head.pool.name.c_str()) ==
      -ENOENT) {
    return 0;
  }
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), head.pool,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  RadosFSIOObject o(store, info, key, head.oid, std::move(ioc),
		    cls_rgw_fsio_handle{rados->fsio_incarnation(), 0});
  return o.reclaim_hold(dpp, removal);
}

/* inflight/fsio-rename.md 3b, V-4:  a versioned destination's current
 * version, as the bucket index's OLH entry names it */
int RadosFSIODriver::rename_destination(const DoutPrefixProvider* dpp,
					const rgw_obj_key& key,
					FSIORenameCopy* copy)
{
  const auto& info = bucket->get_info();
  if (!info.versioned()) {
    return -ENOTSUP;
  }
  rgw_bucket_olh_entry olh;
  int r = store->getRados()->bi_get_olh(dpp, info, rgw_obj(info.bucket, key),
					&olh, null_yield);
  if (r == -ENOENT) {
    copy->dst_current = false;		// never written
    return 0;
  }
  if (r < 0) {
    return r;
  }
  copy->dst_current = olh.exists;
  copy->dst_instance = olh.key.instance;
  copy->dst_delete_marker = olh.delete_marker;
  return 0;
}

/* inflight/fsio-rename.md P-3:  the rename's handle, drawn for it (Z4) */
std::unique_ptr<Object::FSIOObject> RadosFSIODriver::renamer(
  const DoutPrefixProvider* dpp, const rgw_obj_key& key)
{
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj head;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &head);
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), head.pool,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  the renamer of {}:  {}", head.oid,
		  e.what());
    return nullptr;
  }
  return std::make_unique<RadosFSIOObject>(
    store, info, key, head.oid, std::move(ioc),
    cls_rgw_fsio_handle{rados->fsio_incarnation(), rados->fsio_next_handle++});
}

int RadosFSIODriver::reclaim_open(const DoutPrefixProvider* dpp,
				  const rgw_obj_key& key,
				  const Object::FSIOObject::LockClient& client,
				  const std::string& owner, bool writer,
				  bc::flat_map<uint64_t, uint64_t>* from,
				  bc::flat_set<uint64_t>* recorded,
				  bool* delegated)
{
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj head;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &head);
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), head.pool,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  RadosFSIOObject o(store, info, key, head.oid, std::move(ioc),
		    cls_rgw_fsio_handle{rados->fsio_incarnation(), 0});
  return o.reclaim_open(dpp, client, owner, writer, from, recorded, delegated);
}

int RadosFSIODriver::client_delegated(
  const DoutPrefixProvider* dpp, const rgw_obj_key& key,
  const Object::FSIOObject::LockClient& client, bool writer)
{
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj head;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &head);
  std::optional<cls_rgw_fsio_lockf> rec;
  try {
    if (int r = read_lockf(store, head.oid, rgw::init_iocontext(
	  dpp, store->get_neorados(), head.pool, ceph::async::use_blocked),
	  &rec); r < 0) {
      return r;
    }
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  return rec && !delegated_at(rec->table,
			      lock_client_of(client, rados->fsio_incarnation()),
			      writer).empty() ? 0 : -ESRCH;
}

int RadosFSIODriver::retire_client_open(
  const DoutPrefixProvider* dpp, const rgw_obj_key& key,
  const Object::FSIOObject::LockClient& client, const std::string& owner,
  const bc::flat_set<uint64_t>& incs)
{
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj head;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &head);
  const auto shards = static_cast<uint32_t>(
    dpp->get_cct()->_conf.get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  const auto shard = rgw::fsio::state_index_shard_oid(
    rgw::fsio::state_index_shard(head.oid, shards));
  bool found = false;
  for (const auto i : incs) {
    cls_rgw_fsio_hint_op in;
    in.hint.kind = cls_rgw_fsio_hint_kind::CLIENT_OPEN;
    in.hint.bucket = info.bucket;
    in.hint.key = rgw_obj_key(key.name);
    in.hint.incarnation = i;
    in.hint.client = client.client_owner;
    in.hint.owner = owner;
    in.oid = head.oid;
    in.must_exist = true;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_remove(in));
    sys::error_code ec;
    store->get_neorados().execute(neorados::Object{shard},
				  rados->fsio_state_index_ioc(), std::move(op),
				  ceph::async::use_blocked[ec]);
    if (!ec) {
      found = true;
    } else if (ec != sys::errc::no_such_file_or_directory) {
      return ceph::from_error_code(ec);
    }
  }
  ldpp_dout_fmt(dpp, 16, "FSIO:  open reclaim on {}:  its record at {} "
		"retired:  {}", head.oid, fmt::join(incs, ","), found);
  return found ? 0 : -ESRCH;
}

void RadosFSIODriver::client_open(const DoutPrefixProvider* dpp,
				  const rgw_obj_key& key,
				  const Object::FSIOObject::LockClient& client,
				  const std::string& owner, bool add)
{
  if (client.client_owner.empty()) {
    return;
  }
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj head;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &head);
  cls_rgw_fsio_hint_op in;
  in.hint.kind = cls_rgw_fsio_hint_kind::CLIENT_OPEN;
  in.hint.bucket = info.bucket;
  in.hint.key = rgw_obj_key(key.name);
  in.hint.incarnation = rados->fsio_incarnation();
  in.hint.client = client.client_owner;
  in.hint.owner = owner;
  in.oid = head.oid;
  const auto shards = static_cast<uint32_t>(
    dpp->get_cct()->_conf.get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  const auto shard = rgw::fsio::state_index_shard_oid(
    rgw::fsio::state_index_shard(head.oid, shards));
  neorados::WriteOp op;
  if (add) {
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
  } else {
    op.exec(neorados::cls::rgw_fsio::state_index_remove(in));
  }
  /* not waited (DECISIONS 2026-12-12, C1):  one client's ops on one shard
   * object land in order;  lost with the gateway, a false loss */
  store->get_neorados().execute(
    neorados::Object{shard}, rados->fsio_state_index_ioc(), std::move(op),
    [cct = dpp->get_cct(), oid = head.oid, add](sys::error_code ec) {
      if (ec) {
	ldout_fmt(cct, 1, "FSIO:  {} a CLIENT_OPEN hint on {}:  {}",
		  add ? "setting" : "removing", oid, ec.message());
      }
    });
}

int RadosFSIODriver::stat_view(const DoutPrefixProvider* dpp,
			       const rgw_obj_key& key, struct stat* st,
			       Attrs* attrs, FSIOView* view, uint32_t flags)
{
  auto obj = bucket->get_object(key);
  return static_cast<RadosObject*>(obj.get())->stat_fsio_view(
    dpp, st, attrs, view, std::nullopt, flags);
}

namespace {

/* stage 3 (§3.9):  a versioned object's rgw_file change, by what its OLH
 * names (DECISIONS 2026-12-06):  the head form on the head itself (no
 * OLH, or the null version);  the OLH call alone over a delete marker (no
 * target);  on a version, the instance call guarded on the view, then the
 * OLH call when the OLH head holds FSIO state.  If the OLH call finds the
 * OLH moved, or no session took the change and another version is
 * current, the change is written to that version too, bounded (§3.9) */
int setattrs_versioned(const DoutPrefixProvider* dpp, RadosStore* store,
		       const RGWBucketInfo& info, const std::string& name,
		       const cls_rgw_fsio_setattrs_op& in, FSIOView& guard,
		       uint64_t origin)
{
  static constexpr int tries = 3;
  for (int t = 0; t < tries; ++t) {
    VersionTarget vt;
    if (int r = resolve_version(dpp, store, info, name, &vt); r < 0) {
      return r;
    }
    switch (vt.kind) {
    case VersionTarget::Kind::HEAD: {
      auto i = in;
      i.stale_tag = stale_tag_of(dpp, store, info, name, vt.xattrs);
      return fsio_setattrs_on_head(dpp, store, info, name, std::move(i),
				   &guard.token, &guard.mtime, origin);
    }
    case VersionTarget::Kind::MARKER: {
      if (!vt.olh_fsio) {
	return -ENOENT;			// step 5a rule 1:  nothing holds it
      }
      auto o = in;
      o.instance.clear();
      o.instance_mtime = ceph::real_clock::now();
      bool found = false;
      return fsio_setattrs_olh(dpp, store, info, name, std::move(o), &found,
			       origin);
    }
    case VersionTarget::Kind::INSTANCE:
      break;
    }
    /* the view's own version first;  after a move, the version now
     * current, its tag as just read */
    std::string tag = vt.id_tag;
    ceph::real_time mtime = vt.mtime;
    if (t == 0) {
      if (!guard.instance.empty() && guard.instance != vt.instance) {
	return -ECANCELED;		// the view is of another version
      }
      tag = guard.token;
      mtime = guard.mtime;
    }
    auto i = in;
    i.target = cls_rgw_fsio_setattrs_target::INSTANCE_HEAD;
    i.stale_tag = stale_tag_of(dpp, store, info, name, vt.xattrs);
    if (int r = fsio_setattrs_on(dpp, store, info,
				 rgw_obj_key(name, vt.instance), std::move(i),
				 &tag, &mtime, origin); r < 0) {
      if (r == -EINVAL) {
	ldpp_dout_fmt(dpp, 10, "FSIO:  {}'s version {}:  xattrs {}", name,
		      vt.instance,
		      xattr_names(std::map<std::string, ceph::buffer::list>(
				    vt.xattrs.begin(), vt.xattrs.end())));
      }
      return r;
    }
    if (t == 0) {
      guard.token = tag;
      guard.mtime = mtime;
    }
    if (!vt.olh_fsio) {
      return 0;
    }
    auto o = in;
    o.instance = vt.instance;
    o.instance_mtime = mtime;
    o.current_lineage_tag = vt.lineage_tag;
    bool found = false;
    const int r = fsio_setattrs_olh(dpp, store, info, name, std::move(o),
				    &found, origin);
    if (r == 0 && found) {
      return 0;
    }
    if (r < 0 && r != -ECANCELED && r != -EINVAL) {
      return r;
    }
    /* the OLH moved (ECANCELED), names the null version (EINVAL), or no
     * session took it:  done if the version current is still this one */
    VersionTarget now;
    if (int e = resolve_version(dpp, store, info, name, &now); e < 0) {
      return e;
    }
    if (now.kind == VersionTarget::Kind::INSTANCE &&
	now.instance == vt.instance) {
      return 0;
    }
  }
  return -CLS_RGW_ERR_FSIO_BUSY;	// still moving:  the client resends
}

} // anonymous namespace

int RadosFSIODriver::setattrs(const DoutPrefixProvider* dpp,
			      const rgw_obj_key& key, const FSIOAttrSet& set,
			      const std::set<std::string>& remove,
			      const struct rgw_call_ctx* ctx, FSIOView& guard,
			      struct stat* st_out, uint64_t* change_out,
			      uint32_t flags)
{
  const auto& info = bucket->get_info();
  if (key.name.ends_with('/')) {
    return -ENOTSUP;			// directories:  legacy
  }
  /* C4:  an empty change sends nothing */
  if (!set.uid && !set.gid && !set.mode && !set.mtime && !set.atime &&
      set.xattrs.empty() && remove.empty()) {
    return 0;
  }
  /* §4.2 (A.1, round 25):  a change to S3-visible keys -- the identity's
   * S3 Files keys, user metadata -- writes a Journal-mode logging record
   * first, the object as it is now;  a logging failure fails the change.
   * Time fields are not S3-visible;  a creation has no S3 object yet */
  const bool identity = set.uid || set.gid || set.mode;
  const auto meta = [](const std::string& k) {
    return k.starts_with(RGW_ATTR_META_PREFIX);
  };
  const bool user_meta =
    std::any_of(set.xattrs.begin(), set.xattrs.end(),
		[&](const auto& kv) { return meta(kv.first); }) ||
    std::any_of(remove.begin(), remove.end(), meta);
  if ((identity || user_meta) && !(flags & SETATTRS_CREATION) &&
      bucket->get_attrs().count(RGW_ATTR_BUCKET_LOGGING)) {
    rgw_obj_key cur(key.name);
    bool target = true;
    if (info.versioned()) {
      VersionTarget vt;
      if (int r = resolve_version(dpp, store, info, key.name, &vt); r < 0) {
	return r;
      }
      target = vt.kind != VersionTarget::Kind::MARKER;
      if (vt.kind == VersionTarget::Kind::INSTANCE) {
	cur.instance = vt.instance;
      }
    }
    auto obj = bucket->get_object(cur);
    if (target && obj->load_obj_state(dpp, null_yield, true) == 0 &&
	obj->exists()) {
      auto e = obj->get_attrs().find(RGW_ATTR_ETAG);
      const auto etag = e == obj->get_attrs().end() ? std::string{}
						    : e->second.to_str();
      if (int r = fsio_log_journal(dpp, store, bucket, cur,
				   identity ? "NFS.SETATTR" : "NFS.SETXATTR",
				   etag, obj->get_size());
	  r < 0) {
	ldpp_dout_fmt(dpp, 1, "FSIO:  the logging record for {}'s change:  {}",
		      key.name, r);
	/* the logging bucket's quota check returns RGW's own code */
	return r == -ERR_QUOTA_EXCEEDED ? -EDQUOT : r;
      }
    }
  }
  cls_rgw_fsio_setattrs_op in;
  in.change = fsio_change_of(set, remove);
  in.creation = flags & SETATTRS_CREATION;
  in.xattr_flags = (flags & SETATTRS_XATTR_CREATE ?
		    cls_rgw_fsio_setattrs_op::XATTR_CREATE : 0) |
    (flags & SETATTRS_XATTR_REPLACE ? cls_rgw_fsio_setattrs_op::XATTR_REPLACE :
     0);
  int r = info.versioned() ?
    setattrs_versioned(dpp, store, info, key.name, in, guard, origin) :
    fsio_setattrs_on_head(dpp, store, info, key.name, std::move(in),
			  &guard.token, &guard.mtime, origin);
  if (r < 0) {
    return r;
  }
  /* the object after it, as a lookup shows it */
  if (st_out || change_out) {
    struct stat st{};
    FSIOView after;
    if (int e = stat_view(dpp, key, &st, nullptr, &after, 0); e == 0) {
      guard = after;
      if (st_out) {
	*st_out = st;
      }
      if (change_out) {
	/* §4.6:  the head mtime in ns, doubled */
	*change_out = 2 * uint64_t(std::chrono::duration_cast<
	  std::chrono::nanoseconds>(after.mtime.time_since_epoch()).count());
      }
    }
  }
  return 0;
}

/* §4.4, A.5:  librgw's entry changes, a directory's key or the bucket's
 * own (empty);  no view token, "changed" */
void RadosFSIODriver::entries_changed(const DoutPrefixProvider* dpp,
				      const std::string& dir)
{
  store->getRados()->fsio_notify_change(bucket->get_key(), dir, std::nullopt,
					origin);
}

int RadosObject::fsio_setattrs_head(const DoutPrefixProvider* dpp,
				    const cls_rgw_fsio_change& change,
				    bool creation, std::string* id_tag,
				    ceph::real_time* mtime)
{
  cls_rgw_fsio_setattrs_op in;
  in.change = change;
  in.creation = creation;
  return fsio_setattrs_on_head(dpp, store, bucket->get_info(), get_key().name,
			       std::move(in), id_tag, mtime);
}

/* §3.9:  the head op between the index prepare and complete, `in`'s
 * change or conditional clear guarded on `*id_tag` and sent at `*mtime`
 * + 1 ns (now for a head with none), resent on CLS_RGW_ERR_FSIO_MTIME */
int fsio_setattrs_on_head(const DoutPrefixProvider* dpp, RadosStore* store,
			  const RGWBucketInfo& info, const std::string& name,
			  cls_rgw_fsio_setattrs_op in, std::string* id_tag,
			  ceph::real_time* mtime, uint64_t origin)
{
  return fsio_setattrs_on(dpp, store, info, rgw_obj_key(name), std::move(in),
			  id_tag, mtime, origin);
}

int fsio_setattrs_on(const DoutPrefixProvider* dpp, RadosStore* store,
		     const RGWBucketInfo& info, const rgw_obj_key& key,
		     cls_rgw_fsio_setattrs_op in, std::string* id_tag,
		     ceph::real_time* mtime, uint64_t origin)
{
  const auto& name = key.name;
  auto* rados = store->getRados();
  const rgw_obj obj(info.bucket, key);
  rgw_raw_obj raw;
  rados->obj_to_raw(info.placement_rule, obj, &raw);
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  const neorados::Object oid{raw.oid};
  /* step 5:  a tracking-only head takes no index ops and keeps no ID tag */
  const bool tracking_only = id_tag->empty();
  rgwrados::index::Update index(store, info, obj);
  in.expected_id_tag = *id_tag;
  in.gateway = rados->fsio_incarnation();
  if (!tracking_only) {
    if (int r = index.prepare(dpp, CLS_RGW_OP_ADD); r < 0) {
      return r;
    }
    in.id_tag = index.tag();
    in.id_tag.push_back('\0');		// as RGW writes RGW_ATTR_ID_TAG
  }
  /* the time fields' clock, the gateway's (§4.6, A.4);  the head's RADOS
   * mtime an in-place change's + 1 ns (§2.2), and a new head has none
   * until its first write sets one */
  in.now = ceph::real_clock::now();
  in.mtime = ceph::real_clock::is_zero(*mtime) ? in.now :
    *mtime + std::chrono::nanoseconds(1);
  /* step 3:  resent at the head's mtime + 1 ns, the guard re-checked by
   * every send, no re-read */
  const auto until = ceph::mono_clock::now() +
    dpp->get_cct()->_conf.get_val<std::chrono::seconds>("rgw_fsio_join_wait");
  uint64_t ver = 0;
  int r;
  std::optional<cls_rgw_fsio_view_token> token;
  bool looked = false;			// at whose rename hold refuses it
  for (;;) {
    /* §4.3, the lease, before each write */
    if (r = store->getRados()->fsio_lease(dpp); r < 0) {
      break;
    }
    cls_rgw_fsio_setattrs_ret ret;
    sys::error_code ec, cec;
    neorados::WriteOp op;
    op.set_mtime(in.mtime);
    op.exec(neorados::cls::rgw_fsio::setattrs(in, &ret, &cec));
    store->get_neorados().execute(oid, ioc, std::move(op),
				  ceph::async::use_blocked[ec], &ver);
    r = ceph::from_error_code(ec);
    if (r == -CLS_RGW_ERR_FSIO_MTIME && ceph::mono_clock::now() < until) {
      in.mtime = ret.mtime + std::chrono::nanoseconds(1);
      continue;
    }
    if (r == -CLS_RGW_ERR_FSIO_BUSY && key.instance.empty() &&
	!std::exchange(looked, true) &&
	clear_dead_hold(dpp, store, info, name, raw.oid, ioc)) {
      continue;
    }
    token = std::move(ret.token);
    break;
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 10, "FSIO:  fsio_setattrs on {}:  {}", raw.oid,
		  cpp_strerror(-r));
    if (!tracking_only) {
      index.cancel(dpp, true);
    }
    if (r == -CLS_RGW_ERR_FSIO_DELEGATED) {
      return recall_refusing(dpp, store, info, name, raw.oid, ioc);
    }
    /* still racing after the wait:  the caller's retryable delay */
    return r == -CLS_RGW_ERR_FSIO_MTIME ? -CLS_RGW_ERR_FSIO_BUSY : r;
  }
  *id_tag = in.id_tag;
  *mtime = in.mtime;
  /* §4.4, A.5:  every fsio_setattrs reaches the other gateways;  its token
   * the view after it, unchanged by an attribute change, so their readers
   * stay as they are */
  rados->fsio_notify_change(info.bucket, name, token, origin);
  if (tracking_only) {
    return 0;
  }
  /* the index entry from a read after the call:  a later write's own
   * complete has the higher epoch and wins (§3.9) */
  std::map<std::string, ceph::buffer::list> attrs;
  boost::container::flat_map<std::string, ceph::buffer::list> fattrs;
  uint64_t head_size = 0;
  ceph::real_time head_mtime;
  sys::error_code ec;
  store->get_neorados().execute(
    oid, ioc, neorados::ReadOp{}.stat(&head_size, &head_mtime)
	.get_xattrs(&fattrs), nullptr, ceph::async::use_blocked[ec]);
  if (ec) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  the index entry of {}:  read after "
		  "fsio_setattrs:  {};  left to dir-suggest", raw.oid,
		  ec.message());
    return 0;
  }
  attrs.insert(fattrs.begin(), fattrs.end());
  uint64_t size = 0, accounted = 0;
  std::optional<RGWObjManifest> manifest;
  if (int e = rgw_head_sizes(dpp, info.placement_rule, obj, attrs, head_size,
			     &size, &accounted, &manifest); e < 0) {
    return 0;				// logged;  left to dir-suggest
  }
  rgw_bucket_dir_entry_meta meta;
  rgw_index_entry_meta(attrs, size, accounted, head_mtime, &meta);
  index.complete(dpp, ioc.get_pool(), ver, meta, true);
  return 0;
}

int fsio_setattrs_olh(const DoutPrefixProvider* dpp, RadosStore* store,
		      const RGWBucketInfo& info, const std::string& name,
		      cls_rgw_fsio_setattrs_op in, bool* found, uint64_t origin)
{
  auto* rados = store->getRados();
  rgw_raw_obj raw;
  rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket,
						 rgw_obj_key(name)), &raw);
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  in.target = cls_rgw_fsio_setattrs_target::OLH_HEAD;
  in.gateway = rados->fsio_incarnation();
  in.now = ceph::real_clock::now();
  in.mtime = in.now;
  /* step 3:  the OLH head's mtime strictly increases, as a tracking-only
   * head's does (step 5):  resent at its current + 1 ns */
  const auto until = ceph::mono_clock::now() +
    dpp->get_cct()->_conf.get_val<std::chrono::seconds>("rgw_fsio_join_wait");
  int r;
  for (;;) {
    /* §4.3, the lease, before each write */
    if (r = store->getRados()->fsio_lease(dpp); r < 0) {
      break;
    }
    cls_rgw_fsio_setattrs_ret ret;
    sys::error_code ec, cec;
    neorados::WriteOp op;
    op.set_mtime(in.mtime);
    op.exec(neorados::cls::rgw_fsio::setattrs(in, &ret, &cec));
    store->get_neorados().execute(neorados::Object{raw.oid}, ioc,
				  std::move(op), ceph::async::use_blocked[ec]);
    r = ceph::from_error_code(ec);
    if (r == -CLS_RGW_ERR_FSIO_MTIME && ceph::mono_clock::now() < until) {
      in.mtime = ret.mtime + std::chrono::nanoseconds(1);
      continue;
    }
    *found = r == 0 && ret.found;
    break;
  }
  ldpp_dout_fmt(dpp, 10, "FSIO:  fsio_setattrs on the OLH head {} for {}:  "
		"{} found {}", raw.oid, in.instance.empty() ? "(no target)" :
		in.instance, r, *found);
  if (r == -CLS_RGW_ERR_FSIO_MTIME) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  if (r == -CLS_RGW_ERR_FSIO_DELEGATED) {
    return recall_refusing(dpp, store, info, name, raw.oid, ioc);
  }
  if (r == 0) {
    rados->fsio_notify_change(info.bucket, name, std::nullopt, origin);
  }
  return r;
}

/* §4.2, bucket logging (A.1;  DECISIONS 2026-12-07):  an FSIO record in
 * Journal mode, as an S3 op's:  the object as named (an instance in a
 * versioned bucket), its size and ETag;  nothing for a bucket without a
 * logging configuration */
int fsio_log_journal(const DoutPrefixProvider* dpp, RadosStore* store,
		     Bucket* bucket, const rgw_obj_key& key,
		     const std::string& op, const std::string& etag,
		     uint64_t size)
{
  if (!bucket->get_attrs().count(RGW_ATTR_BUCKET_LOGGING)) {
    return 0;
  }
  auto obj = bucket->get_object(key);
  rgw::bucketlogging::record_input in;
  in.bucket = bucket;
  in.time = ceph::coarse_real_clock::now();
  in.version_id = key.instance;
  return rgw::bucketlogging::log_record(
    store, rgw::bucketlogging::LoggingType::Journal, obj.get(), in, op, etag,
    size, dpp, null_yield, false, false);
}

int resolve_version(const DoutPrefixProvider* dpp, RadosStore* store,
		    const RGWBucketInfo& info, const std::string& name,
		    VersionTarget* out)
{
  *out = VersionTarget{};
  auto* rados = store->getRados();
  auto read = [&](const rgw_obj_key& key,
		  boost::container::flat_map<std::string, ceph::buffer::list>* x,
		  ceph::real_time* mtime) -> int {
    rgw_raw_obj raw;
    rados->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, key), &raw);
    try {
      auto ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
				     ceph::async::use_blocked);
      uint64_t size = 0;
      sys::error_code ec;
      store->get_neorados().execute(
	neorados::Object{raw.oid}, ioc,
	neorados::ReadOp{}.stat(&size, mtime).get_xattrs(x), nullptr,
	ceph::async::use_blocked[ec]);
      return ceph::from_error_code(ec);
    } catch (const sys::system_error& e) {
      return ceph::from_error_code(e.code());
    }
  };
  boost::container::flat_map<std::string, ceph::buffer::list> hx;
  ceph::real_time hm;
  if (int r = read(rgw_obj_key(name), &hx, &hm); r < 0) {
    return r == -ENOENT ? 0 : r;	// no head:  the head form's ENOENT
  }
  /* the head itself, until the OLH names a version or a marker */
  auto head_is_it = [&] {
    if (auto i = hx.find(RGW_ATTR_ID_TAG); i != hx.end()) {
      out->id_tag = i->second.to_str();
    }
    if (auto i = hx.find(RGW_ATTR_TAIL_TAG); i != hx.end()) {
      out->tail_tag = i->second.to_str();
    }
    out->lineage_tag = fsio_lineage_tag(hx);
    out->mtime = hm;
    out->xattrs = hx;
    return 0;
  };
  auto oi = hx.find(RGW_ATTR_OLH_INFO);
  if (oi == hx.end() || !oi->second.length()) {
    return head_is_it();		// no OLH
  }
  RGWOLHInfo olh;
  try {
    auto it = oi->second.cbegin();
    decode(olh, it);
  } catch (const ceph::buffer::error& e) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  undecodable OLH info on {}:  {}",
		  name, e.what());
    return -EIO;
  }
  out->olh_fsio = std::any_of(hx.begin(), hx.end(), [](const auto& p) {
    return p.first.starts_with("user.rgw.fsio.");
  });
  if (olh.removed) {
    out->kind = VersionTarget::Kind::MARKER;
    return 0;
  }
  const auto& inst = olh.target.key.instance;
  if (inst.empty() || inst == "null") {
    out->null_current = true;
    return head_is_it();		// the null version
  }
  out->kind = VersionTarget::Kind::INSTANCE;
  out->instance = inst;
  if (int r = read(rgw_obj_key(name, inst), &out->xattrs, &out->mtime);
      r < 0) {
    return r;
  }
  if (auto i = out->xattrs.find(RGW_ATTR_ID_TAG); i != out->xattrs.end()) {
    out->id_tag = i->second.to_str();
  }
  if (auto i = out->xattrs.find(RGW_ATTR_TAIL_TAG); i != out->xattrs.end()) {
    out->tail_tag = i->second.to_str();
  }
  out->lineage_tag = fsio_lineage_tag(out->xattrs);
  return 0;
}

/* stage 3 (DECISIONS 2026-12-06):  the displacement tag in `x`, read
 * before this, when it is a dead publish's:  the OLH head's publishing
 * fields, read now, name no publish with its token.  A live publish
 * records before it tags and clears before it unrecords (G2, step 6), so
 * a tag whose token they lack was left by a publish that is over */
std::optional<std::string> stale_tag_of(
  const DoutPrefixProvider* dpp, RadosStore* store, const RGWBucketInfo& info,
  const std::string& name,
  const boost::container::flat_map<std::string, ceph::buffer::list>& x)
{
  auto t = x.find("user.rgw.fsio.displaced_by");
  if (t == x.end()) {
    return std::nullopt;
  }
  const auto token = t->second.to_str();
  rgw_raw_obj raw;
  store->getRados()->obj_to_raw(info.placement_rule,
				rgw_obj(info.bucket, rgw_obj_key(name)), &raw);
  ceph::buffer::list hb;
  try {
    auto ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
				   ceph::async::use_blocked);
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{raw.oid}, ioc,
      neorados::ReadOp{}.get_xattr("user.rgw.fsio.hdr", &hb), nullptr,
      ceph::async::use_blocked[ec]);
    if (ec && ec != sys::errc::no_such_file_or_directory &&
	ec != sys::errc::no_message_available) {
      return std::nullopt;		// unknown:  waited on, as live
    }
  } catch (const sys::system_error&) {
    return std::nullopt;
  }
  if (hb.length()) {
    cls_rgw_fsio_hdr hdr;
    try {
      auto it = hb.cbegin();
      decode(hdr, it);
    } catch (const ceph::buffer::error&) {
      return std::nullopt;
    }
    for (const auto& e : hdr.chunk_sets) {
      if (e.publishing && e.publishing->token == token) {
	return std::nullopt;		// live
      }
    }
  }
  ldpp_dout_fmt(dpp, 5, "FSIO:  {}'s displacement tag {} is a publish's "
		"that is over", name, token);
  return token;
}

/* stage 3 (§4.2 step 2, F2):  the version a versioned publish displaces:
 * the one the OLH names -- a version, or the null version, whose
 * instance head is the head:  a head with content and no OLH yet is the
 * null version too (§2.5a rule 4);  none when no version is current */
std::string displaced_of(const DoutPrefixProvider* dpp, RadosStore* store,
			 const RGWBucketInfo& info, const std::string& name,
			 const VersionTarget& vt)
{
  switch (vt.kind) {
  case VersionTarget::Kind::INSTANCE:
    return vt.instance;
  case VersionTarget::Kind::HEAD:
    return vt.null_current || !vt.id_tag.empty() ? std::string("null") :
      std::string{};
  case VersionTarget::Kind::MARKER:
    break;
  }
  /* a delete marker current:  the newest version that is not one (§4.2
   * step 3a), the key's versions listed newest first */
  std::unique_ptr<rgw::sal::Bucket> bucket;
  if (store->load_bucket(dpp, info.bucket, &bucket, null_yield) < 0) {
    return {};
  }
  rgw::sal::Bucket::ListParams params;
  params.list_versions = true;
  params.prefix = name;
  rgw::sal::Bucket::ListResults res;
  if (bucket->list(dpp, params, 1000, res, null_yield) < 0) {
    return {};
  }
  for (const auto& e : res.objs) {
    if (e.key.name == name && !e.is_delete_marker()) {
      return e.key.instance.empty() ? std::string("null") : e.key.instance;
    }
  }
  return {};
}

/* the recovery core 2.5:  shadow `cs`'s record, on its shadow head, of
 * object `name` built from version `base` (none, or "null":  the head) */
static int read_record(const DoutPrefixProvider* dpp, RadosStore* store,
		       const RGWBucketInfo& info, const std::string& name,
		       const cls_rgw_fsio_id& cs, const std::string& base,
		       cls_rgw_fsio_record* rec)
{
  rgw_raw_obj raw;
  const rgw_obj_key k = base.empty() || base == "null" ?
    rgw_obj_key(name) : rgw_obj_key(name, base);
  store->getRados()->obj_to_raw(info.placement_rule, rgw_obj(info.bucket, k),
				&raw);
  neorados::IOContext ioc;
  try {
    ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    return ceph::from_error_code(e.code());
  }
  ioc.set_key(raw.oid);
  for (const char role : {'a', 'd'}) {
    ceph::buffer::list bl;
    sys::error_code ec;
    store->get_neorados().execute(
      neorados::Object{cls_rgw_fsio_clone_name(info.bucket.marker, role, cs,
					       raw.oid)},
      ioc, neorados::ReadOp{}.get_xattr("user.rgw.fsio.rec", &bl), nullptr,
      ceph::async::use_blocked[ec]);
    if (ec) {
      continue;
    }
    try {
      auto it = bl.cbegin();
      decode(*rec, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    return 0;
  }
  return -ENOENT;
}

int RadosObject::stat_fsio_view(const DoutPrefixProvider* dpp,
				struct stat* st, Attrs* attrs,
				FSIOView* view,
				const std::optional<cls_rgw_fsio_id>& session,
				uint32_t flags,
				fu2::function_view<void(
				  const cls_rgw_fsio_id&,
				  cls_rgw_fsio_record&)> newest)
{
  if (!bucket->have_fsio()) {
    return -ENOTSUP;
  }
  /* the head by name, the OLH in a versioned bucket:  fsio_stat chooses
   * the view (§4.7 rules 13, 15;  Z3) */
  auto* rados = store->getRados();
  const auto& info = bucket->get_info();
  rgw_raw_obj raw;
  rados->obj_to_raw(info.placement_rule,
		    rgw_obj(info.bucket, rgw_obj_key(get_key().name)), &raw);
  cls_rgw_fsio_stat_op in;
  in.session = session;
  in.versioned = info.versioned();
  cls_rgw_fsio_stat_ret ret;
  sys::error_code ec;
  cls_rgw_fsio_record rec;
  int rec_r = -ENOENT;
  for (int tries = 0; ; ++tries) {
    ret = cls_rgw_fsio_stat_ret{};
    ec.clear();
    neorados::IOContext ioc;
    try {
      ioc = rgw::init_iocontext(dpp, store->get_neorados(), raw.pool,
				ceph::async::use_blocked);
      neorados::ReadOp op;
      op.exec(neorados::cls::rgw_fsio::stat(in, &ret));
      store->get_neorados().execute(neorados::Object{raw.oid}, ioc,
				    std::move(op), nullptr,
				    ceph::async::use_blocked[ec]);
    } catch (const sys::system_error& e) {
      return ceph::from_error_code(e.code());
    }
    if (ec && ec != sys::errc::no_such_file_or_directory) {
      return ceph::from_error_code(ec);
    }
    if (ec || !ret.cs || ret.view == static_cast<uint8_t>(
	  cls_rgw_fsio::stat_view_kind::NONE)) {
      break;
    }
    rec_r = read_record(dpp, store, info, get_key().name, *ret.cs, ret.base,
			&rec);
    if (rec_r != 0) {
      break;
    }
    if (newest) {
      newest(*ret.cs, rec);		// its writer's own, before the head again
    }
    /* the change value (2026-12-22, N-6):  the head's time and the
     * record's are read by two operations;  the pair is one that existed
     * at once only if the head held still across the record's read.
     * Moved, they are read again, once;  moved again, the caller is told
     * to try again (EAGAIN, NFS's delay) */
    ceph::real_time head_mtime;
    sys::error_code sec;
    store->get_neorados().execute(neorados::Object{raw.oid}, ioc,
				  neorados::ReadOp{}.stat(nullptr, &head_mtime),
				  nullptr, ceph::async::use_blocked[sec]);
    if (sec) {
      return ceph::from_error_code(sec);
    }
    if (head_mtime == ret.head_mtime) {
      break;
    }
    if (tries > 0) {
      ldpp_dout_fmt(dpp, 10, "fsio_stat {}:  the head moved across the "
		    "record's read, twice", get_key().name);
      return -EAGAIN;
    }
  }
  ldpp_dout_fmt(dpp, 10, "fsio_stat {}:  session {} view {} record {} "
		"xattrs {}", get_key().name,
		session ? session->to_str() : std::string("none"),
		ec ? -1 : int(ret.view),
		!ec && ret.cs ? ret.cs->to_str() : std::string("none"),
		xattr_names(ret.xattrs));
  if (!ec && ret.view != static_cast<uint8_t>(
	cls_rgw_fsio::stat_view_kind::NONE)) {
    /* a creation under way (§3.1, 2026-11-25), a removed name's session
     * (D6, rule 11), or the caller's own session:  the session's hints,
     * and its live attributes (Z3) */
    auto& xa = ret.xattrs;
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG;
    st->st_nlink = 1;
    uint8_t present = 0;
    cls_rgw_fsio::nfs_stat(cls_rgw_fsio::load_head_attrs(xa),
			   xa.count(std::string(rgw::unix_fields::ATTR_TYPE)),
			   ret.head_mtime, st, &present);
    /* the recovery core 2.5:  the size and time from the shadow's record,
     * the same for every gateway;  none until it has one */
    uint64_t size = 0;
    ceph::real_time mtime;
    if (ret.cs) {
      const int r = rec_r;		// read above, with the head's time
      if (r == 0) {
	size = rec.size;
	mtime = rec.mtime;
	if (view) {
	  view->record_mtime = rec.mtime;
	  view->session = ret.cs->to_str();
	}
      } else if (r != -ENOENT) {
	return r;
      }
    }
    st->st_size = size;
    /* the writer's last write, once there is one:  a new file never
     * written shows its explicit times (§4.6, A.4) */
    if (ret.data_written && !ceph::real_clock::is_zero(mtime)) {
      st->st_mtim = ceph::real_clock::to_timespec(mtime);
      /* a data write moves ctime (T9(2)):  at least the record's time */
      const auto ctime = ceph::real_clock::from_timespec(st->st_ctim);
      if (mtime > ctime) {
	st->st_ctim = st->st_mtim;
      }
    }
    if (view) {
      /* §4.7 rules 7, 8:  a session with data written, which readers
       * follow and readers of removed content move to (D2) */
      view->live = ret.live;
      view->live_size = ret.live ? size : 0;
      view->token = ret.id_tag;
      view->content_tag = ret.id_tag.empty() ? std::string{} : ret.tail_tag;
      view->mtime = ret.head_mtime;
      view->valid = true;
      view->has_uid = present & cls_rgw_fsio_identity::UID;
      view->has_gid = present & cls_rgw_fsio_identity::GID;
      view->has_mode = present & cls_rgw_fsio_identity::MODE;
      view->overwrite.reset();		// stage 4:  read with the attributes
      if (ret.overwrite) {
	const auto& i = ret.overwrite->identity;
	view->overwrite = FSIOOverwrite{ret.overwrite->session.to_str(), i.present, i.uid,
			      i.gid, i.mode};
      }
    }
    if (attrs) {
      *attrs = std::move(xa);
    }
    return 0;
  }
  /* no head, a tracking-only one, or a prefix:  the S3 op path's */
  if (int r = load_obj_state(dpp, null_yield, true); r < 0) {
    return r == -ENOENT ? -ENOTSUP : r;
  }
  if (!state.exists) {
    return -ENOTSUP;
  }
  memset(st, 0, sizeof(*st));
  st->st_mode = S_IFREG;
  st->st_nlink = 1;
  st->st_size = get_size();
  /* §4.6:  the identity and times NFS shows, by the fields */
  {
    const auto& xa = get_attrs();
    uint8_t present = 0;
    cls_rgw_fsio::nfs_stat(
      cls_rgw_fsio::load_head_attrs(xa),
      xa.count(std::string(rgw::unix_fields::ATTR_TYPE)), get_mtime(), st,
      &present);
    if (view) {
      auto i = xa.find(RGW_ATTR_ID_TAG);
      view->token = i == xa.end() ? std::string{} : i->second.to_str();
      auto t = xa.find(RGW_ATTR_TAIL_TAG);
      view->content_tag = t == xa.end() ? std::string{} : t->second.to_str();
      view->mtime = get_mtime();
      view->valid = true;
      view->has_uid = present & cls_rgw_fsio_identity::UID;
      view->has_gid = present & cls_rgw_fsio_identity::GID;
      view->has_mode = present & cls_rgw_fsio_identity::MODE;
      view->instance.clear();
      view->lineage_tag = fsio_lineage_tag(xa);
      /* stage 3:  a versioned object's view names its version, by what the
       * OLH names (DECISIONS 2026-12-06):  read again, the instance and
       * its tags together, so the guard is that version's */
      if (info.versioned()) {
	VersionTarget vt;
	if (int r = resolve_version(dpp, store, info, get_key().name, &vt);
	    r == 0 && vt.kind == VersionTarget::Kind::INSTANCE) {
	  view->instance = vt.instance;
	  view->token = vt.id_tag;
	  view->content_tag = vt.tail_tag;
	  view->mtime = vt.mtime;
	  view->lineage_tag = vt.lineage_tag;
	}
      }
    }
  }
  /* stage 4:  the current overwrite, from the same read as the attributes */
  if (view) {
    view->overwrite.reset();
    if (!ec && ret.overwrite) {
      const auto& i = ret.overwrite->identity;
      view->overwrite = FSIOOverwrite{ret.overwrite->session.to_str(), i.present, i.uid,
			    i.gid, i.mode};
    }
  }
  /* the recovery core 2.5:  a current shadow, ready or publishing:  its
   * record's size and time */
  if (!ec && ret.cs) {
    cls_rgw_fsio_record rec;
    const int r = read_record(dpp, store, info, get_key().name, *ret.cs,
			      ret.base, &rec);
    if (r < 0 && r != -ENOENT) {
      return r;
    }
    if (r == 0) {
      st->st_size = rec.size;
      if (ret.data_written && !ceph::real_clock::is_zero(rec.mtime)) {
	st->st_mtim = ceph::real_clock::to_timespec(rec.mtime);
      }
      if (view && ret.live) {
	view->live = true;
	view->live_size = rec.size;
      }
    }
  }
  if (attrs) {
    *attrs = get_attrs();
  }
  return 0;
}

} // namespace rgw::sal

namespace {
/* a neorados call that waits on the request's coroutine when it has one,
 * as radosgw's front end gives it, and blocks otherwise */
int write_y(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	    const neorados::Object& oid, const neorados::IOContext& ioc,
	    neorados::WriteOp op, optional_yield y, uint64_t* ver)
{
  sys::error_code ec;
  if (y) {
    rados.execute(oid, ioc, std::move(op), y.get_yield_context()[ec], ver);
  } else {
    maybe_warn_about_blocking(dpp);
    rados.execute(oid, ioc, std::move(op), ceph::async::use_blocked[ec], ver);
  }
  return ceph::from_error_code(ec);
}
} // anonymous namespace

/* FSIO_RADOS_DESIGN.md §3.9 (DECISIONS 2026-12-05):  set_attrs() on a file
 * head in an unversioned FSIO bucket.  fsio_s3_setattrs compares the
 * guard set and writes the change, a new ID tag and no replication trace;
 * the index entry is prepared and completed around it as set_attrs()
 * does, the entry built from the state and the change.  ECANCELED when a
 * guarded value or the guarded mtime changed, during a rename hold, or
 * still racing an mtime after rgw_fsio_join_wait;  ENOENT on a
 * tracking-only head with nothing written.  With prefix_replace (Swift
 * POST, A.2) the CLS removes the user metadata the request does not
 * name, as the head has it then */
int RGWRados::fsio_s3_setattrs(const DoutPrefixProvider* dpp,
			       RGWObjectCtx* octx, RGWBucketInfo& bucket_info,
			       const rgw_obj& src_obj,
			       std::map<std::string, bufferlist>& attrs,
			       std::map<std::string, bufferlist>* rmattrs,
			       const rgw::sal::AttrGuard* guard,
			       optional_yield y, bool log_op, bool prefix_replace)
{
  rgw_obj obj(bucket_info.bucket, rgw_obj_key(src_obj.key.name));
  RGWObjectCtx local(driver);
  if (!octx) {
    octx = &local;
  }
  RGWObjState* state = nullptr;
  RGWObjManifest* manifest = nullptr;
  /* stage 3 (item 7):  versioned, the version the request names, or the
   * one the OLH names;  the null version is the head's */
  if (bucket_info.versioned()) {
    const auto& inst = src_obj.key.instance;
    if (!inst.empty() && inst != "null") {
      obj.key.instance = inst;
    } else if (inst.empty()) {
      if (int r = get_obj_state(dpp, octx, bucket_info, obj, &state,
				&manifest, false, y); r < 0) {
	return r;
      }
      if (state->is_olh) {
	rgw_obj target;
	if (int r = follow_olh(dpp, bucket_info, *octx, state, obj, &target,
			       y); r < 0) {
	  return r;			// a delete marker current:  ENOENT
	}
	if (!target.key.instance.empty() && target.key.instance != "null") {
	  obj.key.instance = target.key.instance;
	}
      }
      state = nullptr;
      manifest = nullptr;
    }
  }
  if (int r = get_obj_state(dpp, octx, bucket_info, obj, &state, &manifest,
			    false, y); r < 0) {
    return r;
  }
  if (!state->exists) {
    return -ENOENT;
  }
  cls_rgw_fsio_s3_setattrs_op in;
  /* a dead publish's displacement tag, the OLH head read after it (only
   * when the version carries one;  DECISIONS 2026-12-06) */
  if (bucket_info.versioned()) {
    boost::container::flat_map<std::string, ceph::buffer::list> fx(
      state->fsio_attrs.begin(), state->fsio_attrs.end());
    in.stale_tag = stale_tag_of(dpp, driver, bucket_info, obj.key.name, fx);
  }
  if (guard) {
    in.expected = guard->values;
    in.expected_mtime = guard->mtime;
  }
  /* as set_attrs():  an empty value is not written, and a name both
   * removed and set is set.  §3.9:  a writer that writes back what it read
   * (Swift POST's prepare_add_del_attrs(), restore's expiry update) writes
   * only what it changed:  a value as the op's read found it is not sent,
   * so FSIO's records and the unix fields, written back unchanged, are not
   * a routed writer's */
  /* under the prefix-replace every user-metadata name the request has is
   * sent, changed or not, and the CLS removes the rest:  none is in
   * `remove` */
  auto replaced = [&](const std::string& name) {
    return prefix_replace && name.starts_with(RGW_ATTR_META_PREFIX);
  };
  for (const auto& [name, bl] : attrs) {
    if (!bl.length()) {
      continue;
    }
    if (auto i = state->attrset.find(name);
	!replaced(name) && i != state->attrset.end() &&
	i->second.contents_equal(bl)) {
      continue;
    }
    in.set[name] = bl;
  }
  if (rmattrs) {
    for (const auto& [name, bl] : *rmattrs) {
      if (!in.set.contains(name) && !replaced(name)) {
	in.remove.insert(name);
      }
    }
  }
  in.prefix_replace = prefix_replace;
  in.log_op = log_op;
  /* step 3:  a logged change moves the mtime by 1 ns, as set_attrs()
   * does;  an unlogged one moves none */
  if (log_op) {
    in.mtime = state->mtime + std::chrono::nanoseconds(1);
  }
  rgw_raw_obj raw;
  obj_to_raw(bucket_info.placement_rule, obj, &raw);
  auto& neo = driver->get_neorados();
  /* the head's pool from the local map;  init_iocontext() only for one
   * not in it, which waits for a newer map */
  neorados::IOContext ioc;
  if (auto id = neo.pool_id_in_osdmap(raw.pool.name); id) {
    ioc.set_pool(*id);
    ioc.set_ns(raw.pool.ns);
  } else {
    try {
      if (y) {
	ioc = rgw::init_iocontext(dpp, neo, raw.pool, y.get_yield_context());
      } else {
	ioc = rgw::init_iocontext(dpp, neo, raw.pool, ceph::async::use_blocked);
      }
    } catch (const sys::system_error& e) {
      return ceph::from_error_code(e.code());
    }
  }
  const neorados::Object oid{raw.oid};
  ldpp_dout_fmt(dpp, 10, "FSIO:  fsio_s3_setattrs on {}, {}", raw.oid,
		y ? "on the request's coroutine" : "blocking");
  rgwrados::index::Update index(driver, bucket_info, obj);
  if (int r = index.prepare(dpp, CLS_RGW_OP_ADD, y); r < 0) {
    return r;
  }
  in.id_tag = index.tag();
  in.id_tag.push_back('\0');		// as RGW writes RGW_ATTR_ID_TAG
  /* tests:  another writer's change, after the op's read (fsio-s3-race) */
  if (fsio_race_armed.load()) {
    std::optional<FsioS3Race> race;
    {
      std::lock_guard l{fsio_race_lock};
      if (auto i = fsio_races.find(raw.oid); i != fsio_races.end()) {
	race = std::move(i->second);
	fsio_races.erase(i);
	fsio_race_armed = !fsio_races.empty();
	++fsio_races_fired;
      }
    }
    if (race) {
      neorados::WriteOp op;
      op.setxattr(race->attr, std::move(race->value));
      (void)write_y(dpp, neo, oid, ioc, std::move(op), y, nullptr);
    }
  }
  /* step 3:  resent at the head's mtime + 1 ns, the guard set re-checked
   * by every send, no re-read */
  const auto until = ceph::mono_clock::now() +
    cct->_conf.get_val<std::chrono::seconds>("rgw_fsio_join_wait");
  uint64_t ver = 0;
  int r;
  cls_rgw_fsio_s3_setattrs_ret ret;
  for (;;) {
    ret = {};
    sys::error_code cec;
    neorados::WriteOp op;
    op.set_mtime(in.mtime);
    op.exec(neorados::cls::rgw_fsio::s3_setattrs(in, &ret, &cec));
    r = write_y(dpp, neo, oid, ioc, std::move(op), y, &ver);
    if (r == -CLS_RGW_ERR_FSIO_MTIME && ceph::mono_clock::now() < until) {
      in.mtime = ret.mtime + std::chrono::nanoseconds(1);
      continue;
    }
    break;
  }
  if (r < 0) {
    ldpp_dout_fmt(dpp, 10, "FSIO:  fsio_s3_setattrs on {}:  {}{}", raw.oid,
		  cpp_strerror(-r), ret.tracking_only ? " (tracking-only)" : "");
    /* a tracking-only head (an S3 DELETE during a session):  no log
     * record, so the deleted object is not listed again */
    index.cancel(dpp, log_op && r != -ENOENT);
    /* §3.9 (DECISIONS 2026-12-06):  a rename hold, and an mtime still
     * racing after rgw_fsio_join_wait, are the op's conflict as a changed
     * guarded value is:  each op maps -ECANCELED as it always has */
    if (r == -CLS_RGW_ERR_FSIO_BUSY || r == -CLS_RGW_ERR_FSIO_MTIME) {
      return -ECANCELED;
    }
    return r;
  }
  for (const auto& [name, bl] : in.set) {
    if (name != RGW_ATTR_DELETE_AT) {
      continue;
    }
    try {
      ceph::real_time ts;
      auto it = bl.cbegin();		// a malformed value throws
      decode(ts, it);
      rgw_obj_index_key obj_key;
      obj.key.get_index_key(&obj_key);
      obj_expirer->hint_add(dpp, ts, obj.bucket.tenant, obj.bucket.name,
			    obj.bucket.bucket_id, obj_key);
    } catch (const buffer::error&) {
      ldpp_dout_fmt(dpp, 0, "ERROR: failed to decode {} attr",
		    RGW_ATTR_DELETE_AT);
    }
  }
  /* §4.4, A.5:  every attribute change reaches the other gateways */
  fsio_notify_change(obj.bucket, obj.key.name, ret.token);
  /* as set_attrs() leaves the object's state */
  if (rmattrs) {
    for (const auto& [name, bl] : *rmattrs) {
      state->attrset.erase(name);
    }
  }
  state->attrset.erase(RGW_ATTR_OBJ_REPLICATION_TRACE);
  for (const auto& [name, bl] : attrs) {
    state->attrset[name] = bl;
  }
  state->obj_tag.clear();
  state->obj_tag.append(in.id_tag);
  if (auto i = state->attrset.find(RGW_ATTR_ID_TAG);
      i != state->attrset.end()) {
    i->second = state->obj_tag;
  }
  if (log_op) {
    state->mtime = in.mtime;
  }
  /* the index entry from the state and the change, as set_attrs()
   * builds it:  the write's epoch orders it, so a later write's own
   * complete wins (§3.9) */
  rgw_bucket_dir_entry_meta meta;
  rgw_index_entry_meta(state->attrset, state->size, state->accounted_size,
		       state->mtime, &meta);
  index.complete(dpp, ioc.get_pool(), ver, meta, log_op);
  return 0;
}
