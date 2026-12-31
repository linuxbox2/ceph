// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO's PUT hook through RGW's own write path (FSIO_RADOS_DESIGN.md
 * §3.6):  librgw writes and overwrites objects, librados joins an FSIO
 * reader on a head between the two.  With the fsio zonegroup feature
 * enabled, an overwrite under a reader leaves the leaf clone and keeps
 * the old tail out of GC;  without a reader, the tail goes to GC as
 * today.  In a versioned bucket, a version's removal under an open
 * count resets its instance head and keeps its tail (§2.5);  the null
 * version's removal under a reader retires it with a leaf clone and
 * keeps the plain head as the OLH (§2.5a).  A hint in the FSIO state index naming a
 * bucket blocks its deletion, and both purges before they delete
 * anything;  --purge-fsio collects what FSIO kept and strips its state,
 * and the purge then goes (§6.5).  With
 * --fsio-off (the feature disabled), no leaf clone at all.
 *
 *   ceph_test_librgw_file_fsio_put [--fsio-off] [--data-pool P]
 *     [--gc-pool P] [--gc-ns N] [--gc-shards N] [--hint-shards N]
 *   with AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY set
 */

#include <cstdint>
#include <chrono>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <unistd.h>

#include "include/rados/librgw.h"
#include "include/rados/rgw_file.h"
#include "include/rados/librados.hpp"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw_gc/cls_rgw_gc_client.h"
#include "cls/rgw/cls_rgw_client.h"
#include "common/ceph_argparse.h"
#include "common/dout.h"
#include "rgw_lib.h"
#include "rgw_file_int.h"
#include "rgw_sal.h"
#include "rgw_tag.h"
#include "include/scope_guard.h"
#include "driver/rados/rgw_sal_rados.h"
#include "global/global_context.h"
#include "gtest/gtest.h"

using namespace librados;

namespace {

librgw_t lrgw = nullptr;
struct rgw_fs* fs = nullptr;
struct rgw_file_handle* bucket_fh = nullptr;
struct rgw_file_handle* versioned_fh = nullptr;
struct rgw_file_handle* null_fh = nullptr;

std::string uid("testid");
std::string access_key, secret_key;
std::string bucket_name = fmt::format("fsio-put-{}", getpid());
std::string versioned_name = fmt::format("fsio-ver-{}", getpid());
std::string null_name = fmt::format("fsio-null-{}", getpid());
std::string data_pool = "default.rgw.buckets.data";
std::string gc_pool = "default.rgw.log";
std::string gc_ns = "gc";
int gc_shards = 32;
int hint_shards = 127;               // rgw_fsio_state_index_num_shards
bool fsio_off = false;
bool ready = false;                  // INIT succeeded

Rados cluster, cluster2;
IoCtx data, data2;                   // data2:  GW2's

constexpr size_t SIZE = 8 << 20;     // past the 4 MiB head:  a tail
/* the test's gateways, each its own RADOS client, its id the incarnation
 * its calls carry:  set at INIT */
cls_rgw_fsio_handle GW;
cls_rgw_fsio_handle GW2;             // a second gateway

struct {
  int argc;
  char** argv;
} saved_args;

/* write `fill` over the whole object as an S3 PUT:  the SAL atomic
 * writer, as RGWPutObj's.  librgw's own writes take FSIO's path on a
 * bucket that serves FSIO, and so reach no head-write hook (plan step 9).
 * `parent` is the bucket's handle.  The data pool exists once RGW has
 * written an object, so it is opened after the first */
void put(const std::string& name, char fill,
	 struct rgw_file_handle* parent = nullptr,
	 rgw::sal::Attrs attrs = {})
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = rgw::get_rgwfh(parent ? parent : bucket_fh)->bucket_name();
  ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
  auto obj = b->get_object(rgw_obj_key(name));
  if (b->versioning_enabled()) {
    obj->gen_rand_obj_instance_name();
  }
  ACLOwner owner;
  owner.id = b->get_owner();
  auto writer = driver->get_atomic_writer(
    &dp, null_yield, obj.get(), owner, nullptr, 0,
    gen_rand_alphanumeric(g_ceph_context, 16));
  ASSERT_EQ(0, writer->prepare(null_yield));
  const std::string chunk(1 << 20, fill);
  for (size_t off = 0; off < SIZE; off += chunk.size()) {
    ceph::buffer::list bl;
    bl.append(chunk);
    ASSERT_EQ(0, writer->process(std::move(bl), off));
  }
  ASSERT_EQ(0, writer->process({}, SIZE));
  ceph::real_time mtime;
  req_context rctx{&dp, null_yield, nullptr};
  ASSERT_EQ(0, writer->complete(SIZE, "", &mtime, ceph::real_time(), attrs,
				std::nullopt, ceph::real_time(), nullptr,
				nullptr, nullptr, nullptr, nullptr, rctx, 0));
  if (!data.is_valid()) {
    ASSERT_EQ(0, cluster.ioctx_create(data_pool.c_str(), data));
    ASSERT_EQ(0, cluster2.ioctx_create(data_pool.c_str(), data2));
  }
}

/* the data pool's objects:  name and locator */
std::vector<std::pair<std::string, std::string>> objects()
{
  std::vector<std::pair<std::string, std::string>> v;
  if (!data.is_valid() &&
      cluster.ioctx_create(data_pool.c_str(), data) < 0) {
    ADD_FAILURE() << "no data pool " << data_pool << " (--data-pool)";
    return v;
  }
  for (auto i = data.nobjects_begin(); i != data.nobjects_end(); ++i) {
    v.emplace_back(i->get_oid(), i->get_locator());
  }
  return v;
}

/* the head of `name`:  <marker>_<name>, none of FSIO's or RGW's own */
std::string head_of(const std::string& name)
{
  for (const auto& [oid, loc] : objects()) {
    if (oid.ends_with("_" + name) && oid.find("__") == std::string::npos &&
	oid.find('~') == std::string::npos) {
      return oid;
    }
  }
  return {};
}

std::string marker_of(const std::string& head, const std::string& name)
{
  return head.substr(0, head.size() - name.size() - 1);
}

/* every tail object in the pool;  one object's tail is the difference
 * across its first write, the bucket holding the other tests' too */
std::set<std::string> all_tails()
{
  std::set<std::string> s;
  if (!data.is_valid()) {
    return s;
  }
  /* <marker>__shadow_<prefix>_<n>, or a version's
   * <marker>__shadow:<instance>_<prefix>_<n> */
  for (const auto& [oid, loc] : objects()) {
    if (oid.find("__shadow_") != std::string::npos ||
	oid.find("__shadow:") != std::string::npos) {
      s.insert(oid);
    }
  }
  return s;
}

std::set<std::string> written_tails(const std::set<std::string>& before)
{
  std::set<std::string> s;
  for (const auto& t : all_tails()) {
    if (!before.count(t)) {
      s.insert(t);
    }
  }
  return s;
}

std::set<std::string> leaf_clones_of(const std::string& marker,
				     const std::string& name)
{
  std::set<std::string> s;
  for (const auto& [oid, loc] : objects()) {
    if (oid.starts_with(marker + "~fsio_G") && oid.ends_with("_" + name)) {
      s.insert(oid);
    }
  }
  return s;
}

bool exists(const std::string& oid)
{
  uint64_t size;
  time_t mtime;
  return data.stat(oid, &size, &mtime) == 0;
}

/* a clone, under its head's locator:  listed in the pool, whatever the
 * locator;  exists() would look for it under its own name's */
bool listed(const std::string& oid)
{
  for (const auto& [o, loc] : objects()) {
    if (o == oid) {
      return true;
    }
  }
  return false;
}

/* what the overwrite left, for a failure's reading */
void report(const std::string& head, const std::set<std::string>& tails)
{
  int8_t release = -1;
  cluster.get_min_compatible_osd(&release);
  buffer::list hdr;
  const int h = data.getxattr(head, "user.rgw.fsio.hdr", hdr);
  std::cout << "  OSD release floor " << int(release)
	    << ";  head's user.rgw.fsio.hdr " << (h >= 0 ? "kept" : "gone")
	    << std::endl;
  for (const auto& t : tails) {
    std::cout << "  tail " << t << (exists(t) ? " exists" : " gone")
	      << std::endl;
  }
}

/* every object name in the GC queue */
std::set<std::string> in_gc()
{
  IoCtx gc;
  std::set<std::string> s;
  if (cluster.ioctx_create(gc_pool.c_str(), gc) < 0) {
    return s;
  }
  gc.set_namespace(gc_ns);
  for (int i = 0; i < gc_shards; ++i) {
    std::string marker, next;
    bool truncated = true;
    while (truncated) {
      std::list<cls_rgw_gc_obj_info> entries;
      if (cls_rgw_gc_queue_list_entries(gc, fmt::format("gc.{}", i), marker,
					1000, false, entries, truncated,
					next) < 0) {
	break;
      }
      for (const auto& e : entries) {
	for (const auto& o : e.chain.objs) {
	  s.insert(o.key.name);
	}
	/* FSIO_RADOS_DESIGN.md §8:  a manifest-form entry (the gc-manifest
	 * zone feature) names its objects through its manifest, expanded as
	 * the GC worker expands it */
	if (e.is_manifest()) {
	  const NoDoutPrefix ndp(g_ceph_context, ceph_subsys_rgw);
	  static_cast<rgw::sal::RadosStore*>(rgw::g_rgwlib->get_driver())->
	    getRados()->expand_gc_entry(&ndp, e, [&s] (const rgw_raw_obj& o) {
	      s.insert(o.oid);
	      return 0;
	    });
	}
      }
      marker = next;
    }
    /* a shard not yet in queue form keeps its entries in its omap */
    marker.clear();
    truncated = true;
    while (truncated) {
      ObjectReadOperation op;
      buffer::list out;
      cls_rgw_gc_list(op, marker, 1000, false, out);
      std::list<cls_rgw_gc_obj_info> entries;
      if (gc.operate(fmt::format("gc.{}", i), &op, nullptr) < 0 ||
	  cls_rgw_gc_list_decode(out, entries, truncated, next) < 0) {
	break;
      }
      for (const auto& e : entries) {
	for (const auto& o : e.chain.objs) {
	  s.insert(o.key.name);
	}
      }
      marker = next;
    }
  }
  return s;
}

/* an FSIO reader joins the head, as a gateway's open would */
void join_reader(const std::string& head, const std::string& marker)
{
  cls_rgw_fsio_join_op op;
  op.caller = GW;
  op.seq = 1;
  op.nonce = 1;
  op.counter_seed = 10;
  op.marker = marker;
  buffer::list in, out;
  encode(op, in);
  int rval = 0;
  ObjectWriteOperation w;
  w.exec(cls::rgw::method::fsio_join, in, &out, &rval);
  ASSERT_EQ(0, data.operate(head, &w, OPERATION_RETURNVEC));
}

} // anonymous namespace

TEST(FsioPut, INIT) {
  /* the delete's injection point, chosen per test by its pattern (runtime),
   * its delay set here, which is not */
  std::vector<char*> args(saved_args.argv, saved_args.argv + saved_args.argc);
  std::string delay{"--rgw_inject_delay_sec=3"};
  args.push_back(delay.data());
  ASSERT_EQ(0, librgw_create(&lrgw, static_cast<int>(args.size()),
			     args.data()));
  ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			  secret_key.c_str(), "/", &fs, RGW_MOUNT_FLAG_NONE));
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bucket_name.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  bucket_fh = fh;
  fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, versioned_name.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  versioned_fh = fh;
  ASSERT_EQ(0, rgw_set_versioning(fs, versioned_fh, RGW_VERSIONING_ENABLED, 0));
  fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, null_name.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  null_fh = fh;
  ASSERT_EQ(0, cluster.init_with_context(g_ceph_context));
  ASSERT_EQ(0, cluster.connect());
  ASSERT_EQ(0, cluster2.init_with_context(g_ceph_context));
  ASSERT_EQ(0, cluster2.connect());
  GW = cls_rgw_fsio_handle{cluster.get_instance_id(), 1};
  GW2 = cls_rgw_fsio_handle{cluster2.get_instance_id(), 1};
  /* open now if an earlier run created it, so the first test's snapshot
   * of the pool's tails sees theirs */
  (void)cluster.ioctx_create(data_pool.c_str(), data);
  (void)cluster2.ioctx_create(data_pool.c_str(), data2);
  ready = true;
}

/* an overwrite under an FSIO reader:  the leaf clone holds the old head,
 * the old tail is kept out of GC (§3.6) */
TEST(FsioPut, OverwriteUnderAReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  /* this run's own:  the data pool keeps earlier runs' objects */
  const auto name = fmt::format("under-reader-{}", getpid());
  const auto before = all_tails();
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, name);
  const auto tails = written_tails(before);
  ASSERT_FALSE(tails.empty());
  join_reader(head, marker);
  put(name, 'b');

  const auto leaves = leaf_clones_of(marker, name);
  const auto gc = in_gc();
  report(head, tails);
  if (fsio_off) {
    EXPECT_TRUE(leaves.empty());       // the gate off:  today's path
    return;
  }
  ASSERT_EQ(1u, leaves.size());
  IoCtx keyed;
  keyed.dup(data);
  keyed.locator_set_key(head);
  buffer::list bl;
  ASSERT_LE(0, keyed.read(*leaves.begin(), bl, 1, 0));
  EXPECT_EQ('a', bl[0]);               // the old head's content
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc.count(t)) << t << " collected under a reader";
  }
}

/* A9, §2.6:  RGW's reads of a head never carry FSIO's records, so no
 * copy, rewrite or response does:  the head holds them in RADOS, and the
 * object's attributes as RGW reads them show none */
TEST(FsioPut, AttributesHideFsioRecords) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "needs FSIO's records";
  }
  const auto name = fmt::format("hidden-{}", getpid());
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  join_reader(head, marker_of(head, name));
  buffer::list bl;
  ASSERT_LE(0, data.getxattr(head, "user.rgw.fsio.hdr", bl));

  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = bucket_name;
  ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
  auto obj = b->get_object(rgw_obj_key(name));
  ASSERT_EQ(0, obj->load_obj_state(&dp, null_yield));
  ASSERT_TRUE(obj->exists());
  EXPECT_TRUE(obj->get_attrs().count(RGW_ATTR_ID_TAG));
  for (const auto& [k, v] : obj->get_attrs()) {
    EXPECT_FALSE(k.starts_with("user.rgw.fsio.")) << k << " in RGW's attrs";
  }
}

