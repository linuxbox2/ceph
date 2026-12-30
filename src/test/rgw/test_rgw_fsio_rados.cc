// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The RADOS FSIO driver's harness (FSIO_RADOS_WORK_PLAN.md, Phase 3, the
 * driver's step 1):  RadosStore brought up from $CEPH_CONF on a RADOS
 * vstart whose zonegroup has the fsio feature, and each FSIO op called
 * through the SAL directly, with no librgw.  Each op's tests land with
 * the op. */

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <atomic>
#include <future>
#include <thread>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "cls/rgw/cls_rgw_fsio_head_attrs.h"
#include "cls/rgw/cls_rgw_types.h"
#include "common/async/blocked_completion.h"
#include "common/async/context_pool.h"
#include "common/common_init.h"
#include "common/error_code.h"
#include "common/random_string.h"
#include "global/global_context.h"
#include "gtest/gtest.h"
#include "include/neorados/RADOS.hpp"
#include "include/rados/librados.hpp"
#include "neorados/cls/rgw_fsio.h"
#include "neorados/cls/version.h"
#include "rgw/driver/rados/rgw_fsio_state_index.h"
#include "rgw/driver/rados/rgw_fsio_incarnations.h"
#include "rgw/driver/rados/rgw_fsio_lock.h"
#include "rgw/driver/rados/rgw_fsio_node.h"
#include "rgw/driver/rados/rgw_fsio_object.h"
#include "rgw/driver/rados/rgw_fsio_watch.h"
#include "rgw/driver/rados/rgw_obj_manifest.h"
#include "rgw/driver/rados/rgw_bucket_index_neo.h"
#include "rgw/driver/rados/rgw_etag_verifier.h"
#include "rgw/driver/rados/rgw_rados.h"
#include "rgw/driver/rados/rgw_sal_rados.h"
#include "rgw/driver/rados/rgw_tools.h"
#include "common/split.h"
#include "rgw/rgw_acl.h"
#include "rgw/rgw_bucket_encryption.h"
#include "rgw/rgw_bucket_logging.h"
#include "rgw/rgw_fh_key.h"
#include "rgw/rgw_common.h"
#include "rgw/rgw_hex.h"
#include "rgw/rgw_object_ownership.h"
#include "rgw/rgw_perf_counters.h"
#include "rgw/rgw_tag.h"
#include "rgw/rgw_xml.h"
#include "rgw/rgw_req_context.h"
#include "rgw/rgw_sal.h"
#include "rgw/rgw_sal_config.h"
#include "rgw/rgw_zone.h"

#define dout_subsys ceph_subsys_rgw

/* FSIO_RADOS_DESIGN.md §7:  the bucket's FSIO subinterface, for an object */
[[maybe_unused]] rgw::sal::Object::FSIOResult fsio_open(
  rgw::sal::Object* obj, const DoutPrefixProvider* dpp, uint32_t flags = 0,
  const rgw::sal::Object::FSIOCreateSpec* spec = nullptr,
  const rgw_owner* writer = nullptr)
{
  auto* fd = obj->get_bucket()->fsio();
  if (!fd) {
    return {-ENOTSUP, nullptr};
  }
  return fd->open(dpp, obj->get_key(), flags, spec, writer);
}
[[maybe_unused]] int fsio_stat(rgw::sal::Object* obj,
			       const DoutPrefixProvider* dpp, struct stat* st,
			       rgw::sal::Attrs* attrs, uint32_t flags)
{
  auto* fd = obj->get_bucket()->fsio();
  return fd ? fd->stat_view(dpp, obj->get_key(), st, attrs, nullptr, flags)
	    : -ENOTSUP;
}

namespace {

/* the driver, brought up once for the run as a gateway's is, but with
 * every background thread off:  the tests drive it synchronously */
class DriverEnv : public ::testing::Environment {
public:
  boost::intrusive_ptr<CephContext> cct;
  std::unique_ptr<DoutPrefix> dpp;
  std::unique_ptr<ceph::async::io_context_pool> pool;
  std::unique_ptr<rgw::sal::ConfigStore> cfgstore;
  rgw::SiteConfig site;
  rgw::sal::Driver* driver = nullptr;

  void SetUp() override {
    std::vector<const char*> args;	// $CEPH_CONF, $CEPH_ARGS
    cct = rgw_global_init(nullptr, args, CEPH_ENTITY_TYPE_CLIENT,
			  CODE_ENVIRONMENT_UTILITY, 0);
    common_init_finish(g_ceph_context);
    /* as AppMain does:  each test checks fsio_destroyed_open */
    ASSERT_EQ(0, rgw_perf_start(g_ceph_context));
    dpp = std::make_unique<DoutPrefix>(g_ceph_context, ceph_subsys_rgw,
				       "fsio rados test: ");
    pool = std::make_unique<ceph::async::io_context_pool>(
      cct->_conf->rgw_thread_pool_size);
    auto cfg = DriverManager::get_config(true, g_ceph_context);
    ASSERT_EQ("rados", cfg.store_name);
    cfgstore = DriverManager::create_config_store(
      dpp.get(), g_conf().get_val<std::string>("rgw_config_store"));
    ASSERT_TRUE(cfgstore);
    ASSERT_EQ(0, site.load(dpp.get(), null_yield, cfgstore.get()));
    /* no background threads;  the cache stays on, since RGWSI_Notify,
     * which FSIO's notifies ride, starts only with it (design §4.3) */
    driver = DriverManager::get_storage(dpp.get(), g_ceph_context, cfg,
					*pool, site, false, false, false,
					false, false, false, false, false,
					false, null_yield, cfgstore.get(),
					true /* use_cache */,
					true /* use_gc:  no thread, the tests
						run GC passes */);
    ASSERT_NE(nullptr, driver);
    /* its incarnation, as a gateway's presence start takes it, after its
     * watches */
    ASSERT_EQ(0, static_cast<rgw::sal::RadosStore*>(driver)->getRados()
	      ->fsio_incarnation_create(dpp.get()));
  }

  void TearDown() override {
    if (driver) {
      auto* store = static_cast<rgw::sal::RadosStore*>(driver);
      auto* rados = store->getRados();
      if (rados->fsio_control_ioc) {
	(void)rgw::fsio::incarnation_remove(dpp.get(), store->get_neorados(),
					    *rados->fsio_control_ioc,
					    rados->fsio_incarnation());
      }
      driver->shutdown();
      DriverManager::close_storage(driver);
      driver = nullptr;
    }
  }
};

DriverEnv* env;

/* the harness store's incarnation (recovery core step 2:  not its RADOS
 * client's id), which its handles and its lock coordinator carry */
uint64_t env_incarnation()
{
  return static_cast<rgw::sal::RadosStore*>(env->driver)->getRados()
    ->fsio_incarnation();
}

/* each test its own bucket, removed with its objects after */
class FSIORados : public ::testing::Test {
protected:
  std::unique_ptr<rgw::sal::Bucket> bucket;
  ACLOwner owner;
  uint64_t destroyed_open = 0;

  void SetUp() override {
    ASSERT_NE(nullptr, env->driver);
    destroyed_open = perfcounter->get(l_rgw_fsio_destroyed_open);
    owner.id = rgw_user{"", "fsio-rados-test"};
    owner.display_name = "fsio rados test";
    rgw_bucket b;
    b.name = "fsio-test-" + gen_rand_alphanumeric_lower(g_ceph_context, 12);
    env->driver->load_bucket(env->dpp.get(), b, &bucket, null_yield);
    ASSERT_NE(nullptr, bucket);
    rgw::sal::Bucket::CreateParams params;
    params.owner = owner.id;
    params.zonegroup_id = env->site.get_zonegroup().get_id();
    params.placement_rule = env->site.get_zonegroup().default_placement;
    params.zone_placement = rgw::find_zone_placement(
      env->dpp.get(), env->site.get_zone_params(), params.placement_rule);
    ASSERT_EQ(0, bucket->create(env->dpp.get(), params, null_yield));
  }

  void TearDown() override {
    EXPECT_EQ(destroyed_open, perfcounter->get(l_rgw_fsio_destroyed_open))
      << "an FSIO object destroyed while open";
    if (bucket) {
      /* a writer a test leaves open holds FSIO state the bucket's removal
       * refuses;  the purge strips it (shadow chunks leak until step 10) */
      static_cast<rgw::sal::RadosStore*>(env->driver)->getRados()->fsio_purge(
	env->dpp.get(), bucket->get_info(), null_yield);
      bucket->remove(env->dpp.get(), true /* purge */, null_yield);
    }
  }

  /* ADeadGatewaysOpenHoldsOffADeny, ADeadGatewaysWriteHoldsOffADeny */
  void dead_gateways_open(bool writer);

  /* an object as an S3 PUT writes it:  the content an open clones;  in a
   * bucket with versioning enabled, a new version, its instance returned */
  int put(const std::string& key, const std::string& data,
	  std::string* instance = nullptr, rgw::sal::Attrs attrs = {}) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    if (bucket->versioning_enabled()) {
      obj->gen_rand_obj_instance_name();
    }
    if (instance) {
      *instance = obj->get_key().instance;
    }
    auto writer = env->driver->get_atomic_writer(
      env->dpp.get(), null_yield, obj.get(), owner, nullptr, 0,
      gen_rand_alphanumeric(g_ceph_context, 16));
    if (int r = writer->prepare(null_yield); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    bl.append(data);
    if (int r = writer->process(std::move(bl), 0); r < 0) {
      return r;
    }
    if (int r = writer->process({}, data.size()); r < 0) {
      return r;
    }
    ceph::real_time mtime;
    req_context rctx{env->dpp.get(), null_yield, nullptr};
    return writer->complete(data.size(), "", &mtime, ceph::real_time(),
			    attrs, std::nullopt, ceph::real_time(), nullptr,
			    nullptr, nullptr, nullptr, nullptr, rctx, 0);
  }

  /* the store's neorados client, and the context of the pool an
   * object's head is in */
  neorados::RADOS& neo() {
    return static_cast<rgw::sal::RadosStore*>(env->driver)->get_neorados();
  }
  rgw_raw_obj head_of(const std::string& key) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    rgw_raw_obj head;
    static_cast<rgw::sal::RadosObject*>(obj.get())->get_raw_obj(&head);
    return head;
  }
  rgw_raw_obj instance_of(const std::string& key, const std::string& inst) {
    auto obj = bucket->get_object(rgw_obj_key(key, inst));
    rgw_raw_obj raw;
    static_cast<rgw::sal::RadosObject*>(obj.get())->get_raw_obj(&raw);
    return raw;
  }
  /* an instance head's open count (§2.5), if it has one */
  std::optional<cls_rgw_fsio_ocnt> ocnt_of(const rgw_raw_obj& ih) {
    ceph::buffer::list bl;
    boost::system::error_code ec;
    neorados::ReadOp op;
    op.get_xattr("user.rgw.fsio.ocnt", &bl, &ec);
    neo().execute(neorados::Object{ih.oid}, ioc_of(ih.pool), std::move(op),
		  nullptr, ceph::async::use_blocked[ec]);
    if (ec || !bl.length()) {
      return std::nullopt;
    }
    cls_rgw_fsio_ocnt o;
    auto it = bl.cbegin();
    decode(o, it);
    return o;
  }
  void set_versioning(uint32_t flags) {
    bucket->get_info().flags &= ~(BUCKET_VERSIONED | BUCKET_VERSIONS_SUSPENDED);
    bucket->get_info().flags |= flags;
    ASSERT_EQ(0, bucket->put_info(env->dpp.get(), false, ceph::real_time(),
				  null_yield));
  }
  neorados::IOContext ioc_of(const rgw_pool& pool) {
    return rgw::init_iocontext(env->dpp.get(), neo(), pool,
			       ceph::async::use_blocked);
  }
  /* the instance the OLH names */
  std::string olh_instance(const std::string& key) {
    const auto head = head_of(key);
    ceph::buffer::list bl;
    boost::system::error_code ec;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  neorados::ReadOp{}.get_xattr(RGW_ATTR_OLH_INFO, &bl), nullptr,
		  ceph::async::use_blocked[ec]);
    if (ec) {
      return {};
    }
    RGWOLHInfo info;
    auto it = bl.cbegin();
    decode(info, it);
    return info.target.key.instance;
  }

  /* a head's FSIO records, as the class reads them:  its header, if any,
   * and an incarnation's record, if any (§2.2) */
  struct Records {
    std::optional<cls_rgw_fsio_hdr> hdr;
    std::optional<cls_rgw_fsio_opens> opens;
    bool any_fsio = false;
  };
  Records records_of(const rgw_raw_obj& head, uint64_t incarnation) {
    boost::container::flat_map<std::string, ceph::buffer::list> attrs;
    neorados::ReadOp op;
    op.get_xattrs(&attrs, nullptr);
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  std::move(op), nullptr, ceph::async::use_blocked);
    Records r;
    const auto mine = fmt::format("user.rgw.fsio.m.{:016x}", incarnation);
    for (auto& [k, v] : attrs) {
      if (!k.starts_with("user.rgw.fsio.")) {
	continue;
      }
      r.any_fsio = true;
      auto it = v.cbegin();
      if (k == "user.rgw.fsio.hdr") {
	decode(r.hdr.emplace(), it);
      } else if (k == mine) {
	decode(r.opens.emplace(), it);
      }
    }
    return r;
  }

  /* an object's bytes, read whole;  nullopt if it does not exist */
  std::optional<std::string> bytes_of(const rgw_raw_obj& raw) {
    auto ioc = ioc_of(raw.pool);
    if (!raw.loc.empty()) {
      ioc.set_key(raw.loc);
    }
    uint64_t size = 0;
    ceph::buffer::list bl;
    neorados::ReadOp op;
    op.stat(&size, nullptr);
    op.read(0, 0, &bl);
    boost::system::error_code ec;
    neo().execute(neorados::Object{raw.oid}, ioc, std::move(op), nullptr,
		  ceph::async::use_blocked[ec]);
    if (ec) {
      return std::nullopt;
    }
    return bl.to_str();
  }

  /* the recovery core 2.2:  the record on a writer's shadow head (the
   * head's data chunk's clone, for an object with data in its head) */
  std::optional<cls_rgw_fsio_record> record_on(const rgw_raw_obj& raw) {
    auto ioc = ioc_of(raw.pool);
    if (!raw.loc.empty()) {
      ioc.set_key(raw.loc);
    }
    ceph::buffer::list bl;
    boost::system::error_code ec;
    neo().execute(neorados::Object{raw.oid}, ioc,
		  neorados::ReadOp{}.get_xattr("user.rgw.fsio.rec", &bl, &ec),
		  nullptr, ceph::async::use_blocked[ec]);
    if (ec || !bl.length()) {
      return std::nullopt;
    }
    cls_rgw_fsio_record r;
    auto it = bl.cbegin();
    decode(r, it);
    return r;
  }

  /* the chunks of an object's current manifest, head first */
  std::vector<rgw_raw_obj> chunks_of(const std::string& key,
				     const std::string& inst = {}) {
    auto head = inst.empty() ? head_of(key) : instance_of(key, inst);
    ceph::buffer::list bl;
    neorados::ReadOp op;
    op.get_xattr(RGW_ATTR_MANIFEST, &bl, nullptr);
    boost::system::error_code ec;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  std::move(op), nullptr, ceph::async::use_blocked[ec]);
    EXPECT_FALSE(ec) << "the manifest of " << head.oid << ":  "
		     << ec.message();
    if (ec) {
      return {};
    }
    RGWObjManifest m;
    auto it = bl.cbegin();
    decode(m, it);
    auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
    std::vector<rgw_raw_obj> v;
    for (auto p = m.obj_begin(env->dpp.get()); p != m.obj_end(env->dpp.get());
	 ++p) {
      v.push_back(p.get_location().get_raw_obj(rados));
    }
    return v;
  }

  /* §2.4:  a chunk's clone in a shadow, f(anchor, id) */
  rgw_raw_obj clone_of(const rgw_raw_obj& chunk, const cls_rgw_fsio_id& id) {
    rgw_raw_obj c = chunk;
    c.oid = cls_rgw_fsio_clone_name(bucket->get_marker(), 'd', id, chunk.oid);
    c.loc = chunk.loc.empty() ? chunk.oid : chunk.loc;
    return c;
  }

  std::unique_ptr<rgw::sal::Object::FSIOObject> open(const std::string& key,
						      bool writer) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(), writer ? rgw::sal::Object::FSIOObject::OPEN_FLAG_WRITE
			     : rgw::sal::Object::FSIOObject::OPEN_FLAG_NONE);
    EXPECT_EQ(0, r);
    return std::move(fh);
  }
  static rgw::sal::RadosFSIOObject* rados_fsio(
    const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh) {
    return static_cast<rgw::sal::RadosFSIOObject*>(fh.get());
  }
  /* §4.1:  a writer's shadow is built at its first data write;  this is
   * that write's construction alone, the content left as it is */
  void construct(const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh) {
    ASSERT_EQ(0, rados_fsio(fh)->ensure_constructed(env->dpp.get()));
  }
  /* bytes whose value depends on their offset and the seed, so a read from
   * the wrong place or the wrong content shows */
  static std::string pattern(uint64_t size, int seed) {
    std::string s(size, '\0');
    for (uint64_t i = 0; i < size; ++i) {
      s[i] = static_cast<char>((i * 31 + (i >> 12) * 7 + seed * 101) & 0xff);
    }
    return s;
  }
  /* preadv into buffers of the given lengths, concatenated;  its return */
  static int read(const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh,
		  uint64_t ofs, const std::vector<size_t>& lens,
		  std::string* out) {
    std::vector<std::string> bufs;
    std::vector<struct iovec> iov;
    for (auto l : lens) {
      bufs.emplace_back(l, '\xee');
    }
    for (auto& b : bufs) {
      iov.push_back({b.data(), b.size()});
    }
    uint64_t n = 0;
    int r = fh->preadv(iov.data(), iov.size(), ofs, &n, 0);
    out->clear();
    for (auto& b : bufs) {
      out->append(b);
    }
    out->resize(n);
    return r;
  }
  std::string read(const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh,
		   uint64_t ofs, size_t len) {
    std::string out;
    EXPECT_EQ(0, read(fh, ofs, {len}, &out));
    return out;
  }
  /* pwritev from buffers holding the pieces;  its return */
  static int write(const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh,
		   uint64_t ofs, const std::vector<std::string>& pieces,
		   uint64_t* n = nullptr) {
    std::vector<std::string> bufs(pieces);
    std::vector<struct iovec> iov;
    for (auto& b : bufs) {
      iov.push_back({b.data(), b.size()});
    }
    uint64_t done = 0;
    int r = fh->pwritev(iov.data(), iov.size(), ofs, &done, 0);
    if (n) {
      *n = done;
    }
    return r;
  }
  /* the reserved runs of a shadow, as its record on the head holds them */
  std::vector<cls_rgw_fsio_run> extent_of(const std::string& key,
					  const cls_rgw_fsio_id& id) {
    auto rec = records_of(head_of(key), 0);
    if (!rec.hdr) {
      return {};
    }
    auto* e = entry_of(*rec.hdr, id);
    if (!e || !e->shadow) {
      return {};
    }
    return e->shadow->extent;
  }

  /* the recovery core 2.1:  a shadow's record, on its shadow head,
   * of the object `key`;  its size and its truncate count */
  std::optional<cls_rgw_fsio_record> record_of(const std::string& key,
					       const cls_rgw_fsio_id& id) {
    const auto head = head_of(key);
    for (const char role : {'a', 'd'}) {	// the driver's order
      const rgw_raw_obj raw{head.pool,
			    cls_rgw_fsio_clone_name(bucket->get_marker(), role,
						    id, head.oid),
			    head.oid};
      if (auto r = record_on(raw)) {
	return r;
      }
    }
    return std::nullopt;
  }
  std::optional<uint64_t> recorded_size(const std::string& key,
					const cls_rgw_fsio_id& id) {
    auto r = record_of(key, id);
    return r ? std::optional<uint64_t>(r->size) : std::nullopt;
  }
  std::optional<uint64_t> recorded_tc(const std::string& key,
				      const cls_rgw_fsio_id& id) {
    auto r = record_of(key, id);
    return r ? std::optional<uint64_t>(r->tc) : std::nullopt;
  }
  /* a writer handle of the test's own on a head, as another gateway's:  a
   * raw fsio_join as writer, its first sequenced call;  its handle */
  cls_rgw_fsio_handle raw_writer(const rgw_raw_obj& head, uint64_t number) {
    const cls_rgw_fsio_handle th{static_cast<rgw::sal::RadosStore*>(
				   env->driver)->getRados()->fsio_incarnation(),
				 number};
    cls_rgw_fsio_join_op in;
    in.caller = th;
    in.seq = 1;
    in.writer = true;
    in.nonce = 1;
    in.counter_seed = 1;
    in.marker = bucket->get_marker();
    cls_rgw_fsio_join_ret ret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, &ret));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(op),
		  ceph::async::use_blocked);
    return th;
  }

  /* fstat's size;  -1 on its error */
  static int64_t size_of(const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh) {
    struct stat st;
    if (fh->fstat(&st, 0) < 0) {
      return -1;
    }
    EXPECT_TRUE(S_ISREG(st.st_mode));
    return st.st_size;
  }

  /* where got first differs from want, and whose bytes are there instead */
  static std::string diff(const std::string& got, const std::string& want,
			  const std::string& other) {
    if (got == want) {
      return "same";
    }
    if (got.size() != want.size()) {
      return fmt::format("{} bytes, not {}", got.size(), want.size());
    }
    uint64_t i = 0;
    while (got[i] == want[i]) {
      ++i;
    }
    uint64_t j = i;
    while (j < got.size() && got[j] != want[j]) {
      ++j;
    }
    const bool theirs = got.compare(i, j - i, other, i, j - i) == 0;
    return fmt::format("differs at {} for {} bytes, {}", i, j - i,
		       theirs ? "the other content's" : "neither content's");
  }

  /* a RADOS object's bytes changed or removed directly:  a state the driver
   * must handle, made by the test */
  void write_raw(const rgw_raw_obj& raw, uint64_t off, const std::string& d) {
    auto ioc = ioc_of(raw.pool);
    ioc.set_key(raw.loc.empty() ? raw.oid : raw.loc);
    ceph::buffer::list bl;
    bl.append(d);
    neorados::WriteOp op;
    op.write(off, std::move(bl));
    neo().execute(neorados::Object{raw.oid}, ioc, std::move(op),
		  ceph::async::use_blocked);
  }
  void remove_raw(const rgw_raw_obj& raw) {
    auto ioc = ioc_of(raw.pool);
    if (!raw.loc.empty()) {
      ioc.set_key(raw.loc);
    }
    neorados::WriteOp op;
    op.remove();
    boost::system::error_code ec;
    neo().execute(neorados::Object{raw.oid}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
    EXPECT_FALSE(ec) << "removing " << raw.oid << " (" << raw.loc << "):  "
		     << ec.message();
  }

  static const cls_rgw_fsio_chunk_set* entry_of(const cls_rgw_fsio_hdr& hdr,
						const cls_rgw_fsio_id& id) {
    for (const auto& e : hdr.chunk_sets) {
      if (e.id == id) {
	return &e;
      }
    }
    return nullptr;
  }

  /* the open hints a handle holds on a head or an instance head,
   * found on the shard of that head's oid (§2.7);  a shard holds other
   * instance heads' hints too, so an instance head's are its own key's */
  int open_hints(const rgw_raw_obj& head, const cls_rgw_fsio_handle& h,
		     cls_rgw_fsio_hint_target target =
		       cls_rgw_fsio_hint_target::HEAD,
		     cls_rgw_fsio_hint_kind kind =
		       cls_rgw_fsio_hint_kind::OPEN) {
    auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
    const auto shards = static_cast<uint32_t>(
      g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
    const auto shard = rgw::fsio::state_index_shard_oid(
      rgw::fsio::state_index_shard(head.oid, shards));
    cls_rgw_fsio_hint_list_op in;
    in.bucket = bucket->get_key();
    in.incarnation = h.incarnation;
    cls_rgw_fsio_hint_list_ret ret;
    neorados::ReadOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_list(in, &ret));
    neo().execute(neorados::Object{shard}, rados->fsio_state_index_ioc(),
		  std::move(op), nullptr, ceph::async::use_blocked);
    return std::count_if(ret.hints.begin(), ret.hints.end(),
			 [&](const cls_rgw_fsio_hint& x) {
			   return x.kind == kind && x.handle == h.handle &&
			     x.target == target &&
			     (target != cls_rgw_fsio_hint_target::INSTANCE_HEAD ||
			      instance_of(x.key.name, x.key.instance).oid ==
				head.oid);
			 });
  }

  /* an object's content as an S3 GET reads it */
  int get(const std::string& key, std::string* data,
	  const std::string& instance = {}) {
    auto obj = bucket->get_object(rgw_obj_key(key, instance));
    auto rop = obj->get_read_op();
    if (int r = rop->prepare(null_yield, env->dpp.get()); r < 0) {
      return r;
    }
    /* a read returns at most one RADOS object's bytes, and their count */
    ceph::buffer::list bl;
    const int64_t size = obj->get_size();
    for (int64_t ofs = 0; ofs < size; ) {
      ceph::buffer::list part;
      int r = rop->read(ofs, size - 1, part, null_yield, env->dpp.get());
      if (r < 0) {
	return r;
      }
      if (r == 0) {
	return -EIO;			// no progress short of the size
      }
      ofs += r;
      bl.claim_append(part);
    }
    *data = bl.to_str();
    return 0;
  }

  /* the object as radosgw's GET reads it:  iterate(), the manifest's
   * stripes in order */
  int get_iterate(const std::string& key, std::string* data) {
    struct Collect : public RGWGetDataCB {
      std::string data;
      int handle_data(ceph::buffer::list& bl, off_t ofs, off_t len) override {
	data.append(bl.c_str() + ofs, len);
	return 0;
      }
    } c;
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto rop = obj->get_read_op();
    if (int r = rop->prepare(null_yield, env->dpp.get()); r < 0) {
      return r;
    }
    const int64_t size = obj->get_size();
    if (size > 0) {
      if (int r = rop->iterate(env->dpp.get(), 0, size - 1, &c, null_yield);
	  r < 0) {
	return r;
      }
    }
    *data = std::move(c.data);
    return 0;
  }
};

} // anonymous namespace

/* the harness itself:  the zonegroup serves FSIO, and an object put
 * through the SAL reads back whole, across chunk boundaries */
TEST_F(FSIORados, BringUp)
{
  ASSERT_TRUE(env->site.get_zonegroup().supports(rgw::zone_features::fsio));
  const std::string data(9 << 20, 'x');	// three 4 MiB chunks, the last short
  ASSERT_EQ(0, put("obj", data));
  std::string back;
  ASSERT_EQ(0, get("obj", &back));
  ASSERT_EQ(data, back);
}

/* recovery core step 2:  the incarnation is a number of the class's
 * sequence in fsio.incarnations, not the RADOS client;  its key names the
 * client, whose watches on the liveness objects make it live, and its
 * fsio_* calls carry the incarnation, whatever client sends them */
TEST_F(FSIORados, IncarnationIsItsKeysAndItsClientWatches)
{
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  auto& neo = store->get_neorados();
  const uint64_t inc = rados->fsio_incarnation();
  ASSERT_NE(0u, inc);
  ASSERT_TRUE(rados->fsio_control_ioc);
  std::map<uint64_t, rgw::fsio::incarnation_record> keys;
  ASSERT_EQ(0, rgw::fsio::incarnations_read(env->dpp.get(), neo,
					    *rados->fsio_control_ioc, &keys));
  ASSERT_TRUE(keys.contains(inc));
  EXPECT_EQ(neo.instance_id(), keys[inc].client);
  boost::container::flat_set<uint64_t> live;
  ASSERT_EQ(0, rgw::fsio::live_incarnations(
	      env->dpp.get(), neo, *rados->fsio_control_ioc,
	      g_conf()->rgw_num_control_oids, &live));
  EXPECT_TRUE(live.contains(inc)) << "its client watches";

  /* each liveness object is watched by this incarnation */
  ASSERT_TRUE(rados->fsio_watch);
  auto cioc = rgw::init_iocontext(
    env->dpp.get(), neo, env->site.get_zone_params().control_pool,
    ceph::async::use_blocked);
  for (int i = 0; i < g_conf()->rgw_num_control_oids; ++i) {
    std::vector<neorados::ObjWatcher> watchers;
    neorados::ReadOp op;
    op.list_watchers(&watchers, nullptr);
    neo.execute(neorados::Object{rgw::fsio::Watch::oid(i)}, cioc,
		std::move(op),
		nullptr, ceph::async::use_blocked);
    ASSERT_TRUE(std::any_of(watchers.begin(), watchers.end(),
			    [client = neo.instance_id()](const auto& w) {
			      return w.watcher_id ==
				static_cast<int64_t>(client);
			    }))
      << rgw::fsio::Watch::oid(i) << " has no watcher client."
      << neo.instance_id();
  }
  ASSERT_TRUE(rados->fsio_watch->since_confirmed());

  /* an fsio_* call carries the incarnation, not its client's id */
  ASSERT_EQ(0, put("obj", "data"));
  auto obj = bucket->get_object(rgw_obj_key("obj"));
  rgw_raw_obj head;
  static_cast<rgw::sal::RadosObject*>(obj.get())->get_raw_obj(&head);
  auto hioc = rgw::init_iocontext(env->dpp.get(), neo, head.pool,
				  ceph::async::use_blocked);
  auto join = [&](uint64_t incarnation, cls_rgw_fsio_join_ret* ret) {
    cls_rgw_fsio_join_op in;
    in.caller = cls_rgw_fsio_handle{incarnation, 1};
    in.seq = 1;
    in.nonce = 1;
    in.counter_seed = 10;
    in.marker = bucket->get_marker();
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, ret));
    boost::system::error_code ec;
    neo.execute(neorados::Object{head.oid}, hioc, std::move(op),
		ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  };
  cls_rgw_fsio_join_ret ret;
  ASSERT_EQ(0, join(inc, &ret));
  cls_rgw_fsio_leave_op in;
  in.caller = cls_rgw_fsio_handle{inc, 1};
  in.seq = 2;
  in.cs = ret.bound;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::leave(in));
  boost::system::error_code ec;
  neo.execute(neorados::Object{head.oid}, hioc, std::move(op),
	      ceph::async::use_blocked[ec]);
  ASSERT_EQ(0, ceph::from_error_code(ec));
}

/* the driver's step 3, the open:  a reader's open adds its open hint
 * and binds its handle to the published chunk set;  its close takes both
 * away, leaving no FSIO state (FSIO design §3.1, §3.4, §4.3) */
TEST_F(FSIORados, ReaderBindsPublished)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, 'r')));
  const auto head = head_of("obj");
  auto obj = bucket->get_object(rgw_obj_key("obj"));
  auto [r, fh] = fsio_open(obj.get(), env->dpp.get(),
				      rgw::sal::Object::FSIOObject::OPEN_FLAG_NONE);
  ASSERT_EQ(0, r);
  ASSERT_TRUE(fh);
  auto* hdl = static_cast<rgw::sal::RadosFSIOObject*>(fh.get());
  const auto h = hdl->handle();

  auto rec = records_of(head, h.incarnation);
  ASSERT_TRUE(rec.hdr);
  ASSERT_TRUE(rec.opens);
  auto ho = rec.opens->handles.find(h.handle);
  ASSERT_NE(rec.opens->handles.end(), ho);
  auto c = ho->second.chunk_sets.find(hdl->bound());
  ASSERT_NE(ho->second.chunk_sets.end(), c);
  EXPECT_EQ(1u, c->second.readers);
  EXPECT_EQ(0u, c->second.writers);
  auto e = std::find_if(rec.hdr->chunk_sets.begin(), rec.hdr->chunk_sets.end(),
			[&](const auto& x) { return x.id == hdl->bound(); });
  ASSERT_NE(rec.hdr->chunk_sets.end(), e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED, e->state);
  EXPECT_FALSE(rec.hdr->cur_shadow);
  EXPECT_EQ(1, open_hints(head, h));

  ASSERT_EQ(0, fh->close(env->dpp.get(),
			 rgw::sal::Object::FSIOObject::CLOSE_FLAG_NONE));
  EXPECT_FALSE(records_of(head, h.incarnation).any_fsio);
  EXPECT_EQ(0, open_hints(head, h));
  std::string back;
  ASSERT_EQ(0, get("obj", &back));
  EXPECT_EQ(std::string(9 << 20, 'r'), back);
}

/* the driver's step 3, element 2:  a writer's open binds to the published
 * chunk set, and its first data write constructs a shadow (FSIO design
 * §3.1 step 7, §4.1):  fsio_construct clones the head, the gateway every
 * tail chunk, and fsio_ready makes it ready */
TEST_F(FSIORados, WriterConstructsShadow)
{
  const std::string data(9 << 20, 'w');
  ASSERT_EQ(0, put("obj", data));
  const auto head = head_of("obj");
  const auto chunks = chunks_of("obj");
  ASSERT_EQ(3u, chunks.size());
  auto fh = open("obj", true);
  ASSERT_TRUE(fh);
  auto* hdl = rados_fsio(fh);
  const auto h = hdl->handle();
  {
    auto rec = records_of(head, h.incarnation);
    ASSERT_TRUE(rec.hdr);
    EXPECT_FALSE(rec.hdr->cur_shadow);
    const auto* p = entry_of(*rec.hdr, hdl->writing_to());
    ASSERT_NE(nullptr, p);
    EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED, p->state);
    ASSERT_TRUE(rec.opens);
    EXPECT_EQ(1u, rec.opens->handles.at(h.handle).chunk_sets.at(
		    hdl->writing_to()).writers);
  }
  construct(fh);
  const auto id = hdl->writing_to();

  auto rec = records_of(head, h.incarnation);
  ASSERT_TRUE(rec.hdr);
  ASSERT_TRUE(rec.hdr->cur_shadow);
  EXPECT_EQ(id, *rec.hdr->cur_shadow);
  const auto* e = entry_of(*rec.hdr, id);
  ASSERT_NE(nullptr, e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, e->state);
  ASSERT_TRUE(e->shadow);
  EXPECT_EQ(uint64_t(9 << 20), recorded_size("obj", id));
  ASSERT_EQ(1u, e->shadow->extent.size());
  EXPECT_EQ(0u, e->shadow->extent[0].first);
  EXPECT_EQ(2u, e->shadow->extent[0].last);
  ASSERT_TRUE(rec.opens);
  EXPECT_EQ(1u, rec.opens->handles.at(h.handle).chunk_sets.at(id).writers);

  for (const auto& c : chunks) {
    auto src = bytes_of(c);
    auto cl = bytes_of(clone_of(c, id));
    ASSERT_TRUE(src) << c.oid;
    ASSERT_TRUE(cl) << clone_of(c, id).oid;
    EXPECT_EQ(*src, *cl) << clone_of(c, id).oid;
  }
  std::string back;
  ASSERT_EQ(0, get("obj", &back));
  EXPECT_EQ(data, back);
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* a second writer binds the ready shadow and constructs nothing */
TEST_F(FSIORados, SecondWriterJoinsTheShadow)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, 's')));
  const auto head = head_of("obj");
  auto fh1 = open("obj", true);
  auto fh2 = open("obj", true);
  ASSERT_TRUE(fh1);
  ASSERT_TRUE(fh2);
  construct(fh1);
  construct(fh2);
  const auto id = rados_fsio(fh1)->writing_to();
  EXPECT_EQ(id, rados_fsio(fh2)->writing_to());
  auto rec = records_of(head, rados_fsio(fh1)->handle().incarnation);
  ASSERT_TRUE(rec.hdr);
  ASSERT_TRUE(rec.hdr->cur_shadow);
  EXPECT_EQ(id, *rec.hdr->cur_shadow);
  int shadows = 0;
  for (const auto& x : rec.hdr->chunk_sets) {
    shadows += x.shadow ? 1 : 0;
  }
  EXPECT_EQ(1, shadows);
  for (auto* f : {rados_fsio(fh1), rados_fsio(fh2)}) {
    EXPECT_EQ(1u, rec.opens->handles.at(f->handle().handle).chunk_sets.at(id).writers);
  }
  ASSERT_EQ(0, fh2->close(env->dpp.get(), 0));
  ASSERT_EQ(0, fh1->close(env->dpp.get(), 0));
}

/* a writer's construct after an S3 PUT builds its shadow from the new
 * content (§3.1, §4.1, the compound op's guard);  a writer opened before
 * the PUT, not yet built, moves to that shadow at its construct (D4).
 * Neither is built before the PUT:  a built session carries over it
 * (D6, SessionCarriesOverAPut) */
TEST_F(FSIORados, GuardRetriesAfterAPut)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh1 = open("obj", true);
  ASSERT_TRUE(fh1);
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));
  auto fh2 = open("obj", true);
  ASSERT_TRUE(fh2);
  construct(fh2);
  const auto id = rados_fsio(fh2)->writing_to();
  for (const auto& c : chunks_of("obj")) {
    auto cl = bytes_of(clone_of(c, id));
    ASSERT_TRUE(cl) << clone_of(c, id).oid;
    EXPECT_EQ(*bytes_of(c), *cl) << clone_of(c, id).oid;
    EXPECT_EQ('2', (*cl)[0]);
  }
  construct(fh1);
  EXPECT_EQ(id, rados_fsio(fh1)->writing_to());
  ASSERT_EQ(0, fh2->close(env->dpp.get(), 0));
  ASSERT_EQ(0, fh1->close(env->dpp.get(), 0));
}

/* D6:  a session with data written carries over an S3 PUT, NFS's one
 * mutable view:  a writer opened after the PUT joins it, its clones hold
 * the content it was built from, and its publish replaces the PUT's */
TEST_F(FSIORados, SessionCarriesOverAPut)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh1 = open("obj", true);
  ASSERT_TRUE(fh1);
  construct(fh1);
  const auto id = rados_fsio(fh1)->writing_to();
  const auto built_from = chunks_of("obj");	// the PUT's tail is named anew
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));
  auto fh2 = open("obj", true);
  ASSERT_TRUE(fh2);
  construct(fh2);
  EXPECT_EQ(id, rados_fsio(fh2)->writing_to());
  for (const auto& c : built_from) {
    auto cl = bytes_of(clone_of(c, id));
    ASSERT_TRUE(cl) << clone_of(c, id).oid;
    EXPECT_EQ('1', (*cl)[0]) << clone_of(c, id).oid;
  }
  ASSERT_EQ(0, fh2->close(env->dpp.get(), 0));
  ASSERT_EQ(0, fh1->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ(9u << 20, now.size());
  EXPECT_EQ(std::string::npos, now.find_first_not_of('1'))
    << "the session's publish, not the PUT's";
}

/* D3:  a held binding's read of the whole of len bytes at ofs */
static std::string read_held(
  const std::unique_ptr<rgw::sal::Object::FSIOObject>& fh,
  rgw::sal::Object::FSIOObject::BindingId b, uint64_t ofs, size_t len)
{
  std::string out(len, '\xee');
  struct iovec iov{out.data(), len};
  uint64_t n = 0;
  EXPECT_EQ(0, fh->preadv_held(b, &iov, 1, ofs, &n, 0));
  out.resize(n);
  return out;
}

/* D3 (2026-12-04):  a held binding keeps its readers on the content the
 * view left:  after an overwrite the view moves at the handle's next open,
 * the held binding reads the old content, head segment and tail;  its
 * release gives its reader up, leaving the head none of the handle's */
TEST_F(FSIORados, HeldBindingKeepsItsContent)
{
  using F = rgw::sal::Object::FSIOObject;
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  const auto h = rados_fsio(fh)->handle();
  F::BindingId b = F::VIEW;
  ASSERT_EQ(0, fh->hold(env->dpp.get(), &b));
  EXPECT_NE(F::VIEW, b);
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));
  ASSERT_EQ(0, fh->revalidate(env->dpp.get(), 0));	// a new open
  EXPECT_EQ("22", read(fh, 0, 2));
  EXPECT_EQ("11", read_held(fh, b, 0, 2)) << "the head segment, moved";
  EXPECT_EQ("11", read_held(fh, b, 5 << 20, 2)) << "a tail chunk";
  struct stat st{};
  ASSERT_EQ(0, fh->fstat_held(b, &st, 0));
  EXPECT_EQ(9 << 20, st.st_size);
  ASSERT_EQ(0, fh->release(env->dpp.get(), b));
  uint64_t n = 0;
  char c;
  struct iovec iov{&c, 1};
  EXPECT_EQ(-EBADF, fh->preadv_held(b, &iov, 1, 0, &n, 0));
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
  EXPECT_FALSE(records_of(head_of("obj"), h.incarnation).opens)
    << "a reader of the handle's left on the head";
}

/* D3, D2:  after a removal and a re-creation, the held readers merge into
 * the view, which reads the new object;  the close leaves nothing */
TEST_F(FSIORados, HeldBindingMergesIntoTheView)
{
  using F = rgw::sal::Object::FSIOObject;
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  const auto h = rados_fsio(fh)->handle();
  F::BindingId b = F::VIEW;
  ASSERT_EQ(0, fh->hold(env->dpp.get(), &b));
  {
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    auto d = obj->get_delete_op();
    d->params.bucket_owner = bucket->get_owner();
    ASSERT_EQ(0, d->delete_obj(env->dpp.get(), null_yield, 0));	// S3 DELETE
  }
  EXPECT_EQ("11", read_held(fh, b, 0, 2)) << "the removed content";
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));
  ASSERT_EQ(0, fh->merge(env->dpp.get(), b));
  EXPECT_EQ("22", read(fh, 0, 2));
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
  EXPECT_FALSE(records_of(head_of("obj"), h.incarnation).opens)
    << "a reader of the handle's left on the head";
}

/* §4.7 open question 4:  a binding change holds reads off.  A read that
 * begins while a revalidate is parked inside its Quiesce waits for it,
 * then reads the content the change bound:  never a binding half moved */
TEST_F(FSIORados, ReadWaitsForABindingChange)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  EXPECT_EQ("11", read(fh, 0, 2));
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));

  std::mutex m;
  std::condition_variable cv;
  bool parked = false, go = false;
  std::atomic<bool> armed{true};
  rados_fsio(fh)->on_quiesced([&] {
    if (!armed.exchange(false)) {
      return;
    }
    std::unique_lock l{m};
    parked = true;
    cv.notify_all();
    cv.wait(l, [&] { return go; });
  });
  std::thread change([&] {
    EXPECT_EQ(0, fh->revalidate(env->dpp.get(), 0));	// a new open
  });
  {
    std::unique_lock l{m};
    cv.wait(l, [&] { return parked; });
  }
  std::atomic<bool> done{false};
  std::string got;
  std::thread reader([&] {
    got = read(fh, 0, 2);
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_FALSE(done) << "a read ran inside a binding change";
  {
    std::lock_guard l{m};
    go = true;
  }
  cv.notify_all();
  change.join();
  reader.join();
  EXPECT_EQ("22", got) << "the content the change bound";
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §4.7 rule 6 (2026-12-05):  a rejoin and the first write, on two
 * threads, are ordered by the quiesce:  whichever takes it first runs
 * whole, the other waits.  The quiesce hook parks the first so the other
 * is seen waiting;  only the order is chosen, as concurrent NFS calls on
 * one file choose it */
struct ParkFirstQuiesce {
  std::mutex m;
  std::condition_variable cv;
  bool parked = false, go = false;
  std::atomic<bool> armed{true};
  explicit ParkFirstQuiesce(rgw::sal::RadosFSIOObject* o) {
    o->on_quiesced([this] {
      if (!armed.exchange(false)) {
	return;
      }
      std::unique_lock l{m};
      parked = true;
      cv.notify_all();
      cv.wait(l, [this] { return go; });
    });
  }
  void wait_parked() {
    std::unique_lock l{m};
    cv.wait(l, [this] { return parked; });
  }
  void release() {
    {
      std::lock_guard l{m};
      go = true;
    }
    cv.notify_all();
  }
};

/* the rejoin first:  the first write waits, then builds from where the
 * write open moved, the content an S3 PUT made */
TEST_F(FSIORados, RejoinBeforeTheFirstWrite)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh = open("obj", true);
  ASSERT_TRUE(fh);
  EXPECT_EQ("11", read(fh, 0, 2));
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));
  ASSERT_TRUE(fh->before_first_write());

  ParkFirstQuiesce park{rados_fsio(fh)};
  std::thread change([&] {
    EXPECT_EQ(0, fh->revalidate(env->dpp.get(), 0));
  });
  park.wait_parked();
  std::atomic<bool> done{false};
  int wr = -1;
  std::thread writer([&] {
    wr = write(fh, 0, {"XY"});
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_FALSE(done) << "the first write ran inside the rejoin";
  park.release();
  change.join();
  writer.join();
  ASSERT_EQ(0, wr);
  EXPECT_FALSE(fh->before_first_write());
  EXPECT_EQ("XY22", read(fh, 0, 4)) << "built from the PUT's content";
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("XY22", now.substr(0, 4));
}

/* the first write first:  the rejoin waits, then finds the write open
 * written and leaves it on its session, so it reads what it wrote */
TEST_F(FSIORados, FirstWriteBeforeTheRejoin)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1')));
  auto fh = open("obj", true);
  ASSERT_TRUE(fh);
  EXPECT_EQ("11", read(fh, 0, 2));
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2')));

  ParkFirstQuiesce park{rados_fsio(fh)};
  int wr = -1;
  std::thread writer([&] { wr = write(fh, 0, {"XY"}); });
  park.wait_parked();
  std::atomic<bool> done{false};
  std::thread change([&] {
    EXPECT_EQ(0, fh->revalidate(env->dpp.get(), 0));
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_FALSE(done) << "the rejoin ran inside the first write's build";
  park.release();
  writer.join();
  change.join();
  ASSERT_EQ(0, wr);
  const auto session = rados_fsio(fh)->writing_to();
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '3')));	// D6:  it stays
  EXPECT_EQ(0, fh->revalidate(env->dpp.get(), 0));
  EXPECT_EQ(session, rados_fsio(fh)->writing_to()) << "written, never moved";
  EXPECT_EQ("XY22", read(fh, 0, 4)) << "it reads what it wrote";
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("XY22", now.substr(0, 4)) << "published over the PUT";
}

/* the driver's step 4, element 2:  reads (FSIO design §2.7).  Each
 * object's bytes depend on their offset, so a misplaced read shows */
static constexpr uint64_t MiB = 1 << 20;

/* §4.3, the lease (DECISIONS 2026-12-08):  one liveness watch dropped by
 * the OSD while others stay registered:  the incarnation is still live in
 * their listings, so nothing ends;  the watch is watched again and the
 * gateway keeps serving */
TEST_F(FSIORados, OneDroppedWatchKeepsServing)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  const auto g = rados->fsio_watch->generation();
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  rados->fsio_watch->inject_drop(0);
  EXPECT_EQ(g, rados->fsio_watch->generation())
    << "ended with other watches registered";
  EXPECT_FALSE(rados->fsio_rearming.load());
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
}

static size_t incarnation_hints(const rgw_raw_obj& head,
				const std::string& key, uint64_t inc);

/* §3.8 steps 3-4 (DECISIONS 2026-12-08;  self-expiry increment 4):  a
 * construction this incarnation began and never finished (fsio_construct,
 * no fsio_ready), then every liveness watch dropped:  the rearm's pass
 * sends its GC entries and clears it, its writer's open goes, and its
 * hint with it */
TEST_F(FSIORados, RearmAbandonsAConstruction)
{
  struct Restore {
    ~Restore() { g_conf().set_val_or_die("rgw_fsio_op_timeout", "30"); }
  } restore;
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  const uint64_t inc = rados->fsio_incarnation();
  const cls_rgw_fsio_handle hd{inc, 777777};
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  const auto head = head_of("obj");
  auto& neo = store->get_neorados();
  auto hioc = rgw::init_iocontext(env->dpp.get(), neo, head.pool,
				  ceph::async::use_blocked);
  auto run = [&](neorados::WriteOp op, const std::string& oid,
		 const neorados::IOContext& ioc) {
    boost::system::error_code ec;
    neo.execute(neorados::Object{oid}, ioc, std::move(op),
		ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  };
  /* its open hint, as a handle adds it before joining */
  {
    const auto shards = static_cast<uint32_t>(
      g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
    cls_rgw_fsio_hint_op in;
    in.hint.kind = cls_rgw_fsio_hint_kind::OPEN;
    in.hint.target = cls_rgw_fsio_hint_target::HEAD;
    in.hint.bucket = bucket->get_key();
    in.hint.key = rgw_obj_key("obj");
    in.hint.incarnation = inc;
    in.hint.handle = hd.handle;
    in.oid = head.oid;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
    ASSERT_EQ(0, run(std::move(op), rgw::fsio::state_index_shard_oid(
		       rgw::fsio::state_index_shard(head.oid, shards)),
		     rados->fsio_state_index_ioc()));
  }
  cls_rgw_fsio_join_ret jret;
  {
    cls_rgw_fsio_join_op in;
    in.caller = hd;
    in.seq = 1;
    in.writer = true;
    in.nonce = 1;
    in.counter_seed = 10;
    in.marker = bucket->get_marker();
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, &jret));
    ASSERT_EQ(0, run(std::move(op), head.oid, hioc));
  }
  {
    cls_rgw_fsio_construct_op in;
    in.caller = hd;
    in.seq = 2;
    in.cs = jret.bound;
    in.marker = bucket->get_marker();
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::construct(in, nullptr));
    ASSERT_EQ(0, run(std::move(op), head.oid, hioc));
  }
  auto constructing = [&] {
    auto rec = records_of(head, inc);
    if (!rec.hdr) {
      return false;
    }
    return std::any_of(rec.hdr->chunk_sets.begin(), rec.hdr->chunk_sets.end(),
		       [&](const cls_rgw_fsio_chunk_set& c) {
			 return c.state == cls_rgw_fsio_cs_state::CONSTRUCTING &&
			   c.shadow && c.shadow->constructor == hd;
		       });
  };
  ASSERT_TRUE(constructing());
  rados->fsio_watch->inject_drop();
  const auto until = ceph::mono_clock::now() + std::chrono::seconds(30);
  while (rados->fsio_rearming.load() && ceph::mono_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  ASSERT_FALSE(rados->fsio_rearming.load()) << "not rearmed";
  EXPECT_FALSE(constructing()) << "the abandoned construction kept";
  EXPECT_FALSE(records_of(head, inc).opens) << "its writer's open kept";
  EXPECT_EQ(0u, incarnation_hints(head, "obj", inc));
}

/* an incarnation's open hints, any handle's, on the head of `key`,
 * in that head's shard */
static size_t incarnation_hints(const rgw_raw_obj& head,
				const std::string& key, uint64_t inc)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto shards = static_cast<uint32_t>(
    g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  cls_rgw_fsio_hint_list_op in;
  in.incarnation = inc;
  cls_rgw_fsio_hint_list_ret ret;
  neorados::ReadOp op;
  op.exec(neorados::cls::rgw_fsio::state_index_list(in, &ret));
  static_cast<rgw::sal::RadosStore*>(env->driver)->get_neorados().execute(
    neorados::Object{rgw::fsio::state_index_shard_oid(
	rgw::fsio::state_index_shard(head.oid, shards))},
    rados->fsio_state_index_ioc(), std::move(op), nullptr, ceph::async::use_blocked);
  return std::count_if(ret.hints.begin(), ret.hints.end(),
		       [&](const cls_rgw_fsio_hint& h) {
			 return h.kind == cls_rgw_fsio_hint_kind::OPEN &&
			   h.target == cls_rgw_fsio_hint_target::HEAD &&
			   h.incarnation == inc && h.key.name == key;
		       });
}

/* §4.3, the lease (DECISIONS 2026-12-08):  every liveness watch dropped:
 * its lease has lapsed, anyone may presume it dead.  Handles from
 * before return ESTALE, a new open EAGAIN while it rearms;  after
 * rgw_fsio_op_timeout it runs the expirer's pass over its own state, then
 * watches again and serves.  The pass expires its reader's open and
 * drops that open hint (increment 2), and fence-finalizes the shadow
 * its writer wrote, publishing what it acknowledged, then drops that hint
 * too (increment 3, §3.7) */
TEST_F(FSIORados, EveryDroppedWatchRearms)
{
  struct Restore {
    ~Restore() { g_conf().set_val_or_die("rgw_fsio_op_timeout", "30"); }
  } restore;
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  const uint64_t inc = rados->fsio_incarnation();
  const auto g = rados->fsio_watch->generation();
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  ASSERT_EQ(0, put("obj2", pattern(9 * MiB, 2)));
  ASSERT_EQ(0, put("other", "data"));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  auto w = open("obj2", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_TRUE(records_of(head_of("obj"), inc).opens);
  ASSERT_EQ(1u, incarnation_hints(head_of("obj"), "obj", inc));
  rados->fsio_watch->inject_drop();
  EXPECT_EQ(g + 1, rados->fsio_watch->generation());
  EXPECT_TRUE(rados->fsio_rearming.load());
  EXPECT_EQ(-ESTALE, w->end_write(env->dpp.get(), 0))
    << "a handle from before the end served";
  {
    auto obj = bucket->get_object(rgw_obj_key("other"));
    auto [rc, fh] = fsio_open(obj.get(), env->dpp.get(),
			      rgw::sal::Object::FSIOObject::OPEN_FLAG_NONE);
    EXPECT_EQ(-EAGAIN, rc) << "a new open served while rearming";
  }
  const auto until = ceph::mono_clock::now() + std::chrono::seconds(20);
  while (rados->fsio_rearming.load() && ceph::mono_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  ASSERT_FALSE(rados->fsio_rearming.load()) << "not rearmed";
  EXPECT_EQ(g + 1, rados->fsio_watch->generation());
  ASSERT_TRUE(rados->fsio_watch->since_confirmed());
  /* the pass:  the reader's open expired, its hint dropped */
  EXPECT_FALSE(records_of(head_of("obj"), inc).opens)
    << "the reader's open kept";
  EXPECT_EQ(0u, incarnation_hints(head_of("obj"), "obj", inc));
  /* the written shadow fence-finalized:  its acknowledged write
   * published, its hint dropped */
  EXPECT_EQ(0u, incarnation_hints(head_of("obj2"), "obj2", inc))
    << "the written shadow's hint kept";
  {
    std::string back;
    ASSERT_EQ(0, get("obj2", &back));
    auto want = pattern(9 * MiB, 2);
    want[4 * MiB] = 'Z';
    EXPECT_EQ(want.size(), back.size());
    EXPECT_TRUE(want == back) << "the finalize did not publish the write";
  }
  EXPECT_EQ(-ESTALE, r->close(env->dpp.get(), 0));
  auto r2 = open("other", false);
  ASSERT_TRUE(r2) << "no FSIO open after the rearm";
  ASSERT_EQ(0, r2->close(env->dpp.get(), 0));
}

/* recovery core 1.1, P1 (2026-12-26):  a key with declared_by is never
 * live, whatever its client's watches show:  an incarnation naming this
 * gateway's client, which watches, is listed until it is declared dead,
 * and not after */
TEST_F(FSIORados, ADeclaredIncarnationIsNeverLive)
{
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  ASSERT_TRUE(rados->fsio_control_ioc);
  const auto* dpp = env->dpp.get();
  auto& neo = store->get_neorados();
  const auto control = *rados->fsio_control_ioc;
  const uint64_t old = rados->fsio_incarnation() + 1000;
  rgw::fsio::incarnation_record rec{ceph::real_clock::now(), ""};
  rec.client = neo.instance_id();	// the same client, watching
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo, control, old, rec));
  struct RemoveKey {
    const DoutPrefixProvider* dpp;
    neorados::RADOS& neo;
    const neorados::IOContext& control;
    uint64_t inc;
    ~RemoveKey() {
      (void)rgw::fsio::incarnation_remove(dpp, neo, control, inc);
    }
  } remove_key{dpp, neo, control, old};
  const int n = g_conf()->rgw_num_control_oids;
  auto listed = [&] {
    boost::container::flat_set<uint64_t> live;
    EXPECT_EQ(0, rgw::fsio::live_incarnations(dpp, neo, control, n, &live));
    return live.contains(old);
  };
  EXPECT_TRUE(listed()) << "its client watches";
  ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo, control, old,
					 rados->fsio_incarnation()));
  EXPECT_FALSE(listed()) << "declared dead, listed all the same";
}

/* step 10 (design §4.3;  inflight/fsio-expirer-step10.md, increment 2):
 * the FSIO expirer takes over another incarnation's state:  a second RADOS
 * client, which never watches the liveness objects, is that incarnation,
 * every shard passed (the vstart's radosgw is live too, and the split
 * would give it some of the test's),
 * presumed dead by the first listing after its hints, and left alone until
 * it is declared dead (recovery core 1.1);  declared, its opens are
 * expired and its abandoned construction collected;  at its window's end
 * its hints are dropped, but the one its held lock rows keep */
TEST_F(FSIORados, ExpirerTakesOverAnotherIncarnation)
{
  struct Restore {
    ~Restore() { g_conf().set_val_or_die("rgw_fsio_op_timeout", "30"); }
  } restore;
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "2");
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  librados::Rados cluster;
  ASSERT_EQ(0, cluster.init_with_context(g_ceph_context));
  ASSERT_EQ(0, cluster.connect());
  auto other = neorados::RADOS::make_with_librados(cluster);
  const uint64_t dead = other.instance_id();
  ASSERT_NE(dead, rados->fsio_incarnation());
  /* its key, as every incarnation adds before it serves (R6):  its reclaim
   * window opens after its grace */
  ASSERT_TRUE(rados->fsio_control_ioc);
  const auto control = *rados->fsio_control_ioc;
  rgw::fsio::incarnation_record rec{ceph::real_clock::now(), ""};
  rec.client = other.instance_id();
  ASSERT_EQ(0, rgw::fsio::incarnation_add(env->dpp.get(), store->get_neorados(),
					  control, dead, rec));
  struct RemoveKey {
    const DoutPrefixProvider* dpp;
    neorados::RADOS& neo;
    const neorados::IOContext& control;
    uint64_t inc;
    ~RemoveKey() {
      (void)rgw::fsio::incarnation_remove(dpp, neo, control, inc);
    }
  } remove_key{env->dpp.get(), store->get_neorados(), control, dead};
  ASSERT_EQ(0, put("r", pattern(9 * MiB, 1)));
  ASSERT_EQ(0, put("w", pattern(9 * MiB, 2)));
  const auto shards = static_cast<uint32_t>(
    g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  /* the other incarnation's call, through its own client */
  auto run = [&](neorados::WriteOp op, const std::string& oid,
		 const neorados::IOContext& ioc) {
    boost::system::error_code ec;
    other.execute(neorados::Object{oid}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  };
  auto hint = [&](const std::string& key, const rgw_raw_obj& head,
		  uint64_t handle) {
    cls_rgw_fsio_hint_op in;
    in.hint.kind = cls_rgw_fsio_hint_kind::OPEN;
    in.hint.target = cls_rgw_fsio_hint_target::HEAD;
    in.hint.bucket = bucket->get_key();
    in.hint.key = rgw_obj_key(key);
    in.hint.incarnation = dead;
    in.hint.handle = handle;
    in.oid = head.oid;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
    return run(std::move(op), rgw::fsio::state_index_shard_oid(
		 rgw::fsio::state_index_shard(head.oid, shards)),
	       rados->fsio_state_index_ioc());
  };
  auto join = [&](const rgw_raw_obj& head, const neorados::IOContext& ioc,
		  const cls_rgw_fsio_handle& hd, bool writer,
		  cls_rgw_fsio_join_ret* ret) {
    cls_rgw_fsio_join_op in;
    in.caller = hd;
    in.seq = 1;
    in.writer = writer;
    in.nonce = hd.handle;
    in.counter_seed = 10;
    in.marker = bucket->get_marker();
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, ret));
    return run(std::move(op), head.oid, ioc);
  };
  auto& neo = store->get_neorados();
  const auto rhead = head_of("r");
  const auto whead = head_of("w");
  auto rioc = rgw::init_iocontext(env->dpp.get(), neo, rhead.pool,
				  ceph::async::use_blocked);
  auto wioc = rgw::init_iocontext(env->dpp.get(), neo, whead.pool,
				  ceph::async::use_blocked);
  /* a reader's open */
  const cls_rgw_fsio_handle rh{dead, 5};
  ASSERT_EQ(0, hint("r", rhead, rh.handle));
  ASSERT_EQ(0, join(rhead, rioc, rh, false, nullptr));
  /* a construction it abandoned */
  const cls_rgw_fsio_handle wh{dead, 6};
  ASSERT_EQ(0, hint("w", whead, wh.handle));
  cls_rgw_fsio_join_ret jret;
  ASSERT_EQ(0, join(whead, wioc, wh, true, &jret));
  {
    cls_rgw_fsio_construct_op in;
    in.caller = wh;
    in.seq = 2;
    in.cs = jret.bound;
    in.marker = bucket->get_marker();
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::construct(in, nullptr));
    ASSERT_EQ(0, run(std::move(op), whead.oid, wioc));
  }
  auto constructing = [&] {
    auto rec = records_of(whead, dead);
    return rec.hdr &&
      std::any_of(rec.hdr->chunk_sets.begin(), rec.hdr->chunk_sets.end(),
		  [&](const cls_rgw_fsio_chunk_set& c) {
		    return c.state == cls_rgw_fsio_cs_state::CONSTRUCTING &&
		      c.shadow && c.shadow->constructor == wh;
		  });
  };
  ASSERT_TRUE(records_of(rhead, dead).opens);
  ASSERT_TRUE(constructing());
  /* this gateway's own changes, as its other mounts receive them, at once
   * (DECISIONS 2026-12-07):  the abandon's invalidation of "w" (step 10,
   * stage 4's addition) */
  struct Recorder : rgw::fsio::Receiver {
    std::mutex mtx;
    std::set<std::pair<uint64_t, uint64_t>> seen;
    void changes(const rgw_fsio_notify&, Ack ack) override {
      if (ack) {
	ack();
      }
    }
    void local(const rgw_fsio_notify& n, uint64_t, Ack ack) override {
      {
	std::lock_guard l{mtx};
	for (const auto& c : n.changes) {
	  seen.insert({c.bucket_hash, c.object_hash});
	}
      }
      if (ack) {
	ack();
      }
    }
    void trusted(bool) override {}
    bool invalidated(const rgw_fh_hk& hk) {
      std::lock_guard l{mtx};
      return seen.contains({hk.bucket, hk.object});
    }
  } recorder;
  /* the harness starts no present protocol:  a presence and notifier of
   * the test's own, never started, sending nothing, so a change reaches
   * only the recorder, at once */
  struct NoTransport : rgw::fsio::Presence::Transport {
    int send(const DoutPrefixProvider*, const std::string&,
	     const rgw_fsio_notify&,
	     std::vector<RGWSI_Notify::fsio_ack>*) override {
      return 0;
    }
    int watchers(const DoutPrefixProvider*, const std::string&,
		 std::vector<uint64_t>*) override {
      return 0;
    }
  } transport;
  ASSERT_FALSE(rados->fsio_presence);
  ASSERT_FALSE(rados->fsio_notifier);
  rados->fsio_presence = std::make_unique<rgw::fsio::Presence>(
    g_ceph_context, transport, rados->fsio_incarnation(), false);
  rados->fsio_notifier = std::make_unique<rgw::fsio::Notifier>(
    g_ceph_context, transport, *rados->fsio_presence,
    rados->fsio_incarnation());
  rados->fsio_presence->set_receiver(&recorder);
  struct Unset {
    RGWRados* r;
    ~Unset() {
      r->fsio_notifier.reset();
      r->fsio_presence.reset();
    }
  } unset{rados};
  const auto whk = rgw::fh_hk_object(bucket->get_key().get_namespaced_name(),
				     "w");
  /* step 10 with R (DECISIONS 2026-12-11):  its lock state at the
   * takeover:  a read delegation and a byte-range lock of its client's,
   * on a file it has open */
  ASSERT_EQ(0, put("d", "data"));
  const auto dhead = head_of("d");
  auto dioc = rgw::init_iocontext(env->dpp.get(), neo, dhead.pool,
				  ceph::async::use_blocked);
  const cls_rgw_fsio_handle dh{dead, 7};
  ASSERT_EQ(0, hint("d", dhead, dh.handle));
  ASSERT_EQ(0, join(dhead, dioc, dh, false, nullptr));
  {
    cls_rgw_fsio_lockf_op in;
    in.incarnation = dead;
    in.seq = 1;
    rgw::fsio::lock_client c;
    c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
    c.incarnation = dead;
    c.client_id = 31;
    c.client_owner = "host31";
    in.delta.add_clients[{dead, 1}] = c;
    in.delta.add_delegs.push_back({{dead, 1}, rgw::fsio::lock_deleg::READ});
    in.delta.add_owners[{dead, 2}] =
      rgw::fsio::lock_owner{{dead, 1}, 1, 0, "o", false, false};
    in.delta.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {dead, 2},
				 rgw::fsio::lock_type::WRITE, {0, 2, false}});
    in.marker = bucket->get_marker();
    in.handles = {dh.handle};		// under its open ((g3))
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::lockf(in, nullptr));
    ASSERT_EQ(0, run(std::move(op), dhead.oid, dioc));
  }
  auto lockf = [&] {
    ceph::buffer::list bl;
    boost::system::error_code ec;
    neo.execute(neorados::Object{dhead.oid}, dioc,
		neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl),
		nullptr, ceph::async::use_blocked[ec]);
    std::optional<cls_rgw_fsio_lockf> l;
    if (!ec) {
      auto it = bl.cbegin();
      decode(l.emplace(), it);
    }
    return l;
  };
  ASSERT_EQ(1u, lockf()->table.delegs.size());
  /* presumed dead, past its op timeout or not, its key with no declared_by:
   * its opens, its abandoned construction and its hints left alone, a late
   * call of its able to land (recovery core 1.1) */
  auto untouched = [&] {
    const auto r = records_of(rhead, dead).opens;
    const auto d = records_of(dhead, dead).opens;
    return r && r->handles.contains(rh.handle) &&
      d && d->handles.contains(dh.handle) && constructing() &&
      incarnation_hints(rhead, "r", dead) == 1u &&
      incarnation_hints(whead, "w", dead) == 1u &&
      incarnation_hints(dhead, "d", dead) == 1u;
  };
  auto lock_held = [&](std::string_view when) {
    const auto at = lockf();
    ASSERT_TRUE(at) << "the held lock went " << when;
    /* held for its client's reclaim until its window ends (DECISIONS
     * 2026-12-12) */
    EXPECT_FALSE(at->table.delegs.empty())
      << "the delegation dropped " << when;
    EXPECT_EQ(1u, at->table.owners().size()) << "the lock not held " << when;
  };
  ASSERT_EQ(0, rados->fsio_expirer_pass(env->dpp.get(), true));
  EXPECT_TRUE(untouched()) << "changed at presumption";
  lock_held("at presumption");
  std::this_thread::sleep_for(std::chrono::seconds(3));
  ASSERT_EQ(0, rados->fsio_expirer_pass(env->dpp.get(), true));
  EXPECT_TRUE(untouched()) << "changed past its op timeout, undeclared";
  rados->fsio_presence->local_barrier();
  EXPECT_FALSE(recorder.invalidated(whk)) << "invalidated undeclared";
  lock_held("undeclared");
  /* declared dead by a successor's start, its key kept, its window not
   * over:  the construction collected;  each expired handle's counts held
   * on the head until the window ends (DECISIONS 2026-12-17, (g-a)), and
   * its last sequence number kept to it too (recovery core 1.6, P8), their
   * hints kept to lead the window's end to them */
  ASSERT_EQ(0, rgw::fsio::window_succeed(env->dpp.get(), store->get_neorados(),
					 control, dead,
					 rados->fsio_incarnation()));
  ASSERT_EQ(0, rados->fsio_expirer_pass(env->dpp.get(), true));
  auto held = [&](const rgw_raw_obj& head, uint64_t handle) {
    const auto rec = records_of(head, dead).opens;
    return rec && rec->seqs.contains(handle) && rec->holds_access();
  };
  EXPECT_TRUE(held(rhead, rh.handle))
    << "the reader's access not held, or its last sequence number dropped";
  EXPECT_EQ(1u, incarnation_hints(rhead, "r", dead));
  EXPECT_FALSE(constructing()) << "the abandoned construction kept";
  EXPECT_TRUE(records_of(whead, dead).opens)
    << "the writer's access not held until its window's end";
  EXPECT_EQ(1u, incarnation_hints(whead, "w", dead));
  rados->fsio_presence->local_barrier();
  EXPECT_TRUE(recorder.invalidated(whk))
    << "the abandoned session's end not invalidated";
  lock_held("before its window's end");
  {
    const auto d = records_of(dhead, dead).opens;
    EXPECT_TRUE(d && !d->handles.contains(dh.handle))
      << "its open not expired once declared";
  }
  EXPECT_TRUE(held(dhead, dh.handle))
    << "the open's access not held, or its last sequence number dropped";
  EXPECT_EQ(1u, incarnation_hints(dhead, "d", dead));
  /* declared dead, its window over:  its key gone.  A pass ends its held
   * access and drops its lock rows;  the next drops the hint the lock rows
   * kept */
  ASSERT_EQ(0, rgw::fsio::incarnation_remove(env->dpp.get(),
					     store->get_neorados(), control,
					     dead));
  ASSERT_EQ(0, rados->fsio_expirer_pass(env->dpp.get(), true));
  ASSERT_EQ(0, rados->fsio_expirer_pass(env->dpp.get(), true));
  EXPECT_FALSE(records_of(rhead, dead).opens) << "the reader's access held";
  EXPECT_EQ(0u, incarnation_hints(rhead, "r", dead));
  EXPECT_FALSE(records_of(whead, dead).opens) << "the writer's access held";
  EXPECT_EQ(0u, incarnation_hints(whead, "w", dead));
  EXPECT_FALSE(records_of(dhead, dead).opens) << "the open's access held";
  {
    const auto at = lockf();
    EXPECT_TRUE(!at || (at->table.delegs.empty() && at->table.owners().empty()))
      << "its lock rows outlived its window";
  }
  EXPECT_EQ(0u, incarnation_hints(dhead, "d", dead));
  /* the content is the object's, untouched */
  std::string back;
  ASSERT_EQ(0, get("r", &back));
  EXPECT_TRUE(back == pattern(9 * MiB, 1));
  cluster.shutdown();
}

/* another gateway, as a second RADOS client, whose incarnation the class
 * takes its calls from:  its opens and hints, and a lapse's expiry of its
 * own opens, after which it opens again under the same incarnation */
struct OtherGateway {
  librados::Rados cluster;
  std::optional<neorados::RADOS> rados;
  uint64_t inc = 0;
  std::string marker;
  rgw_bucket bucket;

  explicit OtherGateway(rgw::sal::Bucket& b)
    : marker(b.get_marker()), bucket(b.get_key()) {
    EXPECT_EQ(0, cluster.init_with_context(g_ceph_context));
    EXPECT_EQ(0, cluster.connect());
    rados.emplace(neorados::RADOS::make_with_librados(cluster));
    inc = rados->instance_id();
  }
  ~OtherGateway() {
    rados.reset();
    cluster.shutdown();
  }
  /* its key's record:  its client, whose watches make it live, is its
   * incarnation here */
  rgw::fsio::incarnation_record record() const {
    rgw::fsio::incarnation_record r{ceph::real_clock::now(), ""};
    r.client = inc;
    return r;
  }
  int run(neorados::WriteOp op, const std::string& oid,
	  const neorados::IOContext& ioc) {
    boost::system::error_code ec;
    rados->execute(neorados::Object{oid}, ioc, std::move(op),
		   ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  }
  /* an open hint, as the handle's own adds it, before its join */
  cls_rgw_fsio_hint hint(const rgw_obj_key& key, const std::string& oid,
			 uint64_t handle,
			 cls_rgw_fsio_hint_target target =
			   cls_rgw_fsio_hint_target::HEAD) {
    auto* store = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
    cls_rgw_fsio_hint_op in;
    in.hint.kind = cls_rgw_fsio_hint_kind::OPEN;
    in.hint.target = target;
    in.hint.bucket = bucket;
    in.hint.key = key;
    in.hint.incarnation = inc;
    in.hint.handle = handle;
    in.oid = oid;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::state_index_add(in));
    EXPECT_EQ(0, run(std::move(op), shard(oid), store->fsio_state_index_ioc()));
    return in.hint;
  }
  static std::string shard(const std::string& oid) {
    const auto shards = static_cast<uint32_t>(
      g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
    return rgw::fsio::state_index_shard_oid(
      rgw::fsio::state_index_shard(oid, shards));
  }
  int join(const rgw_raw_obj& head, const neorados::IOContext& ioc,
	   uint64_t handle, bool writer, cls_rgw_fsio_join_ret* ret = nullptr) {
    cls_rgw_fsio_join_op in;
    in.caller = {inc, handle};
    in.seq = 1;
    in.writer = writer;
    in.nonce = handle;
    in.counter_seed = 10;
    in.marker = marker;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, ret));
    return run(std::move(op), head.oid, ioc);
  }
  int lockf(const rgw_raw_obj& head, const neorados::IOContext& ioc,
	    cls_rgw_fsio_lockf_op in) {
    in.incarnation = inc;
    in.marker = marker;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::lockf(in, nullptr));
    return run(std::move(op), head.oid, ioc);
  }
  /* its own pass, before it serves again (RGWRados::fsio_expire_own) */
  void expire_own(const rgw_raw_obj& head, const neorados::IOContext& ioc) {
    cls_rgw_fsio_expire_op in;
    in.caller = {inc, 0};
    in.expired = {inc};
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::expire(in));
    EXPECT_EQ(0, run(std::move(op), head.oid, ioc));
    cls_rgw_fsio_drop_seqs_op dop;
    dop.incarnation = inc;
    neorados::WriteOp dw;
    dw.exec(neorados::cls::rgw_fsio::drop_seqs(dop));
    const int r = run(std::move(dw), head.oid, ioc);
    EXPECT_TRUE(r == 0 || r == -ENOENT) << r;
  }
};

/* a gateway that lost its watches rearms under the same incarnation
 * (PUNCHLIST 2026-12-15, R4 round 15's item 25):  a peer's pass that read
 * its hint and then listed the live without it, handling that hint only
 * once the gateway has rearmed and opened the file again, leaves what it
 * has made since:  its open;  the shadow it is constructing or writing;
 * its locks;  its place in the waiting set */
TEST_F(FSIORados, LateExpiryKeepsWhatARearmedGatewayMade)
{
  using t = rgw::fsio::lock_owner_type;
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  const uint64_t self = rados->fsio_incarnation();
  OtherGateway gw{*bucket};
  ASSERT_NE(gw.inc, self);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};
  const uint64_t before = 5, after = 9;	// its handles, across the rearm
  const rgw::fsio::lock_range range{0, 10, false};
  enum Made { READER, CONSTRUCTING, READY, SMB_LOCK, WAITING };
  int n = 0;
  for (const auto made : {READER, CONSTRUCTING, READY, SMB_LOCK, WAITING}) {
    /* the pass before its grace and after;  its lock drop through a
     * coordinator, or a write of its own */
    for (const bool graced : {false, true}) {
      for (const bool coordinated : {false, true}) {
	if (coordinated && made != SMB_LOCK && made != WAITING) {
	  continue;
	}
	SCOPED_TRACE(fmt::format("made {} graced {} coordinated {}",
				 static_cast<int>(made), graced, coordinated));
	/* a case of its own:  its ASSERT ends it, not those after it */
	[&] {
	  auto co = std::make_shared<rgw::fsio::LockCoordinator>(
	    neo(), env_incarnation(), [](uint64_t) { return true; },
	    [](const DoutPrefixProvider*) { return 0; });
	  rados->fsio_lock_coordinator = coordinated ? co : nullptr;
	  const auto key = fmt::format("late{}", n++);
	  ASSERT_EQ(0, put(key, pattern(9 * MiB, 1)));
	  const auto head = head_of(key);
	  const auto ioc = ioc_of(head.pool);
	  /* its open, and the hint the peer's pass reads */
	  const auto hint = gw.hint(rgw_obj_key(key), head.oid, before);
	  ASSERT_EQ(0, gw.join(head, ioc, before, false));
	  if (made == WAITING) {
	    /* this gateway's lock, which its request waits on, under an open
	     * of its own ((g3)) */
	    {
	      cls_rgw_fsio_join_op jin;
	      jin.caller = {self, 3};
	      jin.seq = 1;
	      jin.nonce = 3;
	      jin.counter_seed = 10;
	      jin.marker = gw.marker;
	      neorados::WriteOp jop;
	      jop.exec(neorados::cls::rgw_fsio::join(jin, nullptr));
	      boost::system::error_code ec;
	      neo().execute(neorados::Object{head.oid}, ioc, std::move(jop),
			    ceph::async::use_blocked[ec]);
	      ASSERT_FALSE(ec) << ec.message();
	    }
	    cls_rgw_fsio_lockf_op in;
	    in.incarnation = self;
	    in.seq = 1;
	    in.marker = gw.marker;
	    in.handles = {3};
	    rgw::fsio::lock_client c;
	    c.owner_type = static_cast<uint32_t>(t::NFS4_CLIENT);
	    c.incarnation = self;
	    c.client_id = 32;
	    in.delta.add_clients[{self, 1}] = c;
	    in.delta.add_owners[{self, 2}] =
	      rgw::fsio::lock_owner{{self, 1}, 1, 0, "p", false, false};
	    in.delta.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {self, 2},
					 rgw::fsio::lock_type::WRITE, range});
	    neorados::WriteOp op;
	    op.exec(neorados::cls::rgw_fsio::lockf(in, nullptr));
	    boost::system::error_code ec;
	    neo().execute(neorados::Object{head.oid}, ioc, std::move(op),
			  ceph::async::use_blocked[ec]);
	    ASSERT_FALSE(ec) << ec.message();
	  }
	  /* it lapses and rearms;  its client opens again */
	  gw.expire_own(head, ioc);
	  gw.hint(rgw_obj_key(key), head.oid, after);
	  const bool writer = made == CONSTRUCTING || made == READY;
	  cls_rgw_fsio_join_ret jret;
	  ASSERT_EQ(0, gw.join(head, ioc, after, writer, &jret));
	  if (writer) {
	    cls_rgw_fsio_construct_op in;
	    in.caller = {gw.inc, after};
	    in.seq = 2;
	    in.cs = jret.bound;
	    in.marker = gw.marker;
	    neorados::WriteOp op;
	    cls_rgw_fsio_construct_ret cret;
	    op.exec(neorados::cls::rgw_fsio::construct(in, &cret));
	    ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
	    if (made == READY) {
	      cls_rgw_fsio_runs_op rin;
	      rin.caller = in.caller;
	      rin.cs = cret.bound;
	      neorados::WriteOp rop;
	      rop.exec(neorados::cls::rgw_fsio::ready(rin));
	      ASSERT_EQ(0, gw.run(std::move(rop), head.oid, ioc));
	    }
	  } else if (made == SMB_LOCK || made == WAITING) {
	    cls_rgw_fsio_lockf_op in;
	    in.seq = 1;
	    if (made == SMB_LOCK) {
	      rgw::fsio::lock_client c;
	      c.owner_type = static_cast<uint32_t>(t::SMB);
	      c.incarnation = gw.inc;
	      c.client_id = 31;
	      in.delta.add_clients[{gw.inc, 1}] = c;
	      in.delta.add_owners[{gw.inc, 2}] =
		rgw::fsio::lock_owner{{gw.inc, 1}, 1, 0, "o", true, false};
	      in.delta.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {gw.inc, 2},
					   rgw::fsio::lock_type::WRITE, range});
	    } else {
	      in.waiting = 1;
	      auto& q = in.queue.emplace_back();
	      q.key = rgw::fsio::lock_owner{{gw.inc, 1}, 1, 0, "o", false, false};
	      q.type = rgw::fsio::lock_type::WRITE;
	      q.range = range;
	    }
	    in.handles = {after};		// under its new open ((g3))
	    ASSERT_EQ(0, gw.lockf(head, ioc, in));
	  }
	  const auto was = records_of(head, gw.inc);
	  ASSERT_TRUE(was.opens && was.opens->handles.contains(after));
	  /* the peer's pass, at last at the hint it read */
	  EXPECT_EQ(0, rados->fsio_expire_hint(
		      dpp, OtherGateway::shard(head.oid), hint, {self, 0},
		      hint.handle, false, graced));
	  const auto now = records_of(head, gw.inc);
	  EXPECT_TRUE(now.opens && now.opens->handles.contains(after))
	    << "its new open expired";
	  if (writer) {
	    auto shadows = [&](const Records& r) {
	      std::vector<std::pair<cls_rgw_fsio_id, int>> v;
	      for (const auto& e : r.hdr->chunk_sets) {
		if (e.shadow) {
		  v.emplace_back(e.id, static_cast<int>(e.state));
		}
	      }
	      return v;
	    };
	    ASSERT_TRUE(was.hdr);
	    ASSERT_TRUE(now.hdr) << "its shadow gone";
	    EXPECT_EQ(shadows(was), shadows(now)) << "its shadow taken";
	  }
	  if (made == SMB_LOCK || made == WAITING) {
	    std::optional<cls_rgw_fsio_lockf> l;
	    ASSERT_EQ(0, co->read(dpp, ioc, head.oid, &l));
	    ASSERT_TRUE(l) << "its lock dropped";
	    if (made == SMB_LOCK) {
	      EXPECT_TRUE(l->table.owners().contains({gw.inc, 2}))
		<< "its lock dropped";
	    } else {
	      EXPECT_TRUE(l->waiting.contains(gw.inc))
		<< "its place in the waiting set erased";
	    }
	  }
	}();
      }
    }
  }
}

/* §6.2, §3.7:  a dead gateway's takeover removes its writer's open on the
 * head, then fences its chunks.  A mandatory lock asked for between the two
 * is not granted:  a write the dead gateway sent may still land.  Once the
 * chunks are fenced it is granted, and such a write fails */
TEST_F(FSIORados, AMandatoryLockWaitsForTheFence)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  const auto* dpp = env->dpp.get();
  OtherGateway gw{*bucket};
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};
  Object::FSIOObject::LockOwner lo;
  lo.client.owner_type = static_cast<uint32_t>(t::SMB);
  lo.client.client_id = 1;
  lo.open_id = 9;
  lo.owner = "lo";
  lo.windows = true;
  lo.mandatory = true;
  const auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
  const rgw::fsio::lock_range range{4 * MiB, 100, false};
  /* who has the file open from the grant's reply, or read after it */
  for (const bool unlisted : {false, true}) {
    SCOPED_TRACE(unlisted ? "opens read" : "opens listed");
    auto co = std::make_shared<rgw::fsio::LockCoordinator>(
      neo(), env_incarnation(), [&gw](uint64_t inc) { return inc != gw.inc; });
    rados->fsio_lock_coordinator = co;
    const std::string key = unlisted ? "fence-read" : "fence-listed";
    ASSERT_EQ(0, put(key, pattern(9 * MiB, 1)));
    const auto head = head_of(key);
    const auto ioc = ioc_of(head.pool);
    const auto chunks = chunks_of(key);
    ASSERT_EQ(3u, chunks.size());
    auto reader = open(key, false);
    ASSERT_TRUE(reader);
    /* the other gateway's writer, its shadow built */
    const uint64_t wh = 5;
    gw.hint(rgw_obj_key(key), head.oid, wh);
    cls_rgw_fsio_join_ret jret;
    ASSERT_EQ(0, gw.join(head, ioc, wh, true, &jret));
    cls_rgw_fsio_construct_op cin;
    cin.caller = {gw.inc, wh};
    cin.seq = 2;
    cin.cs = jret.bound;
    cin.marker = gw.marker;
    cls_rgw_fsio_construct_ret cret;
    {
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::construct(cin, &cret));
      ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
    }
    auto at = [&](const rgw_raw_obj& raw) {
      auto c = ioc_of(raw.pool);
      c.set_key(raw.loc.empty() ? raw.oid : raw.loc);
      return c;
    };
    for (size_t i = 1; i < chunks.size(); ++i) {
      neorados::WriteOp op;
      op.clone_to(clone_of(chunks[i], cret.bound).oid, {});
      ASSERT_EQ(0, gw.run(std::move(op), chunks[i].oid, at(chunks[i])));
    }
    {
      cls_rgw_fsio_runs_op rin;
      rin.caller = cin.caller;
      rin.cs = cret.bound;
      rin.runs = {{0, 2}};
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::ready(rin));
      ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
    }
    /* a write it sent, reaching its OSD only now:  as send_chunk() has it */
    const auto c1 = clone_of(chunks[1], cret.bound);
    auto late_write = [&](const std::string& data) {
      rgw_cls_obj_check_attrs_prefix fence;
      fence.check_prefix = "user.rgw.fsio.fence";
      fence.fail_if_exist = true;
      ceph::buffer::list fence_bl, bl;
      encode(fence, fence_bl);
      bl.append(data);
      neorados::WriteOp op;
      op.exec(::cls::rgw::method::obj_check_attrs_prefix, fence_bl);
      op.write(0, std::move(bl));
      return gw.run(std::move(op), c1.oid, at(c1));
    };
    auto lock = [&] {
      co->inject_opens_unlisted = unlisted;
      const int r = reader->lock(dpp, lo, W, range, 0, false, {}, nullptr);
      EXPECT_FALSE(co->inject_opens_unlisted.exchange(false));
      return r;
    };
    auto recorded = [&] {
      std::optional<cls_rgw_fsio_lockf> l;
      EXPECT_EQ(0, co->read(dpp, ioc, head.oid, &l));
      return l.has_value();
    };
    EXPECT_EQ(-EBUSY, lock()) << "its writer has the file open";
    /* taken over, its grace passed */
    bool between = false;
    {
      rgw::sal::RadosFSIOObject o(store, bucket->get_info(), rgw_obj_key(key),
				  head.oid, ioc,
				  {rados->fsio_incarnation(), 0});
      o.set_expiring(gw.inc);
      o.set_window_over();		// none here to hold its access for
      o.set_declared();			// its key gone with its window
      o.on_finalizing([&] {
	between = true;
	const int r = lock();
	EXPECT_EQ(-EBUSY, r) << "granted before the chunks are fenced";
	EXPECT_EQ(r == 0, recorded()) << "not taken back";
	EXPECT_EQ(0, late_write("late")) << "fenced, as the test needs it not";
	if (r == 0) {
	  EXPECT_EQ(0, reader->unlock(dpp, lo, range));
	}
      });
      bool cleared = false;
      ASSERT_EQ(0, o.expire_own_head(dpp, &cleared));
      EXPECT_TRUE(cleared);
    }
    ASSERT_TRUE(between) << "no finalize";
    std::string back;
    ASSERT_EQ(0, get(key, &back));
    ASSERT_EQ(9 * MiB, back.size());
    EXPECT_EQ("late", back.substr(4 * MiB, 4)) << "it landed, unpublished";
    EXPECT_EQ(0, lock()) << "every chunk fenced";
    EXPECT_EQ(-ECANCELED, late_write("no"));
    EXPECT_EQ(0, reader->unlock(dpp, lo, range));
    EXPECT_EQ(0, reader->close(dpp, 0));
  }
}

/* an open reclaimed here from a gateway found dead, which rearms and opens
 * the file again before the reclaimed open joins:  its new open stays;
 * one that did not rearm has its old one expired by the join */
TEST_F(FSIORados, ReclaimingOpenKeepsWhatARearmedGatewayMade)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  const uint64_t self = rados->fsio_incarnation();
  OtherGateway gw{*bucket};
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    ~Restore() {
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc};
  rados->fsio_control_ioc = control;
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc,
					  gw.record()));
  ASSERT_EQ(0, rgw::fsio::window_open(dpp, neo(), control, gw.inc, {}, self));
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [&](uint64_t inc) { return inc != gw.inc; },
    [](const DoutPrefixProvider*) { return 0; });
  Object::FSIOObject::LockClient client;
  client.owner_type = static_cast<uint32_t>(t::NFS4_OPEN);
  client.client_id = 32;
  client.client_owner = "host";
  const uint64_t before = 5, after = 9;
  for (const bool rearms : {false, true}) {
    SCOPED_TRACE(fmt::format("rearms {}", rearms));
    const auto key = fmt::format("late{}", rearms ? 1 : 0);
    ASSERT_EQ(0, put(key, "data"));
    const auto head = head_of(key);
    const auto ioc = ioc_of(head.pool);
    gw.hint(rgw_obj_key(key), head.oid, before);
    ASSERT_EQ(0, gw.join(head, ioc, before, false));
    {
      cls_rgw_fsio_hint_op in;
      in.hint.kind = cls_rgw_fsio_hint_kind::CLIENT_OPEN;
      in.hint.bucket = bucket->get_key();
      in.hint.key = rgw_obj_key(key);
      in.hint.incarnation = gw.inc;
      in.hint.client = client.client_owner;
      in.hint.owner = "oo";
      in.oid = head.oid;
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::state_index_add(in));
      ASSERT_EQ(0, gw.run(std::move(op), OtherGateway::shard(head.oid),
			  rados->fsio_state_index_ioc()));
    }
    Object::FSIOReclaim rec;
    rec.client = client.client_owner;
    boost::container::flat_set<uint64_t> recorded;
    bool delegated = false;
    ASSERT_EQ(0, bucket->fsio()->reclaim_open(
		dpp, rgw_obj_key(key), client, "oo", false, &rec.from, &recorded,
		&delegated));
    EXPECT_FALSE(delegated);
    EXPECT_EQ(1u, recorded.size());
    EXPECT_TRUE(recorded.contains(gw.inc));
    if (rearms) {
      gw.expire_own(head, ioc);
      gw.hint(rgw_obj_key(key), head.oid, after);
      ASSERT_EQ(0, gw.join(head, ioc, after, false));
    }
    auto [r, fh] = bucket->fsio()->open(
      dpp, rgw_obj_key(key), Object::FSIOObject::OPEN_FLAG_NONE, nullptr,
      nullptr, &rec);
    ASSERT_EQ(0, r);
    const auto now = records_of(head, gw.inc).opens;
    if (rearms) {
      EXPECT_TRUE(now && now->handles.contains(after))
	<< "its new open expired";
    } else {
      EXPECT_FALSE(now && now->handles.contains(before))
	<< "the dead gateway's open kept";
    }
    ASSERT_EQ(0, fh->close(dpp, 0));
  }
  EXPECT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, gw.inc));
}

/* §9, DECISIONS 2026-12-28 (C1):  a client whose open is not recorded, the file
 * closed or opened by itself under its delegation, reclaims it by the delegation:
 * at the dead gateway, or here once its own reclaim has moved it.  One to read
 * proves no open to write;  none, or gone since the window ended, proves
 * nothing */
TEST_F(FSIORados, ADelegationProvesItsClientsOpen)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  using deleg_t = rgw::fsio::lock_deleg;
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  const uint64_t self = rados->fsio_incarnation();
  OtherGateway gw{*bucket};
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    ~Restore() {
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc};
  rados->fsio_control_ioc = control;
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc,
					  gw.record()));
  bool listed = true;
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(),
    [&](uint64_t inc) { return inc != gw.inc || listed; },
    [](const DoutPrefixProvider*) { return 0; });
  auto client_of = [](const char* name) {
    Object::FSIOObject::LockClient c;
    c.owner_type = static_cast<uint32_t>(t::NFS4_OPEN);
    c.client_id = 32;
    c.client_owner = name;
    return c;
  };
  const auto client = client_of("host"), another = client_of("another");
  int n = 0;
  auto delegated = [&](uint8_t type) {
    const auto key = fmt::format("closed{}", n++);
    EXPECT_EQ(0, put(key, "data"));
    const auto head = head_of(key);
    gw.hint(rgw_obj_key(key), head.oid, 1);
    EXPECT_EQ(0, gw.join(head, ioc_of(head.pool), 1, type == deleg_t::WRITE));
    return key;
  };
  uint64_t seq = 0;
  auto as_dead = [&](const std::string& key, const cls_rgw_fsio_lockf_delta& d) {
    const auto head = head_of(key);
    cls_rgw_fsio_lockf_op in;
    in.incarnation = gw.inc;
    in.seq = ++seq;
    in.delta = d;
    in.marker = bucket->get_marker();
    in.handles = {1};
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::lockf(in, nullptr));
    return gw.run(std::move(op), head.oid, ioc_of(head.pool));
  };
  auto grant = [&](const std::string& key, uint8_t type) {
    cls_rgw_fsio_lockf_delta d;
    rgw::fsio::lock_client c;
    c.owner_type = static_cast<uint32_t>(t::NFS4_CLIENT);
    c.incarnation = gw.inc;
    c.client_id = 31;
    c.client_owner = "host";
    d.add_clients[{gw.inc, 1}] = c;
    d.add_delegs.push_back({{gw.inc, 1}, type});
    return as_dead(key, d);
  };
  Object::FSIOReclaim rec;
  bool by_deleg = false;
  auto reclaim = [&](const std::string& key,
		     const Object::FSIOObject::LockClient& c, const char* owner,
		     bool writer) {
    rec = {c.client_owner, {}};
    boost::container::flat_set<uint64_t> recorded;
    const int r = bucket->fsio()->reclaim_open(
      dpp, rgw_obj_key(key), c, owner, writer, &rec.from, &recorded, &by_deleg);
    EXPECT_TRUE(recorded.empty());
    return r;
  };
  for (const auto type : {deleg_t::READ, deleg_t::WRITE}) {
    SCOPED_TRACE(fmt::format("type {}", int(type)));
    const bool writes = type == deleg_t::WRITE;
    const auto key = delegated(type);
    ASSERT_EQ(0, grant(key, type));
    listed = true;
    EXPECT_EQ(-EBUSY, reclaim(key, client, "oo", writes)) << "listed still";
    listed = false;
    if (n == 1) {
      EXPECT_EQ(-EBUSY, reclaim(key, client, "oo", writes))
	<< "its window not open yet";
      ASSERT_EQ(0, rgw::fsio::window_open(dpp, neo(), control, gw.inc, {},
					  self));
    }
    EXPECT_EQ(-ESRCH, reclaim(key, another, "oo", false)) << "another client's";
    EXPECT_EQ(writes ? 0 : -ESRCH, reclaim(key, client, "oo", true));
    ASSERT_EQ(0, reclaim(key, client, "oo", writes));
    EXPECT_TRUE(by_deleg);
    EXPECT_TRUE(rec.from.contains(gw.inc));
    auto [r, fh] = bucket->fsio()->open(
      dpp, rgw_obj_key(key), writes ? Object::FSIOObject::OPEN_FLAG_WRITE :
      Object::FSIOObject::OPEN_FLAG_NONE, nullptr, nullptr, &rec);
    ASSERT_EQ(0, r) << "refused by its own delegation";
    EXPECT_EQ(0, bucket->fsio()->client_delegated(dpp, rgw_obj_key(key), client,
						  writes));
    ASSERT_EQ(0, fh->deleg(dpp, client, writes ?
			   Object::FSIOObject::DELEG_WRITE :
			   Object::FSIOObject::DELEG_READ)) << "moved here";
    /* its other open-owner's, the delegation here */
    ASSERT_EQ(0, reclaim(key, client, "zz", writes));
    EXPECT_TRUE(by_deleg);
    EXPECT_TRUE(rec.from.empty());
    EXPECT_EQ(0, bucket->fsio()->client_delegated(dpp, rgw_obj_key(key), client,
						  writes));
    ASSERT_EQ(0, fh->close(dpp, 0));
    /* the window ended between the join and the look after it */
    const auto late = delegated(type);
    ASSERT_EQ(0, grant(late, type));
    ASSERT_EQ(0, reclaim(late, client, "oo", writes));
    cls_rgw_fsio_lockf_delta d;
    d.remove_clients = {{gw.inc, 1}};
    ASSERT_EQ(0, as_dead(late, d));
    EXPECT_EQ(-ESRCH, bucket->fsio()->client_delegated(
		dpp, rgw_obj_key(late), client, writes));
    EXPECT_EQ(-ESRCH, reclaim(late, client, "oo", writes));
    EXPECT_FALSE(by_deleg);
  }
  EXPECT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, gw.inc));
}

/* step 3a (DECISIONS 2026-12-24):  a writer's open reclaim from this
 * gateway, made elsewhere while this one is presumed dead, fences its
 * handles on the head and holds its writer's access.  Its next call on the
 * head fails, and the driver answers ESTALE */
TEST_F(FSIORados, AWritersReclaimFencesTheDeadGateway)
{
  const auto* dpp = env->dpp.get();
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const uint64_t self = rados->fsio_incarnation();
  ASSERT_EQ(0, put("f", pattern(9 * MiB, 1)));
  const auto head = head_of("f");
  const auto ioc = ioc_of(head.pool);
  auto w = open("f", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  {
    const auto rec = records_of(head, self);
    ASSERT_TRUE(rec.hdr && rec.opens && !rec.opens->handles.empty());
    const auto* e = entry_of(*rec.hdr, id);
    ASSERT_TRUE(e && e->state == cls_rgw_fsio_cs_state::READY);
  }
  const uint64_t last = records_of(head, self).opens->handles.rbegin()->first;
  /* another gateway's reclaim of a writer's open, naming this one up to
   * its last handle here, as its reclaim does */
  OtherGateway gw{*bucket};
  cls_rgw_fsio_join_op in;
  in.caller = {gw.inc, 1};
  in.seq = 1;
  in.writer = true;
  in.nonce = 1;
  in.counter_seed = 10;
  in.marker = gw.marker;
  in.expired.add(self, last);
  in.reclaim_client = "c";
  cls_rgw_fsio_join_ret jret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::join(in, &jret));
  ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
  EXPECT_EQ(id, jret.bound) << "the reclaiming writer joins the shadow";
  {
    const auto rec = records_of(head, self);
    ASSERT_TRUE(rec.opens);
    EXPECT_EQ(last, rec.opens->fenced);
    EXPECT_EQ(1u, rec.opens->held_writers) << "its writer's access not held";
    const auto* e = rec.hdr ? entry_of(*rec.hdr, id) : nullptr;
    EXPECT_TRUE(e && e->state == cls_rgw_fsio_cs_state::READY)
      << "the shadow not kept for the reclaiming writer";
  }
  EXPECT_EQ(-ESTALE, w->close(dpp, 0)) << "a fenced handle's call landed";
}

/* B6 (DECISIONS 2026-12-24):  a lock write names the handles it carries,
 * and the head refuses one fenced.  This gateway holds a lock on a file it
 * writes, and a release of another fails, kept for the re-check;  another
 * gateway's reclaim fences it.  Its next lock call returns ESTALE;  the kept
 * release, and an unlock with the fenced handle, only remove, so the fence
 * does not prevent them (DECISIONS 2026-12-28) */
TEST_F(FSIORados, AFencedHandlesLockCallReturnsEstale)
{
  using rgw::sal::Object;
  using rgw::fsio::lock_type;
  const auto* dpp = env->dpp.get();
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};
  auto co = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [](uint64_t) { return true; },
    [](const DoutPrefixProvider*) { return 0; });
  rados->fsio_lock_coordinator = co;
  const uint64_t self = rados->fsio_incarnation();
  ASSERT_EQ(0, put("f", pattern(9 * MiB, 1)));
  const auto head = head_of("f");
  const auto ioc = ioc_of(head.pool);
  auto w = open("f", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  auto owner = [](const char* name, uint64_t open_id) {
    Object::FSIOObject::LockOwner o;
    o.client.owner_type = static_cast<uint32_t>(
      rgw::fsio::lock_owner_type::NFS4_LOCK);
    o.client.client_id = open_id;
    o.client.client_owner = name;
    o.open_id = open_id;
    o.owner = name;
    return o;
  };
  const auto a = owner("a", 1), b = owner("b", 2);
  const auto W = static_cast<uint8_t>(lock_type::WRITE);
  ASSERT_EQ(0, w->lock(dpp, a, W, {0, 10, false}, 0, false, {}, nullptr));
  ASSERT_EQ(0, w->lock(dpp, b, W, {20, 10, false}, 0, false, {}, nullptr));
  /* b's release fails unsent:  kept */
  co->inject_write_error = -EIO;
  (void)w->unlock(dpp, b, {20, 10, false});
  ASSERT_EQ(1u, co->unreleased());
  const uint64_t last = records_of(head, self).opens->handles.rbegin()->first;
  OtherGateway gw{*bucket};
  cls_rgw_fsio_join_op in;
  in.caller = {gw.inc, 1};
  in.seq = 1;
  in.writer = true;
  in.nonce = 1;
  in.counter_seed = 10;
  in.marker = gw.marker;
  in.expired.add(self, last);
  in.reclaim_client = "c";
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::join(in, nullptr));
  ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
  ASSERT_EQ(last, records_of(head, self).opens->fenced);
  EXPECT_EQ(-ESTALE,
	    w->lock(dpp, a, W, {40, 10, false}, 0, false, {}, nullptr))
    << "a fenced handle's lock write landed";
  EXPECT_EQ(0u, co->unreleased()) << "the kept release not applied";
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, co->read(dpp, ioc, head.oid, &rec));
  ASSERT_TRUE(rec);
  EXPECT_EQ(1u, rec->table.owners().size())
    << "b's lock still there, or a's gone";
  EXPECT_EQ(0, w->unlock(dpp, a, {0, 10, false}));
  rec.reset();
  ASSERT_EQ(0, co->read(dpp, ioc, head.oid, &rec));
  EXPECT_FALSE(rec) << "a's lock left with nothing to end it";
  EXPECT_EQ(-ESTALE, w->close(dpp, 0));
}

/* step 3a, W1 (DECISIONS 2026-12-24):  a gateway checks its own lease
 * before each chunk write.  A write that needs no call on the head (its
 * shadow built, its run reserved, already overwriting) fails while the
 * lease has lapsed, and its data never lands */
TEST_F(FSIORados, ALapsedLeaseSendsNoChunkWrite)
{
  struct Restore {
    ~Restore() { g_conf().set_val_or_die("rgw_fsio_lease", "20"); }
  } restore;
  const auto* dpp = env->dpp.get();
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  /* lapsed:  no watch confirmed within 0 s */
  g_conf().set_val_or_die("rgw_fsio_lease", "0");
  uint64_t n = 1;
  EXPECT_EQ(-EAGAIN, write(w, 4 * MiB + 1, {"Q"}, &n))
    << "the same chunk, reserved by the write before";
  EXPECT_EQ(0u, n);
  g_conf().set_val_or_die("rgw_fsio_lease", "20");
  ASSERT_EQ(0, w->close(dpp, 0));
  auto want = a;
  want[4 * MiB] = 'Z';
  std::string back;
  ASSERT_EQ(0, get("obj", &back));
  EXPECT_TRUE(want == back) << "a chunk write sent while the lease had lapsed";
}

/* R6's grace, G (DECISIONS 2026-12-17, (g-a)):  a dead gateway's client
 * had the file open.  Once its open is expired, no other client is granted
 * a share deny or a delegation against it, so its client can reclaim it;
 * that client's own deny, reclaimed, is granted.  A pass leaves the access
 * held while the gateway's reclaim window is to come or open, and ends it,
 * its hint with it, where its window has already ended.  `writer`:  it had
 * written, its shadow not published, and was declared dead (a successor's
 * start):  the pass's fenced finalize takes its open (FSIO invariant 18) */
void FSIORados::dead_gateways_open(bool writer)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  using deny = rgw::fsio::lock_deny;
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  const uint64_t self = rados->fsio_incarnation();
  OtherGateway gw{*bucket};
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    ~Restore() {
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
      g_conf().set_val_or_die("rgw_fsio_op_timeout", "30");
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc};
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  rados->fsio_control_ioc = control;
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [&](uint64_t inc) { return inc != gw.inc; },
    [](const DoutPrefixProvider*) { return 0; });
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc,
					  gw.record()));
  ASSERT_EQ(0, rgw::fsio::window_open(dpp, neo(), control, gw.inc, {}, self));
  Object::FSIOObject::LockClient client;
  client.owner_type = static_cast<uint32_t>(t::NFS4_OPEN);
  client.client_id = 32;
  client.client_owner = "host";
  const uint64_t handle = 5;

  ASSERT_EQ(0, put("held", "data"));
  const auto head = head_of("held");
  const auto ioc = ioc_of(head.pool);
  gw.hint(rgw_obj_key("held"), head.oid, handle);
  cls_rgw_fsio_join_ret jret;
  ASSERT_EQ(0, gw.join(head, ioc, handle, writer, &jret));
  if (writer) {
    cls_rgw_fsio_construct_op cin;
    cin.caller = {gw.inc, handle};
    cin.seq = 2;
    cin.cs = jret.bound;
    cin.marker = gw.marker;
    cls_rgw_fsio_construct_ret cret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::construct(cin, &cret));
    ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
    cls_rgw_fsio_runs_op rin;
    rin.caller = cin.caller;
    rin.cs = cret.bound;
    rin.runs = {{0, 0}};
    neorados::WriteOp rop;
    rop.exec(neorados::cls::rgw_fsio::ready(rin));
    ASSERT_EQ(0, gw.run(std::move(rop), head.oid, ioc));
  }
  auto fh = open("held", false);
  ASSERT_TRUE(fh);
  EXPECT_EQ(-ETXTBSY, fh->share(dpp, client, 9, deny::READ, "oo"))
    << "its open, live";
  /* the first pass presumes it dead, one past its grace settles it */
  auto past_grace = [&] {
    ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  };
  if (writer) {
    ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo(), control, gw.inc, self));
    past_grace();			// its shadow finalized
  } else {
    cls_rgw_fsio_expire_op in;
    in.caller = {self, 0};
    in.expired = {gw.inc};
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::expire(in));
    boost::system::error_code ec;
    neo().execute(neorados::Object{head.oid}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
    ASSERT_FALSE(ec) << ec.message();
  }
  auto held = [&] {
    const auto o = records_of(head, gw.inc).opens;
    return o ? (writer ? o->held_writers : o->held_readers) : 0;
  };
  ASSERT_EQ(1u, held());
  /* another client's */
  EXPECT_EQ(-ETXTBSY, fh->share(dpp, client, 9, deny::READ, "oo"));
  EXPECT_NE(0, fh->deleg(dpp, client, Object::FSIOObject::DELEG_WRITE));
  EXPECT_EQ(writer ? -ETXTBSY : 0,
	    fh->share(dpp, client, 9, deny::WRITE, "oo"));
  EXPECT_EQ(0, fh->share(dpp, client, 9, 0, "oo"));
  /* its own client's, with the open it reclaims */
  Object::FSIOReclaim rec;
  rec.client = client.client_owner;
  rec.from[gw.inc] = handle;
  EXPECT_EQ(0, fh->share(dpp, client, 9, deny::READ, "oo", &rec));
  EXPECT_EQ(0, fh->share(dpp, client, 9, 0, "oo"));

  if (!writer) {
    past_grace();
  }
  EXPECT_EQ(1u, held()) << "ended before its window";
  EXPECT_EQ(1u, incarnation_hints(head, "held", gw.inc));
  EXPECT_EQ(-ETXTBSY, fh->share(dpp, client, 9, deny::READ, "oo"));
  ASSERT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, gw.inc));
  past_grace();
  EXPECT_EQ(0u, held()) << "held for a window already ended";
  EXPECT_EQ(0u, incarnation_hints(head, "held", gw.inc));
  EXPECT_EQ(0, fh->share(dpp, client, 9, deny::READ, "oo"));
  EXPECT_EQ(0, fh->share(dpp, client, 9, 0, "oo"));
  EXPECT_EQ(0, fh->close(dpp, 0));
}

TEST_F(FSIORados, ADeadGatewaysOpenHoldsOffADeny)
{
  dead_gateways_open(false);
}

TEST_F(FSIORados, ADeadGatewaysWriteHoldsOffADeny)
{
  dead_gateways_open(true);
}

/* FSIO invariant 18:  a dead gateway's ready shadow, every writer its, is
 * not published while it is only presumed dead, past its op timeout or
 * not;  the pass after it is declared dead (declared_by in its key, its
 * key kept) publishes it, and drops its hint */
TEST_F(FSIORados, ADeadGatewaysReadyShadowWaitsUntilDeclared)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  OtherGateway gw{*bucket};
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    ~Restore() {
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
      g_conf().set_val_or_die("rgw_fsio_op_timeout", "30");
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc};
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  rados->fsio_control_ioc = control;
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [&](uint64_t inc) { return inc != gw.inc; },
    [](const DoutPrefixProvider*) { return 0; });
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc,
					  gw.record()));
  const uint64_t handle = 5;

  ASSERT_EQ(0, put("ready", "data"));
  const auto head = head_of("ready");
  const auto ioc = ioc_of(head.pool);
  gw.hint(rgw_obj_key("ready"), head.oid, handle);
  cls_rgw_fsio_join_ret jret;
  ASSERT_EQ(0, gw.join(head, ioc, handle, true, &jret));
  cls_rgw_fsio_construct_op cin;
  cin.caller = {gw.inc, handle};
  cin.seq = 2;
  cin.cs = jret.bound;
  cin.marker = gw.marker;
  cls_rgw_fsio_construct_ret cret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::construct(cin, &cret));
  ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
  cls_rgw_fsio_runs_op rin;
  rin.caller = cin.caller;
  rin.cs = cret.bound;
  rin.runs = {{0, 0}};
  neorados::WriteOp rop;
  rop.exec(neorados::cls::rgw_fsio::ready(rin));
  ASSERT_EQ(0, gw.run(std::move(rop), head.oid, ioc));

  auto ready = [&] {
    const auto r = records_of(head, gw.inc);
    return r.hdr && std::any_of(
      r.hdr->chunk_sets.begin(), r.hdr->chunk_sets.end(),
      [&](const auto& e) {
	return e.id == cret.bound && e.state == cls_rgw_fsio_cs_state::READY;
      });
  };
  auto writing = [&] {
    const auto o = records_of(head, gw.inc).opens;
    return o && o->handles.contains(handle);
  };
  ASSERT_TRUE(ready());
  /* the first pass presumes it dead, one past its op timeout follows */
  auto past_op_timeout = [&] {
    ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  };
  past_op_timeout();
  EXPECT_TRUE(ready()) << "published while only presumed dead";
  EXPECT_TRUE(writing()) << "its writer open taken";
  EXPECT_EQ(1u, incarnation_hints(head, "ready", gw.inc));
  ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo(), control, gw.inc,
					 rados->fsio_incarnation()));
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  EXPECT_FALSE(ready()) << "not published once declared dead";
  EXPECT_FALSE(writing());
  ASSERT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, gw.inc));
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  EXPECT_EQ(0u, incarnation_hints(head, "ready", gw.inc));
}

/* recovery core 1.2 (step 3's S5):  a gateway whose window has ended, its
 * key gone, landed a writer session late, no hint leading a pass to it;
 * the next join of the file runs the pass over the head for it:  its
 * writer open fenced and removed, the shadow it alone wrote published, its
 * record gone.  The head also holds more incarnations' records than a
 * join's reply could carry (§2.7 rule 4):  the join finds them in the head
 * it read before */
TEST_F(FSIORados, AJoinClearsALateSessionOfAGatewayWithNoKey)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  OtherGateway gw{*bucket};
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  /* a later incarnation's key, so the pass's read places gw's below it */
  const uint64_t later = gw.inc + 1;
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    const DoutPrefixProvider* dpp;
    neorados::RADOS* n;
    uint64_t later;
    ~Restore() {
      if (r->fsio_control_ioc) {
	(void)rgw::fsio::incarnation_remove(dpp, *n, *r->fsio_control_ioc,
					    later);
      }
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc, dpp,
	    &neo(), later};
  rados->fsio_control_ioc = control;
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [&](uint64_t inc) { return inc != gw.inc; },
    [](const DoutPrefixProvider*) { return 0; });
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, later,
					  gw.record()));
  const uint64_t handle = 5;

  ASSERT_EQ(0, put("late", "data"));
  const auto head = head_of("late");
  const auto ioc = ioc_of(head.pool);
  /* its writer session, with no hint:  landed after its window's end */
  cls_rgw_fsio_join_ret jret;
  ASSERT_EQ(0, gw.join(head, ioc, handle, true, &jret));
  cls_rgw_fsio_construct_op cin;
  cin.caller = {gw.inc, handle};
  cin.seq = 2;
  cin.cs = jret.bound;
  cin.marker = gw.marker;
  cls_rgw_fsio_construct_ret cret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::construct(cin, &cret));
  ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
  cls_rgw_fsio_runs_op rin;
  rin.caller = cin.caller;
  rin.cs = cret.bound;
  rin.runs = {{0, 0}};
  neorados::WriteOp rop;
  rop.exec(neorados::cls::rgw_fsio::ready(rin));
  ASSERT_EQ(0, gw.run(std::move(rop), head.oid, ioc));
  auto ready = [&] {
    const auto r = records_of(head, gw.inc);
    return r.hdr && std::any_of(
      r.hdr->chunk_sets.begin(), r.hdr->chunk_sets.end(),
      [&](const auto& e) {
	return e.id == cret.bound && e.state == cls_rgw_fsio_cs_state::READY;
      });
  };
  ASSERT_TRUE(ready());
  ASSERT_TRUE(records_of(head, gw.inc).opens);
  /* the pass's read of the keys, gw's absent */
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  ASSERT_TRUE(rados->fsio_key_maybe_gone(gw.inc));
  EXPECT_TRUE(ready()) << "no hint, no pass there";
  /* more incarnations' records, each a last sequence number */
  std::vector<std::string> others;
  for (uint64_t i = 1; i <= 16; ++i) {
    cls_rgw_fsio_opens o;
    o.seqs[1] = 1;
    ceph::buffer::list bl;
    encode(o, bl);
    others.push_back(fmt::format("user.rgw.fsio.m.{:016x}", later + 100 + i));
    neorados::WriteOp sop;
    sop.setxattr(others.back(), std::move(bl));
    ASSERT_EQ(0, gw.run(std::move(sop), head.oid, ioc));
  }

  auto obj = bucket->get_object(rgw_obj_key("late"));
  auto [r, fh] = fsio_open(obj.get(), dpp,
			   rgw::sal::Object::FSIOObject::OPEN_FLAG_NONE);
  ASSERT_EQ(0, r);
  EXPECT_FALSE(ready()) << "its shadow left unpublished";
  EXPECT_FALSE(records_of(head, gw.inc).opens) << "its record left";
  EXPECT_EQ(0, fh->close(dpp, 0));
  for (const auto& name : others) {
    neorados::WriteOp xop;
    xop.rmxattr(name);
    (void)gw.run(std::move(xop), head.oid, ioc);
  }
}

/* recovery core 1.2, DECISIONS 2026-12-28 (43a-3):  a lock, a deny and a
 * delegation that landed, under an open, after their gateway's window ended
 * and its key went, no hint leading a pass there:  the next join of the
 * file drops them with the open.  The gateway one numbered below others, or
 * the newest of all;  the file unversioned, or versioned, its state on the
 * OLH head */
TEST_F(FSIORados, AJoinDropsTheLateLocksOfAGatewayWithNoKey)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  ASSERT_TRUE(rados->fsio_control_ioc);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};
  auto co = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [](uint64_t) { return true; },
    [](const DoutPrefixProvider*) { return 0; });
  rados->fsio_lock_coordinator = co;
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  const uint64_t handle = 5;
  for (const bool versioned : {false, true}) {
    if (versioned) {
      set_versioning(BUCKET_VERSIONED);
    }
    for (const bool newest : {false, true}) {
      SCOPED_TRACE(fmt::format("versioned {}, newest {}", versioned, newest));
      OtherGateway gw{*bucket};
      if (newest) {
	gw.inc = env_incarnation() + (1 << 20);	// past the sequence's keys
      }
      ASSERT_TRUE(rados->fsio_key_maybe_gone(gw.inc));
      const auto key = fmt::format("late-lock-{}-{}", versioned, newest);
      std::string inst;
      ASSERT_EQ(0, put(key, "data", &inst));
      const auto head = head_of(key);
      const auto ioc = ioc_of(head.pool);
      {
	cls_rgw_fsio_join_op in;
	in.caller = {gw.inc, handle};
	in.seq = 1;
	in.nonce = 1;
	in.counter_seed = 10;
	in.marker = gw.marker;
	if (versioned) {
	  in.instance = inst;
	}
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::join(in, nullptr));
	ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
      }
      cls_rgw_fsio_lockf_op in;
      in.seq = 1;
      in.handles = {handle};
      rgw::fsio::lock_client c;
      c.owner_type = static_cast<uint32_t>(
	rgw::fsio::lock_owner_type::NFS4_CLIENT);
      c.incarnation = gw.inc;
      c.client_id = 31;
      in.delta.add_clients[{gw.inc, 1}] = c;
      in.delta.add_delegs.push_back({{gw.inc, 1}, rgw::fsio::lock_deleg::READ});
      in.delta.add_denies.push_back({{gw.inc, 1}, 9,
				     rgw::fsio::lock_deny::WRITE});
      in.delta.add_owners[{gw.inc, 2}] =
	rgw::fsio::lock_owner{{gw.inc, 1}, 1, 0, "o", false, false};
      in.delta.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {gw.inc, 2},
				   rgw::fsio::lock_type::WRITE,
				   {0, 2, false}});
      ASSERT_EQ(0, gw.lockf(head, ioc, in));
      std::optional<cls_rgw_fsio_lockf> rec;
      ASSERT_EQ(0, co->read(dpp, ioc, head.oid, &rec));
      ASSERT_TRUE(rec && !rec->table.clients.empty());
      ASSERT_TRUE(records_of(head, gw.inc).opens);

      auto obj = bucket->get_object(rgw_obj_key(key));
      auto [r, fh] = fsio_open(obj.get(), dpp,
			       rgw::sal::Object::FSIOObject::OPEN_FLAG_NONE);
      ASSERT_EQ(0, r);
      rec.reset();
      ASSERT_EQ(0, co->read(dpp, ioc, head.oid, &rec));
      EXPECT_FALSE(rec) << "its lock state left";
      EXPECT_FALSE(records_of(head, gw.inc).opens) << "its record left";
      EXPECT_EQ(0, fh->close(dpp, 0));
    }
  }
}

/* recovery core 1.2 (DECISIONS 2026-12-30):  a rename's hold that a gateway sent,
 * landed after its window ended and its key went, no hint leading a pass there:
 * the first call it refuses clears it, an open to read or write, another rename's
 * hold, an attribute change or a delegation.  So with a gateway declared
 * dead whose key is there.  One not declared dead:  its hold stands */
TEST_F(FSIORados, ACallADeadGatewaysHoldRefusesClearsIt)
{
  using Object = rgw::sal::Object;
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  ASSERT_TRUE(rados->fsio_control_ioc);
  const auto& control = *rados->fsio_control_ioc;
  OtherGateway gw{*bucket};
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::string wait;
    neorados::RADOS* n;
    uint64_t inc;
    ~Restore() {
      (void)rgw::fsio::incarnation_remove(env->dpp.get(), *n,
					  *r->fsio_control_ioc, inc);
      g_conf().set_val_or_die("rgw_fsio_join_wait", wait);
      r->fsio_lock_coordinator = std::move(co);
    }
  } restore{rados, rados->fsio_lock_coordinator,
	    std::to_string(g_conf().get_val<std::chrono::seconds>(
	      "rgw_fsio_join_wait").count()), &neo(), gw.inc};
  g_conf().set_val_or_die("rgw_fsio_join_wait", "1");
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(), [](uint64_t) { return true; },
    [](const DoutPrefixProvider*) { return 0; });
  const Object::FSIOObject::LockClient client{
    static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT), 41};

  enum { NO_KEY, DECLARED, NOT_DECLARED };
  enum { OPEN, WRITE, RENAME, SETATTR, DELEG };
  for (const auto& [owner, versioned] : {
	 std::pair{NO_KEY, false}, {DECLARED, false}, {NOT_DECLARED, false},
	 {NOT_DECLARED, true}, {DECLARED, true}, {NO_KEY, true}}) {
    if (versioned) {
      set_versioning(BUCKET_VERSIONED);
    }
    (void)rgw::fsio::incarnation_remove(dpp, neo(), control, gw.inc);
    if (owner == DECLARED) {
      auto rec = gw.record();
      rec.declared_by.emplace();
      rec.declared_by->writer = env_incarnation();
      ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc, rec));
    } else if (owner == NOT_DECLARED) {
      ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc,
					      gw.record()));
    }
    for (const auto call : {OPEN, WRITE, RENAME, SETATTR, DELEG}) {
      if (versioned && call == SETATTR) {
	continue;			// on the version's object:  no hold there
      }
      const auto key = fmt::format("held-{}-{}-{}", versioned,
				   static_cast<int>(owner), static_cast<int>(call));
      SCOPED_TRACE(key);
      ASSERT_EQ(0, put(key, "data"));
      const auto head = head_of(key);
      const auto ioc = ioc_of(head.pool);
      std::unique_ptr<Object::FSIOObject> fh;
      if (call == DELEG) {
	fh = open(key, false);		// a reader, which a hold allows
	ASSERT_TRUE(fh);
      }
      rgw::sal::FSIOView view;
      struct stat st{};
      ASSERT_EQ(0, bucket->fsio()->stat_view(dpp, rgw_obj_key(key), &st, nullptr,
					     &view, 0));
      {
	cls_rgw_fsio_replace_op in;
	in.mode = static_cast<uint8_t>(cls_rgw_fsio::replace_mode::RENAME_HOLD);
	in.caller = {gw.inc, 5};
	in.marker = gw.marker;
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::replace_head(in, nullptr));
	ASSERT_EQ(0, gw.run(std::move(op), head.oid, ioc));
      }
      auto hold = [&] {
	const auto r = records_of(head, gw.inc);
	return r.hdr ? r.hdr->rename_hold : std::nullopt;
      };
      ASSERT_TRUE(hold());
      auto obj = bucket->get_object(rgw_obj_key(key));
      int r = 0;
      switch (call) {
      case OPEN:
      case WRITE:
	std::tie(r, fh) = fsio_open(
	  obj.get(), dpp, call == WRITE ? Object::FSIOObject::OPEN_FLAG_WRITE :
	  Object::FSIOObject::OPEN_FLAG_NONE);
	break;
      case RENAME:
	fh = bucket->fsio()->renamer(dpp, rgw_obj_key(key));
	ASSERT_TRUE(fh);
	r = fh->rename_hold(dpp);
	break;
      case SETATTR:
	{
	  rgw::sal::FSIOAttrSet set;
	  set.mode = 0640;
	  r = bucket->fsio()->setattrs(dpp, rgw_obj_key(key), set, {}, nullptr,
				       view, nullptr, nullptr, 0);
	}
	break;
      case DELEG:
	r = fh->deleg(dpp, client, Object::FSIOObject::DELEG_READ);
	break;
      }
      const auto h = hold();
      if (owner == NOT_DECLARED) {
	EXPECT_NE(0, r);
	EXPECT_TRUE(h && h->incarnation == gw.inc) << "a hold taken from it";
      } else {
	EXPECT_EQ(0, r);
	EXPECT_FALSE(h && h->incarnation == gw.inc) << "its hold left";
	EXPECT_EQ(call == RENAME, h.has_value());
      }
      if (fh && call == RENAME) {
	EXPECT_EQ(0, fh->rename_release(dpp));
      } else if (fh) {
	EXPECT_EQ(0, fh->close(dpp, 0));
      }
    }
  }
}

/* a ready shadow two dead gateways write, both declared dead:  the passes
 * publish it, though each pass names only its own target dead */
TEST_F(FSIORados, AReadyShadowTwoDeadGatewaysWriteIsPublished)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto* dpp = env->dpp.get();
  OtherGateway a{*bucket};
  OtherGateway b{*bucket};
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    ~Restore() {
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
      g_conf().set_val_or_die("rgw_fsio_op_timeout", "30");
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc};
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  rados->fsio_control_ioc = control;
  rados->fsio_lock_coordinator = std::make_shared<rgw::fsio::LockCoordinator>(
    neo(), env_incarnation(),
    [&](uint64_t inc) { return inc != a.inc && inc != b.inc; },
    [](const DoutPrefixProvider*) { return 0; });
  for (auto* g : {&a, &b}) {
    ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, g->inc,
					    g->record()));
  }
  const uint64_t handle = 5;

  ASSERT_EQ(0, put("ready", "data"));
  const auto head = head_of("ready");
  const auto ioc = ioc_of(head.pool);
  a.hint(rgw_obj_key("ready"), head.oid, handle);
  cls_rgw_fsio_join_ret jret;
  ASSERT_EQ(0, a.join(head, ioc, handle, true, &jret));
  cls_rgw_fsio_construct_op cin;
  cin.caller = {a.inc, handle};
  cin.seq = 2;
  cin.cs = jret.bound;
  cin.marker = a.marker;
  cls_rgw_fsio_construct_ret cret;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::construct(cin, &cret));
  ASSERT_EQ(0, a.run(std::move(op), head.oid, ioc));
  cls_rgw_fsio_runs_op rin;
  rin.caller = cin.caller;
  rin.cs = cret.bound;
  rin.runs = {{0, 0}};
  neorados::WriteOp rop;
  rop.exec(neorados::cls::rgw_fsio::ready(rin));
  ASSERT_EQ(0, a.run(std::move(rop), head.oid, ioc));
  /* the second gateway's writer joins that shadow */
  b.hint(rgw_obj_key("ready"), head.oid, handle);
  cls_rgw_fsio_join_ret bret;
  ASSERT_EQ(0, b.join(head, ioc, handle, true, &bret));
  ASSERT_EQ(cret.bound, bret.bound);

  auto ready = [&] {
    const auto r = records_of(head, a.inc);
    return r.hdr && std::any_of(
      r.hdr->chunk_sets.begin(), r.hdr->chunk_sets.end(),
      [&](const auto& e) {
	return e.id == cret.bound && e.state == cls_rgw_fsio_cs_state::READY;
      });
  };
  auto writing = [&](const OtherGateway& g) {
    const auto o = records_of(head, g.inc).opens;
    return o && o->handles.contains(handle);
  };
  ASSERT_TRUE(ready());
  ASSERT_TRUE(writing(a));
  ASSERT_TRUE(writing(b));
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  EXPECT_TRUE(ready()) << "published while only presumed dead";
  for (auto* g : {&a, &b}) {
    ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo(), control, g->inc,
					   rados->fsio_incarnation()));
  }
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  EXPECT_FALSE(ready()) << "not published once both are declared dead";
  EXPECT_FALSE(writing(a));
  EXPECT_FALSE(writing(b));
  for (auto* g : {&a, &b}) {
    ASSERT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, g->inc));
  }
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  EXPECT_FALSE(ready()) << "not published once both keys are gone";
  EXPECT_EQ(0u, incarnation_hints(head, "ready", a.inc));
  EXPECT_EQ(0u, incarnation_hints(head, "ready", b.inc));
}

/* FSIO_LOCKING_DESIGN.md §9 (R2):  a node's record:  each joining
 * incarnation finds those before it, its predecessors, and joins;  a swept
 * one leaves;  joining again, or sweeping one absent, changes nothing */
TEST_F(FSIORados, NodeRecordListsPredecessors)
{
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto& neo = store->get_neorados();
  auto control = rgw::init_iocontext(
    env->dpp.get(), neo, env->site.get_zone_params().control_pool,
    rgw::create, ceph::async::use_blocked);
  const auto node = "test-node-" + gen_rand_alphanumeric_lower(g_ceph_context,
							     8);
  const auto* dpp = env->dpp.get();
  boost::container::flat_set<uint64_t> preds, all;
  ASSERT_EQ(0, rgw::fsio::node_join(dpp, neo, control, node, 101, &preds));
  EXPECT_TRUE(preds.empty()) << "a first incarnation has none";
  ASSERT_EQ(0, rgw::fsio::node_join(dpp, neo, control, node, 102, &preds));
  EXPECT_EQ((boost::container::flat_set<uint64_t>{101}), preds);
  ASSERT_EQ(0, rgw::fsio::node_join(dpp, neo, control, node, 103, &preds));
  EXPECT_EQ((boost::container::flat_set<uint64_t>{101, 102}), preds);
  ASSERT_EQ(0, rgw::fsio::node_swept(dpp, neo, control, node, 101));
  ASSERT_EQ(0, rgw::fsio::node_read(dpp, neo, control, node, &all));
  EXPECT_EQ((boost::container::flat_set<uint64_t>{102, 103}), all);
  ASSERT_EQ(0, rgw::fsio::node_join(dpp, neo, control, node, 103, &preds));
  EXPECT_EQ((boost::container::flat_set<uint64_t>{102}), preds) << "joining again";
  ASSERT_EQ(0, rgw::fsio::node_swept(dpp, neo, control, node, 999))
    << "sweeping one absent";
  ASSERT_EQ(0, rgw::fsio::node_read(dpp, neo, control, node, &all));
  EXPECT_EQ((boost::container::flat_set<uint64_t>{102, 103}), all);
}

/* §9 (R6, DECISIONS 2026-12-12, 2026-12-19):  a dead incarnation's
 * reclaim window, in its key:  opened by one gateway, taken over by its
 * successor, ended by its runner only while nobody else changed it, gone
 * with the key */
TEST_F(FSIORados, ReclaimWindowLifecycle)
{
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto& neo = store->get_neorados();
  auto control = rgw::init_iocontext(
    env->dpp.get(), neo, env->site.get_zone_params().control_pool,
    rgw::create, ceph::async::use_blocked);
  const auto* dpp = env->dpp.get();
  const uint64_t dead = 900000 + (gen_rand_alphanumeric_lower(g_ceph_context,
							     1)[0] % 50) * 100;
  using state = cls_rgw_fsio_window_state;
  auto read = [&] {
    rgw::fsio::incarnation_record rec;
    EXPECT_EQ(0, rgw::fsio::incarnation_read(dpp, neo, control, dead, &rec));
    return rec;
  };
  rgw::fsio::incarnation_record rec;
  (void)rgw::fsio::incarnation_remove(dpp, neo, control, dead);
  EXPECT_EQ(-ENOENT, rgw::fsio::incarnation_read(dpp, neo, control, dead,
						 &rec));
  EXPECT_EQ(-ENOENT, rgw::fsio::window_open(dpp, neo, control, dead, rec, 11))
    << "a window with no key";
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo, control, dead,
					  {ceph::real_clock::now(), "n"}));
  rec = read();
  EXPECT_FALSE(rec.window);
  ASSERT_EQ(0, rgw::fsio::window_open(dpp, neo, control, dead, rec, 11));
  EXPECT_EQ(-EEXIST, rgw::fsio::window_open(dpp, neo, control, dead, rec, 12))
    << "one window per dead incarnation";
  auto by_runner = read();
  ASSERT_TRUE(by_runner.window);
  EXPECT_EQ(state::OPEN, by_runner.window->state);
  EXPECT_EQ(11u, by_runner.window->runner);
  /* its successor starts:  the runner's end, decided before, fails */
  ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo, control, dead, 21));
  EXPECT_EQ(-ECANCELED, rgw::fsio::window_end(dpp, neo, control, dead,
					      &by_runner, 11))
    << "an end after the takeover";
  rec = read();
  ASSERT_TRUE(rec.window && rec.declared_by);
  EXPECT_EQ(state::OPEN, rec.window->state) << "its first successor runs it";
  EXPECT_EQ(21u, rec.window->runner);
  EXPECT_EQ(21u, rec.declared_by->writer);
  /* the successor died in its grace:  adopted, then ended by its adopter, which declares it dead */
  ASSERT_EQ(0, rgw::fsio::window_adopt(dpp, neo, control, dead, rec, 12));
  rec = read();
  EXPECT_EQ(state::OPEN, rec.window->state);
  ASSERT_EQ(0, rgw::fsio::window_end(dpp, neo, control, dead, &rec, 12));
  EXPECT_TRUE(rec == read()) << "not as the end left it";
  EXPECT_EQ(state::ENDED, rec.window->state);
  EXPECT_EQ(-ESTALE, rgw::fsio::window_succeed(dpp, neo, control, dead, 31))
    << "a successor after the end:  nothing to reclaim";
  /* its adopter dies too:  still ENDED, finished by another */
  ASSERT_EQ(0, rgw::fsio::window_adopt(dpp, neo, control, dead, rec, 13));
  EXPECT_EQ(-ECANCELED, rgw::fsio::window_remove(dpp, neo, control, dead, rec,
						 12));
  rec = read();
  EXPECT_EQ(state::ENDED, rec.window->state);
  ASSERT_EQ(0, rgw::fsio::window_remove(dpp, neo, control, dead, rec, 13));
  EXPECT_EQ(-ENOENT, rgw::fsio::incarnation_read(dpp, neo, control, dead,
						 &rec));
  /* none yet:  a successor makes it taken over, so no open follows */
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo, control, dead,
					  {ceph::real_clock::now(), "n"}));
  ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo, control, dead, 41));
  EXPECT_EQ(-EEXIST, rgw::fsio::window_open(dpp, neo, control, dead, {}, 13));
  ASSERT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo, control, dead));
}

/* R6's termination, T (inflight/fsio-r6-close.md;  the model's
 * FSIO_MODEL_R6_REARM):  a dead gateway's state ends exactly once, and
 * never what it holds once it serves again.  The other gateway is presumed
 * dead while nothing of it watches a liveness object, and serves again
 * under its incarnation once it does */
class FSIORadosEnds : public FSIORados {
protected:
  static constexpr uint64_t before = 5, after = 9;	// gw's handles
  static constexpr uint64_t dead_peer = 7;		// an incarnation unlisted
  RGWRados* rados = nullptr;
  const DoutPrefixProvider* dpp = nullptr;
  std::optional<OtherGateway> gw;
  std::shared_ptr<rgw::fsio::Watch> watch;
  std::optional<neorados::IOContext> control;
  std::shared_ptr<rgw::fsio::LockCoordinator> was_co;
  std::optional<neorados::IOContext> was_control;
  bc::flat_set<uint64_t> was_preds;
  bool was_grace_over = false;
  fu2::unique_function<void()> at_write;	// before a lock write is sent
  uint64_t seq = 0, rows = 0;

  void SetUp() override {
    FSIORados::SetUp();
    rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
    dpp = env->dpp.get();
    gw.emplace(*bucket);
    control = rgw::init_iocontext(
      dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
      ceph::async::use_blocked);
    was_co = rados->fsio_lock_coordinator;
    was_control = rados->fsio_control_ioc;
    was_preds = rados->fsio_predecessors;
    was_grace_over = rados->fsio_grace_over;
    rados->fsio_control_ioc = control;
    rados->fsio_lock_coordinator =
      std::make_shared<rgw::fsio::LockCoordinator>(
	neo(), env_incarnation(), [this](uint64_t inc) { return inc != gw->inc || watch; },
	[this](const DoutPrefixProvider*) {
	  if (at_write) {
	    std::exchange(at_write, nullptr)();
	  }
	  return 0;
	});
    g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
    ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), *control, gw->inc,
					    gw->record()));
  }
  void TearDown() override {
    lapse();
    rados->fsio_running.erase(gw->inc);
    (void)rgw::fsio::incarnation_remove(dpp, neo(), *control, gw->inc);
    g_conf().set_val_or_die("rgw_fsio_op_timeout", "30");
    rados->fsio_lock_coordinator = was_co;
    rados->fsio_control_ioc = was_control;
    rados->fsio_predecessors = was_preds;
    rados->fsio_grace_over = was_grace_over;
    gw.reset();
    FSIORados::TearDown();
  }

  struct File {
    std::string key;
    rgw_raw_obj head;
    neorados::IOContext ioc;
  };
  File file(const std::string& key) {
    EXPECT_EQ(0, put(key, "data"));
    auto head = head_of(key);
    auto ioc = ioc_of(head.pool);
    return {key, head, std::move(ioc)};
  }
  void open_at(const File& f, uint64_t handle) {
    gw->hint(rgw_obj_key(f.key), f.head.oid, handle);
    ASSERT_EQ(0, gw->join(f.head, f.ioc, handle, false));
  }
  /* a client of gw's open `handle` is granted a write lock on a range no
   * other has, or a read delegation:  its client row */
  rgw::fsio::lock_row grant(const File& f, uint64_t handle,
			    bool deleg = false,
			    std::optional<rgw::fsio::lock_client> as = {}) {
    const uint64_t n = ++rows * 2;
    const rgw::fsio::lock_row client{gw->inc, n}, own{gw->inc, n + 1};
    cls_rgw_fsio_lockf_op in;
    in.seq = ++seq;
    in.handles = {handle};
    rgw::fsio::lock_client c;
    if (as) {
      c = *as;
    } else {
      c.owner_type =
	static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
      c.client_owner = fmt::format("host{}", n);
    }
    c.incarnation = gw->inc;
    c.client_id = n;
    const bool windows = c.owner_type ==
      static_cast<uint32_t>(rgw::fsio::lock_owner_type::SMB);
    in.delta.add_clients[client] = c;
    if (deleg) {
      in.delta.add_delegs.push_back({client, rgw::fsio::lock_deleg::READ});
    } else {
      in.delta.add_owners[own] =
	rgw::fsio::lock_owner{client, 1, 0, "o", windows, false};
      in.delta.lock_ops.push_back({rgw::fsio::lock_op::LOCK, own,
				   rgw::fsio::lock_type::WRITE,
				   {n * 10, 10, false}});
    }
    EXPECT_EQ(0, gw->lockf(f.head, f.ioc, in));
    return client;
  }
  bool held(const File& f, const rgw::fsio::lock_row& client) {
    std::optional<cls_rgw_fsio_lockf> l;
    EXPECT_EQ(0, rados->fsio_lock_coordinator->read(dpp, f.ioc, f.head.oid,
						    &l));
    return l && l->table.clients.contains(client);
  }
  /* gw watches again under its incarnation, as fsio_rearm():  ended
   * meanwhile, it stops, false;  else its own opens expired, it serves,
   * each file open anew */
  bool rearm(const std::vector<const File*>& files) {
    watch = std::make_shared<rgw::fsio::Watch>(*gw->rados);
    EXPECT_EQ(0, watch->start(dpp, env->site.get_zone_params().control_pool,
			      g_conf()->rgw_num_control_oids));
    /* a declared incarnation is never live, watching or not */
    const auto k = key();
    EXPECT_EQ(k && !k->declared_by, listed());
    std::optional<cls_rgw_fsio_declared_by> declared;
    const int r = rgw::fsio::incarnation_rearm(dpp, *gw->rados, *control,
					       gw->inc, &declared);
    EXPECT_TRUE(r == 0 || r == -ENOENT) << r;
    if (r < 0 || declared) {
      lapse();
      return false;
    }
    for (const auto* f : files) {
      gw->expire_own(f->head, f->ioc);
      open_at(*f, after);
    }
    return true;
  }
  void lapse() {
    if (watch) {
      watch->stop();
      watch.reset();
    }
  }
  bool listed() {
    bc::flat_set<uint64_t> live;
    EXPECT_EQ(0, rgw::fsio::live_incarnations(
		dpp, neo(), *control, g_conf()->rgw_num_control_oids, &live));
    return live.contains(gw->inc);
  }
  void pass() {
    ASSERT_EQ(0, rados->fsio_expirer_pass(dpp, true));
  }
  /* the first pass presumes it dead, the next acts past its grace */
  void past_grace() {
    pass();
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    pass();
  }
  /* the length of the window run here has passed */
  void window_passes() {
    auto i = rados->fsio_running.find(gw->inc);
    ASSERT_NE(i, rados->fsio_running.end()) << "no window run here";
    i->second -= std::chrono::hours(1);
  }
  /* its key, none once declared dead */
  std::optional<rgw::fsio::incarnation_record> key() {
    rgw::fsio::incarnation_record rec;
    const int r = rgw::fsio::incarnation_read(dpp, neo(), *control, gw->inc,
					      &rec);
    EXPECT_TRUE(r == 0 || r == -ENOENT) << r;
    return r == 0 ? std::make_optional(rec) : std::nullopt;
  }
  std::optional<cls_rgw_fsio_window> window() {
    const auto k = key();
    return k ? k->window : std::nullopt;
  }
};

/* T2:  presumed dead, it rearms before its reclaim window opens, and its
 * clients lock:  a peer's window decided before the rearm is not opened, and no
 * pass drops what it holds */
TEST_F(FSIORadosEnds, ARearmBeforeTheWindowKeepsWhatItHolds)
{
  const auto f = file("obj");
  open_at(f, before);
  const auto old = grant(f, before);
  pass();				// presumes it dead
  const auto read = key();		// by a peer's pass
  ASSERT_TRUE(read);
  ASSERT_FALSE(read->window) << "a window before its grace";
  ASSERT_TRUE(rearm({&f}));
  const auto made = grant(f, after);
  EXPECT_EQ(-ECANCELED, rgw::fsio::window_open(dpp, neo(), *control, gw->inc,
					       *read, dead_peer));
  past_grace();
  EXPECT_FALSE(window()) << "a window over a live gateway";
  EXPECT_TRUE(held(f, made)) << "its new lock dropped, nobody told";
  EXPECT_TRUE(held(f, old)) << "the lock it kept dropped, nobody told";
  ASSERT_TRUE(key()) << "a listed gateway's key removed";
  EXPECT_FALSE(key()->declared_by);
}

/* the same, its window opened first, which declares it dead (R-13, DECISIONS
 * 2026-12-29):  it does not serve again under its incarnation;  what it held is
 * its clients' to reclaim until the window's end, which leaves nothing */
TEST_F(FSIORadosEnds, ARearmAfterTheWindowOpenedIsRefused)
{
  const auto f = file("obj");
  open_at(f, before);
  const auto old = grant(f, before);
  past_grace();
  const auto w = window();
  ASSERT_TRUE(w) << "no reclaim window opened";
  ASSERT_EQ(cls_rgw_fsio_window_state::OPEN, w->state);
  ASSERT_EQ(rados->fsio_incarnation(), w->runner);
  ASSERT_TRUE(key()->declared_by) << "its window opened, not declared dead";
  EXPECT_FALSE(rearm({&f})) << "it serves beside its clients' reclaims";
  EXPECT_TRUE(window()) << "its window gone, its clients still to reclaim";
  EXPECT_TRUE(held(f, old)) << "dropped before its clients' time was over";
  window_passes();
  pass();
  EXPECT_FALSE(held(f, old));
  EXPECT_FALSE(window());
}

/* T3:  the gateway that ran its window died once it had written ENDED:
 * a peer finishes the end */
TEST_F(FSIORadosEnds, AnEndedWindowWhoseRunnerDiedIsFinished)
{
  const auto f = file("obj");
  open_at(f, before);
  const auto row = grant(f, before);
  ASSERT_EQ(0, rgw::fsio::window_open(dpp, neo(), *control, gw->inc, *key(),
				      dead_peer));
  auto rec = *key();
  ASSERT_EQ(0, rgw::fsio::window_end(dpp, neo(), *control, gw->inc, &rec,
				     dead_peer));
  ASSERT_TRUE(held(f, row));
  past_grace();
  pass();
  EXPECT_FALSE(held(f, row)) << "its rows kept";
  EXPECT_FALSE(window()) << "its window kept";
  EXPECT_FALSE(key()) << "its key kept";
}

/* T4:  this gateway, its successor, ends it at its grace's end;  it rearms
 * before the drops:  its clients are the successor's, so it stops, and
 * nothing is left of it */
TEST_F(FSIORadosEnds, ASuccessorsPredecessorNeverServesAgain)
{
  const auto a = file("a"), b = file("b");
  std::vector<rgw::fsio::lock_row> rows;
  for (const auto* f : {&a, &b}) {
    open_at(*f, before);
    rows.push_back(grant(*f, before));
  }
  rados->fsio_predecessors = {gw->inc};
  ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo(), *control, gw->inc,
					 rados->fsio_incarnation()));
  EXPECT_FALSE(rearm({&a, &b})) << "it serves beside its successor";
  std::optional<bool> served;
  at_write = [&] { served = rearm({&a, &b}); };
  EXPECT_EQ(0, rados->fsio_grace_ended(dpp));
  ASSERT_TRUE(served) << "no drop was written";
  EXPECT_FALSE(*served) << "it serves while its rows are dropped";
  EXPECT_FALSE(held(a, rows[0]));
  EXPECT_FALSE(held(b, rows[1]));
  /* its key changed since the end read it, so it is left, and tells it so
   * still;  a later window ends it */
  ASSERT_TRUE(key());
  EXPECT_FALSE(window());
  EXPECT_TRUE(key()->declared_by);
  past_grace();
  ASSERT_TRUE(window());
  window_passes();
  pass();
  EXPECT_FALSE(key());
}

/* DECISIONS 2026-12-28, "SMB now":  one rule for every protocol.  A gateway
 * only presumed dead keeps every row;  declared dead by its successor, what a
 * client gave a key to reclaim is held to the end of the successor's grace,
 * and the rest goes at once.  Only what can be reclaimed holds off a remove,
 * a rename or a size change */
TEST_F(FSIORadosEnds, OnlyWhatCanBeReclaimedIsHeld)
{
  using t = rgw::fsio::lock_owner_type;
  auto client = [](t type, const std::string& name, const std::string& key) {
    rgw::fsio::lock_client c;
    c.owner_type = static_cast<uint32_t>(type);
    c.client = name;
    c.client_owner = key;
    return c;
  };
  struct Case {
    std::string name;
    rgw::fsio::lock_client client;
    bool reclaimable;
    File f = {};
    rgw::fsio::lock_row row = {};
  };
  std::vector<Case> cases = {
    {"nfs4", client(t::NFS4_CLIENT, "", "host"), true},
    {"nlm", client(t::NLM, "host", ""), true},
    {"smb-durable", client(t::SMB, "smb", "durable"), true},
    {"smb", client(t::SMB, "smb", ""), false}
  };
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto hold = [&](const Case& c, bool removal) {
    rgw::sal::RadosFSIOObject o(store, bucket->get_info(),
				rgw_obj_key(c.f.key), c.f.head.oid, c.f.ioc,
				{rados->fsio_incarnation(), 0});
    return o.reclaim_hold(dpp, removal);
  };
  for (auto& c : cases) {
    c.f = file(c.name);
    open_at(c.f, before);
    c.row = grant(c.f, before, false, c.client);
  }
  auto check = [&](std::string_view when, bool keyless_held) {
    for (const auto& c : cases) {
      SCOPED_TRACE(fmt::format("{}, {}", c.name, when));
      EXPECT_EQ(c.reclaimable || keyless_held, held(c.f, c.row));
      for (const bool removal : {false, true}) {
	EXPECT_EQ(c.reclaimable ? -EBUSY : 0, hold(c, removal));
      }
    }
  };
  pass();
  ASSERT_FALSE(window()) << "a window, which declares it dead";
  ASSERT_FALSE(key()->declared_by);
  check("presumed dead", true);
  rados->fsio_predecessors = {gw->inc};
  ASSERT_EQ(0, rgw::fsio::window_succeed(dpp, neo(), *control, gw->inc,
					 rados->fsio_incarnation()));
  ASSERT_TRUE(key()->declared_by);
  past_grace();
  check("declared dead", false);
  EXPECT_EQ(0, rados->fsio_grace_ended(dpp));
  for (const auto& c : cases) {
    EXPECT_FALSE(held(c.f, c.row)) << c.name << " held past the grace";
    EXPECT_EQ(0, hold(c, true)) << c.name;
  }
}

/* T5:  it rearms and lapses again between two passes:  its grace, and the
 * wait for its writes in flight, run from the second lapse */
TEST_F(FSIORadosEnds, ASecondLapseStartsItsGraceAgain)
{
  using namespace std::chrono_literals;
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "3");
  const auto f = file("obj");
  open_at(f, before);
  pass();
  const auto presumed = ceph::mono_clock::now();
  std::this_thread::sleep_for(2s);
  ASSERT_TRUE(rearm({&f}));
  lapse();
  const auto lapsed = ceph::mono_clock::now();
  ASSERT_FALSE(listed());
  std::this_thread::sleep_until(presumed + 3200ms);
  pass();
  const auto since = ceph::mono_clock::now() - lapsed;
  ASSERT_LT(since, 3s) << "too slow to tell the two lapses apart";
  EXPECT_FALSE(window()) << "its reclaim window opened by the clock of its "
			    "first lapse";
  std::this_thread::sleep_for(3200ms);
  pass();
  EXPECT_TRUE(window()) << "no window, its grace over";
}

/* a peer whose pass read its key opens its window only after another has
 * ended it, then dies:  no window is left that no pass finds */
TEST_F(FSIORadosEnds, AWindowOpenedLateIsNotLeft)
{
  const auto f = file("obj");
  open_at(f, before);
  const auto row = grant(f, before);
  const auto read = key();		// by the peer's pass
  ASSERT_TRUE(read);
  past_grace();
  ASSERT_TRUE(window()) << "no reclaim window opened";
  window_passes();
  pass();
  ASSERT_FALSE(held(f, row));
  ASSERT_FALSE(window());
  ASSERT_FALSE(key());
  EXPECT_EQ(-ENOENT, rgw::fsio::window_open(dpp, neo(), *control, gw->inc,
					    *read, dead_peer));
  EXPECT_FALSE(key()) << "a window with no key to find it by";
  /* a late write of its own, landed after:  a pass drops it.  By a handle not
   * seen, since the class still has the last number of the one expired */
  open_at(f, after);
  const auto late = grant(f, after);
  past_grace();
  pass();
  EXPECT_FALSE(held(f, late)) << "a lock no window's end will drop";
}

/* this gateway loses every watch, and rearms (fsio_rearm()) */
class FSIORadosRearm : public FSIORadosEnds {
protected:
  uint64_t self = 0;
  uint32_t rearms = 0;			// its key's count at the start

  void SetUp() override {
    FSIORadosEnds::SetUp();
    self = rados->fsio_incarnation();	// its key the harness's own
    rearms = own().rearms;
  }
  /* as a gateway started again:  a new incarnation for the tests after,
   * this one rearmed, or declared dead */
  void TearDown() override {
    if (rados->fsio_rearming.load()) {
      restart();			// it stopped, as declared dead, or failed
    }
    FSIORadosEnds::TearDown();
    (void)rgw::fsio::incarnation_remove(dpp, neo(), *control, self);
    EXPECT_EQ(0, rados->fsio_incarnation_create(dpp));
  }
  /* a watch of its own, for the tests after */
  void restart() {
    EXPECT_EQ(0, rados->fsio_expire_own(dpp));
    const auto stopped = rados->fsio_watch;	// its stop() may be returning
    auto w = std::make_shared<rgw::fsio::Watch>(neo());
    w->set_on_end([r = rados] { r->fsio_rearm_begin(); });
    ASSERT_EQ(0, w->start(dpp, env->site.get_zone_params().control_pool,
			  g_conf()->rgw_num_control_oids));
    rados->fsio_watch = std::move(w);
    rados->fsio_rearming = false;
  }
  /* declared dead while it was presumed so:  it stops, unlisted, serving
   * nothing, its opens left for a peer to expire and hold */
  void stops_when(fu2::function_view<int()> declare) {
    ASSERT_EQ(0, put("obj", "data"));
    auto fh = open("obj", false);
    ASSERT_TRUE(fh);
    ASSERT_EQ(0, declare());
    rados->fsio_watch->inject_drop();
    ASSERT_TRUE(within(std::chrono::seconds(20),
		       [&] { return own().rearms == rearms + 1; }));
    ASSERT_TRUE(within(std::chrono::seconds(20), [&] {
      bc::flat_set<uint64_t> live;
      EXPECT_EQ(0, rgw::fsio::live_incarnations(
		  dpp, neo(), *control, g_conf()->rgw_num_control_oids, &live));
      return !live.contains(self);
    })) << "still listed";
    EXPECT_TRUE(rados->fsio_rearming.load());
    EXPECT_FALSE(rados->fsio_watch->since_confirmed());
    {
      auto obj = bucket->get_object(rgw_obj_key("obj"));
      auto [r, h] = fsio_open(obj.get(), dpp,
			      rgw::sal::Object::FSIOObject::OPEN_FLAG_NONE);
      EXPECT_EQ(-EAGAIN, r) << "an open served";
    }
    EXPECT_TRUE(records_of(head_of("obj"), self).opens)
      << "its opens expired, their access held by nobody";
    EXPECT_EQ(-ESTALE, fh->close(dpp, 0));
  }
  rgw::fsio::incarnation_record own() {
    rgw::fsio::incarnation_record rec;
    EXPECT_EQ(0, rgw::fsio::incarnation_read(dpp, neo(), *control, self, &rec));
    return rec;
  }
  template <typename F>
  bool within(std::chrono::seconds t, F&& f) {
    const auto until = ceph::mono_clock::now() + t;
    while (!f() && ceph::mono_clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return f();
  }
};

/* its key counts it, and a peer's window decided before it is not opened */
TEST_F(FSIORadosRearm, CountsItsRearmAndServes)
{
  const auto was = own();
  rados->fsio_watch->inject_drop();
  ASSERT_TRUE(rados->fsio_rearming.load());
  ASSERT_TRUE(within(std::chrono::seconds(20),
		     [&] { return !rados->fsio_rearming.load(); }));
  EXPECT_EQ(rearms + 1, own().rearms);
  EXPECT_EQ(-ECANCELED, rgw::fsio::window_open(dpp, neo(), *control, self, was,
					       dead_peer));
  EXPECT_FALSE(own().window) << "a peer's window over a live gateway";
  ASSERT_EQ(0, put("obj", "data"));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh) << "it does not serve";
  EXPECT_EQ(0, fh->close(dpp, 0));
}

/* every watch lost again while it rearms:  the first rearm gives up, the
 * second finishes */
TEST_F(FSIORadosRearm, LapsesAgainWhileItRearms)
{
  rados->fsio_watch->inject_drop();
  ASSERT_TRUE(within(std::chrono::seconds(20), [&] {
    return rados->fsio_watch->since_confirmed().has_value();
  }));
  rados->fsio_watch->inject_drop();
  ASSERT_TRUE(rados->fsio_rearming.load()) << "serving with no watch";
  ASSERT_TRUE(within(std::chrono::seconds(20),
		     [&] { return !rados->fsio_rearming.load(); }));
  EXPECT_TRUE(rados->fsio_watch->since_confirmed());
  EXPECT_LE(rearms + 1, own().rearms);
}

/* by its successor's start */
TEST_F(FSIORadosRearm, StopsWhenEnded)
{
  stops_when([&] {
    return rgw::fsio::window_succeed(dpp, neo(), *control, self, 999);
  });
}

/* by a peer that opens its reclaim window (R-13, DECISIONS 2026-12-29) */
TEST_F(FSIORadosRearm, StopsWhenAPeerOpenedItsWindow)
{
  stops_when([&] {
    return rgw::fsio::window_open(dpp, neo(), *control, self, own(), dead_peer);
  });
}

/* a downgrade whose write fails, unsent, or applied and its reply lost, is
 * tried again from the record, and is never answered as failed:  granted,
 * or -EBUSY, on which its client asks again.  The whole of a write lock
 * given up, and a part of one with more taken beside it (MIXED), which can
 * be refused, its write lock then whole */
TEST_F(FSIORados, AFailedDowngradeIsAskedAgain)
{
  using rgw::sal::Object;
  using rgw::fsio::lock_type;
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  const auto* dpp = env->dpp.get();
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};

  auto owner = [](const char* name, uint64_t open_id) {
    Object::FSIOObject::LockOwner o;
    o.client.owner_type = static_cast<uint32_t>(
      rgw::fsio::lock_owner_type::NFS4_LOCK);
    o.client.client_id = open_id;
    o.client.client_owner = name;
    o.open_id = open_id;
    o.owner = name;
    return o;
  };
  const auto a = owner("a", 1), b = owner("b", 2);
  const auto W = static_cast<uint8_t>(lock_type::WRITE);
  const auto R = static_cast<uint8_t>(lock_type::READ);
  enum Fault { UNSENT, REPLY_LOST, LOST_THEN_DOWN, DOWN, LEASE };
  int n = 0;
  for (const bool mixed : {false, true}) {
    for (const auto fault : {UNSENT, REPLY_LOST, LOST_THEN_DOWN, DOWN, LEASE}) {
      SCOPED_TRACE(fmt::format("mixed {} fault {}", mixed,
			       static_cast<int>(fault)));
      const auto key = fmt::format("downgrade{}", n++);
      ASSERT_EQ(0, put(key, "data"));
      const auto head = head_of(key);
      const auto ioc = ioc_of(head.pool);
      int down = -1;		// writes left before each fails, unsent
      bool lapsed = false;
      rgw::fsio::LockCoordinator* cp = nullptr;
      auto co = std::make_shared<rgw::fsio::LockCoordinator>(
	neo(), env_incarnation(), [](uint64_t) { return true; },
	[&](const DoutPrefixProvider*) {
	  if (down == 0) {
	    cp->inject_write_error = -EIO;
	  } else if (down > 0) {
	    --down;
	  }
	  return lapsed ? -EAGAIN : 0;
	});
      cp = co.get();
      rados->fsio_lock_coordinator = co;
      auto fh = open(key, false);
      ASSERT_TRUE(fh);
      auto lock = [&](const auto& o, uint8_t type,
		      const rgw::fsio::lock_range& r) {
	return fh->lock(dpp, o, type, r, 0, false, {}, nullptr);
      };
      const rgw::fsio::lock_range held{0, 10, false};
      const auto asked = mixed ? rgw::fsio::lock_range{5, 10, false} : held;
      ASSERT_EQ(0, lock(a, W, held));
      switch (fault) {
      case UNSENT:
	co->inject_write_error = -EIO;
	break;
      case REPLY_LOST:
	co->inject_reply_lost = -EIO;
	break;
      case LOST_THEN_DOWN:
	co->inject_reply_lost = -EIO;
	down = 1;
	break;
      case DOWN:
	down = 0;
	break;
      case LEASE:
	lapsed = true;
	break;
      }
      const bool answered = fault == UNSENT || fault == REPLY_LOST;
      EXPECT_EQ(answered ? 0 : -EBUSY, lock(a, R, asked));
      down = -1;
      lapsed = false;
      co->inject_write_error = 0;
      const bool applied = answered || fault == LOST_THEN_DOWN;
      /* what it gave up is another's to read only once applied */
      EXPECT_EQ(applied ? 0 : -EAGAIN, lock(b, R, {5, 5, false}));
      ASSERT_EQ(0, fh->unlock(dpp, b, {0, 0, true}));
      if (mixed && !applied) {
	ASSERT_EQ(0, lock(b, W, {10, 5, false}));
	EXPECT_EQ(-EAGAIN, lock(a, R, asked)) << "refused, asked again";
	EXPECT_EQ(-EAGAIN, lock(b, R, held)) << "its write lock whole";
	ASSERT_EQ(0, fh->unlock(dpp, b, {0, 0, true}));
      }
      EXPECT_EQ(0, lock(a, R, asked)) << "asked again";
      EXPECT_EQ(0, lock(b, R, asked));
      EXPECT_EQ(0u, co->unreleased());
      /* a new lock's failure is answered as it was:  nothing relied on */
      co->inject_write_error = -EIO;
      EXPECT_EQ(-EIO, lock(a, W, {50, 10, false}));
      EXPECT_EQ(0, fh->lock_release(dpp, a.open_id));
      EXPECT_EQ(0, fh->lock_release(dpp, b.open_id));
      EXPECT_EQ(0, fh->close(dpp, 0));
    }
  }
}

/* a release made while the lease is expired, the gateway never presumed
 * dead:  kept, and applied by the re-check once the lease is renewed, so
 * nothing of it stays on the record with nobody left to release it.  An
 * unlock, a close's locks, its share deny, a delegation's return */
TEST_F(FSIORados, AReleaseOutlivesAnExpiredLease)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  const auto* dpp = env->dpp.get();
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};
  Object::FSIOObject::LockClient client;
  client.owner_type = static_cast<uint32_t>(t::NFS4_CLIENT);
  client.client_id = 1;
  client.client_owner = "host";
  Object::FSIOObject::LockOwner lo;
  lo.client = client;
  lo.open_id = 9;
  lo.owner = "lo";
  const auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
  const rgw::fsio::lock_range range{0, 10, false};
  enum Release { UNLOCK, CLOSE, DENY, DELEG };
  for (const auto what : {UNLOCK, CLOSE, DENY, DELEG}) {
    SCOPED_TRACE(static_cast<int>(what));
    const auto key = fmt::format("expired-lease{}", static_cast<int>(what));
    ASSERT_EQ(0, put(key, "data"));
    const auto head = head_of(key);
    const auto ioc = ioc_of(head.pool);
    bool lapsed = false;
    auto co = std::make_shared<rgw::fsio::LockCoordinator>(
      neo(), env_incarnation(), [](uint64_t) { return true; },
      [&lapsed](const DoutPrefixProvider*) { return lapsed ? -EAGAIN : 0; });
    rados->fsio_lock_coordinator = co;
    auto recorded = [&] {
      std::optional<cls_rgw_fsio_lockf> l;
      EXPECT_EQ(0, co->read(dpp, ioc, head.oid, &l));
      return l.has_value();
    };
    auto fh = open(key, false);
    ASSERT_TRUE(fh);
    auto release = [&] {
      switch (what) {
      case UNLOCK:
	return fh->unlock(dpp, lo, range);
      case CLOSE:
	return fh->lock_release(dpp, lo.open_id);
      case DENY:
	return fh->share(dpp, client, lo.open_id, 0, "oo");
      case DELEG:
	return fh->deleg(dpp, client, Object::FSIOObject::DELEG_NONE);
      }
      return -EINVAL;
    };
    switch (what) {
    case UNLOCK:
    case CLOSE:
      ASSERT_EQ(0, fh->lock(dpp, lo, W, range, 0, false, {}, nullptr));
      break;
    case DENY:
      ASSERT_EQ(0, fh->share(dpp, client, lo.open_id,
			     rgw::fsio::lock_deny::WRITE, "oo"));
      break;
    case DELEG:
      ASSERT_EQ(0, fh->deleg(dpp, client, Object::FSIOObject::DELEG_READ));
      break;
    }
    ASSERT_TRUE(recorded());
    lapsed = true;
    EXPECT_EQ(-EBUSY, release());
    EXPECT_EQ(1u, co->unreleased()) << "not kept";
    co->recheck(dpp);
    EXPECT_TRUE(recorded()) << "written under an expired lease";
    lapsed = false;
    co->recheck(dpp);
    EXPECT_EQ(0u, co->unreleased());
    EXPECT_FALSE(recorded()) << "left on the record, nobody to release it";
    EXPECT_EQ(0, fh->close(dpp, 0));
  }
}

/* a release lost, its read of the record failed with its gateway's copy not
 * known:  what it left ends with the gateway's last open there, which no
 * other need repeat */
TEST_F(FSIORados, ALostReleaseEndsWithTheLastOpen)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  const auto* dpp = env->dpp.get();
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    ~Restore() { r->fsio_lock_coordinator = std::move(co); }
  } restore{rados, rados->fsio_lock_coordinator};
  Object::FSIOObject::LockClient client;
  client.owner_type = static_cast<uint32_t>(t::NFS4_CLIENT);
  client.client_id = 1;
  client.client_owner = "host";
  Object::FSIOObject::LockOwner lo;
  lo.client = client;
  lo.open_id = 9;
  lo.owner = "lo";
  const auto W = static_cast<uint8_t>(rgw::fsio::lock_type::WRITE);
  const rgw::fsio::lock_range range{0, 10, false};
  enum Release { UNLOCK, CLOSE, DENY, DELEG };
  for (const auto what : {UNLOCK, CLOSE, DENY, DELEG}) {
    SCOPED_TRACE(static_cast<int>(what));
    const auto key = fmt::format("failed-read{}", static_cast<int>(what));
    ASSERT_EQ(0, put(key, "data"));
    const auto head = head_of(key);
    const auto ioc = ioc_of(head.pool);
    auto co = std::make_shared<rgw::fsio::LockCoordinator>(
      neo(), env_incarnation(), [](uint64_t) { return true; });
    rados->fsio_lock_coordinator = co;
    auto recorded = [&] {
      std::optional<cls_rgw_fsio_lockf> l;
      EXPECT_EQ(0, co->read(dpp, ioc, head.oid, &l));
      return l.has_value();
    };
    auto fh = open(key, false);
    ASSERT_TRUE(fh);
    auto release = [&] {
      switch (what) {
      case UNLOCK:
	return fh->unlock(dpp, lo, range);
      case CLOSE:
	return fh->lock_release(dpp, lo.open_id);
      case DENY:
	return fh->share(dpp, client, lo.open_id, 0, "oo");
      case DELEG:
	return fh->deleg(dpp, client, Object::FSIOObject::DELEG_NONE);
      }
      return -EINVAL;
    };
    switch (what) {
    case UNLOCK:
    case CLOSE:
      ASSERT_EQ(0, fh->lock(dpp, lo, W, range, 0, false, {}, nullptr));
      break;
    case DENY:
      ASSERT_EQ(0, fh->share(dpp, client, lo.open_id,
			     rgw::fsio::lock_deny::WRITE, "oo"));
      break;
    case DELEG:
      ASSERT_EQ(0, fh->deleg(dpp, client, Object::FSIOObject::DELEG_READ));
      break;
    }
    ASSERT_TRUE(recorded());
    /* another's lock, its write failed:  the copy is not known */
    auto other = lo;
    other.client.client_id = 2;
    other.client.client_owner = "other";
    other.open_id = 10;
    other.owner = "other";
    co->inject_write_error = -EIO;
    ASSERT_EQ(-EIO, fh->lock(dpp, other, W, {100, 10, false}, 0, false, {},
			     nullptr));
    co->inject_read_error = -EIO;
    const int r = release();
    EXPECT_EQ(0, co->inject_read_error.load()) << "the release read nothing";
    EXPECT_GT(0, r);
    co->recheck(dpp);
    EXPECT_TRUE(recorded()) << "not lost, as the test needs";
    EXPECT_EQ(0, fh->close(dpp, 0));
    EXPECT_FALSE(recorded()) << "left on the record, nobody to release it";
  }
}

/* §9 (R6), R4 round 15's review H1:  a client's reclaims here of what it
 * held at a dead incarnation, its window open -- a lock, a delegation, an
 * open's deny, the same with its open recorded (its CLIENT_OPEN hint) --
 * each end, whatever becomes of the dead rows:  this
 * gateway's own drop of them failed and kept;  its window ended between
 * the plan and its write;  the write failed unsent, or applied and its
 * reply lost, and the client's retry */
TEST_F(FSIORados, ReclaimsEndWhateverTheDeadRows)
{
  using rgw::sal::Object;
  using t = rgw::fsio::lock_owner_type;
  auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
  auto* rados = store->getRados();
  const auto* dpp = env->dpp.get();
  const uint64_t self = rados->fsio_incarnation();
  /* a second RADOS client is the dead incarnation:  the class takes a
   * call's incarnation only from that client */
  librados::Rados cluster;
  ASSERT_EQ(0, cluster.init_with_context(g_ceph_context));
  ASSERT_EQ(0, cluster.connect());
  auto other = neorados::RADOS::make_with_librados(cluster);
  const uint64_t dead = other.instance_id();
  ASSERT_NE(dead, self);
  auto control = rgw::init_iocontext(
    dpp, neo(), env->site.get_zone_params().control_pool, rgw::create,
    ceph::async::use_blocked);
  /* the harness starts no present protocol:  the control pool and a
   * coordinator of the test's own */
  struct Restore {
    RGWRados* r;
    std::shared_ptr<rgw::fsio::LockCoordinator> co;
    std::optional<neorados::IOContext> control;
    ~Restore() {
      r->fsio_lock_coordinator = std::move(co);
      r->fsio_control_ioc = std::move(control);
    }
  } restore{rados, rados->fsio_lock_coordinator, rados->fsio_control_ioc};
  rados->fsio_control_ioc = control;
  ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, dead,
					  {ceph::real_clock::now(), ""}));
  ASSERT_EQ(0, rgw::fsio::window_open(dpp, neo(), control, dead, {}, self));
  const auto shards = static_cast<uint32_t>(
    g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));

  Object::FSIOObject::LockClient client;
  client.owner_type = static_cast<uint32_t>(t::NFS4_CLIENT);
  client.client_id = 32;		// new since the failover
  client.client_owner = "host";
  Object::FSIOObject::LockOwner lo;
  lo.client = client;
  lo.open_id = 9;
  lo.owner = "lo";
  lo.reclaim = true;
  /* not at 0:  a reclaim's range is compared by its start and length */
  const rgw::fsio::lock_range range{100, 10, false};

  enum Call { LOCK, DELEG, DENY, RECORDED };
  enum Fault { KEPT_DROP, WINDOW_ENDS, UNSENT, REPLY_LOST, REOPENED };
  int n = 0;
  for (const auto call : {LOCK, DELEG, DENY, RECORDED}) {
    for (const auto fault : {KEPT_DROP, WINDOW_ENDS, UNSENT, REPLY_LOST,
			     REOPENED}) {
      if (fault == REOPENED && call != LOCK) {
	continue;
      }
      SCOPED_TRACE(fmt::format("call {} fault {}", static_cast<int>(call),
			       static_cast<int>(fault)));
      const auto key = fmt::format("f{}", n++);
      ASSERT_EQ(0, put(key, "data"));
      const auto head = head_of(key);
      const auto ioc = ioc_of(head.pool);
      /* the dead incarnation's own write of its rows, under an open of its
       * own ((g3)), made once */
      uint64_t seq = 0;
      bool dead_open = false;
      auto as_dead = [&](const cls_rgw_fsio_lockf_delta& d) {
	if (!dead_open) {
	  cls_rgw_fsio_join_op jin;
	  jin.caller = {dead, 1};
	  jin.seq = 1;
	  jin.nonce = 1;
	  jin.counter_seed = 10;
	  jin.marker = bucket->get_marker();
	  neorados::WriteOp jop;
	  jop.exec(neorados::cls::rgw_fsio::join(jin, nullptr));
	  boost::system::error_code jec;
	  other.execute(neorados::Object{head.oid}, ioc, std::move(jop),
			ceph::async::use_blocked[jec]);
	  if (jec) {
	    return ceph::from_error_code(jec);
	  }
	  dead_open = true;
	}
	cls_rgw_fsio_lockf_op in;
	in.incarnation = dead;
	in.seq = ++seq;
	in.delta = d;
	in.marker = bucket->get_marker();
	in.handles = {1};
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::lockf(in, nullptr));
	boost::system::error_code ec;
	other.execute(neorados::Object{head.oid}, ioc, std::move(op),
		      ceph::async::use_blocked[ec]);
	return ceph::from_error_code(ec);
      };
      bool ends = false;		// at the next write, once
      bool down = false;		// each write fails, unsent
      auto co = std::make_shared<rgw::fsio::LockCoordinator>(
	neo(), env_incarnation(), [&](uint64_t inc) { return inc != dead; },
	[&](const DoutPrefixProvider*) {
	  if (std::exchange(ends, false)) {
	    cls_rgw_fsio_lockf_delta d;
	    d.remove_clients = {{dead, 1}};
	    EXPECT_EQ(0, as_dead(d));
	  }
	  if (down) {
	    rados->fsio_lock_coordinator->inject_write_error = -EIO;
	  }
	  return 0;
	});
      rados->fsio_lock_coordinator = co;
      auto table = [&] {
	std::optional<cls_rgw_fsio_lockf> l;
	EXPECT_EQ(0, co->read(dpp, ioc, head.oid, &l));
	return l ? l->table : rgw::fsio::lock_table{};
      };
      /* a deny is reclaimed before its open is made */
      std::unique_ptr<Object::FSIOObject> fh;
      if (call == LOCK || call == DELEG) {
	fh = open(key, false);
	ASSERT_TRUE(fh);
      }
      {
	cls_rgw_fsio_lockf_delta d;
	rgw::fsio::lock_client c;
	c.owner_type = client.owner_type;
	c.incarnation = dead;
	c.client_id = 31;
	c.client_owner = client.client_owner;
	d.add_clients[{dead, 1}] = c;
	if (call == LOCK) {
	  d.add_owners[{dead, 2}] =
	    rgw::fsio::lock_owner{{dead, 1}, 1, 0, "lo", false, false};
	  d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {dead, 2},
				rgw::fsio::lock_type::WRITE, range});
	} else if (call == DELEG) {
	  d.add_delegs.push_back({{dead, 1}, rgw::fsio::lock_deleg::READ});
	} else {
	  d.add_denies.push_back({{dead, 1}, 7, rgw::fsio::lock_deny::READ,
				  "oo"});
	}
	ASSERT_EQ(0, as_dead(d));
      }
      if (call == RECORDED) {
	cls_rgw_fsio_hint_op in;
	in.hint.kind = cls_rgw_fsio_hint_kind::CLIENT_OPEN;
	in.hint.bucket = bucket->get_key();
	in.hint.key = rgw_obj_key(key);
	in.hint.incarnation = dead;
	in.hint.client = client.client_owner;
	in.hint.owner = "oo";
	in.oid = head.oid;
	neorados::WriteOp op;
	op.exec(neorados::cls::rgw_fsio::state_index_add(in));
	boost::system::error_code ec;
	neo().execute(
	  neorados::Object{rgw::fsio::state_index_shard_oid(
	    rgw::fsio::state_index_shard(head.oid, shards))},
	  rados->fsio_state_index_ioc(), std::move(op),
	  ceph::async::use_blocked[ec]);
	ASSERT_FALSE(ec) << ec.message();
      }
      auto reclaim = [&] {
	if (call == LOCK) {
	  return fh->lock(dpp, lo,
			  static_cast<uint8_t>(rgw::fsio::lock_type::WRITE),
			  range, 0, false, {}, nullptr);
	}
	if (call == DELEG) {
	  return fh->deleg(dpp, client, rgw::fsio::lock_deleg::READ);
	}
	boost::container::flat_map<uint64_t, uint64_t> from;
	boost::container::flat_set<uint64_t> recorded;
	bool delegated = false;
	return bucket->fsio()->reclaim_open(dpp, rgw_obj_key(key), client,
					    "oo", false, &from, &recorded,
					    &delegated);
      };
      /* a delegation is granted afresh, and a recorded open found by its
       * hint;  a lock or a deny alone is the client's only while the dead
       * incarnation holds it */
      const int gone = call == DELEG || call == RECORDED ? 0 : -ESRCH;
      switch (fault) {
      case KEPT_DROP:
	co->inject_write_error = -EIO;
	ASSERT_EQ(-EIO, co->update(
	  dpp, ioc, head.oid, bucket->get_marker(),
	  [&](const std::optional<cls_rgw_fsio_lockf>&) {
	    rgw::fsio::LockPlanned p;
	    p.delta.emplace().remove_clients = {{dead, 1}};
	    p.expired = {dead};
	    return p;
	  }, true));
	ASSERT_EQ(1u, co->unreleased());
	EXPECT_EQ(gone, reclaim());
	break;
      case WINDOW_ENDS:
	ends = true;
	EXPECT_EQ(gone, reclaim());
	EXPECT_FALSE(ends) << "no write was made";
	break;
      case UNSENT:
	if (call == LOCK) {
	  for (const auto& part : {rgw::fsio::lock_range{105, 10, false},
				   rgw::fsio::lock_range{95, 10, false},
				   rgw::fsio::lock_range{100, 200, false}}) {
	    EXPECT_EQ(-ESRCH, fh->lock(
			dpp, lo,
			static_cast<uint8_t>(rgw::fsio::lock_type::WRITE), part,
			0, false, {}, nullptr))
	      << "a range the dead gateway holds only part of, at "
	      << part.offset;
	  }
	}
	if (call == LOCK) {
	  /* planned again once, then answered */
	  down = true;
	  EXPECT_EQ(-EIO, reclaim());
	  down = false;
	}
	co->inject_write_error = -EIO;
	EXPECT_EQ(call == LOCK ? 0 : -EIO, reclaim());
	EXPECT_EQ(0u, co->unreleased()) << "a reclaim kept as a release";
	EXPECT_EQ(0, reclaim()) << "the retry, the dead rows still there";
	break;
      case REPLY_LOST:
	co->inject_reply_lost = -EIO;
	EXPECT_EQ(call == LOCK ? 0 : -EIO, reclaim());
	EXPECT_EQ(0u, co->unreleased()) << "a reclaim kept as a release";
	/* a lock already moved is found under its own row here (R4 round
	 * 15, (r1));  a deny alone, removed before its open is made, is
	 * not:  a false loss, never a false grant */
	EXPECT_EQ(call == LOCK ? 0 : gone, reclaim())
	  << "the retry of one that applied";
	if (call == LOCK) {
	  EXPECT_EQ(-ESRCH, fh->lock(
		      dpp, lo, static_cast<uint8_t>(rgw::fsio::lock_type::WRITE),
		      {105, 10, false}, 0, false, {}, nullptr))
	    << "a range it holds only part of";
	  auto another = lo;
	  another.owner = "another";
	  EXPECT_EQ(-ESRCH, fh->lock(
		      dpp, another,
		      static_cast<uint8_t>(rgw::fsio::lock_type::WRITE), range,
		      0, false, {}, nullptr)) << "another owner's";
	}
	break;
      case REOPENED: {
	/* as ganesha does:  a failed LOCK's new lock state is deleted, its
	 * open closed with what it locked, and the client's next try comes
	 * under another */
	co->inject_reply_lost = -EIO;
	int r = reclaim();
	if (r < 0) {
	  EXPECT_EQ(0, fh->lock_release(dpp, lo.open_id));
	  ++lo.open_id;
	  r = reclaim();
	}
	EXPECT_EQ(0, r) << "its lock lost to a reply";
	break;
      }
      }
      EXPECT_EQ(0u, co->unreleased()) << "the kept drop did not land";
      const auto now = table();
      EXPECT_TRUE(std::none_of(
	now.clients.begin(), now.clients.end(),
	[&](const auto& c) { return c.first.incarnation == dead; }))
	<< "a dead row left";
      const bool moved = fault == UNSENT || fault == REPLY_LOST ||
	fault == REOPENED;
      EXPECT_EQ(call == LOCK && moved ? 1u : 0u, now.owners().size());
      EXPECT_EQ(call == DELEG ? 1u : 0u, now.delegs.size());
      EXPECT_TRUE(now.denies.empty());
      if (fh) {
	ASSERT_EQ(0, fh->close(dpp, 0));
      }
      if (call == RECORDED) {
	EXPECT_EQ(0, bucket->fsio()->retire_client_open(
		    dpp, rgw_obj_key(key), client, "oo", {dead}));
      }
    }
  }
  EXPECT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, dead));
}

/* rgw_sal.h:  a handle destroyed while still open is closed, which
 * publishes its write and gives up its open */
TEST_F(FSIORados, DestroyedWhileOpenPublishes)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  cls_rgw_fsio_handle h;
  {
    auto w = open("obj", true);
    ASSERT_TRUE(w);
    h = rados_fsio(w)->handle();
    ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  }
  EXPECT_EQ(destroyed_open + 1, perfcounter->get(l_rgw_fsio_destroyed_open));
  ++destroyed_open;
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]);
  EXPECT_EQ(a.substr(0, 4 * MiB), now.substr(0, 4 * MiB));
  auto rec = records_of(head_of("obj"), h.incarnation);
  EXPECT_FALSE(rec.opens) << "the destroyed handle's open was left";
}

/* a reader reads the published content:  across the head segment's end,
 * across stripes, into several buffers, and short at its end */
TEST_F(FSIORados, ReaderReadsThePublished)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  EXPECT_EQ(a.substr(0, 100), read(fh, 0, 100));
  EXPECT_EQ(a.substr(4 * MiB - 10, 20), read(fh, 4 * MiB - 10, 20));
  EXPECT_EQ(a.substr(5 * MiB, 4 * MiB), read(fh, 5 * MiB, 4 * MiB));
  std::string out;
  ASSERT_EQ(0, read(fh, 3 * MiB + MiB / 2, {MiB, 10, MiB}, &out));
  EXPECT_EQ(a.substr(3 * MiB + MiB / 2, 2 * MiB + 10), out);
  EXPECT_EQ(a.substr(9 * MiB - 10), read(fh, 9 * MiB - 10, 100));
  EXPECT_EQ("", read(fh, 9 * MiB, 10));
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §2.3:  a reader keeps reading the content it opened after an S3 PUT
 * replaces it, the inline head segment from the generation's clone */
TEST_F(FSIORados, ReaderKeepsItsContentAcrossAnOverwrite)
{
  const auto a = pattern(9 * MiB, 1), b = pattern(9 * MiB, 2);
  ASSERT_EQ(0, put("obj", a));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  EXPECT_EQ(a.substr(0, 10), read(fh, 0, 10));
  ASSERT_EQ(0, put("obj", b));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_TRUE(now == b) << "the head does not hold the new content";
  EXPECT_FALSE(rados_fsio(fh)->moved_segment());
  EXPECT_EQ("same", diff(read(fh, 0, 9 * MiB), a, b));
  const auto& moved = rados_fsio(fh)->moved_segment();
  ASSERT_TRUE(moved) << "the head segment was read from the new head";
  EXPECT_NE(std::string::npos, moved->find("~fsio_G")) << *moved;
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* a writer reads its shadow, and a new reader joins it (D4):  a change
 * made in a shadow chunk is seen by both */
TEST_F(FSIORados, WriterAndANewReaderReadTheSession)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  construct(w);
  EXPECT_EQ("same", diff(read(w, 0, 9 * MiB), a, a));
  const auto id = rados_fsio(w)->writing_to();
  const auto chunks = chunks_of("obj");
  ASSERT_GE(chunks.size(), 2u);
  write_raw(clone_of(chunks[1], id), 0, "XYZ");
  EXPECT_EQ("XYZ", read(w, 4 * MiB, 3));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  EXPECT_EQ("XYZ", read(r, 4 * MiB, 3));
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* Z11:  a shadow chunk missing inside the size reads as zeros */
TEST_F(FSIORados, MissingShadowChunkReadsAsZeros)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  construct(w);
  const auto chunks = chunks_of("obj");
  ASSERT_GE(chunks.size(), 2u);
  remove_raw(clone_of(chunks[1], rados_fsio(w)->writing_to()));
  EXPECT_EQ(a.substr(4 * MiB - 5, 5), read(w, 4 * MiB - 5, 5));
  EXPECT_EQ(std::string(MiB, '\0'), read(w, 4 * MiB, MiB));
  EXPECT_EQ(a.substr(8 * MiB, 5), read(w, 8 * MiB, 5));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* a published stripe missing is a fault, not a hole, which its manifest
 * would name */
TEST_F(FSIORados, MissingPublishedStripeFails)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  const auto chunks = chunks_of("obj");
  ASSERT_GE(chunks.size(), 2u);
  remove_raw(chunks[1]);
  std::string out;
  EXPECT_EQ(-EIO, read(fh, 4 * MiB, {10}, &out));
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* the driver's step 4, element 3:  writes (FSIO design §2.7, §3.7) */

/* a write lands in the shadow's chunks, across a chunk boundary and from
 * several buffers, and the writer reads it back;  the published content
 * is unchanged */
TEST_F(FSIORados, WriteWithinTheShadow)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  uint64_t n = 0;
  ASSERT_EQ(0, write(w, 4 * MiB - 2, {"hello"}, &n));
  EXPECT_EQ(5u, n);
  ASSERT_EQ(0, write(w, 6 * MiB, {"ab", "", "cde"}, &n));
  EXPECT_EQ(5u, n);
  auto want = a;
  want.replace(4 * MiB - 2, 5, "hello");
  want.replace(6 * MiB, 5, "abcde");
  EXPECT_EQ("same", diff(read(w, 0, 9 * MiB), want, a));
  const auto id = rados_fsio(w)->writing_to();
  const auto chunks = chunks_of("obj");
  ASSERT_GE(chunks.size(), 2u);
  auto c1 = bytes_of(clone_of(chunks[1], id));
  ASSERT_TRUE(c1);
  EXPECT_EQ("llo", c1->substr(0, 3));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_TRUE(now == a) << "a shadow write reached the published content";
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §3.7:  an append reserves ahead, the run doubling, so it costs a few
 * fsio_extend calls, not one a chunk;  the shadow keeps one run */
TEST_F(FSIORados, AppendReservesAhead)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  for (uint64_t i = 3; i <= 40; ++i) {
    ASSERT_EQ(0, write(w, i * 4 * MiB, {"x"})) << "chunk " << i;
  }
  EXPECT_LE(rados_fsio(w)->extends(), 3u);
  const auto ext = extent_of("obj", rados_fsio(w)->writing_to());
  ASSERT_EQ(1u, ext.size());
  EXPECT_EQ(0u, ext[0].first);
  EXPECT_GE(ext[0].last, 40u);
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* Z11:  a far write adds a run of its own, never the span before it, and
 * the chunks between read as zeros */
TEST_F(FSIORados, FarWriteAddsARun)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const uint64_t far = 1000 * 4 * MiB;
  ASSERT_EQ(0, write(w, far, {"z"}));
  const auto ext = extent_of("obj", rados_fsio(w)->writing_to());
  ASSERT_EQ(2u, ext.size());
  EXPECT_EQ((cls_rgw_fsio_run{0, 2}), ext[0]);
  EXPECT_EQ(1000u, ext[1].first);
  EXPECT_EQ(1015u, ext[1].last);
  EXPECT_EQ("z", read(w, far, 1));
  EXPECT_EQ(std::string(4096, '\0'), read(w, far - 4096, 4096));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §3.7:  a write to a chunk carrying the chunk write fence returns -EIO;
 * another chunk still takes writes */
TEST_F(FSIORados, WriteToAFencedChunkFails)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  construct(w);
  const auto chunks = chunks_of("obj");
  ASSERT_GE(chunks.size(), 3u);
  const auto c1 = clone_of(chunks[1], rados_fsio(w)->writing_to());
  {
    auto ioc = ioc_of(c1.pool);
    ioc.set_key(c1.loc);
    ceph::buffer::list v;
    v.append("finalizer");
    neorados::WriteOp op;
    op.setxattr("user.rgw.fsio.fence", std::move(v));
    neo().execute(neorados::Object{c1.oid}, ioc, std::move(op),
		  ceph::async::use_blocked);
  }
  EXPECT_EQ(-EIO, write(w, 4 * MiB + 10, {"no"}));
  EXPECT_EQ(0, write(w, 8 * MiB + 10, {"yes"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* the recovery core 2.2:  the record, which every writer's barrier
 * updates */

/* two writers' records merge by max, whatever their order */
TEST_F(FSIORados, RecordMergesByMax)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w1 = open("obj", true), w2 = open("obj", true);
  ASSERT_TRUE(w1 && w2);
  construct(w1);
  construct(w2);
  const auto id = rados_fsio(w1)->writing_to();
  ASSERT_EQ(id, rados_fsio(w2)->writing_to());
  ASSERT_EQ(0, write(w1, 20 * MiB - 1, {"a"}));
  ASSERT_EQ(0, write(w2, 12 * MiB - 1, {"b"}));
  ASSERT_EQ(0, w1->commit(dpp, 0));
  EXPECT_EQ(20 * MiB, recorded_size("obj", id));
  ASSERT_EQ(0, w2->commit(dpp, 0));
  EXPECT_EQ(20 * MiB, recorded_size("obj", id));
  ASSERT_EQ(0, w2->close(dpp, 0));
  ASSERT_EQ(0, w1->close(dpp, 0));
}

/* §2.7:  a barrier after another handle's truncate finds the record's
 * count stale;  the writer rebases from the chunk at its high-water mark,
 * so a write the truncate cut is not recorded and one after it is */
TEST_F(FSIORados, AStaleRecordRebasesFromTheChunk)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  auto t = open("obj", true);
  ASSERT_TRUE(w && t);
  construct(w);
  ASSERT_EQ(0, write(w, 10 * MiB, {"x"}));	// chunk 2, [8, 12) MiB
  const auto id = rados_fsio(w)->writing_to();
  /* another handle's ftruncate() to 9.5 MiB:  the record's intent, the
   * cuts, then its count raised (the recovery core 2.3) */
  ASSERT_EQ(0, t->ftruncate(dpp, 9 * MiB + MiB / 2, 0));
  ASSERT_EQ(9 * MiB + MiB / 2, recorded_size("obj", id));
  ASSERT_EQ(0, write(w, 9 * MiB + 3 * MiB / 4, {"y"}));
  ASSERT_EQ(0, w->commit(dpp, 0));
  EXPECT_EQ(9 * MiB + 3 * MiB / 4 + 1, recorded_size("obj", id));
  EXPECT_EQ("", read(w, 10 * MiB, 1));
  ASSERT_EQ(0, t->close(dpp, 0));
  ASSERT_EQ(0, w->close(dpp, 0));
}

/* the driver's step 5:  fstat and ftruncate (FSIO design §2.7, §3.3) */

/* a reader sees its content's size, whatever S3 writes since */
TEST_F(FSIORados, ReaderStatIsTheContent)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  EXPECT_EQ(int64_t(9 * MiB), size_of(r));
  ASSERT_EQ(0, put("obj", pattern(5 * MiB, 2)));
  EXPECT_EQ(int64_t(9 * MiB), size_of(r));
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

/* a writer sees its own writes' end */
TEST_F(FSIORados, WriterStatFollowsItsWrites)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  EXPECT_EQ(int64_t(9 * MiB), size_of(w));
  ASSERT_EQ(0, write(w, 20 * MiB - 1, {"e"}));
  EXPECT_EQ(int64_t(20 * MiB), size_of(w));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §4.5:  concurrent writes on one handle, disjoint, across six chunks:
 * the publish carries every byte, and the size is the highest end */
TEST_F(FSIORados, ConcurrentWritersOnOneHandle)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  constexpr int n = 8;
  constexpr uint64_t span = 3 * MiB;		// 24 MiB:  six chunks
  std::string whole(n * span, '\0');
  std::atomic<int> failures{0};
  std::vector<std::thread> ts;
  for (int i = 0; i < n; ++i) {
    const auto piece = pattern(span, i + 2);
    whole.replace(i * span, span, piece);
    ts.emplace_back([&w, &failures, i, piece] {
      uint64_t done = 0;
      if (write(w, i * span, {piece}, &done) != 0 || done != piece.size()) {
	++failures;
      }
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  EXPECT_EQ(0, failures.load());
  EXPECT_EQ(int64_t(n * span), size_of(w));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ(n * span, now.size());
  EXPECT_TRUE(now == whole) << "a concurrent write was lost";
}

/* §4.5:  concurrent reads on one handle, overlapping, across six chunks */
TEST_F(FSIORados, ConcurrentReadersOnOneHandle)
{
  const auto a = pattern(24 * MiB, 3);
  ASSERT_EQ(0, put("obj", a));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  std::atomic<int> wrong{0};
  std::vector<std::thread> ts;
  for (int i = 0; i < 8; ++i) {
    ts.emplace_back([&r, &a, &wrong, i] {
      const uint64_t ofs = i * (5 * MiB / 2);
      const uint64_t len = std::min<uint64_t>(5 * MiB, a.size() - ofs);
      std::string got;
      if (read(r, ofs, {len}, &got) != 0 || got != a.substr(ofs, len)) {
	++wrong;
      }
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  EXPECT_EQ(0, wrong.load());
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

/* §4.5:  one call over four chunks, the third fenced:  the pieces go out
 * together, and the call returns EIO having written the two before it */
TEST_F(FSIORados, WriteSpanningChunksReportsItsPrefix)
{
  ASSERT_EQ(0, put("obj", pattern(16 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  construct(w);
  const auto third = rados_fsio(w)->shadow_chunk(8 * MiB);
  {
    auto ioc = ioc_of(third.pool);
    if (!third.loc.empty()) {
      ioc.set_key(third.loc);
    }
    ceph::buffer::list bl;
    bl.append("fenced");
    neo().execute(neorados::Object{third.oid}, ioc,
		  neorados::WriteOp{}.setxattr("user.rgw.fsio.fence",
					       std::move(bl)),
		  ceph::async::use_blocked);
  }
  uint64_t done = 0;
  EXPECT_EQ(-EIO, write(w, 0, {pattern(16 * MiB, 5)}, &done));
  EXPECT_EQ(8 * MiB, done) << "not the prefix before the fenced chunk";
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
}

/* §4.5:  concurrent small writes into one chunk coalesce:  the content
 * is exact, in fewer write ops than writes */
TEST_F(FSIORados, ConcurrentSmallWritesCoalesce)
{
  ASSERT_EQ(0, put("obj", pattern(4 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  constexpr int n = 64;
  constexpr uint64_t blk = 4 * 1024;
  std::string whole = pattern(4 * MiB, 1);
  const auto before = rados_fsio(w)->chunk_writes();
  std::atomic<int> failures{0};
  std::vector<std::thread> ts;
  for (int i = 0; i < n; ++i) {
    const auto piece = pattern(blk, i + 10);
    whole.replace(i * 2 * blk, blk, piece);	// every other block, chunk 0
    ts.emplace_back([&w, &failures, i, piece] {
      if (write(w, i * 2 * blk, {piece}) != 0) {
	++failures;
      }
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  EXPECT_EQ(0, failures.load());
  const auto ops = rados_fsio(w)->chunk_writes() - before;
  EXPECT_LT(ops, uint64_t(n)) << "no write was coalesced";
  std::cout << "[          ] " << n << " writes in " << ops << " ops" << std::endl;
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_TRUE(now == whole) << "a coalesced write was lost or misplaced";
}

/* §4.5:  overlapping concurrent writes, coalesced or not, each land whole:
 * the block ends as one writer's, never a mix */
TEST_F(FSIORados, OverlappingConcurrentWritesAreWhole)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  constexpr uint64_t blk = 4 * 1024;
  std::vector<std::thread> ts;
  for (int i = 0; i < 8; ++i) {
    ts.emplace_back([&w, i] {
      (void) write(w, 0, {std::string(blk, char('A' + i))});
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  const auto got = read(w, 0, blk);
  ASSERT_EQ(blk, got.size());
  EXPECT_EQ(std::string(blk, got[0]), got) << "a mix of writers";
  EXPECT_TRUE(got[0] >= 'A' && got[0] < 'A' + 8);
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
}

/* §4.5:  concurrent writes that all need one new run make one fsio_extend */
TEST_F(FSIORados, ConcurrentWritersExtendOncePerRun)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto before = rados_fsio(w)->extends();
  std::vector<std::thread> ts;
  std::atomic<int> failures{0};
  for (int i = 0; i < 8; ++i) {
    ts.emplace_back([&w, &failures, i] {
      const auto piece = pattern(64 * 1024, i);
      if (write(w, 400 * MiB + i * 64 * 1024, {piece}) != 0) {	// chunk 100
	++failures;
      }
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  EXPECT_EQ(0, failures.load());
  EXPECT_EQ(before + 1, rados_fsio(w)->extends());
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
}

/* §3.3, the recovery core 2.3:  a truncate down cuts the end's chunk and
 * empties every reserved chunk past it, never removing one, then sets the
 * record's size exactly at a new truncate count;  the published content
 * is unchanged.  The publish removes the emptied chunks, which its
 * manifest does not name */
TEST_F(FSIORados, TruncateDownEmptiesChunksPastTheEnd)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  auto* hdl = rados_fsio(w);
  ASSERT_EQ(0, write(w, 20 * MiB - 1, {"e"}));	// chunk 4
  const auto c1 = hdl->shadow_chunk(4 * MiB), c2 = hdl->shadow_chunk(8 * MiB),
	     c4 = hdl->shadow_chunk(16 * MiB);
  ASSERT_TRUE(bytes_of(c4));
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 5 * MiB, 0));
  auto b1 = bytes_of(c1);
  ASSERT_TRUE(b1);
  EXPECT_EQ(MiB, b1->size());
  for (const auto& c : {c2, c4}) {
    auto b = bytes_of(c);
    EXPECT_TRUE(b && b->empty()) << c.oid << " not emptied, or removed";
  }
  const auto id = hdl->writing_to();
  EXPECT_EQ(5 * MiB, recorded_size("obj", id));
  EXPECT_EQ(1u, recorded_tc("obj", id));
  EXPECT_EQ(int64_t(5 * MiB), size_of(w));
  EXPECT_EQ(MiB, read(w, 4 * MiB, 2 * MiB).size());
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_TRUE(now == a);
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  EXPECT_FALSE(bytes_of(c2)) << "an emptied chunk outlived the publish";
  EXPECT_FALSE(bytes_of(c4)) << "an emptied chunk outlived the publish";
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ(5 * MiB, now.size());
}

/* the recovery core 2.3 [P10]:  a truncate's cut that arrives again, late,
 * after data was written past the end since, cuts nothing:  each chunk
 * keeps the number of the last truncate that cut it */
TEST_F(FSIORados, ALateCutCutsNothingWrittenSince)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  auto* hdl = rados_fsio(w);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 5 * MiB, 0));
  ASSERT_EQ(0, write(w, 8 * MiB, {"late"}));
  const auto c2 = hdl->shadow_chunk(8 * MiB);
  {
    auto ioc = ioc_of(c2.pool);
    ioc.set_key(c2.loc);
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::cut(cls_rgw_fsio_cut_op{1, 0}));
    neo().execute(neorados::Object{c2.oid}, ioc, std::move(op),
		  ceph::async::use_blocked);
  }
  EXPECT_EQ("late", bytes_of(c2).value_or(""));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §2.7:  a truncate up makes the new end's chunk, the rest reading as
 * zeros */
TEST_F(FSIORados, TruncateUpExtendsTheEndChunk)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  auto* hdl = rados_fsio(w);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 30 * MiB, 0));
  auto end = bytes_of(hdl->shadow_chunk(30 * MiB - 1));
  ASSERT_TRUE(end) << "the new end's chunk was not made";
  EXPECT_EQ(30 * MiB - 28 * MiB, end->size());
  EXPECT_EQ(int64_t(30 * MiB), size_of(w));
  EXPECT_EQ(30 * MiB, recorded_size("obj", hdl->writing_to()));
  EXPECT_EQ(std::string(4096, '\0'), read(w, 25 * MiB, 4096));
  EXPECT_EQ(std::string(10, '\0'), read(w, 30 * MiB - 10, 100));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* the head clone carries the attributes and the pseudo-manifest:  a
 * truncate to zero empties it and never removes it;  nor any other chunk
 * (the recovery core 2.3) */
TEST_F(FSIORados, TruncateToZeroKeepsTheHeadClone)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  auto* hdl = rados_fsio(w);
  construct(w);
  const auto c0 = hdl->shadow_chunk(0), c1 = hdl->shadow_chunk(4 * MiB);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 0, 0));
  auto b0 = bytes_of(c0);
  ASSERT_TRUE(b0) << "the head clone was removed";
  EXPECT_EQ(0u, b0->size());
  ceph::buffer::list pm;
  boost::system::error_code ec;
  neo().execute(neorados::Object{c0.oid}, [&] {
		  auto x = ioc_of(c0.pool); x.set_key(c0.loc); return x; }(),
		neorados::ReadOp{}.get_xattr("user.rgw.fsio.pm", &pm), nullptr,
		ceph::async::use_blocked[ec]);
  EXPECT_FALSE(ec) << "the head clone lost its pseudo-manifest";
  auto b1 = bytes_of(c1);
  EXPECT_TRUE(b1 && b1->empty()) << "chunk 1 not emptied, or removed";
  EXPECT_EQ(0, size_of(w));
  EXPECT_EQ("", read(w, 0, 10));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* Z16:  each chunk step carries the chunk write fence's check */
TEST_F(FSIORados, TruncateOfAFencedChunkFails)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  construct(w);
  const auto c2 = rados_fsio(w)->shadow_chunk(8 * MiB);
  {
    auto ioc = ioc_of(c2.pool);
    ioc.set_key(c2.loc);
    ceph::buffer::list v;
    v.append("finalizer");
    neorados::WriteOp op;
    op.setxattr("user.rgw.fsio.fence", std::move(v));
    neo().execute(neorados::Object{c2.oid}, ioc, std::move(op),
		  ceph::async::use_blocked);
  }
  EXPECT_EQ(-EIO, w->ftruncate(env->dpp.get(), 5 * MiB, 0));
  EXPECT_EQ(9 * MiB - 8 * MiB, bytes_of(c2).value_or("").size())
    << "a fenced chunk was cut";
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §3.3:  a truncate whose head call is applied but its reply lost (sent
 * twice, the second reply kept) applies once:  the record's count moves
 * once, and a write after the truncate is shown by fstat and recorded at
 * the next barrier */
TEST_F(FSIORados, TruncateHeardTwiceRebases)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  auto* hdl = rados_fsio(w);
  construct(w);
  const auto id = hdl->writing_to();
  hdl->send_sequenced_twice(true);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 5 * MiB, 0));
  hdl->send_sequenced_twice(false);
  EXPECT_EQ(1u, recorded_tc("obj", id)) << "the truncate applied twice";
  ASSERT_EQ(0, write(w, 6 * MiB, {"z"}));
  EXPECT_EQ(int64_t(6 * MiB + 1), size_of(w));
  ASSERT_EQ(0, w->commit(env->dpp.get(), 0));
  EXPECT_EQ(6 * MiB + 1, recorded_size("obj", id));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* the driver's step 6:  manifest-form GC entries (FSIO design §8).  The
 * in-process store reads the zonegroup once, so the tests stand in for
 * the gc-manifest feature's answer (gc_manifest_override());  both forms
 * and the switch between them run in one bring-up */
class FSIORadosGC : public FSIORados {
protected:
  RGWRados* rados() {
    return static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  }
  int64_t min_wait = 0;		// rgw_gc_obj_min_wait is an int option
  void SetUp() override {
    FSIORados::SetUp();
    min_wait = g_conf().get_val<int64_t>("rgw_gc_obj_min_wait");
    g_conf().set_val_or_die("rgw_gc_obj_min_wait", "0");
  }
  void TearDown() override {
    rados()->gc_manifest_override(std::nullopt);
    g_conf().set_val_or_die("rgw_gc_obj_min_wait", std::to_string(min_wait));
    FSIORados::TearDown();
  }
  /* a GC pass over every shard, expired or not;  GC's own log (each
   * shard, what it listed and removed) needs CEPH_ARGS="--debug-rgw=20
   * --log-to-stderr=true" at startup */
  int gc_pass() {
    return rados()->process_gc(false, null_yield);
  }
  /* every GC entry carrying tag, in every shard */
  std::vector<cls_rgw_gc_obj_info> gc_entries(const std::string& tag) {
    std::vector<cls_rgw_gc_obj_info> v;
    int index = 0;
    std::string marker;
    bool truncated = false, processing_queue = false;
    do {
      std::list<cls_rgw_gc_obj_info> result;
      EXPECT_EQ(0, rados()->list_gc_objs(index, marker, 1000, false, result,
					 truncated, processing_queue));
      for (auto& i : result) {
	if (i.tag == tag) {
	  v.push_back(std::move(i));
	}
      }
    } while (truncated);
    return v;
  }
  /* the head's manifest, its rgw_obj, and the tag its tail is collected by */
  struct Head {
    ceph::buffer::list manifest;
    rgw_obj obj;
    std::string tag;
  };
  Head head_info(const std::string& key) {
    Head hd;
    const auto raw = head_of(key);
    ceph::buffer::list idt, tailt;
    neorados::ReadOp op;
    op.get_xattr(RGW_ATTR_MANIFEST, &hd.manifest, nullptr);
    op.get_xattr(RGW_ATTR_ID_TAG, &idt, nullptr);
    op.get_xattr(RGW_ATTR_TAIL_TAG, &tailt, nullptr);
    neo().execute(neorados::Object{raw.oid}, ioc_of(raw.pool), std::move(op),
		  nullptr, ceph::async::use_blocked);
    hd.obj = rgw_obj(bucket->get_key(), rgw_obj_key(key));
    hd.tag = (tailt.length() ? tailt : idt).to_str();
    return hd;
  }
  std::vector<rgw_raw_obj> tail_of(const std::string& key) {
    auto c = chunks_of(key);
    return {c.begin() + 1, c.end()};
  }
  /* every object named by any GC entry, expanded as the worker expands,
   * with its pool and locator */
  std::map<std::string, rgw_raw_obj> gc_objects() {
    std::map<std::string, rgw_raw_obj> v;
    int index = 0;
    std::string marker;
    bool truncated = false, processing_queue = false;
    do {
      std::list<cls_rgw_gc_obj_info> result;
      EXPECT_EQ(0, rados()->list_gc_objs(index, marker, 1000, false, result,
					 truncated, processing_queue));
      for (const auto& e : result) {
	for (const auto& o : e.chain.objs) {
	  v[o.key.name] = rgw_raw_obj{rgw_pool(o.pool), o.key.name, o.loc};
	}
	if (e.is_manifest()) {
	  rados()->expand_gc_entry(env->dpp.get(), e,
				   [&v] (const rgw_raw_obj& o) {
				     v[o.oid] = o; return 0; });
	}
      }
    } while (truncated);
    return v;
  }
  /* §3.4:  a reader on A, an S3 PUT of B, the reader's close */
  void reader_drains_deferred(bool on) {
    rados()->gc_manifest_override(on);
    ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
    const auto ha = head_info("obj");
    const auto old_tail = tail_of("obj");
    auto r = open("obj", false);
    ASSERT_TRUE(r);
    ASSERT_EQ(0, put("obj", pattern(9 * MiB, 2)));
    const auto new_tail = tail_of("obj");
    EXPECT_EQ(10u, read(r, 0, 10).size());	// reads through the leaf clone
    const auto leaf = rados_fsio(r)->moved_segment();
    ASSERT_TRUE(leaf);
    ASSERT_EQ(0, r->close(env->dpp.get(), 0));
    rgw_raw_obj l = head_of("obj");
    l.loc = l.oid;
    l.oid = *leaf;
    EXPECT_FALSE(bytes_of(l)) << "the leaf clone was not removed";
    auto rec = records_of(head_of("obj"), 0);
    EXPECT_FALSE(rec.hdr) << "the header was not forgotten";
    auto es = gc_entries(ha.tag);
    ASSERT_FALSE(es.empty()) << "the replaced tail was not sent to GC";
    for (const auto& e : es) {
      EXPECT_EQ(on, e.is_manifest());
    }
    ASSERT_EQ(0, gc_pass());
    for (const auto& o : old_tail) {
      EXPECT_FALSE(bytes_of(o)) << o.oid;
    }
    for (const auto& o : new_tail) {
      EXPECT_TRUE(bytes_of(o)) << o.oid;
    }
  }
  /* §3.4, W15:  a published stripe removed, so construction's clone of
   * it fails:  at the writer's first data write (§4.1), which fails;  the
   * open itself binds, and builds nothing */
  void construction_abandons(bool on) {
    rados()->gc_manifest_override(on);
    ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
    const auto chunks = chunks_of("obj");
    ASSERT_EQ(3u, chunks.size());
    remove_raw(chunks[2]);
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(), rgw::sal::Object::FSIOObject::OPEN_FLAG_WRITE);
    ASSERT_EQ(0, r);
    ASSERT_TRUE(fh);
    EXPECT_EQ(-EAGAIN, write(fh, 0, {"x"}));
    ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
    auto rec = records_of(head_of("obj"), 0);
    if (rec.hdr) {
      EXPECT_FALSE(rec.hdr->cur_shadow) << "the shadow was not abandoned";
      for (const auto& e : rec.hdr->chunk_sets) {
	EXPECT_FALSE(e.is_shadow()) << e.id.to_str();
      }
    }
    std::vector<rgw_raw_obj> clones;
    size_t made = 0;
    for (const auto& [name, raw] : gc_objects()) {
      if (name.find(bucket->get_marker() + "~fsio_") == 0) {
	clones.push_back(raw);
	made += bytes_of(raw).has_value();
      }
    }
    ASSERT_FALSE(clones.empty()) << "the shadow's clones were not sent to GC";
    EXPECT_GE(made, 1u) << "no clone existed to collect";
    ASSERT_EQ(0, gc_pass());
    for (const auto& c : clones) {
      EXPECT_FALSE(bytes_of(c)) << c.oid;
    }
  }
  int remove(const std::string& key) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto del = obj->get_delete_op();
    del->params.bucket_owner = bucket->get_owner();
    /* as S3's DELETE:  a versioned bucket's is a delete marker */
    del->params.versioning_status = bucket->get_info().versioning_status();
    return del->delete_obj(env->dpp.get(), null_yield, 0);
  }

  /* the overwrite or DELETE of a two-stripe object, and its old tail's
   * GC entries in the form the feature picks */
  void old_tail_collected(bool on, bool overwrite) {
    rados()->gc_manifest_override(on);
    ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
    const auto hd = head_info("obj");
    const auto old_tail = tail_of("obj");
    ASSERT_EQ(2u, old_tail.size());
    std::vector<rgw_raw_obj> new_tail;
    if (overwrite) {
      ASSERT_EQ(0, put("obj", pattern(9 * MiB, 2)));
      new_tail = tail_of("obj");
    } else {
      ASSERT_EQ(0, remove("obj"));
    }
    auto es = gc_entries(hd.tag);
    ASSERT_FALSE(es.empty()) << "the old tail was not sent to GC";
    if (on) {
      ASSERT_EQ(1u, es.size());
      EXPECT_TRUE(es[0].is_manifest());
      EXPECT_TRUE(es[0].chain.objs.empty());
    } else {
      size_t objs = 0;
      for (const auto& e : es) {
        EXPECT_FALSE(e.is_manifest());
        objs += e.chain.objs.size();
      }
      EXPECT_EQ(old_tail.size(), objs);
    }
    ASSERT_EQ(0, gc_pass());
    for (const auto& o : old_tail) {
      EXPECT_FALSE(bytes_of(o)) << o.oid;
    }
    for (const auto& o : new_tail) {
      EXPECT_TRUE(bytes_of(o)) << "the new tail was collected:  " << o.oid;
    }
    EXPECT_TRUE(gc_entries(hd.tag).empty());
  }
};


/* with the feature off, the objects a manifest names go to GC as today's
 * expanded chains, and GC deletes them */
TEST_F(FSIORadosGC, ExpandedWhenTheFeatureIsOff)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  const auto hd = head_info("obj");
  const auto tail = tail_of("obj");
  ASSERT_EQ(2u, tail.size());
  rados()->gc_manifest_override(false);
  ASSERT_EQ(0, rados()->send_manifest_to_gc(env->dpp.get(), hd.manifest,
					    hd.obj, std::nullopt, hd.tag,
					    null_yield));
  auto es = gc_entries(hd.tag);
  ASSERT_FALSE(es.empty());
  size_t objs = 0;
  for (const auto& e : es) {
    EXPECT_FALSE(e.is_manifest());
    objs += e.chain.objs.size();
  }
  EXPECT_EQ(tail.size(), objs);
  ASSERT_EQ(0, gc_pass());
  for (const auto& t : tail) {
    EXPECT_FALSE(bytes_of(t)) << t.oid;
  }
  EXPECT_TRUE(gc_entries(hd.tag).empty());
}

/* with the feature on, a discarded shadow's collection queues one
 * manifest-form entry, tagged with its id;  GC expands it while it
 * deletes:  the shadow's chunks over its extent, past the manifest's end
 * too, and its shadow head, the published content untouched */
TEST_F(FSIORadosGC, ManifestEntryWhenTheFeatureIsOn)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  auto* hdl = rados_fsio(w);
  ASSERT_EQ(0, write(w, 1000 * 4 * MiB, {"f"}));
  const auto id = hdl->writing_to();
  const std::vector<rgw_raw_obj> shadow{
    hdl->shadow_chunk(0), hdl->shadow_chunk(4 * MiB),
    hdl->shadow_chunk(8 * MiB), hdl->shadow_chunk(1000 * 4 * MiB)};
  for (const auto& c : shadow) {
    ASSERT_TRUE(bytes_of(c)) << c.oid;
  }
  rados()->gc_manifest_override(true);
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
  const std::string tag = id.to_str();
  auto es = gc_entries(tag);
  ASSERT_EQ(1u, es.size());
  EXPECT_TRUE(es[0].is_manifest());
  EXPECT_TRUE(es[0].chain.objs.empty());
  ASSERT_EQ(0, gc_pass());
  for (const auto& c : shadow) {
    EXPECT_FALSE(bytes_of(c)) << c.oid;
  }
  for (const auto& t : tail_of("obj")) {
    EXPECT_TRUE(bytes_of(t)) << "a published stripe was collected:  " << t.oid;
  }
  EXPECT_TRUE(gc_entries(tag).empty());
}

/* §8:  what a manifest-form entry gains:  a 1 TiB object's tail is one
 * small entry, where today's form lists every stripe.  Measured on the
 * encoding and the expansion, not sent:  collecting 262,143 absent
 * stripes would hold the GC queue for every later test */
TEST_F(FSIORadosGC, LargeManifestEntryStaysSmall)
{
  ASSERT_EQ(0, put("obj", pattern(1 * MiB, 1)));
  const auto hd = head_info("obj");
  RGWObjManifest m;
  RGWObjManifest::generator gen;
  const uint64_t size = uint64_t(1) << 40;
  m.set_trivial_rule(4 * MiB, 4 * MiB);
  ASSERT_EQ(0, gen.create_begin(g_ceph_context, &m,
				bucket->get_info().placement_rule, nullptr,
				bucket->get_key(), hd.obj));
  for (uint64_t ofs = 0; ofs < size; ) {
    ofs = std::min(ofs + gen.cur_stripe_max_size(), size);
    gen.create_next(ofs);
  }
  cls_rgw_gc_obj_info info;
  info.tag = "large";
  encode(m, info.manifest);
  encode(hd.obj, info.head);
  ceph::buffer::list bl;
  encode(info, bl);
  EXPECT_LT(bl.length(), 4096u);
  uint64_t n = 0;
  ASSERT_EQ(0, rados()->expand_gc_entry(env->dpp.get(), info,
					[&n] (const rgw_raw_obj&) {
					  ++n; return 0; }));
  EXPECT_EQ(size / (4 * MiB) - 1, n);
}

/* §8:  with the feature off, no version 2 entry is ever written:  an
 * older OSD would fail to list it */
TEST_F(FSIORadosGC, NoVersion2WhileOff)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  construct(w);
  const auto id = rados_fsio(w)->writing_to();
  rados()->gc_manifest_override(false);
  /* a discarded shadow's collection */
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
  auto es = gc_entries(id.to_str());
  ASSERT_FALSE(es.empty());
  for (const auto& e : es) {
    EXPECT_FALSE(e.is_manifest());
    ceph::buffer::list bl;
    encode(e, bl);
    EXPECT_EQ(1, bl[0]) << "encoded as version " << int(bl[0]);
  }
  ASSERT_EQ(0, gc_pass());
}

/* entries of both forms queued across the feature's enabling, all
 * collected by one pass */
TEST_F(FSIORadosGC, BothFormsAcrossEnabling)
{
  ASSERT_EQ(0, put("a", pattern(9 * MiB, 1)));
  ASSERT_EQ(0, put("b", pattern(9 * MiB, 2)));
  const auto ha = head_info("a"), hb = head_info("b");
  const auto ta = tail_of("a"), tb = tail_of("b");
  rados()->gc_manifest_override(false);
  ASSERT_EQ(0, rados()->send_manifest_to_gc(env->dpp.get(), ha.manifest,
					    ha.obj, std::nullopt, ha.tag,
					    null_yield));
  rados()->gc_manifest_override(true);
  ASSERT_EQ(0, rados()->send_manifest_to_gc(env->dpp.get(), hb.manifest,
					    hb.obj, std::nullopt, hb.tag,
					    null_yield));
  ASSERT_FALSE(gc_entries(ha.tag).at(0).is_manifest());
  ASSERT_TRUE(gc_entries(hb.tag).at(0).is_manifest());
  ASSERT_EQ(0, gc_pass());
  for (const auto& t : ta) {
    EXPECT_FALSE(bytes_of(t)) << t.oid;
  }
  for (const auto& t : tb) {
    EXPECT_FALSE(bytes_of(t)) << t.oid;
  }
  EXPECT_TRUE(gc_entries(ha.tag).empty());
  EXPECT_TRUE(gc_entries(hb.tag).empty());
}

/* RGW's own overwrite and DELETE send the replaced tail through the same
 * path:  one manifest-form entry with the feature on, today's expanded
 * chains with it off;  a GC pass collects the old tail and leaves the new */
TEST_F(FSIORadosGC, OverwriteSendsOneManifestEntry)
{
  old_tail_collected(true, true);
}

TEST_F(FSIORadosGC, OverwriteExpandsWhileOff)
{
  old_tail_collected(false, true);
}

TEST_F(FSIORadosGC, DeleteSendsOneManifestEntry)
{
  old_tail_collected(true, false);
}

TEST_F(FSIORadosGC, DeleteExpandsWhileOff)
{
  old_tail_collected(false, false);
}

/* the driver's step 7:  the close (FSIO design §3.4) */

/* §3.4:  the last reader of a generation an S3 PUT replaced drains it:
 * its tail to GC in the feature's form, its leaf clone removed, its
 * chunk-set entry forgotten */
TEST_F(FSIORadosGC, ReaderCloseDrainsADeferredGeneration)
{
  reader_drains_deferred(true);
}

TEST_F(FSIORadosGC, ReaderCloseDrainsADeferredGenerationWhileOff)
{
  reader_drains_deferred(false);
}

/* §3.4, W15:  a construction that fails abandons its shadow:  its clones
 * to GC, the shadow gone from the head, the open EAGAIN */
TEST_F(FSIORadosGC, ConstructionThatFailsAbandons)
{
  construction_abandons(true);
}

TEST_F(FSIORadosGC, ConstructionThatFailsAbandonsWhileOff)
{
  construction_abandons(false);
}

/* §2.5:  the last reader of a version rewritten in place drains its
 * instance count:  the deferred content to GC, its sibling removed, the
 * count forgotten */
class FSIORadosGCVersioned : public FSIORadosGC {
protected:
  void SetUp() override {
    FSIORadosGC::SetUp();
    set_versioning(BUCKET_VERSIONED);
  }
  void count_drains(bool on) {
    rados()->gc_manifest_override(on);
    std::string inst;
    ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &inst));
    const auto ih = instance_of("obj", inst);
    const auto old_chunks = chunks_of("obj", inst);
    auto r = open("obj", false);
    ASSERT_TRUE(r);
    ASSERT_EQ(0, rados()->rewrite_obj(bucket->get_info(),
				      rgw_obj(bucket->get_key(),
					      rgw_obj_key("obj", inst)),
				      env->dpp.get(), null_yield));
    auto oc = ocnt_of(ih);
    ASSERT_TRUE(oc);
    ASSERT_EQ(1u, oc->deferred.size());
    const auto rec = oc->deferred[0];
    rgw_raw_obj sib = ih;
    sib.oid = cls_rgw_fsio_clone_name(bucket->get_marker(), 'G', rec.clone,
				      ih.oid);
    sib.loc = ih.oid;
    ASSERT_TRUE(bytes_of(sib));
    const auto new_chunks = chunks_of("obj", inst);
    ASSERT_EQ(0, r->close(env->dpp.get(), 0));
    EXPECT_FALSE(ocnt_of(ih)) << "the instance count was not forgotten";
    EXPECT_FALSE(bytes_of(sib)) << "the sibling was not removed";
    auto es = gc_entries(rec.gc_tag);
    ASSERT_FALSE(es.empty()) << "the deferred content was not sent to GC";
    for (const auto& e : es) {
      EXPECT_EQ(on, e.is_manifest());
    }
    ASSERT_EQ(0, gc_pass());
    for (size_t i = 1; i < old_chunks.size(); ++i) {
      EXPECT_FALSE(bytes_of(old_chunks[i])) << old_chunks[i].oid;
    }
    for (size_t i = 1; i < new_chunks.size(); ++i) {
      EXPECT_TRUE(bytes_of(new_chunks[i])) << new_chunks[i].oid;
    }
  }
};

TEST_F(FSIORadosGCVersioned, VersionedReaderCloseDrainsTheRewrittenContent)
{
  count_drains(true);
}

TEST_F(FSIORadosGCVersioned, VersionedReaderCloseDrainsWhileOff)
{
  count_drains(false);
}

/* §2.5, W7:  a reader of a session, which the publish counted on the version its
 * content became;  S3 rewrites or deletes that version, and the reader, the last
 * there, closes:  what it read goes to GC */
TEST_F(FSIORadosGCVersioned, AReaderOfAPublishedSessionDrainsItsVersion)
{
  const auto* dpp = env->dpp.get();
  for (const bool rewritten : {true, false}) {
    const std::string key = rewritten ? "session-rewritten" : "session-deleted";
    SCOPED_TRACE(key);
    ASSERT_EQ(0, put(key, pattern(9 * MiB, 1)));
    auto r = open(key, false);
    ASSERT_TRUE(r);
    ASSERT_EQ(0, r->begin_write(dpp, 0));
    ASSERT_EQ(0, write(r, 4 * MiB, {"Z"}));	// its reader follows
    auto w = open(key, true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 0, {"Y"}));
    ASSERT_EQ(0, r->end_write(dpp, 0));	// the session's reader now
    ASSERT_EQ(0, w->close(dpp, 0));	// the last writer's:  published
    const auto inst = olh_instance(key);
    const auto ih = instance_of(key, inst);
    auto oc = ocnt_of(ih);
    ASSERT_TRUE(oc);
    ASSERT_EQ(1u, oc->holders.size()) << "the publish counts the reader";
    if (rewritten) {
      ASSERT_EQ(0, rados()->rewrite_obj(
		  bucket->get_info(),
		  rgw_obj(bucket->get_key(), rgw_obj_key(key, inst)), dpp,
		  null_yield));
    } else {
      auto obj = bucket->get_object(rgw_obj_key(key, inst));
      auto d = obj->get_delete_op();
      ASSERT_EQ(0, d->delete_obj(dpp, null_yield, 0));
    }
    oc = ocnt_of(ih);
    ASSERT_TRUE(oc);
    ASSERT_EQ(1u, oc->deferred.size());
    const auto tag = oc->deferred[0].gc_tag;
    ASSERT_EQ(0, r->close(dpp, 0));
    EXPECT_FALSE(ocnt_of(ih)) << "the count left";
    EXPECT_FALSE(gc_entries(tag).empty()) << "what it read not sent to GC";
  }
}

/* recovery core 1.2 (DECISIONS 2026-12-30):  a reader's place in a version's open
 * count that a gateway sent, landed after its window ended and its key went, does
 * not keep the version's content:  whoever leaves content there looks at the
 * readers' gateways, an S3 delete or rewrite by the expirer's thread, a live
 * reader that closes last by its close.  The place of one not declared dead
 * stays */
TEST_F(FSIORadosGCVersioned, ADeadGatewaysReaderKeepsNoContent)
{
  const auto* dpp = env->dpp.get();
  ASSERT_TRUE(rados()->fsio_control_ioc);
  const auto& control = *rados()->fsio_control_ioc;
  OtherGateway gw{*bucket};
  struct Restore {
    const neorados::IOContext& control;
    neorados::RADOS& n;
    uint64_t inc;
    ~Restore() {
      (void)rgw::fsio::incarnation_remove(env->dpp.get(), n, control, inc);
    }
  } restore{control, neo(), gw.inc};
  enum { DELETED, REWRITTEN, CLOSED, NOT_DEAD };
  for (const auto how : {DELETED, REWRITTEN, CLOSED, NOT_DEAD}) {
    const auto key = fmt::format("left{}", static_cast<int>(how));
    SCOPED_TRACE(key);
    std::string inst;
    ASSERT_EQ(0, put(key, pattern(9 * MiB, 1), &inst));
    const rgw_obj version(bucket->get_key(), rgw_obj_key(key, inst));
    const auto ih = instance_of(key, inst);
    const auto old_chunks = chunks_of(key, inst);
    auto late = [&] {
      cls_rgw_fsio_ocnt_op in;
      in.holder = {gw.inc, 5};
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::ocnt_add(in, nullptr));
      ASSERT_EQ(0, gw.run(std::move(op), ih.oid, ioc_of(ih.pool)));
    };
    if (how == NOT_DEAD) {
      ASSERT_EQ(0, rgw::fsio::incarnation_add(dpp, neo(), control, gw.inc,
					      gw.record()));
    }
    std::unique_ptr<rgw::sal::Object::FSIOObject> r;
    if (how == CLOSED) {
      r = open(key, false);
      ASSERT_TRUE(r);
    } else {
      ASSERT_NO_FATAL_FAILURE(late());
    }
    if (how == REWRITTEN || how == CLOSED) {
      ASSERT_EQ(0, rados()->rewrite_obj(bucket->get_info(), version, dpp,
					null_yield));
    } else {
      auto obj = bucket->get_object(rgw_obj_key(key, inst));
      auto d = obj->get_delete_op();
      ASSERT_EQ(0, d->delete_obj(dpp, null_yield, 0));
    }
    const auto oc = ocnt_of(ih);
    ASSERT_TRUE(oc);
    ASSERT_EQ(1u, oc->deferred.size()) << "its content left to the reader";
    const auto rec = oc->deferred[0];
    rgw_raw_obj sib = ih;
    sib.oid = cls_rgw_fsio_clone_name(bucket->get_marker(), 'G', rec.clone,
				      ih.oid);
    sib.loc = ih.oid;
    ASSERT_TRUE(bytes_of(sib));

    rados()->fsio_look_at_left(dpp);	// as the expirer's thread, each interval
    if (how == CLOSED) {
      ASSERT_TRUE(ocnt_of(ih)) << "a live reader taken out";
      ASSERT_NO_FATAL_FAILURE(late());
      ASSERT_EQ(0, r->close(dpp, 0));
    } else if (how == NOT_DEAD) {
      const auto now = ocnt_of(ih);
      ASSERT_TRUE(now) << "a gateway's that is not declared dead taken out";
      EXPECT_EQ(1u, now->holders.count(cls_rgw_fsio_handle{gw.inc, 5}));
      EXPECT_TRUE(bytes_of(sib));
      ASSERT_EQ(0, rgw::fsio::incarnation_remove(dpp, neo(), control, gw.inc));
      rados()->fsio_left_to_readers(version);
      rados()->fsio_look_at_left(dpp);
    }
    EXPECT_FALSE(ocnt_of(ih)) << "the count left";
    EXPECT_FALSE(bytes_of(sib)) << "its sibling left";
    EXPECT_FALSE(gc_entries(rec.gc_tag).empty()) << "not sent to GC";
    ASSERT_EQ(0, gc_pass());
    for (size_t i = 1; i < old_chunks.size(); ++i) {
      EXPECT_FALSE(bytes_of(old_chunks[i])) << old_chunks[i].oid;
    }
  }
}

/* §4.7 rule 6, versioned:  a write open before its first write follows
 * the version an S3 PUT made:  counted on it first, then rejoined, its
 * count on the old version removed;  its first write builds from the new
 * version, and its publish is a version over it */
TEST_F(FSIORadosGCVersioned, RejoinFollowsANewVersion)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1'), &i1));
  auto fh = open("obj", true);
  ASSERT_TRUE(fh);
  EXPECT_EQ("11", read(fh, 0, 2));
  auto c1 = ocnt_of(instance_of("obj", i1));
  ASSERT_TRUE(c1);
  ASSERT_EQ(1u, c1->holders.size());
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2'), &i2));
  ASSERT_TRUE(fh->before_first_write());
  ASSERT_EQ(0, fh->revalidate(env->dpp.get(), 0));
  EXPECT_EQ("22", read(fh, 0, 2)) << "the new version";
  auto c2 = ocnt_of(instance_of("obj", i2));
  ASSERT_TRUE(c2);
  EXPECT_EQ(c1->holders, c2->holders) << "counted on the new version";
  c1 = ocnt_of(instance_of("obj", i1));
  EXPECT_TRUE(!c1 || c1->holders.empty()) << "its count on the old one removed";
  ASSERT_EQ(0, write(fh, 0, {"XY"}));
  EXPECT_EQ("XY22", read(fh, 0, 4)) << "built from the new version";
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("XY22", now.substr(0, 4));
}

/* §3, Z22:  a leave applied but its reply lost leaves nothing of the
 * handle's on the head, so its open hint goes */
/* FSIO replaces a head in the bucket's own namespace only:  a multipart
 * upload's meta object, in its namespace and absent until its
 * initiation, is created as RGW creates it, so the upload is found */
TEST_F(FSIORados, MultipartUploadIsFoundAfterItsInitiation)
{
  ASSERT_TRUE(bucket->have_fsio());
  /* as RGWInitMultipart:  an empty upload id, which init() draws */
  auto up = bucket->get_multipart_upload("mpu", std::string{});
  rgw::sal::Attrs attrs;
  rgw_placement_rule rule = bucket->get_placement_rule();
  ACLOwner o = owner;
  ASSERT_EQ(0, up->init(env->dpp.get(), null_yield, o, rule, attrs));
  auto found = bucket->get_multipart_upload("mpu", up->get_upload_id());
  rgw_placement_rule* got = nullptr;
  EXPECT_EQ(0, found->get_info(env->dpp.get(), null_yield, &got))
    << "the upload's meta object was not written";
  int next = 0;
  bool truncated = false;
  EXPECT_EQ(0, found->list_parts(env->dpp.get(), g_ceph_context, 1000, 0,
				 &next, &truncated, null_yield));
  EXPECT_EQ(0, found->abort(env->dpp.get(), g_ceph_context, null_yield));
}

TEST_F(FSIORados, ReaderCloseHeardTwiceDropsItsHint)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  const auto head = head_of("obj");
  const auto h = rados_fsio(r)->handle();
  ASSERT_EQ(1, open_hints(head, h));
  rados_fsio(r)->send_sequenced_twice(true);
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
  EXPECT_EQ(0, open_hints(head, h));
  auto rec = records_of(head, h.incarnation);
  EXPECT_FALSE(rec.opens && rec.opens->handles.count(h.handle));
}

/* begin_write() on a reader's handle makes it a writer as well, and
 * (§3.4, fsio_rebind) its reader follows its own shadow at once, so the
 * head knows which chunk set it reads;  BeginWriteOnAReader before the
 * rebind (step 7) expected the reader left on the published content */
TEST_F(FSIORados, BeginWriteMovesTheReaderToTheShadow)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  auto* hdl = rados_fsio(fh);
  const auto published = hdl->bound();
  ASSERT_EQ(0, fh->begin_write(env->dpp.get(),
			       rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE));
  /* §4.1:  the reader follows once the first data write builds the
   * shadow;  until then it stays on the published content */
  EXPECT_EQ(published, hdl->bound());
  construct(fh);
  const auto shadow = hdl->writing_to();
  EXPECT_EQ(shadow, hdl->bound());
  auto rec = records_of(head_of("obj"), hdl->handle().incarnation);
  ASSERT_TRUE(rec.opens);
  const auto& mine = rec.opens->handles.at(hdl->handle().handle).chunk_sets;
  ASSERT_TRUE(mine.count(shadow));
  EXPECT_EQ(1u, mine.at(shadow).readers);
  EXPECT_EQ(1u, mine.at(shadow).writers);
  EXPECT_FALSE(mine.count(published) && mine.at(published).readers);
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §3.4:  a writer that is not the last gives up its writer open;  the
 * last one's leave freezes the shadow and publishes it (§4.2;  until
 * step 8c this released the freeze and returned -ENOTSUP) */
/* §4.1, C8 (b):  a writer that closes while another writes keeps a reader
 * count on the shadow, so its handle serves its own writes;  the publish
 * removes the count, and the handle's next use finds that, ends the
 * binding and holds nothing;  released first, the handle ends it then */
TEST_F(FSIORados, ClosedWriterKeepsItsWritesUntilThePublish)
{
  for (const bool release_first : {false, true}) {
    ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
    const auto head = head_of("obj");
    auto w1 = open("obj", true), w2 = open("obj", true);
    ASSERT_TRUE(w1 && w2);
    const auto h1 = rados_fsio(w1)->handle();
    ASSERT_EQ(0, write(w1, 10 * MiB, {"one"}));
    construct(w2);
    const auto id = rados_fsio(w1)->writing_to();
    ASSERT_EQ(id, rados_fsio(w2)->writing_to());
    ASSERT_EQ(0, w1->end_write(env->dpp.get(), 0));
    auto rec = records_of(head, h1.incarnation);
    ASSERT_TRUE(rec.opens);
    const auto& mine = rec.opens->handles.at(h1.handle);
    EXPECT_EQ(std::optional(id), mine.kept_reader);
    EXPECT_EQ(1u, mine.chunk_sets.at(id).readers);
    EXPECT_EQ(1, open_hints(head, h1)) << "the kept count's hint";
    /* close-to-open:  its own writes, from the shadow */
    EXPECT_EQ(int64_t(10 * MiB + 3), size_of(w1));
    EXPECT_EQ("one", read(w1, 10 * MiB, 3));
    if (release_first) {
      ASSERT_EQ(0, w1->close(env->dpp.get(), 0));
    } else {
      ASSERT_EQ(0, w2->end_write(env->dpp.get(), 0));	// the publish
      std::string now;
      ASSERT_EQ(0, get("obj", &now));
      EXPECT_EQ("one", now.substr(10 * MiB, 3));
      rec = records_of(head, h1.incarnation);
      EXPECT_FALSE(rec.opens && rec.opens->handles.count(h1.handle) &&
		   rec.opens->handles.at(h1.handle).kept_reader)
	<< "the publish left the kept count";
      EXPECT_EQ(-1, size_of(w1)) << "served past the publish";
    }
    rec = records_of(head, h1.incarnation);
    EXPECT_FALSE(rec.opens && (rec.opens->handles.count(h1.handle) ||
			       rec.opens->seqs.count(h1.handle)))
      << "the handle left state on the head";
    EXPECT_EQ(0, open_hints(head, h1));
    if (!release_first) {
      ASSERT_EQ(0, w1->close(env->dpp.get(), 0));
    }
    ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
  }
}

TEST_F(FSIORados, SecondWriterLeavesTheFirstWriting)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w1 = open("obj", true), w2 = open("obj", true);
  ASSERT_TRUE(w1 && w2);
  const auto h1 = rados_fsio(w1)->handle(), h2 = rados_fsio(w2)->handle();
  /* §4.1, S1 (a):  w2's first write builds the shadow and moves w1, which
   * never writes, into it;  w1's end_write publishes it from its leave's
   * reply */
  ASSERT_EQ(0, write(w2, 4 * MiB, {"two"}));
  const auto id = rados_fsio(w2)->writing_to();
  ASSERT_EQ(0, w2->end_write(env->dpp.get(), 0));
  auto rec = records_of(head_of("obj"), h1.incarnation);
  ASSERT_TRUE(rec.opens);
  EXPECT_EQ(1u, rec.opens->handles.at(h1.handle).chunk_sets.at(id).writers);
  EXPECT_FALSE(rec.opens->handles.count(h2.handle) &&
	       rec.opens->handles.at(h2.handle).chunk_sets.count(id) &&
	       rec.opens->handles.at(h2.handle).chunk_sets.at(id).writers);
  /* §4.1, C8 (b):  w2 closed while w1 still writes:  kept as a reader */
  EXPECT_EQ(std::optional(id), rec.opens->handles.at(h2.handle).kept_reader);
  EXPECT_EQ(0, w1->end_write(env->dpp.get(), 0));
  rec = records_of(head_of("obj"), h1.incarnation);
  EXPECT_FALSE(rec.opens && rec.opens->handles.count(h2.handle) &&
	       rec.opens->handles.at(h2.handle).kept_reader)
    << "the publish left w2's kept count";
  /* w2's next use finds the publish and ends its binding */
  EXPECT_EQ(-1, size_of(w2));
  rec = records_of(head_of("obj"), h1.incarnation);
  EXPECT_FALSE(rec.any_fsio) << "the published head kept FSIO records";
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("two", now.substr(4 * MiB, 3));
}

/* an entry GC cannot expand is dropped, not retried:  it would fail the
 * same way on every pass, and must not hold the entries behind it in its
 * shard.  Two entries with one tag share a shard:  an unexpandable one
 * first, then an ordinary one, whose tail one pass collects */
TEST_F(FSIORadosGC, UnexpandableEntryDoesNotBlockItsShard)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  const auto hd = head_info("obj");
  const auto tail = tail_of("obj");
  const std::string tag = "fsio-gc-unexpandable";
  ceph::buffer::list garbage;
  garbage.append("not a manifest");
  rados()->gc_manifest_override(true);
  ASSERT_EQ(0, rados()->send_manifest_to_gc(env->dpp.get(), garbage, hd.obj,
					    std::nullopt, tag, null_yield));
  rados()->gc_manifest_override(false);
  ASSERT_EQ(0, rados()->send_manifest_to_gc(env->dpp.get(), hd.manifest,
					    hd.obj, std::nullopt, tag,
					    null_yield));
  ASSERT_EQ(2u, gc_entries(tag).size());
  ASSERT_EQ(0, gc_pass());
  for (const auto& t : tail) {
    EXPECT_FALSE(bytes_of(t)) << "blocked behind the unexpandable entry: "
			      << t.oid;
  }
  EXPECT_TRUE(gc_entries(tag).empty());
}

/* the driver's step 8c:  the unversioned publish (FSIO design §4.2) */

/* the last writer's end_write() publishes:  a GET reads the new bytes,
 * the head keeps no FSIO records, the publish hint is gone, and the
 * replaced content, born drained, goes to GC with its leaf clone */
TEST_F(FSIORadosGC, LastWriterPublishes)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  const auto ha = head_info("obj");
  const auto old_tail = tail_of("obj");
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  auto want = a;
  want[4 * MiB] = 'Z';
  EXPECT_EQ("same", diff(now, want, a));
  const auto head = head_of("obj");
  EXPECT_FALSE(records_of(head, h.incarnation).any_fsio);
  EXPECT_EQ(0, open_hints(head, h, cls_rgw_fsio_hint_target::HEAD,
			      cls_rgw_fsio_hint_kind::PUBLISH));
  EXPECT_FALSE(gc_entries(ha.tag).empty()) << "the replaced tail was not sent";
  ASSERT_EQ(0, gc_pass());
  for (const auto& o : old_tail) {
    EXPECT_FALSE(bytes_of(o)) << o.oid;
  }
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("same", diff(now, want, a));
}

/* a reader on the old content keeps reading it after the publish:  its
 * chunk set retired, its tail kept from GC until the reader's close
 * drains it (§3.4) */
TEST_F(FSIORadosGC, PublishUnderAReaderKeepsTheOldContent)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  const auto ha = head_info("obj");
  auto r = open("obj", false);
  auto w = open("obj", true);
  ASSERT_TRUE(r && w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_TRUE(gc_entries(ha.tag).empty()) << "a read content was collected";
  EXPECT_EQ("same", diff(read(r, 0, 9 * MiB), a, a));
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
  EXPECT_FALSE(gc_entries(ha.tag).empty()) << "the close did not drain it";
}

/* a published file no larger than its head segment reads:  its head
 * holds attributes only, so it has a tail at any size */
TEST_F(FSIORadosGC, SmallPublishedFileReads)
{
  ASSERT_EQ(0, put("obj", "0123456789"));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 3, {"abc"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("012abc6789", now);
}

/* a publish that grew the object within its head segment records the
 * head size the chunk holds:  with the parent's, iterate() -- radosgw's
 * GET, and a copy's first-chunk read -- read the head chunk's start again
 * past the old head size, and a copy onto itself wrote that back
 * (found by the live checker, 2026-12-02) */
TEST_F(FSIORadosGC, GrownPastItsHeadSizeIteratesAndCopies)
{
  ASSERT_EQ(0, put("obj", "0123456789"));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 10, {"abcdef"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const std::string want = "0123456789abcdef";
  std::string got;
  ASSERT_EQ(0, get("obj", &got));
  EXPECT_EQ(want, got);
  ASSERT_EQ(0, get_iterate("obj", &got));
  EXPECT_EQ(want, got);
  {
    RGWObjectCtx sctx(env->driver), dctx(env->driver);
    auto info = bucket->get_info();
    const rgw_obj o(bucket->get_key(), rgw_obj_key("obj"));
    std::map<std::string, ceph::buffer::list> attrs;
    jspan_context trace(false, false);
    ceph::real_time mtime;
    ASSERT_EQ(0, rados()->copy_obj(sctx, dctx, owner, rgw_user(), nullptr,
				   rgw_zone_id(), o, o, info, info,
				   info.placement_rule, nullptr, &mtime, nullptr,
				   nullptr, false, nullptr, nullptr,
				   RGWRados::ATTRSMOD_REPLACE, false, attrs,
				   RGWObjCategory::Main, 0, ceph::real_time(),
				   nullptr, nullptr, nullptr, nullptr, nullptr,
				   nullptr, env->dpp.get(), null_yield, trace));
  }
  ASSERT_EQ(0, get("obj", &got));
  EXPECT_EQ(want, got) << "the copy onto itself";
  ASSERT_EQ(0, get_iterate("obj", &got));
  EXPECT_EQ(want, got) << "the copy onto itself";
}

/* files with holes (inflight/fsio-published-holes.md), published, each way
 * of making one */
class FSIORadosHoles : public FSIORadosGC {
protected:
  struct Case {
    const char* name;
    uint64_t start;				// the object's first size
    std::optional<uint64_t> truncate;
    std::optional<uint64_t> write_at;
    std::vector<RGWObjHoles::hole> holes;
  };
  const std::vector<Case> cases{
    {"written-past-a-gap", 10, {}, 12 * MiB + 5, {{4 * MiB, 8 * MiB}}},
    {"short-in-the-middle", 4 * MiB + 10, {}, 8 * MiB, {}},
    {"cut-then-written", 9 * MiB, MiB, 12 * MiB, {{4 * MiB, 8 * MiB}}},
    {"grown", 10, 12 * MiB + 5, {}, {{4 * MiB, 8 * MiB}}}};

  RGWObjManifest manifest_of(const std::string& key) {
    ceph::buffer::list bl;
    neorados::ReadOp op;
    op.get_xattr(RGW_ATTR_MANIFEST, &bl, nullptr);
    const auto head = head_of(key);
    boost::system::error_code ec;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  std::move(op), nullptr, ceph::async::use_blocked[ec]);
    RGWObjManifest m;
    EXPECT_FALSE(ec) << "the manifest of " << head.oid << ":  "
		     << ec.message();
    if (!ec) {
      auto it = bl.cbegin();
      decode(m, it);
    }
    return m;
  }
  /* an FSIO read of the whole, and its size */
  void fsio_reads(const std::string& key, const std::string& want) {
    std::string got;
    auto r = open(key, false);
    ASSERT_TRUE(r);
    EXPECT_EQ(int64_t(want.size()), size_of(r));
    const int e = read(r, 0, {want.size()}, &got);
    EXPECT_EQ(0, e) << "an FSIO read";
    if (e == 0) {
      EXPECT_EQ("same", diff(got, want, want)) << "an FSIO read";
    }
    EXPECT_EQ(0, r->close(env->dpp.get(), 0));
  }
  void s3_reads(const std::string& key, const std::string& want) {
    std::string got;
    const int g = get(key, &got);
    EXPECT_EQ(0, g) << "an S3 read";
    if (g == 0) {
      EXPECT_EQ("same", diff(got, want, want)) << "an S3 read";
    }
    const int t = get_iterate(key, &got);
    EXPECT_EQ(0, t) << "a GET";
    if (t == 0) {
      EXPECT_EQ("same", diff(got, want, want)) << "a GET";
    }
  }
  int copy(const std::string& from, const std::string& to) {
    RGWObjectCtx sctx(env->driver), dctx(env->driver);
    auto info = bucket->get_info();
    const rgw_obj s(bucket->get_key(), rgw_obj_key(from));
    const rgw_obj d(bucket->get_key(), rgw_obj_key(to));
    sctx.set_atomic(s, true);		// as every S3 request's are
    dctx.set_atomic(d, true);
    std::map<std::string, ceph::buffer::list> attrs;
    jspan_context trace(false, false);
    ceph::real_time mtime;
    return rados()->copy_obj(sctx, dctx, owner, rgw_user(), nullptr,
			     rgw_zone_id(), d, s, info, info,
			     info.placement_rule, nullptr, &mtime, nullptr,
			     nullptr, false, nullptr, nullptr,
			     RGWRados::ATTRSMOD_NONE, false, attrs,
			     RGWObjCategory::Main, 0, ceph::real_time(),
			     nullptr, nullptr, nullptr, nullptr, nullptr,
			     nullptr, env->dpp.get(), null_yield, trace);
  }
  /* the case's file made and published;  its content */
  void publish_case(const Case& c, std::string* want) {
    const auto* dpp = env->dpp.get();
    *want = pattern(c.start, 1);
    ASSERT_EQ(0, put(c.name, *want));
    auto w = open(c.name, true);
    ASSERT_TRUE(w);
    if (c.truncate) {
      EXPECT_EQ(0, w->ftruncate(dpp, *c.truncate, 0));
      want->resize(*c.truncate, '\0');
    }
    if (c.write_at) {
      EXPECT_EQ(0, write(w, *c.write_at, {"far"}));
      want->resize(*c.write_at, '\0');
      *want += "far";
    }
    std::string got;
    EXPECT_EQ(0, read(w, 0, {want->size()}, &got));
    EXPECT_EQ("same", diff(got, *want, *want)) << "its writer's read";
    EXPECT_EQ(0, w->close(dpp, 0));
  }
};

/* the manifest names the holes, and another session on the file reads,
 * writes and publishes it;  with none left, a chunk missing is a fault */
TEST_F(FSIORadosHoles, PublishedAndWrittenAgain)
{
  const auto* dpp = env->dpp.get();
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    const std::string key = c.name;
    std::string want;
    ASSERT_NO_FATAL_FAILURE(publish_case(c, &want));
    EXPECT_EQ(c.holes, manifest_of(key).fsio_holes().holes);
    fsio_reads(key, want);
    {
      SCOPED_TRACE("written again");
      auto w = open(key, true);
      ASSERT_TRUE(w);
      construct(w);
      /* its holes are not its shadow's to reserve */
      const auto id = rados_fsio(w)->writing_to();
      EXPECT_EQ(c.holes.empty() ? 1u : 2u, extent_of(key, id).size());
      EXPECT_EQ(0, write(w, 5 * MiB, {"in the gap"}));
      want.replace(5 * MiB, 10, "in the gap");
      EXPECT_EQ(0, w->close(dpp, 0));
      EXPECT_EQ(0u, rados_fsio(w)->lost_stripes());
      const std::vector<RGWObjHoles::hole> left{{8 * MiB, 4 * MiB}};
      EXPECT_EQ(c.holes.empty() ? c.holes : left,
		manifest_of(key).fsio_holes().holes);
      fsio_reads(key, want);
    }
    {
      SCOPED_TRACE("filled");
      auto w = open(key, true);
      ASSERT_TRUE(w);
      want = pattern(want.size(), 2);
      EXPECT_EQ(0, write(w, 0, {want}));
      EXPECT_EQ(0, w->close(dpp, 0));
      EXPECT_TRUE(manifest_of(key).fsio_holes().empty());
      fsio_reads(key, want);
    }
    {
      SCOPED_TRACE("a chunk lost");
      const auto chunks = chunks_of(key);
      ASSERT_LT(1u, chunks.size());
      remove_raw(chunks[1]);
      auto r = open(key, false);
      ASSERT_TRUE(r);
      std::string got;
      EXPECT_EQ(-EIO, read(r, 4 * MiB, {10}, &got));
      EXPECT_EQ(0, r->close(dpp, 0));
    }
  }
}

/* a chunk lost from a file with holes is a fault too, not another hole;
 * one lost from the shadow before its publish is not told from a truncate
 * that stopped halfway:  zeros, and counted */
TEST_F(FSIORadosHoles, ALostChunkIsNotAHole)
{
  const auto* dpp = env->dpp.get();
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 16 * MiB, {"far"}));
  const auto source = chunks_of("obj");
  remove_raw(clone_of(source[1], rados_fsio(w)->writing_to()));
  ASSERT_EQ(0, w->close(dpp, 0));
  EXPECT_EQ(1u, rados_fsio(w)->lost_stripes());
  const std::vector<RGWObjHoles::hole> holes{{4 * MiB, 4 * MiB},
					     {12 * MiB, 4 * MiB}};
  EXPECT_EQ(holes, manifest_of("obj").fsio_holes().holes);
  auto want = a;
  want.replace(4 * MiB, 4 * MiB, 4 * MiB, '\0');
  want.resize(16 * MiB, '\0');
  want += "far";
  fsio_reads("obj", want);
  const auto now = chunks_of("obj");
  ASSERT_EQ(5u, now.size());
  remove_raw(now[2]);
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  std::string got;
  EXPECT_EQ(-EIO, read(r, 8 * MiB, {10}, &got));
  EXPECT_EQ(0, read(r, 4 * MiB, {10}, &got)) << "the hole beside it";
  EXPECT_EQ(std::string(10, '\0'), got);
  EXPECT_EQ(0, r->close(dpp, 0));
}

/* past the manifest's room, the shortest holes within the reserved runs are
 * made chunks of no data;  those outside stay holes */
TEST_F(FSIORadosHoles, PastTheCapTheShortestAreMade)
{
  using F = rgw::sal::RadosFSIOObject;
  struct Restore {
    size_t was = F::holes_max_bytes;
    ~Restore() { F::holes_max_bytes = was; }
  } restore;
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("obj", pattern(60 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  /* within the runs of its source, two holes, of one chunk and of three;
   * then one outside them */
  construct(w);
  const auto id = rados_fsio(w)->writing_to();
  const auto chunks = chunks_of("obj");
  ASSERT_EQ(15u, chunks.size());
  for (const int i : {2, 6, 7, 8}) {
    remove_raw(clone_of(chunks[i], id));
  }
  ASSERT_EQ(0, write(w, 512 * MiB, {"far"}));
  F::holes_max_bytes = 6;		// the unit's four, and one hole
  ASSERT_EQ(0, w->close(dpp, 0));
  const auto m = manifest_of("obj");
  ASSERT_FALSE(m.fsio_holes().empty());
  const auto far = m.fsio_holes().holes.back();
  EXPECT_EQ(512 * MiB, far.end());
  EXPECT_EQ(1u, m.fsio_holes().holes.size());
  for (const int i : {2, 6, 7, 8}) {
    const auto bytes = bytes_of(clone_of(chunks[i], id));
    ASSERT_TRUE(bytes) << i;
    EXPECT_EQ(4 * MiB, bytes->size()) << i;
  }
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  auto want = pattern(60 * MiB, 1);
  want.replace(8 * MiB, 4 * MiB, 4 * MiB, '\0');
  want.replace(24 * MiB, 12 * MiB, 12 * MiB, '\0');
  EXPECT_EQ("same", diff(read(r, 0, 60 * MiB), want, want));
  EXPECT_EQ("far", read(r, 512 * MiB, 10));
  EXPECT_EQ(std::string(10, '\0'), read(r, 256 * MiB, 10));
  EXPECT_EQ(0, r->close(dpp, 0));
}

/* what a GET of [ofs, end] delivers, piece by piece */
struct Pieces : RGWGetDataCB {
  std::string data;
  size_t largest = 0;
  int handle_data(ceph::buffer::list& bl, off_t ofs, off_t len) override {
    largest = std::max<size_t>(largest, len);
    data.append(bl.c_str() + ofs, len);
    return 0;
  }
};

/* S3's reads, whole and by range, and a copy, which shares the tail and so
 * its holes;  the source removed and collected, the copy stays whole, and
 * once it goes too nothing is left */
TEST_F(FSIORadosHoles, S3ReadsCopiesAndRemoves)
{
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    const std::string key = c.name;
    std::string want;
    ASSERT_NO_FATAL_FAILURE(publish_case(c, &want));
    s3_reads(key, want);
    {
      auto obj = bucket->get_object(rgw_obj_key(key));
      auto rop = obj->get_read_op();
      ASSERT_EQ(0, rop->prepare(null_yield, env->dpp.get()));
      const uint64_t last = want.size() - 1;
      for (const auto& [from, to] : std::vector<std::pair<uint64_t, uint64_t>>{
	     {5 * MiB, 5 * MiB + 9}, {4 * MiB, 8 * MiB - 1},
	     {4 * MiB - 3, 4 * MiB + 3}, {8 * MiB - 3, last},
	     {3 * MiB, last}, {last, last}}) {
	SCOPED_TRACE(fmt::format("[{}, {}]", from, to));
	Pieces got;
	ASSERT_EQ(0, rop->iterate(env->dpp.get(), from, to, &got, null_yield));
	const auto part = want.substr(from, to - from + 1);
	EXPECT_EQ("same", diff(got.data, part, part));
      }
    }
    const auto to = key + "-copy";
    ASSERT_EQ(0, copy(key, to));
    EXPECT_EQ(c.holes, manifest_of(to).fsio_holes().holes);
    s3_reads(to, want);
    fsio_reads(to, want);
    auto all = tail_of(key);
    ASSERT_EQ(0, remove(key));
    ASSERT_EQ(0, gc_pass());
    {
      SCOPED_TRACE("its source removed");
      s3_reads(to, want);
    }
    ASSERT_EQ(0, remove(to));
    ASSERT_EQ(0, gc_pass());
    for (const auto& o : all) {
      EXPECT_FALSE(bytes_of(o)) << o.oid << " left behind";
    }
  }
}

/* a hole longer than a GET's window:  delivered in pieces no larger than a
 * read's;  after a chunk cut short, an error, never zeros out of place */
TEST_F(FSIORadosHoles, ALongHole)
{
  auto& conf = g_ceph_context->_conf;
  struct Restore {
    ConfigProxy& conf;
    std::string was;
    ~Restore() { conf.set_val("rgw_get_obj_window_size", was); }
  } restore{conf, std::to_string(conf->rgw_get_obj_window_size)};
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 64 * MiB, {"far"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  auto want = pattern(9 * MiB, 1);
  want.resize(64 * MiB, '\0');
  want += "far";
  auto iterate = [&](Pieces* got) {
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    auto rop = obj->get_read_op();
    EXPECT_EQ(0, rop->prepare(null_yield, env->dpp.get()));
    return rop->iterate(env->dpp.get(), 0, want.size() - 1, got, null_yield);
  };
  /* sent once the reads before it are;  then, within the window, queued */
  for (const auto window : {16 * MiB, 128 * MiB}) {
    SCOPED_TRACE(window);
    conf.set_val("rgw_get_obj_window_size", std::to_string(window));
    Pieces got;
    ASSERT_EQ(0, iterate(&got));
    EXPECT_EQ("same", diff(got.data, want, want));
    EXPECT_GE(conf->rgw_get_obj_max_req_size, got.largest);
  }
  /* the stripe before the hole cut short behind RGW's back */
  const auto c2 = chunks_of("obj")[2];
  {
    auto ioc = ioc_of(c2.pool);
    ioc.set_key(c2.loc.empty() ? c2.oid : c2.loc);
    neorados::WriteOp op;
    op.truncate(MiB);
    neo().execute(neorados::Object{c2.oid}, ioc, std::move(op),
		  ceph::async::use_blocked);
  }
  conf.set_val("rgw_get_obj_window_size", std::to_string(16 * MiB));
  Pieces got;
  EXPECT_EQ(-EIO, iterate(&got));
  EXPECT_EQ(want.substr(0, 9 * MiB), got.data) << "bytes out of place";
}

/* a bucket with such files removed without GC */
TEST_F(FSIORadosHoles, BucketRemovedBypassingGC)
{
  std::string want;
  ASSERT_NO_FATAL_FAILURE(publish_case(cases[0], &want));
  ASSERT_EQ(0, bucket->remove_bypass_gc(32, true, null_yield, env->dpp.get()));
  bucket.reset();
}
/* an object of a multipart upload's parts, as CompleteMultipartUpload
 * makes it */
int multipart_object(rgw::sal::Bucket& bucket, const ACLOwner& owner,
		     const std::string& key, const std::vector<std::string>& parts)
{
  const auto* dpp = env->dpp.get();
  auto up = bucket.get_multipart_upload(key, std::string{});
  rgw::sal::Attrs attrs;
  rgw_placement_rule rule = bucket.get_placement_rule();
  ACLOwner o = owner;
  if (int r = up->init(dpp, null_yield, o, rule, attrs); r < 0) {
    return r;
  }
  std::map<int, std::string> etags;
  auto obj = bucket.get_object(rgw_obj_key(key));
  for (size_t i = 0; i < parts.size(); ++i) {
    const int n = i + 1;
    auto w = up->get_writer(dpp, null_yield, obj.get(), owner, nullptr, n,
			    std::to_string(n));
    if (int r = w->prepare(null_yield); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    bl.append(parts[i]);
    if (int r = w->process(std::move(bl), 0); r < 0) {
      return r;
    }
    if (int r = w->process({}, parts[i].size()); r < 0) {
      return r;
    }
    etags[n] = fmt::format("{:032x}", n);
    ceph::real_time mtime;
    rgw::sal::Attrs pattrs;
    req_context rctx{dpp, null_yield, nullptr};
    if (int r = w->complete(parts[i].size(), etags[n], &mtime,
			    ceph::real_time(), pattrs, std::nullopt,
			    ceph::real_time(), nullptr, nullptr, nullptr,
			    nullptr, nullptr, rctx, 0); r < 0) {
      return r;
    }
  }
  std::list<rgw_obj_index_key> remove;
  uint64_t accounted = 0;
  bool compressed = false;
  RGWCompressionInfo cs;
  off_t ofs = 0;
  std::string tag;
  rgw::sal::MultipartUpload::prefix_map_t prefixes;
  return up->complete(dpp, null_yield, g_ceph_context, etags, remove,
		      accounted, compressed, cs, ofs, tag, o, 0, obj.get(),
		      prefixes);
}

/* §6.1, §6.2:  a compressed or an encrypted object, or a Swift large-object
 * manifest, is not served:  ENXIO to a
 * reader and a writer, the object as it was and no FSIO state left there.
 * One put under an open handle:  ENXIO to its next read open, and to the
 * first write of a writer that had yet to write */
TEST_F(FSIORadosGC, TransformedObjectsAreNotServed)
{
  const auto* dpp = env->dpp.get();
  using FO = rgw::sal::Object::FSIOObject;
  auto stored_bytes = [&](const std::vector<rgw_raw_obj>& chunks) {
    std::string b;
    for (const auto& c : chunks) {
      b += bytes_of(c).value_or("");
    }
    return b;
  };
  for (const bool versioned : {false, true}) {
    if (versioned) {
      set_versioning(BUCKET_VERSIONED);
    }
    int n = 0;
    for (const char* attr : {RGW_ATTR_COMPRESSION, RGW_ATTR_CRYPT_MODE,
			     RGW_ATTR_USER_MANIFEST, RGW_ATTR_SLO_MANIFEST}) {
      SCOPED_TRACE(fmt::format("{}, versioned {}", attr, versioned));
      rgw::sal::Attrs attrs;
      attrs[attr].append("as stored");
      const std::string key = fmt::format("t{}{}", int(versioned), n++);
      const auto stored = pattern(5 * MiB, 3);
      std::string inst;
      ASSERT_EQ(0, put(key, stored, &inst, attrs));
      for (const uint32_t flags :
	   {uint32_t{FO::OPEN_FLAG_NONE}, uint32_t{FO::OPEN_FLAG_WRITE},
	    uint32_t{FO::OPEN_FLAG_WRITE | FO::OPEN_FLAG_TRUNC}}) {
	auto obj = bucket->get_object(rgw_obj_key(key));
	auto [r, h] = fsio_open(obj.get(), dpp, flags);
	EXPECT_EQ(-ENXIO, r) << "flags " << flags;
	EXPECT_FALSE(h);
      }
      EXPECT_TRUE(stored == stored_bytes(chunks_of(key, inst)));
      EXPECT_FALSE(records_of(head_of(key), 0).any_fsio);

      const std::string under = key + "-under";
      ASSERT_EQ(0, put(under, pattern(MiB, 1)));
      auto rd = open(under, false);
      ASSERT_TRUE(rd);
      auto wr = open(under, true);
      ASSERT_TRUE(wr);
      ASSERT_EQ(0, put(under, stored, &inst, attrs));
      const auto chunks = chunks_of(under, inst);
      EXPECT_EQ(-ENXIO, rd->revalidate(dpp, 0));
      if (!versioned) {		// versioned, it builds from the one it joined
	EXPECT_EQ(-ENXIO, write(wr, 0, {"Z"}));
      }
      (void)rd->close(dpp, 0);
      (void)wr->close(dpp, 0);
      EXPECT_TRUE(stored == stored_bytes(chunks))
	<< "the object put under the handle changed";
    }
  }
}

/* the recovery core 2.2:  the record follows the barriers, not the writes:
 * a write moves nothing until a commit, which records its size and moves
 * the time forward;  a second writer's larger write, committed, grows it;
 * a close records what is left */
TEST_F(FSIORados, TheRecordFollowsTheBarriers)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("r", std::string(100, 'a')));
  auto w1 = open("r", true);
  auto w2 = open("r", true);
  ASSERT_TRUE(w1 && w2);
  ASSERT_EQ(0, write(w1, 150, {"b"}));
  const auto attr = rados_fsio(w1)->shadow_chunk(0);
  auto r0 = record_on(attr);
  ASSERT_TRUE(r0);
  EXPECT_EQ(100u, r0->size) << "the shadow starts at its source's size";
  ASSERT_EQ(0, write(w1, 200, {"c"}));
  auto same = record_on(attr);
  ASSERT_TRUE(same);
  EXPECT_EQ(*r0, *same) << "a write alone moves nothing";
  ASSERT_EQ(0, w1->commit(dpp, 0));
  auto r1 = record_on(attr);
  ASSERT_TRUE(r1);
  EXPECT_EQ(201u, r1->size);
  EXPECT_GT(r1->mtime, r0->mtime);
  ASSERT_EQ(0, write(w2, 500, {"d"}));
  ASSERT_EQ(0, w2->commit(dpp, 0));
  auto r2 = record_on(attr);
  ASSERT_TRUE(r2);
  EXPECT_EQ(501u, r2->size);
  EXPECT_GT(r2->mtime, r1->mtime);
  ASSERT_EQ(0, write(w1, 600, {"e"}));
  ASSERT_EQ(0, w1->close(dpp, 0));
  auto r3 = record_on(attr);
  ASSERT_TRUE(r3);
  EXPECT_EQ(601u, r3->size) << "the close is a barrier";
  ASSERT_EQ(0, w2->close(dpp, 0));
}

/* §4.3a Part 2, item 5:  what a writer has written is known from memory, its
 * record's time and the writes not in it of one moment;  a stat of its session
 * that meets its record update under way waits for that one, and shows the
 * record with it.  The hook parks the update once it has landed, its reply
 * not yet taken:  read then, the record alone would count the write twice */
TEST_F(FSIORados, AStatWaitsForItsOwnRecordUpdate)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("own", std::string(100, 'a')));
  auto w = open("own", true);
  ASSERT_TRUE(w);
  EXPECT_FALSE(w->written({})) << "nothing written yet";
  ASSERT_EQ(0, write(w, 150, {"b"}));
  const auto attr = rados_fsio(w)->shadow_chunk(0);
  const auto r0 = record_on(attr);
  ASSERT_TRUE(r0);
  auto w0 = w->written({});
  ASSERT_TRUE(w0);
  EXPECT_EQ(1u, w0->unrecorded);
  EXPECT_EQ(151u, w0->end);
  EXPECT_EQ(r0->mtime, w0->record_mtime);
  EXPECT_FALSE(w0->recorded) << "as its shadow was made";
  EXPECT_FALSE(w->written("another")) << "another session's";

  std::mutex m;
  std::condition_variable cv;
  bool parked = false, go = false;
  std::atomic<bool> armed{true};
  rados_fsio(w)->on_recording([&] {
    if (!armed.exchange(false)) {
      return;
    }
    std::unique_lock l{m};
    parked = true;
    cv.notify_all();
    cv.wait(l, [&] { return go; });
  });
  std::thread update([&] { EXPECT_EQ(0, w->commit(dpp, 0)); });
  {
    std::unique_lock l{m};
    cv.wait(l, [&] { return parked; });
  }
  const auto r1 = record_on(attr);
  EXPECT_TRUE(r1 && r1->mtime > r0->mtime) << "the update has landed";
  auto w1 = w->written({});
  EXPECT_TRUE(w1 && w1->unrecorded == 1 && w1->record_mtime == r0->mtime)
    << "from memory, both as before the update, and no wait";
  std::atomic<bool> done{false};
  struct stat st{};
  rgw::sal::FSIOView view;
  int sr = -1;
  std::thread stat([&] {
    sr = w->stat_view(dpp, &st, nullptr, &view, 0);
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_FALSE(done) << "the stat did not wait for the update";
  {
    std::lock_guard l{m};
    go = true;
  }
  cv.notify_all();
  update.join();
  stat.join();
  ASSERT_EQ(0, sr);
  EXPECT_EQ(151, st.st_size);
  auto w2 = w->written(view.session);
  ASSERT_TRUE(w2) << "the view is of its session";
  EXPECT_EQ(0u, w2->unrecorded);
  EXPECT_TRUE(w2->recorded);
  EXPECT_EQ(view.record_mtime, w2->record_mtime);
  ASSERT_TRUE(r1);
  EXPECT_EQ(r1->mtime, w2->record_mtime);
  ASSERT_EQ(0, w->close(dpp, 0));
}

/* the same:  what a writer keeps of its record is the record's own, after
 * a truncate too, whose time moves on from a record ahead of this gateway's
 * clock, and for a writer that joins a shadow another built */
TEST_F(FSIORados, AWriterKeepsItsRecordsTime)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("ahead", std::string(100, 'a')));
  auto w1 = open("ahead", true);
  auto w2 = open("ahead", true);
  ASSERT_TRUE(w1 && w2);
  ASSERT_EQ(0, write(w1, 0, {"b"}));
  const auto attr = rados_fsio(w1)->shadow_chunk(0);
  auto r = record_on(attr);
  ASSERT_TRUE(r);
  r->mtime = ceph::real_clock::now() + std::chrono::hours(1);
  {
    auto ioc = ioc_of(attr.pool);
    if (!attr.loc.empty()) {
      ioc.set_key(attr.loc);
    }
    ceph::buffer::list bl;
    encode(*r, bl);
    neorados::WriteOp op;
    op.setxattr("user.rgw.fsio.rec", std::move(bl));
    boost::system::error_code ec;
    neo().execute(neorados::Object{attr.oid}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
    ASSERT_FALSE(ec) << ec.message();
  }
  ASSERT_EQ(0, write(w2, 0, {"c"}));
  auto k2 = w2->written({});
  ASSERT_TRUE(k2);
  EXPECT_EQ(r->mtime, k2->record_mtime) << "as it joined";
  ASSERT_EQ(0, w1->ftruncate(dpp, 40, 0));
  r = record_on(attr);
  ASSERT_TRUE(r);
  auto k1 = w1->written({});
  ASSERT_TRUE(k1);
  EXPECT_EQ(r->mtime, k1->record_mtime) << "after a truncate";
  EXPECT_EQ(40u, k1->record_size);
  EXPECT_EQ(0u, k1->unrecorded);
  /* and it passes the writes not recorded, each of which moved the change
   * value (2.4) */
  ASSERT_EQ(0, w2->commit(dpp, 0));
  for (int i = 0; i < 5; ++i) {
    ASSERT_EQ(0, write(w2, 0, {"d"}));
  }
  k2 = w2->written({});
  ASSERT_TRUE(k2);
  EXPECT_EQ(5u, k2->unrecorded);
  ASSERT_EQ(0, w2->ftruncate(dpp, 30, 0));
  auto k3 = w2->written({});
  ASSERT_TRUE(k3);
  EXPECT_GT(k3->record_mtime,
	    k2->record_mtime + std::chrono::nanoseconds(k2->unrecorded))
    << "the change value goes back at a truncate";
  ASSERT_EQ(0, w1->close(dpp, 0));
  ASSERT_EQ(0, w2->close(dpp, 0));
}

/* the recovery core 2.5:  a stat by name, as another gateway's GETATTR,
 * shows the record's size:  what the shadow started from until a barrier,
 * then what was committed, then what a truncate set, at once */
TEST_F(FSIORados, AStatShowsTheRecord)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("s", std::string(100, 'a')));
  auto w = open("s", true);
  ASSERT_TRUE(w);
  auto size = [&] {
    auto obj = bucket->get_object(rgw_obj_key("s"));
    struct stat st{};
    EXPECT_EQ(0, fsio_stat(obj.get(), dpp, &st, nullptr, 0));
    return st.st_size;
  };
  ASSERT_EQ(0, write(w, 1000, {"b"}));
  EXPECT_EQ(100, size()) << "before a barrier";
  ASSERT_EQ(0, w->commit(dpp, 0));
  EXPECT_EQ(1001, size()) << "after a commit";
  ASSERT_EQ(0, w->ftruncate(dpp, 40, 0));
  EXPECT_EQ(40, size()) << "after a truncate";
  ASSERT_EQ(0, w->close(dpp, 0));
  EXPECT_EQ(40, size()) << "published";
}

/* the recovery core 2.3:  a truncate sets the record exactly and raises
 * its count;  a writer whose data was sent before it finds its count
 * stale, looks at what is left of its writes, and records that:  a write
 * the truncate cut is not recorded, one made after it is */
TEST_F(FSIORados, AWriterRebasesOnATruncate)
{
  const auto* dpp = env->dpp.get();
  ASSERT_EQ(0, put("t", std::string(100, 'a')));
  auto w1 = open("t", true);
  auto w2 = open("t", true);
  ASSERT_TRUE(w1 && w2);
  ASSERT_EQ(0, write(w1, 300, {"b"}));
  ASSERT_EQ(0, w2->ftruncate(dpp, 50, 0));
  const auto attr = rados_fsio(w1)->shadow_chunk(0);
  auto r1 = record_on(attr);
  ASSERT_TRUE(r1);
  EXPECT_EQ(50u, r1->size);
  EXPECT_EQ(1u, r1->tc);
  EXPECT_FALSE(r1->intent);
  ASSERT_EQ(0, w1->commit(dpp, 0));
  auto r2 = record_on(attr);
  ASSERT_TRUE(r2);
  EXPECT_EQ(50u, r2->size) << "a write the truncate cut, recorded";
  ASSERT_EQ(0, write(w1, 70, {"c"}));
  ASSERT_EQ(0, w1->commit(dpp, 0));
  auto r3 = record_on(attr);
  ASSERT_TRUE(r3);
  EXPECT_EQ(71u, r3->size) << "a write after the truncate, not recorded";
  ASSERT_EQ(0, w1->close(dpp, 0));
  ASSERT_EQ(0, w2->close(dpp, 0));
}

/* §4.2 item 5:  a close whose publish would exceed a quota discards its
 * writes and returns EDQUOT;  the object is as it was.  Under the quota,
 * the next one publishes.  The bucket's own quota, then a user quota of a
 * real owner, on a bucket of its own */
TEST_F(FSIORados, AClosePastQuotaDiscards)
{
  const auto* dpp = env->dpp.get();
  auto check = [&] {
    ASSERT_EQ(0, put("q", "before"));
    auto w = open("q", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 0, {std::string(64 * 1024, 'x')}));
    EXPECT_EQ(-EDQUOT, w->close(dpp, 0));
    auto r = open("q", false);
    ASSERT_TRUE(r);
    std::string got(16, '\0');
    struct iovec iov{got.data(), got.size()};
    uint64_t n = 0;
    ASSERT_EQ(0, r->preadv(&iov, 1, 0, &n, 0));
    EXPECT_EQ("before", got.substr(0, n));
    ASSERT_EQ(0, r->close(dpp, 0));
    auto s = open("q", true);
    ASSERT_TRUE(s);
    ASSERT_EQ(0, write(s, 0, {"small"}));
    EXPECT_EQ(0, s->close(dpp, 0)) << "under the quota";
  };
  {
    SCOPED_TRACE("bucket quota");
    bucket->get_info().quota.enabled = true;
    bucket->get_info().quota.max_size = 32 * 1024;	// RGW rounds to 4 KiB
    ASSERT_EQ(0, bucket->put_info(dpp, false, ceph::real_time(), null_yield));
    check();
  }
  {
    SCOPED_TRACE("user quota");
    const rgw_user uid{"", "fsio-quota-" +
		       gen_rand_alphanumeric_lower(g_ceph_context, 8)};
    auto user = env->driver->get_user(uid);
    user->get_info().display_name = "fsio quota test";
    user->get_info().quota.user_quota.enabled = true;
    user->get_info().quota.user_quota.max_size = 32 * 1024;
    ASSERT_EQ(0, user->store_user(dpp, null_yield, true));
    std::unique_ptr<rgw::sal::Bucket> theirs;
    rgw_bucket b;
    b.name = "fsio-quota-" + gen_rand_alphanumeric_lower(g_ceph_context, 12);
    env->driver->load_bucket(dpp, b, &theirs, null_yield);
    ASSERT_NE(nullptr, theirs);
    rgw::sal::Bucket::CreateParams params;
    params.owner = uid;
    params.zonegroup_id = env->site.get_zonegroup().get_id();
    params.placement_rule = env->site.get_zonegroup().default_placement;
    params.zone_placement = rgw::find_zone_placement(
      dpp, env->site.get_zone_params(), params.placement_rule);
    ASSERT_EQ(0, theirs->create(dpp, params, null_yield));
    std::swap(bucket, theirs);
    const ACLOwner was = owner;
    owner.id = uid;
    check();
    owner = was;
    std::swap(bucket, theirs);
    static_cast<rgw::sal::RadosStore*>(env->driver)->getRados()->fsio_purge(
      dpp, theirs->get_info(), null_yield);
    EXPECT_EQ(0, theirs->remove(dpp, true, null_yield));
    EXPECT_EQ(0, user->remove_user(dpp, null_yield));
  }
}

/* §6.2:  a Swift container that keeps versions is not served:  the
 * bucket's gate declines it */
TEST_F(FSIORados, SwiftVersioningIsNotServed)
{
  ASSERT_TRUE(bucket->have_fsio());
  bucket->get_info().swift_versioning = true;
  bucket->get_info().swift_ver_location = "archive";
  ASSERT_EQ(0, bucket->put_info(env->dpp.get(), false, ceph::real_time(),
				null_yield));
  EXPECT_FALSE(bucket->have_fsio());
  EXPECT_FALSE(bucket->fsio());
}

/* §6.1:  a bucket whose objects are encrypted by default is not written:
 * ENXIO to a create and to a write open;  read as ever */
TEST_F(FSIORadosGC, AnEncryptingBucketIsNotWritten)
{
  const auto* dpp = env->dpp.get();
  using FO = rgw::sal::Object::FSIOObject;
  ASSERT_EQ(0, put("plain", "before"));
  const RGWBucketEncryptionConfig conf{"AES256"};
  encode(conf, bucket->get_attrs()[RGW_ATTR_BUCKET_ENCRYPTION_POLICY]);
  const std::vector<std::pair<std::string, uint32_t>> opens{
    {"plain", FO::OPEN_FLAG_WRITE},
    {"new", FO::OPEN_FLAG_WRITE | FO::OPEN_FLAG_CREATE},
    {"new", FO::OPEN_FLAG_CREATE}};
  for (const auto& [key, flags] : opens) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, h] = fsio_open(obj.get(), dpp, flags);
    EXPECT_EQ(-ENXIO, r) << key << ", flags " << flags;
  }
  auto rd = open("plain", false);
  ASSERT_TRUE(rd);
  EXPECT_EQ(-ENXIO, rd->begin_write(dpp, FO::WRITE_FLAG_NONE, nullptr));
  ASSERT_EQ(0, rd->close(dpp, 0));
}

/* a multipart upload's object rewritten over FSIO is not a multipart object
 * any longer:  its parts are its source's, gone with it.  A GET of part 1 is
 * of the whole object, as for any object not multipart;  of another part,
 * InvalidPart;  it has no parts count, lists no parts, and a fetch's ETag
 * check takes its ETag as a whole object's */
TEST_F(FSIORadosGC, RewrittenMultipartHasNoParts)
{
  const auto* dpp = env->dpp.get();
  const std::vector<std::string> parts{pattern(5 * MiB, 1), pattern(5 * MiB, 2)};
  ASSERT_EQ(0, multipart_object(*bucket, owner, "mp", parts));
  auto w = open("mp", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"Z"}));
  ASSERT_EQ(0, w->close(dpp, 0));
  auto want = parts[0] + parts[1];
  want[0] = 'Z';
  auto part = [&](int n, std::string* got, std::optional<int>* count) {
    auto obj = bucket->get_object(rgw_obj_key("mp"));
    auto rop = obj->get_read_op();
    rop->params.part_num = &n;
    if (int r = rop->prepare(null_yield, dpp); r < 0) {
      return r;
    }
    *count = rop->params.parts_count;
    struct Collect : RGWGetDataCB {
      std::string data;
      int handle_data(ceph::buffer::list& bl, off_t ofs, off_t len) override {
	data.append(bl.c_str() + ofs, len);
	return 0;
      }
    } c;
    const int r = rop->iterate(dpp, 0, obj->get_size() - 1, &c, null_yield);
    *got = std::move(c.data);
    return r;
  };
  std::string got;
  std::optional<int> count;
  ASSERT_EQ(0, part(1, &got, &count));
  EXPECT_EQ("same", diff(got, want, parts[0])) << "part 1:  its source's";
  EXPECT_FALSE(count) << "a parts count of " << count.value_or(0);
  EXPECT_EQ(-ERR_INVALID_PART, part(2, &got, &count)) << "part 2:  its source's";
  {
    auto obj = bucket->get_object(rgw_obj_key("mp"));
    auto rop = obj->get_read_op();
    ASSERT_EQ(0, rop->prepare(null_yield, dpp));
    EXPECT_FALSE(rop->params.parts_count) << "x-amz-mp-parts-count";
    int listed = 0, next = 0;
    bool truncated = false;
    ASSERT_EQ(0, obj->load_obj_state(dpp, null_yield));	// as GetObjectAttributes
    EXPECT_EQ(0, obj->list_parts(dpp, g_ceph_context, 100, 0, &next,
				 &truncated,
				 [&](const rgw::sal::Object::Part&) {
				   ++listed;
				   return 0;
				 }, null_yield));
    EXPECT_EQ(0, listed) << "GetObjectAttributes' parts";
  }
  {
    ceph::buffer::list mbl;
    const auto head = head_of("mp");
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &mbl), nullptr,
		  ceph::async::use_blocked);
    rgw::putobj::etag_verifier_ptr v;
    ASSERT_EQ(0, rgw::putobj::create_etag_verifier(dpp, g_ceph_context,
						    nullptr, mbl, std::nullopt,
						    v));
    EXPECT_TRUE(dynamic_cast<rgw::putobj::ETagVerifier_Atomic*>(v.get()))
      << "a multipart ETag computed for a whole object's";
  }
}

/* radosgw-admin's bucket radoslist names every object of a published
 * object, its head among them, so rgw-orphan-list reports none of them;
 * and not a hole, which rgw-gap-list would report missing */
TEST_F(FSIORadosGC, RadosListNamesAPublishedObject)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 16 * MiB, {"far"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  const auto cmd = fmt::format("bin/radosgw-admin bucket radoslist --bucket={} "
			       "2>/dev/null", bucket->get_name());
  std::set<std::string> listed;
  {
    std::unique_ptr<FILE, decltype(&pclose)> p(popen(cmd.c_str(), "r"), pclose);
    ASSERT_TRUE(p) << cmd;
    char line[1024];
    while (fgets(line, sizeof(line), p.get())) {
      std::string l(line);
      while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) {
	l.pop_back();
      }
      listed.insert(l);
    }
  }
  EXPECT_TRUE(listed.contains(head_of("obj").oid)) << "its head";
  const auto m = [&] {
    ceph::buffer::list bl;
    const auto head = head_of("obj");
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &bl), nullptr,
		  ceph::async::use_blocked);
    RGWObjManifest x;
    auto it = bl.cbegin();
    decode(x, it);
    return x;
  }();
  ASSERT_FALSE(m.fsio_holes().empty());
  const auto chunks = chunks_of("obj");
  ASSERT_EQ(5u, chunks.size());
  size_t i = 0;
  for (auto it = m.obj_begin(env->dpp.get()); it != m.obj_end(env->dpp.get());
       ++it, ++i) {
    EXPECT_EQ(!it.is_hole(), listed.contains(chunks[i].oid))
      << "stripe " << i << (it.is_hole() ? ", a hole" : "");
  }
}

/* §4.3 (2026-12-30):  radoslist names every object of the bucket that FSIO
 * keeps and no bucket index does:  a session's shadow, content kept for a
 * reader, of an object replaced and of a version rewritten.  An object nothing
 * names, as a dead gateway's late write leaves, is all that rgw-orphan-list
 * reports of it */
TEST_F(FSIORadosGC, RadosListNamesWhatFSIOKeeps)
{
  const auto* dpp = env->dpp.get();
  using FO = rgw::sal::Object::FSIOObject;
  std::vector<std::unique_ptr<FO>> held, sessions;
  auto session = [&](const std::string& key) {	// a shadow, written to
    auto w = open(key, true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 16 * MiB, {"far"}));
    ASSERT_EQ(0, w->commit(dpp, 0));
    sessions.push_back(std::move(w));
  };
  /* unversioned */
  ASSERT_EQ(0, put("replaced", pattern(9 * MiB, 1)));
  held.push_back(open("replaced", false));
  ASSERT_TRUE(held.back());
  ASSERT_EQ(0, put("replaced", pattern(9 * MiB, 2)));
  ASSERT_EQ(0, put("written", pattern(9 * MiB, 3)));
  ASSERT_NO_FATAL_FAILURE(session("written"));
  /* versioned */
  set_versioning(BUCKET_VERSIONED);
  std::string inst;
  ASSERT_EQ(0, put("v-rewritten", pattern(9 * MiB, 4), &inst));
  held.push_back(open("v-rewritten", false));
  ASSERT_TRUE(held.back());
  ASSERT_EQ(0, rados()->rewrite_obj(bucket->get_info(),
				    rgw_obj(bucket->get_key(),
					    rgw_obj_key("v-rewritten", inst)),
				    dpp, null_yield));
  ASSERT_EQ(0, put("v-written", pattern(9 * MiB, 5)));
  ASSERT_NO_FATAL_FAILURE(session("v-written"));
  /* and one nothing names */
  const auto pool = head_of("replaced").pool;
  const auto stray = cls_rgw_fsio_clone_name(
    bucket->get_marker(), 'd', cls_rgw_fsio_id{1, 2}, head_of("replaced").oid);
  auto sioc = ioc_of(pool);
  sioc.set_key(head_of("replaced").oid);
  neo().execute(neorados::Object{stray}, sioc,
		neorados::WriteOp{}.create(true), ceph::async::use_blocked);

  auto lines = [](const std::string& cmd) {
    std::set<std::string> v;
    std::unique_ptr<FILE, decltype(&pclose)> p(popen(cmd.c_str(), "r"), pclose);
    EXPECT_TRUE(p) << cmd;
    char line[1024];
    while (p && fgets(line, sizeof(line), p.get())) {
      std::string l(line);
      l.erase(l.find_last_not_of("\r\n") + 1);
      v.insert(l);
    }
    return v;
  };
  /* the bucket's objects in the pool */
  std::set<std::string> there;
  size_t fsios = 0;
  {
    librados::IoCtx ioctx;
    ASSERT_EQ(0, rgw_init_ioctx(dpp, rados()->get_rados_handle(), pool, ioctx));
    for (auto i = ioctx.nobjects_begin(); i != ioctx.nobjects_end(); ++i) {
      const std::string& oid = i->get_oid();
      if (oid.starts_with(bucket->get_marker() + "_") ||
	  oid.starts_with(bucket->get_marker() + "~")) {
	there.insert(oid);
	fsios += oid.find("~fsio_") != std::string::npos;
      }
    }
  }
  ASSERT_TRUE(there.contains(stray));
  ASSERT_LT(8u, fsios) << "two shadows and two kept clones, as the test needs";
  for (const auto& cmd : {
	 fmt::format("bin/radosgw-admin bucket radoslist --bucket={} 2>/dev/null",
		     bucket->get_name()),
	 std::string("bin/radosgw-admin bucket radoslist 2>/dev/null")}) {
    SCOPED_TRACE(cmd);
    const auto listed = lines(cmd);
    for (const auto& oid : there) {
      EXPECT_EQ(oid != stray, listed.contains(oid)) << oid;
    }
  }
  /* rgw-gap-list's form:  objects' own, no shadow's */
  for (const auto& l : lines(fmt::format(
	 "bin/radosgw-admin bucket radoslist --bucket={} --rgw-obj-fs=@@ "
	 "2>/dev/null", bucket->get_name()))) {
    EXPECT_NE(std::string::npos, l.find("@@")) << l;
  }
  /* the tool */
  char dir[] = "/tmp/fsio-orphans.XXXXXX";
  ASSERT_TRUE(mkdtemp(dir));
  const auto found = lines(fmt::format(
    "b=$PWD; s=$(readlink -f ../src/rgw/rgw-orphan-list); c=$(readlink -f "
    "\"$CEPH_CONF\"); cd {} && PATH=$b/bin:$PATH CEPH_CONF=\"-c $c\" $s {} {} "
    ">log 2>&1; cat orphan-list-*.out", dir, pool.name, dir));
  std::set<std::string> of_bucket;
  std::set_intersection(found.begin(), found.end(), there.begin(), there.end(),
			std::inserter(of_bucket, of_bucket.end()));
  EXPECT_EQ(std::set<std::string>{stray}, of_bucket) << "see " << dir;
  if (!HasFailure()) {
    std::filesystem::remove_all(dir);
  }
  for (auto& f : held) {
    EXPECT_EQ(0, f->close(dpp, 0));
  }
  for (auto& f : sessions) {
    EXPECT_EQ(0, f->close(dpp, FO::CLOSE_FLAG_DISCARD));
  }
  neo().execute(neorados::Object{stray}, sioc, neorados::WriteOp{}.remove(),
		ceph::async::use_blocked);
}

/* §2.7:  the publish takes its size from the chunks */
TEST_F(FSIORadosGC, TruncatedThenPublished)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 5 * MiB, 0));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("same", diff(now, a.substr(0, 5 * MiB), a));
}

/* §3.5:  an S3 PUT that lands while the shadow is open is replaced by
 * the publish, last writer wins;  the PUT's tail goes to GC */
TEST_F(FSIORadosGC, PublishAfterAnS3PutWins)
{
  const auto a = pattern(9 * MiB, 1), b = pattern(9 * MiB, 2);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, put("obj", b));
  const auto hb = head_info("obj");
  const auto b_tail = tail_of("obj");
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  auto want = a;
  want[4 * MiB] = 'Z';
  EXPECT_EQ("same", diff(now, want, b));
  ASSERT_EQ(0, gc_pass());
  for (const auto& o : b_tail) {
    EXPECT_FALSE(bytes_of(o)) << "the PUT's tail was kept:  " << o.oid;
  }
  (void)hb;
}

/* W21:  a publish whose reply is lost after it applied decides as the
 * expirer would:  published, the replaced content sent to GC once, the
 * hint gone */
TEST_F(FSIORadosGC, AmbiguousPublishDecidesAsTheExpirer)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  const auto ha = head_info("obj");
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  rados_fsio(w)->lose_publish_reply(true);
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]);
  EXPECT_EQ(0, open_hints(head_of("obj"), h,
			      cls_rgw_fsio_hint_target::HEAD,
			      cls_rgw_fsio_hint_kind::PUBLISH));
  EXPECT_EQ(1u, gc_entries(ha.tag).size()) << "the replaced content's GC";
}

/* with no override, the store reads the feature from the zonegroup, which
 * fsio_validate.rs's rados-fsio step enables */
TEST_F(FSIORadosGC, FeatureFollowsTheZonegroup)
{
  EXPECT_TRUE(rados()->gc_manifest_enabled());
}

/* the driver's step 8b:  the publish flag in RGW's head write (FSIO
 * design §3.5).  The test is the publisher:  a raw writer that constructs
 * and freezes a shadow, then RGW's head write with the publish spec */
class FSIORadosPublish : public FSIORadosGC {
protected:
  static constexpr uint64_t PUBLISHER = 999997;
  cls_rgw_fsio_handle ph;
  cls_rgw_fsio_id shadow;
  RGWObjManifest source;

  /* join as writer, then construct (the head clone is fsio_construct's,
   * §4.1), ready;  the shadow's chunk 1 changed at its first byte */
  void construct_shadow(const std::string& key) {
    const auto head = head_of(key);
    ph = cls_rgw_fsio_handle{rados()->fsio_incarnation(), PUBLISHER};
    cls_rgw_fsio_join_op in;
    in.caller = ph;
    in.seq = 1;
    in.writer = true;
    in.nonce = 1;
    in.counter_seed = 1;
    in.marker = bucket->get_marker();
    cls_rgw_fsio_join_ret jret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, &jret));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(op),
		  ceph::async::use_blocked);
    ASSERT_FALSE(jret.construct);
    cls_rgw_fsio_construct_op cin;
    cin.caller = ph;
    cin.seq = 2;
    cin.cs = jret.bound;
    cin.marker = bucket->get_marker();
    cls_rgw_fsio_construct_ret ret;
    neorados::WriteOp cop;
    cop.exec(neorados::cls::rgw_fsio::construct(cin, &ret));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(cop),
		  ceph::async::use_blocked);
    ASSERT_TRUE(ret.construct);
    shadow = ret.bound;
    const auto chunks = chunks_of(key);
    for (size_t i = 1; i < chunks.size(); ++i) {
      auto ioc = ioc_of(chunks[i].pool);
      ioc.set_key(chunks[i].loc.empty() ? chunks[i].oid : chunks[i].loc);
      neorados::WriteOp c;
      /* as construction clones:  FSIO's records, the manifest and
       * cls_refcount's tags dropped (§2.4, X16) */
      c.clone_to(clone_of(chunks[i], shadow).oid,
		 {"user.rgw.fsio.", RGW_ATTR_MANIFEST, "refcount"});
      neo().execute(neorados::Object{chunks[i].oid}, ioc, std::move(c),
		    ceph::async::use_blocked);
    }
    write_raw(clone_of(chunks[1], shadow), 0, "Z");
    cls_rgw_fsio_runs_op r;
    r.caller = ph;
    r.cs = shadow;
    r.runs = {cls_rgw_fsio_run{0, chunks.size() - 1}};
    neorados::WriteOp rop;
    rop.exec(neorados::cls::rgw_fsio::ready(r));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(rop),
		  ceph::async::use_blocked);
    ceph::buffer::list mbl;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &mbl),
		  nullptr, ceph::async::use_blocked);
    auto it = mbl.cbegin();
    decode(source, it);
  }
  /* the last writer's leave:  the shadow frozen for its publisher */
  bool freeze(const std::string& key) {
    const auto head = head_of(key);
    cls_rgw_fsio_leave_op in;
    in.caller = ph;
    in.seq = 3;
    in.cs = shadow;
    in.writer = true;
    cls_rgw_fsio_leave_ret ret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::leave(in, &ret));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(op),
		  ceph::async::use_blocked);
    return ret.publishing;
  }
  /* RGW's head write, as a publish:  the source manifest under the
   * shadow's id (plan §6.4) */
  int publish(const std::string& key, cls_rgw_fsio_replace_ret* ret) {
    RGWObjectCtx octx(env->driver);
    const rgw_obj obj(bucket->get_key(), rgw_obj_key(key));
    /* atomic, as every PUT is:  without it the head write sets no ID tag
     * and makes no ID-tag guard (prepare_atomic_modification()) */
    octx.set_atomic(obj, true);
    RGWRados::Object target(rados(), bucket->get_info(), octx, obj);
    RGWRados::Object::Write w(&target);
    RGWObjManifest m = source;
    m.set_fsio(shadow);
    const fsio_publish_spec spec{ph, shadow, {}};
    ceph::real_time mtime = ceph::real_clock::now();
    const std::string tag = gen_rand_alphanumeric(g_ceph_context, 16);
    w.meta.manifest = &m;
    w.meta.flags = PUT_OBJ_CREATE;
    w.meta.mtime = &mtime;
    w.meta.ptag = &tag;
    w.meta.owner = owner;
    w.meta.bucket_owner = bucket->get_owner();
    w.meta.fsio_publish = &spec;
    w.meta.fsio_published = ret;
    std::map<std::string, ceph::buffer::list> attrs;
    ceph::buffer::list etag;
    etag.append("published");
    attrs[RGW_ATTR_ETAG] = etag;
    req_context rctx{env->dpp.get(), null_yield, nullptr};
    jspan_context trace(false, false);
    return w.write_meta(9 * MiB, 9 * MiB, attrs, rctx, trace);
  }
};

/* the publish replaces the head with the shadow's content:  the reply
 * keeps the tail and the replaced content is born drained, its leaf
 * clone holding it, no GC entry sent;  the head left with no FSIO
 * records;  and a GET reads the shadow's chunks through the manifest's
 * id (plan §6.4) */
TEST_F(FSIORadosPublish, HeadWritePublishes)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  const auto ha = head_info("obj");
  construct_shadow("obj");
  ASSERT_TRUE(freeze("obj"));
  cls_rgw_fsio_replace_ret ret;
  ASSERT_EQ(0, publish("obj", &ret));
  EXPECT_TRUE(ret.keep_tail);
  EXPECT_TRUE(ret.born_drained);
  EXPECT_TRUE(gc_entries(ha.tag).empty()) << "GC was sent inside the publish";
  /* §3.5:  with no other FSIO open, the published chunk set has nothing
   * bound and is removed, the head describing it:  an idle head carries
   * no FSIO xattrs */
  auto rec = records_of(head_of("obj"), ph.incarnation);
  EXPECT_FALSE(rec.any_fsio) << "the published head kept FSIO records";
  /* every object the published manifest names, as RGW resolves it */
  for (const auto& c : chunks_of("obj")) {
    EXPECT_TRUE(bytes_of(c)) << "the published manifest names a missing "
			     << c.oid << " (loc " << c.loc << ")";
  }
  /* RGW's read:  the head's state, then each stripe */
  {
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    auto rop = obj->get_read_op();
    ASSERT_EQ(0, rop->prepare(null_yield, env->dpp.get()))
      << "the published head's state";
    EXPECT_EQ(int64_t(9 * MiB), int64_t(obj->get_size()));
    for (const int64_t at : {int64_t(0), int64_t(4 * MiB), int64_t(8 * MiB)}) {
      ceph::buffer::list part;
      EXPECT_LT(0, rop->read(at, at + 9, part, null_yield, env->dpp.get()))
	<< "reading at " << at;
    }
  }
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  auto want = a;
  want[4 * MiB] = 'Z';
  EXPECT_EQ("same", diff(now, want, a));
}

/* plan §6.4:  an S3 copy of a published object puts the head segment's
 * data in its own head and shares the shadow's tail by reference;  it
 * reads the published bytes, and still does once the source is deleted
 * and collected */
TEST_F(FSIORadosPublish, CopyOfAPublishedObject)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  construct_shadow("obj");
  ASSERT_TRUE(freeze("obj"));
  cls_rgw_fsio_replace_ret ret;
  ASSERT_EQ(0, publish("obj", &ret));
  auto want = a;
  want[4 * MiB] = 'Z';
  {
    RGWObjectCtx sctx(env->driver), dctx(env->driver);
    auto info = bucket->get_info();
    const rgw_obj src(bucket->get_key(), rgw_obj_key("obj"));
    const rgw_obj dst(bucket->get_key(), rgw_obj_key("copy"));
    std::map<std::string, ceph::buffer::list> attrs;
    jspan_context trace(false, false);
    ceph::real_time mtime;
    ASSERT_EQ(0, rados()->copy_obj(sctx, dctx, owner, rgw_user(), nullptr,
				   rgw_zone_id(), dst, src, info, info,
				   info.placement_rule, nullptr, &mtime, nullptr,
				   nullptr, false, nullptr, nullptr,
				   RGWRados::ATTRSMOD_NONE, false, attrs,
				   RGWObjCategory::Main, 0, ceph::real_time(),
				   nullptr, nullptr, nullptr, nullptr, nullptr,
				   nullptr, env->dpp.get(), null_yield, trace));
  }
  const auto cc = chunks_of("copy");
  ASSERT_EQ(3u, cc.size());
  EXPECT_EQ(head_of("copy").oid, cc[0].oid)
    << "the copy's head segment is not its head object";
  std::string got;
  ASSERT_EQ(0, get("copy", &got));
  EXPECT_EQ("same", diff(got, want, a));
  /* the head's ID tag as RADOS holds it, and as RGW's state reads it:
   * the DELETE's guard compares the two (§3.6, Z7) */
  {
    const auto h = head_of("obj");
    ceph::buffer::list raw;
    neo().execute(neorados::Object{h.oid}, ioc_of(h.pool),
		  neorados::ReadOp{}.get_xattr(RGW_ATTR_ID_TAG, &raw), nullptr,
		  ceph::async::use_blocked);
    RGWObjectCtx ctx(env->driver);
    RGWObjState* st = nullptr;
    RGWObjManifest* m = nullptr;
    ASSERT_EQ(0, rados()->get_obj_state(env->dpp.get(), &ctx,
					bucket->get_info(),
					rgw_obj(bucket->get_key(),
						rgw_obj_key("obj")),
					&st, &m, false, null_yield));
    EXPECT_EQ(raw.to_str(), st->obj_tag.to_str())
      << "raw " << raw.length() << " bytes, state " << st->obj_tag.length();
  }
  ASSERT_EQ(0, remove("obj"));
  ASSERT_EQ(0, gc_pass());
  for (size_t i = 1; i < cc.size(); ++i) {
    EXPECT_TRUE(bytes_of(cc[i])) << "a shared stripe was collected: "
				 << cc[i].oid;
  }
  ASSERT_EQ(0, get("copy", &got));
  EXPECT_EQ("same", diff(got, want, a));
}

/* a publish needs a shadow its publisher froze:  without the freeze the
 * head write fails and the object is unchanged */
TEST_F(FSIORadosPublish, PublishOfANonPublishingShadowFails)
{
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  construct_shadow("obj");
  cls_rgw_fsio_replace_ret ret;
  EXPECT_GT(0, publish("obj", &ret));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("same", diff(now, a, a));
}

/* the driver's step 8d:  the publish's attribute rules (FSIO design
 * §3.5).  The writer is not the bucket's owner, so the ownership
 * setting decides whose object the publish makes */
class FSIORadosAttrs : public FSIORadosGC {
protected:
  const rgw_owner other{rgw_user{"", "fsio-other-writer"}};

  std::unique_ptr<rgw::sal::Object::FSIOObject> open_as(
    const std::string& key, const rgw_owner& who) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(), rgw::sal::Object::FSIOObject::OPEN_FLAG_WRITE, nullptr,
      &who);
    EXPECT_EQ(0, r);
    return std::move(fh);
  }
  void set_ownership(rgw::s3::ObjectOwnership o) {
    rgw::s3::OwnershipControls c;
    c.object_ownership = o;
    rgw::sal::Attrs a;
    encode(c, a[RGW_ATTR_OWNERSHIP_CONTROLS]);
    ASSERT_EQ(0, bucket->merge_and_store_attrs(env->dpp.get(), a, null_yield));
  }
  /* an attribute of the head, read raw:  no object state in between */
  std::optional<ceph::buffer::list> head_attr(const std::string& key,
					      const std::string& name) {
    const auto head = head_of(key);
    boost::container::flat_map<std::string, ceph::buffer::list> attrs;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  neorados::ReadOp{}.get_xattrs(&attrs, nullptr), nullptr,
		  ceph::async::use_blocked);
    if (auto i = attrs.find(name); i != attrs.end()) {
      return i->second;
    }
    return std::nullopt;
  }
  void set_head_attr(const std::string& key, const char* name,
		     const std::string& v) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    ceph::buffer::list bl;
    bl.append(v);
    ASSERT_EQ(0, obj->modify_obj_attrs(name, bl, null_yield, env->dpp.get()));
  }
  /* the head's tags as S3 writes them:  one tag, "k" = v */
  static ceph::buffer::list tags(const std::string& v) {
    RGWObjTags t;
    t.add_tag("k", v);
    ceph::buffer::list bl;
    t.encode(bl);
    return bl;
  }
  void set_tags(const std::string& key, const std::string& v) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto bl = tags(v);
    ASSERT_EQ(0, obj->modify_obj_attrs(RGW_ATTR_TAGS, bl, null_yield,
				       env->dpp.get()));
  }
  static std::string tag_value(const ceph::buffer::list& bl) {
    RGWObjTags t;
    auto it = bl.cbegin();
    t.decode(it);
    auto i = t.get_tags().find("k");
    return i == t.get_tags().end() ? std::string{} : i->second;
  }
  std::optional<rgw_owner> acl_owner(const std::string& key) {
    auto bl = head_attr(key, RGW_ATTR_ACL);
    if (!bl) {
      return std::nullopt;
    }
    RGWAccessControlPolicy policy;
    auto it = bl->cbegin();
    decode(policy, it);
    return policy.get_owner().id;
  }
  /* a RADOS object's mtime, as the OSD recorded it */
  ceph::real_time rados_mtime(const rgw_raw_obj& raw) {
    uint64_t size = 0;
    ceph::real_time mtime;
    neorados::ReadOp op;
    op.stat(&size, &mtime);
    neo().execute(neorados::Object{raw.oid}, ioc_of(raw.pool), std::move(op),
		  nullptr, ceph::async::use_blocked);
    return mtime;
  }
  /* the mtime, in ns, an opaque ETag carries:  "mtime-<ns>-req-<id>" */
  static uint64_t etag_mtime_ns(const std::string& etag) {
    const std::string pfx = "mtime-";
    const auto end = etag.find("-req-");
    if (!etag.starts_with(pfx) || end == std::string::npos) {
      return 0;
    }
    return std::stoull(etag.substr(pfx.size(), end - pfx.size()));
  }
  static uint64_t ns_of(ceph::real_time t) {
    const auto ts = ceph::real_clock::to_timespec(t);
    return uint64_t(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
  }
  /* a write of one byte by a writer opened as who, published */
  void publish_as(const std::string& key, const rgw_owner& who) {
    auto w = open_as(key, who);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
    ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  }
  /* the writer_identity a handle's record holds for its shadow */
  std::string identity_of(const std::string& key,
			  const cls_rgw_fsio_handle& h) {
    auto rec = records_of(head_of(key), h.incarnation);
    if (!rec.opens) {
      return "(no record)";
    }
    auto ho = rec.opens->handles.find(h.handle);
    if (ho == rec.opens->handles.end()) {
      return "(no handle)";
    }
    for (const auto& [id, c] : ho->second.chunk_sets) {
      if (c.writers) {
	return c.writer_identity;
      }
    }
    return "(not a writer)";
  }
};

/* §3.5 item 6, Y16:  a write open records its identity, at the open or
 * at a reader's begin_write();  a later write open with another identity
 * replaces it */
TEST_F(FSIORadosAttrs, WriterRecordsItsIdentity)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  const rgw_owner third{rgw_user{"", "fsio-third-writer"}};
  auto w = open_as("obj", other);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  EXPECT_EQ(to_string(other), identity_of("obj", h));
  ASSERT_EQ(0, w->begin_write(env->dpp.get(), 0, &third));
  EXPECT_EQ(to_string(third), identity_of("obj", h));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  ASSERT_EQ(0, r->begin_write(env->dpp.get(), 0, &other));
  EXPECT_EQ(to_string(other), identity_of("obj", rados_fsio(r)->handle()));
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* DECISIONS 2026-12-22, W4:  the publish's mtime passes the session's
 * record and the head:  max(now, its last write + 1 ns, the record's +
 * 1 ns), above the head's */
TEST_F(FSIORadosAttrs, PublishPassesTheRecord)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  const auto head0 = rados_mtime(head_of("obj"));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"A"}));
  ASSERT_EQ(0, write(w, 1, {"B"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  auto p = w->last_publish();
  ASSERT_TRUE(p);
  EXPECT_TRUE(p->sole_recorder);
  EXPECT_GT(p->published, head0);
  EXPECT_EQ(rados_mtime(head_of("obj")), p->published);
}

/* §4.6, A.5:  a publish records its alias's inputs:  the head's mtime it
 * published, the head's before it, and whether the session's record named
 * it its only recorder (DECISIONS 2026-12-22, W4 row 3):  a handle that
 * wrote and closed first is another recorder, one that opened to write and
 * never wrote is not */
/* stage 4 (§4.6), the read gate:  through the gateway's write path, a
 * first write below the published size records the session overwriting;
 * an appender's later write below it sends fsio_overwrite first */
TEST_F(FSIORadosAttrs, OverwriteIsRecorded)
{
  auto recorded = [&](const std::string& key) {
    auto rec = records_of(head_of(key), 0);
    if (!rec.hdr || !rec.hdr->cur_shadow) {
      return false;
    }
    const auto* e = entry_of(*rec.hdr, *rec.hdr->cur_shadow);
    return e && e->shadow && e->shadow->overwrite_identity.has_value();
  };
  /* increment 2:  the view a stat installs carries it */
  auto view_overwrite = [&](const std::string& key) {
    struct stat st{};
    rgw::sal::FSIOView v;
    EXPECT_EQ(0, bucket->fsio()->stat_view(env->dpp.get(), rgw_obj_key(key),
					    &st, nullptr, &v, 0));
    return v.overwrite;
  };
  const auto size = MiB;
  ASSERT_EQ(0, put("over", pattern(size, 1)));
  EXPECT_FALSE(view_overwrite("over"));
  {
    auto w = open("over", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 0, {"A"}));
    EXPECT_TRUE(recorded("over")) << "a first write below the size";
    const auto g = view_overwrite("over");
    ASSERT_TRUE(g) << "the view carries it";
    EXPECT_FALSE(g->session.empty());
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
    EXPECT_FALSE(recorded("over")) << "lifted at the publish";
    EXPECT_FALSE(view_overwrite("over"));
  }
  ASSERT_EQ(0, put("app", pattern(size, 1)));
  {
    auto w = open("app", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, size, {"B"}));
    EXPECT_FALSE(recorded("app")) << "an append";
    ASSERT_EQ(0, write(w, 7, {"C"}));
    EXPECT_TRUE(recorded("app")) << "a later write below the size";
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  }
}

TEST_F(FSIORadosAttrs, PublishRecordsTheAliasInputs)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  {
    auto w = open("obj", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 0, {"A"}));
    const auto before = rados_mtime(head_of("obj"));
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
    auto p = w->last_publish();
    ASSERT_TRUE(p);
    EXPECT_EQ(before, p->prior);
    EXPECT_EQ(rados_mtime(head_of("obj")), p->published);
    EXPECT_TRUE(p->sole_recorder) << "its own close's barrier counted";
  }
  {
    /* D-13:  its session's shadow a finalize's, as the class marks one:  a dead
     * writer's writes are in it, whoever the record names */
    auto w = open("obj", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 0, {"A"}));
    const auto head = head_of("obj");
    auto rec = records_of(head, 0);
    ASSERT_TRUE(rec.hdr && rec.hdr->cur_shadow);
    bool marked = false;
    for (auto& e : rec.hdr->chunk_sets) {
      if (e.id == *rec.hdr->cur_shadow && e.shadow) {
	EXPECT_FALSE(e.shadow->finalized) << "a writer's own";
	marked = e.shadow->finalized = true;
      }
    }
    ASSERT_TRUE(marked);
    ceph::buffer::list bl;
    encode(*rec.hdr, bl);
    neorados::WriteOp op;
    op.setxattr("user.rgw.fsio.hdr", std::move(bl));
    boost::system::error_code ec;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(op),
		  ceph::async::use_blocked[ec]);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
    auto p = w->last_publish();
    ASSERT_TRUE(p);
    EXPECT_FALSE(p->sole_recorder) << "an alias over a dead writer's writes";
  }
  {
    auto w1 = open("obj", true);
    auto w2 = open("obj", true);
    ASSERT_TRUE(w1 && w2);
    ASSERT_EQ(0, write(w1, 0, {"B"}));
    ASSERT_EQ(0, write(w2, 1, {"C"}));
    ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
    /* the joining writer's record reached the shadow head, not data chunk
     * 0's clone, whose name is the 'd' role's (the head published has no
     * inline data:  the shadow head is 'a') */
    {
      const auto hr = records_of(head_of("obj"), 0);
      ASSERT_TRUE(hr.hdr && hr.hdr->cur_shadow);
      const auto rec = record_of("obj", *hr.hdr->cur_shadow);
      ASSERT_TRUE(rec);
      EXPECT_TRUE(rec->recorder) << "w2's record update is not on it";
    }
    ASSERT_EQ(0, w1->close(env->dpp.get(), 0));
    auto p = w1->last_publish();
    ASSERT_TRUE(p);
    EXPECT_FALSE(p->sole_recorder) << "another handle wrote and closed first";
  }
  {
    auto w1 = open("obj", true);
    auto w2 = open("obj", true);
    ASSERT_TRUE(w1 && w2);
    ASSERT_EQ(0, write(w1, 0, {"D"}));
    ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
    ASSERT_EQ(0, w1->close(env->dpp.get(), 0));
    auto p = w1->last_publish();
    ASSERT_TRUE(p);
    EXPECT_TRUE(p->sole_recorder) << "a writer that never wrote counted";
  }
}

/* §3.5, X14:  the owner and ACL a PUT by the writer without ACL headers
 * gets, under each ownership setting */
TEST_F(FSIORadosAttrs, PublishOwnerFollowsObjectWriter)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_ownership(rgw::s3::ObjectOwnership::ObjectWriter);
  publish_as("obj", other);
  EXPECT_EQ(std::optional<rgw_owner>(other), acl_owner("obj"));
}

TEST_F(FSIORadosAttrs, PublishOwnerFollowsBucketOwnerEnforced)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_ownership(rgw::s3::ObjectOwnership::BucketOwnerEnforced);
  publish_as("obj", other);
  EXPECT_EQ(std::optional<rgw_owner>(bucket->get_owner()), acl_owner("obj"));
}

/* without the bucket-owner-full-control canned ACL, which a publish never
 * has, BucketOwnerPreferred keeps the writer */
TEST_F(FSIORadosAttrs, PublishOwnerFollowsBucketOwnerPreferred)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_ownership(rgw::s3::ObjectOwnership::BucketOwnerPreferred);
  publish_as("obj", other);
  EXPECT_EQ(std::optional<rgw_owner>(other), acl_owner("obj"));
}

/* Y18, C1:  tags set on the head after the writer opened survive the
 * publish:  the shadow head's older tags are not written over them */
TEST_F(FSIORadosAttrs, PublishKeepsTheHeadsCurrentTags)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_tags("obj", "at-open");
  auto w = open_as("obj", other);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  set_tags("obj", "at-publish");
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  auto t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("at-publish", tag_value(*t));
}

/* §3.5, C1:  a tag write between the publish's read of the tags and its
 * head write fails that try with ECANCELED;  the next try reads again,
 * and the tags kept are the ones that try evaluated */
TEST_F(FSIORadosAttrs, PublishRetriesOnATagWrite)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_tags("obj", "first");
  auto w = open_as("obj", other);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  std::vector<std::string> evaluated;
  rados_fsio(w)->after_tags_read([&] (const ceph::buffer::list& bl) {
    evaluated.push_back(tag_value(bl));
    if (evaluated.size() == 1) {
      set_tags("obj", "second");
    }
  });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  ASSERT_EQ(2u, evaluated.size());
  EXPECT_EQ("first", evaluated[0]);
  EXPECT_EQ("second", evaluated[1]);
  auto t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("second", tag_value(*t));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]);
}

/* §3.5:  the replication status does not carry over, as a copy's
 * source's does not;  the expiry is kept on unreplaced content (§3.5's
 * table, R10) */
TEST_F(FSIORadosAttrs, PublishDropsPerVersionAttributes)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  {
    /* RGW decodes it as it sets it */
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    ceph::buffer::list bl;
    encode(ceph::real_clock::now() + std::chrono::hours(1), bl);
    ASSERT_EQ(0, obj->modify_obj_attrs(RGW_ATTR_DELETE_AT, bl, null_yield,
				       env->dpp.get()));
  }
  set_head_attr("obj", RGW_ATTR_OBJ_REPLICATION_STATUS, "COMPLETED");
  publish_as("obj", other);
  EXPECT_TRUE(head_attr("obj", RGW_ATTR_DELETE_AT)) << "kept (R10)";
  EXPECT_FALSE(head_attr("obj", RGW_ATTR_OBJ_REPLICATION_STATUS));
  EXPECT_TRUE(head_attr("obj", RGW_ATTR_ACL));
}

/* §3.5:  a published object is not appendable:  an S3 append would
 * write under the manifest's prefix and merge into the pseudo-manifest */
TEST_F(FSIORadosAttrs, PublishDropsAppendPartNum)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_head_attr("obj", RGW_ATTR_APPEND_PART_NUM, "1");
  ASSERT_TRUE(head_attr("obj", RGW_ATTR_APPEND_PART_NUM));
  publish_as("obj", other);
  EXPECT_FALSE(head_attr("obj", RGW_ATTR_APPEND_PART_NUM));
}

/* §3.5, E1:  the ETag is the published content's MD5, as an S3 PUT
 * stores it:  bare hex, no trailing NUL */
TEST_F(FSIORadosAttrs, PublishEtagIsTheContentMd5)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  publish_as("obj", other);
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  MD5 hash;
  hash.SetFlags(EVP_MD_CTX_FLAG_NON_FIPS_ALLOW);
  hash.Update(reinterpret_cast<const unsigned char*>(now.data()), now.size());
  std::array<unsigned char, CEPH_CRYPTO_MD5_DIGESTSIZE> m;
  hash.Final(m.data());
  auto e = head_attr("obj", RGW_ATTR_ETAG);
  ASSERT_TRUE(e);
  EXPECT_EQ(std::string(buf_to_hex(m).data()), e->to_str());
}

/* under rgw_non_md5_etag, RGW's opaque form, with no read */
TEST_F(FSIORadosAttrs, PublishEtagUnderNonMd5)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  g_conf().set_val_or_die("rgw_non_md5_etag", "true");
  publish_as("obj", other);
  g_conf().set_val_or_die("rgw_non_md5_etag", "false");
  auto e = head_attr("obj", RGW_ATTR_ETAG);
  ASSERT_TRUE(e);
  const auto s = e->to_str();
  EXPECT_TRUE(s.starts_with("mtime-")) << s;
  EXPECT_NE(std::string::npos, s.find("-req-")) << s;
}

/* the publish's head write sets the mtime it computed (§3.5, §4.6), the
 * one the opaque ETag is built from:  it had passed it as meta.mtime, an
 * output, so the head took the OSD's now and the ETag named a time no
 * object carried */
TEST_F(FSIORadosAttrs, PublishWritesItsMtime)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  g_conf().set_val_or_die("rgw_non_md5_etag", "true");
  publish_as("obj", other);
  g_conf().set_val_or_die("rgw_non_md5_etag", "false");
  auto e = head_attr("obj", RGW_ATTR_ETAG);
  ASSERT_TRUE(e);
  const auto want = etag_mtime_ns(e->to_str());
  ASSERT_NE(0u, want) << e->to_str();
  EXPECT_EQ(want, ns_of(rados_mtime(head_of("obj"))));
}

/* a publish is a content write:  it sets a new tail tag, as RGW's
 * content writers do, which the head segment's readers compare */
TEST_F(FSIORadosAttrs, PublishSetsATailTag)
{
  ASSERT_EQ(0, put("obj", pattern(100, 1)));
  const auto before = head_attr("obj", RGW_ATTR_TAIL_TAG);
  ASSERT_TRUE(before);
  publish_as("obj", other);
  const auto after = head_attr("obj", RGW_ATTR_TAIL_TAG);
  ASSERT_TRUE(after) << "the publish left the head no tail tag";
  EXPECT_NE(before->to_str(), after->to_str());
}

/* a reader of an object whose content is in its head segment keeps
 * reading across an attribute change:  the change sets a new ID tag but
 * leaves the tail tag, which the segment read compares */
TEST_F(FSIORadosAttrs, ReaderReadsAcrossAnAttributeChange)
{
  const auto a = pattern(100, 1);
  ASSERT_EQ(0, put("obj", a));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  EXPECT_EQ(a, read(fh, 0, 100));
  const auto id0 = head_attr("obj", RGW_ATTR_ID_TAG);
  const auto tail0 = head_attr("obj", RGW_ATTR_TAIL_TAG);
  ASSERT_TRUE(id0 && tail0);
  set_tags("obj", "v1");
  /* the change the guard must tolerate:  a new ID tag, the same tail tag */
  const auto id1 = head_attr("obj", RGW_ATTR_ID_TAG);
  const auto tail1 = head_attr("obj", RGW_ATTR_TAIL_TAG);
  ASSERT_TRUE(id1 && tail1);
  EXPECT_NE(id0->to_str(), id1->to_str()) << "the attribute change left the ID tag";
  EXPECT_EQ(tail0->to_str(), tail1->to_str())
    << "the attribute change moved the tail tag";
  EXPECT_EQ(a, read(fh, 0, 100)) << "an attribute change failed the read";
  EXPECT_FALSE(rados_fsio(fh)->moved_segment());
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §3.9 (DECISIONS 2026-12-05):  S3's in-place attribute writers on a file
 * head in an unversioned FSIO bucket go through fsio_s3_setattrs, guarded
 * on the values the write was computed from */
class FSIORadosS3Attrs : public FSIORadosAttrs {
protected:
  static ceph::buffer::list bl_of(const std::string& v) {
    ceph::buffer::list bl;
    bl.append(v);
    return bl;
  }
  /* S3's tagging write:  guarded on the tags it read */
  int put_tags(const std::string& key, const std::string& v,
	       const rgw::sal::AttrGuard& guard,
	       uint32_t flags = rgw::sal::FLAG_LOG_OP) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto bl = tags(v);
    return obj->modify_obj_attrs(RGW_ATTR_TAGS, bl, null_yield,
				 env->dpp.get(), flags, &guard);
  }
  static rgw::sal::AttrGuard read_tags(const std::optional<ceph::buffer::list>& t) {
    rgw::sal::AttrGuard g;
    g.values[RGW_ATTR_TAGS] = t ? *t : ceph::buffer::list{};
    return g;
  }
  /* the index entry's mtime, once the asynchronous complete lands */
  std::optional<ceph::real_time> listed_mtime(const std::string& key,
					      ceph::real_time want) {
    for (int i = 0; i < 50; ++i) {
      rgw::sal::Bucket::ListParams params;
      params.prefix = key;
      rgw::sal::Bucket::ListResults res;
      EXPECT_EQ(0, bucket->list(env->dpp.get(), params, 1000, res, null_yield));
      std::optional<ceph::real_time> got;
      for (const auto& e : res.objs) {
	if (e.key.name == key) {
	  got = e.meta.mtime;
	}
      }
      if (!got || *got == want) {
	return got;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return want - std::chrono::nanoseconds(1);	// never landed
  }
  bool listed(const std::string& key) {
    rgw::sal::Bucket::ListParams params;
    params.prefix = key;
    rgw::sal::Bucket::ListResults res;
    EXPECT_EQ(0, bucket->list(env->dpp.get(), params, 1000, res, null_yield));
    for (const auto& e : res.objs) {
      if (e.key.name == key) {
	return true;
      }
    }
    return false;
  }
};

/* A.1:  the write lands while the tags are as read;  once they have
 * changed, a write guarded on the old ones returns ECANCELED and changes
 * nothing, not even the ID tag */
TEST_F(FSIORadosS3Attrs, GuardedOnWhatItRead)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  set_tags("obj", "a");
  const auto read = read_tags(head_attr("obj", RGW_ATTR_TAGS));
  ASSERT_EQ(0, put_tags("obj", "b", read));
  auto t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("b", tag_value(*t));
  const auto id = head_attr("obj", RGW_ATTR_ID_TAG);
  EXPECT_EQ(-ECANCELED, put_tags("obj", "c", read)) << "a stale guard";
  t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("b", tag_value(*t));
  EXPECT_EQ(id, head_attr("obj", RGW_ATTR_ID_TAG)) << "a canceled write moved "
    "the ID tag";
}

/* A.2:  an NFS attribute change between the read and the write moves the
 * ID tag but no guarded value, so the write lands, and keeps it */
TEST_F(FSIORadosS3Attrs, AnNfsChangeBetweenDoesNotConflict)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  set_tags("obj", "a");
  const auto read = read_tags(head_attr("obj", RGW_ATTR_TAGS));
  const auto id0 = head_attr("obj", RGW_ATTR_ID_TAG);
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const std::string name = "user.rgw.x-amz-meta-color";
  ASSERT_EQ(0, w->fsetattr(env->dpp.get(), name, bl_of("blue"), 0));
  ASSERT_NE(id0, head_attr("obj", RGW_ATTR_ID_TAG)) << "the NFS change kept "
    "the ID tag:  no race to test";
  EXPECT_EQ(0, put_tags("obj", "b", read));
  auto t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("b", tag_value(*t));
  auto c = head_attr("obj", name);
  ASSERT_TRUE(c) << "the S3 write dropped the NFS change";
  EXPECT_EQ(std::string("blue\0", 5), c->to_str());
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §3.9 step 3, as set_attrs():  a logged change moves the mtime by 1 ns,
 * drops the replication trace, takes a new ID tag and writes no unix
 * field;  the index entry follows */
TEST_F(FSIORadosS3Attrs, LoggedMovesTheMtimeOneNanosecond)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  const auto head = head_of("obj");
  neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		neorados::WriteOp{}.setxattr(RGW_ATTR_OBJ_REPLICATION_TRACE,
					     bl_of("peer")),
		ceph::async::use_blocked);
  const auto m0 = rados_mtime(head);
  const auto id0 = head_attr("obj", RGW_ATTR_ID_TAG);
  ASSERT_EQ(0, put_tags("obj", "b", read_tags(std::nullopt)));
  const auto m1 = rados_mtime(head);
  EXPECT_EQ(m0 + std::chrono::nanoseconds(1), m1);
  EXPECT_FALSE(head_attr("obj", RGW_ATTR_OBJ_REPLICATION_TRACE));
  EXPECT_NE(id0, head_attr("obj", RGW_ATTR_ID_TAG));
  boost::container::flat_map<std::string, ceph::buffer::list> all;
  neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		neorados::ReadOp{}.get_xattrs(&all, nullptr), nullptr,
		ceph::async::use_blocked);
  for (const auto& [k, v] : all) {
    EXPECT_FALSE(k.starts_with("user.rgw.unix")) << k;
  }
  EXPECT_EQ(std::optional<ceph::real_time>(m1), listed_mtime("obj", m1));
}

/* an unlogged change (GET's replication status, restore's) moves none */
TEST_F(FSIORadosS3Attrs, UnloggedLeavesTheMtime)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  const auto head = head_of("obj");
  const auto m0 = rados_mtime(head);
  ASSERT_EQ(0, put_tags("obj", "b", read_tags(std::nullopt), 0));
  EXPECT_EQ(m0, rados_mtime(head));
  auto t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("b", tag_value(*t));
}

/* step 3:  a write computed from a cached state whose mtime another change
 * has since moved is resent at the current mtime + 1 ns, not canceled */
TEST_F(FSIORadosS3Attrs, StaleMtimeIsResent)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto stale = bucket->get_object(rgw_obj_key("obj"));
  ASSERT_EQ(0, stale->load_obj_state(env->dpp.get(), null_yield));
  const auto head = head_of("obj");
  set_head_attr("obj", "user.rgw.x-amz-meta-between", "x");
  const auto m1 = rados_mtime(head);
  rgw::sal::Attrs set;
  set[RGW_ATTR_TAGS] = tags("b");
  const auto guard = read_tags(std::nullopt);
  ASSERT_EQ(0, stale->set_obj_attrs(env->dpp.get(), &set, nullptr, null_yield,
				    rgw::sal::FLAG_LOG_OP, &guard));
  EXPECT_EQ(m1 + std::chrono::nanoseconds(1), rados_mtime(head));
  auto t = head_attr("obj", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("b", tag_value(*t));
}

/* A.1:  a tracking-only head (an S3 DELETE during a session) returns
 * ENOENT, writes nothing, and leaves the deleted object unlisted */
TEST_F(FSIORadosS3Attrs, TrackingOnlyHeadIsNotFound)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"Z"}));
  {
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    auto d = obj->get_delete_op();
    d->params.bucket_owner = bucket->get_owner();
    ASSERT_EQ(0, d->delete_obj(env->dpp.get(), null_yield, 0));	// S3 DELETE
  }
  ASSERT_FALSE(head_attr("obj", RGW_ATTR_ID_TAG)) << "not tracking-only";
  ASSERT_TRUE(records_of(head_of("obj"), 0).hdr) << "no head left";
  ASSERT_FALSE(listed("obj"));
  EXPECT_EQ(-ENOENT, put_tags("obj", "b", read_tags(std::nullopt)));
  EXPECT_FALSE(head_attr("obj", RGW_ATTR_TAGS));
  EXPECT_FALSE(head_attr("obj", RGW_ATTR_ID_TAG));
  EXPECT_FALSE(listed("obj")) << "the deleted object listed again";
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §3.9 (step 4):  each routed writer's guard set, as rgw_op.cc and
 * rgw_restore.cc build it from the op's read.  A change to any one input
 * between the read and the write fails the write with -ECANCELED, nothing
 * written;  read again, it lands.  A writer's set is normative:  these are
 * the names the call sites pass */
struct RoutedWriter {
  const char* name;
  std::vector<const char*> guarded;
  uint32_t flags;
  /* the write, as its call site makes it */
  std::function<int(rgw::sal::Object*, const DoutPrefixProvider*,
		    const rgw::sal::AttrGuard&)> write;
};

class FSIORadosGuardSets : public FSIORadosS3Attrs {
protected:
  static std::vector<RoutedWriter> writers() {
    auto modify = [](const char* attr) {
      return [attr](rgw::sal::Object* o, const DoutPrefixProvider* dpp,
		    const rgw::sal::AttrGuard& g) {
	ceph::buffer::list bl;
	bl.append(fmt::format("new-{}", attr));
	return o->modify_obj_attrs(attr, bl, null_yield, dpp,
				   rgw::sal::FLAG_LOG_OP, &g);
      };
    };
    return {
      {"PutObjectTagging", {RGW_ATTR_ACL, RGW_ATTR_TAGS}, 0,
       modify(RGW_ATTR_TAGS)},
      {"DeleteObjectTagging", {RGW_ATTR_ACL, RGW_ATTR_TAGS}, 0,
       [](rgw::sal::Object* o, const DoutPrefixProvider* dpp,
	  const rgw::sal::AttrGuard& g) {
	 return o->delete_obj_attrs(dpp, RGW_ATTR_TAGS, null_yield, &g);
       }},
      {"PutObjectAcl", {RGW_ATTR_ACL, RGW_ATTR_TAGS}, 0, modify(RGW_ATTR_ACL)},
      {"PutObjectRetention",
       {RGW_ATTR_ACL, RGW_ATTR_TAGS, RGW_ATTR_OBJECT_RETENTION}, 0,
       modify(RGW_ATTR_OBJECT_RETENTION)},
      {"PutObjectLegalHold", {RGW_ATTR_ACL, RGW_ATTR_TAGS}, 0,
       modify(RGW_ATTR_OBJECT_LEGAL_HOLD)},
      {"Swift POST",
       {RGW_ATTR_ACL, RGW_ATTR_TAGS, RGW_ATTR_DELETE_AT,
	RGW_ATTR_OBJECT_RETENTION, RGW_ATTR_OBJECT_LEGAL_HOLD}, 0,
       [](rgw::sal::Object* o, const DoutPrefixProvider* dpp,
	  const rgw::sal::AttrGuard& g) {
	 rgw::sal::Attrs set, rm;
	 set["user.rgw.x-amz-meta-swift"].append("posted");
	 return o->set_obj_attrs(dpp, &set, &rm, null_yield,
				 rgw::sal::FLAG_LOG_OP, &g);
       }},
      {"GET replication status", {RGW_ATTR_OBJ_REPLICATION_STATUS}, 0,
       [](rgw::sal::Object* o, const DoutPrefixProvider* dpp,
	  const rgw::sal::AttrGuard& g) {
	 rgw::sal::Attrs set, rm;
	 set[RGW_ATTR_OBJ_REPLICATION_STATUS].append("COMPLETED");
	 return o->set_obj_attrs(dpp, &set, &rm, null_yield, 0, &g);
       }},
      {"restore status", {RGW_ATTR_RESTORE_STATUS, RGW_ATTR_RESTORE_TYPE}, 0,
       [](rgw::sal::Object* o, const DoutPrefixProvider* dpp,
	  const rgw::sal::AttrGuard& g) {
	 ceph::buffer::list bl;
	 bl.append("new-status");
	 return o->modify_obj_attrs(RGW_ATTR_RESTORE_STATUS, bl, null_yield,
				    dpp, 0, &g);
       }},
    };
  }
  /* a value for a guarded name, encoded as RGW writes it (RGW decodes
   * some on the write path:  the ACL's owner, the expiry, the restore
   * fields);  `n` makes each one distinct */
  static ceph::buffer::list value_of(std::string_view name, int n) {
    using ceph::encode;
    ceph::buffer::list bl;
    if (name == RGW_ATTR_ACL) {
      RGWAccessControlPolicy p;
      ACLOwner o;
      o.id = rgw_user{"", fmt::format("fsio-race-{}", n)};
      p.get_owner() = o;
      encode(p, bl);
    } else if (name == RGW_ATTR_DELETE_AT) {
      /* far ahead:  the expirer has nothing to do */
      encode(ceph::real_time(std::chrono::hours(24 * 365 * 100 + n)), bl);
    } else if (name == RGW_ATTR_RESTORE_STATUS) {
      encode(n % 2 ? rgw::sal::RGWRestoreStatus::RestoreAlreadyInProgress
		   : rgw::sal::RGWRestoreStatus::CloudRestored, bl);
    } else if (name == RGW_ATTR_RESTORE_TYPE) {
      encode(n % 2 ? rgw::sal::RGWRestoreType::Temporary
		   : rgw::sal::RGWRestoreType::Permanent, bl);
    } else {
      bl.append(fmt::format("v{}-{}", n, name));
    }
    return bl;
  }
  void set_value(const std::string& key, const char* name, int n) {
    if (std::string_view(name) == RGW_ATTR_TAGS) {
      set_tags(key, fmt::format("t{}", n));
      return;
    }
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto bl = value_of(name, n);
    ASSERT_EQ(0, obj->modify_obj_attrs(name, bl, null_yield, env->dpp.get()));
  }
  /* an object with a value for every guarded name */
  /* without `locks`, no retention or legal hold, under which an NFS
   * change to user metadata returns EPERM, or a Swift POST's EACCES
   * (A.8) */
  void make(const std::string& key, bool locks = true) {
    ASSERT_EQ(0, put(key, "content"));
    for (const char* n : {RGW_ATTR_ACL, RGW_ATTR_TAGS, RGW_ATTR_DELETE_AT,
			  RGW_ATTR_OBJECT_RETENTION, RGW_ATTR_OBJECT_LEGAL_HOLD,
			  RGW_ATTR_OBJ_REPLICATION_STATUS,
			  RGW_ATTR_RESTORE_STATUS, RGW_ATTR_RESTORE_TYPE}) {
      if (locks || (std::string_view(n) != RGW_ATTR_OBJECT_RETENTION &&
		    std::string_view(n) != RGW_ATTR_OBJECT_LEGAL_HOLD)) {
	set_value(key, n, 0);
      }
    }
  }
  /* the op's read, and the guard its call site builds from it */
  rgw::sal::AttrGuard read(rgw::sal::Object* o, const RoutedWriter& w) {
    EXPECT_EQ(0, o->get_obj_attrs(null_yield, env->dpp.get()));
    std::initializer_list<std::string_view> none{};
    auto g = rgw::sal::AttrGuard::of(o->get_attrs(), none);
    for (auto n : w.guarded) {
      auto i = o->get_attrs().find(n);
      g.values[n] = i == o->get_attrs().end() ? ceph::buffer::list{} : i->second;
    }
    return g;
  }
};

TEST_F(FSIORadosGuardSets, EachInputRacedCancels)
{
  int k = 0;
  for (const auto& w : writers()) {
    const bool swift = std::string_view(w.name) == "Swift POST";
    for (const char* input : w.guarded) {
      const auto key = fmt::format("race-{}", k++);
      make(key, !swift);
      auto obj = bucket->get_object(rgw_obj_key(key));
      const auto g = read(obj.get(), w);
      const auto id0 = head_attr(key, RGW_ATTR_ID_TAG);
      /* another writer's change to this input, after the read */
      set_value(key, input, 1);
      const auto id1 = head_attr(key, RGW_ATTR_ID_TAG);
      EXPECT_EQ(-ECANCELED, w.write(obj.get(), env->dpp.get(), g))
	<< w.name << ", " << input << " changed";
      EXPECT_EQ(id1, head_attr(key, RGW_ATTR_ID_TAG))
	<< w.name << ":  a canceled write moved the ID tag";
      EXPECT_NE(id0, id1);
      /* the op again:  a fresh read, and the write lands;  a Swift POST's
       * user metadata not once the race has locked the version (A.8) */
      const bool locked = swift &&
	(std::string_view(input) == RGW_ATTR_OBJECT_RETENTION ||
	 std::string_view(input) == RGW_ATTR_OBJECT_LEGAL_HOLD);
      auto again = bucket->get_object(rgw_obj_key(key));
      const auto g2 = read(again.get(), w);
      EXPECT_EQ(locked ? -EACCES : 0, w.write(again.get(), env->dpp.get(), g2))
	<< w.name << ", " << input;
    }
  }
}

/* A.2:  an NFS attribute change between the read and the write moves the
 * ID tag and no guarded input:  every routed writer lands */
TEST_F(FSIORadosGuardSets, AnNfsChangeBetweenLandsForEachWriter)
{
  int k = 0;
  for (const auto& w : writers()) {
    const auto key = fmt::format("nfs-{}", k++);
    make(key, false);
    auto obj = bucket->get_object(rgw_obj_key(key));
    const auto g = read(obj.get(), w);
    auto fh = open(key, true);
    ASSERT_TRUE(fh);
    ASSERT_EQ(0, fh->fsetattr(env->dpp.get(), "user.rgw.x-amz-meta-nfs",
			      bl_of("x"), 0));
    EXPECT_EQ(0, w.write(obj.get(), env->dpp.get(), g)) << w.name;
    ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
  }
}

/* GET's replication status:  guarded on the mtime is_sync_completed()
 * compared;  a change between moves it, and COMPLETED is not recorded */
TEST_F(FSIORadosGuardSets, ReplicationStatusGuardsTheMtime)
{
  const auto w = writers()[6];
  ASSERT_EQ(std::string("GET replication status"), w.name);
  make("repl", false);
  auto obj = bucket->get_object(rgw_obj_key("repl"));
  auto g = read(obj.get(), w);
  g.mtime = rados_mtime(head_of("repl"));
  set_head_attr("repl", "user.rgw.x-amz-meta-between", "x");	// moves it
  EXPECT_EQ(-ECANCELED, w.write(obj.get(), env->dpp.get(), g));
  auto st = head_attr("repl", RGW_ATTR_OBJ_REPLICATION_STATUS);
  ASSERT_TRUE(st);
  EXPECT_NE("COMPLETED", st->to_str());
  auto again = bucket->get_object(rgw_obj_key("repl"));
  auto g2 = read(again.get(), w);
  g2.mtime = rados_mtime(head_of("repl"));
  EXPECT_EQ(0, w.write(again.get(), env->dpp.get(), g2));
  st = head_attr("repl", RGW_ATTR_OBJ_REPLICATION_STATUS);
  ASSERT_TRUE(st);
  EXPECT_EQ("COMPLETED", st->to_str());
}

/* §3.9:  a writer that writes back everything it read -- Swift POST's
 * prepare_add_del_attrs(), restore's expiry update -- writes only what it
 * changed:  the ID tag, the unix fields and FSIO's records it copies back
 * unchanged are not sent, so the write lands and changes only its own */
TEST_F(FSIORadosGuardSets, WriteBackWritesOnlyWhatChanged)
{
  make("back", false);
  /* an open writer:  FSIO's header and records on the head while it is
   * read and written back */
  auto w = open("back", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, w->fsetattr(env->dpp.get(), "user.rgw.x-amz-meta-nfs",
			   bl_of("x"), 0));
  auto obj = bucket->get_object(rgw_obj_key("back"));
  ASSERT_EQ(0, obj->get_obj_attrs(null_yield, env->dpp.get()));
  auto attrs = obj->get_attrs();
  ASSERT_TRUE(attrs.count(RGW_ATTR_ID_TAG));
  bool reserved = false;
  for (const auto& [n, v] : attrs) {
    reserved |= n.starts_with("user.rgw.unix") || n.starts_with("user.rgw.fsio.");
  }
  ASSERT_TRUE(reserved) << "no FSIO record or unix field to copy back";
  attrs[RGW_ATTR_DELETE_AT] = bl_of("new-expiry");
  const auto guard = rgw::sal::AttrGuard::of(obj->get_attrs(),
					     {RGW_ATTR_RESTORE_STATUS});
  ASSERT_EQ(0, obj->set_obj_attrs(env->dpp.get(), &attrs, nullptr, null_yield,
				  0, &guard));
  auto d = head_attr("back", RGW_ATTR_DELETE_AT);
  ASSERT_TRUE(d);
  EXPECT_EQ("new-expiry", d->to_str());
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §3.9 (E6):  a client's PUT in an FSIO bucket guards on the content it
 * read, the tail tag.  The PUT completes through an object whose state the
 * op loaded first, as an op reads before it writes;  between, the head
 * changes.  An attribute change moves the ID tag and not the tail tag:  the
 * PUT lands, where the ID-tag guard cancelled it and done_cancel answered
 * success with the content discarded.  Another content write moves the
 * tail tag:  the PUT is the lost race it always was */
class FSIORadosContentGuard : public FSIORadosS3Attrs {
protected:
  /* put(), through a given object */
  int put_into(rgw::sal::Object* obj, const std::string& data) {
    auto writer = env->driver->get_atomic_writer(
      env->dpp.get(), null_yield, obj, owner, nullptr, 0,
      gen_rand_alphanumeric(g_ceph_context, 16));
    if (int r = writer->prepare(null_yield); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    bl.append(data);
    if (int r = writer->process(std::move(bl), 0); r < 0) {
      return r;
    }
    if (int r = writer->process({}, data.size()); r < 0) {
      return r;
    }
    ceph::real_time mtime;
    rgw::sal::Attrs attrs;
    req_context rctx{env->dpp.get(), null_yield, nullptr};
    return writer->complete(data.size(), "", &mtime, ceph::real_time(),
			    attrs, std::nullopt, ceph::real_time(), nullptr,
			    nullptr, nullptr, nullptr, nullptr, rctx, 0);
  }
};

TEST_F(FSIORadosContentGuard, AnS3AttributeChangeDoesNotCancelAPut)
{
  ASSERT_EQ(0, put("obj", "old"));
  auto obj = bucket->get_object(rgw_obj_key("obj"));
  ASSERT_EQ(0, obj->load_obj_state(env->dpp.get(), null_yield));
  const auto id0 = head_attr("obj", RGW_ATTR_ID_TAG);
  set_tags("obj", "between");			// another request's
  ASSERT_NE(id0, head_attr("obj", RGW_ATTR_ID_TAG));
  ASSERT_EQ(0, put_into(obj.get(), "new"));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("new", now) << "the PUT was cancelled by an attribute change";
}

TEST_F(FSIORadosContentGuard, AnNfsAttributeChangeDoesNotCancelAPut)
{
  ASSERT_EQ(0, put("obj", "old"));
  auto obj = bucket->get_object(rgw_obj_key("obj"));
  ASSERT_EQ(0, obj->load_obj_state(env->dpp.get(), null_yield));
  const auto id0 = head_attr("obj", RGW_ATTR_ID_TAG);
  {
    auto w = open("obj", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, w->fsetattr(env->dpp.get(), "user.rgw.x-amz-meta-nfs",
			     bl_of("x"), 0));
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  }
  ASSERT_NE(id0, head_attr("obj", RGW_ATTR_ID_TAG));
  ASSERT_EQ(0, put_into(obj.get(), "new"));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("new", now) << "the PUT was cancelled by an NFS change";
}

TEST_F(FSIORadosContentGuard, AnotherPutStillWins)
{
  ASSERT_EQ(0, put("obj", "old"));
  auto obj = bucket->get_object(rgw_obj_key("obj"));
  ASSERT_EQ(0, obj->load_obj_state(env->dpp.get(), null_yield));
  ASSERT_EQ(0, put("obj", "other"));		// moves the tail tag
  /* done_cancel's lost race:  success, this PUT's content not written */
  ASSERT_EQ(0, put_into(obj.get(), "new"));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("other", now) << "the PUT that lost overwrote the one that won";
}

/* §3.9:  the rewriters -- rewrite_obj, the object expirer's expiry of a
 * restored copy, the cloud transition's head write -- write a head from
 * what they read of it, guarded on its ID tag.  A change between the read
 * and the write (the head-write-race hint:  an attribute set and a new ID
 * tag, as any attribute change leaves them) cancels the write, which they
 * took for success.  Now a rewrite or an expiry reads the head again and
 * retries, bounded;  the cloud transition, whose upload was of the content
 * as listed, returns ECANCELED for lifecycle's next pass */
class FSIORadosRewriters : public FSIORadosS3Attrs {
protected:
  static constexpr const char* RACED = "user.rgw.x-amz-meta-raced";

  RGWRados* rados() {
    return static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  }
  void arm(const std::string& key, int count = 1,
	   const std::string& instance = "") {
    std::map<std::string, std::string> params{
      {"bucket", bucket->get_name()}, {"name", key}, {"attr", RACED},
      {"value", "1"}, {"count", std::to_string(count)}};
    if (!instance.empty()) {
      params["instance"] = instance;
    }
    ASSERT_EQ(0, env->driver->driver_hint(env->dpp.get(), "head-write-race",
					  params, nullptr));
  }
  bool armed(const std::string& key, const std::string& instance = "") {
    std::map<std::string, std::string> params{
      {"bucket", bucket->get_name()}, {"name", key}};
    if (!instance.empty()) {
      params["instance"] = instance;
    }
    std::map<std::string, std::string> out;
    EXPECT_EQ(0, env->driver->driver_hint(env->dpp.get(), "head-write-race",
					  params, &out));
    return out["armed"] == "1";
  }
  std::optional<std::string> raw_attr(const rgw_raw_obj& head,
				      const std::string& name) {
    boost::container::flat_map<std::string, ceph::buffer::list> attrs;
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  neorados::ReadOp{}.get_xattrs(&attrs, nullptr), nullptr,
		  ceph::async::use_blocked);
    if (auto i = attrs.find(name); i != attrs.end()) {
      return i->second.to_str();
    }
    return std::nullopt;
  }
  void set_raw_attr(const rgw_raw_obj& head, const std::string& name,
		    ceph::buffer::list bl) {
    neorados::WriteOp op;
    op.setxattr(name, std::move(bl));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		  std::move(op), ceph::async::use_blocked);
  }
  /* the head as a restore leaves a temporary copy, its restore expired */
  void make_expired_restore(const rgw_raw_obj& head) {
    ceph::buffer::list type, at;
    encode(rgw::sal::RGWRestoreType::Temporary, type);
    set_raw_attr(head, RGW_ATTR_RESTORE_TYPE, std::move(type));
    encode(utime_t(ceph::real_clock::now()) - utime_t(60, 0), at);
    set_raw_attr(head, RGW_ATTR_DELETE_AT, std::move(at));
  }
  int expire(const rgw_obj_key& key) {
    auto obj = bucket->get_object(key);
    return static_cast<rgw::sal::RadosObject*>(obj.get())->handle_obj_expiry(
      env->dpp.get(), null_yield);
  }
  void TearDown() override {
    rados()->fsio_override(std::nullopt);
    FSIORadosS3Attrs::TearDown();
  }
  /* an object ACL owned by name, with a public read grant if asked */
  static ceph::buffer::list acl_of(const std::string& name,
				   bool public_read = false) {
    RGWAccessControlPolicy policy;
    policy.create_default(rgw_user{"", name}, name);
    if (public_read) {
      ACLGrant g;
      g.set_group(ACL_GROUP_ALL_USERS, RGW_PERM_READ);
      policy.get_acl().add_grant(g);
    }
    ceph::buffer::list bl;
    encode(policy, bl);
    return bl;
  }
  RGWAccessControlPolicy acl_at(const rgw_raw_obj& head) {
    RGWAccessControlPolicy policy;
    const auto v = raw_attr(head, RGW_ATTR_ACL);
    EXPECT_TRUE(v);
    ceph::buffer::list bl;
    bl.append(v.value_or(""));
    auto it = bl.cbegin();
    policy.decode(it);
    return policy;
  }
  int chown(const std::string& key) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    return obj->chown(env->dpp.get(), rgw_user{"", "new-owner"}, "new-owner",
		      null_yield);
  }
  int write_cloud_tier(const rgw_obj_key& key) {
    auto obj = bucket->get_object(key);
    EXPECT_EQ(0, obj->load_obj_state(env->dpp.get(), null_yield));
    RGWZoneGroupPlacementTier rt;
    rt.tier_type = "cloud-s3";
    rt.storage_class = "CLOUDTIER";
    rgw::sal::RadosPlacementTier tier(
      static_cast<rgw::sal::RadosStore*>(env->driver), rt);
    rgw_placement_rule placement(bucket->get_placement_rule(), "CLOUDTIER");
    return static_cast<rgw::sal::RadosObject*>(obj.get())->write_cloud_tier(
      env->dpp.get(), null_yield, 0, &tier, false, placement, obj.get());
  }
};

/* §6.2:  a cloud-tiered stub is not served:  its data is not in the
 * cluster */
TEST_F(FSIORadosRewriters, ACloudStubIsNotServed)
{
  ASSERT_EQ(0, put("obj", "abc"));
  ASSERT_EQ(0, write_cloud_tier(rgw_obj_key("obj")));
  for (const uint32_t flags : {uint32_t{0}, uint32_t{
	 rgw::sal::Object::FSIOObject::OPEN_FLAG_WRITE}}) {
    auto obj = bucket->get_object(rgw_obj_key("obj"));
    auto [r, h] = fsio_open(obj.get(), env->dpp.get(), flags);
    EXPECT_EQ(-ENXIO, r) << "flags " << flags;
  }
}

/* R5 (DECISIONS 2026-12-06):  a rewrite keeps the content under a new
 * tail, and carries its lineage:  the tail tag it had;  a copy to another
 * key is new content, its lineage its own */
TEST_F(FSIORadosRewriters, RewriteCarriesTheLineageACopyDoesNot)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  const auto tail0 = raw_attr(head, RGW_ATTR_TAIL_TAG);
  ASSERT_TRUE(tail0);
  ASSERT_EQ(0, rados()->rewrite_obj(bucket->get_info(),
				    rgw_obj(bucket->get_key(), rgw_obj_key("obj")),
				    env->dpp.get(), null_yield));
  EXPECT_NE(tail0, raw_attr(head, RGW_ATTR_TAIL_TAG)) << "no new tail";
  EXPECT_EQ(tail0, raw_attr(head, RGW_ATTR_LINEAGE_TAG))
    << "the rewrite did not carry the lineage";
  {
    RGWObjectCtx sctx(env->driver), dctx(env->driver);
    auto info = bucket->get_info();
    const rgw_obj from(bucket->get_key(), rgw_obj_key("obj"));
    const rgw_obj to(bucket->get_key(), rgw_obj_key("other"));
    std::map<std::string, ceph::buffer::list> attrs;
    jspan_context trace(false, false);
    ceph::real_time mtime;
    ASSERT_EQ(0, rados()->copy_obj(sctx, dctx, owner, rgw_user(), nullptr,
				   rgw_zone_id(), to, from, info, info,
				   info.placement_rule, nullptr, &mtime, nullptr,
				   nullptr, false, nullptr, nullptr,
				   RGWRados::ATTRSMOD_NONE, false, attrs,
				   RGWObjCategory::Main, 0, ceph::real_time(),
				   nullptr, nullptr, nullptr, nullptr, nullptr,
				   nullptr, env->dpp.get(), null_yield, trace));
  }
  EXPECT_FALSE(raw_attr(head_of("other"), RGW_ATTR_LINEAGE_TAG))
    << "a copy to another key carried the source's lineage";
}

TEST_F(FSIORadosRewriters, RewriteRetriesACancel)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  const auto tail0 = raw_attr(head, RGW_ATTR_TAIL_TAG);
  arm("obj");
  ASSERT_EQ(0, rados()->rewrite_obj(bucket->get_info(),
				    rgw_obj(bucket->get_key(), rgw_obj_key("obj")),
				    env->dpp.get(), null_yield));
  EXPECT_FALSE(armed("obj")) << "the race did not fire";
  EXPECT_NE(tail0, raw_attr(head, RGW_ATTR_TAIL_TAG))
    << "the rewrite was canceled and reported success";
  EXPECT_EQ("1", raw_attr(head, RACED))
    << "the rewrite wrote back what it read before the change";
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("abc", now);
}

TEST_F(FSIORadosRewriters, RewriteRetriesAreBounded)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  const auto tail0 = raw_attr(head, RGW_ATTR_TAIL_TAG);
  arm("obj", RGWRados::REWRITE_MAX_CANCELED_RETRIES);
  EXPECT_EQ(-ECANCELED,
	    rados()->rewrite_obj(bucket->get_info(),
				 rgw_obj(bucket->get_key(), rgw_obj_key("obj")),
				 env->dpp.get(), null_yield));
  EXPECT_FALSE(armed("obj")) << "fewer attempts than the bound";
  EXPECT_EQ(tail0, raw_attr(head, RGW_ATTR_TAIL_TAG));
}

TEST_F(FSIORadosRewriters, ExpiryRetriesACancel)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  make_expired_restore(head);
  arm("obj");
  ASSERT_EQ(0, expire(rgw_obj_key("obj")));
  EXPECT_FALSE(armed("obj")) << "the race did not fire";
  EXPECT_FALSE(raw_attr(head, RGW_ATTR_RESTORE_TYPE))
    << "the expiry was canceled and reported success:  the restored copy "
       "stays";
  EXPECT_FALSE(raw_attr(head, RGW_ATTR_DELETE_AT));
  EXPECT_EQ("1", raw_attr(head, RACED))
    << "the expiry wrote back what it read before the change";
}

TEST_F(FSIORadosRewriters, ExpiryRetriesAreBounded)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  make_expired_restore(head);
  arm("obj", RGWRados::REWRITE_MAX_CANCELED_RETRIES);
  EXPECT_EQ(-ECANCELED, expire(rgw_obj_key("obj")));
  EXPECT_FALSE(armed("obj")) << "fewer attempts than the bound";
  EXPECT_TRUE(raw_attr(head, RGW_ATTR_RESTORE_TYPE));
}

TEST_F(FSIORadosRewriters, CloudTierWriteReportsACancel)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  arm("obj");
  EXPECT_EQ(-ECANCELED, write_cloud_tier(rgw_obj_key("obj")))
    << "a canceled transition was counted done";
  EXPECT_FALSE(armed("obj")) << "the race did not fire";
  EXPECT_EQ("1", raw_attr(head, RACED));
  EXPECT_NE("CLOUDTIER", raw_attr(head, RGW_ATTR_STORAGE_CLASS).value_or(""));
  /* control:  unraced, it writes the cloud-tiered head */
  EXPECT_EQ(0, write_cloud_tier(rgw_obj_key("obj")));
  EXPECT_EQ("CLOUDTIER", raw_attr(head, RGW_ATTR_STORAGE_CLASS).value_or(""));
}

/* an instance head too:  the rewriters' write guards on its ID tag
 * (guard_instance), as transition, rewrite_obj and restore already do */
TEST_F(FSIORadosRewriters, ExpiryGuardsAnInstance)
{
  set_versioning(BUCKET_VERSIONED);
  std::string inst;
  ASSERT_EQ(0, put("obj", "abc", &inst));
  const auto head = instance_of("obj", inst);
  make_expired_restore(head);
  arm("obj", 1, inst);
  ASSERT_EQ(0, expire(rgw_obj_key("obj", inst)));
  EXPECT_FALSE(armed("obj", inst)) << "the race did not fire";
  EXPECT_FALSE(raw_attr(head, RGW_ATTR_RESTORE_TYPE));
  EXPECT_EQ("1", raw_attr(head, RACED))
    << "the expiry's unguarded write replaced the change";
}

TEST_F(FSIORadosRewriters, CloudTierWriteGuardsAnInstance)
{
  set_versioning(BUCKET_VERSIONED);
  std::string inst;
  ASSERT_EQ(0, put("obj", "abc", &inst));
  const auto head = instance_of("obj", inst);
  arm("obj", 1, inst);
  EXPECT_EQ(-ECANCELED, write_cloud_tier(rgw_obj_key("obj", inst)))
    << "the transition's unguarded write replaced the change";
  EXPECT_FALSE(armed("obj", inst)) << "the race did not fire";
  EXPECT_EQ("1", raw_attr(head, RACED));
}

/* a bucket chown (and a user rename) rewrites each object's ACL from the
 * one it read:  a change between cancels the write, which failed the whole
 * chown at that object.  Now the object is read again and the chown
 * retried, bounded.  With FSIO off, set_attrs()'s ID-tag guard */
TEST_F(FSIORadosRewriters, ChownRetriesACancel)
{
  rados()->fsio_override(false);
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  set_raw_attr(head, RGW_ATTR_ACL, acl_of("old-owner"));
  arm("obj");
  ASSERT_EQ(0, chown("obj")) << "the chown failed at a raced object";
  EXPECT_FALSE(armed("obj")) << "the race did not fire";
  EXPECT_EQ(rgw_owner(rgw_user{"", "new-owner"}), acl_at(head).get_owner().id);
  EXPECT_EQ("1", raw_attr(head, RACED));
}

TEST_F(FSIORadosRewriters, ChownRetriesAreBounded)
{
  rados()->fsio_override(false);
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  set_raw_attr(head, RGW_ATTR_ACL, acl_of("old-owner"));
  arm("obj", RGWRados::REWRITE_MAX_CANCELED_RETRIES);
  EXPECT_EQ(-ECANCELED, chown("obj"));
  EXPECT_FALSE(armed("obj")) << "fewer attempts than the bound";
  EXPECT_EQ(rgw_owner(rgw_user{"", "old-owner"}), acl_at(head).get_owner().id);
}

/* §3.9:  in an FSIO bucket the chown's routed write guards on the ACL it
 * read (fsio-s3-race:  an ACL with a public grant lands after the read).
 * Unguarded, it wrote back the ACL it read, the grant lost;  guarded, it
 * is canceled, reads the raced ACL and chowns that */
TEST_F(FSIORadosRewriters, ChownGuardsTheAclItRead)
{
  ASSERT_EQ(0, put("obj", "abc"));
  const auto head = head_of("obj");
  set_raw_attr(head, RGW_ATTR_ACL, acl_of("old-owner"));
  std::map<std::string, std::string> out;
  ASSERT_EQ(0, env->driver->driver_hint(
    env->dpp.get(), "fsio-s3-race",
    {{"bucket", bucket->get_name()}, {"name", "obj"},
     {"attr", RGW_ATTR_ACL}, {"value", acl_of("old-owner", true).to_str()}},
    nullptr));
  ASSERT_EQ(0, chown("obj"));
  ASSERT_EQ(0, env->driver->driver_hint(
    env->dpp.get(), "fsio-s3-race",
    {{"bucket", bucket->get_name()}, {"name", "obj"}}, &out));
  EXPECT_EQ("0", out["armed"]) << "the race did not fire";
  const auto acl = acl_at(head);
  EXPECT_EQ(rgw_owner(rgw_user{"", "new-owner"}), acl.get_owner().id);
  EXPECT_EQ(2u, acl.get_acl().get_grant_map().size())
    << "the chown wrote back the ACL it read over the raced one";
}

/* A.2 (DECISIONS 2026-11-29, V3):  Swift POST's prefix-replace is the
 * CLS's, in the write:  a user-metadata name another writer adds after
 * the op's read (fsio-s3-race) goes with the rest;  the request's names
 * stay, changed or not, and the S3 Files POSIX metadata is exempt */
TEST_F(FSIORadosS3Attrs, SwiftPostReplacesTheUserMetadataInTheWrite)
{
  const std::string owner = "user.rgw.x-amz-meta-file-owner";
  rgw::sal::Attrs attrs;
  attrs["user.rgw.x-amz-meta-kept"].append("same");
  attrs["user.rgw.x-amz-meta-old"].append("1");
  attrs[owner].append("1000");
  ASSERT_EQ(0, put("post", "abc", nullptr, attrs));
  ASSERT_EQ(0, env->driver->driver_hint(
    env->dpp.get(), "fsio-s3-race",
    {{"bucket", bucket->get_name()}, {"name", "post"},
     {"attr", "user.rgw.x-amz-meta-raced"}, {"value", "x"}}, nullptr));
  /* as RGWPutMetadataObject::execute() in an FSIO bucket */
  auto obj = bucket->get_object(rgw_obj_key("post"));
  ASSERT_EQ(0, obj->get_obj_attrs(null_yield, env->dpp.get()));
  rgw::sal::Attrs set, rm;
  for (const auto& [n, v] : obj->get_attrs()) {
    if (n.starts_with(RGW_ATTR_META_PREFIX) && n != owner) {
      rm[n] = v;
    }
  }
  set["user.rgw.x-amz-meta-kept"].append("same");
  set["user.rgw.x-amz-meta-new"].append("2");
  const auto guard = rgw::sal::AttrGuard::of(
    obj->get_attrs(),
    {RGW_ATTR_ACL, RGW_ATTR_TAGS, RGW_ATTR_DELETE_AT,
     RGW_ATTR_OBJECT_RETENTION, RGW_ATTR_OBJECT_LEGAL_HOLD});
  ASSERT_EQ(0, obj->set_obj_attrs(env->dpp.get(), &set, &rm, null_yield,
				  rgw::sal::FLAG_LOG_OP |
				  rgw::sal::FLAG_PREFIX_REPLACE, &guard));
  std::map<std::string, std::string> out;
  ASSERT_EQ(0, env->driver->driver_hint(
    env->dpp.get(), "fsio-s3-race",
    {{"bucket", bucket->get_name()}, {"name", "post"}}, &out));
  EXPECT_EQ("0", out["armed"]) << "the race did not fire";
  EXPECT_FALSE(head_attr("post", "user.rgw.x-amz-meta-raced"))
    << "a name added after the read survived the replace";
  EXPECT_FALSE(head_attr("post", "user.rgw.x-amz-meta-old"));
  auto kept = head_attr("post", "user.rgw.x-amz-meta-kept");
  ASSERT_TRUE(kept) << "an unchanged name the request has was removed";
  EXPECT_EQ("same", kept->to_str());
  auto added = head_attr("post", "user.rgw.x-amz-meta-new");
  ASSERT_TRUE(added);
  EXPECT_EQ("2", added->to_str());
  EXPECT_TRUE(head_attr("post", owner)) << "the POSIX metadata removed";
}

/* §3.9:  a directory keeps set_attrs() and its ID-tag guard;  the guard
 * set is not compared there */
TEST_F(FSIORadosS3Attrs, DirectoryKeepsSetAttrs)
{
  ASSERT_EQ(0, put("dir/", ""));
  rgw::sal::AttrGuard guard;
  guard.values[RGW_ATTR_TAGS] = tags("never");
  ASSERT_EQ(0, put_tags("dir/", "b", guard));
  auto t = head_attr("dir/", RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("b", tag_value(*t));
}

/* the bench step's:  what an S3 attribute write costs on each path, in
 * one FSIO bucket (§3.9;  the cost case for the routing).  200 tagging
 * writes, three times each, the median per-write microseconds:  legacy
 * (a directory key, set_attrs() and its ID-tag guard), routed (a file
 * key, fsio_s3_setattrs, no guard), guarded (the same with step 4's ACL
 * and tags);  the per-call parts alone, fsio_enabled(), the neorados I/O
 * context by init_iocontext() and by the local lookup;  and one raw write
 * of the head each way, the CLS method (cls) against the ID-tag guard and
 * setxattrs set_attrs() sends (plain), that through librados
 * (plain_rados), and the two from one coroutine, each awaited
 * (cls_coro, plain_coro);  cls_version's inc as the CLS method's floor
 * (cls_floor) and the CLS method on a head with 40 more xattrs
 * (cls_many);  an index prepare by each client (prepare_neo,
 * prepare_rados) and one invalidation
 * (notify);  and a small PUT and DELETE with FSIO on and off.  [ bench ] s3-attrs lines;  disabled */
TEST_F(FSIORadosS3Attrs, DISABLED_AttrWriteBench)
{
  using bench_clock = std::chrono::steady_clock;
  constexpr int n = 200, reps = 3;
  auto median = [] (std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  };
  auto report = [] (const char* mode, double usec) {
    std::cout << "[ bench ] s3-attrs\t0\t" << mode << '\t'
	      << fmt::format("0.0\t{:.1f}", usec) << std::endl;
  };
  auto time_each = [&] (auto&& fn) {
    std::vector<double> t;
    for (int r = 0; r < reps; ++r) {
      const auto t0 = bench_clock::now();
      for (int i = 0; i < n; ++i) {
	EXPECT_EQ(0, fn(r * n + i));	// distinct across the repetitions
      }
      t.push_back(std::chrono::duration<double, std::micro>(
		    bench_clock::now() - t0).count() / n);
    }
    return median(t);
  };
  ASSERT_EQ(0, put("bench-dir/", ""));
  ASSERT_EQ(0, put("bench-file", "x"));
  auto tagging = [&] (const std::string& key, const void* guard) {
    return [&, key, guard] (int i) {
      auto obj = bucket->get_object(rgw_obj_key(key));
      if (int r = obj->get_obj_attrs(null_yield, env->dpp.get()); r < 0) {
	return r;
      }
      auto bl = tags(std::to_string(i));
      /* step 4's set, from the op's read */
      const auto g = rgw::sal::AttrGuard::of(obj->get_attrs(),
					     {RGW_ATTR_ACL, RGW_ATTR_TAGS});
      return obj->modify_obj_attrs(RGW_ATTR_TAGS, bl, null_yield,
				   env->dpp.get(), rgw::sal::FLAG_LOG_OP,
				   guard ? &g : nullptr);
    };
  };
  const int any = 0;
  report("legacy", time_each(tagging("bench-dir/", nullptr)));
  report("routed", time_each(tagging("bench-file", nullptr)));
  report("guarded", time_each(tagging("bench-file", &any)));
  report("fsio_enabled", time_each([&] (int) {
    return rados()->fsio_enabled(env->dpp.get(), bucket->get_info(),
				 null_yield) ? 0 : -1;
  }));
  const auto head = head_of("bench-file");
  report("iocontext", time_each([&] (int) {
    try {
      (void)rgw::init_iocontext(env->dpp.get(), neo(), head.pool,
				ceph::async::use_blocked);
      return 0;
    } catch (const boost::system::system_error& e) {
      return ceph::from_error_code(e.code());
    }
  }));
  report("pool_local", time_each([&] (int) {
    neorados::IOContext ioc;
    auto id = neo().pool_id_in_osdmap(head.pool.name);
    if (!id) {
      return -ENOENT;
    }
    ioc.set_pool(*id);
    return 0;
  }));
  const neorados::Object oid{head.oid};
  const auto ioc = ioc_of(head.pool);
  auto exec = [&] (neorados::WriteOp op) {
    boost::system::error_code ec;
    neo().execute(oid, ioc, std::move(op), ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  };
  report("cls", time_each([&] (int i) {
    cls_rgw_fsio_s3_setattrs_op in;
    in.set[RGW_ATTR_TAGS] = tags(std::to_string(i));
    in.id_tag = fmt::format("bench-cls-{}", i);
    in.id_tag.push_back('\0');
    in.mtime = ceph::real_clock::now();
    neorados::WriteOp op;
    op.set_mtime(in.mtime);
    op.exec(neorados::cls::rgw_fsio::s3_setattrs(in));
    return exec(std::move(op));
  }));
  /* the CLS method's floor:  cls_version's inc, a write method that reads
   * and sets one xattr, on the same head */
  report("cls_floor", time_each([&] (int) {
    neorados::WriteOp op;
    op.exec(neorados::cls::version::inc());
    return exec(std::move(op));
  }));
  /* the CLS method on a head with 40 more xattrs, 64 bytes each:  what
   * its load of every xattr costs */
  ASSERT_EQ(0, put("bench-many", "x"));
  const auto many = head_of("bench-many");
  {
    neorados::WriteOp op;
    for (int k = 0; k < 40; ++k) {
      op.setxattr(fmt::format("user.rgw.x-amz-meta-bench{}", k),
		  bl_of(std::string(64, 'm')));
    }
    boost::system::error_code ec;
    neo().execute(neorados::Object{many.oid}, ioc_of(many.pool), std::move(op),
		  ceph::async::use_blocked[ec]);
    ASSERT_FALSE(ec);
  }
  report("cls_many", time_each([&] (int i) {
    cls_rgw_fsio_s3_setattrs_op in;
    in.set[RGW_ATTR_TAGS] = tags(std::to_string(i));
    in.id_tag = fmt::format("bench-many-{}", i);
    in.id_tag.push_back('\0');
    in.mtime = ceph::real_clock::now();
    neorados::WriteOp op;
    op.set_mtime(in.mtime);
    op.exec(neorados::cls::rgw_fsio::s3_setattrs(in));
    boost::system::error_code ec;
    neo().execute(neorados::Object{many.oid}, ioc_of(many.pool), std::move(op),
		  ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  }));
  auto tag = head_attr("bench-file", RGW_ATTR_ID_TAG).value_or(ceph::buffer::list{});
  report("plain", time_each([&] (int i) {
    ceph::buffer::list next;
    next.append(fmt::format("bench-plain-{}", i));
    next.append('\0');
    neorados::WriteOp op;
    op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, tag);
    op.setxattr(RGW_ATTR_TAGS, tags(std::to_string(i)));
    op.setxattr(RGW_ATTR_ID_TAG, next);
    op.set_mtime(ceph::real_clock::now());
    int r = exec(std::move(op));
    tag = std::move(next);
    return r;
  }));
  /* the same two writes from one coroutine on the RADOS executor, each
   * call awaited in turn, the thread blocked once for the loop:  as
   * radosgw's front end waits, without use_blocked's handoff per call */
  auto coro_each = [&] (auto make_op) {
    std::vector<double> t;
    for (int r = 0; r < reps; ++r) {
      const auto t0 = bench_clock::now();
      int errors = boost::asio::co_spawn(
	neo().get_executor(),
	[&, r]() -> boost::asio::awaitable<int> {
	  int e = 0;
	  for (int i = 0; i < n; ++i) {
	    auto [ec] = co_await neo().execute(
	      oid, ioc, make_op(r * n + i),
	      boost::asio::as_tuple(boost::asio::use_awaitable));
	    e += !!ec;
	  }
	  co_return e;
	}(), boost::asio::use_future).get();
      EXPECT_EQ(0, errors);
      t.push_back(std::chrono::duration<double, std::micro>(
		    bench_clock::now() - t0).count() / n);
    }
    return median(t);
  };
  report("cls_coro", coro_each([&] (int i) {
    cls_rgw_fsio_s3_setattrs_op in;
    in.set[RGW_ATTR_TAGS] = tags(std::to_string(i));
    in.id_tag = fmt::format("bench-cc-{}", i);
    in.id_tag.push_back('\0');
    in.mtime = ceph::real_clock::now();
    neorados::WriteOp op;
    op.set_mtime(in.mtime);
    op.exec(neorados::cls::rgw_fsio::s3_setattrs(in));
    return op;
  }));
  tag = head_attr("bench-file", RGW_ATTR_ID_TAG).value_or(ceph::buffer::list{});
  report("plain_coro", coro_each([&] (int i) {
    ceph::buffer::list next;
    next.append(fmt::format("bench-pc-{}", i));
    next.append('\0');
    neorados::WriteOp op;
    op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, tag);
    op.setxattr(RGW_ATTR_TAGS, tags(std::to_string(i)));
    op.setxattr(RGW_ATTR_ID_TAG, next);
    op.set_mtime(ceph::real_clock::now());
    tag = std::move(next);
    return op;
  }));
  /* the same write through librados, RGW's own client:  the two clients'
   * round trips compared */
  librados::IoCtx lioc;
  ASSERT_EQ(0, rados()->get_rados_handle()->ioctx_create2(ioc.get_pool(),
							   lioc));
  report("plain_rados", time_each([&] (int i) {
    ceph::buffer::list next;
    next.append(fmt::format("bench-rados-{}", i));
    next.append('\0');
    librados::ObjectWriteOperation op;
    op.cmpxattr(RGW_ATTR_ID_TAG, LIBRADOS_CMPXATTR_OP_EQ, tag);
    op.setxattr(RGW_ATTR_TAGS, tags(std::to_string(i)));
    op.setxattr(RGW_ATTR_ID_TAG, next);
    struct timespec ts = ceph::real_clock::to_timespec(ceph::real_clock::now());
    op.mtime2(&ts);
    int r = lioc.operate(head.oid, &op);
    tag = std::move(next);
    return r;
  }));
  /* the routed write's RGW-side parts:  an index prepare through the
   * neorados helper against RGW's own, each the one waited index op of a
   * write (the complete and the cancel are sent without waiting, the
   * pending entries left to dir-suggest);  and one invalidation to the
   * other gateways */
  report("prepare_neo", time_each([&] (int i) {
    /* a key of its own:  prepares left pending on one entry would grow
     * its pending list, each prepare slower than the last */
    rgwrados::index::Update index(
      static_cast<rgw::sal::RadosStore*>(env->driver), bucket->get_info(),
      rgw_obj(bucket->get_key(), rgw_obj_key(fmt::format("prep-neo-{}", i))));
    return index.prepare(env->dpp.get(), CLS_RGW_OP_ADD, null_yield);
  }));
  report("prepare_rados", time_each([&] (int i) {
    RGWRados::Bucket bop(rados(), bucket->get_info());
    RGWRados::Bucket::UpdateIndex index(
      &bop, rgw_obj(bucket->get_key(),
		    rgw_obj_key(fmt::format("prep-rados-{}", i))));
    std::string write_tag;
    return index.prepare(env->dpp.get(), CLS_RGW_OP_ADD, &write_tag,
			 null_yield);
  }));
  report("notify", time_each([&] (int) {
    rados()->fsio_notify_change(bucket->get_key(), "bench-file", std::nullopt);
    return 0;
  }));
  /* what users see:  a small PUT and a DELETE, with FSIO on and with it
   * off (rados()->fsio_override), each on keys of its own */
  auto put_del = [&] (const char* on_off) {
    report(fmt::format("put-{}", on_off).c_str(), time_each([&] (int i) {
      return put(fmt::format("bench-{}-{}", on_off, i), "small");
    }));
    report(fmt::format("delete-{}", on_off).c_str(), time_each([&] (int i) {
      auto obj = bucket->get_object(
	rgw_obj_key(fmt::format("bench-{}-{}", on_off, i)));
      auto d = obj->get_delete_op();
      d->params.bucket_owner = bucket->get_owner();
      return d->delete_obj(env->dpp.get(), null_yield, 0);
    }));
  };
  put_del("on");
  rados()->fsio_override(false);
  put_del("off");
  rados()->fsio_override(std::nullopt);
}

/* the bench step's:  how much FSIO slows S3's operations.  Each with FSIO
 * on and off (rados()->fsio_override), the two interleaved in six
 * alternating blocks of 40 calls, on keys of their own:  each mode's
 * median block, in microseconds per call, and the spread of its blocks.
 * [ bench ] s3-op lines, mode "<op>-on" or "<op>-off";  disabled */
TEST_F(FSIORadosS3Attrs, DISABLED_S3OpCostBench)
{
  using bench_clock = std::chrono::steady_clock;
  constexpr int n = 40, blocks = 6;
  const std::string small = pattern(4 * 1024, 5);
  const std::string large = pattern(8 * MiB, 6);
  auto del = [&] (const std::string& key) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto d = obj->get_delete_op();
    d->params.bucket_owner = bucket->get_owner();
    return d->delete_obj(env->dpp.get(), null_yield, 0);
  };
  /* each op:  its setup on a key (untimed), then the timed call */
  struct Op {
    const char* name;
    std::function<int(const std::string&)> setup, call;
  };
  const std::vector<Op> ops = {
    {"put-new", nullptr, [&] (auto& k) { return put(k, small); }},
    {"put-over", [&] (auto& k) { return put(k, small); },
		 [&] (auto& k) { return put(k, small); }},
    {"put-new-8m", nullptr, [&] (auto& k) { return put(k, large); }},
    {"put-over-8m", [&] (auto& k) { return put(k, large); },
		    [&] (auto& k) { return put(k, large); }},
    {"get", [&] (auto& k) { return put(k, small); },
	    [&] (auto& k) { std::string d; return get(k, &d); }},
    {"head", [&] (auto& k) { return put(k, small); },
	     [&] (auto& k) {
	       auto obj = bucket->get_object(rgw_obj_key(k));
	       return obj->load_obj_state(env->dpp.get(), null_yield);
	     }},
    {"delete", [&] (auto& k) { return put(k, small); }, del},
    {"delete-8m", [&] (auto& k) { return put(k, large); }, del},
    {"tagging", [&] (auto& k) { return put(k, small); },
		[&] (auto& k) {
		  /* as RGWPutObjTags:  the op's read, then the write */
		  auto obj = bucket->get_object(rgw_obj_key(k));
		  if (int r = obj->get_obj_attrs(null_yield, env->dpp.get());
		      r < 0) {
		    return r;
		  }
		  auto bl = tags("v");
		  return obj->modify_obj_attrs(RGW_ATTR_TAGS, bl, null_yield,
					       env->dpp.get());
		}},
    {"mp-init", nullptr, [&] (auto& k) {
       auto up = bucket->get_multipart_upload(k, std::string{});
       rgw::sal::Attrs attrs;
       rgw_placement_rule rule = bucket->get_placement_rule();
       ACLOwner o = owner;
       return up->init(env->dpp.get(), null_yield, o, rule, attrs);
     }},
  };
  for (const auto& op : ops) {
    std::map<bool, std::vector<double>> per_block;
    for (int b = 0; b < 2 * blocks; ++b) {
      const bool on = (b % 2 == 0) == ((b / 2) % 2 == 0);	// on off off on ...
      rados()->fsio_override(on);
      std::vector<std::string> keys;
      for (int i = 0; i < n; ++i) {
	keys.push_back(fmt::format("cost-{}-{}-{}", op.name, b, i));
	if (op.setup) {
	  ASSERT_EQ(0, op.setup(keys.back())) << op.name;
	}
      }
      const auto t0 = bench_clock::now();
      for (const auto& k : keys) {
	ASSERT_EQ(0, op.call(k)) << op.name;
      }
      per_block[on].push_back(std::chrono::duration<double, std::micro>(
				bench_clock::now() - t0).count() / n);
    }
    for (auto& [on, v] : per_block) {
      std::sort(v.begin(), v.end());
      std::cout << "[ bench ] s3-op\t0\t" << op.name << (on ? "-on" : "-off")
		<< fmt::format("\t0.0\t{:.1f}", v[v.size() / 2])
		<< fmt::format("\t{:.1f}\t{:.1f}", v.front(), v.back())
		<< std::endl;
    }
  }
  rados()->fsio_override(std::nullopt);
}

/* the bench step's:  each call's latency, neorados against librados, for
 * the routed write's two waited calls (its index prepare and the head
 * write), so their tails can be compared, not only their means.  Ten
 * rounds;  in each, 200 calls of every mode in turn.  [ lat ] lines:
 * mode, p50, p90, p99, p99.9 and max in microseconds, and the calls;
 * disabled */
TEST_F(FSIORadosS3Attrs, DISABLED_ClientLatency)
{
  using bench_clock = std::chrono::steady_clock;
  constexpr int n = 200, rounds = 10;
  ASSERT_EQ(0, put("lat-file", "x"));
  const auto head = head_of("lat-file");
  const neorados::Object oid{head.oid};
  const auto ioc = ioc_of(head.pool);
  librados::IoCtx lioc;
  ASSERT_EQ(0, rados()->get_rados_handle()->ioctx_create2(ioc.get_pool(),
							   lioc));
  auto store = static_cast<rgw::sal::RadosStore*>(env->driver);
  /* the write set_attrs() sends:  the ID-tag guard, the tags, a new tag */
  auto tag = head_attr("lat-file", RGW_ATTR_ID_TAG).value_or(ceph::buffer::list{});
  auto next_tag = [&] (const char* who, int i) {
    ceph::buffer::list b;
    b.append(fmt::format("lat-{}-{}", who, i));
    b.append('\0');
    return b;
  };
  auto neo_op = [&] (int i) {
    auto next = next_tag("neo", i);
    neorados::WriteOp op;
    op.cmpxattr(RGW_ATTR_ID_TAG, neorados::cmp_op::eq, tag);
    op.setxattr(RGW_ATTR_TAGS, tags(std::to_string(i)));
    op.setxattr(RGW_ATTR_ID_TAG, next);
    op.set_mtime(ceph::real_clock::now());
    tag = std::move(next);
    return op;
  };
  std::map<std::string, std::vector<double>> us;
  auto timed = [&] (const std::string& mode, auto&& call) {
    for (int i = 0; i < n; ++i) {
      const auto t0 = bench_clock::now();
      ASSERT_EQ(0, call(i)) << mode;
      us[mode].push_back(std::chrono::duration<double, std::micro>(
			   bench_clock::now() - t0).count());
    }
  };
  int seq = 0;
  for (int r = 0; r < rounds; ++r) {
    timed("write-neo", [&] (int) {
      boost::system::error_code ec;
      neo().execute(oid, ioc, neo_op(seq++), ceph::async::use_blocked[ec]);
      return ceph::from_error_code(ec);
    });
    {
      /* one coroutine for the block, each call's time taken inside it */
      std::vector<double> t;
      const int errors = boost::asio::co_spawn(
	neo().get_executor(),
	[&]() -> boost::asio::awaitable<int> {
	  int e = 0;
	  for (int i = 0; i < n; ++i) {
	    const auto t0 = bench_clock::now();
	    auto [ec] = co_await neo().execute(
	      oid, ioc, neo_op(seq++),
	      boost::asio::as_tuple(boost::asio::use_awaitable));
	    t.push_back(std::chrono::duration<double, std::micro>(
			  bench_clock::now() - t0).count());
	    e += !!ec;
	  }
	  co_return e;
	}(), boost::asio::use_future).get();
      ASSERT_EQ(0, errors);
      auto& v = us["write-neo-coro"];
      v.insert(v.end(), t.begin(), t.end());
    }
    timed("write-rados", [&] (int) {
      auto next = next_tag("rados", seq++);
      librados::ObjectWriteOperation op;
      op.cmpxattr(RGW_ATTR_ID_TAG, LIBRADOS_CMPXATTR_OP_EQ, tag);
      op.setxattr(RGW_ATTR_TAGS, tags("r"));
      op.setxattr(RGW_ATTR_ID_TAG, next);
      struct timespec ts = ceph::real_clock::to_timespec(ceph::real_clock::now());
      op.mtime2(&ts);
      int rr = lioc.operate(head.oid, &op);
      tag = std::move(next);
      return rr;
    });
    timed("prepare-neo", [&] (int) {
      rgwrados::index::Update index(
	store, bucket->get_info(),
	rgw_obj(bucket->get_key(), rgw_obj_key(fmt::format("lat-pn-{}", seq++))));
      return index.prepare(env->dpp.get(), CLS_RGW_OP_ADD, null_yield);
    });
    timed("prepare-rados", [&] (int) {
      RGWRados::Bucket bop(rados(), bucket->get_info());
      RGWRados::Bucket::UpdateIndex index(
	&bop, rgw_obj(bucket->get_key(),
		      rgw_obj_key(fmt::format("lat-pr-{}", seq++))));
      std::string write_tag;
      return index.prepare(env->dpp.get(), CLS_RGW_OP_ADD, &write_tag,
			   null_yield);
    });
  }
  for (auto& [mode, v] : us) {
    std::sort(v.begin(), v.end());
    auto at = [&] (double q) {
      return v[std::min(v.size() - 1, size_t(q * v.size()))];
    };
    std::cout << "[ lat ] " << mode
	      << fmt::format("\t{:.0f}\t{:.0f}\t{:.0f}\t{:.0f}\t{:.0f}\t{}",
			     at(0.5), at(0.9), at(0.99), at(0.999), v.back(),
			     v.size()) << std::endl;
  }
}

/* the driver's step 8e:  creation (FSIO design §3.1 steps 0, 1 and 7,
 * §3.5, Z24).  A create-open of a name with no S3 object makes its head,
 * a tracking-only head marked created, and a shadow with a fresh layout;
 * its last writer's close publishes it, even with nothing written */
class FSIORadosCreate : public FSIORadosGC {
protected:
  using FO = rgw::sal::Object::FSIOObject;

  int create(const std::string& key, bool excl,
	     std::unique_ptr<FO>* out,
	     const rgw::sal::Object::FSIOCreateSpec* spec = nullptr,
	     uint32_t more = 0) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(), FO::OPEN_FLAG_WRITE | FO::OPEN_FLAG_CREATE |
      (excl ? FO::OPEN_FLAG_EXCL : 0) | more, spec);
    *out = std::move(fh);
    return r;
  }
  int open_flags(const std::string& key, uint32_t flags,
		 std::unique_ptr<FO>* out) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(), flags);
    *out = std::move(fh);
    return r;
  }
  /* the object as S3 reads it:  its state, or ENOENT */
  int s3_size(const std::string& key, int64_t* size) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto rop = obj->get_read_op();
    if (int r = rop->prepare(null_yield, env->dpp.get()); r < 0) {
      return r;
    }
    *size = obj->get_size();
    return 0;
  }
};

/* a created file written and closed is an S3 object with those bytes,
 * its head carrying no FSIO records */
TEST_F(FSIORadosCreate, CreateWriteCloseReads)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("new", false, &w));
  const auto h = rados_fsio(w)->handle();
  int64_t size = 0;
  EXPECT_EQ(-ENOENT, s3_size("new", &size)) << "visible before its publish";
  ASSERT_EQ(0, write(w, 0, {"hello"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("new", &now));
  EXPECT_EQ("hello", now);
  EXPECT_FALSE(records_of(head_of("new"), h.incarnation).any_fsio);
}

/* NFS expects the file after CREATE and CLOSE:  published at zero bytes */
TEST_F(FSIORadosCreate, CreateAndCloseWithNothingWritten)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("empty", false, &w));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  int64_t size = -1;
  ASSERT_EQ(0, s3_size("empty", &size));
  EXPECT_EQ(0, size);
}

/* two unchecked creates of one name meet on one shadow;  both writes
 * are published */
TEST_F(FSIORadosCreate, TwoUncheckedCreatorsMeet)
{
  std::unique_ptr<FO> w1, w2;
  ASSERT_EQ(0, create("both", false, &w1));
  ASSERT_EQ(0, create("both", false, &w2));
  EXPECT_EQ(rados_fsio(w1)->shadow_chunk(0).oid,
	    rados_fsio(w2)->shadow_chunk(0).oid);
  ASSERT_EQ(0, write(w1, 0, {"aaaa"}));
  ASSERT_EQ(0, write(w2, 4, {"bbbb"}));
  ASSERT_EQ(0, w1->end_write(env->dpp.get(), 0));
  ASSERT_EQ(0, w2->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("both", &now));
  EXPECT_EQ("aaaabbbb", now);
}

/* an exclusive create fails on an S3 object and on a name being
 * created;  a plain open of a name being created joins it */
TEST_F(FSIORadosCreate, ExclusiveAndPlainOpens)
{
  ASSERT_EQ(0, put("obj", "data"));
  std::unique_ptr<FO> x;
  EXPECT_EQ(-EEXIST, create("obj", true, &x));
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("new", true, &w));
  EXPECT_EQ(-EEXIST, create("new", true, &x));
  /* the name exists from its create (§3.1, 2026-11-25) */
  ASSERT_EQ(0, open_flags("new", FO::OPEN_FLAG_NONE, &x));
  ASSERT_EQ(0, x->close(env->dpp.get(), 0));
  x.reset();
  ASSERT_EQ(0, open_flags("new", FO::OPEN_FLAG_WRITE, &x));
  ASSERT_EQ(0, x->close(env->dpp.get(), 0));
  x.reset();
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(0, open_flags("new", FO::OPEN_FLAG_NONE, &x));
  ASSERT_EQ(0, x->close(env->dpp.get(), 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* the create's attributes reach the published object */
/* an empty file FSIO published has a separate head segment whose chunk
 * was never written:  a write open's construction clones nothing for it */
TEST_F(FSIORadosCreate, ReopenAnEmptyPublishedFile)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("empty", false, &w));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  w.reset();
  int64_t size = -1;
  ASSERT_EQ(0, s3_size("empty", &size));
  EXPECT_EQ(0, size);
  ASSERT_EQ(0, open_flags("empty", FO::OPEN_FLAG_WRITE, &w));
  ASSERT_EQ(0, write(w, 0, {"x"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("empty", &now));
  EXPECT_EQ("x", now);
}

/* a read-only create (POSIX O_RDONLY|O_CREAT):  an absent name is
 * created empty and published, and the handle is a reader */
TEST_F(FSIORadosCreate, ReadOnlyCreateMakesAnEmptyObject)
{
  std::unique_ptr<FO> r;
  ASSERT_EQ(0, open_flags("ro", FO::OPEN_FLAG_CREATE, &r));
  int64_t size = -1;
  ASSERT_EQ(0, s3_size("ro", &size)) << "not published at the open";
  EXPECT_EQ(0, size);
  EXPECT_EQ(-EBADF, write(r, 0, {"x"}));
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

/* ...and an existing one is only read:  no rewrite at the open */
TEST_F(FSIORadosCreate, ReadOnlyCreateOfAnExistingObjectChangesNothing)
{
  ASSERT_EQ(0, put("ro", pattern(MiB, 1)));
  auto id_tag = [this] {
    const auto h = head_of("ro");
    ceph::buffer::list raw;
    neo().execute(neorados::Object{h.oid}, ioc_of(h.pool),
		  neorados::ReadOp{}.get_xattr(RGW_ATTR_ID_TAG, &raw), nullptr,
		  ceph::async::use_blocked);
    return raw.to_str();
  };
  const auto before = id_tag();
  ASSERT_FALSE(before.empty());
  std::unique_ptr<FO> r;
  ASSERT_EQ(0, open_flags("ro", FO::OPEN_FLAG_CREATE, &r));
  EXPECT_EQ(before, id_tag()) << "the open rewrote the head";
  std::string now;
  ASSERT_EQ(0, read(r, 0, {MiB}, &now));
  EXPECT_EQ(pattern(MiB, 1), now);
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

TEST_F(FSIORadosCreate, ReadOnlyExclusiveCreateOfAnExistingObject)
{
  ASSERT_EQ(0, put("ro", pattern(MiB, 1)));
  std::unique_ptr<FO> r;
  EXPECT_EQ(-EEXIST, open_flags("ro", FO::OPEN_FLAG_CREATE |
				FO::OPEN_FLAG_EXCL, &r));
}

/* plan 9g:  the publish's size scan, its stats in flight together:  a
 * create's one 4 KiB write in the run its first write reserved publishes
 * at 4096 */
TEST_F(FSIORadosCreate, ScanSizeOfACreateIsTheWrittenEnd)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("scan", false, &w));
  ASSERT_EQ(0, write(w, 0, {pattern(4096, 2)}));
  const auto extent = extent_of("scan", rados_fsio(w)->writing_to());
  ASSERT_FALSE(extent.empty());
  EXPECT_EQ(15u, extent.back().last) << "not the create's 16-chunk run";
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  int64_t size = -1;
  ASSERT_EQ(0, s3_size("scan", &size));
  EXPECT_EQ(4096, size);
}

/* plan 9g:  the shadow head's role, recorded at construction:  the
 * publish reads the clone once;  an attribute set through the handle goes
 * to the object, not the clone (A.1, §7) */
TEST_F(FSIORadosCreate, AttrCloneRoleIsRemembered)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("role", false, &w));
  ASSERT_EQ(0, write(w, 0, {"x"}));
  const auto before = rados_fsio(w)->clone_reads();
  rgw::sal::Attrs attrs;
  attrs["user.rgw.x-amz-meta-role"].append("set");
  ASSERT_EQ(0, w->fsetattrs(env->dpp.get(), attrs, 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  EXPECT_EQ(before + 1, rados_fsio(w)->clone_reads())
    << "the clone's role was probed";
  const auto head = head_of("role");
  boost::container::flat_map<std::string, ceph::buffer::list> got;
  neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		neorados::ReadOp{}.get_xattrs(&got, nullptr), nullptr,
		ceph::async::use_blocked);
  ASSERT_TRUE(got.count("user.rgw.x-amz-meta-role"));
  EXPECT_EQ(std::string("set\0", 4),
	    got["user.rgw.x-amz-meta-role"].to_str()) << "S3's terminator";
}

/* §3.2, 2026-11-25:  a create's fsio_ready reserves the run its first
 * write would:  that write makes no fsio_extend */
TEST_F(FSIORadosCreate, CreateReservesItsFirstRun)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("firstrun", false, &w));
  ASSERT_EQ(0, write(w, 0, {pattern(4096, 4)}));
  EXPECT_EQ(0u, rados_fsio(w)->extends()) << "the first write extended";
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  int64_t size = -1;
  ASSERT_EQ(0, s3_size("firstrun", &size));
  EXPECT_EQ(4096, size);
}

/* §4.3, 2026-11-25:  a close with nothing to drain removes its publish
 * hint and its open hint in one op:  two ops to the shard, the
 * publish hint's add and the removal, and neither hint left */
TEST_F(FSIORadosCreate, CloseRemovesBothHintsInOneOp)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("hints", false, &w));
  ASSERT_EQ(0, write(w, 0, {"x"}));
  const auto hdl = rados_fsio(w)->handle();
  const auto before = rados_fsio(w)->hint_ops();
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  EXPECT_EQ(before + 2, rados_fsio(w)->hint_ops());
  const auto head = head_of("hints");
  EXPECT_EQ(0, open_hints(head, hdl));
  EXPECT_EQ(0, open_hints(head, hdl, cls_rgw_fsio_hint_target::HEAD,
			      cls_rgw_fsio_hint_kind::PUBLISH));
}

/* A.1, §7:  a create's own attributes arrive with the name, in the op
 * that creates it:  a lookup before the publish shows them -- an
 * exclusive create's replay reads its verifier in the explicit mtime --
 * and the publish keeps them;  no UNIX1 is written */
TEST_F(FSIORadosCreate, CreateSetsItsAttributesWithTheName)
{
  rgw::sal::FSIOAttrSet set;
  set.uid = 1000;
  set.gid = 100;
  set.mode = 0100640;
  set.mtime = ceph::real_time(std::chrono::seconds(1234567));
  rgw::sal::Object::FSIOCreateSpec spec;
  spec.set = &set;
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("attrs", false, &w, &spec));
  struct stat st{};
  rgw::sal::Attrs attrs;
  ASSERT_EQ(0, fsio_stat(bucket->get_object(rgw_obj_key("attrs")).get(),
			 env->dpp.get(), &st, &attrs, 0));
  EXPECT_EQ(1000u, st.st_uid);
  EXPECT_EQ(100u, st.st_gid);
  EXPECT_EQ(mode_t(0100640), st.st_mode);
  EXPECT_EQ(1234567, st.st_mtim.tv_sec) << "the verifier, as set";
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto head = head_of("attrs");
  boost::container::flat_map<std::string, ceph::buffer::list> got;
  neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		neorados::ReadOp{}.get_xattrs(&got, nullptr), nullptr,
		ceph::async::use_blocked);
  EXPECT_FALSE(got.count(RGW_ATTR_UNIX1));
  ASSERT_TRUE(got.count("user.rgw.x-amz-meta-file-permissions"));
  EXPECT_EQ("0100640",
	    got["user.rgw.x-amz-meta-file-permissions"].to_str());
}

/* O_TRUNC on an existing object:  published at zero bytes */
TEST_F(FSIORadosCreate, TruncateAtTheOpen)
{
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, open_flags("obj", FO::OPEN_FLAG_WRITE | FO::OPEN_FLAG_TRUNC, &w));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  int64_t size = -1;
  ASSERT_EQ(0, s3_size("obj", &size));
  EXPECT_EQ(0, size);
}

/* the driver's step 3, element 4:  a join that must wait (FSIO design
 * §3.1 step 5, §4.1, W13).  The test holds a shadow constructing itself:
 * a raw fsio_join as writer under a handle number of its own and its
 * fsio_construct, its fsio_ready sent or not */
class FSIORadosWait : public FSIORados {
protected:
  static constexpr uint64_t CONSTRUCTOR = 999999;
  cls_rgw_fsio_id constructing;

  void SetUp() override {
    FSIORados::SetUp();
    g_conf().set_val_or_die("rgw_fsio_join_wait", "2");
  }
  void TearDown() override {
    g_conf().set_val_or_die("rgw_fsio_join_wait", "5");
    FSIORados::TearDown();
  }
  cls_rgw_fsio_handle constructor() {
    return {static_cast<rgw::sal::RadosStore*>(env->driver)->getRados()
	      ->fsio_incarnation(), CONSTRUCTOR};
  }
  void hold_constructing(const rgw_raw_obj& head) {
    cls_rgw_fsio_join_op in;
    in.caller = constructor();
    in.seq = 1;
    in.writer = true;
    in.nonce = 1;
    in.counter_seed = 1;
    in.marker = bucket->get_marker();
    cls_rgw_fsio_join_ret jret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, &jret));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(op),
		  ceph::async::use_blocked);
    ASSERT_FALSE(jret.construct);
    cls_rgw_fsio_construct_op cin;
    cin.caller = constructor();
    cin.seq = 2;
    cin.cs = jret.bound;
    cin.marker = bucket->get_marker();
    cls_rgw_fsio_construct_ret ret;
    neorados::WriteOp cop;
    cop.exec(neorados::cls::rgw_fsio::construct(cin, &ret));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(cop),
		  ceph::async::use_blocked);
    ASSERT_TRUE(ret.construct);
    constructing = ret.bound;
  }
  void ready(const rgw_raw_obj& head) {
    cls_rgw_fsio_runs_op in;
    in.caller = constructor();
    in.cs = constructing;
    in.runs = {cls_rgw_fsio_run{0, 2}};
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::ready(in));
    neo().execute(neorados::Object{head.oid}, ioc_of(head.pool), std::move(op),
		  ceph::async::use_blocked);
  }
  rgw::sal::Object::FSIOResult open_writer() {
    return fsio_open(bucket->get_object(rgw_obj_key("obj")).get(), env->dpp.get(), rgw::sal::Object::FSIOObject::OPEN_FLAG_WRITE);
  }
};

/* a writer's open waits rgw_fsio_join_wait for the constructing shadow,
 * then returns EAGAIN, leaving nothing of its own on the head */
TEST_F(FSIORadosWait, JoinWaitsThenEAGAIN)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, 'a')));
  const auto head = head_of("obj");
  hold_constructing(head);
  const auto start = std::chrono::steady_clock::now();
  auto [r, fh] = open_writer();
  const auto waited = std::chrono::steady_clock::now() - start;
  EXPECT_EQ(-EAGAIN, r);
  EXPECT_FALSE(fh);
  EXPECT_GE(waited, std::chrono::seconds(2));
  EXPECT_LT(waited, std::chrono::seconds(4));
  /* only the constructor's handle has state on the head, and no hint */
  auto rec = records_of(head, constructor().incarnation);
  ASSERT_TRUE(rec.opens);
  EXPECT_EQ(1u, rec.opens->handles.size());
  EXPECT_EQ(1u, rec.opens->handles.count(CONSTRUCTOR));
}

/* a writer's open waiting on a constructing shadow binds it once it is
 * ready, within the wait, and constructs nothing itself */
TEST_F(FSIORadosWait, JoinWaitsForReady)
{
  ASSERT_EQ(0, put("obj", std::string(9 << 20, 'r')));
  const auto head = head_of("obj");
  hold_constructing(head);
  std::thread readier([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    ready(head);
  });
  const auto start = std::chrono::steady_clock::now();
  auto [r, fh] = open_writer();
  const auto waited = std::chrono::steady_clock::now() - start;
  readier.join();
  ASSERT_EQ(0, r);
  ASSERT_TRUE(fh);
  EXPECT_LT(waited, std::chrono::seconds(2));
  EXPECT_EQ(constructing, rados_fsio(fh)->writing_to());
  /* the constructor cloned no tail chunk, and neither did this open */
  for (const auto& c : chunks_of("obj")) {
    if (c.oid != head.oid) {
      EXPECT_FALSE(bytes_of(clone_of(c, constructing))) << c.oid;
    }
  }
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* plan 9g:  where a small file's session goes, in the bench step beside
 * IoBench;  disabled, and skipped when built without
 * WITH_RGW_FSIO_PHASES.  128 sessions of a 4 KiB write each, as librgw
 * runs them (the open, the write, the attributes at close, the close), on
 * new names (create) and on existing objects (existing);  each mode three
 * times, its median session time reported, and each phase's time and
 * calls per session over all of them:  [ bench ] session lines, and
 * [ phase ] mode, name, microseconds and calls per session */
TEST_F(FSIORados, DISABLED_SessionBench)
{
  using FO = rgw::sal::Object::FSIOObject;
  using Phase = rgw::sal::RadosFSIOObject::Phase;
  using bench_clock = std::chrono::steady_clock;
  {
    ASSERT_EQ(0, put("probe", "x"));
    auto w = open("probe", true);
    ASSERT_TRUE(w);
    const bool on = rados_fsio(w)->phases().has_value();
    ASSERT_EQ(0, w->close(env->dpp.get(), FO::CLOSE_FLAG_DISCARD));
    if (!on) {
      GTEST_SKIP() << "built without WITH_RGW_FSIO_PHASES";
    }
  }
  constexpr int n = 128, reps = 3;
  constexpr uint64_t size = 4 * 1024;
  const std::string data = pattern(size, 3);
  for (const bool create : {true, false}) {
    const char* mode = create ? "create" : "existing";
    rgw::sal::RadosFSIOObject::Phases sum;
    std::vector<double> times;
    for (int t = 0; t < reps; ++t) {
      std::vector<std::string> keys;
      for (int i = 0; i < n; ++i) {
	keys.push_back(fmt::format("session-{}-{}-{}", mode, t, i));
	if (!create) {
	  ASSERT_EQ(0, put(keys.back(), "old"));
	}
      }
      const auto t0 = bench_clock::now();
      for (const auto& key : keys) {
	auto obj = bucket->get_object(rgw_obj_key(key));
	auto [r, w] = fsio_open(obj.get(), env->dpp.get(), FO::OPEN_FLAG_WRITE |
	  (create ? FO::OPEN_FLAG_CREATE | FO::OPEN_FLAG_EXCL : 0));
	ASSERT_EQ(0, r) << key;
	ASSERT_EQ(0, write(w, 0, {data})) << key;
	/* a session's attribute write:  to the object (A.1, §7) */
	rgw::sal::Attrs attrs;
	attrs["user.rgw.x-amz-meta-bench"].append("session");
	ASSERT_EQ(0, w->fsetattrs(env->dpp.get(), attrs, 0)) << key;
	ASSERT_EQ(0, w->close(env->dpp.get(), 0)) << key;
	const auto p = *rados_fsio(w)->phases();
	for (size_t k = 0; k < size_t(Phase::n); ++k) {
	  sum.t[k] += p.t[k];
	  sum.calls[k] += p.calls[k];
	}
	sum.busy += p.busy;
	sum.slept += p.slept;
	sum.publish_retries += p.publish_retries;
      }
      times.push_back(
	std::chrono::duration<double>(bench_clock::now() - t0).count());
    }
    std::sort(times.begin(), times.end());
    const double secs = times[times.size() / 2];
    std::cout << "[ bench ] session\t" << size << '\t' << mode << '\t'
	      << fmt::format("{:.1f}\t{:.1f}", n * size / double(MiB) / secs,
			     secs * 1e6 / n) << std::endl;
    const double sessions = double(n) * reps;
    auto us = [&] (Phase ph) {
      return std::chrono::duration<double, std::micro>(
	sum.t[size_t(ph)]).count() / sessions;
    };
    for (size_t k = 0; k < size_t(Phase::n); ++k) {
      const auto ph = Phase(k);
      double v = us(ph);
      if (ph == Phase::construct) {
	v -= us(Phase::ready);
      } else if (ph == Phase::write) {
	v -= us(Phase::extend);
      }
      std::cout << "[ phase ] " << mode << '\t'
		<< rgw::sal::RadosFSIOObject::phase_name(ph) << '\t'
		<< fmt::format("{:.1f}\t{:.2f}", v, sum.calls[k] / sessions)
		<< std::endl;
    }
    std::cout << "[ phase ] " << mode << "\tbusy\t"
	      << fmt::format("{:.1f}\t{:.2f}",
			     std::chrono::duration<double, std::micro>(
			       sum.slept).count() / sessions,
			     sum.busy / sessions) << std::endl;
    std::cout << "[ phase ] " << mode << "\tretries\t0.0\t"
	      << fmt::format("{:.2f}", sum.publish_retries / sessions)
	      << std::endl;
  }
}

/* §4.5, plan 9f:  the I/O benchmark fsio_validate.rs's bench step runs;
 * disabled, since it measures rather than tests.  Only each case's I/O is
 * timed:  writes and reads by call size, with one chunk operation at a
 * time on one thread (w1t1, the path before §4.5), a call's chunks
 * together on one thread (w16t1), and eight threads on one handle
 * (w16t8);  RGW PUTs and ranged GETs of the call size are the reference.
 * Each case runs three times, its median time reported.  One line per
 * case:  [ bench ] op, bytes per call, mode, MiB/s, and microseconds per
 * call.  Reads check what they read */
TEST_F(FSIORados, DISABLED_IoBench)
{
  using FO = rgw::sal::Object::FSIOObject;
  using bench_clock = std::chrono::steady_clock;
  auto& conf = g_ceph_context->_conf;
  const auto window0 = conf.get_val<uint64_t>("rgw_fsio_io_window");
  struct Mode { const char* name; uint64_t window; int threads; };
  const Mode modes[] = {{"w1t1", 1, 1}, {"w16t1", 16, 1}, {"w16t8", 16, 8}};
  const uint64_t sizes[] = {4 * 1024, 64 * 1024, MiB, 16 * MiB};
  constexpr int reps = 3;
  auto median = [] (std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  };
  auto total_for = [] (uint64_t size) {
    return std::max<uint64_t>(size == 4 * 1024 ? 4 * MiB : 64 * MiB, 8 * size);
  };
  auto report = [] (const char* op, uint64_t size, const char* mode,
		    uint64_t total, double secs, int threads) {
    const double calls = double(total / size);
    std::cout << "[ bench ] " << op << '\t' << size << '\t' << mode << '\t'
	      << fmt::format("{:.1f}\t{:.1f}", (total / double(MiB)) / secs,
			     secs * 1e6 * threads / calls) << std::endl;
  };
  /* fn(ofs) over [0, total) in calls of size, the range split into one
   * contiguous region per thread:  the wall-clock seconds, and errors */
  auto run = [] (uint64_t total, uint64_t size, int threads, auto&& fn) {
    std::atomic<int> errors{0};
    const uint64_t per = total / threads;
    const auto t0 = bench_clock::now();
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t) {
      ts.emplace_back([&, t] {
	for (uint64_t ofs = t * per; ofs < (t + 1) * per; ofs += size) {
	  if (fn(ofs) != 0) {
	    ++errors;
	    return;
	  }
	}
      });
    }
    for (auto& th : ts) {
      th.join();
    }
    return std::make_pair(
      std::chrono::duration<double>(bench_clock::now() - t0).count(),
      errors.load());
  };

  for (const uint64_t size : sizes) {
    const uint64_t total = total_for(size);
    const std::string buf = pattern(size, 7);
    for (const auto& m : modes) {
      conf.set_val("rgw_fsio_io_window", std::to_string(m.window));
      std::vector<double> times;
      for (int t = 0; t < reps; ++t) {
	const auto key = fmt::format("bench-w-{}-{}-{}", size, m.name, t);
	ASSERT_EQ(0, put(key, "x"));
	auto w = open(key, true);
	ASSERT_TRUE(w);
	auto [secs, errors] = run(total, size, m.threads, [&] (uint64_t ofs) {
	  struct iovec iov{const_cast<char*>(buf.data()), buf.size()};
	  uint64_t n = 0;
	  return w->pwritev(&iov, 1, ofs, &n, 0);
	});
	EXPECT_EQ(0, errors) << key;
	times.push_back(secs);
	ASSERT_EQ(0, w->close(env->dpp.get(), FO::CLOSE_FLAG_DISCARD));
      }
      report("write", size, m.name, total, median(times), m.threads);
    }
    /* RGW:  PUTs of the call size */
    {
      std::vector<double> times;
      for (int t = 0; t < reps; ++t) {
	int errors = 0;
	const auto t0 = bench_clock::now();
	for (uint64_t i = 0; i < total / size; ++i) {
	  /* a key per repetition:  each a create, as the FSIO cases' are */
	  errors += put(fmt::format("bench-rgw-{}-{}-{}", size, t, i), buf) != 0;
	}
	times.push_back(
	  std::chrono::duration<double>(bench_clock::now() - t0).count());
	EXPECT_EQ(0, errors);
      }
      report("write", size, "rgw", total, median(times), 1);
    }
  }

  for (const uint64_t size : sizes) {
    const uint64_t total = total_for(size);
    const std::string data = pattern(total, 9);
    const auto key = fmt::format("bench-r-{}", size);
    ASSERT_EQ(0, put(key, data));
    {
      /* one untimed read first, so no mode reads a colder cache than the
       * others */
      std::string warm;
      ASSERT_EQ(0, get(key, &warm));
    }
    for (const auto& m : modes) {
      conf.set_val("rgw_fsio_io_window", std::to_string(m.window));
      auto r = open(key, false);
      ASSERT_TRUE(r);
      std::vector<double> times;
      for (int t = 0; t < reps; ++t) {
	std::string got(total, '\0');
	auto [secs, errors] = run(total, size, m.threads, [&] (uint64_t ofs) {
	  struct iovec iov{got.data() + ofs, size};
	  uint64_t n = 0;
	  const int e = r->preadv(&iov, 1, ofs, &n, 0);
	  return e ? e : (n == size ? 0 : -EIO);
	});
	EXPECT_EQ(0, errors) << key << " " << m.name;
	EXPECT_TRUE(got == data) << key << " " << m.name << " read wrong bytes";
	times.push_back(secs);
      }
      report("read", size, m.name, total, median(times), m.threads);
      ASSERT_EQ(0, r->close(env->dpp.get(), 0));
    }
    /* RGW:  ranged GETs of the call size */
    {
      auto obj = bucket->get_object(rgw_obj_key(key));
      auto rop = obj->get_read_op();
      ASSERT_EQ(0, rop->prepare(null_yield, env->dpp.get()));
      std::vector<double> times;
      for (int t = 0; t < reps; ++t) {
	std::string got;
	got.reserve(total);
	int errors = 0;
	const auto t0 = bench_clock::now();
	for (uint64_t ofs = 0; ofs < total; ofs += size) {
	  /* a read returns at most a stripe:  the call's range, piece by
	   * piece */
	  const int64_t last = ofs + size - 1;
	  for (int64_t at = ofs; at <= last; ) {
	    ceph::buffer::list bl;
	    const int n = rop->read(at, last, bl, null_yield, env->dpp.get());
	    if (n <= 0) {
	      ++errors;
	      break;
	    }
	    got.append(bl.to_str());
	    at += n;
	  }
	}
	times.push_back(
	  std::chrono::duration<double>(bench_clock::now() - t0).count());
	EXPECT_EQ(0, errors);
	EXPECT_TRUE(got == data) << key << " rgw read wrong bytes";
      }
      report("read", size, "rgw", total, median(times), 1);
    }
  }
  conf.set_val("rgw_fsio_io_window", std::to_string(window0));
}

/* the driver's step 3, element 5:  how long a writer's open takes to
 * construct objects of growing chunk counts, against rgw_fsio_join_wait
 * (plan §6.13).  A measurement, not a check:  disabled in ordinary runs,
 * run by fsio_validate.rs --clone-latency.  The time is the whole open,
 * its fsio_join and fsio_ready as well as the clones;  per chunk, the
 * clones'.  Once one at a time, once at rgw_fsio_clone_window's default */
TEST_F(FSIORados, DISABLED_CloneLatency)
{
  for (const char* window : {"1", "10"})
  for (const int chunks : {64, 256, 512}) {
    g_conf().set_val_or_die("rgw_fsio_clone_window", window);
    const std::string key = fmt::format("clone-latency-{}-{}", window, chunks);
    const uint64_t size = uint64_t(chunks) << 22;	// 4 MiB chunks
    {
      auto obj = bucket->get_object(rgw_obj_key(key));
      auto writer = env->driver->get_atomic_writer(
	env->dpp.get(), null_yield, obj.get(), owner, nullptr, 0,
	gen_rand_alphanumeric(g_ceph_context, 16));
      ASSERT_EQ(0, writer->prepare(null_yield));
      const std::string piece(4 << 20, 'c');
      for (uint64_t ofs = 0; ofs < size; ofs += piece.size()) {
	ceph::buffer::list bl;
	bl.append(piece);
	ASSERT_EQ(0, writer->process(std::move(bl), ofs));
      }
      ASSERT_EQ(0, writer->process({}, size));
      ceph::real_time mtime;
      rgw::sal::Attrs attrs;
      req_context rctx{env->dpp.get(), null_yield, nullptr};
      ASSERT_EQ(0, writer->complete(size, "", &mtime, ceph::real_time(), attrs,
				    std::nullopt, ceph::real_time(), nullptr,
				    nullptr, nullptr, nullptr, nullptr, rctx, 0));
    }
    const auto start = std::chrono::steady_clock::now();
    auto fh = open(key, true);
    const auto ms = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - start).count();
    ASSERT_TRUE(fh);
    std::cout << fmt::format("CLONE_LATENCY window={} chunks={} ms={:.0f} "
			     "per_chunk_ms={:.2f}", window, chunks, ms,
			     ms / chunks)
	      << std::endl;
  }
  g_conf().set_val_or_die("rgw_fsio_clone_window", "10");
}

/* the driver's step 3, element 3:  the versioned open (FSIO design §2.5,
 * §3.1, §4.1, §4.3) */
class FSIORadosVersioned : public FSIORados {
protected:
  void SetUp() override {
    FSIORados::SetUp();
    set_versioning(BUCKET_VERSIONED);
  }
};

/* the same, its open counted on a version's instance head (§2.5) */
TEST_F(FSIORadosVersioned, LateExpiryKeepsANewInstanceCount)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const uint64_t self = rados->fsio_incarnation();
  OtherGateway gw{*bucket};
  const uint64_t before = 5, after = 9;
  int n = 0;
  for (const bool graced : {false, true}) {
    SCOPED_TRACE(fmt::format("graced {}", graced));
    const auto key = fmt::format("late{}", n++);
    std::string inst;
    ASSERT_EQ(0, put(key, "data", &inst));
    const auto ih = instance_of(key, inst);
    const auto ioc = ioc_of(ih.pool);
    auto count = [&](uint64_t handle) {
      cls_rgw_fsio_ocnt_op in;
      in.holder = {gw.inc, handle};
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::ocnt_add(in, nullptr));
      return gw.run(std::move(op), ih.oid, ioc);
    };
    const rgw_obj_key ikey{key, inst};
    const auto hint = gw.hint(ikey, ih.oid, before,
			      cls_rgw_fsio_hint_target::INSTANCE_HEAD);
    ASSERT_EQ(0, count(before));
    {
      cls_rgw_fsio_ocnt_op in;
      in.expired = {gw.inc};
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::ocnt_expire(in, nullptr));
      ASSERT_EQ(0, gw.run(std::move(op), ih.oid, ioc));
    }
    gw.hint(ikey, ih.oid, after, cls_rgw_fsio_hint_target::INSTANCE_HEAD);
    ASSERT_EQ(0, count(after));
    EXPECT_EQ(0, rados->fsio_expire_hint(
		env->dpp.get(), OtherGateway::shard(ih.oid), hint, {self, 0},
		hint.handle, false, graced));
    const auto now = ocnt_of(ih);
    EXPECT_TRUE(now && now->holders.contains({gw.inc, after}))
      << "its new count removed";
  }
}

/* a reader counts itself on the instance the OLH names, hinted there and
 * on the OLH, and joins the OLH naming the instance;  its close takes all
 * of it away */
TEST_F(FSIORadosVersioned, VersionedReaderCountsOnTheInstance)
{
  std::string inst;
  ASSERT_EQ(0, put("obj", std::string(9 << 20, 'v'), &inst));
  ASSERT_FALSE(inst.empty());
  const auto olh = head_of("obj");
  const auto ih = instance_of("obj", inst);
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  auto* hdl = rados_fsio(fh);
  const auto h = hdl->handle();
  EXPECT_EQ(inst, hdl->instance());

  auto oc = ocnt_of(ih);
  ASSERT_TRUE(oc);
  EXPECT_EQ(1u, oc->holders.count(h));
  EXPECT_EQ(1, open_hints(ih, h, cls_rgw_fsio_hint_target::INSTANCE_HEAD));
  EXPECT_EQ(1, open_hints(olh, h));
  auto rec = records_of(olh, h.incarnation);
  ASSERT_TRUE(rec.hdr);
  EXPECT_EQ(inst, rec.hdr->cur_instance);
  ASSERT_TRUE(rec.opens);
  EXPECT_EQ(1u, rec.opens->handles.at(h.handle).chunk_sets.at(hdl->bound()).readers);

  ASSERT_EQ(0, fh->close(env->dpp.get(),
			 rgw::sal::Object::FSIOObject::CLOSE_FLAG_NONE));
  oc = ocnt_of(ih);
  EXPECT_TRUE(!oc || !oc->holders.count(h));
  EXPECT_EQ(0, open_hints(ih, h, cls_rgw_fsio_hint_target::INSTANCE_HEAD));
  EXPECT_EQ(0, open_hints(olh, h));
  EXPECT_FALSE(records_of(olh, h.incarnation).any_fsio);
}

/* a writer's construction clones the instance head itself (§4.1 step 1),
 * with the instance's manifest as the pseudo-manifest, then its tail */
TEST_F(FSIORadosVersioned, VersionedWriterClonesTheInstance)
{
  const std::string data(9 << 20, 'W');
  std::string inst;
  ASSERT_EQ(0, put("obj", data, &inst));
  const auto olh = head_of("obj");
  const auto ih = instance_of("obj", inst);
  auto fh = open("obj", true);
  ASSERT_TRUE(fh);
  auto* hdl = rados_fsio(fh);
  construct(fh);			// its first data write's (§4.1)
  const auto id = hdl->writing_to();
  auto rec = records_of(olh, hdl->handle().incarnation);
  ASSERT_TRUE(rec.hdr);
  const auto* e = entry_of(*rec.hdr, id);
  ASSERT_NE(nullptr, e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, e->state);

  /* the instance head holds the first chunk's data:  its clone is 'd' */
  auto ic = clone_of(ih, id);
  auto ic_bytes = bytes_of(ic);
  ASSERT_TRUE(ic_bytes) << ic.oid;
  EXPECT_EQ(*bytes_of(ih), *ic_bytes);
  ceph::buffer::list pm, man;
  neo().execute(neorados::Object{ic.oid}, [&] {
		  auto x = ioc_of(ic.pool); x.set_key(ic.loc); return x; }(),
		neorados::ReadOp{}.get_xattr("user.rgw.fsio.pm", &pm), nullptr,
		ceph::async::use_blocked);
  neo().execute(neorados::Object{ih.oid}, ioc_of(ih.pool),
		neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &man), nullptr,
		ceph::async::use_blocked);
  EXPECT_TRUE(pm.contents_equal(man));
  for (const auto& c : chunks_of("obj", inst)) {
    auto cl = bytes_of(clone_of(c, id));
    ASSERT_TRUE(cl) << clone_of(c, id).oid;
    EXPECT_EQ(*bytes_of(c), *cl) << clone_of(c, id).oid;
  }
  std::string back;
  ASSERT_EQ(0, get("obj", &back));
  EXPECT_EQ(data, back);
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* an open after a new version counts itself on the new instance */
TEST_F(FSIORadosVersioned, VersionedOpenAfterAPutBindsTheNewVersion)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", std::string(1 << 20, '1'), &i1));
  ASSERT_EQ(0, put("obj", std::string(1 << 20, '2'), &i2));
  ASSERT_NE(i1, i2);
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  auto* hdl = rados_fsio(fh);
  EXPECT_EQ(i2, hdl->instance());
  EXPECT_FALSE(ocnt_of(instance_of("obj", i1)).has_value() &&
	       ocnt_of(instance_of("obj", i1))->holders.count(hdl->handle()));
  auto oc = ocnt_of(instance_of("obj", i2));
  ASSERT_TRUE(oc);
  EXPECT_EQ(1u, oc->holders.count(hdl->handle()));
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §2.5a:  the OLH naming the null version, the open joins the head as an
 * unversioned one does:  no instance count */
TEST_F(FSIORadosVersioned, NullVersionOpensAsUnversioned)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", std::string(1 << 20, '1'), &i1));
  set_versioning(BUCKET_VERSIONED | BUCKET_VERSIONS_SUSPENDED);
  ASSERT_EQ(0, put("obj", std::string(1 << 20, 'n')));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  auto* hdl = rados_fsio(fh);
  EXPECT_TRUE(hdl->instance().empty());
  auto oc = ocnt_of(instance_of("obj", i1));
  EXPECT_TRUE(!oc || !oc->holders.count(hdl->handle()));
  auto rec = records_of(head_of("obj"), hdl->handle().incarnation);
  ASSERT_TRUE(rec.opens);
  EXPECT_EQ(1u, rec.opens->handles.at(hdl->handle().handle)
		  .chunk_sets.at(hdl->bound()).readers);
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §4.1 step 1:  a handle counted on a version that was rewritten in place
 * since (A13) constructs from the content it counted for:  the deferred
 * record's sibling and manifest, not the rewritten instance head's */
TEST_F(FSIORadosVersioned, WriterConstructsFromTheDeferredSibling)
{
  std::string inst;
  ASSERT_EQ(0, put("obj", std::string(9 << 20, 'o'), &inst));
  const auto ih = instance_of("obj", inst);
  const auto old_chunks = chunks_of("obj", inst);
  ceph::buffer::list old_manifest;
  neo().execute(neorados::Object{ih.oid}, ioc_of(ih.pool),
		neorados::ReadOp{}.get_xattr(RGW_ATTR_MANIFEST, &old_manifest),
		nullptr, ceph::async::use_blocked);

  auto fh = open("obj", false);		// counted on the old content
  ASSERT_TRUE(fh);
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  ASSERT_EQ(0, rados->rewrite_obj(bucket->get_info(),
				  rgw_obj(bucket->get_key(), rgw_obj_key("obj", inst)),
				  env->dpp.get(), null_yield));
  auto oc = ocnt_of(ih);
  ASSERT_TRUE(oc);
  ASSERT_EQ(1u, oc->deferred.size()) << "the rewrite deferred nothing";
  const auto new_chunks = chunks_of("obj", inst);

  ASSERT_EQ(0, fh->begin_write(env->dpp.get(),
			       rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE));
  construct(fh);			// its first data write's (§4.1)
  const auto id = rados_fsio(fh)->writing_to();
  /* the instance head's clone carries the old manifest */
  auto ic = clone_of(ih, id);
  ceph::buffer::list pm;
  boost::system::error_code ec;
  neo().execute(neorados::Object{ic.oid}, [&] {
		  auto x = ioc_of(ic.pool); x.set_key(ic.loc); return x; }(),
		neorados::ReadOp{}.get_xattr("user.rgw.fsio.pm", &pm), nullptr,
		ceph::async::use_blocked[ec]);
  ASSERT_FALSE(ec) << ic.oid << ":  " << ec.message();
  EXPECT_TRUE(pm.contents_equal(old_manifest));
  /* its tail is the old manifest's chunks, not the rewrite's */
  for (const auto& c : old_chunks) {
    if (c.oid != ih.oid) {
      EXPECT_TRUE(bytes_of(clone_of(c, id))) << "no clone of old " << c.oid;
    }
  }
  for (const auto& c : new_chunks) {
    if (c.oid != ih.oid) {
      EXPECT_FALSE(bytes_of(clone_of(c, id))) << "a clone of new " << c.oid;
    }
  }
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* §2.5:  a reader on a version keeps reading it after a put makes a newer
 * one, and after the version is rewritten in place, its head segment then
 * from the deferred sibling */
TEST_F(FSIORadosVersioned, VersionedReaderReadsTheInstance)
{
  const auto a = pattern(9 * MiB, 1), b = pattern(9 * MiB, 2);
  std::string inst;
  ASSERT_EQ(0, put("obj", a, &inst));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  ASSERT_EQ(0, put("obj", b));
  EXPECT_EQ("same", diff(read(fh, 0, 9 * MiB), a, b));
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  ASSERT_EQ(0, rados->rewrite_obj(bucket->get_info(),
				  rgw_obj(bucket->get_key(), rgw_obj_key("obj", inst)),
				  env->dpp.get(), null_yield));
  auto oc = ocnt_of(instance_of("obj", inst));
  ASSERT_TRUE(oc);
  ASSERT_EQ(1u, oc->deferred.size()) << "the rewrite deferred nothing";
  EXPECT_FALSE(rados_fsio(fh)->moved_segment());
  /* the rewrite copied the bytes, so only where they were read shows it */
  EXPECT_EQ("same", diff(read(fh, 0, 9 * MiB), a, b));
  const auto& moved = rados_fsio(fh)->moved_segment();
  ASSERT_TRUE(moved) << "the head segment was read from the rewritten head";
  EXPECT_NE(std::string::npos, moved->find("~fsio_G")) << *moved;
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* the driver's step 8f:  the versioned publish (FSIO design §4.2):  the
 * placeholder and its claim, the leave with the intent, the readers
 * counted and hinted, the instance write, the link, fsio_publish */
class FSIORadosVersionedPublish : public FSIORadosAttrs {
protected:
  void SetUp() override {
    FSIORadosAttrs::SetUp();
    set_versioning(BUCKET_VERSIONED);
  }
  /* the versions a listing shows */
  std::set<std::string> versions(const std::string& key) {
    rgw::sal::Bucket::ListParams params;
    params.list_versions = true;
    params.prefix = key;
    rgw::sal::Bucket::ListResults res;
    EXPECT_EQ(0, bucket->list(env->dpp.get(), params, 1000, res, null_yield));
    std::set<std::string> v;
    for (const auto& e : res.objs) {
      if (e.key.name == key && !e.is_delete_marker()) {
	v.insert(e.key.instance);
      }
    }
    return v;
  }
  std::optional<ceph::buffer::list> xattr_of(const rgw_raw_obj& raw,
					     const std::string& name) {
    boost::container::flat_map<std::string, ceph::buffer::list> attrs;
    boost::system::error_code ec;
    neo().execute(neorados::Object{raw.oid}, ioc_of(raw.pool),
		  neorados::ReadOp{}.get_xattrs(&attrs, nullptr), nullptr,
		  ceph::async::use_blocked[ec]);
    if (ec || !attrs.count(name)) {
      return std::nullopt;
    }
    return attrs[name];
  }
  /* the shadow's chunk-set entry state, on the OLH head */
  std::optional<cls_rgw_fsio_cs_state> state_of(const cls_rgw_fsio_id& id) {
    auto rec = records_of(head_of("obj"), 0);
    if (!rec.hdr) {
      return std::nullopt;
    }
    const auto* e = entry_of(*rec.hdr, id);
    return e ? std::optional(e->state) : std::nullopt;
  }
};

/* stage 3, increments 4-6 (§3.9, §4.2):  versioned rgw_file changes
 * through the driver, a writer's view of them, and the publish that
 * computes the new version's attributes from them */
class FSIORadosVersionedAttrs : public FSIORadosVersionedPublish {
protected:
  /* a handle's view, as a lookup gives it */
  rgw::sal::FSIOView view_of(const std::string& key) {
    rgw::sal::FSIOView view;
    struct stat st{};
    EXPECT_EQ(0, bucket->fsio()->stat_view(env->dpp.get(), rgw_obj_key(key),
					   &st, nullptr, &view, 0));
    return view;
  }
  /* an NFS chmod by name, guarded on a view:  the one a lookup gives now,
   * or one a handle took before (a name since removed has none to give) */
  int chmod(const std::string& key, uint32_t mode,
	    std::optional<rgw::sal::FSIOView> view = std::nullopt) {
    auto* fd = bucket->fsio();
    if (!fd) {
      return -ENOTSUP;
    }
    if (!view) {
      struct stat st{};
      view.emplace();
      if (int r = fd->stat_view(env->dpp.get(), rgw_obj_key(key), &st,
				nullptr, &*view, 0); r < 0) {
	return r;
      }
    }
    rgw::sal::FSIOAttrSet set;
    set.mode = mode;
    return fd->setattrs(env->dpp.get(), rgw_obj_key(key), set, {}, nullptr,
			*view, nullptr, nullptr, 0);
  }
  /* the permission bits an object's xattrs hold, if any */
  static std::optional<uint32_t> mode_in(
    const std::map<std::string, ceph::buffer::list>& x) {
    const auto a = cls_rgw_fsio::load_head_attrs(x).fields;
    if (!a.identity.has(cls_rgw_fsio_identity::MODE)) {
      return std::nullopt;
    }
    return a.identity.mode & 07777;
  }
  std::optional<uint32_t> mode_of(const rgw_raw_obj& raw) {
    boost::container::flat_map<std::string, ceph::buffer::list> attrs;
    boost::system::error_code ec;
    neo().execute(neorados::Object{raw.oid}, ioc_of(raw.pool),
		  neorados::ReadOp{}.get_xattrs(&attrs, nullptr), nullptr,
		  ceph::async::use_blocked[ec]);
    if (ec) {
      return std::nullopt;
    }
    return mode_in({attrs.begin(), attrs.end()});
  }
  /* put(), at a given OLH epoch:  as a multisite sync's version links */
  int put_at(const std::string& key, const std::string& data, uint64_t epoch,
	     std::string* instance) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    obj->gen_rand_obj_instance_name();
    *instance = obj->get_key().instance;
    auto writer = env->driver->get_atomic_writer(
      env->dpp.get(), null_yield, obj.get(), owner, nullptr, epoch,
      gen_rand_alphanumeric(g_ceph_context, 16));
    if (int r = writer->prepare(null_yield); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    bl.append(data);
    if (int r = writer->process(std::move(bl), 0); r < 0) {
      return r;
    }
    if (int r = writer->process({}, data.size()); r < 0) {
      return r;
    }
    ceph::real_time mtime;
    rgw::sal::Attrs attrs;
    req_context rctx{env->dpp.get(), null_yield, nullptr};
    return writer->complete(data.size(), "", &mtime, ceph::real_time(),
			    attrs, std::nullopt, ceph::real_time(), nullptr,
			    nullptr, nullptr, nullptr, nullptr, rctx, 0);
  }
  /* the epoch the session's publish recorded at its leave */
  uint64_t publish_epoch() {
    auto rec = records_of(head_of("obj"), 0);
    if (rec.hdr) {
      for (const auto& e : rec.hdr->chunk_sets) {
	if (e.publishing) {
	  return e.publishing->olh_epoch;
	}
      }
    }
    return 0;
  }
  /* S3's tagging write on the version named, or ("") the current one,
   * guarded on the tags it read, as PutObjectTagging (item 7) */
  int s3_tag(const std::string& key, const std::string& inst,
	     const std::string& v) {
    auto obj = bucket->get_object(rgw_obj_key(key, inst));
    ceph::buffer::list bl;
    bl.append(v);
    rgw::sal::AttrGuard g;
    const auto t = xattr_of(inst.empty() ? instance_of(key, olh_instance(key))
				     : instance_of(key, inst), RGW_ATTR_TAGS);
    g.values[RGW_ATTR_TAGS] = t ? *t : ceph::buffer::list{};
    return obj->modify_obj_attrs(RGW_ATTR_TAGS, bl, null_yield,
				 env->dpp.get(), rgw::sal::FLAG_LOG_OP, &g);
  }
  /* DELETE ?versionId= */
  int remove_version(const std::string& key, const std::string& inst) {
    auto obj = bucket->get_object(rgw_obj_key(key, inst));
    auto del = obj->get_delete_op();
    del->params.bucket_owner = bucket->get_owner();
    del->params.versioning_status = bucket->get_info().versioning_status();
    return del->delete_obj(env->dpp.get(), null_yield, 0);
  }
};

/* §4.2 step 3a (gap 2):  a publish displacing the null version tags the
 * head, its instance head;  a chmod by the head form is BUSY till the
 * link, and the tag is gone after */
/* A.8:  a version under retention or legal hold keeps its identity:  an
 * NFS chmod returns EPERM, one to the mode it has passes */
TEST_F(FSIORadosVersionedAttrs, ALockedVersionKeepsItsIdentity)
{
  for (const char* attr : {RGW_ATTR_OBJECT_RETENTION, RGW_ATTR_OBJECT_LEGAL_HOLD}) {
    SCOPED_TRACE(attr);
    const std::string key = std::string("locked-") + attr;
    rgw::sal::Attrs attrs;
    attrs[attr].append("as stored");
    std::string inst;
    ASSERT_EQ(0, put(key, "abc", &inst, attrs));
    EXPECT_EQ(-EPERM, chmod(key, 0600));
    const auto was = mode_of(instance_of(key, inst));
    if (was) {
      EXPECT_EQ(0, chmod(key, *was)) << "the mode it has";
    }
  }
}

/* A.8:  a version under retention or legal hold keeps its user metadata
 * against a Swift POST, routed:  a new value returns EACCES and changes
 * nothing;  the same value passes */
TEST_F(FSIORadosVersionedAttrs, ALockedVersionKeepsItsUserMetadata)
{
  const std::string color = "user.rgw.x-amz-meta-color";
  for (const char* attr : {RGW_ATTR_OBJECT_RETENTION, RGW_ATTR_OBJECT_LEGAL_HOLD}) {
    SCOPED_TRACE(attr);
    const std::string key = std::string("locked-meta-") + attr;
    rgw::sal::Attrs attrs;
    attrs[attr].append("as stored");
    attrs[color].append("blue");
    std::string inst;
    ASSERT_EQ(0, put(key, "abc", &inst, attrs));
    /* as RGWPutMetadataObject::execute():  its guard set, then the
     * request's user metadata */
    auto swift_post = [&](const char* value) {
      auto obj = bucket->get_object(rgw_obj_key(key));
      EXPECT_EQ(0, obj->get_obj_attrs(null_yield, env->dpp.get()));
      const auto g = rgw::sal::AttrGuard::of(
	obj->get_attrs(),
	{RGW_ATTR_ACL, RGW_ATTR_TAGS, RGW_ATTR_DELETE_AT,
	 RGW_ATTR_OBJECT_RETENTION, RGW_ATTR_OBJECT_LEGAL_HOLD});
      rgw::sal::Attrs set, rm;
      set[color].append(value);
      return obj->set_obj_attrs(env->dpp.get(), &set, &rm, null_yield,
				rgw::sal::FLAG_LOG_OP, &g);
    };
    EXPECT_EQ(-EACCES, swift_post("red"));
    const auto got = xattr_of(instance_of(key, inst), color);
    ASSERT_TRUE(got);
    EXPECT_EQ("blue", got->to_str()) << "the refused change applied";
    EXPECT_EQ(0, swift_post("blue")) << "the value it has";
  }
}

TEST_F(FSIORadosVersionedAttrs, NullVersionDisplacedIsBusy)
{
  set_versioning(BUCKET_VERSIONED | BUCKET_VERSIONS_SUSPENDED);
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  set_versioning(BUCKET_VERSIONED);
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  int during = 0;
  rados_fsio(w)->after_instance_write([&] { during = chmod("obj", 0600); });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, during);
  EXPECT_FALSE(xattr_of(head_of("obj"), "user.rgw.fsio.displaced_by"))
    << "the displacement tag left on the head";
  EXPECT_NE("null", olh_instance("obj"));
}

/* §3.9 step 5a, §4.2 step 3a (gap 3):  a delete marker current during
 * the session:  the chmod is no-target, kept in the session's record;
 * the publish tags the newest version that is not a marker, counts the
 * content replaced, and publishes the chmod */
TEST_F(FSIORadosVersionedAttrs, MarkerCurrentKeepsTheSessionsChmod)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto held = view_of("obj");		// as the client's handle holds it
  ASSERT_EQ(0, remove("obj"));			// a delete marker
  ASSERT_EQ(0, chmod("obj", 0600, held));
  bool tagged = false;
  rados_fsio(w)->after_instance_write([&] {
    tagged = xattr_of(instance_of("obj", i1),
		      "user.rgw.fsio.displaced_by").has_value();
  });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_TRUE(tagged) << "the newest version that is not a marker untagged";
  const auto mine = rados_fsio(w)->placed_instance();
  EXPECT_EQ(mine, olh_instance("obj"));
  EXPECT_EQ(std::optional<uint32_t>(0600), mode_of(instance_of("obj", mine)));
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"));
}

/* §2.5 (gap 4):  the version the session joined removed under it:  its
 * attributes from the sibling the removal kept, with the session's
 * change, in the version it publishes */
TEST_F(FSIORadosVersionedAttrs, RemovedParentReadFromItsSibling)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  const std::string color = "user.rgw.x-amz-meta-color";
  {
    neorados::WriteOp op;
    ceph::buffer::list bl;
    bl.append(std::string("blue\0", 5));
    op.setxattr(color, std::move(bl));
    const auto ih = instance_of("obj", i1);
    neo().execute(neorados::Object{ih.oid}, ioc_of(ih.pool), std::move(op),
		  ceph::async::use_blocked);
  }
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, put("obj", "other", &i2));
  ASSERT_EQ(0, remove_version("obj", i1));
  ASSERT_EQ(0, chmod("obj", 0600));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto mine = olh_instance("obj");
  ASSERT_NE(i2, mine);
  const auto ih = instance_of("obj", mine);
  EXPECT_EQ(std::optional<uint32_t>(0600), mode_of(ih));
  auto c = xattr_of(ih, color);
  ASSERT_TRUE(c) << "the removed parent's attribute lost";
  EXPECT_EQ(std::string("blue\0", 5), c->to_str());
}

/* §4.7 rule 7, D1, versioned (2026-12-06, found by the live checker):  a
 * reader of a version moves to the version an S3 PUT linked at its next
 * revalidate, as an unversioned reader moves to the new object;  its
 * count goes with it */
TEST_F(FSIORadosVersionedAttrs, ReaderFollowsANewVersion)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '1'), &i1));
  auto fh = open("obj", false);
  ASSERT_TRUE(fh);
  EXPECT_EQ("11", read(fh, 0, 2));
  ASSERT_EQ(0, put("obj", std::string(9 << 20, '2'), &i2));
  EXPECT_EQ("11", read(fh, 0, 2)) << "moved before the gateway learned";
  ASSERT_EQ(0, fh->revalidate(env->dpp.get(), 0));
  EXPECT_EQ("22", read(fh, 0, 2)) << "the reader stayed on the old version";
  const auto h = rados_fsio(fh)->handle();
  auto c2 = ocnt_of(instance_of("obj", i2));
  ASSERT_TRUE(c2);
  EXPECT_TRUE(c2->holders.count(h)) << "not counted on the new version";
  auto c1 = ocnt_of(instance_of("obj", i1));
  EXPECT_TRUE(!c1 || !c1->holders.count(h)) << "still counted on the old";
  ASSERT_EQ(0, fh->close(env->dpp.get(), 0));
}

/* R5, versioned (found by the live checker, 2026-12-06):  a self-copy
 * links a new version under a new tail, carrying the lineage, so a writer
 * joined on the old one is not replaced by it:  its publish keeps the new
 * version's attributes, an S3 tagging write on it included */
TEST_F(FSIORadosVersionedAttrs, SelfCopyKeepsTheWritersSessionUnreplaced)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  {
    RGWObjectCtx sctx(env->driver), dctx(env->driver);
    auto info = bucket->get_info();
    const rgw_obj o(bucket->get_key(), rgw_obj_key("obj"));
    std::map<std::string, ceph::buffer::list> attrs;
    jspan_context trace(false, false);
    ceph::real_time mtime;
    auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
    ASSERT_EQ(0, rados->copy_obj(sctx, dctx, owner, rgw_user(), nullptr,
				 rgw_zone_id(), o, o, info, info,
				 info.placement_rule, nullptr, &mtime, nullptr,
				 nullptr, false, nullptr, nullptr,
				 RGWRados::ATTRSMOD_NONE, false, attrs,
				 RGWObjCategory::Main, 0, ceph::real_time(),
				 nullptr, nullptr, nullptr, nullptr, nullptr,
				 nullptr, env->dpp.get(), null_yield, trace));
  }
  const auto v2 = olh_instance("obj");
  ASSERT_NE(i1, v2) << "the self-copy linked no new version";
  /* S3 tags never enter a session's changes:  only an unreplaced publish
   * keeps the current version's */
  ASSERT_EQ(0, s3_tag("obj", "", "after"));
  ASSERT_EQ(0, chmod("obj", 0600));
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto mine = instance_of("obj", olh_instance("obj"));
  EXPECT_EQ(std::optional<uint32_t>(0600), mode_of(mine));
  auto t = xattr_of(mine, RGW_ATTR_TAGS);
  ASSERT_TRUE(t) << "the session counted replaced by the self-copy";
  EXPECT_EQ("after", t->to_str());
}

/* item 7 (stage 3):  S3's attribute writes in a versioned bucket go
 * through fsio_s3_setattrs on the version named, or the one the OLH
 * names;  another version is untouched */
TEST_F(FSIORadosVersionedAttrs, S3TaggingGoesToTheVersion)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", pattern(MiB, 1), &i1));
  ASSERT_EQ(0, put("obj", pattern(MiB, 2), &i2));
  ASSERT_EQ(0, s3_tag("obj", "", "cur"));
  auto t = xattr_of(instance_of("obj", i2), RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("cur", t->to_str());
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), RGW_ATTR_TAGS));
  ASSERT_EQ(0, s3_tag("obj", i1, "old"));
  t = xattr_of(instance_of("obj", i1), RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("old", t->to_str());
  EXPECT_EQ("cur", xattr_of(instance_of("obj", i2), RGW_ATTR_TAGS)->to_str());
}

/* item 7, §4.2 step 3a (DECISIONS 2026-12-22):  a tagging write to the
 * version a publish displaces, between its step 3a and its link, lands on
 * the displaced version, as one racing a PUT does (invariants 9, 14);
 * the publish completes, the new version keeping what it inherited, and
 * the tag is gone after */
TEST_F(FSIORadosVersionedAttrs, S3TaggingWhileDisplacingLandsOnIt)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  int during = -1;
  bool tagged = false;
  rados_fsio(w)->after_instance_write([&] {
    tagged = xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by")
      .has_value();
    during = s3_tag("obj", i1, "x");
  });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_TRUE(tagged) << "the tagging write did not meet the displacement";
  EXPECT_EQ(0, during);
  auto t = xattr_of(instance_of("obj", i1), RGW_ATTR_TAGS);
  ASSERT_TRUE(t) << "not written to the displaced version";
  EXPECT_EQ("x", t->to_str());
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"));
  const auto mine = olh_instance("obj");
  ASSERT_NE(i1, mine);
  EXPECT_FALSE(xattr_of(instance_of("obj", mine), RGW_ATTR_TAGS))
    << "the new version took a change made after its read";
  ASSERT_EQ(0, s3_tag("obj", "", "after"));
  EXPECT_EQ("after", xattr_of(instance_of("obj", mine), RGW_ATTR_TAGS)
	    ->to_str());
}

/* DECISIONS 2026-12-06:  a displacement tag no publish names (a dead
 * publisher's) holds nothing:  an NFS chmod and an S3 tagging write each
 * find it dead, remove it and apply */
TEST_F(FSIORadosVersionedAttrs, DeadTagIsCleared)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(MiB, 1), &i1));
  auto tag = [&] {
    neorados::WriteOp op;
    ceph::buffer::list bl;
    bl.append("kdead");
    op.setxattr("user.rgw.fsio.displaced_by", std::move(bl));
    const auto ih = instance_of("obj", i1);
    neo().execute(neorados::Object{ih.oid}, ioc_of(ih.pool), std::move(op),
		  ceph::async::use_blocked);
  };
  tag();
  ASSERT_EQ(0, s3_tag("obj", "", "t"));
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"))
    << "the S3 write left the dead tag";
  tag();
  ASSERT_EQ(0, chmod("obj", 0600));
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"))
    << "the chmod left the dead tag";
  EXPECT_EQ(std::optional<uint32_t>(0600), mode_of(instance_of("obj", i1)));
}

/* §3.9:  a versioned object's chmod goes to the version the OLH names,
 * not to the OLH head */
TEST_F(FSIORadosVersionedAttrs, ChmodGoesToTheCurrentVersion)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", "abc", &i1));
  ASSERT_EQ(0, chmod("obj", 0640));
  EXPECT_EQ(std::optional<uint32_t>(0640), mode_of(instance_of("obj", i1)));
  EXPECT_FALSE(mode_of(head_of("obj"))) << "written to the OLH head";
}

/* §4.2 step 3a:  unreplaced -- the session's parent the version current --
 * the publish takes the displaced version's attributes, the chmod made
 * during the session among them */
/* stage 4, increment 6:  a versioned overwrite's identity, through the
 * gateway:  the version's identity when the session began overwriting,
 * a chmod before it taken, one after it not;  and an appender's later
 * write below the size takes the identity its changes left */
TEST_F(FSIORadosVersionedAttrs, VersionedOverwriteIdentity)
{
  auto overwrite_mode = [&](const std::string& key) -> std::optional<uint32_t> {
    struct stat st{};
    rgw::sal::FSIOView v;
    EXPECT_EQ(0, bucket->fsio()->stat_view(env->dpp.get(), rgw_obj_key(key),
					    &st, nullptr, &v, 0));
    if (!v.overwrite) {
      return std::nullopt;
    }
    return v.overwrite->mode & 07777;
  };
  ASSERT_EQ(0, put("over", pattern(MiB, 1)));
  ASSERT_EQ(0, chmod("over", 0600));
  {
    auto w = open("over", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 0, {"A"}));
    EXPECT_EQ(std::optional<uint32_t>(0600), overwrite_mode("over"));
    ASSERT_EQ(0, chmod("over", 0644));	// the widening
    EXPECT_EQ(std::optional<uint32_t>(0600), overwrite_mode("over"))
      << "set when the overwrite began";
    ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
    EXPECT_FALSE(overwrite_mode("over")) << "ended at the publish";
  }
  ASSERT_EQ(0, put("app", pattern(MiB, 1)));
  {
    auto w = open("app", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, MiB, {"B"}));
    EXPECT_FALSE(overwrite_mode("app")) << "an append";
    ASSERT_EQ(0, chmod("app", 0640));	// tracked on the session
    ASSERT_EQ(0, write(w, 3, {"C"}));
    EXPECT_EQ(std::optional<uint32_t>(0640), overwrite_mode("app"));
    ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  }
}

/* §2.5a:  the same of a null version, with versioning suspended, and
 * enabled again over it:  its identity is the head's */
TEST_F(FSIORadosVersionedAttrs, NullVersionOverwriteIdentity)
{
  auto overwrite_mode = [&](const std::string& key) -> std::optional<uint32_t> {
    const auto v = view_of(key);
    if (!v.overwrite) {
      return std::nullopt;
    }
    return v.overwrite->mode & 07777;
  };
  for (const bool enabled : {false, true}) {
    SCOPED_TRACE(enabled);
    const std::string key = enabled ? "null-enabled" : "null-suspended";
    set_versioning(BUCKET_VERSIONED | BUCKET_VERSIONS_SUSPENDED);
    ASSERT_EQ(0, put(key, pattern(MiB, 1)));
    ASSERT_EQ(0, chmod(key, 0600));
    if (enabled) {
      set_versioning(BUCKET_VERSIONED);
    }
    auto w = open(key, true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, MiB, {"B"}));
    EXPECT_FALSE(overwrite_mode(key)) << "an append";
    ASSERT_EQ(0, write(w, 0, {"A"}));
    EXPECT_EQ(std::optional<uint32_t>(0600), overwrite_mode(key));
    ASSERT_EQ(0, chmod(key, 0644));	// the widening
    EXPECT_EQ(std::optional<uint32_t>(0600), overwrite_mode(key))
      << "set when the overwrite began";
    ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
    EXPECT_FALSE(overwrite_mode(key)) << "ended at the publish";
  }
}

TEST_F(FSIORadosVersionedAttrs, UnreplacedSessionPublishesTheChmod)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, chmod("obj", 0640));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto i2 = olh_instance("obj");
  ASSERT_NE(i1, i2);
  EXPECT_EQ(std::optional<uint32_t>(0640), mode_of(instance_of("obj", i2)));
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"))
    << "the displacement tag left";
}

/* §3.9, §4.2 step 3a:  replaced -- an S3 PUT linked another version
 * during the session -- the chmod goes to that version and to the
 * session's record;  the publish takes the version it joined with it */
TEST_F(FSIORadosVersionedAttrs, ReplacedSessionKeepsItsChmod)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, put("obj", "other", &i2));
  ASSERT_EQ(i2, olh_instance("obj"));
  ASSERT_EQ(0, chmod("obj", 0600));
  EXPECT_EQ(std::optional<uint32_t>(0600), mode_of(instance_of("obj", i2)));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto i3 = olh_instance("obj");
  ASSERT_NE(i2, i3);
  EXPECT_EQ(std::optional<uint32_t>(0600), mode_of(instance_of("obj", i3)))
    << "the session's change lost from its publish";
  EXPECT_FALSE(mode_of(instance_of("obj", i1))) << "the parent changed";
}

/* Z3:  a versioned writer sees its own chmod */
TEST_F(FSIORadosVersionedAttrs, WriterSeesItsChmod)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, chmod("obj", 0600));
  rgw::sal::Attrs attrs;
  ASSERT_EQ(0, w->fgetattrs(env->dpp.get(), attrs, 0));
  EXPECT_EQ(std::optional<uint32_t>(0600),
	    mode_in({attrs.begin(), attrs.end()}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
}

/* §3.9 step 1, §4.2 step 3a:  from the tag to the link, a chmod of the
 * displaced version is BUSY;  the tag is gone after the publish */
TEST_F(FSIORadosVersionedAttrs, ChmodOfTheDisplacedVersionIsBusy)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  int during = 0;
  rados_fsio(w)->after_instance_write([&] { during = chmod("obj", 0600); });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, during);
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"));
}

/* §4.2:  a version linked between the publish's read and its link at an
 * older epoch than the publish's -- a multisite sync's -- fails the link's
 * expectation;  the publish retargets onto it and is current, its tags
 * cleared everywhere */
TEST_F(FSIORadosVersionedAttrs, RetargetOntoAnOlderEpochsVersion)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  int put_r = -1;
  rados_fsio(w)->after_instance_write([&] {
    put_r = put_at("obj", "synced", publish_epoch() - 1, &i2);
  });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  ASSERT_EQ(0, put_r);
  const auto mine = rados_fsio(w)->placed_instance();
  EXPECT_EQ(mine, olh_instance("obj")) << "the publish lost its link";
  EXPECT_EQ((std::set<std::string>{i1, i2, mine}), versions("obj"));
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"));
  EXPECT_FALSE(xattr_of(instance_of("obj", i2), "user.rgw.fsio.displaced_by"));
}

/* DECISIONS 2026-12-08, the validity fence (F1):  a publish whose link
 * was busy past the wait keeps its attributes and the link's expectation;
 * a version linked meanwhile at an older epoch than the publish's moves
 * the current version, so the retry retargets onto it and is current.
 * Linked without its expectation, it would be current with attributes
 * derived from a version no longer current */
TEST_F(FSIORadosVersionedAttrs, RetryKeepsTheLinksExpectation)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  auto* hdl = rados_fsio(w);
  hdl->after_instance_write([&] { hdl->busy_publish_calls(1000); });
  EXPECT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  ASSERT_TRUE(hdl->linking_kept());
  hdl->busy_publish_calls(0);
  ASSERT_EQ(0, put_at("obj", "synced", publish_epoch() - 1, &i2));
  EXPECT_EQ(i2, olh_instance("obj"));
  const int before = hdl->retarget_count();
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(before + 1, hdl->retarget_count())
    << "the retry linked without its expectation";
  EXPECT_FALSE(hdl->linking_kept());
  const auto mine = hdl->placed_instance();
  EXPECT_EQ(mine, olh_instance("obj"));
  EXPECT_EQ((std::set<std::string>{i1, i2, mine}), versions("obj"));
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"));
  EXPECT_FALSE(xattr_of(instance_of("obj", i2), "user.rgw.fsio.displaced_by"));
}

/* DECISIONS 2026-12-08, the validity fence (F2):  a written publish whose
 * publisher was taken over (an expirer's fsio_expire naming its
 * incarnation) is the expirer's:  its fsio_publish returns CONFLICT, and
 * it is not kept to link again at the next end_write() */
TEST_F(FSIORadosVersionedAttrs, TakenOverPublishIsNotKept)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  auto* hdl = rados_fsio(w);
  hdl->after_instance_write([&] { hdl->busy_publish_calls(1000); });
  EXPECT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  ASSERT_TRUE(hdl->linking_kept());
  hdl->busy_publish_calls(0);
  /* the takeover:  another handle of this incarnation, as an expirer
   * would, names the incarnation presumed dead */
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  auto& neo = static_cast<rgw::sal::RadosStore*>(env->driver)->get_neorados();
  const uint64_t inc = rados->fsio_incarnation();
  auto obj = bucket->get_object(rgw_obj_key("obj"));
  rgw_raw_obj head;
  static_cast<rgw::sal::RadosObject*>(obj.get())->get_raw_obj(&head);
  auto hioc = rgw::init_iocontext(env->dpp.get(), neo, head.pool,
				  ceph::async::use_blocked);
  {
    cls_rgw_fsio_expire_op in;
    in.caller = cls_rgw_fsio_handle{inc, 999999};
    in.expired = {inc};
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::expire(in));
    boost::system::error_code ec;
    neo.execute(neorados::Object{head.oid}, hioc, std::move(op),
		ceph::async::use_blocked[ec]);
    ASSERT_EQ(0, ceph::from_error_code(ec));
  }
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, w->end_write(env->dpp.get(), 0));
  EXPECT_FALSE(hdl->linking_kept()) << "kept to relink a taken-over publish";
}

/* DECISIONS 2026-12-27:  another gateway's pass spares a dead publisher's
 * versioned publish until its window's end, its grace past or not:  a
 * takeover does not abort the claim, and a zombie's instance write and
 * link could land after it.  At the window's end the pass takes it over
 * and completes it, the version current;  the publisher's fences gone
 * with its window (16a's second limit), its kept link finds the publish
 * no longer its own:  CONFLICT, and the link is not kept */
TEST_F(FSIORadosVersionedAttrs, DeadPublishersPublishWaitsForItsWindow)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  auto* hdl = rados_fsio(w);
  hdl->after_instance_write([&] { hdl->busy_publish_calls(1000); });
  EXPECT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  ASSERT_TRUE(hdl->linking_kept());
  hdl->busy_publish_calls(0);
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto mine = hdl->handle();
  const auto head = head_of("obj");
  cls_rgw_fsio_hint hint;
  hint.kind = cls_rgw_fsio_hint_kind::OPEN;
  hint.target = cls_rgw_fsio_hint_target::HEAD;
  hint.bucket = bucket->get_key();
  hint.key = rgw_obj_key("obj");
  hint.incarnation = mine.incarnation;
  hint.handle = mine.handle;
  /* the pass of a gateway that is not this one */
  const cls_rgw_fsio_handle peer{mine.incarnation + 1, 0};
  auto publisher = [&]() -> std::optional<cls_rgw_fsio_handle> {
    const auto r = records_of(head, mine.incarnation);
    if (r.hdr) {
      for (const auto& e : r.hdr->chunk_sets) {
	if (e.state == cls_rgw_fsio_cs_state::PUBLISHING && e.publishing) {
	  return e.publishing->publisher;
	}
      }
    }
    return std::nullopt;
  };
  ASSERT_EQ(std::optional(mine), publisher());
  EXPECT_EQ(0, rados->fsio_expire_hint(
	      env->dpp.get(), OtherGateway::shard(head.oid), hint, peer,
	      mine.handle, false, true, false, true));
  EXPECT_EQ(std::optional(mine), publisher())
    << "taken over before its window's end";
  EXPECT_EQ(0, rados->fsio_expire_hint(
	      env->dpp.get(), OtherGateway::shard(head.oid), hint, peer,
	      mine.handle, false, true, true, true));
  EXPECT_NE(std::optional(mine), publisher())
    << "not taken over at its window's end";
  EXPECT_EQ(hdl->placed_instance(), olh_instance("obj"))
    << "the pass's completion did not make the version current";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, w->end_write(env->dpp.get(), 0));
  EXPECT_FALSE(hdl->linking_kept()) << "kept to relink a completed publish";
}

/* §4.2:  a later PUT's version, at a newer epoch, wins:  the publish links
 * non-current with the attributes it was published with, holding nothing */
TEST_F(FSIORadosVersionedAttrs, LaterVersionWinsTheLink)
{
  std::string i1, i2;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, chmod("obj", 0640));
  int put_r = -1;
  rados_fsio(w)->after_instance_write([&] { put_r = put("obj", "later", &i2); });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  ASSERT_EQ(0, put_r);
  EXPECT_EQ(i2, olh_instance("obj"));
  const auto mine = rados_fsio(w)->placed_instance();
  EXPECT_EQ(std::optional<uint32_t>(0640), mode_of(instance_of("obj", mine)))
    << "its published attributes rewritten";
  EXPECT_FALSE(xattr_of(instance_of("obj", i1), "user.rgw.fsio.displaced_by"));
  EXPECT_FALSE(xattr_of(instance_of("obj", i2), "user.rgw.fsio.displaced_by"));
}

/* the versioned publish's instance write sets the mtime it computed,
 * the one its opaque ETag is built from, as the unversioned head write
 * does (PublishWritesItsMtime) */
TEST_F(FSIORadosVersionedPublish, VersionedPublishWritesItsMtime)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  g_conf().set_val_or_die("rgw_non_md5_etag", "true");
  publish_as("obj", other);
  g_conf().set_val_or_die("rgw_non_md5_etag", "false");
  const auto i2 = olh_instance("obj");
  ASSERT_NE(i1, i2);
  const auto ih = instance_of("obj", i2);
  auto e = xattr_of(ih, RGW_ATTR_ETAG);
  ASSERT_TRUE(e);
  const auto want = etag_mtime_ns(e->to_str());
  ASSERT_NE(0u, want) << e->to_str();
  EXPECT_EQ(want, ns_of(rados_mtime(ih)));
}

/* §4.6, A.5:  a versioned publish's alias inputs:  the head before it is
 * the version it displaced, read after step 3a;  the head it published,
 * the new version */
TEST_F(FSIORadosVersionedPublish, PublishRecordsTheDisplacedMtime)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(MiB, 1), &i1));
  const auto displaced = rados_mtime(instance_of("obj", i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"A"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  const auto i2 = olh_instance("obj");
  ASSERT_NE(i1, i2);
  auto p = w->last_publish();
  ASSERT_TRUE(p);
  EXPECT_EQ(displaced, p->prior);
  EXPECT_EQ(rados_mtime(instance_of("obj", i2)), p->published);
}

/* a publish makes a new version, which the OLH names;  the old version
 * keeps its bytes;  no claim, hint or FSIO record is left */
TEST_F(FSIORadosVersionedPublish, VersionedPublishMakesANewVersion)
{
  const auto a = pattern(9 * MiB, 1);
  std::string i1;
  ASSERT_EQ(0, put("obj", a, &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto i2 = olh_instance("obj");
  EXPECT_NE(i1, i2);
  EXPECT_EQ(rados_fsio(w)->placed_instance(), i2);
  std::string now, old;
  auto want = a;
  want[4 * MiB] = 'Z';
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("same", diff(now, want, a));
  ASSERT_EQ(0, get("obj", &old, i1));
  EXPECT_EQ("same", diff(old, a, a));
  EXPECT_EQ((std::set<std::string>{i1, i2}), versions("obj"));
  const auto ih = instance_of("obj", i2);
  EXPECT_FALSE(xattr_of(ih, "user.rgw.fsio.claim")) << "the claim was left";
  EXPECT_EQ(0, open_hints(ih, h, cls_rgw_fsio_hint_target::INSTANCE_HEAD,
			      cls_rgw_fsio_hint_kind::PUBLISH));
  EXPECT_FALSE(records_of(head_of("obj"), h.incarnation).any_fsio);
}

/* §4.2 step 3, H3, W7:  a reader bound to the shadow is counted on the new
 * version and hinted there;  its close takes both away.  A writer that
 * leaves another writing deletes its placeholder and hint */
TEST_F(FSIORadosVersionedPublish, PublisherCountsItsReaders)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto a = open("obj", false);
  ASSERT_TRUE(a);
  ASSERT_EQ(0, a->begin_write(env->dpp.get(), 0));	// its reader follows
  construct(a);
  auto b = open("obj", true);
  ASSERT_TRUE(b);
  construct(b);
  ASSERT_EQ(rados_fsio(a)->writing_to(), rados_fsio(b)->writing_to());
  const auto ha = rados_fsio(a)->handle();
  ASSERT_EQ(0, a->end_write(env->dpp.get(), 0));	// b still writes
  const auto pa = rados_fsio(a)->placed_instance();
  EXPECT_FALSE(bytes_of(instance_of("obj", pa))) << "a placeholder was left";
  EXPECT_EQ(0, open_hints(instance_of("obj", pa), ha,
			      cls_rgw_fsio_hint_target::INSTANCE_HEAD,
			      cls_rgw_fsio_hint_kind::PUBLISH));
  ASSERT_EQ(0, b->end_write(env->dpp.get(), 0));
  const auto i2 = olh_instance("obj");
  ASSERT_EQ(rados_fsio(b)->placed_instance(), i2);
  const auto ih = instance_of("obj", i2);
  auto oc = ocnt_of(ih);
  ASSERT_TRUE(oc);
  EXPECT_EQ(1u, oc->holders.count(ha));
  EXPECT_EQ(1, open_hints(ih, ha, cls_rgw_fsio_hint_target::INSTANCE_HEAD));
  ASSERT_EQ(0, a->close(env->dpp.get(), 0));
  oc = ocnt_of(ih);
  EXPECT_TRUE(!oc || !oc->holders.count(ha));
  EXPECT_EQ(0, open_hints(ih, ha, cls_rgw_fsio_hint_target::INSTANCE_HEAD));
}

/* W10:  a publish that cannot reach its instance write aborts its claim,
 * releases the shadow, and cleans up:  no placeholder, no hint, the OLH
 * unchanged, the shadow ready again */
TEST_F(FSIORadosVersionedPublish, ReleaseBeforeTheInstanceWrite)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  /* its shadow head unreadable:  the publish cannot read its
   * attributes */
  rados_fsio(w)->fail_attr_read();
  EXPECT_GT(0, w->end_write(env->dpp.get(), 0));
  const auto p = rados_fsio(w)->placed_instance();
  EXPECT_FALSE(bytes_of(instance_of("obj", p))) << "the placeholder was left";
  EXPECT_EQ(0, open_hints(instance_of("obj", p), h,
			      cls_rgw_fsio_hint_target::INSTANCE_HEAD,
			      cls_rgw_fsio_hint_kind::PUBLISH));
  EXPECT_EQ(i1, olh_instance("obj"));
  EXPECT_EQ(std::optional(cls_rgw_fsio_cs_state::READY), state_of(id));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* §4.2:  an instance write whose reply is lost is decided by the
 * instance head:  the claim gone, written, so it completes */
TEST_F(FSIORadosVersionedPublish, AmbiguousInstanceWriteThatApplied)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  rados_fsio(w)->lose_instance_reply(1);
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto i2 = olh_instance("obj");
  EXPECT_EQ(rados_fsio(w)->placed_instance(), i2);
  EXPECT_EQ((std::set<std::string>{i1, i2}), versions("obj"));
}

/* the claim still the token, not written, so it releases */
TEST_F(FSIORadosVersionedPublish, AmbiguousInstanceWriteThatDidNot)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  rados_fsio(w)->lose_instance_reply(2);
  EXPECT_GT(0, w->end_write(env->dpp.get(), 0));
  EXPECT_FALSE(bytes_of(instance_of("obj", rados_fsio(w)->placed_instance())));
  EXPECT_EQ(i1, olh_instance("obj"));
  EXPECT_EQ((std::set<std::string>{i1}), versions("obj"));
  EXPECT_EQ(std::optional(cls_rgw_fsio_cs_state::READY), state_of(id));
  /* the shadow ready again:  the close's publish completes */
  rados_fsio(w)->lose_instance_reply(0);
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* a gateway dies in a versioned publish of 9 MiB, its version not written;  the
 * passes of another gateway, that gateway's window over */
class FSIORadosDeadPublish : public FSIORadosVersionedPublish {
protected:
  const std::string old = pattern(9 * MiB, 1);
  std::string want = old, i1;
  std::unique_ptr<rgw::sal::Object::FSIOObject> w;
  cls_rgw_fsio_id shadow;

  void SetUp() override {
    FSIORadosVersionedPublish::SetUp();
    ASSERT_EQ(0, put("obj", old, &i1));
    w = open("obj", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
    want[4 * MiB] = 'Z';
    shadow = rados_fsio(w)->writing_to();
  }
  void TearDown() override {
    rgw::sal::RadosFSIOObject::fail_version_reads = 0;
    if (w) {
      (void)w->close(env->dpp.get(),
		     rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD);
    }
    FSIORadosVersionedPublish::TearDown();
  }
  int pass() {
    const auto mine = rados_fsio(w)->handle();
    cls_rgw_fsio_hint hint;
    hint.kind = cls_rgw_fsio_hint_kind::OPEN;
    hint.target = cls_rgw_fsio_hint_target::HEAD;
    hint.bucket = bucket->get_key();
    hint.key = rgw_obj_key("obj");
    hint.incarnation = mine.incarnation;
    hint.handle = mine.handle;
    return rados()->fsio_expire_hint(
      env->dpp.get(), OtherGateway::shard(head_of("obj").oid), hint,
      {mine.incarnation + 1, 0}, mine.handle, false, true, true, true);
  }
  std::string claim() {
    const auto c = xattr_of(instance_of("obj", rados_fsio(w)->placed_instance()),
			    "user.rgw.fsio.claim");
    return c ? c->to_str() : "none";
  }
  /* the publish as its gateway left it, nothing of it published */
  void kept() {
    EXPECT_EQ(std::optional(cls_rgw_fsio_cs_state::PUBLISHING),
	      state_of(shadow));
    EXPECT_NE("none", claim()) << "its placeholder gone";
    EXPECT_EQ(i1, olh_instance("obj"));
  }
  void published() {
    EXPECT_NE(i1, olh_instance("obj"));
    std::string got;
    ASSERT_EQ(0, get("obj", &got));
    EXPECT_EQ("same", diff(got, want, old));
  }
};

/* the pass that takes over cannot read whether the version was written:
 * nothing is decided by that (DECISIONS 2026-12-28), and the next publishes what
 * the client was told is stored */
TEST_F(FSIORadosDeadPublish, AFailedReadOfItsVersionKeepsTheData)
{
  auto& fail = rgw::sal::RadosFSIOObject::fail_version_reads;
  /* its write not sent, and nothing read after it:  as it dies there */
  rados_fsio(w)->lose_instance_reply(2);
  fail = 1;
  ASSERT_GT(0, w->end_write(env->dpp.get(), 0));
  ASSERT_EQ(0, fail);
  ASSERT_NO_FATAL_FAILURE(kept());
  EXPECT_NE("aborted", claim());
  fail = 1;
  EXPECT_EQ(-EIO, pass());
  EXPECT_EQ(0, fail);
  ASSERT_NO_FATAL_FAILURE(kept());
  EXPECT_EQ(0, pass());
  published();
}

/* the publisher gave its claim up, but neither released its shadow nor could
 * read the head after:  the placeholder stays, by which the pass knows that the
 * version was not written */
TEST_F(FSIORadosDeadPublish, AFailedReadOfTheHeadKeepsThePlaceholder)
{
  rados_fsio(w)->lose_instance_reply(2);
  rados_fsio(w)->fail_release_of_claim();
  ASSERT_GT(0, w->end_write(env->dpp.get(), 0));
  ASSERT_NO_FATAL_FAILURE(kept());
  EXPECT_EQ("aborted", claim());
  EXPECT_EQ(0, pass());
  published();
}

/* Z34:  a version removed between the instance write and the link leaves
 * no phantom entry:  the linker finds no instance head and unlinks it */
TEST_F(FSIORadosVersionedPublish, VersionRemovedBeforeTheLink)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  auto* hdl = rados_fsio(w);
  hdl->after_instance_write([&] {
    auto o = bucket->get_object(rgw_obj_key("obj", hdl->placed_instance()));
    auto d = o->get_delete_op();
    EXPECT_EQ(0, d->delete_obj(env->dpp.get(), null_yield, 0));
  });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ((std::set<std::string>{i1}), versions("obj"));
  EXPECT_EQ(i1, olh_instance("obj"));
}

/* §4.2 step 3, §8:  the published manifest names its head segment from
 * the source instance, f(i1, id), as RGW's state read leaves it;  so a
 * GET reads the new version, and deleting the version collects that
 * chunk and its tail, the source version keeping its own */
TEST_F(FSIORadosVersionedPublish, DeletedVersionCollectsItsHeadSegment)
{
  const auto a = pattern(9 * MiB, 1);
  std::string i1;
  ASSERT_EQ(0, put("obj", a, &i1));
  const auto old_chunks = chunks_of("obj", i1);
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto i2 = olh_instance("obj");
  ASSERT_NE(i1, i2);
  std::string now;
  ASSERT_EQ(0, get("obj", &now, i2));
  EXPECT_EQ('Z', now[4 * MiB]);
  const auto seg = clone_of(instance_of("obj", i1), id);
  ASSERT_TRUE(bytes_of(seg)) << seg.oid;
  const auto tail = clone_of(old_chunks.at(1), id);
  ASSERT_TRUE(bytes_of(tail)) << tail.oid;
  {
    auto o = bucket->get_object(rgw_obj_key("obj", i2));
    auto d = o->get_delete_op();
    ASSERT_EQ(0, d->delete_obj(env->dpp.get(), null_yield, 0));
  }
  ASSERT_EQ(0, gc_pass());
  EXPECT_FALSE(bytes_of(seg)) << "the head segment was not collected";
  EXPECT_FALSE(bytes_of(tail)) << "the tail was not collected";
  std::string old;
  ASSERT_EQ(0, get("obj", &old, i1));
  EXPECT_EQ("same", diff(old, a, a));
  for (const auto& c : old_chunks) {
    EXPECT_TRUE(bytes_of(c)) << "the source version lost " << c.oid;
  }
}

/* the driver's step 8g, its driver parts:  a publish call that stays
 * busy is retried for rgw_fsio_publish_wait (W13);  past it the publish
 * returns EAGAIN, and the next end_write() resumes it */
class FSIORadosPublishWait : public FSIORadosVersionedPublish {
protected:
  void SetUp() override {
    FSIORadosVersionedPublish::SetUp();
    g_conf().set_val_or_die("rgw_fsio_publish_wait", "1");
  }
  void TearDown() override {
    g_conf().set_val_or_die("rgw_fsio_publish_wait", "30");
    g_conf().set_val_or_die("rgw_fsio_lease", "20");	// LapsedLeaseStopsTheLink
    FSIORadosVersionedPublish::TearDown();
  }
};

/* unversioned:  busy within the wait, published at once */
TEST_F(FSIORadosPublishWait, BusyHeadWriteWithinTheWait)
{
  set_versioning(0);
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  rados_fsio(w)->busy_publish_calls(2);
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]);
}

/* unversioned:  busy past the wait, EAGAIN, the shadow ready with the
 * writer's open still counted;  the next end_write() publishes */
TEST_F(FSIORadosPublishWait, BusyHeadWritePastTheWait)
{
  set_versioning(0);
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  rados_fsio(w)->busy_publish_calls(1000);
  EXPECT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(std::optional(cls_rgw_fsio_cs_state::READY), state_of(id));
  auto rec = records_of(head_of("obj"), h.incarnation);
  ASSERT_TRUE(rec.opens);
  EXPECT_EQ(1u, rec.opens->handles.at(h.handle).chunk_sets.at(id).writers);
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("same", diff(now, a, a)) << "published past the wait";
  rados_fsio(w)->busy_publish_calls(0);
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]);
}

/* versioned, W10:  written, its link busy past the wait:  EAGAIN, the
 * shadow still publishing;  the next end_write() links and publishes,
 * with no second instance */
TEST_F(FSIORadosPublishWait, BusyLinkPastTheWait)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  auto* hdl = rados_fsio(w);
  hdl->after_instance_write([&] { hdl->busy_publish_calls(1000); });
  EXPECT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(std::optional(cls_rgw_fsio_cs_state::PUBLISHING), state_of(id));
  EXPECT_EQ(i1, olh_instance("obj"));
  const auto i2 = hdl->placed_instance();
  hdl->busy_publish_calls(0);
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_EQ(i2, olh_instance("obj"));
  EXPECT_EQ((std::set<std::string>{i1, i2}), versions("obj"));
}

/* §4.3, the lease (DECISIONS 2026-12-08):  a gateway none of whose
 * liveness watches was confirmed within rgw_fsio_lease issues no FSIO
 * write.  A publish written before the lapse does not link during it
 * (EAGAIN, kept for the next end_write()), and links once the lease
 * holds again */
TEST_F(FSIORadosPublishWait, LapsedLeaseStopsTheLink)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  auto* hdl = rados_fsio(w);
  /* lapsed:  no watch confirmed within 0 s */
  hdl->after_instance_write([] {
    g_conf().set_val_or_die("rgw_fsio_lease", "0");
  });
  EXPECT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  g_conf().set_val_or_die("rgw_fsio_lease", "20");
  EXPECT_TRUE(hdl->linking_kept());
  EXPECT_EQ(i1, olh_instance("obj")) << "linked while the lease had lapsed";
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  const auto i2 = hdl->placed_instance();
  EXPECT_EQ(i2, olh_instance("obj"));
  EXPECT_EQ((std::set<std::string>{i1, i2}), versions("obj"));
}

/* §4.3, §3.7, §4.2 (DECISIONS 2026-12-08;  self-expiry increment 3b):
 * every liveness watch dropped in a versioned bucket.  The rearm's pass
 * fence-finalizes a writer's written shadow with a placeholder and an
 * intent, publishing a new version, and completes a publish whose
 * instance was written but whose link stayed busy, linking it under the
 * validity fence */
TEST_F(FSIORadosPublishWait, EveryDroppedWatchRearmsVersioned)
{
  struct Restore {
    ~Restore() { g_conf().set_val_or_die("rgw_fsio_op_timeout", "30"); }
  } restore;
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  std::string ia, ib;
  ASSERT_EQ(0, put("a", pattern(9 * MiB, 1), &ia));
  ASSERT_EQ(0, put("b", pattern(9 * MiB, 2), &ib));
  auto wa = open("a", true);
  ASSERT_TRUE(wa);
  ASSERT_EQ(0, write(wa, 4 * MiB, {"Z"}));	// written, never closed
  auto wb = open("b", true);
  ASSERT_TRUE(wb);
  ASSERT_EQ(0, write(wb, 4 * MiB, {"Y"}));
  auto* hb = rados_fsio(wb);
  hb->after_instance_write([&] { hb->busy_publish_calls(1000); });
  EXPECT_EQ(-EAGAIN, wb->end_write(env->dpp.get(), 0));	// written, not linked
  ASSERT_TRUE(hb->linking_kept());
  const auto placed_b = hb->placed_instance();
  hb->busy_publish_calls(0);
  rados->fsio_watch->inject_drop();
  ASSERT_TRUE(rados->fsio_rearming.load());
  const auto until = ceph::mono_clock::now() + std::chrono::seconds(30);
  while (rados->fsio_rearming.load() && ceph::mono_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  ASSERT_FALSE(rados->fsio_rearming.load()) << "not rearmed";
  /* "a":  finalized as a new version, current, with the write */
  const auto va = versions("a");
  EXPECT_EQ(2u, va.size());
  EXPECT_NE(ia, olh_instance("a")) << "the written shadow not published";
  {
    std::string back;
    ASSERT_EQ(0, get("a", &back));
    auto want = pattern(9 * MiB, 1);
    want[4 * MiB] = 'Z';
    EXPECT_TRUE(want == back) << "the finalize did not publish the write";
  }
  /* "b":  its written version completed and current */
  EXPECT_EQ(placed_b, olh_instance("b")) << "the written publish not linked";
  EXPECT_EQ((std::set<std::string>{ib, placed_b}), versions("b"));
  {
    std::string back;
    ASSERT_EQ(0, get("b", &back));
    auto want = pattern(9 * MiB, 2);
    want[4 * MiB] = 'Y';
    EXPECT_TRUE(want == back);
  }
  const uint64_t inc = rados->fsio_incarnation();
  EXPECT_EQ(0u, incarnation_hints(head_of("a"), "a", inc));
  EXPECT_EQ(0u, incarnation_hints(head_of("b"), "b", inc));
  /* the handles from before the end:  stale */
  EXPECT_EQ(-ESTALE, wa->end_write(env->dpp.get(), 0));
  EXPECT_EQ(-ESTALE, wb->end_write(env->dpp.get(), 0));
}

/* the uncompleted-publish hints in the head's shard (§4.3, 8j) */
static size_t uncompleted_hints(const rgw_raw_obj& head,
				const cls_rgw_fsio_id& cs)
{
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  const auto shards = static_cast<uint32_t>(
    g_conf().get_val<uint64_t>("rgw_fsio_state_index_num_shards"));
  cls_rgw_fsio_hint_list_op in;
  in.uncompleted = true;
  cls_rgw_fsio_hint_list_ret ret;
  neorados::ReadOp op;
  op.exec(neorados::cls::rgw_fsio::state_index_list(in, &ret));
  static_cast<rgw::sal::RadosStore*>(env->driver)->get_neorados().execute(
    neorados::Object{rgw::fsio::state_index_shard_oid(
	rgw::fsio::state_index_shard(head.oid, shards))},
    rados->fsio_state_index_ioc(), std::move(op), nullptr, ceph::async::use_blocked);
  return std::count_if(ret.hints.begin(), ret.hints.end(),
		       [&](const cls_rgw_fsio_hint& h) {
			 return h.r && *h.r == cs;
		       });
}

/* §4.2, 8j:  a close whose publish cannot complete hands it off:  EAGAIN,
 * the uncompleted-publish hint, the shadow ready with no writer and
 * uncompleted_publish set;  the next writer binds it, clearing the field,
 * and its close publishes both writes */
TEST_F(FSIORadosPublishWait, CloseHandsOffAnUncompletedPublish)
{
  set_versioning(0);
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  rados_fsio(w)->busy_publish_calls(1000);
  EXPECT_EQ(-EAGAIN, w->close(env->dpp.get(), 0));
  const auto head = head_of("obj");
  EXPECT_EQ(1u, uncompleted_hints(head, id));
  auto rec = records_of(head, 0);
  ASSERT_TRUE(rec.hdr);
  const auto* e = entry_of(*rec.hdr, id);
  ASSERT_NE(nullptr, e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, e->state);
  EXPECT_TRUE(e->uncompleted_publish);
  auto w2 = open("obj", true);
  ASSERT_TRUE(w2);
  EXPECT_EQ(id, rados_fsio(w2)->writing_to()) << "the next writer binds it";
  ASSERT_EQ(0, write(w2, 0, {"Y"}));
  ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Y', now[0]);
  EXPECT_EQ('Z', now[4 * MiB]);
}

/* §4.3, 8j (DECISIONS 2026-12-08;  self-expiry increment 4):  a publish
 * handed off, then every liveness watch dropped:  the rearm's pass takes
 * the uncompleted publish it left and publishes it as it is, then drops
 * its hint */
TEST_F(FSIORadosPublishWait, RearmPublishesAnUncompletedPublish)
{
  struct Restore {
    ~Restore() { g_conf().set_val_or_die("rgw_fsio_op_timeout", "30"); }
  } restore;
  g_conf().set_val_or_die("rgw_fsio_op_timeout", "1");
  auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
  ASSERT_TRUE(rados->fsio_watch);
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  rados_fsio(w)->busy_publish_calls(1000);
  EXPECT_EQ(-EAGAIN, w->close(env->dpp.get(), 0));	// handed off
  const auto head = head_of("obj");
  ASSERT_EQ(1u, uncompleted_hints(head, id));
  rados->fsio_watch->inject_drop();
  const auto until = ceph::mono_clock::now() + std::chrono::seconds(30);
  while (rados->fsio_rearming.load() && ceph::mono_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  ASSERT_FALSE(rados->fsio_rearming.load()) << "not rearmed";
  EXPECT_EQ(0u, uncompleted_hints(head, id)) << "the hint kept";
  auto rec = records_of(head, 0);
  if (rec.hdr) {
    const auto* e = entry_of(*rec.hdr, id);
    EXPECT_TRUE(!e || e->state == cls_rgw_fsio_cs_state::PUBLISHED)
      << "the uncompleted publish not published";
  }
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]) << "the handed-off write not published";
}

/* versioned:  a written version whose link cannot complete is handed
 * off still publishing, uncompleted_publish set, its writer's open gone */
TEST_F(FSIORadosPublishWait, CloseHandsOffAWrittenVersion)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const auto h = rados_fsio(w)->handle();
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  auto* hdl = rados_fsio(w);
  hdl->after_instance_write([&] { hdl->busy_publish_calls(1000); });
  EXPECT_EQ(-EAGAIN, w->close(env->dpp.get(), 0));
  const auto head = head_of("obj");
  EXPECT_EQ(1u, uncompleted_hints(head, id));
  auto rec = records_of(head, h.incarnation);
  ASSERT_TRUE(rec.hdr);
  const auto* e = entry_of(*rec.hdr, id);
  ASSERT_NE(nullptr, e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHING, e->state);
  EXPECT_TRUE(e->uncompleted_publish);
  EXPECT_FALSE(rec.opens) << "the writer's open was left";
}

/* §3.4, §3.5 item 4, 8h:  a close refused by policy:  the discard leave
 * retires the shadow, which drains at once, its chunks to GC;  S3 keeps
 * the published content, and the next writer constructs from it */
TEST_F(FSIORadosPublishWait, RefusedCloseDiscardsTheShadow)
{
  set_versioning(0);
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  const auto chunks = chunks_of("obj");
  ASSERT_EQ(3u, chunks.size());
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_TRUE(now == a) << "not the published content";
  auto rec = records_of(head_of("obj"), 0);
  EXPECT_TRUE(!rec.hdr || !entry_of(*rec.hdr, id)) << "the shadow's entry stayed";
  EXPECT_TRUE(!rec.hdr || !rec.hdr->cur_shadow);
  EXPECT_TRUE(gc_objects().count(clone_of(chunks[1], id).oid))
    << "the written chunk's clone was not sent to GC";
  auto w2 = open("obj", true);
  ASSERT_TRUE(w2);
  EXPECT_NE(id, rados_fsio(w2)->writing_to());
  ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
}

/* versioned:  refused before step 1, so no placeholder, no new version,
 * the current version unchanged */
TEST_F(FSIORadosPublishWait, RefusedVersionedCloseMakesNoVersion)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  const auto before = versions("obj");
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
  EXPECT_EQ(before, versions("obj"));
  EXPECT_EQ(i1, olh_instance("obj"));
}

/* §2.2, 8h:  a versioned shadow drained by a handle that did not build
 * it finds its clones beside the version it was built from:  the second
 * writer only joined, and the last refusal is its own */
TEST_F(FSIORadosPublishWait, RefusedVersionedShadowDrainedByAJoiner)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w1 = open("obj", true);
  ASSERT_TRUE(w1);
  ASSERT_EQ(0, write(w1, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w1)->writing_to();
  auto w2 = open("obj", true);
  ASSERT_TRUE(w2);
  construct(w2);
  ASSERT_EQ(id, rados_fsio(w2)->writing_to()) << "the second writer joins";
  const auto discard = rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD;
  ASSERT_EQ(0, w1->close(env->dpp.get(), discard));
  ASSERT_EQ(0, w2->close(env->dpp.get(), discard));
  EXPECT_EQ(i1, olh_instance("obj"));
  auto rec = records_of(head_of("obj"), 0);
  EXPECT_TRUE(!rec.hdr || !entry_of(*rec.hdr, id)) << "the shadow's entry stayed";
  const auto gco = gc_objects();
  EXPECT_TRUE(std::any_of(gco.begin(), gco.end(), [&](const auto& kv) {
		return kv.first.find(id.to_str()) != std::string::npos;
	      }))
    << "none of the shadow's objects went to GC";
}

/* a publish released after EAGAIN, its writer's open kept, then refused:
 * the design's ECANCELED path (§3.5 item 4) */
TEST_F(FSIORadosPublishWait, ReleasedPublishIsDiscarded)
{
  set_versioning(0);
  const auto a = pattern(9 * MiB, 1);
  ASSERT_EQ(0, put("obj", a));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  const auto id = rados_fsio(w)->writing_to();
  rados_fsio(w)->busy_publish_calls(1000);
  ASSERT_EQ(-EAGAIN, w->end_write(env->dpp.get(), 0));
  rados_fsio(w)->busy_publish_calls(0);
  ASSERT_EQ(0, w->close(env->dpp.get(),
			rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_TRUE(now == a) << "not the published content";
  auto rec = records_of(head_of("obj"), 0);
  EXPECT_TRUE(!rec.hdr || !entry_of(*rec.hdr, id));
}

/* §3.6:  an unlinked generation's shadow still publishes */
TEST_F(FSIORadosPublishWait, DiscardKeepsPublishing)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  EXPECT_EQ(0, w->discard(env->dpp.get(), 0));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ('Z', now[4 * MiB]);
}

/* Z15:  the new version's tags are the source version's at publish */
TEST_F(FSIORadosVersionedPublish, TagsFromTheSourceVersion)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  {
    auto o = bucket->get_object(rgw_obj_key("obj", i1));
    auto bl = tags("source");
    ASSERT_EQ(0, o->modify_obj_attrs(RGW_ATTR_TAGS, bl, null_yield,
				     env->dpp.get()));
  }
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  auto t = xattr_of(instance_of("obj", olh_instance("obj")), RGW_ATTR_TAGS);
  ASSERT_TRUE(t);
  EXPECT_EQ("source", tag_value(*t));
}

/* §3.5:  in an object-lock bucket the new version gets the bucket's
 * default retention, as a PUT does */
TEST_F(FSIORadosVersionedPublish, DefaultRetention)
{
  {
    RGWXMLParser parser;
    ASSERT_TRUE(parser.init());
    const std::string xml =
      "<ObjectLockConfiguration><ObjectLockEnabled>Enabled</ObjectLockEnabled>"
      "<Rule><DefaultRetention><Mode>GOVERNANCE</Mode><Days>1</Days>"
      "</DefaultRetention></Rule></ObjectLockConfiguration>";
    ASSERT_TRUE(parser.parse(xml.c_str(), xml.size(), 1));
    RGWObjectLock lock;
    RGWXMLDecoder::decode_xml("ObjectLockConfiguration", lock, &parser, true);
    bucket->get_info().obj_lock = lock;
    bucket->get_info().flags |= BUCKET_OBJ_LOCK_ENABLED;
    ASSERT_EQ(0, bucket->put_info(env->dpp.get(), false, ceph::real_time(),
				  null_yield));
  }
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1), &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  EXPECT_TRUE(xattr_of(instance_of("obj", olh_instance("obj")),
		       RGW_ATTR_OBJECT_RETENTION));
}

/* §3.1 step 4, first case:  a reader joining with the instance a publish
 * in flight has linked binds that publishing shadow, counted on the
 * linked instance, and reads the published bytes;  once the publish
 * completes its binding is published at INSTANCE */
TEST_F(FSIORadosVersionedPublish, LinkedPublishReadsThroughTheInstance)
{
  const auto a = pattern(9 * MiB, 1);
  std::string i1;
  ASSERT_EQ(0, put("obj", a, &i1));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 4 * MiB, {"Z"}));
  std::unique_ptr<rgw::sal::Object::FSIOObject> r;
  rados_fsio(w)->after_link([&] { r = open("obj", false); });
  ASSERT_EQ(0, w->end_write(env->dpp.get(), 0));
  ASSERT_TRUE(r);
  const auto i2 = olh_instance("obj");
  EXPECT_EQ(i2, rados_fsio(r)->instance()) << "counted on the linked instance";
  EXPECT_EQ(rados_fsio(w)->writing_to(), rados_fsio(r)->bound())
    << "bound the publishing shadow";
  auto want = a;
  want[4 * MiB] = 'Z';
  EXPECT_EQ("same", diff(read(r, 0, 9 * MiB), want, a));
  auto rec = records_of(head_of("obj"), rados_fsio(r)->handle().incarnation);
  ASSERT_TRUE(rec.hdr);
  const auto* e = entry_of(*rec.hdr, rados_fsio(r)->bound());
  ASSERT_NE(nullptr, e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED, e->state);
  EXPECT_EQ(cls_rgw_fsio_manifest_at::INSTANCE, e->manifest_at);
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

/* §3.1 step 0, §4.1, 8i:  creates in a versioned bucket:  of a name with
 * no OLH, whose first link begins the OLH on the created head (RGW's
 * olh_init_modification_impl());  over a delete marker;  suspended */
class FSIORadosVersionedCreate : public FSIORadosVersionedPublish {
protected:
  using FO = rgw::sal::Object::FSIOObject;
  int create(const std::string& key, bool excl, std::unique_ptr<FO>* out) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(),
      FO::OPEN_FLAG_WRITE | FO::OPEN_FLAG_CREATE | (excl ? FO::OPEN_FLAG_EXCL : 0));
    *out = std::move(fh);
    return r;
  }
  int open_flags(const std::string& key, uint32_t flags) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    auto [r, fh] = fsio_open(obj.get(), env->dpp.get(), flags);
    if (fh) {
      fh->close(env->dpp.get(), 0);
    }
    return r;
  }
};

/* a name that never existed:  its create is its first version */
TEST_F(FSIORadosVersionedCreate, CreatesTheFirstVersion)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("obj", true, &w));
  ASSERT_EQ(0, write(w, 0, {"AB"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  const auto v = versions("obj");
  ASSERT_EQ(1u, v.size());
  EXPECT_EQ(*v.begin(), olh_instance("obj"));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("AB", now);
}

/* an S3 versioned PUT linked between the create's join and its close
 * begins the OLH on the created head;  the create's publish is then the
 * current version, last writer wins */
TEST_F(FSIORadosVersionedCreate, CreateRacedByAPut)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("obj", false, &w));
  std::string put_inst;
  ASSERT_EQ(0, put("obj", pattern(MiB, 1), &put_inst));
  ASSERT_EQ(0, write(w, 0, {"AB"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  const auto v = versions("obj");
  EXPECT_EQ(2u, v.size());
  EXPECT_TRUE(v.count(put_inst));
  EXPECT_NE(put_inst, olh_instance("obj"));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("AB", now);
}

/* a delete marker:  no open without create;  an exclusive create
 * publishes a new current version on top */
TEST_F(FSIORadosVersionedCreate, CreateOverADeleteMarker)
{
  std::string i1;
  ASSERT_EQ(0, put("obj", pattern(MiB, 1), &i1));
  ASSERT_EQ(0, remove("obj"));
  EXPECT_EQ(-ENOENT, open_flags("obj", FO::OPEN_FLAG_NONE));
  EXPECT_EQ(-ENOENT, open_flags("obj", FO::OPEN_FLAG_WRITE));
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("obj", true, &w));
  ASSERT_EQ(0, write(w, 0, {"AB"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  const auto v = versions("obj");
  EXPECT_EQ(2u, v.size());
  EXPECT_TRUE(v.count(i1));
  EXPECT_NE(i1, olh_instance("obj"));
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ("AB", now);
}

/* suspended:  the unversioned create, the null version;  over a null
 * delete marker, RGW's suspended PUT on the OLH links it again */
TEST_F(FSIORadosVersionedCreate, SuspendedCreates)
{
  set_versioning(BUCKET_VERSIONED | BUCKET_VERSIONS_SUSPENDED);
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("s1", true, &w));
  ASSERT_EQ(0, write(w, 0, {"AB"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("s1", &now));
  EXPECT_EQ("AB", now);

  ASSERT_EQ(0, put("s2", pattern(MiB, 1)));
  ASSERT_EQ(0, remove("s2"));
  EXPECT_EQ(-ENOENT, open_flags("s2", FO::OPEN_FLAG_NONE));
  std::unique_ptr<FO> w2;
  ASSERT_EQ(0, create("s2", true, &w2));
  ASSERT_EQ(0, write(w2, 0, {"CD"}));
  ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
  now.clear();
  ASSERT_EQ(0, get("s2", &now));
  EXPECT_EQ("CD", now);
}

/* §3.1, §7, plan step 9:  FSIODriver::stat_view(), the positional view a lookup
 * resolves:  the current shadow's hints over the published object;
 * -ENOTSUP for a name only the S3 op path resolves */
class FSIORadosStatView : public FSIORadosVersionedCreate {
protected:
  int stat(const std::string& key, struct stat* st) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    rgw::sal::Attrs attrs;
    return fsio_stat(obj.get(), env->dpp.get(), st, &attrs, 0);
  }
};

TEST_F(FSIORadosStatView, PublishedObject)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  struct stat st;
  ASSERT_EQ(0, stat("obj", &st));
  EXPECT_TRUE(S_ISREG(st.st_mode));
  EXPECT_EQ(int64_t(9 * MiB), st.st_size);
}

/* a writer's truncate sets the shadow's record at once:  the view
 * shows it before the close, the published object its own */
TEST_F(FSIORadosStatView, CurrentShadowBeforeClose)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(9 * MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 4 * MiB, 0));
  struct stat st;
  ASSERT_EQ(0, stat("obj", &st));
  EXPECT_EQ(int64_t(4 * MiB), st.st_size);
  std::string now;
  ASSERT_EQ(0, get("obj", &now));
  EXPECT_EQ(9 * MiB, now.size());
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* a name being created exists from its create (§3.1, 2026-11-25):  the
 * view is its shadow's, with the create's attributes;  a name with no
 * head is the S3 op path's */
TEST_F(FSIORadosStatView, CreatedNameAndNoHead)
{
  set_versioning(0);
  rgw::sal::FSIOAttrSet cset;
  cset.mode = 0100640;
  rgw::sal::Object::FSIOCreateSpec spec;
  spec.set = &cset;
  auto obj = bucket->get_object(rgw_obj_key("new"));
  auto [r, w] = fsio_open(obj.get(), env->dpp.get(), FO::OPEN_FLAG_WRITE | FO::OPEN_FLAG_CREATE |
    FO::OPEN_FLAG_EXCL, &spec);
  ASSERT_EQ(0, r);
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 3, 0));
  struct stat st;
  rgw::sal::Attrs attrs;
  ASSERT_EQ(0, fsio_stat(bucket->get_object(rgw_obj_key("new")).get(), env->dpp.get(), &st, &attrs, 0));
  EXPECT_EQ(mode_t(0100640), st.st_mode) << "the create's, from its head";
  EXPECT_EQ(3, st.st_size);
  EXPECT_FALSE(attrs.count(RGW_ATTR_UNIX1));
  for (const auto& [k, v] : attrs) {
    EXPECT_FALSE(k.starts_with("user.rgw.fsio.")) << k;
  }
  EXPECT_EQ(-ENOTSUP, stat("nothing", &st));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  ASSERT_EQ(0, stat("new", &st));
  EXPECT_EQ(3, st.st_size);
}

/* §3.4, 2026-11-25:  a writer that is not the last closes with its size
 * report in its leave:  a lookup sees its writes' size */
TEST_F(FSIORadosStatView, WriterLeaveReportsItsSize)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w1 = open("obj", true);
  auto w2 = open("obj", true);
  ASSERT_TRUE(w1 && w2);
  ASSERT_EQ(0, write(w1, 2 * MiB, {"x"}));
  ASSERT_EQ(0, w1->close(env->dpp.get(), 0));
  struct stat st;
  ASSERT_EQ(0, stat("obj", &st));
  EXPECT_EQ(int64_t(2 * MiB + 1), st.st_size) << "the leave's report was lost";
  ASSERT_EQ(0, w2->close(env->dpp.get(), 0));
}

/* a reader of a name being created reads its creator's writes, as a
 * follower does, and keeps them across the publish (§3.1, 2026-11-25) */
TEST_F(FSIORadosStatView, ReaderOfACreatedName)
{
  set_versioning(0);
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("new", true, &w));
  ASSERT_EQ(0, write(w, 0, {"hello"}));
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 5, 0));
  auto r = open("new", false);
  ASSERT_TRUE(r) << "a reader of a name being created failed to open";
  std::string got;
  ASSERT_EQ(0, read(r, 0, {5}, &got));
  EXPECT_EQ("hello", got);
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  got.clear();
  ASSERT_EQ(0, read(r, 0, {5}, &got));
  EXPECT_EQ("hello", got);
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

/* versioned:  a name created over no OLH is joined the same way */
TEST_F(FSIORadosStatView, VersionedReaderOfACreatedName)
{
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("new", true, &w));
  ASSERT_EQ(0, write(w, 0, {"hello"}));
  ASSERT_EQ(0, w->ftruncate(env->dpp.get(), 5, 0));
  auto r = open("new", false);
  ASSERT_TRUE(r) << "a reader of a name being created failed to open";
  std::string got;
  ASSERT_EQ(0, read(r, 0, {5}, &got));
  EXPECT_EQ("hello", got);
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* D6, D4:  a session with data written survives an S3 PUT as the name's
 * view, and a new reader joins it, not the PUT's content */
TEST_F(FSIORadosStatView, ReaderAfterAnS3PutJoinsTheLiveSession)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"WRITER"}));
  ASSERT_EQ(0, put("obj", pattern(MiB, 2)));
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  EXPECT_FALSE(r->resumed());
  std::string got;
  ASSERT_EQ(0, read(r, 0, {MiB}, &got));
  EXPECT_EQ("WRITER" + pattern(MiB, 1).substr(6), got);
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* versioned:  the current version's */
TEST_F(FSIORadosStatView, CurrentVersion)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  ASSERT_EQ(0, put("obj", pattern(2 * MiB, 2)));
  struct stat st;
  ASSERT_EQ(0, stat("obj", &st));
  EXPECT_EQ(int64_t(2 * MiB), st.st_size);
}

/* a bucket whose data pool does not exist yet:  FSIO creates it on its
 * first write, as RGW does on a PUT's (rgw_get_rados_ref()) */
class FSIORadosNewPool : public FSIORadosCreate {
protected:
  std::string pool_name;

  void SetUp() override {
    FSIORadosCreate::SetUp();
    pool_name = "fsio-test-pool-" +
      gen_rand_alphanumeric_lower(g_ceph_context, 12);
    bucket->get_info().bucket.explicit_placement.data_pool =
      rgw_pool(pool_name);
  }
  void TearDown() override {
    FSIORadosCreate::TearDown();
    sys::error_code ec;
    neo().delete_pool(pool_name, ceph::async::use_blocked[ec]);
  }
  bool pool_exists() {
    sys::error_code ec;
    neo().lookup_pool(pool_name, ceph::async::use_blocked[ec]);
    return !ec;
  }
};

TEST_F(FSIORadosNewPool, CreateMakesTheDataPool)
{
  ASSERT_FALSE(pool_exists());
  std::unique_ptr<FO> w;
  ASSERT_EQ(0, create("first", false, &w));
  EXPECT_TRUE(pool_exists());
  ASSERT_EQ(0, write(w, 0, {"hello"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  std::string now;
  ASSERT_EQ(0, get("first", &now));
  EXPECT_EQ("hello", now);
}

/* the gate checks a bucket's explicit data pool, which takes every object
 * of the bucket whatever its rule (RGWZoneParams::get_head_data_pool()):
 * an EC one serves only with overwrites (design §7).  The gate reads the
 * OSDMap only, so the pool's PGs need not be active */
class FSIORadosExplicitPool : public FSIORadosCreate {
protected:
  std::string pool_name;

  void mon(const std::string& cmd) {
    sys::error_code ec;
    std::string outs;
    neo().mon_command({cmd}, {}, &outs, nullptr,
		      ceph::async::use_blocked[ec]);
    ASSERT_FALSE(ec) << cmd << ":  " << outs;
  }
  /* a 2+1 EC pool, with overwrites if asked, as the bucket's explicit
   * data pool */
  void ec_pool(bool overwrites) {
    pool_name = "fsio-test-ec-" +
      gen_rand_alphanumeric_lower(g_ceph_context, 12);
    mon(fmt::format(
	  R"({{"prefix": "osd erasure-code-profile set", "name": "{}", )"
	  R"("profile": ["k=2", "m=1", "crush-failure-domain=osd"]}})",
	  pool_name));
    mon(fmt::format(
	  R"({{"prefix": "osd pool create", "pool": "{}", "pool_type": "erasure", )"
	  R"("pg_num": 8, "pgp_num": 8, "erasure_code_profile": "{}"}})",
	  pool_name, pool_name));
    if (overwrites) {
      mon(fmt::format(
	    R"({{"prefix": "osd pool set", "pool": "{}", )"
	    R"("var": "allow_ec_overwrites", "val": "true"}})", pool_name));
    }
    bucket->get_info().bucket.explicit_placement.data_pool =
      rgw_pool(pool_name);
  }
  void TearDown() override {
    FSIORadosCreate::TearDown();
    if (pool_name.empty()) {
      return;
    }
    sys::error_code ec;
    neo().delete_pool(pool_name, ceph::async::use_blocked[ec]);
    std::string outs;
    neo().mon_command(
      {fmt::format(R"({{"prefix": "osd erasure-code-profile rm", "name": "{}"}})",
		   pool_name)}, {}, &outs, nullptr, ceph::async::use_blocked[ec]);
    neo().mon_command(
      {fmt::format(R"({{"prefix": "osd crush rule rm", "name": "{}"}})",
		   pool_name)}, {}, &outs, nullptr, ceph::async::use_blocked[ec]);
  }
};

TEST_F(FSIORadosExplicitPool, ECWithoutOverwritesDeclines)
{
  ASSERT_TRUE(bucket->have_fsio());
  ASSERT_NO_FATAL_FAILURE(ec_pool(false));
  EXPECT_FALSE(bucket->have_fsio());
}

TEST_F(FSIORadosExplicitPool, ECWithOverwritesServes)
{
  ASSERT_NO_FATAL_FAILURE(ec_pool(true));
  EXPECT_TRUE(bucket->have_fsio());
}

/* §2.4, plan step 9b:  a handle's attributes.  A writer's are its
 * shadow's shadow head's, carried to the head by the publish;  a
 * reader's are its bound content's, and it sets none;  FSIO's own records
 * are neither shown nor set */
class FSIORadosAttrOps : public FSIORadosStatView {
protected:
  static ceph::buffer::list bl_of(const std::string& v) {
    ceph::buffer::list bl;
    bl.append(v);
    return bl;
  }
  /* the current version's attributes, as S3 reads them */
  rgw::sal::Attrs s3_attrs(const std::string& key) {
    auto obj = bucket->get_object(rgw_obj_key(key));
    EXPECT_EQ(0, obj->load_obj_state(env->dpp.get(), null_yield));
    return obj->get_attrs();
  }
};

/* A.1, §7:  a writer's attribute goes to the object at once, the value
 * exact through the calls and stored with S3's terminator;  the publish
 * keeps it */
TEST_F(FSIORadosAttrOps, WriterSetsOnTheObjectAtOnce)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const std::string name = "user.rgw.x-amz-meta-color";
  ASSERT_EQ(0, w->fsetattr(env->dpp.get(), name, bl_of("blue"), 0));
  ceph::buffer::list got;
  ASSERT_EQ(0, w->fgetattr(env->dpp.get(), name, got, 0));
  EXPECT_EQ("blue", got.to_str());
  auto now = head_attr("obj", name);
  ASSERT_TRUE(now) << "not on the head before the publish";
  EXPECT_EQ(std::string("blue\0", 5), now->to_str());
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  auto after = head_attr("obj", name);
  ASSERT_TRUE(after) << "the publish did not keep it";
  EXPECT_EQ(std::string("blue\0", 5), after->to_str());
}

TEST_F(FSIORadosAttrOps, WriterRemovesOne)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const std::string name = "user.rgw.x-amz-meta-shape";
  ASSERT_EQ(0, w->fsetattr(env->dpp.get(), name, bl_of("round"), 0));
  ASSERT_EQ(0, w->fremovexattr(env->dpp.get(), name, 0));
  ceph::buffer::list got;
  EXPECT_EQ(-ENODATA, w->fgetattr(env->dpp.get(), name, got, 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  EXPECT_FALSE(head_attr("obj", name));
}

/* A.1, §7:  a reader reads the object's attributes, and its changes go
 * to the object as a writer's do */
TEST_F(FSIORadosAttrOps, ReaderReadsAndSetsTheObjects)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  /* a published attribute:  put() writes none of its own */
  const std::string name = "user.rgw.x-amz-meta-color";
  {
    auto w = open("obj", true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, w->fsetattr(env->dpp.get(), name, bl_of("red"), 0));
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  }
  auto r = open("obj", false);
  ASSERT_TRUE(r);
  rgw::sal::Attrs attrs;
  ASSERT_EQ(0, r->fgetattrs(env->dpp.get(), attrs, 0));
  ASSERT_TRUE(attrs.count(name));
  EXPECT_EQ("red", attrs[name].to_str());
  ceph::buffer::list one;
  ASSERT_EQ(0, r->fgetattr(env->dpp.get(), name, one, 0));
  EXPECT_EQ("red", one.to_str());
  for (const auto& [k, v] : attrs) {
    EXPECT_FALSE(k.starts_with("user.rgw.fsio.")) << k;
  }
  ASSERT_EQ(0, r->fsetattr(env->dpp.get(), "user.rgw.x-amz-meta-a",
			   bl_of("b"), 0));
  ASSERT_EQ(0, r->fremovexattr(env->dpp.get(), name, 0));
  EXPECT_EQ(-ENODATA, r->fgetattr(env->dpp.get(), name, one, 0));
  ASSERT_EQ(0, r->fgetattr(env->dpp.get(), "user.rgw.x-amz-meta-a", one, 0));
  EXPECT_EQ("b", one.to_str());
  ASSERT_EQ(0, r->close(env->dpp.get(), 0));
}

TEST_F(FSIORadosAttrOps, FsioRecordsAreNotAttributes)
{
  set_versioning(0);
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  rgw::sal::Attrs attrs;
  ASSERT_EQ(0, w->fgetattrs(env->dpp.get(), attrs, 0));
  for (const auto& [k, v] : attrs) {
    EXPECT_FALSE(k.starts_with("user.rgw.fsio.")) << k;
  }
  ceph::buffer::list got;
  EXPECT_EQ(-ENODATA, w->fgetattr(env->dpp.get(), "user.rgw.fsio.pm", got, 0));
  EXPECT_EQ(-EINVAL, w->fsetattr(env->dpp.get(), "user.rgw.fsio.pm",
				 bl_of("x"), 0));
  EXPECT_EQ(-EINVAL, w->fremovexattr(env->dpp.get(), "user.rgw.fsio.pm", 0));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
}

/* versioned (stage 3):  the change goes to the version the OLH names at
 * once, as WriterSetsOnTheObjectAtOnce's goes to the head;  the writer
 * reads it exact, it is stored in S3's form (§4.6, R9), and the new
 * version carries it */
TEST_F(FSIORadosAttrOps, VersionedWriterSetsAndThePublishCarries)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  const std::string name = "user.rgw.x-amz-meta-color";
  ASSERT_EQ(0, w->fsetattr(env->dpp.get(), name, bl_of("green"), 0));
  ceph::buffer::list got;
  ASSERT_EQ(0, w->fgetattr(env->dpp.get(), name, got, 0));
  EXPECT_EQ("green", got.to_str());
  ASSERT_EQ(0, write(w, 0, {"Z"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  auto attrs = s3_attrs("obj");
  ASSERT_TRUE(attrs.count(name));
  EXPECT_EQ(std::string("green\0", 6), attrs[name].to_str());
}

/* §4.2, bucket logging (A.1, round 25;  DECISIONS 2026-12-07):  in a
 * bucket with Journal-mode logging, an rgw_file change to S3-visible keys
 * writes a record before it, a logging failure failing the change;  a
 * publish writes REST.PUT.OBJECT after it, a logging failure counted */
class FSIORadosLogging : public FSIORadosAttrs {
protected:
  std::unique_ptr<rgw::sal::Bucket> log_bucket;
  rgw::bucketlogging::configuration conf;

  std::unique_ptr<rgw::sal::User> user;

  void SetUp() override {
    FSIORadosAttrs::SetUp();
    /* the log bucket's owner must exist:  a record reads its quota */
    user = env->driver->get_user(std::get<rgw_user>(owner.id));
    user->get_info().display_name = owner.display_name;
    ASSERT_EQ(0, user->store_user(env->dpp.get(), null_yield, false));
    rgw_bucket b;
    b.name = "fsio-log-" + gen_rand_alphanumeric_lower(g_ceph_context, 12);
    env->driver->load_bucket(env->dpp.get(), b, &log_bucket, null_yield);
    ASSERT_NE(nullptr, log_bucket);
    rgw::sal::Bucket::CreateParams params;
    params.owner = owner.id;
    params.zonegroup_id = env->site.get_zonegroup().get_id();
    params.placement_rule = env->site.get_zonegroup().default_placement;
    params.zone_placement = rgw::find_zone_placement(
      env->dpp.get(), env->site.get_zone_params(), params.placement_rule);
    ASSERT_EQ(0, log_bucket->create(env->dpp.get(), params, null_yield));
    allow_logging(true);
    conf.enabled = true;
    conf.target_bucket = log_bucket->get_name();
    conf.target_prefix = "log/";
    conf.obj_roll_time = 3600;
    conf.logging_type = rgw::bucketlogging::LoggingType::Journal;
    rgw::sal::Attrs a;
    encode(conf, a[RGW_ATTR_BUCKET_LOGGING]);
    ASSERT_EQ(0, bucket->merge_and_store_attrs(env->dpp.get(), a, null_yield));
  }
  void TearDown() override {
    FSIORadosAttrs::TearDown();
    if (log_bucket) {
      log_bucket->remove(env->dpp.get(), true, null_yield);
    }
    if (user) {
      user->remove_user(env->dpp.get(), null_yield);
    }
  }
  /* the log bucket's policy:  the logging service may put objects, or no
   * policy, so every record fails EACCES */
  void allow_logging(bool allow) {
    rgw::sal::Attrs a = log_bucket->get_attrs();
    if (allow) {
      const auto policy = fmt::format(
	R"({{"Version":"2012-10-17","Statement":[{{"Effect":"Allow",)"
	R"("Principal":{{"Service":"{}"}},"Action":"s3:PutObject",)"
	R"("Resource":"arn:aws:s3:::{}/log/*"}}]}})",
	rgw::bucketlogging::service_principal, log_bucket->get_name());
      a[RGW_ATTR_IAM_POLICY].clear();
      a[RGW_ATTR_IAM_POLICY].append(policy);
    } else {
      a.erase(RGW_ATTR_IAM_POLICY);
    }
    log_bucket->set_attrs(a);
    ASSERT_EQ(0, log_bucket->put_info(env->dpp.get(), false, ceph::real_time(),
				      null_yield));
  }
  /* the records written so far:  the pending log object committed, then
   * read back from the log bucket */
  std::vector<std::string> records() {
    std::string name;
    RGWObjVersionTracker objv;
    std::unique_ptr<rgw::sal::Bucket> lb;
    EXPECT_EQ(0, env->driver->load_bucket(env->dpp.get(), log_bucket->get_key(),
					  &lb, null_yield));
    const int r = lb->get_logging_object_name(name, conf.target_prefix,
					      null_yield, env->dpp.get(), &objv);
    if (r == -ENOENT) {
      return {};
    }
    EXPECT_EQ(0, r);
    std::string committed;
    EXPECT_EQ(0, rgw::bucketlogging::rollover_logging_object(
		conf, lb, name, env->dpp.get(),
		env->driver->get_zone()->get_zonegroup().get_api_name(),
		bucket.get(), null_yield, true, &objv, false, &committed));
    auto obj = lb->get_object(rgw_obj_key(committed));
    auto rop = obj->get_read_op();
    EXPECT_EQ(0, rop->prepare(null_yield, env->dpp.get()));
    ceph::buffer::list bl;
    EXPECT_LE(0, rop->read(0, obj->get_size() - 1, bl, null_yield,
			   env->dpp.get()));
    std::vector<std::string> out;
    for (auto l : ceph::split(bl.to_str(), "\n")) {
      out.emplace_back(l);
    }
    return out;
  }
  int change(const std::string& key, const rgw::sal::FSIOAttrSet& set) {
    auto* fd = bucket->fsio();
    struct stat st{};
    rgw::sal::FSIOView view;
    if (int r = fd->stat_view(env->dpp.get(), rgw_obj_key(key), &st, nullptr,
			      &view, 0); r < 0) {
      return r;
    }
    return fd->setattrs(env->dpp.get(), rgw_obj_key(key), set, {}, nullptr,
			view, nullptr, nullptr, 0);
  }
  uint32_t mode(const std::string& key) {
    struct stat st{};
    rgw::sal::FSIOView view;
    EXPECT_EQ(0, bucket->fsio()->stat_view(env->dpp.get(), rgw_obj_key(key),
					   &st, nullptr, &view, 0));
    return st.st_mode & 07777;
  }
  static ceph::buffer::list bl_of(const std::string& v) {
    ceph::buffer::list bl;
    bl.append(v);
    return bl;
  }
  static bool has(const std::vector<std::string>& recs, const std::string& op,
		  const std::string& key) {
    return std::any_of(recs.begin(), recs.end(), [&](const auto& l) {
      return l.find(" " + op + " " + key + " ") != std::string::npos;
    });
  }
};

TEST_F(FSIORadosLogging, ChangeToS3VisibleKeysIsLogged)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  rgw::sal::FSIOAttrSet m;
  m.mode = 0640;
  ASSERT_EQ(0, change("obj", m));
  rgw::sal::FSIOAttrSet x;
  x.xattrs[RGW_ATTR_META_PREFIX "color"] = bl_of("blue");
  ASSERT_EQ(0, change("obj", x));
  rgw::sal::FSIOAttrSet t;
  t.mtime = ceph::real_clock::now();
  ASSERT_EQ(0, change("obj", t));
  const auto recs = records();
  EXPECT_TRUE(has(recs, "NFS.SETATTR", "obj")) << fmt::format("{}", recs);
  EXPECT_TRUE(has(recs, "NFS.SETXATTR", "obj")) << fmt::format("{}", recs);
  EXPECT_EQ(2u, std::count_if(recs.begin(), recs.end(),
			      [](const auto& l) { return !l.empty(); }))
    << "a time-only change logged:  " << fmt::format("{}", recs);
}

TEST_F(FSIORadosLogging, PublishIsLogged)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"Z"}));
  ASSERT_EQ(0, w->close(env->dpp.get(), 0));
  const auto recs = records();
  EXPECT_TRUE(has(recs, "REST.PUT.OBJECT", fmt::format("obj {}", MiB)))
    << fmt::format("{}", recs);
}

TEST_F(FSIORadosLogging, LoggingFailureFailsTheChange)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  const auto before = mode("obj");
  allow_logging(false);
  rgw::sal::FSIOAttrSet m;
  m.mode = before == 0600 ? 0640 : 0600;
  EXPECT_EQ(-EACCES, change("obj", m));
  EXPECT_EQ(before, mode("obj")) << "the change applied without its record";
}

TEST_F(FSIORadosLogging, PublishLoggingFailureIsCounted)
{
  ASSERT_EQ(0, put("obj", pattern(MiB, 1)));
  allow_logging(false);
  const auto failed = perfcounter->get(l_rgw_fsio_publish_log_failed);
  auto w = open("obj", true);
  ASSERT_TRUE(w);
  ASSERT_EQ(0, write(w, 0, {"Z"}));
  EXPECT_EQ(0, w->close(env->dpp.get(), 0)) << "the publish was denied";
  EXPECT_EQ(failed + 1, perfcounter->get(l_rgw_fsio_publish_log_failed));
}

/* §3.7, §4.3a 1.6a (R-13):  a gateway that writes a file with this one dies.
 * The finalize that shuts out what it sent moves this gateway's writer to
 * the new shadow, and the writer goes on there */
class FSIORadosFinalizeMove : public FSIORadosVersionedPublish {
protected:
  using FO = rgw::sal::Object::FSIOObject;
  static constexpr uint64_t wh = 5;	// the other gateway's handle
  std::optional<OtherGateway> gw;
  std::unique_ptr<FO> w;		// this gateway's writer
  std::string want;			// what the file is to hold
  cls_rgw_fsio_id from;			// the shadow both write
  std::string finalizers;		// the version its finalizer placed

  void TearDown() override {
    w.reset();
    if (gw) {
      auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
      (void)rgw::fsio::incarnation_remove(env->dpp.get(), neo(),
					  *rados->fsio_control_ioc, gw->inc);
      gw.reset();
    }
    g_conf().set_val_or_die("rgw_fsio_reclaim_window", "90");
    FSIORadosVersionedPublish::TearDown();
  }
  uint64_t self() const {
    return static_cast<rgw::sal::RadosStore*>(env->driver)->getRados()
      ->fsio_incarnation();
  }
  static std::string str(const cls_rgw_fsio_id& id) { return id.to_str(); }
  int put_in(const std::unique_ptr<FO>& fh, uint64_t ofs, const std::string& d) {
    const int r = write(fh, ofs, {d});
    if (r == 0) {
      want.resize(std::max<uint64_t>(want.size(), ofs + d.size()), '\0');
      want.replace(ofs, d.size(), d);
    }
    return r;
  }
  /* `key`, 9 MiB, written here and open to write on the other gateway */
  void begin(const std::string& key, bool versioned) {
    set_versioning(versioned ? BUCKET_VERSIONED : 0);
    want = pattern(9 * MiB, 1);
    ASSERT_EQ(0, put(key, want));
    w = open(key, true);
    ASSERT_TRUE(w);
    ASSERT_EQ(0, put_in(w, 10, "first"));
    from = rados_fsio(w)->writing_to();
    if (!gw) {
      gw.emplace(*bucket);
      /* its key, as its presence start adds it:  with none, any open here takes
       * it for gone, and runs the pass itself (clear_dead_records()) */
      auto* rados = static_cast<rgw::sal::RadosStore*>(env->driver)->getRados();
      ASSERT_TRUE(rados->fsio_control_ioc);
      ASSERT_EQ(0, rgw::fsio::incarnation_add(
		  env->dpp.get(), neo(), *rados->fsio_control_ioc, gw->inc,
		  gw->record()));
    }
    const auto head = head_of(key);
    gw->hint(rgw_obj_key(key), head.oid, wh);
    cls_rgw_fsio_join_op in;
    in.caller = {gw->inc, wh};
    in.seq = 1;
    in.writer = true;
    in.nonce = wh;
    in.counter_seed = 10;
    in.marker = gw->marker;
    in.instance = rados_fsio(w)->instance();
    cls_rgw_fsio_join_ret ret;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, &ret));
    ASSERT_EQ(0, gw->run(std::move(op), head.oid, ioc_of(head.pool)));
    ASSERT_EQ(from, ret.bound) << "it does not write the same shadow";
  }
  /* the other gateway declared dead:  the pass over the file's head.  `then`,
   * after the call that moves the writer, before a chunk is fenced */
  int pass(const std::string& key, fu2::unique_function<void()> then = {},
	   int fail_ops = 0,
	   fu2::unique_function<void(rgw::sal::RadosFSIOObject&)> setup = {}) {
    auto* store = static_cast<rgw::sal::RadosStore*>(env->driver);
    const auto head = head_of(key);
    rgw::sal::RadosFSIOObject o(store, bucket->get_info(), rgw_obj_key(key),
				head.oid, ioc_of(head.pool), {self(), 0});
    o.set_expiring(gw->inc);
    o.set_window_over();
    o.set_declared();
    o.fail_finalize_ops(fail_ops);
    if (setup) {
      setup(o);
    }
    bool ran = false;
    o.on_finalizing([&] {
      ran = true;
      if (then) {
	then();
      }
    });
    bool cleared = false;
    const int r = o.expire_own_head(env->dpp.get(), &cleared);
    EXPECT_TRUE(ran) << "no finalize";
    finalizers = o.placed_instance();
    return r;
  }
  /* `f` begun while the finalize runs, which it waits for;  its return */
  int across(const std::string& key, fu2::unique_function<int()> f) {
    std::future<int> done;
    EXPECT_EQ(0, pass(key, [&] {
      done = std::async(std::launch::async, std::move(f));
      EXPECT_EQ(std::future_status::timeout,
		done.wait_for(std::chrono::milliseconds(300)))
	<< "it did not wait for the finalize";
    }));
    return done.valid() ? done.get() : -ENOTRECOVERABLE;
  }
  cls_rgw_fsio_id running_to(const std::string& key) {
    const auto rec = records_of(head_of(key), 0);
    if (!rec.hdr || rec.hdr->fenced_finalizes.empty()) {
      ADD_FAILURE() << "no finalize under way";
      return {};
    }
    return rec.hdr->fenced_finalizes.front().to;
  }
  void published(const std::string& key) {
    std::string now;
    ASSERT_EQ(0, get(key, &now));
    EXPECT_EQ("same", diff(now, want, pattern(want.size(), 1)));
    const auto rec = records_of(head_of(key), self());
    EXPECT_FALSE(rec.opens && rec.opens->handles.size()) << "an open left";
    if (rec.hdr) {
      EXPECT_TRUE(rec.hdr->fenced_finalizes.empty());
      EXPECT_FALSE(entry_of(*rec.hdr, from)) << "the old shadow kept";
    }
  }
};

/* what it wrote before the call, and between it and the fences, is kept;  its
 * next write meets a fence, and lands in the new shadow;  its close publishes,
 * once, with no alias (D-13) */
TEST_F(FSIORadosFinalizeMove, TheWriterGoesOnInTheNewShadow)
{
  for (const bool versioned : {false, true}) {
    SCOPED_TRACE(versioned ? "versioned" : "unversioned");
    const std::string key = versioned ? "goes-on-v" : "goes-on";
    ASSERT_NO_FATAL_FAILURE(begin(key, versioned));
    const auto before = versioned ? versions(key) : std::set<std::string>{};
    ASSERT_EQ(0, pass(key, [&] {
      EXPECT_EQ(0, put_in(w, 4 * MiB + 7, "between")) << "no chunk is fenced yet";
    }));
    EXPECT_EQ(from, rados_fsio(w)->writing_to()) << "it has not been told";
    ASSERT_EQ(0, put_in(w, 8 * MiB + 3, "after"));
    const auto to = rados_fsio(w)->writing_to();
    EXPECT_NE(from, to);
    ASSERT_EQ(0, w->commit(env->dpp.get(), 0));
    EXPECT_EQ(want.size(), size_of(w));
    EXPECT_TRUE(want == read(w, 0, want.size())) << "its own reads";
    ASSERT_EQ(0, w->close(env->dpp.get(), 0));
    if (versioned) {
      auto now = versions(key);
      EXPECT_EQ(before.size() + 1, now.size()) << "not one new version";
      EXPECT_TRUE(now.contains(olh_instance(key)));
      EXPECT_FALSE(before.contains(olh_instance(key)));
      ASSERT_FALSE(finalizers.empty());
      EXPECT_FALSE(bytes_of(instance_of(key, finalizers)))
	<< "the finalizer's placeholder left";
    } else {
      auto p = w->last_publish();
      ASSERT_TRUE(p);
      EXPECT_FALSE(p->sole_recorder) << "an alias over a dead writer's writes";
    }
    ASSERT_NO_FATAL_FAILURE(published(key));
  }
}

/* each call that needs the head, or the record, sent while the finalize runs */
TEST_F(FSIORadosFinalizeMove, CallsWaitForTheFinalize)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("far", false));
  const uint64_t far = 1000 * 4 * MiB;
  EXPECT_EQ(0, across("far", [&] { return write(w, far, {"z"}); }))
    << "a write that reserves its chunk";
  EXPECT_EQ("z", read(w, far, 1));
  EXPECT_EQ("first", read(w, 10, 5));
  ASSERT_EQ(0, w->close(dpp, FO::CLOSE_FLAG_DISCARD));

  ASSERT_NO_FATAL_FAILURE(begin("grow", false));
  EXPECT_EQ(0, across("grow", [&] {
    return w->ftruncate(dpp, 90 * MiB, 0);
  }));
  EXPECT_EQ(90 * MiB, size_of(w));
  {
    const auto rec = record_of("grow", rados_fsio(w)->writing_to());
    ASSERT_TRUE(rec);
    EXPECT_EQ(90 * MiB, rec->size);
    EXPECT_FALSE(rec->intent) << "a truncate left under way";
  }
  ASSERT_EQ(0, w->close(dpp, FO::CLOSE_FLAG_DISCARD));

  ASSERT_NO_FATAL_FAILURE(begin("owner", false));
  const rgw_owner other{rgw_user{"", "fsio-other-writer"}};
  EXPECT_EQ(0, across("owner", [&] {
    return w->begin_write(dpp, FO::WRITE_FLAG_NONE, &other);
  }));
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_NO_FATAL_FAILURE(published("owner"));

  for (const bool versioned : {false, true}) {
    SCOPED_TRACE(versioned ? "versioned" : "unversioned");
    const std::string key = versioned ? "close-v" : "close";
    ASSERT_NO_FATAL_FAILURE(begin(key, versioned));
    EXPECT_EQ(0, across(key, [&] { return w->close(dpp, 0); }));
    ASSERT_NO_FATAL_FAILURE(published(key));
    if (versioned) {
      EXPECT_EQ(2u, versions(key).size());
    }
  }
}

/* a finalize that has timed out is recorded so:  the writer is told, rather
 * than wait, and what it was told written is published by the finalizer */
TEST_F(FSIORadosFinalizeMove, AFinalizeTimedOutFailsTheWriter)
{
  const auto* dpp = env->dpp.get();
  for (const bool versioned : {false, true}) {
    SCOPED_TRACE(versioned ? "versioned" : "unversioned");
    const std::string key = versioned ? "late-v" : "late";
    ASSERT_NO_FATAL_FAILURE(begin(key, versioned));
    EXPECT_EQ(0, pass(key, [&] {
      EXPECT_EQ(0, put_in(w, 4 * MiB, "between"));
      const auto head = head_of(key);
      neorados::WriteOp op;
      op.exec(neorados::cls::rgw_fsio::finalize_done(
		cls_rgw_fsio_finalize_done_op{{self(), 0}, running_to(key),
					      true}));
      neo().execute(neorados::Object{head.oid}, ioc_of(head.pool),
		    std::move(op), ceph::async::use_blocked);
      EXPECT_EQ(-EIO, write(w, 1000 * 4 * MiB, {"z"}));
      EXPECT_EQ(-EIO, w->close(dpp, 0));
    }));
    ASSERT_NO_FATAL_FAILURE(published(key));
    if (versioned) {
      EXPECT_EQ(2u, versions(key).size()) << "not one new version";
      EXPECT_EQ(finalizers, olh_instance(key));
    }
  }
}

/* a finalize's op on a chunk fails, more than once each:  tried again within
 * the pass, and the writer's call, waiting, does not fail */
TEST_F(FSIORadosFinalizeMove, AFailedChunkIsTriedAgain)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("again", false));
  std::future<int> far;
  EXPECT_EQ(0, pass("again", [&] {
    EXPECT_EQ(0, put_in(w, 4 * MiB, "between"));
    far = std::async(std::launch::async, [&] {
      return write(w, 1000 * 4 * MiB, {"z"});
    });
  }, 12));
  ASSERT_TRUE(far.valid());
  EXPECT_EQ(0, far.get());
  EXPECT_NE(from, rados_fsio(w)->writing_to());
  EXPECT_TRUE(want == read(w, 0, want.size()));
  ASSERT_EQ(0, w->close(dpp, FO::CLOSE_FLAG_DISCARD));
}

/* one that fails each time, until rgw_fsio_reclaim_window has passed:  timed
 * out.  The writer's calls fail then, and not before;  a later pass, its ops
 * applied, is done, and the writer goes on */
TEST_F(FSIORadosFinalizeMove, AChunkFailingPastTheWindowTimesOut)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("fails", false));
  g_conf().set_val_or_die("rgw_fsio_reclaim_window", "2");
  std::future<int> far;
  ceph::timespan waited{};
  EXPECT_EQ(-ETIMEDOUT, pass("fails", [&] {
    far = std::async(std::launch::async, [&] {
      const auto began = ceph::mono_clock::now();
      const int r = write(w, 1000 * 4 * MiB, {"z"});
      waited = ceph::mono_clock::now() - began;
      return r;
    });
  }, std::numeric_limits<int>::max()));
  ASSERT_TRUE(far.valid());
  EXPECT_EQ(-EIO, far.get());
  /* the write may begin a little after the first chunk op */
  EXPECT_LE(std::chrono::milliseconds(1500), waited)
    << "failed before the window ended";
  EXPECT_EQ(0, pass("fails"));
  EXPECT_EQ(0, put_in(w, 8 * MiB, "after"));
  EXPECT_NE(from, rados_fsio(w)->writing_to());
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_NO_FATAL_FAILURE(published("fails"));
}

/* the same of the old shadow's shadow head, which the finalize reads first:  a
 * read that fails is sent again;  one that fails, or has no reply, until the
 * window has passed times the finalize out, and a later pass goes on */
TEST_F(FSIORadosFinalizeMove, TheShadowHeadsReadHasTheSameLimit)
{
  const auto* dpp = env->dpp.get();
  using O = rgw::sal::RadosFSIOObject;
  int n = 0;
  for (const bool versioned : {false, true}) {
    for (const auto how : {"fails, then does not", "fails", "no reply"}) {
      SCOPED_TRACE(fmt::format("{} {}", versioned ? "versioned" : "unversioned",
			       how));
      const std::string_view h{how};
      const bool passes = h == "fails, then does not";
      const auto key = fmt::format("shadow-head{}", n++);
      ASSERT_NO_FATAL_FAILURE(begin(key, versioned));
      g_conf().set_val_or_die("rgw_fsio_reclaim_window", passes ? "90" : "2");
      std::future<int> far;
      ceph::timespan waited{};
      EXPECT_EQ(passes ? 0 : -ETIMEDOUT, pass(key, [&] {
	far = std::async(std::launch::async, [&] {
	  const auto began = ceph::mono_clock::now();
	  const int r = write(w, 1000 * 4 * MiB, {"z"});
	  waited = ceph::mono_clock::now() - began;
	  return r;
	});
      }, 0, [&](O& o) {
	if (h == "no reply") {
	  o.lose_attr_reads();
	} else {
	  o.fail_attr_read(passes ? 3 : std::numeric_limits<int>::max());
	}
      }));
      ASSERT_TRUE(far.valid());
      if (passes) {
	EXPECT_EQ(0, far.get());
	EXPECT_NE(from, rados_fsio(w)->writing_to());
	EXPECT_EQ("first", read(w, 10, 5));
	ASSERT_EQ(0, w->close(dpp, FO::CLOSE_FLAG_DISCARD));
	continue;
      }
      EXPECT_EQ(-EIO, far.get());
      EXPECT_LE(std::chrono::milliseconds(1500), waited)
	<< "failed before the window ended";
      EXPECT_EQ(0, pass(key));
      EXPECT_EQ(0, put_in(w, 8 * MiB, "after"));
      EXPECT_NE(from, rados_fsio(w)->writing_to());
      ASSERT_EQ(0, w->close(dpp, 0));
      ASSERT_NO_FATAL_FAILURE(published(key));
      if (versioned) {
	EXPECT_EQ(2u, versions(key).size()) << "not one new version";
      }
    }
  }
}

/* D-1:  a GETATTR once the finalize is done, the writer's next call still to
 * come:  its writes not recorded are the session's, under the name the file's
 * attributes were read with before, and under the new one */
TEST_F(FSIORadosFinalizeMove, AGetattrFindsTheMove)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("stat", false));
  struct stat st;
  rgw::sal::FSIOView view;
  ASSERT_EQ(0, pass("stat", [&] {
    EXPECT_EQ(0, put_in(w, 9 * MiB, "tail"));
    ASSERT_EQ(0, w->stat_view(dpp, &st, nullptr, &view, 0));
    EXPECT_EQ(str(from), view.session) << "the old shadow is the session still";
    EXPECT_TRUE(w->written(view.session));
  }));
  ASSERT_EQ(0, w->stat_view(dpp, &st, nullptr, &view, 0));
  const auto to = rados_fsio(w)->writing_to();
  EXPECT_NE(from, to) << "its writer was not moved";
  EXPECT_EQ(str(to), view.session);
  for (const auto& s : {str(from), str(to)}) {
    const auto wr = w->written(s);
    ASSERT_TRUE(wr) << s;
    EXPECT_LT(0u, wr->unrecorded);
    EXPECT_EQ(9 * MiB + 4, wr->end);
    EXPECT_EQ(9 * MiB, wr->record_size) << "the new shadow's record";
  }
  ASSERT_EQ(0, w->close(dpp, 0));
  EXPECT_FALSE(w->written(str(from))) << "a session it no longer writes";
  ASSERT_NO_FATAL_FAILURE(published("stat"));
}

/* the readers of the session:  opened before the finalize, and during it;  each
 * reads the old shadow until it is done, then what is written to the new */
TEST_F(FSIORadosFinalizeMove, ReadersFollow)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("read", false));
  auto r1 = open("read", false);
  ASSERT_TRUE(r1);
  EXPECT_EQ("first", read(r1, 10, 5));
  ASSERT_EQ(0, w->revalidate(dpp, 0));		// the writer's handle reads too
  std::unique_ptr<FO> r2;
  ASSERT_EQ(0, pass("read", [&] {
    EXPECT_EQ("first", read(r1, 10, 5));
    r2 = open("read", false);
    ASSERT_TRUE(r2);
    EXPECT_EQ("first", read(r2, 10, 5)) << "the published content, not the session";
  }));
  ASSERT_TRUE(r2);
  ASSERT_EQ(0, put_in(w, 12, "later"));
  ASSERT_EQ(0, put_in(w, 9 * MiB, "tail"));
  ASSERT_EQ(0, w->commit(dpp, 0));
  const auto to = rados_fsio(w)->writing_to();
  EXPECT_EQ("filater", read(w, 10, 7));
  for (auto* r : {&r1, &r2}) {
    EXPECT_EQ("filater", read(*r, 10, 7));
    EXPECT_EQ(to, rados_fsio(*r)->bound());
    EXPECT_EQ(9 * MiB + 4, size_of(*r));
  }
  {
    const auto rec = records_of(head_of("read"), 0);
    ASSERT_TRUE(rec.hdr);
    EXPECT_FALSE(entry_of(*rec.hdr, from)) << "nothing is bound to it now";
  }
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_EQ(0, r1->close(dpp, 0));
  ASSERT_EQ(0, r2->close(dpp, 0));
  ASSERT_NO_FATAL_FAILURE(published("read"));
}

/* fstat alone, by a reader that has not read since */
TEST_F(FSIORadosFinalizeMove, AReadersFstatFollows)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("fstat", false));
  auto r = open("fstat", false);
  ASSERT_TRUE(r);
  ASSERT_EQ(0, pass("fstat"));
  ASSERT_EQ(0, put_in(w, 9 * MiB, "tail"));
  ASSERT_EQ(0, w->commit(dpp, 0));
  EXPECT_EQ(9 * MiB + 4, size_of(r));
  ASSERT_EQ(0, r->close(dpp, 0));
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_NO_FATAL_FAILURE(published("fstat"));
}

/* the dead gateway's truncate, under way:  its intent recorded, and one chunk
 * of two cut.  The writer's barrier finishes it on the new shadow, where that
 * chunk keeps the truncate's number, so what was written to it since stays */
TEST_F(FSIORadosFinalizeMove, ADeadGatewaysTruncateIsFinishedThere)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("cut", false));
  const auto head = head_of("cut");
  const uint64_t size = 4 * MiB + 100;
  auto at = [&](const rgw_raw_obj& raw) {
    auto c = ioc_of(raw.pool);
    c.set_key(raw.loc.empty() ? raw.oid : raw.loc);
    return c;
  };
  bool begun = false;
  for (const char role : {'a', 'd'}) {
    const rgw_raw_obj sh{head.pool,
			 cls_rgw_fsio_clone_name(bucket->get_marker(), role,
						 from, head.oid), head.oid};
    if (begun || !record_on(sh)) {
      continue;
    }
    cls_rgw_fsio_record_op in;
    in.caller = {gw->inc, wh};
    in.size = size;
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::trunc_begin(in));
    ASSERT_EQ(0, gw->run(std::move(op), sh.oid, at(sh)));
    begun = true;
  }
  ASSERT_TRUE(begun);
  const auto c2 = rados_fsio(w)->shadow_chunk(8 * MiB);
  {
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::cut(cls_rgw_fsio_cut_op{1, 0}));
    ASSERT_EQ(0, gw->run(std::move(op), c2.oid, at(c2)));
  }
  ASSERT_EQ(0, write(w, 8 * MiB, {"kept"}));
  want.resize(size);
  want.resize(8 * MiB, '\0');
  want += "kept";
  ASSERT_EQ(0, pass("cut"));
  ASSERT_EQ(0, w->commit(dpp, 0));
  const auto to = rados_fsio(w)->writing_to();
  EXPECT_NE(from, to);
  const auto rec = record_of("cut", to);
  ASSERT_TRUE(rec);
  EXPECT_FALSE(rec->intent) << "the truncate not finished";
  EXPECT_EQ(1u, rec->tc);
  EXPECT_EQ(want.size(), rec->size);
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_NO_FATAL_FAILURE(published("cut"));
}

/* §4.6:  a session that overwrites the published file still does after a
 * finalize:  another gateway, whose view this is, checks a read against the
 * identity the file had as the overwrite began, a change of it since
 * notwithstanding.  A versioned one's shadow, its writes discarded, is
 * collected beside the version it was built from (2026-12-30) */
TEST_F(FSIORadosFinalizeMove, TheOverwriteAndTheVersionAreKept)
{
  const auto* dpp = env->dpp.get();
  auto overwrite = [&](const std::string& key) {
    struct stat st{};
    rgw::sal::FSIOView v;
    EXPECT_EQ(0, bucket->fsio()->stat_view(dpp, rgw_obj_key(key), &st, nullptr,
					    &v, 0));
    return v.overwrite;
  };
  for (const bool versioned : {false, true}) {
    SCOPED_TRACE(versioned ? "versioned" : "unversioned");
    const std::string key = versioned ? "overwrites-v" : "overwrites";
    ASSERT_NO_FATAL_FAILURE(begin(key, versioned));
    const auto before = overwrite(key);
    ASSERT_TRUE(before) << "as the test needs it";
    EXPECT_EQ(str(from), before->session);
    ASSERT_EQ(0, pass(key));
    const auto after = overwrite(key);
    ASSERT_TRUE(after) << "no longer known to overwrite";
    EXPECT_NE(before->session, after->session);
    EXPECT_EQ(before->present, after->present);
    EXPECT_EQ(before->uid, after->uid);
    EXPECT_EQ(before->gid, after->gid);
    EXPECT_EQ(before->mode, after->mode);
    ASSERT_EQ(0, put_in(w, 8 * MiB, "after"));
    const auto c2 = rados_fsio(w)->shadow_chunk(8 * MiB);
    ASSERT_TRUE(bytes_of(c2));
    EXPECT_EQ(0, w->close(dpp, FO::CLOSE_FLAG_DISCARD));
    EXPECT_FALSE(overwrite(key));
    const auto rec = records_of(head_of(key), self());
    EXPECT_FALSE(rec.hdr && std::any_of(
		   rec.hdr->chunk_sets.begin(), rec.hdr->chunk_sets.end(),
		   [](const auto& c) { return c.shadow.has_value(); }))
      << "a shadow left on the head, not collected";
  }
}

/* D-13:  one that joined once the finalize was done, and closes last */
TEST_F(FSIORadosFinalizeMove, OneThatJoinedAfterHasNoAlias)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("joined", false));
  ASSERT_EQ(0, w->commit(dpp, 0));
  ASSERT_EQ(0, pass("joined"));
  auto w2 = open("joined", true);
  ASSERT_TRUE(w2);
  ASSERT_EQ(0, put_in(w2, 20, "second"));
  EXPECT_NE(from, rados_fsio(w2)->writing_to());
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_EQ(0, w2->close(dpp, 0));
  auto p = w2->last_publish();
  ASSERT_TRUE(p);
  EXPECT_FALSE(p->sole_recorder);
  ASSERT_NO_FATAL_FAILURE(published("joined"));
}

/* many of the handle's calls at once, across the finalize:  none fails, and
 * none told written is lost */
TEST_F(FSIORadosFinalizeMove, ConcurrentCallsAcrossTheFinalize)
{
  const auto* dpp = env->dpp.get();
  ASSERT_NO_FATAL_FAILURE(begin("many", false));
  constexpr int writers = 6;
  constexpr uint64_t blk = 4096, each = 180;
  std::atomic<bool> stop{false};
  std::atomic<int> failed{0};
  std::vector<uint64_t> wrote(writers, 0);
  std::vector<std::thread> ts;
  for (int i = 0; i < writers; ++i) {
    ts.emplace_back([&, i] {
      for (uint64_t n = 0; n < each && !stop; ++n) {
	/* its own blocks, over all three chunks */
	const uint64_t ofs = (n * writers + i + 1) * 2 * blk;
	if (write(w, ofs, {pattern(blk, 10 + i)}) != 0) {
	  ++failed;
	}
	wrote[i] = n + 1;
	std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }
  ts.emplace_back([&] {
    while (!stop) {
      failed += w->commit(dpp, 0) != 0;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  ts.emplace_back([&] {
    while (!stop) {
      struct stat st;
      rgw::sal::FSIOView view;
      const int r = w->stat_view(dpp, &st, nullptr, &view, 0);
      failed += r != 0 && r != -EAGAIN;	// the head moved, twice
      failed += r == 0 && !w->written(view.session);
      std::string got;
      failed += read(w, 10, {5}, &got) != 0 || got != "first";
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  EXPECT_EQ(0, pass("many", [] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }));
  for (int i = 0; i < writers; ++i) {
    ts[i].join();
  }
  stop = true;
  ts[writers].join();
  ts[writers + 1].join();
  EXPECT_EQ(0, failed.load());
  EXPECT_NE(from, rados_fsio(w)->writing_to());
  for (int i = 0; i < writers; ++i) {
    for (uint64_t n = 0; n < wrote[i]; ++n) {
      const uint64_t ofs = (n * writers + i + 1) * 2 * blk;
      want.resize(std::max<uint64_t>(want.size(), ofs + blk), '\0');
      want.replace(ofs, blk, pattern(blk, 10 + i));
    }
  }
  ASSERT_EQ(0, w->close(dpp, 0));
  ASSERT_NO_FATAL_FAILURE(published("many"));
}

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  env = new DriverEnv;
  ::testing::AddGlobalTestEnvironment(env);	// gtest owns it
  return RUN_ALL_TESTS();
}