/* the recovery core 2.4:  librgw's change value for a file FSIO serves,
 * with no shadow, is eight times its head's RADOS mtime in ns, so a
 * multiple of four, and moves with every change;  a directory
 * has none (0), the caller deriving its own */
TEST(FsioPut, ChangeValueIsFromTheHeadsMtime) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the change value is FSIO's";
  }
  const auto name = fmt::format("change-{}", getpid());
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  auto head_change = [&] {
    uint64_t size;
    struct timespec ts{};
    EXPECT_EQ(0, data.stat2(head, &size, &ts));
    return 8 * (uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec));
  };
  uint64_t c1 = 0;
  ASSERT_EQ(0, rgw_getattr2(fs, fh, &st, &c1, RGW_GETATTR_FLAG_NONE));
  EXPECT_NE(0u, c1);
  EXPECT_EQ(0u, c1 % 4);
  EXPECT_EQ(head_change(), c1);
  /* a chmod moves the head's mtime, and the value with it */
  st.st_mode = 0600;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE,
			   RGW_SETATTR_FLAG_NONE));
  uint64_t c2 = 0;
  ASSERT_EQ(0, rgw_getattr2(fs, fh, &st, &c2, RGW_GETATTR_FLAG_NONE));
  EXPECT_NE(c1, c2);
  EXPECT_EQ(head_change(), c2);
  /* a directory:  none */
  uint64_t cd = 1;
  ASSERT_EQ(0, rgw_getattr2(fs, bucket_fh, &st, &cd, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(0u, cd);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §3.5's table, C5:  a rename keeps the file it moves -- its NFS mtime
 * (one NFS has changed, by a chmod), its mode, its NFS xattrs and
 * its S3 ACL -- and advances its ctime, as POSIX and Linux do.  Today's
 * copy-and-unlink takes a new head:  E-1 to E-3 of the 2026-12-22
 * rename check (inflight/fsio-rename.md) */
TEST(FsioPut, RenameKeepsTheFilesAttributes) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the unix fields are FSIO's";
  }
  const auto from = fmt::format("rename-from-{}", getpid());
  const auto to = fmt::format("rename-to-{}", getpid());
  put(from, 'r');
  const auto src_head = head_of(from);
  ASSERT_FALSE(src_head.empty());
  /* an ACL other than the mount user's default:  the mount user's, with a
   * grant to another user besides, so the renamed file stays readable */
  RGWAccessControlPolicy policy;
  policy.create_default(rgw_user{"", uid}, uid);
  ACLGrant grantee;
  grantee.set_canon(rgw_user{"", "rename-acl-grantee"}, "rename-acl-grantee",
		    RGW_PERM_READ);
  policy.get_acl().add_grant(grantee);
  buffer::list acl;
  policy.encode(acl);
  ASSERT_EQ(0, data.setxattr(src_head, "user.rgw.acl", acl));
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, from.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  /* two NFS xattrs (S3 user metadata) */
  const std::string k1{"rename-a"}, v1{"alpha"}, k2{"rename-b"}, v2{"beta"};
  rgw_xattr xs[2] = {
    {{const_cast<char*>(k1.c_str()), uint32_t(k1.size())},
     {const_cast<char*>(v1.c_str()), uint32_t(v1.size())}},
    {{const_cast<char*>(k2.c_str()), uint32_t(k2.size())},
     {const_cast<char*>(v2.c_str()), uint32_t(v2.size())}}};
  rgw_xattrlist xl{xs, 2};
  ASSERT_EQ(0, rgw_setxattrs(fs, fh, &xl, RGW_SETXATTR_FLAG_NONE));
  /* a chmod writes the file's ctime field */
  st.st_mode = 0640;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE,
			   RGW_SETATTR_FLAG_NONE));
  struct stat before{};
  ASSERT_EQ(0, rgw_getattr(fs, fh, &before, RGW_GETATTR_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  ASSERT_EQ(0, rgw_rename(fs, bucket_fh, from.c_str(), bucket_fh, to.c_str(),
			  0 /* flags */));
  struct rgw_file_handle* gone = nullptr;
  EXPECT_EQ(-ENOENT, rgw_lookup(fs, bucket_fh, from.c_str(), &gone, nullptr,
				0, RGW_LOOKUP_FLAG_FILE));
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, to.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  struct stat after{};
  ASSERT_EQ(0, rgw_getattr(fs, fh, &after, RGW_GETATTR_FLAG_NONE));
  /* the xattrs, by name;  a value's terminating NUL, if any, dropped */
  rgw_xattr want[2] = {
    {{const_cast<char*>(k1.c_str()), uint32_t(k1.size())}, {nullptr, 0}},
    {{const_cast<char*>(k2.c_str()), uint32_t(k2.size())}, {nullptr, 0}}};
  rgw_xattrlist wl{want, 2};
  std::map<std::string, std::string> got_x;
  ASSERT_EQ(0, rgw_getxattrs(fs, fh, &wl,
    [](rgw_xattrlist* attrs, void* arg, uint32_t) -> int {
      auto& m = *static_cast<std::map<std::string, std::string>*>(arg);
      for (uint32_t i = 0; i < attrs->xattr_cnt; ++i) {
	const auto& x = attrs->xattrs[i];
	std::string v{x.val.val, x.val.len};
	if (!v.empty() && v.back() == '\0') {
	  v.pop_back();
	}
	m[std::string{x.key.val, x.key.len}] = v;
      }
      return 0;
    }, &got_x, RGW_GETXATTR_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  EXPECT_EQ(v1, got_x[k1]) << "an xattr lost";
  EXPECT_EQ(v2, got_x[k2]) << "an xattr lost";
  auto ns = [](const struct timespec& t) {
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  };
  EXPECT_EQ(before.st_mode, after.st_mode);
  EXPECT_EQ(ns(before.st_mtim), ns(after.st_mtim)) << "E-1:  the mtime moved";
  EXPECT_GT(ns(after.st_ctim), ns(before.st_ctim)) << "E-2:  the ctime kept";
  const auto dst_head = head_of(to);
  ASSERT_FALSE(dst_head.empty());
  buffer::list got;
  ASSERT_LT(0, data.getxattr(dst_head, "user.rgw.acl", got));
  EXPECT_TRUE(acl.contents_equal(got)) << "E-3:  the ACL replaced";
}

/* E-1 alone:  a file NFS never changed shows its head's own time as its
 * mtime, which a rename keeps;  no chmod, which would take the file out
 * of that state */
TEST(FsioPut, RenameKeepsAnUntouchedFilesMtime) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the unix fields are FSIO's";
  }
  const auto from = fmt::format("rename-s3-from-{}", getpid());
  const auto to = fmt::format("rename-s3-to-{}", getpid());
  put(from, 's');
  struct rgw_file_handle* fh = nullptr;
  struct stat before{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, from.c_str(), &fh, &before, 0,
			  RGW_LOOKUP_FLAG_FILE));
  ASSERT_EQ(0, rgw_getattr(fs, fh, &before, RGW_GETATTR_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  ASSERT_EQ(0, rgw_rename(fs, bucket_fh, from.c_str(), bucket_fh, to.c_str(),
			  0 /* flags */));
  struct stat after{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, to.c_str(), &fh, &after, 0,
			  RGW_LOOKUP_FLAG_FILE));
  ASSERT_EQ(0, rgw_getattr(fs, fh, &after, RGW_GETATTR_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  auto ns = [](const struct timespec& t) {
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  };
  EXPECT_EQ(ns(before.st_mtim), ns(after.st_mtim)) << "E-1:  the mtime moved";
  EXPECT_GT(ns(after.st_ctim), ns(before.st_ctim)) << "the ctime kept";
}

/* §4.6, A.5:  while the gateway writes, each write moves the change value
 * it reports (the writer's overlay), and a getattr alone does not;  what
 * its own publish reports is AliasKeepsTheWritersChangeValue's */
TEST(FsioPut, ChangeValueMovesWithEachWrite) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the change value is FSIO's";
  }
  const auto name = fmt::format("overlay-{}", getpid());
  put(name, 'a');
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  auto change = [&] {
    uint64_t c = 0;
    EXPECT_EQ(0, rgw_getattr2(fs, fh, &st, &c, RGW_GETATTR_FLAG_NONE));
    return c;
  };
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
  const auto c0 = change();
  /* through the open:  a per-open handle takes no handle-level write */
  auto write = [&](uint64_t off, const char* b) {
    struct iovec iov{const_cast<char*>(b), 1};
    uint64_t n = 0;
    return rgw_writev(fd, &iov, 1, off, &n, RGW_WRITE_FLAG_NONE);
  };
  ASSERT_EQ(0, write(0, "x"));
  const auto c1 = change();
  EXPECT_GT(c1, c0);
  ASSERT_EQ(0, write(1, "y"));
  const auto c2 = change();
  EXPECT_GT(c2, c1);
  EXPECT_EQ(c2, change()) << "a getattr alone moved it";
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §4.3a Part 2, item 5:  a COMMIT, then a GETATTR before the cached attributes
 * expire:  the change value is past the one the write not yet recorded gave,
 * and a recorded state's (a multiple of four);  the size and mtime are the
 * write's still.  A truncate the same */
TEST(FsioPut, ChangeValueMovesOnAtACommit) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the change value is FSIO's";
  }
  const auto name = fmt::format("commit-{}", getpid());
  put(name, 'a');
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  auto change = [&] {
    uint64_t c = 0;
    EXPECT_EQ(0, rgw_getattr2(fs, fh, &st, &c, RGW_GETATTR_FLAG_NONE));
    return c;
  };
  auto ns = [](const struct timespec& t) {
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  };
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
  const auto c0 = change();
  const auto end = uint64_t(st.st_size) + 100;
  char b = 'x';
  struct iovec iov{&b, 1};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(fd, &iov, 1, end, &n, RGW_WRITE_FLAG_NONE));
  const auto c1 = change();
  const auto m1 = ns(st.st_mtim);
  EXPECT_GT(c1, c0);
  EXPECT_EQ(2u, c1 % 4) << "a write not recorded";
  EXPECT_EQ(end + 1, uint64_t(st.st_size));
  ASSERT_EQ(0, rgw_commit(fs, fh, 0, 0, RGW_COMMIT_FLAG_NONE));
  const auto c2 = change();
  EXPECT_GT(c2, c1) << "the change value went back at the commit";
  EXPECT_EQ(0u, c2 % 4) << "recorded";
  EXPECT_EQ(end + 1, uint64_t(st.st_size));
  EXPECT_GE(ns(st.st_mtim), m1);
  EXPECT_GE(ns(st.st_ctim), ns(st.st_mtim));
  EXPECT_EQ(c2, change()) << "a getattr alone moved it";
  st.st_size = 10;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_SIZE,
			   RGW_SETATTR_FLAG_NONE));
  const auto c3 = change();
  EXPECT_GT(c3, c2);
  EXPECT_EQ(10, st.st_size);
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* stage 4 (§4.6), the overwrite access check, as secret.txt:  mode
 * 0600;  one mount's handle overwrites it;  another mount's handle widens
 * it to 0644, its view read again with the change, which carries the
 * overwrite:  that handle reports the identity the overwrite began under,
 * 0600;  the writing handle reports none, and the other none after the
 * publish.  Whatever installs a widened mode installs the overwrite with
 * it;  a handle not yet told of the write still shows the narrow mode.
 * The check's cost is printed:  one call with no overwrite under way, one
 * with one */
TEST(FsioPut, OverwriteIdentityOnTheOtherHandle) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the overwrite is FSIO's";
  }
  struct rgw_fs* fs2 = nullptr;
  ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			  secret_key.c_str(), "/", &fs2, RGW_MOUNT_FLAG_NONE));
  const auto name = fmt::format("overwrite-{}", getpid());
  put(name, 'a');
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  struct rgw_file_handle* b2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, fs2->root_fh, bucket_name.c_str(), &b2, &st,
			  0, RGW_LOOKUP_FLAG_NONE));
  struct rgw_file_handle* fh2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, b2, name.c_str(), &fh2, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  ASSERT_NE(fh, fh2) << "two mounts, two handles";
  {
    struct stat m{};
    m.st_mode = 0600;
    ASSERT_EQ(0, rgw_setattr(fs, fh, &m, RGW_SETATTR_MODE,
			     RGW_SETATTR_FLAG_NONE));
  }
  struct rgw_overwrite_identity id{};
  auto timed = [&](struct rgw_file_handle* h, int* rc) {
    constexpr int n = 200000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) {
      *rc = rgw_get_overwrite_identity(fs2, h, &id, RGW_OVERWRITE_FLAG_NONE);
    }
    return std::chrono::duration<double, std::nano>(
      std::chrono::steady_clock::now() - t0).count() / n;
  };
  int rc = -1;
  const double none_ns = timed(fh2, &rc);
  EXPECT_EQ(0, rc) << "no overwrite under way";
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
  struct iovec iov{const_cast<char*>("x"), 1};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
  {
    struct stat m{};
    m.st_mode = 0644;			// the widening, through the other mount
    /* §3.9 step 2:  its view predates the chmod to 0600, so the change
     * returns EAGAIN with the view read again, and the client resends */
    int r = -EAGAIN;
    for (int i = 0; i < 3 && r == -EAGAIN; ++i) {
      r = rgw_setattr(fs2, fh2, &m, RGW_SETATTR_MODE, RGW_SETATTR_FLAG_NONE);
    }
    ASSERT_EQ(0, r);
  }
  ASSERT_EQ(0, rgw_getattr(fs2, fh2, &st, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(0644u, st.st_mode & 07777) << "the widened mode";
  ASSERT_EQ(0, rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(0, rgw_get_overwrite_identity(fs, fh, &id,
					  RGW_OVERWRITE_FLAG_NONE))
    << "the writing handle";
  const double some_ns = timed(fh2, &rc);
  ASSERT_EQ(1, rc) << "the other mount's handle, its mode widened";
  ASSERT_TRUE(id.mask & RGW_OVERWRITE_MODE);
  EXPECT_EQ(0600u, id.mode & 07777) << "the mode the overwrite began under";
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  ASSERT_EQ(0, rgw_getattr(fs2, fh2, &st, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(0, rgw_get_overwrite_identity(fs2, fh2, &id,
					  RGW_OVERWRITE_FLAG_NONE))
    << "ended at the publish";
  std::cout << fmt::format("rgw_get_overwrite_identity:  {:.1f} ns with no "
			   "overwrite under way, {:.1f} ns with one\n",
			   none_ns, some_ns);
  rgw_fh_rele(fs2, fh2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs2, b2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  rgw_umount(fs2, RGW_UMOUNT_FLAG_NONE);
}

/* stage 4, increment 5:  an overwrite that began on an object with no
 * identity keys reports the defaults a handle shows for none, every
 * member present, not the object's later values:  a chmod after the
 * overwrite began leaves the identity as it was */
TEST(FsioPut, OverwriteIdentityOfAnObjectWithNoKeys) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the overwrite is FSIO's";
  }
  struct rgw_fs* fs2 = nullptr;
  ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			  secret_key.c_str(), "/", &fs2, RGW_MOUNT_FLAG_NONE));
  const auto name = fmt::format("overwrite-nokeys-{}", getpid());
  put(name, 'a');			// an S3 PUT:  no identity keys
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  struct rgw_file_handle* b2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, fs2->root_fh, bucket_name.c_str(), &b2, &st,
			  0, RGW_LOOKUP_FLAG_NONE));
  struct rgw_file_handle* fh2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, b2, name.c_str(), &fh2, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  /* rgw_lookup() fills no stat:  the handle's, by GETATTR */
  ASSERT_EQ(0, rgw_getattr(fs2, fh2, &st, RGW_GETATTR_FLAG_NONE));
  const mode_t shown = st.st_mode & 07777;	// the default for no key
  EXPECT_EQ(0644u, shown);
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
  struct iovec iov{const_cast<char*>("x"), 1};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
  {
    struct stat m{};
    m.st_mode = 0600;			// a later chmod:  a key now
    int r = -EAGAIN;
    for (int i = 0; i < 3 && r == -EAGAIN; ++i) {
      r = rgw_setattr(fs2, fh2, &m, RGW_SETATTR_MODE, RGW_SETATTR_FLAG_NONE);
    }
    ASSERT_EQ(0, r);
  }
  ASSERT_EQ(0, rgw_getattr(fs2, fh2, &st, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(0600u, st.st_mode & 07777);
  struct rgw_overwrite_identity id{};
  ASSERT_EQ(1, rgw_get_overwrite_identity(fs2, fh2, &id,
					  RGW_OVERWRITE_FLAG_NONE));
  EXPECT_EQ(uint32_t(RGW_OVERWRITE_UID | RGW_OVERWRITE_GID |
		     RGW_OVERWRITE_MODE), id.mask) << "every member reported";
  EXPECT_EQ(shown, id.mode & 07777)
    << "the default the object showed, not its later 0600";
  EXPECT_EQ(0u, id.uid);
  EXPECT_EQ(0u, id.gid);
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  rgw_fh_rele(fs2, fh2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs2, b2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  rgw_umount(fs2, RGW_UMOUNT_FLAG_NONE);
}

/* §4.6:  what NFS shows of an object S3 wrote:  root:root 0644 with no
 * identity keys;  the keys' owner and mode with them, but not the setid
 * bits;  and once S3 replaces it with one that has none, the defaults
 * again, not the replaced object's */
TEST(FsioPut, IdentityOfAnObjectS3Wrote) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the identity shown is FSIO's";
  }
  /* a mount of its own each time:  no handle has the object cached */
  auto shown = [](const std::string& name, struct stat* st) {
    struct rgw_fs* f = nullptr;
    ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			    secret_key.c_str(), "/", &f, RGW_MOUNT_FLAG_NONE));
    struct rgw_file_handle *b = nullptr, *h = nullptr;
    ASSERT_EQ(0, rgw_lookup(f, f->root_fh, bucket_name.c_str(), &b, st, 0,
			    RGW_LOOKUP_FLAG_NONE));
    ASSERT_EQ(0, rgw_lookup(f, b, name.c_str(), &h, st, 0,
			    RGW_LOOKUP_FLAG_FILE));
    ASSERT_EQ(0, rgw_getattr(f, h, st, RGW_GETATTR_FLAG_NONE));
    rgw_fh_rele(f, h, RGW_FH_RELE_FLAG_NONE);
    rgw_fh_rele(f, b, RGW_FH_RELE_FLAG_NONE);
    rgw_umount(f, RGW_UMOUNT_FLAG_NONE);
  };
  auto keys = [](const char* mode) {
    rgw::sal::Attrs a;
    a[RGW_ATTR_META_PREFIX "file-owner"].append("1000");
    a[RGW_ATTR_META_PREFIX "file-group"].append("1001");
    a[RGW_ATTR_META_PREFIX "file-permissions"].append(mode);
    return a;
  };
  struct stat st{};

  const auto none = fmt::format("s3-nokeys-{}", getpid());
  ASSERT_NO_FATAL_FAILURE(put(none, 'a'));
  ASSERT_NO_FATAL_FAILURE(shown(none, &st));
  EXPECT_EQ(mode_t(S_IFREG | 0644), st.st_mode);
  EXPECT_EQ(0u, st.st_uid);
  EXPECT_EQ(0u, st.st_gid);

  const auto setid = fmt::format("s3-setid-{}", getpid());
  ASSERT_NO_FATAL_FAILURE(put(setid, 'a', nullptr, keys("0106755")));
  ASSERT_NO_FATAL_FAILURE(shown(setid, &st));
  EXPECT_EQ(mode_t(S_IFREG | 0755), st.st_mode) << "no setid bits";
  EXPECT_EQ(1000u, st.st_uid);
  EXPECT_EQ(1001u, st.st_gid);

  /* a handle that has shown the first object's identity */
  const auto name = fmt::format("s3-replaced-{}", getpid());
  ASSERT_NO_FATAL_FAILURE(put(name, 'a', nullptr, keys("0100600")));
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  ASSERT_EQ(0, rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(mode_t(S_IFREG | 0600), st.st_mode);
  EXPECT_EQ(1000u, st.st_uid);
  ASSERT_NO_FATAL_FAILURE(put(name, 'b'));
  /* past rgw_nfs_attr_revalidate_secs, whatever invalidation came */
  const auto until = std::chrono::steady_clock::now() +
    g_ceph_context->_conf.get_val<std::chrono::seconds>(
      "rgw_nfs_attr_revalidate_secs") + std::chrono::seconds(5);
  do {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ASSERT_EQ(0, rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE));
  } while (st.st_mode != mode_t(S_IFREG | 0644) &&
	   std::chrono::steady_clock::now() < until);
  EXPECT_EQ(mode_t(S_IFREG | 0644), st.st_mode)
    << "the replaced object's mode";
  EXPECT_EQ(0u, st.st_uid) << "the replaced object's owner";
  EXPECT_EQ(0u, st.st_gid) << "the replaced object's group";
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §4.6, W40:  a directory's owner and mode, in `parent`'s bucket */
void directory_identity(const std::string& bname,
			struct rgw_file_handle* parent)
{
  struct rgw_fs* fs2 = nullptr;		// as another gateway's
  ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			  secret_key.c_str(), "/", &fs2, RGW_MOUNT_FLAG_NONE));
  struct stat st{};
  struct rgw_file_handle* b2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, fs2->root_fh, bname.c_str(), &b2, &st, 0,
			  RGW_LOOKUP_FLAG_NONE));
  auto dir = [](struct rgw_fs* f, struct rgw_file_handle* p,
		const std::string& name, struct rgw_file_handle** h) {
    return rgw_lookup(f, p, name.c_str(), h, nullptr, 0,
		      RGW_LOOKUP_FLAG_DIR);
  };
  auto get = [](struct rgw_fs* f, struct rgw_file_handle* h) {
    struct stat s{};
    EXPECT_EQ(0, rgw_getattr(f, h, &s, RGW_GETATTR_FLAG_NONE));
    return s;
  };
  /* a client's:  sent again when told to */
  auto set = [](struct rgw_fs* f, struct rgw_file_handle* h, struct stat s,
		uint32_t mask) {
    int r = -EAGAIN;
    for (int i = 0; i < 3 && r == -EAGAIN; ++i) {
      r = rgw_setattr(f, h, &s, mask, RGW_SETATTR_FLAG_NONE);
    }
    return r;
  };
  /* what fs2 shows, once it is `mode` or the bound is well past */
  auto shown_there = [&](struct rgw_file_handle* h, mode_t mode) {
    const auto until = std::chrono::steady_clock::now() +
      g_ceph_context->_conf.get_val<std::chrono::seconds>(
	"rgw_nfs_attr_revalidate_secs") + std::chrono::seconds(5);
    struct stat s = get(fs2, h);
    while (s.st_mode != mode && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      s = get(fs2, h);
    }
    return s;
  };

  /* (1) no object of its own:  the defaults;  its first change makes one,
   * with that change alone */
  const auto implicit = fmt::format("dir-implicit-{}", getpid());
  ASSERT_NO_FATAL_FAILURE(put(implicit + "/f", 'a', parent));
  struct rgw_file_handle *h = nullptr, *h2 = nullptr;
  ASSERT_EQ(0, dir(fs, parent, implicit, &h));
  ASSERT_EQ(0, dir(fs2, b2, implicit, &h2));
  st = get(fs, h);
  EXPECT_EQ(mode_t(S_IFDIR | 0755), st.st_mode);
  EXPECT_EQ(0u, st.st_uid);
  EXPECT_EQ(0u, st.st_gid);
  EXPECT_EQ(mode_t(S_IFDIR | 0755), get(fs2, h2).st_mode);
  struct stat s{};
  s.st_uid = 1000;
  ASSERT_EQ(0, set(fs, h, s, RGW_SETATTR_UID));
  st = get(fs, h);
  EXPECT_EQ(mode_t(S_IFDIR | 0755), st.st_mode);
  EXPECT_EQ(1000u, st.st_uid);

  /* (4) the other mount's change of the mode alone keeps that owner,
   * which it has not read */
  s = {};
  s.st_mode = 0711;
  ASSERT_EQ(0, set(fs2, h2, s, RGW_SETATTR_MODE));
  st = get(fs2, h2);
  EXPECT_EQ(mode_t(S_IFDIR | 0711), st.st_mode);
  EXPECT_EQ(1000u, st.st_uid) << "the other mount's chown undone";

  /* (3) and a change made here is seen there, on the handle it holds */
  s.st_mode = 0700;
  ASSERT_EQ(0, set(fs, h, s, RGW_SETATTR_MODE));
  st = shown_there(h2, S_IFDIR | 0700);
  EXPECT_EQ(mode_t(S_IFDIR | 0700), st.st_mode);
  EXPECT_EQ(1000u, st.st_uid);
  rgw_fh_rele(fs2, h2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, h, RGW_FH_RELE_FLAG_NONE);

  /* (2) what S3 wrote on its object;  a directory's setgid bit is shown,
   * its setuid bit is not */
  const auto s3 = fmt::format("dir-s3-{}", getpid());
  rgw::sal::Attrs keys;
  keys[RGW_ATTR_META_PREFIX "file-owner"].append("1000");
  keys[RGW_ATTR_META_PREFIX "file-group"].append("1001");
  keys[RGW_ATTR_META_PREFIX "file-permissions"].append("0046750");
  ASSERT_NO_FATAL_FAILURE(put(s3 + "/", 'a', parent, keys));
  ASSERT_EQ(0, dir(fs, parent, s3, &h));
  st = get(fs, h);
  EXPECT_EQ(mode_t(S_IFDIR | 02750), st.st_mode);
  EXPECT_EQ(1000u, st.st_uid);
  EXPECT_EQ(1001u, st.st_gid);
  rgw_fh_rele(fs, h, RGW_FH_RELE_FLAG_NONE);

  /* an NFS mkdir's, read by the other mount */
  const auto made = fmt::format("dir-made-{}", getpid());
  s = {};
  s.st_mode = 0750;
  s.st_uid = 1002;
  s.st_gid = 1003;
  ASSERT_EQ(0, rgw_mkdir(fs, parent, made.c_str(), &s, RGW_SETATTR_MODE |
			 RGW_SETATTR_UID | RGW_SETATTR_GID, &h,
			 RGW_MKDIR_FLAG_NONE));
  ASSERT_EQ(0, dir(fs2, b2, made, &h2));
  st = get(fs2, h2);
  EXPECT_EQ(mode_t(S_IFDIR | 0750), st.st_mode);
  EXPECT_EQ(1002u, st.st_uid);
  EXPECT_EQ(1003u, st.st_gid);
  rgw_fh_rele(fs2, h2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, h, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs2, b2, RGW_FH_RELE_FLAG_NONE);
  rgw_umount(fs2, RGW_UMOUNT_FLAG_NONE);
}

TEST(FsioPut, IdentityOfADirectory) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the identity shown is FSIO's";
  }
  directory_identity(bucket_name, bucket_fh);
}

TEST(FsioPut, IdentityOfADirectoryVersioned) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the identity shown is FSIO's";
  }
  directory_identity(versioned_name, versioned_fh);
}

/* W45:  the names of an object's S3 Files identity are not an NFS client's to
 * set or remove as xattrs, on a file or a directory;  another in the same call
 * is stored, or removed */
void identity_names_reserved(const std::string& bname,
			     struct rgw_file_handle* parent)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto stored = [&](const std::string& key, rgw::sal::Attrs* attrs) {
    std::unique_ptr<rgw::sal::Bucket> b;
    ASSERT_EQ(0, rgw::g_rgwlib->get_driver()->load_bucket(
		&dp, rgw_bucket("", bname), &b, null_yield));
    auto obj = b->get_object(rgw_obj_key(key));
    ASSERT_EQ(0, obj->get_obj_attrs(null_yield, &dp));
    *attrs = obj->get_attrs();
  };
  const std::string owner{RGW_ATTR_META_PREFIX "file-owner"},
    group{RGW_ATTR_META_PREFIX "file-group"},
    mode{RGW_ATTR_META_PREFIX "file-permissions"},
    plain{RGW_ATTR_META_PREFIX "plain"};
  std::vector<std::pair<std::string, std::string>> given{
    {"file-owner", "0"}, {"File-Group", "0"}, {"file-permissions", "0777"},
    {"plain", "value"}};
  std::vector<rgw_xattr> xs;
  for (auto& [k, v] : given) {
    xs.push_back({{k.data(), uint32_t(k.size())},
		  {v.data(), uint32_t(v.size())}});
  }
  for (const bool is_dir : {false, true}) {
    SCOPED_TRACE(is_dir ? "a directory" : "a file");
    const auto name = fmt::format("reserved-{}-{}", is_dir ? "dir" : "file",
				  getpid());
    const auto key = is_dir ? name + "/" : name;
    rgw::sal::Attrs keys;
    keys[owner].append("1000");
    keys[group].append("1001");
    keys[mode].append(is_dir ? "0040750" : "0100640");
    ASSERT_NO_FATAL_FAILURE(put(key, 'a', parent, keys));
    struct rgw_file_handle* h = nullptr;
    ASSERT_EQ(0, rgw_lookup(fs, parent, name.c_str(), &h, nullptr, 0,
			    is_dir ? RGW_LOOKUP_FLAG_DIR :
			    RGW_LOOKUP_FLAG_FILE));
    struct stat was{}, st{};
    ASSERT_EQ(0, rgw_getattr(fs, h, &was, RGW_GETATTR_FLAG_NONE));
    auto as_it_was = [&] {
      rgw::sal::Attrs now;
      ASSERT_NO_FATAL_FAILURE(stored(key, &now));
      for (const auto& k : {owner, group, mode}) {
	ASSERT_TRUE(now.count(k)) << k;
	EXPECT_TRUE(now[k].contents_equal(keys[k])) << k;
      }
      EXPECT_FALSE(now.count(RGW_ATTR_META_PREFIX "File-Group"));
      ASSERT_EQ(0, rgw_getattr(fs, h, &st, RGW_GETATTR_FLAG_NONE));
      EXPECT_EQ(was.st_mode, st.st_mode);
      EXPECT_EQ(was.st_uid, st.st_uid);
      EXPECT_EQ(was.st_gid, st.st_gid);
    };
    rgw::sal::Attrs now;
    rgw_xattrlist xl{xs.data(), uint32_t(xs.size())};
    ASSERT_EQ(0, rgw_setxattrs(fs, h, &xl, RGW_SETXATTR_FLAG_NONE));
    ASSERT_NO_FATAL_FAILURE(as_it_was());
    ASSERT_NO_FATAL_FAILURE(stored(key, &now));
    EXPECT_TRUE(now.count(plain));
    ASSERT_EQ(0, rgw_rmxattrs(fs, h, &xl, RGW_RMXATTR_FLAG_NONE));
    ASSERT_NO_FATAL_FAILURE(as_it_was());
    ASSERT_NO_FATAL_FAILURE(stored(key, &now));
    EXPECT_FALSE(now.count(plain));
    rgw_fh_rele(fs, h, RGW_FH_RELE_FLAG_NONE);
  }
}

TEST(FsioPut, IdentityNamesAreReserved) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  identity_names_reserved(bucket_name, bucket_fh);
}

TEST(FsioPut, IdentityNamesAreReservedVersioned) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  identity_names_reserved(versioned_name, versioned_fh);
}

/* a bucket FSIO does not serve, here for its Swift versioning:  FSIO may serve
 * it later, and would take the names for the object's identity */
TEST(FsioPut, IdentityNamesAreReservedWithoutFsio) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  const auto name = fmt::format("fsio-unserved-{}", getpid());
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, name.c_str(), &st, RGW_SETATTR_MODE,
			 &fh, RGW_MKDIR_FLAG_NONE));
  auto load = [&](std::unique_ptr<rgw::sal::Bucket>* b) {
    ASSERT_EQ(0, rgw::g_rgwlib->get_driver()->load_bucket(
		&dp, rgw_bucket("", name), b, null_yield));
  };
  std::unique_ptr<rgw::sal::Bucket> b;
  ASSERT_NO_FATAL_FAILURE(load(&b));
  b->get_info().swift_versioning = true;
  b->get_info().swift_ver_location = name;
  ASSERT_EQ(0, b->put_info(&dp, false, ceph::real_time(), null_yield));
  ASSERT_NO_FATAL_FAILURE(load(&b));
  ASSERT_FALSE(b->have_fsio());
  identity_names_reserved(name, fh);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* A.6:  what the update callback last received */
struct Updated {
  int calls = 0;
  rgw_fh_hk hk{};
  struct stat st{};
  uint64_t change = 0;
};

void record_update(void* arg, struct rgw_fh_hk hk, const struct stat* st,
		   uint64_t change)
{
  auto* u = static_cast<Updated*>(arg);
  ++u->calls;
  u->hk = hk;
  u->st = *st;
  u->change = change;
}

/* §4.6, A.5:  the publish alias:  after a write and close, the writer's
 * gateway reports the change value the session last reported, so its
 * client keeps its cache;  any later change drops the alias;  a write or
 * attribute change after the last report rules it out, the publish then
 * moving the change value past it.  A.6:  the close's publish sends the
 * update callback those values */
TEST(FsioPut, AliasKeepsTheWritersChangeValue) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the change value is FSIO's";
  }
  const auto name = fmt::format("alias-{}", getpid());
  put(name, 'a');
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  auto change = [&] {
    uint64_t c = 0;
    EXPECT_EQ(0, rgw_getattr2(fs, fh, &st, &c, RGW_GETATTR_FLAG_NONE));
    return c;
  };
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
  struct iovec iov{const_cast<char*>("x"), 1};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
  const auto last = change();
  const auto last_mtime = st.st_mtim;
  Updated u;
  ASSERT_EQ(0, rgw_register_update(fs, record_update, &u,
				   RGW_REG_UPDATE_FLAG_NONE));
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  ASSERT_EQ(0, rgw_register_update(fs, nullptr, nullptr,
				   RGW_REG_UPDATE_FLAG_NONE));
  EXPECT_EQ(1, u.calls) << "the close's publish sent no update";
  EXPECT_EQ(fh->fh_hk.object, u.hk.object);
  EXPECT_EQ(fh->fh_hk.bucket, u.hk.bucket);
  EXPECT_EQ(last, u.change) << "the update carried the publish's change";
  EXPECT_EQ(last_mtime.tv_nsec, u.st.st_mtim.tv_nsec);
  EXPECT_EQ(last, change()) << "the writer's own publish moved its change";
  EXPECT_EQ(last_mtime.tv_sec, st.st_mtim.tv_sec);
  EXPECT_EQ(last_mtime.tv_nsec, st.st_mtim.tv_nsec);
  /* another change drops it */
  st.st_mode = 0600;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE,
			   RGW_SETATTR_FLAG_NONE));
  EXPECT_NE(last, change());
  /* changed after the last report:  no alias */
  auto unreported = [&](auto&& change_it) {
    rgw_open_fd fd = nullptr;
    ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
    struct iovec iov{const_cast<char*>("y"), 1};
    uint64_t n = 0;
    ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
    const auto reported = change();
    change_it(fd);
    ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
    EXPECT_GT(change(), reported) << "the alias hid a change";
  };
  unreported([&](rgw_open_fd fd) {
    struct iovec iov{const_cast<char*>("z"), 1};
    uint64_t n = 0;
    ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 1, &n, RGW_WRITE_FLAG_NONE));
  });
  unreported([&](rgw_open_fd) {
    struct stat s{};
    s.st_mode = 0640;
    ASSERT_EQ(0, rgw_setattr(fs, fh, &s, RGW_SETATTR_MODE,
			     RGW_SETATTR_FLAG_NONE));
  });
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §4.6, D-12:  a write after the publish ends the alias, though it moves no
 * head mtime:  this gateway's, seen at its next GETATTR;  another's, seen once
 * the cached attributes are told of it or expire.  The change value moves on
 * from the alias's, never back to it */
TEST(FsioPut, AWriteEndsTheAlias) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the change value is FSIO's";
  }
  struct rgw_fs* fs2 = nullptr;
  ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			  secret_key.c_str(), "/", &fs2, RGW_MOUNT_FLAG_NONE));
  const auto name = fmt::format("alias-ends-{}", getpid());
  put(name, 'a');
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  struct rgw_file_handle* b2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, fs2->root_fh, bucket_name.c_str(), &b2, &st,
			  0, RGW_LOOKUP_FLAG_NONE));
  struct rgw_file_handle* fh2 = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs2, b2, name.c_str(), &fh2, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  auto change = [&] {
    uint64_t c = 0;
    EXPECT_EQ(0, rgw_getattr2(fs, fh, &st, &c, RGW_GETATTR_FLAG_NONE));
    return c;
  };
  auto write = [](rgw_open_fd fd, uint64_t off) {
    char b = 'w';
    struct iovec iov{&b, 1};
    uint64_t n = 0;
    return rgw_writev(fd, &iov, 1, off, &n, RGW_WRITE_FLAG_NONE);
  };
  /* written, reported and published:  the alias's value */
  auto publish = [&]() -> uint64_t {
    rgw_open_fd fd = nullptr;
    EXPECT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
    EXPECT_EQ(0, write(fd, 0));
    const auto last = change();
    EXPECT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
    EXPECT_EQ(last, change()) << "its own publish moved its change";
    return last;
  };
  const auto a1 = publish();
  const auto a1_mtime = st.st_mtim;
  rgw_open_fd fd = nullptr;
  {
    /* D-17:  an open reports as a GETATTR does, the alias too */
    struct stat ost{};
    uint64_t oc = 0;
    struct rgw_open_args args{};
    args.attrs_out = &ost;
    args.change_out = &oc;
    ASSERT_EQ(0, rgw_open2(fs, fh, &fd, &args, O_RDWR, 0));
    EXPECT_EQ(a1, oc) << "the open's change value";
    EXPECT_EQ(a1_mtime.tv_sec, ost.st_mtim.tv_sec);
    EXPECT_EQ(a1_mtime.tv_nsec, ost.st_mtim.tv_nsec);
    EXPECT_EQ(a1, change()) << "a GETATTR after it";
  }
  const auto end = uint64_t(st.st_size);
  ASSERT_EQ(0, write(fd, end));
  const auto c1 = change();
  EXPECT_GT(c1, a1) << "the alias hid this gateway's write";
  EXPECT_EQ(end + 1, uint64_t(st.st_size));
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  EXPECT_EQ(c1, change()) << "the next publish's alias";

  const auto a2 = publish();
  ASSERT_EQ(0, rgw_open2(fs2, fh2, &fd, nullptr, O_RDWR, 0));
  const auto end2 = uint64_t(st.st_size);
  ASSERT_EQ(0, write(fd, end2));
  ASSERT_EQ(0, rgw_commit(fs2, fh2, 0, 0, RGW_COMMIT_FLAG_NONE));
  auto c2 = change();
  for (int i = 0; i < 60 && uint64_t(st.st_size) != end2 + 1; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    c2 = change();
  }
  EXPECT_EQ(end2 + 1, uint64_t(st.st_size)) << "the cached attributes' time";
  EXPECT_GT(c2, a2) << "the alias hid another gateway's write";
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  rgw_fh_rele(fs2, fh2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs2, b2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  ASSERT_EQ(0, rgw_umount(fs2, RGW_UMOUNT_FLAG_NONE));
}

/* §4.3a Part 2, item 5 (D-14):  one lookup of a file's attributes at a time.  A
 * GETATTR held up once it has read (delay_attrs_lookup):  a chmod meanwhile
 * does not wait for it, and it reads again, so the older attributes are neither
 * answered nor kept;  a LOOKUP that comes while it is held up waits for it */
TEST(FsioPut, AnOlderReadDoesNotReplaceAChange) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the attributes' lookups are FSIO's";
  }
  using clock = std::chrono::steady_clock;
  const auto name = fmt::format("lookups-{}", getpid());
  put(name, 'a');
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  auto chmod = [&](mode_t mode) {
    struct stat m{};
    m.st_mode = mode;
    return rgw_setattr(fs, fh, &m, RGW_SETATTR_MODE, RGW_SETATTR_FLAG_NONE);
  };
  ASSERT_EQ(0, chmod(0600));
  auto& conf = g_ceph_context->_conf;
  ASSERT_LT(0, conf->rgw_inject_delay_sec) << "INIT sets the delay";
  const auto delay = std::chrono::duration_cast<clock::duration>(
    std::chrono::duration<double>(conf->rgw_inject_delay_sec));
  /* past the cached attributes' time */
  std::this_thread::sleep_for(
    conf.get_val<std::chrono::seconds>("rgw_nfs_attr_revalidate_secs") +
    std::chrono::milliseconds(200));
  ASSERT_EQ(0, conf.set_val("rgw_inject_delay_pattern", "delay_attrs_lookup"));
  conf.apply_changes(nullptr);
  int grc = -1, lrc = -1;
  struct stat gst{};
  uint64_t gc = 0;
  clock::time_point looked;
  std::thread g([&] {
    grc = rgw_getattr2(fs, fh, &gst, &gc, RGW_GETATTR_FLAG_NONE);
  });
  std::this_thread::sleep_for(delay / 4);	// it has read, and is held up
  EXPECT_EQ(0, conf.set_val("rgw_inject_delay_pattern", ""));
  conf.apply_changes(nullptr);
  struct rgw_file_handle* fh2 = nullptr;
  const auto t0 = clock::now();
  std::thread l([&] {
    struct stat lst{};
    lrc = rgw_lookup(fs, bucket_fh, name.c_str(), &fh2, &lst, 0,
		     RGW_LOOKUP_FLAG_FILE);
    looked = clock::now();
  });
  EXPECT_EQ(0, chmod(0644));
  EXPECT_LT(clock::now() - t0, delay / 2) << "the chmod waited for the read";
  g.join();
  l.join();
  ASSERT_EQ(0, grc);
  ASSERT_EQ(0, lrc);
  EXPECT_EQ(fh, fh2);
  EXPECT_GT(looked - t0, delay / 2) << "two lookups of one file at once";
  EXPECT_EQ(0644u, gst.st_mode & 07777) << "the older read answered";
  uint64_t c = 0;
  ASSERT_EQ(0, rgw_getattr2(fs, fh, &st, &c, RGW_GETATTR_FLAG_NONE));
  EXPECT_EQ(0644u, st.st_mode & 07777) << "the older read kept";
  EXPECT_EQ(gc, c);
  rgw_fh_rele(fs, fh2, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* an overwrite with no FSIO open:  no leaf clone, the old tail to GC */
TEST(FsioPut, OverwriteWithNoReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("no-reader-{}", getpid());
  const auto before = all_tails();
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, name);
  const auto tails = written_tails(before);
  ASSERT_FALSE(tails.empty());
  put(name, 'b');
  EXPECT_TRUE(leaf_clones_of(marker, name).empty());
  const auto gc = in_gc();
  report(head, tails);
  /* collected:  queued for GC, or deleted inline where the process has
   * no GC (complete_atomic_modification(), a librgw without GC threads) */
  for (const auto& t : tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
}

void remove(const std::string& name)
{
  ASSERT_EQ(0, rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE));
}

/* whether S3 sees `name` in the bucket:  RGW's own object state, as a GET
 * or HEAD reads it, not librgw's handle cache */
bool s3_exists(const std::string& name)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = bucket_name;
  EXPECT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
  if (!b) {
    return false;
  }
  auto obj = b->get_object(rgw_obj_key(name));
  EXPECT_EQ(0, obj->load_obj_state(&dp, null_yield));
  return obj->exists();
}

/* a DELETE under an FSIO reader:  the head stays, tracking-only, and the
 * tail the reader holds through the leaf clone is not collected (§3.6) */
TEST(FsioPut, DeleteUnderAReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("delete-under-reader-{}", getpid());
  const auto before = all_tails();
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, name);
  const auto tails = written_tails(before);
  ASSERT_FALSE(tails.empty());
  join_reader(head, marker);
  remove(name);
  const auto gc = in_gc();
  report(head, tails);
  if (fsio_off) {
    EXPECT_FALSE(exists(head));        // the gate off:  today's path
    return;
  }
  ASSERT_TRUE(exists(head));
  buffer::list bl;
  EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.idtag", bl));
  EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.manifest", bl));
  EXPECT_LE(0, data.getxattr(head, "user.rgw.fsio.hdr", bl));
  EXPECT_EQ(1u, leaf_clones_of(marker, name).size());
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc.count(t)) << t << " collected under a reader";
  }
  /* A33, §2.2:  the tracking-only head is a deleted name to S3 */
  EXPECT_FALSE(s3_exists(name)) << "S3 sees the deleted name";

  /* …and RGW's PUT over it replaces it:  the new content, the reader's
   * chunk set still retired at its leaf clone, its tail still kept */
  put(name, 'c');
  EXPECT_TRUE(s3_exists(name));
  EXPECT_LE(0, data.getxattr(head, "user.rgw.idtag", bl));
  buffer::list first;
  ASSERT_LE(0, data.read(head, first, 1, 0));
  EXPECT_EQ('c', first[0]);
  EXPECT_LE(0, data.getxattr(head, "user.rgw.fsio.hdr", bl));
  EXPECT_EQ(1u, leaf_clones_of(marker, name).size());
  const auto gc2 = in_gc();
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc2.count(t)) << t << " collected under a "
					      "reader after the PUT";
  }
}

/* a DELETE with no FSIO open:  the head goes, the tail is collected */
TEST(FsioPut, DeleteWithNoReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("delete-no-reader-{}", getpid());
  const auto before = all_tails();
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto tails = written_tails(before);
  ASSERT_FALSE(tails.empty());
  remove(name);
  const auto gc = in_gc();
  report(head, tails);
  EXPECT_FALSE(exists(head));
  for (const auto& t : tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
}

namespace {

/* the head's xattr `k`, or empty */
std::string xattr_of(const std::string& head, const char* k)
{
  buffer::list bl;
  return data.getxattr(head, k, bl) < 0 ? std::string{} : bl.to_str();
}

/* an S3 change in place:  user metadata, as a copy onto itself with
 * REPLACE writes it */
void s3_meta(const std::string& name)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = bucket_name;
  ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
  auto obj = b->get_object(rgw_obj_key(name));
  buffer::list bl;
  bl.append("changed");
  ASSERT_EQ(0, obj->modify_obj_attrs(RGW_ATTR_META_PREFIX "r3", bl,
				     null_yield, &dp));
}

/* an NFS unlink held between its read of the head and its delete, while
 * `meanwhile` changes the object */
template <typename F>
int unlink_held(const std::string& name, F&& meanwhile)
{
  auto& conf = g_ceph_context->_conf;
  EXPECT_LT(0, conf->rgw_inject_delay_sec) << "INIT sets the delay";
  EXPECT_EQ(0, conf.set_val("rgw_inject_delay_pattern",
			    "delay_delete_obj_operate"));
  conf.apply_changes(nullptr);
  int rc = 1;
  std::thread t([&] {
    rc = rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);
  });
  std::this_thread::sleep_for(std::chrono::seconds(1));
  meanwhile();
  t.join();
  EXPECT_EQ(0, conf.set_val("rgw_inject_delay_pattern", ""));
  conf.apply_changes(nullptr);
  return rc;
}

} // anonymous namespace

/* R-6.1 (inflight/fsio-client-order.md, DECISIONS 2026-12-23):  an NFS
 * mkdir puts the directory's object only if it is absent.  Held between
 * its lookup and its put, it meets an S3 PUT of the object:  it returns
 * EEXIST, and the object is the PUT's, no Unix attributes of the mkdir's
 * on it */
TEST(FsioPut, MkdirFindingTheNameMadeLeavesIt) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("mkdir-made-{}", getpid());
  const auto dir = name + "/";
  /* RGW's first write makes the data pool and waits for it:  not the
   * racing PUT, which would then land after the mkdir's */
  put(fmt::format("mkdir-made-first-{}", getpid()), 'f');
  auto& conf = g_ceph_context->_conf;
  ASSERT_LT(0, conf->rgw_inject_delay_sec) << "INIT sets the delay";
  ASSERT_EQ(0, conf.set_val("rgw_inject_delay_pattern", "delay_mkdir_put"));
  conf.apply_changes(nullptr);
  int rc = 1;
  std::thread t([&] {
    struct stat st{};
    st.st_mode = 0755;
    struct rgw_file_handle* fh = nullptr;
    rc = rgw_mkdir(fs, bucket_fh, name.c_str(), &st, RGW_SETATTR_MODE, &fh,
		   RGW_MKDIR_FLAG_NONE);
    if (fh) {
      rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
    }
  });
  std::this_thread::sleep_for(std::chrono::seconds(1));
  put(dir, 'd');
  t.join();
  EXPECT_EQ(0, conf.set_val("rgw_inject_delay_pattern", ""));
  conf.apply_changes(nullptr);
  EXPECT_EQ(-EEXIST, rc);
  const auto head = head_of(dir);
  ASSERT_FALSE(head.empty());
  buffer::list first;
  ASSERT_LE(0, data.read(head, first, 1, 0));
  EXPECT_EQ('d', first[0]) << "the mkdir's put replaced the PUT's object";
  EXPECT_TRUE(xattr_of(head, RGW_ATTR_UNIX1).empty())
    << "the mkdir's attributes are on the PUT's object";
}

/* R-3 (inflight/fsio-client-order.md, DECISIONS 2026-12-23):  an NFS
 * unlink acts on the object it found.  An S3 PUT lands while it is held:
 * its delete finds another ID tag, re-reads, finds another tail tag, and
 * returns 0, the name keeping the PUT's object */
TEST(FsioPut, UnlinkFindingItReplacedLeavesIt) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the tail tag's comparison is FSIO's";
  }
  const auto name = fmt::format("unlink-replaced-{}", getpid());
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto tail = xattr_of(head, RGW_ATTR_TAIL_TAG);
  EXPECT_EQ(0, unlink_held(name, [&] { put(name, 'b'); }));
  EXPECT_NE(tail, xattr_of(head, RGW_ATTR_TAIL_TAG)) << "the PUT kept the "
						      "tail tag";
  ASSERT_TRUE(s3_exists(name)) << "the unlink removed the PUT's object";
  buffer::list first;
  ASSERT_LE(0, data.read(head, first, 1, 0));
  EXPECT_EQ('b', first[0]);
}

/* …and an S3 change in place while it is held, a new ID tag and the same
 * tail tag:  the object it found, which it removes */
TEST(FsioPut, UnlinkFindingItsAttributesChangedRemovesIt) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the tail tag's comparison is FSIO's";
  }
  const auto name = fmt::format("unlink-attrs-changed-{}", getpid());
  put(name, 'a');
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto id = xattr_of(head, RGW_ATTR_ID_TAG);
  const auto tail = xattr_of(head, RGW_ATTR_TAIL_TAG);
  std::string id2, tail2;
  EXPECT_EQ(0, unlink_held(name, [&] {
    s3_meta(name);
    id2 = xattr_of(head, RGW_ATTR_ID_TAG);
    tail2 = xattr_of(head, RGW_ATTR_TAIL_TAG);
  }));
  EXPECT_NE(id, id2) << "the change kept the ID tag:  no conflict met";
  EXPECT_EQ(tail, tail2) << "the change moved the tail tag";
  EXPECT_FALSE(s3_exists(name)) << "the unlink left the object it found";
}

namespace {

/* a rename held at `pattern`'s injection point while `meanwhile` runs */
template <typename F>
int rename_held(const char* pattern, const std::string& from,
		const std::string& to, F&& meanwhile,
		struct rgw_file_handle* bucket = nullptr)
{
  auto* b = bucket ? bucket : bucket_fh;
  auto& conf = g_ceph_context->_conf;
  EXPECT_LT(0, conf->rgw_inject_delay_sec) << "INIT sets the delay";
  EXPECT_EQ(0, conf.set_val("rgw_inject_delay_pattern", pattern));
  conf.apply_changes(nullptr);
  int rc = 1;
  std::thread t([&] {
    rc = rgw_rename(fs, b, from.c_str(), b, to.c_str(), 0);
  });
  std::this_thread::sleep_for(std::chrono::seconds(1));
  meanwhile();
  t.join();
  EXPECT_EQ(0, conf.set_val("rgw_inject_delay_pattern", ""));
  conf.apply_changes(nullptr);
  return rc;
}

/* the rename hold on `head`, as its header records it */
std::optional<cls_rgw_fsio_handle> hold_of(const std::string& head)
{
  buffer::list bl;
  if (data.getxattr(head, "user.rgw.fsio.hdr", bl) < 0) {
    return std::nullopt;
  }
  cls_rgw_fsio_hdr hdr;
  auto it = bl.cbegin();
  decode(hdr, it);
  return hdr.rename_hold;
}

/* an FSIO reader's join of `head`, its result */
int join_rc(const std::string& head, const std::string& marker)
{
  cls_rgw_fsio_join_op op;
  op.caller = GW;
  op.seq = 1;
  op.nonce = 1;
  op.counter_seed = 10;
  op.marker = marker;
  buffer::list in, out;
  encode(op, in);
  int rval = 0;
  ObjectWriteOperation w;
  w.exec(cls::rgw::method::fsio_join, in, &out, &rval);
  return data.operate(head, &w, OPERATION_RETURNVEC);
}

/* the expirer's pass over `head` for `incarnation`, found dead:  what
 * releases a dead renamer's hold (P-3.7) */
void expire_incarnation(const std::string& head, uint64_t incarnation)
{
  cls_rgw_fsio_expire_op op;
  op.caller = cls_rgw_fsio_handle{GW.incarnation, 0};
  op.expired.add(incarnation);
  buffer::list in, out;
  encode(op, in);
  int rval = 0;
  ObjectWriteOperation w;
  w.exec(cls::rgw::method::fsio_expire, in, &out, &rval);
  ASSERT_EQ(0, data.operate(head, &w, OPERATION_RETURNVEC));
}

char first_byte(const std::string& name)
{
  buffer::list b;
  EXPECT_LE(1, data.read(head_of(name), b, 1, 0));
  return b.length() ? b[0] : '\0';
}

} // anonymous namespace

/* Q5 (inflight/fsio-rename.md P-3.4, DECISIONS 2026-12-23):  the copy
 * lands only on the destination its renamer read before its hold.  An S3
 * PUT to the destination while the rename is held after its hold:  the
 * copy fails, reported as a failure and not a lost race, and the rename
 * returns EAGAIN, the source in place, the destination the PUT's */
TEST(FsioPut, RenameFindingItsDestinationWrittenFails) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("rename-q5-from-{}", getpid());
  const auto to = fmt::format("rename-q5-to-{}", getpid());
  put(from, 'a');
  put(to, 't');
  EXPECT_EQ(-EAGAIN, rename_held("delay_rename_copy", from, to,
				 [&] { put(to, 'n'); }));
  ASSERT_TRUE(s3_exists(from)) << "the source removed";
  EXPECT_EQ('a', first_byte(from));
  EXPECT_EQ('n', first_byte(to)) << "the copy landed over the PUT";
  EXPECT_FALSE(hold_of(head_of(from))) << "the hold left";
}

/* Q4 (P-7):  the unlink requires the source the copy read.  An S3 PUT to
 * the source between the copy and the unlink:  the unlink fails, both
 * names stay, the source the PUT's and the destination the copy's */
TEST(FsioPut, RenameFindingItsSourceReplacedKeepsBoth) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("rename-q4-from-{}", getpid());
  const auto to = fmt::format("rename-q4-to-{}", getpid());
  put(from, 'a');
  EXPECT_EQ(-EAGAIN, rename_held("delay_rename_unlink", from, to,
				 [&] { put(from, 'b'); }));
  ASSERT_TRUE(s3_exists(from)) << "the unlink removed the PUT's object";
  EXPECT_EQ('b', first_byte(from));
  ASSERT_TRUE(s3_exists(to));
  EXPECT_EQ('a', first_byte(to));
  EXPECT_FALSE(hold_of(head_of(from))) << "the hold left";
}

/* P-7:  the unlink requires the hold, still its renamer's.  Released
 * between the copy and the unlink, as the expirer releases a renamer it
 * finds dead:  the unlink fails and both names stay */
TEST(FsioPut, RenameWhoseHoldWasReleasedKeepsBoth) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("rename-p7-from-{}", getpid());
  const auto to = fmt::format("rename-p7-to-{}", getpid());
  put(from, 'a');
  const auto head = head_of(from);
  ASSERT_FALSE(head.empty());
  EXPECT_EQ(-EAGAIN, rename_held("delay_rename_unlink", from, to, [&] {
    const auto h = hold_of(head);
    ASSERT_TRUE(h) << "no hold during the rename";
    expire_incarnation(head, h->incarnation);
    EXPECT_FALSE(hold_of(head)) << "the expirer left the hold";
  }));
  EXPECT_TRUE(s3_exists(from)) << "the unlink removed the source";
  EXPECT_TRUE(s3_exists(to));
}

/* design 6.3 step 2, P-5:  while the rename holds the file an FSIO open
 * gets BUSY, and an S3 attribute change is not refused;  the rename then
 * completes */
TEST(FsioPut, RenameHoldRefusesJoinsNotS3Changes) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("rename-hold-from-{}", getpid());
  const auto to = fmt::format("rename-hold-to-{}", getpid());
  put(from, 'a');
  const auto head = head_of(from);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, from);
  EXPECT_EQ(0, rename_held("delay_rename_copy", from, to, [&] {
    EXPECT_TRUE(hold_of(head)) << "no hold during the rename";
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, join_rc(head, marker));
    s3_meta(from);
  }));
  EXPECT_FALSE(s3_exists(from));
  ASSERT_TRUE(s3_exists(to));
  EXPECT_EQ('a', first_byte(to));
}

namespace {

struct version {
  std::string id;
  bool latest;
};

/* the versions of `name`, newest first, through rgw_list_versions, one
 * entry a page to cross its markers */
std::vector<version> versions_of(const std::string& name,
				 struct rgw_file_handle* bucket = nullptr)
{
  std::vector<version> v;
  std::string key_marker, vid_marker;
  bool truncated = true;
  while (truncated) {
    struct arg_t {
      std::vector<version>* v;
      std::string* km;
      std::string* vm;
      std::string name;
    } arg{&v, &key_marker, &vid_marker, name};
    const int r = rgw_list_versions(
      fs, bucket ? bucket : versioned_fh, name.c_str(), nullptr,
      key_marker.empty() ? nullptr : key_marker.c_str(),
      vid_marker.empty() ? nullptr : vid_marker.c_str(), 1,
      [](const char* n, const char* vid, bool latest, bool, uint64_t,
	 void* a) {
	auto* p = static_cast<arg_t*>(a);
	*p->km = n;
	*p->vm = vid;
	if (p->name == n) {
	  p->v->push_back(version{vid, latest});
	}
	return true;
      }, nullptr, &arg, &truncated, 0);
    EXPECT_EQ(0, r);
    if (r < 0) {
      break;
    }
  }
  return v;
}

/* a version's instance head:  <marker>__:<instance>_<name> */
std::string instance_head_of(const std::string& name, const std::string& vid)
{
  const auto suffix = "__:" + vid + "_" + name;
  for (const auto& [oid, loc] : objects()) {
    if (oid.ends_with(suffix) && oid.find('~') == std::string::npos) {
      return oid;
    }
  }
  return {};
}

/* the sibling clones of an instance head (§2.7):
 * <marker>~fsio_G<id>_<key part> */
std::set<std::string> siblings_of(const std::string& ih)
{
  const auto at = ih.find("__:");
  const auto marker = ih.substr(0, at);
  const auto key_part = ih.substr(at + 1);
  std::set<std::string> s;
  for (const auto& [oid, loc] : objects()) {
    if (oid.starts_with(marker + "~fsio_G") && oid.ends_with(key_part)) {
      s.insert(oid);
    }
  }
  return s;
}

/* an FSIO open counts the version, as a gateway's open of it would */
void count_open(const std::string& ih)
{
  cls_rgw_fsio_ocnt_op op;
  op.holder = GW;
  buffer::list in, out;
  encode(op, in);
  int rval = 0;
  ObjectWriteOperation w;
  w.exec(cls::rgw::method::fsio_ocnt_add, in, &out, &rval);
  ASSERT_EQ(0, data.operate(ih, &w, OPERATION_RETURNVEC));
}

/* two versions of `name`:  returns the older's id and the tails it
 * alone holds */
void two_versions(const std::string& name, std::string& older,
		  std::set<std::string>& tails)
{
  const auto before = all_tails();
  put(name, 'a', versioned_fh);
  tails = written_tails(before);
  put(name, 'b', versioned_fh);
  const auto v = versions_of(name);
  ASSERT_EQ(2u, v.size());
  EXPECT_TRUE(v[0].latest);
  EXPECT_FALSE(v[1].latest);
  older = v[1].id;
}

} // anonymous namespace

/* the version calls themselves:  listing in pages, removing "null" of
 * a key with none */
TEST(FsioPut, VersionCalls) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("calls-{}", getpid());
  std::string older;
  std::set<std::string> tails;
  two_versions(name, older, tails);
  EXPECT_NE("null", older);
  EXPECT_EQ(-ENOENT, rgw_unlink_version(fs, versioned_fh, "no-such-key",
					"no-such-version", 0));
}

/* a version's removal under an open count:  the instance head reset to
 * its open count, the version's content on the sibling, its tail kept
 * (§2.5) */
TEST(FsioPut, RemoveVersionUnderAReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("version-under-reader-{}", getpid());
  std::string older;
  std::set<std::string> tails;
  two_versions(name, older, tails);
  ASSERT_FALSE(tails.empty());
  const auto ih = instance_head_of(name, older);
  ASSERT_FALSE(ih.empty());
  count_open(ih);
  ASSERT_EQ(0, rgw_unlink_version(fs, versioned_fh, name.c_str(),
				  older.c_str(), 0));
  const auto gc = in_gc();
  report(ih, tails);
  const auto v = versions_of(name);
  ASSERT_EQ(1u, v.size());             // the version gone from the index
  EXPECT_NE(older, v[0].id);
  if (fsio_off) {
    EXPECT_FALSE(exists(ih));          // the gate off:  today's path
    return;
  }
  ASSERT_TRUE(exists(ih));
  buffer::list bl;
  EXPECT_EQ(-ENODATA, data.getxattr(ih, "user.rgw.idtag", bl));
  EXPECT_EQ(-ENODATA, data.getxattr(ih, "user.rgw.manifest", bl));
  EXPECT_LE(0, data.getxattr(ih, "user.rgw.fsio.ocnt", bl));
  const auto sibs = siblings_of(ih);
  ASSERT_EQ(1u, sibs.size());
  IoCtx keyed;
  keyed.dup(data);
  keyed.locator_set_key(ih);
  bl.clear();
  ASSERT_LE(0, keyed.read(*sibs.begin(), bl, 1, 0));
  EXPECT_EQ('a', bl[0]);               // the removed version's content
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc.count(t)) << t << " collected under a reader";
  }
}

/* a version rewritten in place under its open count (an admin rewrite,
 * as a lifecycle transition or a cloud restore rewrites it):  the old
 * content is deferred as a removal's is, to a sibling named in the
 * count's deferred list, and its tail is kept for the reader (§2.7, Y6;
 * design audit A13) */
TEST(FsioPut, RewriteVersionUnderAReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "needs FSIO's open count";
  }
  const auto name = fmt::format("rewrite-under-reader-{}", getpid());
  std::string older;
  std::set<std::string> tails;
  two_versions(name, older, tails);
  ASSERT_FALSE(tails.empty());
  const auto ih = instance_head_of(name, older);
  ASSERT_FALSE(ih.empty());
  count_open(ih);

  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = versioned_name;
  ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
  auto info = b->get_info();
  const rgw_obj obj(b->get_key(), rgw_obj_key(name, older));
  ASSERT_EQ(0, static_cast<rgw::sal::RadosStore*>(driver)->getRados()->
	    rewrite_obj(info, obj, &dp, null_yield));

  const auto gc = in_gc();
  report(ih, tails);
  const auto v = versions_of(name);
  ASSERT_EQ(2u, v.size());             // the version still there
  buffer::list bl;
  ASSERT_LE(0, data.getxattr(ih, "user.rgw.fsio.ocnt", bl));
  cls_rgw_fsio_ocnt ocnt;
  auto it = bl.cbegin();
  decode(ocnt, it);
  EXPECT_EQ(1u, ocnt.holders.size());
  EXPECT_FALSE(ocnt.removed);
  EXPECT_EQ(1u, ocnt.deferred.size()) << "the replaced content not deferred";
  const auto sibs = siblings_of(ih);
  EXPECT_EQ(1u, sibs.size()) << "no sibling holds the replaced content";
  if (sibs.size() == 1) {
    IoCtx keyed;
    keyed.dup(data);
    keyed.locator_set_key(ih);
    bl.clear();
    ASSERT_LE(0, keyed.read(*sibs.begin(), bl, 1, 0));
    EXPECT_EQ('a', bl[0]);             // the replaced content
  }
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc.count(t)) << t << " collected under a reader";
  }
}

/* a version's removal with no open count:  it goes, as it always has */
TEST(FsioPut, RemoveVersionWithNoReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("version-no-reader-{}", getpid());
  std::string older;
  std::set<std::string> tails;
  two_versions(name, older, tails);
  ASSERT_FALSE(tails.empty());
  const auto ih = instance_head_of(name, older);
  ASSERT_FALSE(ih.empty());
  ASSERT_EQ(0, rgw_unlink_version(fs, versioned_fh, name.c_str(),
				  older.c_str(), 0));
  const auto gc = in_gc();
  report(ih, tails);
  EXPECT_FALSE(exists(ih));
  EXPECT_TRUE(siblings_of(ih).empty());
  for (const auto& t : tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
}

namespace {

/* a noncurrent null version of `name` under a current instance:  'a'
 * written suspended, on the plain head;  'b' written enabled.  Returns
 * the plain head and the tails the null version alone holds */
void null_under_a_version(const std::string& name, std::string& head,
			  std::set<std::string>& tails,
			  std::string* current = nullptr)
{
  ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_SUSPENDED, 0));
  const auto before = all_tails();
  put(name, 'a', null_fh);
  tails = written_tails(before);
  head = head_of(name);
  ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_ENABLED, 0));
  put(name, 'b', null_fh);
  const auto v = versions_of(name, null_fh);
  ASSERT_EQ(2u, v.size());
  EXPECT_NE("null", v[0].id);
  EXPECT_EQ("null", v[1].id);
  if (current) {
    *current = v[0].id;
  }
}

/* an FSIO writer joins the current instance, from a second gateway, and
 * its first data write constructs (§4.1):  its shadow becomes the
 * header's cur_shadow */
cls_rgw_fsio_id join_writer(const std::string& head, const std::string& marker,
			    const std::string& instance)
{
  cls_rgw_fsio_join_op op;
  op.caller = GW2;
  op.seq = 1;
  op.writer = true;
  op.instance = instance;
  op.nonce = 2;
  op.counter_seed = 20;
  op.marker = marker;
  buffer::list in, out;
  encode(op, in);
  int rval = 0;
  ObjectWriteOperation w;
  w.exec(cls::rgw::method::fsio_join, in, &out, &rval);
  EXPECT_EQ(0, data2.operate(head, &w, OPERATION_RETURNVEC));
  cls_rgw_fsio_join_ret ret;
  auto it = out.cbegin();
  decode(ret, it);
  cls_rgw_fsio_construct_op cop;
  cop.caller = GW2;
  cop.seq = 2;
  cop.cs = ret.bound;
  cop.marker = marker;
  buffer::list cin, cout;
  encode(cop, cin);
  ObjectWriteOperation c;
  c.exec(cls::rgw::method::fsio_construct, cin, &cout, &rval);
  EXPECT_EQ(0, data2.operate(head, &c, OPERATION_RETURNVEC));
  cls_rgw_fsio_construct_ret cret;
  auto cit = cout.cbegin();
  decode(cret, cit);
  return cret.bound;
}

std::optional<cls_rgw_fsio_id> cur_shadow_of(const std::string& head)
{
  buffer::list bl;
  if (data.getxattr(head, "user.rgw.fsio.hdr", bl) < 0) {
    return std::nullopt;
  }
  cls_rgw_fsio_hdr hdr;
  auto it = bl.cbegin();
  decode(hdr, it);
  return hdr.cur_shadow;
}

} // anonymous namespace

/* the null version's removal under an FSIO reader:  the HEAD chunk set
 * retired with a leaf clone, its tail kept, the plain head kept as the
 * OLH (§2.5a).  A writer on the current version keeps its shadow:  the
 * null version's removal leaves the current generation, where the
 * delete would start a new one */
TEST(FsioPut, RemoveNullVersionUnderAReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("null-under-reader-{}", getpid());
  std::string head, current;
  std::set<std::string> tails;
  null_under_a_version(name, head, tails, &current);
  ASSERT_FALSE(head.empty());
  ASSERT_FALSE(tails.empty());
  const auto marker = marker_of(head, name);
  std::optional<cls_rgw_fsio_id> shadow;
  if (!fsio_off) {
    shadow = join_writer(head, marker, current);
    ASSERT_EQ(shadow, cur_shadow_of(head));
  }
  join_reader(head, marker);
  ASSERT_EQ(0, rgw_unlink_version(fs, null_fh, name.c_str(), "null", 0));
  const auto gc = in_gc();
  report(head, tails);
  const auto v = versions_of(name, null_fh);
  ASSERT_EQ(1u, v.size());             // the null version gone from the index
  EXPECT_NE("null", v[0].id);
  ASSERT_TRUE(exists(head));           // the OLH
  buffer::list bl;
  EXPECT_LE(0, data.getxattr(head, "user.rgw.olh.info", bl));
  if (fsio_off) {
    EXPECT_TRUE(leaf_clones_of(marker, name).empty());
    return;
  }
  EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.idtag", bl));
  EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.manifest", bl));
  EXPECT_LE(0, data.getxattr(head, "user.rgw.fsio.hdr", bl));
  EXPECT_EQ(shadow, cur_shadow_of(head)) << "the current generation reset";
  const auto leaves = leaf_clones_of(marker, name);
  ASSERT_EQ(1u, leaves.size());
  IoCtx keyed;
  keyed.dup(data);
  keyed.locator_set_key(head);
  bl.clear();
  ASSERT_LE(0, keyed.read(*leaves.begin(), bl, 1, 0));
  EXPECT_EQ('a', bl[0]);               // the null version's content
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc.count(t)) << t << " collected under a reader";
  }
}

/* DECISIONS 2026-12-08, (a') and (b'), W42:  a writer opens the null
 * version, which S3 then removes or replaces, before the writer's first
 * write or after it.  The version its close publishes has the attributes
 * of the one it opened, as they were when it went:  owner, mode, user
 * metadata and S3 tags, never the replacement's */
void null_gone_under_writer(bool write_first, bool replaced)
{
  auto& conf = g_ceph_context->_conf;
  const auto secs = conf.get_val<std::chrono::seconds>(
    "rgw_nfs_attr_revalidate_secs");
  /* every GETATTR reads:  the last shows what was published, not what the
   * handle has cached */
  ASSERT_EQ(0, conf.set_val("rgw_nfs_attr_revalidate_secs", "0"));
  conf.apply_changes(nullptr);
  auto restore = make_scope_guard([&] {
    (void) conf.set_val("rgw_nfs_attr_revalidate_secs",
			std::to_string(secs.count()));
    conf.apply_changes(nullptr);
  });
  const auto name = fmt::format("null-gone-writer-{}-{}-{}", write_first,
				replaced, getpid());
  ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_SUSPENDED, 0));
  rgw::sal::Attrs attrs;
  attrs[RGW_ATTR_META_PREFIX "probe"].append("kept");
  buffer::list tags;
  {
    RGWObjTags t;
    t.add_tag("colour", "blue");
    encode(t, tags);
  }
  attrs[RGW_ATTR_TAGS] = tags;
  /* the null version, on the head */
  ASSERT_NO_FATAL_FAILURE(put(name, 'a', null_fh, attrs));
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, null_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  mode_t mode = 0604;
  auto set = [&](uint32_t mask) {
    struct stat m{};
    m.st_mode = mode;
    m.st_uid = 1000;
    m.st_gid = 1001;
    return rgw_setattr(fs, fh, &m, mask, RGW_SETATTR_FLAG_NONE);
  };
  ASSERT_EQ(0, set(RGW_SETATTR_MODE | RGW_SETATTR_UID | RGW_SETATTR_GID));
  if (! replaced) {
    ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_ENABLED, 0));
  }
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, 0));
  auto write = [&] {
    struct iovec iov{const_cast<char*>("x"), 1};
    uint64_t n = 0;
    return rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE);
  };
  if (write_first) {
    ASSERT_EQ(0, write());
    mode = 0614;			// changed once its session is built
    ASSERT_EQ(0, set(RGW_SETATTR_MODE));
  }
  const auto head = head_of(name);
  if (replaced) {
    rgw::sal::Attrs other;
    other[RGW_ATTR_META_PREFIX "file-permissions"].append("0100666");
    other[RGW_ATTR_META_PREFIX "probe"].append("the replacement's");
    ASSERT_NO_FATAL_FAILURE(put(name, 'b', null_fh, other));
    ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_ENABLED, 0));
  } else {
    /* the key's only version:  its head is stripped to tracking-only, not
     * removed (design §2.2) */
    ASSERT_EQ(0, rgw_unlink_version(fs, null_fh, name.c_str(), "null", 0));
    EXPECT_TRUE(versions_of(name, null_fh).empty());
    ASSERT_TRUE(exists(head)) << "removed with the writer's FSIO state";
    {
      buffer::list bl;
      EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.olh.info", bl));
      EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.olh.idtag", bl));
      EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.idtag", bl));
      EXPECT_LE(0, data.getxattr(head, "user.rgw.fsio.hdr", bl));
    }
  }
  if (! write_first) {
    ASSERT_EQ(0, write());
  }
  auto shows = [&](const char* when) {
    struct stat s{};
    ASSERT_EQ(0, rgw_getattr(fs, fh, &s, RGW_GETATTR_FLAG_NONE)) << when;
    EXPECT_EQ(mode, s.st_mode & 07777) << when;
    EXPECT_EQ(1000u, s.st_uid) << when;
    EXPECT_EQ(1001u, s.st_gid) << when;
    EXPECT_EQ(SIZE, static_cast<size_t>(s.st_size))
      << when << ":  built from the removed content:  'x' over its 'a's";
  };
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));	// publishes
  std::string published;
  const auto v = versions_of(name, null_fh);
  ASSERT_EQ(replaced ? 2u : 1u, v.size());
  for (const auto& e : v) {
    if (e.id != "null") {
      published = e.id;
    }
  }
  ASSERT_FALSE(published.empty());
  shows("published");
  {
    const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
    auto* driver = rgw::g_rgwlib->get_driver();
    std::unique_ptr<rgw::sal::Bucket> b;
    rgw_bucket key;
    key.name = rgw::get_rgwfh(null_fh)->bucket_name();
    ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
    auto obj = b->get_object(rgw_obj_key(name, published));
    ASSERT_EQ(0, obj->get_obj_attrs(null_yield, &dp));
    auto got = obj->get_attrs();
    EXPECT_EQ("kept", got[RGW_ATTR_META_PREFIX "probe"].to_str());
    EXPECT_TRUE(tags.contents_equal(got[RGW_ATTR_TAGS])) << "the S3 tags";
  }
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(FsioPut, NullVersionRemovedUnderAWriterKeepsItsAttributes) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the session is FSIO's";
  }
  null_gone_under_writer(false, false);
}

TEST(FsioPut, NullVersionRemovedAfterAWriteKeepsItsAttributes) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the session is FSIO's";
  }
  null_gone_under_writer(true, false);
}

TEST(FsioPut, NullVersionReplacedAfterAWriteKeepsItsAttributes) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the session is FSIO's";
  }
  null_gone_under_writer(true, true);
}

/* design §2.2 (DECISIONS 2026-12-08):  the key's only version removed
 * under a reader:  the head stripped to tracking-only, holding the
 * reader's state;  the reader's close drains the retired content and the
 * head goes with the last of it */
TEST(FsioPut, LastVersionRemovedUnderAReaderStripsTheHead) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the open is FSIO's";
  }
  const auto name = fmt::format("last-under-reader-{}", getpid());
  ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_SUSPENDED, 0));
  put(name, 'a', null_fh);		// the null version, the only one
  ASSERT_EQ(0, rgw_set_versioning(fs, null_fh, RGW_VERSIONING_ENABLED, 0));
  const auto head = head_of(name);
  const auto marker = marker_of(head, name);
  struct rgw_file_handle* fh = nullptr;
  struct stat st{};
  ASSERT_EQ(0, rgw_lookup(fs, null_fh, name.c_str(), &fh, &st, 0,
			  RGW_LOOKUP_FLAG_FILE));
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDONLY, 0));
  char c = 0;
  struct iovec iov{&c, 1};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_readv(fd, &iov, 1, 0, &n, RGW_READ_FLAG_NONE));
  ASSERT_EQ(1u, n);
  ASSERT_EQ(0, rgw_unlink_version(fs, null_fh, name.c_str(), "null", 0));
  EXPECT_TRUE(versions_of(name, null_fh).empty());
  ASSERT_TRUE(exists(head)) << "removed with the reader's FSIO state";
  buffer::list bl;
  EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.olh.info", bl));
  EXPECT_EQ(-ENODATA, data.getxattr(head, "user.rgw.idtag", bl));
  EXPECT_EQ(1u, leaf_clones_of(marker, name).size()) << "the retired content";
  c = 0;
  n = 0;
  ASSERT_EQ(0, rgw_readv(fd, &iov, 1, 0, &n, RGW_READ_FLAG_NONE));
  ASSERT_EQ(1u, n);
  EXPECT_EQ('a', c) << "the reader keeps the removed content";
  ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  EXPECT_FALSE(exists(head)) << "the head outlived its last FSIO state";
  EXPECT_TRUE(leaf_clones_of(marker, name).empty());
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* the null version's removal with no FSIO open:  collected as usual,
 * the plain head kept as the OLH */
TEST(FsioPut, RemoveNullVersionWithNoReader) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto name = fmt::format("null-no-reader-{}", getpid());
  std::string head;
  std::set<std::string> tails;
  null_under_a_version(name, head, tails);
  ASSERT_FALSE(head.empty());
  ASSERT_FALSE(tails.empty());
  const auto marker = marker_of(head, name);
  ASSERT_EQ(0, rgw_unlink_version(fs, null_fh, name.c_str(), "null", 0));
  const auto gc = in_gc();
  report(head, tails);
  const auto v = versions_of(name, null_fh);
  ASSERT_EQ(1u, v.size());
  EXPECT_NE("null", v[0].id);
  ASSERT_TRUE(exists(head));
  buffer::list bl;
  EXPECT_LE(0, data.getxattr(head, "user.rgw.olh.info", bl));
  EXPECT_TRUE(leaf_clones_of(marker, name).empty());
  for (const auto& t : tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
}

namespace {

/* a hint in the FSIO state index naming `bucket`, in the last shard of the zone's log
 * pool (gc_pool's), so the check reads every shard */
void hint(const std::string& bucket, const std::string& bucket_id,
	  const std::string& name, const std::string& head, bool add,
	  cls_rgw_fsio_hint_target target = cls_rgw_fsio_hint_target::HEAD,
	  const std::string& instance = {})
{
  IoCtx log;
  ASSERT_EQ(0, cluster.ioctx_create(gc_pool.c_str(), log));
  cls_rgw_fsio_hint_op op;
  op.hint.bucket.name = bucket;
  op.hint.bucket.bucket_id = bucket_id;
  op.hint.bucket.marker = bucket_id;
  op.hint.target = target;
  op.hint.key = rgw_obj_key(name, instance);
  op.hint.incarnation = GW.incarnation;
  op.hint.handle = GW.handle;
  op.oid = head;
  buffer::list in, out;
  encode(op, in);
  ObjectWriteOperation w;
  w.exec(add ? cls::rgw::method::fsio_state_index_add :
	 cls::rgw::method::fsio_state_index_remove, in, &out, nullptr);
  ASSERT_EQ(0, log.operate(fmt::format("fsio_state_index.{:010d}", hint_shards - 1),
			   &w));
}

} // anonymous namespace

/* a hint naming the bucket blocks its deletion;  without it, the empty
 * bucket goes (§6.5) */
TEST(FsioPut, HintBlocksBucketDelete) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto bname = fmt::format("fsio-hint-{}", getpid());
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bname.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  /* one object, written and removed:  its head names the bucket's marker,
   * a new bucket's bucket_id */
  const auto name = fmt::format("hinted-{}", getpid());
  put(name, 'a', fh);
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, name);
  ASSERT_EQ(0, rgw_unlink(fs, fh, name.c_str(), RGW_UNLINK_FLAG_NONE));
  rgw_fh_rele(fs, fh, 0);

  hint(bname, marker, name, head, true);
  const int r = rgw_unlink(fs, fs->root_fh, bname.c_str(), RGW_UNLINK_FLAG_NONE);
  if (fsio_off) {
    EXPECT_EQ(0, r);                   // the gate off:  today's path
    hint(bname, marker, name, head, false);
    return;
  }
  EXPECT_EQ(-ENOTEMPTY, r);
  hint(bname, marker, name, head, false);
  EXPECT_EQ(0, rgw_unlink(fs, fs->root_fh, bname.c_str(), RGW_UNLINK_FLAG_NONE));
}

/* both purges, as radosgw-admin bucket rm --purge-objects and
 * --bypass-gc call them (rgw_bucket.cc):  a hint naming the bucket fails
 * each before it deletes anything;  without it, the purge goes (§6.5) */
TEST(FsioPut, HintBlocksPurge) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto bname = fmt::format("fsio-purge-{}", getpid());
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bname.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  const auto name = fmt::format("purged-{}", getpid());
  put(name, 'a', fh);
  rgw_fh_rele(fs, fh, 0);
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, name);

  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  auto load = [&]() {
    std::unique_ptr<rgw::sal::Bucket> b;
    rgw_bucket key;
    key.name = bname;
    EXPECT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
    return b;
  };

  hint(bname, marker, name, head, true);
  {
    auto b = load();
    ASSERT_TRUE(b);
    const int r = b->remove(&dp, true, null_yield);
    if (fsio_off) {
      EXPECT_EQ(0, r);                 // the gate off:  today's path
      hint(bname, marker, name, head, false);
      return;
    }
    EXPECT_EQ(-ENOTEMPTY, r);
  }
  EXPECT_TRUE(exists(head)) << "--purge-objects deleted before the check";
  {
    auto b = load();
    ASSERT_TRUE(b);
    EXPECT_EQ(-ENOTEMPTY, b->remove_bypass_gc(128, true, null_yield, &dp));
  }
  EXPECT_TRUE(exists(head)) << "--bypass-gc deleted before the check";

  hint(bname, marker, name, head, false);
  {
    auto b = load();
    ASSERT_TRUE(b);
    EXPECT_EQ(0, b->remove(&dp, true, null_yield));
  }
  EXPECT_FALSE(exists(head));
  std::unique_ptr<rgw::sal::Bucket> gone;
  rgw_bucket key;
  key.name = bname;
  EXPECT_EQ(-ENOENT, driver->load_bucket(&dp, key, &gone, null_yield));
}

namespace {

/* the index shard's keys naming `oid` */
size_t hints_on(const std::string& oid)
{
  IoCtx log;
  if (cluster.ioctx_create(gc_pool.c_str(), log) < 0) {
    return 0;
  }
  std::set<std::string> keys;
  bool more = false;
  log.omap_get_keys2(fmt::format("fsio_state_index.{:010d}", hint_shards - 1),
		     "", 1000, &keys, &more);
  size_t n = 0;
  for (const auto& k : keys) {
    n += k.find(oid) != std::string::npos;
  }
  return n;
}

/* --purge-fsio as remove_bucket() runs it (rgw_bucket.cc):  the FSIO
 * state, then the purge */
int purge_fsio(const std::string& bname)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = bname;
  if (int r = driver->load_bucket(&dp, key, &b, null_yield); r < 0) {
    return r;
  }
  auto* rados = static_cast<rgw::sal::RadosStore*>(driver)->getRados();
  if (int r = rados->fsio_purge(&dp, b->get_info(), null_yield); r < 0) {
    return r;
  }
  return b->remove(&dp, true, null_yield);
}

bool bucket_exists(const std::string& bname)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
  std::unique_ptr<rgw::sal::Bucket> b;
  rgw_bucket key;
  key.name = bname;
  return rgw::g_rgwlib->get_driver()->load_bucket(&dp, key, &b, null_yield) == 0;
}

} // anonymous namespace

/* --purge-fsio over a tracking-only head (a DELETE under a reader) and a
 * live head with a reader:  the leaf clone and its tail collected, the
 * tracking-only head removed, the live head stripped and then purged,
 * the hints dropped, the bucket gone (§6.5) */
TEST(FsioPut, PurgeFsio) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto bname = fmt::format("fsio-pf-{}", getpid());
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bname.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  const auto gone_name = fmt::format("gone-{}", getpid());
  const auto live_name = fmt::format("live-{}", getpid());
  auto before = all_tails();
  put(gone_name, 'a', fh);
  const auto gone_head = head_of(gone_name);
  ASSERT_FALSE(gone_head.empty());
  const auto marker = marker_of(gone_head, gone_name);
  const auto gone_tails = written_tails(before);
  before = all_tails();
  put(live_name, 'b', fh);
  const auto live_head = head_of(live_name);
  const auto live_tails = written_tails(before);
  if (fsio_off) {
    rgw_fh_rele(fs, fh, 0);
    EXPECT_EQ(0, purge_fsio(bname));   // the gate off:  the purge alone
    return;
  }
  join_reader(gone_head, marker);
  ASSERT_EQ(0, rgw_unlink(fs, fh, gone_name.c_str(), RGW_UNLINK_FLAG_NONE));
  const auto leaves = leaf_clones_of(marker, gone_name);
  ASSERT_EQ(1u, leaves.size());        // tracking-only, its tail kept
  join_reader(live_head, marker);
  hint(bname, marker, gone_name, gone_head, true);
  hint(bname, marker, live_name, live_head, true);
  rgw_fh_rele(fs, fh, 0);

  /* A5:  the strip leaves a live head's mtime as it was (§2.2, Z3) */
  {
    uint64_t size;
    struct timespec before{}, after{};
    ASSERT_EQ(0, data.stat2(live_head, &size, &before));
    const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    rgw_bucket key;
    key.name = bname;
    auto* driver = rgw::g_rgwlib->get_driver();
    ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
    ASSERT_EQ(0, static_cast<rgw::sal::RadosStore*>(driver)->getRados()->
	      fsio_purge(&dp, b->get_info(), null_yield));
    ASSERT_EQ(0, data.stat2(live_head, &size, &after));
    buffer::list bl;
    EXPECT_EQ(-ENODATA, data.getxattr(live_head, "user.rgw.fsio.hdr", bl));
    EXPECT_EQ(before.tv_sec, after.tv_sec);
    EXPECT_EQ(before.tv_nsec, after.tv_nsec);
  }

  ASSERT_EQ(0, purge_fsio(bname));
  const auto gc = in_gc();
  EXPECT_FALSE(bucket_exists(bname));
  EXPECT_FALSE(exists(gone_head)) << "the tracking-only head kept";
  EXPECT_FALSE(listed(*leaves.begin())) << "the leaf clone kept";
  EXPECT_FALSE(exists(live_head));
  for (const auto& t : gone_tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
  for (const auto& t : live_tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
  EXPECT_EQ(0u, hints_on(gone_head));
  EXPECT_EQ(0u, hints_on(live_head));
}

/* --purge-fsio over a removed version an open count holds:  its sibling
 * and tail collected, its instance head removed, the bucket gone */
TEST(FsioPut, PurgeFsioVersion) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "needs FSIO's version removal";
  }
  const auto bname = fmt::format("fsio-pfv-{}", getpid());
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bname.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  ASSERT_EQ(0, rgw_set_versioning(fs, fh, RGW_VERSIONING_ENABLED, 0));
  const auto name = fmt::format("pv-{}", getpid());
  const auto before = all_tails();
  put(name, 'a', fh);
  const auto tails = written_tails(before);
  put(name, 'b', fh);
  const auto v = versions_of(name, fh);
  ASSERT_EQ(2u, v.size());
  const auto older = v[1].id;
  const auto ih = instance_head_of(name, older);
  ASSERT_FALSE(ih.empty());
  count_open(ih);
  ASSERT_EQ(0, rgw_unlink_version(fs, fh, name.c_str(), older.c_str(), 0));
  const auto sibs = siblings_of(ih);
  ASSERT_EQ(1u, sibs.size());          // the version's content kept
  const auto marker = ih.substr(0, ih.find("__:"));
  hint(bname, marker, name, ih, true, cls_rgw_fsio_hint_target::INSTANCE_HEAD,
       older);
  rgw_fh_rele(fs, fh, 0);

  ASSERT_EQ(0, purge_fsio(bname));
  const auto gc = in_gc();
  EXPECT_FALSE(bucket_exists(bname));
  EXPECT_FALSE(exists(ih)) << "the instance head kept";
  EXPECT_FALSE(listed(*sibs.begin())) << "the sibling kept";
  for (const auto& t : tails) {
    EXPECT_TRUE(!exists(t) || gc.count(t)) << t << " not collected";
  }
  EXPECT_EQ(0u, hints_on(ih));
}

/* --purge-fsio over a tail-keeping write's leaf clone (§3.6, Y2;  A26):
 * a copy onto itself under a reader, made as RGW's head write makes it,
 * leaves a leaf clone whose record names no manifest;  the strip
 * collects the clone and never the tail the live object still uses */
TEST(FsioPut, PurgeFsioKeepsAReusedTail) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "needs FSIO's supersede";
  }
  const auto bname = fmt::format("fsio-pfk-{}", getpid());
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bname.c_str(), &st,
			 RGW_SETATTR_MODE, &fh, RGW_MKDIR_FLAG_NONE));
  const auto name = fmt::format("kept-{}", getpid());
  const auto before = all_tails();
  put(name, 'a', fh);
  rgw_fh_rele(fs, fh, 0);
  const auto head = head_of(name);
  ASSERT_FALSE(head.empty());
  const auto marker = marker_of(head, name);
  const auto tails = written_tails(before);
  ASSERT_FALSE(tails.empty());
  join_reader(head, marker);
  hint(bname, marker, name, head, true);

  /* a copy onto itself:  the supersede with keep_tail, then the head's
   * data and RGW's attributes written back after the replacement (§3,
   * the ordering rule), the manifest unchanged */
  {
    buffer::list body;
    ASSERT_LE(0, data.read(head, body, 0, 0));
    std::map<std::string, buffer::list> attrs;
    ASSERT_EQ(0, data.getxattrs(head, attrs));
    ObjectWriteOperation op;
    cls_rgw_fsio_replace_op call;
    call.mode = static_cast<uint8_t>(cls_rgw_fsio::replace_mode::SUPERSEDE);
    call.r = cls_rgw_fsio_id{0x4a26, 7};
    call.keep_attr_prefixes = {"user.rgw.olh."};
    call.marker = marker;
    call.keep_tail = true;
    buffer::list out;
    int rval = 0;
    cls_rgw_fsio_replace_head(op, call, &out, &rval);
    op.write_full(body);
    for (auto& [k, v] : attrs) {
      if (!k.starts_with("user.rgw.fsio.")) {
	op.setxattr(k.c_str(), v);
      }
    }
    ASSERT_EQ(0, data.operate(head, &op, OPERATION_RETURNVEC));
  }
  const auto leaves = leaf_clones_of(marker, name);
  ASSERT_EQ(1u, leaves.size());

  /* the strip alone:  the clone collected, the reused tail untouched */
  {
    const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_put test: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    rgw_bucket key;
    key.name = bname;
    auto* driver = rgw::g_rgwlib->get_driver();
    ASSERT_EQ(0, driver->load_bucket(&dp, key, &b, null_yield));
    ASSERT_EQ(0, static_cast<rgw::sal::RadosStore*>(driver)->getRados()->
	      fsio_purge(&dp, b->get_info(), null_yield));
  }
  const auto gc = in_gc();
  EXPECT_FALSE(listed(*leaves.begin())) << "the leaf clone kept";
  for (const auto& t : tails) {
    EXPECT_TRUE(exists(t) && !gc.count(t)) << t << " collected under the "
					     "live object";
  }
  buffer::list idtag;
  EXPECT_LE(0, data.getxattr(head, "user.rgw.idtag", idtag))
    << "the live head removed";
  EXPECT_EQ(0u, hints_on(head));

  ASSERT_EQ(0, purge_fsio(bname));
  EXPECT_FALSE(bucket_exists(bname));
}

/* whatever INIT did, undone, though it failed partway */
namespace {

/* `name`'s current version in the versioned bucket */
struct current_t {
  bool found = false;
  std::string id;
  bool delete_marker = false;
};
current_t latest_of(const std::string& name)
{
  current_t c;
  struct arg_t {
    current_t* c;
    std::string name;
  } arg{&c, name};
  bool truncated = false;
  EXPECT_EQ(0, rgw_list_versions(
    fs, versioned_fh, name.c_str(), nullptr, nullptr, nullptr, 1000,
    [](const char* n, const char* vid, bool latest, bool dm, uint64_t,
       void* a) {
      auto* p = static_cast<arg_t*>(a);
      if (p->name == n && latest) {
	*p->c = current_t{true, vid, dm};
      }
      return true;
    }, nullptr, &arg, &truncated, 0));
  return c;
}

/* the first byte of `name`'s current version */
char current_byte(const std::string& name)
{
  const auto c = latest_of(name);
  EXPECT_TRUE(c.found && !c.delete_marker) << name << " has no current version";
  buffer::list b;
  EXPECT_LE(1, data.read(instance_head_of(name, c.id), b, 1, 0));
  return b.length() ? b[0] : '\0';
}

} // anonymous namespace

/* 3b:  a versioned rename makes a version at the destination with the
 * source's content and a delete marker at the source (Q2), keeping the
 * shown mtime (E-1) */
TEST(FsioPut, VersionedRenameMovesTheCurrentVersion) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("vrename-from-{}", getpid());
  const auto to = fmt::format("vrename-to-{}", getpid());
  put(from, 'a', versioned_fh);
  struct rgw_file_handle* fh = nullptr;
  struct stat before{};
  ASSERT_EQ(0, rgw_lookup(fs, versioned_fh, from.c_str(), &fh, &before, 0,
			  RGW_LOOKUP_FLAG_FILE));
  ASSERT_EQ(0, rgw_getattr(fs, fh, &before, RGW_GETATTR_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  ASSERT_EQ(0, rgw_rename(fs, versioned_fh, from.c_str(), versioned_fh,
			  to.c_str(), 0));
  const auto src = latest_of(from);
  EXPECT_TRUE(src.found && src.delete_marker) << "no delete marker at the source";
  EXPECT_EQ('a', current_byte(to));
  struct stat after{};
  ASSERT_EQ(0, rgw_lookup(fs, versioned_fh, to.c_str(), &fh, &after, 0,
			  RGW_LOOKUP_FLAG_FILE));
  ASSERT_EQ(0, rgw_getattr(fs, fh, &after, RGW_GETATTR_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  auto ns = [](const struct timespec& t) {
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  };
  EXPECT_EQ(ns(before.st_mtim), ns(after.st_mtim)) << "E-1:  the mtime moved";
}

/* V-4:  the copy links its version only over the destination's current
 * version as read before the hold.  A version PUT to the destination
 * meanwhile:  EAGAIN, the source current, the destination the PUT's, and
 * no version of the copy's left behind */
TEST(FsioPut, VersionedRenameFindingItsDestinationWrittenFails) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("vrename-q5-from-{}", getpid());
  const auto to = fmt::format("vrename-q5-to-{}", getpid());
  put(from, 'a', versioned_fh);
  put(to, 't', versioned_fh);
  EXPECT_EQ(-EAGAIN, rename_held("delay_rename_copy", from, to,
				 [&] { put(to, 'n', versioned_fh); },
				 versioned_fh));
  EXPECT_EQ('a', current_byte(from));
  EXPECT_EQ('n', current_byte(to)) << "the copy linked over the PUT";
  EXPECT_EQ(2u, versions_of(to).size()) << "the copy's version left behind";
  EXPECT_FALSE(hold_of(head_of(from))) << "the hold left";
}

/* V-3:  the delete marker requires the version the copy read still
 * current.  A version PUT to the source between the copy and the unlink:
 * EAGAIN, both names current, the source the PUT's */
TEST(FsioPut, VersionedRenameFindingItsSourceReplacedKeepsBoth) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("vrename-q4-from-{}", getpid());
  const auto to = fmt::format("vrename-q4-to-{}", getpid());
  put(from, 'a', versioned_fh);
  EXPECT_EQ(-EAGAIN, rename_held("delay_rename_unlink", from, to,
				 [&] { put(from, 'b', versioned_fh); },
				 versioned_fh));
  EXPECT_EQ('b', current_byte(from)) << "a delete marker over the PUT";
  EXPECT_EQ('a', current_byte(to));
  EXPECT_FALSE(hold_of(head_of(from))) << "the hold left";
}

/* V-3:  the delete marker requires the OLH head's hold, still its
 * renamer's.  Released between the copy and the unlink, as the expirer
 * releases a renamer it finds dead:  EAGAIN, the source still current */
TEST(FsioPut, VersionedRenameWhoseHoldWasReleasedKeepsBoth) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  if (fsio_off) {
    GTEST_SKIP() << "the rename's steps are FSIO's";
  }
  const auto from = fmt::format("vrename-p7-from-{}", getpid());
  const auto to = fmt::format("vrename-p7-to-{}", getpid());
  put(from, 'a', versioned_fh);
  const auto head = head_of(from);
  ASSERT_FALSE(head.empty());
  EXPECT_EQ(-EAGAIN, rename_held("delay_rename_unlink", from, to, [&] {
    const auto h = hold_of(head);
    ASSERT_TRUE(h) << "no hold during the rename";
    expire_incarnation(head, h->incarnation);
    EXPECT_FALSE(hold_of(head)) << "the expirer left the hold";
  }, versioned_fh));
  EXPECT_EQ('a', current_byte(from)) << "the unlink made a delete marker";
  EXPECT_EQ('a', current_byte(to));
}

TEST(FsioPut, SHUTDOWN) {
  for (auto* fh : {null_fh, versioned_fh, bucket_fh}) {
    if (fh) {
      rgw_fh_rele(fs, fh, 0);
    }
  }
  if (fs) {
    rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
  }
  if (lrgw) {
    librgw_shutdown(lrgw);
  }
}

int main(int argc, char* argv[])
{
  auto args = argv_to_vec(argc, argv);
  env_to_vec(args);
  if (auto v = getenv("AWS_ACCESS_KEY_ID")) {
    access_key = v;
  }
  if (auto v = getenv("AWS_SECRET_ACCESS_KEY")) {
    secret_key = v;
  }
  std::string val;
  for (auto i = args.begin(); i != args.end();) {
    if (ceph_argparse_flag(args, i, "--fsio-off", static_cast<char*>(nullptr))) {
      fsio_off = true;
    } else if (ceph_argparse_witharg(args, i, &val, "--data-pool", static_cast<char*>(nullptr))) {
      data_pool = val;
    } else if (ceph_argparse_witharg(args, i, &val, "--gc-pool", static_cast<char*>(nullptr))) {
      gc_pool = val;
    } else if (ceph_argparse_witharg(args, i, &val, "--gc-ns", static_cast<char*>(nullptr))) {
      gc_ns = val;
    } else if (ceph_argparse_witharg(args, i, &val, "--gc-shards", static_cast<char*>(nullptr))) {
      gc_shards = std::stoi(val);
    } else if (ceph_argparse_witharg(args, i, &val, "--hint-shards", static_cast<char*>(nullptr))) {
      hint_shards = std::stoi(val);
    } else if (ceph_argparse_witharg(args, i, &val, "--uid", static_cast<char*>(nullptr))) {
      uid = val;
    } else {
      ++i;
    }
  }
  if (access_key.empty() || secret_key.empty()) {
    std::cout << argv[0] << " no AWS credentials, exiting" << std::endl;
    return EPERM;
  }
  /* after gtest takes its own flags out of argv, which shortens it */
  ::testing::InitGoogleTest(&argc, argv);
  saved_args.argc = argc;
  saved_args.argv = argv;
  return RUN_ALL_TESTS();
}
