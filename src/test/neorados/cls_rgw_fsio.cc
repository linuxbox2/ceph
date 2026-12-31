// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/* FSIO's head methods on an OSD (FSIO_RADOS_DESIGN.md §2.2, §2.7, §8):
 * the records each writes and removes, its reply, and the clone it
 * makes;  the transitions themselves are unittest_cls_rgw_fsio's.  And
 * the FSIO state index on a index shard (§2.7):  the key each is stored
 * under, listing in pages and by filter, removal.  And the shadow's size
 * hint and truncate (§3.3):  their replies and the stored record. */

#include <coroutine>
#include <cstdlib>
#include <string>

#include <boost/container/flat_set.hpp>
#include <boost/system/errc.hpp>
#include <fmt/format.h>

#include "common/error_code.h"
#include "include/neorados/RADOS.hpp"
#include "neorados/cls/rgw_fsio.h"
#include "test/neorados/common_tests.h"
#include "gtest/gtest.h"

namespace sys = boost::system;
namespace f = neorados::cls::rgw_fsio;
using neorados::ReadOp;
using neorados::WriteOp;

namespace {

using namespace std::literals;

/* the test's key, key.<test name>:  on FSIO_TEST_POOL the tests share
 * one pool;  set by FsioTest for each test */
std::string oid;
/* an index shard, the test's own likewise */
std::string shard;
/* the test's gateway:  its own RADOS client, an incarnation being the
 * op's origin (§3, Z28);  set by FsioTest for each test */
cls_rgw_fsio_handle GW1;
const std::string MARKER = "zone.4125.1";

/* an RGW head:  <marker>_<key>, with its ID tag and manifest */
std::string head_of(std::string_view oid)
{
  return fmt::format("{}_{}", MARKER, oid);
}

WriteOp make_head(bool data = true)
{
  WriteOp op;
  op.create(true);
  if (data) {
    op.write_full(to_buffer_list("data"));
  }
  return std::move(op
                   .setxattr("user.rgw.idtag", to_buffer_list("t0"))
                   .setxattr("user.rgw.manifest", to_buffer_list("C0")));
}

cls_rgw_fsio_join_op join_op(uint64_t seq, bool writer,
                             std::string marker = MARKER)
{
  cls_rgw_fsio_join_op op;
  op.caller = GW1;
  op.seq = seq;
  op.writer = writer;
  op.nonce = 1;
  op.counter_seed = 10;
  op.marker = std::move(marker);
  return op;
}

/* §4.1:  a writer's first data write, on the chunk set its join bound */
cls_rgw_fsio_construct_op construct_op(uint64_t seq, const cls_rgw_fsio_id& cs,
                                       std::string marker = MARKER)
{
  cls_rgw_fsio_construct_op op;
  op.caller = GW1;
  op.seq = seq;
  op.cs = cs;
  op.marker = std::move(marker);
  return op;
}

const std::string HDR = "user.rgw.fsio.hdr";
std::string M1;                      // GW1's FSIO-open record

class FsioTest : public NeoRadosTestBase {
  const char* test_pool() const {
    return use_test_pool ? std::getenv("FSIO_TEST_POOL") : nullptr;
  }
  /* FSIO_TEST_POOL:  an existing pool to run on, kept;  else the
   * test's own, as NeoRadosTest makes */
  boost::asio::awaitable<uint64_t> create_pool() override {
    if (needs_omap && test_pool() && !co_await supports_omap(test_pool())) {
      use_test_pool = false;
    }
    if (const char* p = test_pool()) {
      co_return co_await rados().lookup_pool(p, boost::asio::use_awaitable);
    }
    co_return co_await ::create_pool(rados(), pool_name(),
				     boost::asio::use_awaitable);
  }
  boost::asio::awaitable<void> clean_pool() override {
    if (!test_pool()) {
      co_await rados().delete_pool(pool().get_pool(),
				   boost::asio::use_awaitable);
    }
  }

  boost::asio::awaitable<bool> supports_omap(std::string name) {
    // Workaround for https://gcc.gnu.org/bugzilla/show_bug.cgi?id=110913
    std::vector<std::string> get = {
      fmt::format(
	R"({{"prefix": "osd pool get", "pool": "{}", "var": "supports_omap", "format": "json"}})",
	name)
    };
    ceph::buffer::list out;
    co_await rados().mon_command(std::move(get), {}, nullptr, &out,
				 boost::asio::use_awaitable);
    co_return out.to_str().find(R"("supports_omap":true)") !=
      std::string::npos;
  }
  bool use_test_pool = true;

protected:
  bool needs_omap = false;

  boost::asio::awaitable<void> CoSetUp() override {
    oid = fmt::format(
      "key.{}", ::testing::UnitTest::GetInstance()->current_test_info()->name());
    shard = "fsio_state_index." + oid;
    co_await NeoRadosTestBase::CoSetUp();
    GW1 = cls_rgw_fsio_handle{rados().instance_id(), 1};
    M1 = fmt::format("user.rgw.fsio.m.{:016x}", GW1.incarnation);
    co_return;
  }
};

} // anonymous namespace

CORO_TEST_F(NeoRadosClsRgwFsio, AbsentHeadIsEnoent, FsioTest) {
  co_await expect_error_code(
    execute(head_of(oid), WriteOp{}.exec(f::join(join_op(1, false)))),
    sys::errc::no_such_file_or_directory);
  co_return;
}

CORO_TEST_F(NeoRadosClsRgwFsio, ReaderJoinAndLeave, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, false), &jret)));
  EXPECT_FALSE(jret.construct);
  EXPECT_FALSE(jret.already_applied);
  ceph::buffer::list v;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &v));
  EXPECT_GT(v.length(), 0u);
  v.clear();
  co_await execute(head, ReadOp{}.get_xattr(M1, &v));
  EXPECT_GT(v.length(), 0u);

  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 2;
  lop.cs = jret.bound;
  cls_rgw_fsio_leave_ret lret;
  co_await execute(head, WriteOp{}.exec(f::leave(lop, &lret)));
  EXPECT_FALSE(lret.already_applied);
  /* its last state on the head:  its record and the header go */
  v.clear();
  co_await expect_error_code(execute(head, ReadOp{}.get_xattr(M1, &v)),
                             sys::errc::no_message_available);
  co_await expect_error_code(execute(head, ReadOp{}.get_xattr(HDR, &v)),
                             sys::errc::no_message_available);
  co_return;
}

CORO_TEST_F(NeoRadosClsRgwFsio, ResendIsAlreadyApplied, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret first, again;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, false), &first)));
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, false), &again)));
  EXPECT_FALSE(first.already_applied);
  EXPECT_TRUE(again.already_applied);
  co_return;
}

CORO_TEST_F(NeoRadosClsRgwFsio, WriterJoinClonesTheHead, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, true), &jret)));
  EXPECT_FALSE(jret.construct);             // §4.1:  at the first data write
  cls_rgw_fsio_construct_ret cret;
  co_await execute(head, WriteOp{}.exec(
                     f::construct(construct_op(2, jret.bound), &cret)));
  EXPECT_TRUE(cret.construct);
  if (!cret.construct) {
    co_return;
  }
  jret.bound = cret.bound;
  /* §2.7, E2:  <marker>~fsio_d<id>_<key part>, after every head:  the
   * head holds data, an inline head segment, so its clone is that
   * segment's data chunk */
  const auto clone = fmt::format("{}~fsio_d{}_{}", MARKER, jret.bound.to_str(),
                                 oid);
  auto ioc = pool();
  ioc.set_key(head);
  ceph::buffer::list v;
  co_await execute(clone, ReadOp{}.get_xattr("user.rgw.fsio.pm", &v), ioc);
  EXPECT_EQ("C0", v.to_str());              // the head's manifest
  v.clear();
  co_await execute(clone, ReadOp{}.read(0, 0, &v), ioc);
  EXPECT_EQ("data", v.to_str());
  v.clear();
  co_await expect_error_code(                // FSIO's records not carried
    execute(clone, ReadOp{}.get_xattr(HDR, &v), ioc),
    sys::errc::no_message_available);
  co_return;
}

/* §2.7:  a head holding no data (a multipart object's, or one an FSIO
 * publish wrote) is cloned as the shadow's shadow head, role 'a',
 * with the pseudo-manifest and no data */
CORO_TEST_F(NeoRadosClsRgwFsio, WriterJoinClonesAnAttributesOnlyHead, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head(false));
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, true), &jret)));
  EXPECT_FALSE(jret.construct);             // §4.1:  at the first data write
  cls_rgw_fsio_construct_ret cret;
  co_await execute(head, WriteOp{}.exec(
                     f::construct(construct_op(2, jret.bound), &cret)));
  EXPECT_TRUE(cret.construct);
  if (!cret.construct) {
    co_return;
  }
  jret.bound = cret.bound;
  const auto clone = fmt::format("{}~fsio_a{}_{}", MARKER, jret.bound.to_str(),
                                 oid);
  auto ioc = pool();
  ioc.set_key(head);
  ceph::buffer::list v;
  co_await execute(clone, ReadOp{}.get_xattr("user.rgw.fsio.pm", &v), ioc);
  EXPECT_EQ("C0", v.to_str());
  v.clear();
  co_await execute(clone, ReadOp{}.read(0, 0, &v), ioc);
  EXPECT_EQ(0u, v.length());
  co_return;
}

CORO_TEST_F(NeoRadosClsRgwFsio, WrongMarkerIsEinval, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, true), &jret)));
  ceph::buffer::list before;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &before));
  /* §4.1:  the head's clone is fsio_construct's, which names it by the
   * marker */
  co_await expect_error_code(
    execute(head, WriteOp{}.exec(
              f::construct(construct_op(2, jret.bound, "other.1.1")))),
    sys::errc::invalid_argument);
  /* the op failed whole:  nothing written */
  ceph::buffer::list v;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &v));
  EXPECT_TRUE(v.contents_equal(before));
  co_return;
}

namespace {

/* index shards and incarnations are omap, in the bucket's index pool and the
 * control pool, never a data pool:  FSIO_TEST_POOL if it supports omap, else
 * a replicated pool of the test's own */
class FsioOmapTest : public FsioTest {
public:
  FsioOmapTest() { needs_omap = true; }
};

rgw_bucket bucket_named(const std::string& name)
{
  rgw_bucket b;
  b.name = name;
  b.marker = MARKER;
  b.bucket_id = MARKER;
  return b;
}

cls_rgw_fsio_hint_op hint_op(uint64_t incarnation, uint64_t handle,
                             const std::string& bucket,
                             const std::string& name)
{
  cls_rgw_fsio_hint_op op;
  op.hint.kind = cls_rgw_fsio_hint_kind::OPEN;
  op.hint.target = cls_rgw_fsio_hint_target::HEAD;
  op.hint.bucket = bucket_named(bucket);
  op.hint.key = rgw_obj_key(name);
  op.hint.incarnation = incarnation;
  op.hint.handle = handle;
  op.oid = head_of(name);
  return op;
}

} // anonymous namespace

/* the key the class builds:  {incarnation:016x}_{handle:016x}_{kind}_
 * {target oid}[_{r}] */
CORO_TEST_F(NeoRadosClsRgwFsioHint, OpenHintKey, FsioOmapTest) {
  auto presence = hint_op(0xa1, 2, "b1", "k1");
  auto publish = hint_op(0xa1, 2, "b1", "k1");
  publish.hint.kind = cls_rgw_fsio_hint_kind::PUBLISH;
  publish.hint.r = cls_rgw_fsio_id{5, 6};
  co_await execute(shard, WriteOp{}.exec(f::state_index_add(presence)));
  co_await execute(shard, WriteOp{}.exec(f::state_index_add(publish)));
  boost::container::flat_set<std::string> keys;
  bool truncated = true;
  co_await execute(shard, ReadOp{}.get_omap_keys(std::nullopt, 100, &keys,
                                                 &truncated));
  EXPECT_FALSE(truncated);
  const auto lead = fmt::format("{:016x}_{:016x}_", 0xa1, 2);
  EXPECT_EQ((boost::container::flat_set<std::string>{
              lead + "1_" + head_of("k1"),
              lead + "2_" + head_of("k1") + "_" +
                cls_rgw_fsio_id{5, 6}.to_str()}),
            keys);
  co_return;
}

/* the record comes back whole;  pages follow the marker;  a removal, and
 * a removal of an absent hint, succeed */
CORO_TEST_F(NeoRadosClsRgwFsioHint, OpenHintAddListRemove, FsioOmapTest) {
  for (uint64_t h = 1; h <= 3; ++h) {
    co_await execute(shard, WriteOp{}.exec(
                       f::state_index_add(hint_op(0xa1, h, "b1", "k1"))));
  }
  std::vector<cls_rgw_fsio_hint> all;
  cls_rgw_fsio_hint_list_op lop;
  lop.max = 2;
  for (;;) {
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    all.insert(all.end(), ret.hints.begin(), ret.hints.end());
    if (!ret.truncated) {
      break;
    }
    EXPECT_EQ(2u, ret.hints.size());
    lop.marker = ret.marker;
  }
  EXPECT_EQ(3u, all.size());
  if (all.size() != 3u) {
    co_return;
  }
  for (uint64_t h = 1; h <= 3; ++h) {
    const auto& x = all[h - 1];
    EXPECT_EQ(h, x.handle);
    EXPECT_EQ(0xa1u, x.incarnation);
    EXPECT_EQ(cls_rgw_fsio_hint_kind::OPEN, x.kind);
    EXPECT_EQ(cls_rgw_fsio_hint_target::HEAD, x.target);
    EXPECT_EQ(bucket_named("b1"), x.bucket);
    EXPECT_EQ(rgw_obj_key("k1"), x.key);
    EXPECT_FALSE(x.r);
  }
  co_await execute(shard, WriteOp{}.exec(
                     f::state_index_remove(hint_op(0xa1, 2, "b1", "k1"))));
  co_await execute(shard, WriteOp{}.exec(
                     f::state_index_remove(hint_op(0xa1, 2, "b1", "k1"))));
  cls_rgw_fsio_hint_list_ret ret;
  co_await execute(shard, ReadOp{}.exec(
                     f::state_index_list(cls_rgw_fsio_hint_list_op{}, &ret)));
  EXPECT_EQ(2u, ret.hints.size());
  if (ret.hints.size() != 2u) {
    co_return;
  }
  EXPECT_EQ(1u, ret.hints[0].handle);
  EXPECT_EQ(3u, ret.hints[1].handle);
  co_return;
}

/* by incarnation:  only its hints, the others' keys not read;  by
 * bucket:  only the hints naming it */
CORO_TEST_F(NeoRadosClsRgwFsioHint, OpenHintListFilters, FsioOmapTest) {
  co_await execute(shard, WriteOp{}.exec(
                     f::state_index_add(hint_op(0xa1, 1, "b1", "k1"))));
  co_await execute(shard, WriteOp{}.exec(
                     f::state_index_add(hint_op(0xa2, 1, "b2", "k2"))));
  co_await execute(shard, WriteOp{}.exec(
                     f::state_index_add(hint_op(0xa3, 1, "b1", "k3"))));
  {
    cls_rgw_fsio_hint_list_op lop;
    lop.incarnation = 0xa2;
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    EXPECT_EQ(1u, ret.hints.size());
    if (ret.hints.size() != 1u) {
      co_return;
    }
    EXPECT_EQ(0xa2u, ret.hints[0].incarnation);
    EXPECT_FALSE(ret.truncated);
  }
  {
    cls_rgw_fsio_hint_list_op lop;
    lop.bucket = bucket_named("b1");
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    EXPECT_EQ(2u, ret.hints.size());
    if (ret.hints.size() != 2u) {
      co_return;
    }
    EXPECT_EQ(0xa1u, ret.hints[0].incarnation);
    EXPECT_EQ(0xa3u, ret.hints[1].incarnation);
  }
  {
    cls_rgw_fsio_hint_list_op lop;
    lop.bucket = bucket_named("b3");
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    EXPECT_TRUE(ret.hints.empty());
    EXPECT_FALSE(ret.truncated);
  }
  co_return;
}

/* §4.3, 8j:  an uncompleted-publish hint is keyed by its head and
 * shadow;  its own listing returns it alone, an incarnation's never, a
 * bucket's with the rest */
CORO_TEST_F(NeoRadosClsRgwFsioHint, OpenHintListUncompleted, FsioOmapTest) {
  co_await execute(shard, WriteOp{}.exec(
                     f::state_index_add(hint_op(0xa1, 1, "b1", "k1"))));
  auto u = hint_op(0xa1, 1, "b1", "k2");
  u.hint.kind = cls_rgw_fsio_hint_kind::UNCOMPLETED_PUBLISH;
  u.hint.r = cls_rgw_fsio_id{9, 7};
  co_await execute(shard, WriteOp{}.exec(f::state_index_add(u)));
  {
    cls_rgw_fsio_hint_list_op lop;
    lop.uncompleted = true;
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    EXPECT_EQ(1u, ret.hints.size());
    if (ret.hints.size() != 1u) {
      co_return;
    }
    EXPECT_EQ(cls_rgw_fsio_hint_kind::UNCOMPLETED_PUBLISH, ret.hints[0].kind);
    EXPECT_EQ(std::optional(cls_rgw_fsio_id{9, 7}), ret.hints[0].r);
  }
  {
    cls_rgw_fsio_hint_list_op lop;
    lop.incarnation = 0xa1;
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    EXPECT_EQ(1u, ret.hints.size());
  }
  {
    cls_rgw_fsio_hint_list_op lop;
    lop.bucket = bucket_named("b1");
    cls_rgw_fsio_hint_list_ret ret;
    co_await execute(shard, ReadOp{}.exec(f::state_index_list(lop, &ret)));
    EXPECT_EQ(2u, ret.hints.size());
  }
  co_return;
}

/* §3.3, A1:  through the OSD, a truncate is a sequenced call:  applied
 * once, its resend returning already applied and storing nothing new */
CORO_TEST_F(NeoRadosClsRgwFsio, TruncateIsSequenced, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, true), &jret)));
  EXPECT_FALSE(jret.construct);             // §4.1:  at the first data write
  cls_rgw_fsio_construct_ret cret;
  co_await execute(head, WriteOp{}.exec(
                     f::construct(construct_op(2, jret.bound), &cret)));
  EXPECT_TRUE(cret.construct);
  if (!cret.construct) {
    co_return;
  }
  jret.bound = cret.bound;
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = jret.bound;
  rop.runs = {{0, 0}};
  co_await execute(head, WriteOp{}.exec(f::ready(rop)));

  cls_rgw_fsio_truncate_op top;
  top.caller = GW1;
  top.seq = 3;                   // a counted call, after the construct's 2
  top.cs = jret.bound;
  top.size = 40;
  cls_rgw_fsio_truncate_ret tret;
  co_await execute(head, WriteOp{}.exec(f::truncate(top, &tret)));
  EXPECT_FALSE(tret.already_applied);
  ceph::buffer::list before;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &before));
  /* resent, it changes nothing (A1) */
  co_await execute(head, WriteOp{}.exec(f::truncate(top, &tret)));
  EXPECT_TRUE(tret.already_applied);
  ceph::buffer::list after;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &after));
  EXPECT_TRUE(before.contents_equal(after));
  co_return;
}

/* A2, A3 (§2.2):  fsio_ready and fsio_publish_release are idempotent by
 * their effect:  a repeat finding the state reached succeeds and stores
 * nothing new */
CORO_TEST_F(NeoRadosClsRgwFsio, ReadyAndReleaseRepeat, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, true), &jret)));
  EXPECT_FALSE(jret.construct);             // §4.1:  at the first data write
  cls_rgw_fsio_construct_ret cret;
  co_await execute(head, WriteOp{}.exec(
                     f::construct(construct_op(2, jret.bound), &cret)));
  EXPECT_TRUE(cret.construct);
  if (!cret.construct) {
    co_return;
  }
  jret.bound = cret.bound;
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = jret.bound;
  rop.runs = {{0, 0}};
  co_await execute(head, WriteOp{}.exec(f::ready(rop)));
  co_await execute(head, WriteOp{}.exec(f::ready(rop)));   // a repeat:  0

  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 3;
  lop.cs = jret.bound;
  lop.writer = true;
  cls_rgw_fsio_leave_ret lret;
  co_await execute(head, WriteOp{}.exec(f::leave(lop, &lret)));
  EXPECT_TRUE(lret.publishing);
  cls_rgw_fsio_cs_op cop;
  cop.caller = GW1;
  cop.cs = jret.bound;
  co_await execute(head, WriteOp{}.exec(f::publish_release(cop)));
  co_await execute(head, WriteOp{}.exec(f::publish_release(cop)));   // 0

  ceph::buffer::list v;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &v));
  cls_rgw_fsio_hdr hdr;
  auto it = v.cbegin();
  decode(hdr, it);
  const auto* e = hdr.find(jret.bound);
  EXPECT_TRUE(e);
  if (!e) {
    co_return;
  }
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, e->state);
  EXPECT_FALSE(e->publishing);
  co_return;
}

/* the change value (2026-12-22, N-7):  fsio_ready of a shadow built from
 * the head fails while the head's time is not the one the constructor
 * took, the head having moved by an S3 change in place;  ready with the
 * head's time */
CORO_TEST_F(NeoRadosClsRgwFsio, ReadyRefusesAMovedHead, FsioTest) {
  const auto head = head_of(oid);
  co_await execute(head, make_head());
  cls_rgw_fsio_join_ret jret;
  co_await execute(head, WriteOp{}.exec(f::join(join_op(1, true), &jret)));
  cls_rgw_fsio_construct_ret cret;
  co_await execute(head, WriteOp{}.exec(
                     f::construct(construct_op(2, jret.bound), &cret)));
  EXPECT_TRUE(cret.construct);
  if (!cret.construct) {
    co_return;
  }
  uint64_t head_size = 0;
  ceph::real_time now_t;
  co_await execute(head, ReadOp{}.stat(&head_size, &now_t));
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = cret.bound;
  rop.runs = {{0, 0}};
  rop.mtime = now_t - std::chrono::seconds(1);   // took before a move
  int refused = 0;
  try {
    co_await execute(head, WriteOp{}.exec(f::ready(rop)));
  } catch (const sys::system_error& e) {
    refused = e.code().value();
  }
  EXPECT_EQ(CLS_RGW_ERR_FSIO_MTIME, refused);
  rop.mtime = now_t;
  co_await execute(head, WriteOp{}.exec(f::ready(rop)));
  ceph::buffer::list v;
  co_await execute(head, ReadOp{}.get_xattr(HDR, &v));
  cls_rgw_fsio_hdr hdr;
  auto it = v.cbegin();
  decode(hdr, it);
  const auto* e = hdr.find(cret.bound);
  EXPECT_TRUE(e && e->state == cls_rgw_fsio_cs_state::READY);
  co_return;
}

/* R6 (§4.2):  a key of fsio.incarnations, as a gateway adds it, through a
 * window's life:  stored under its incarnation and generation;  a change
 * that fails leaves it, and other keys, alone;  removed with its window */
/* the recovery core 2.2, 2.3:  the record on a shadow head, through
 * the OSD:  an update, a truncate's two steps, and an absent clone */
CORO_TEST_F(NeoRadosClsRgwFsio, RecordOnTheAttributeClone, FsioTest) {
  using R = cls_rgw_fsio_record_ret;
  co_await expect_error_code(
    execute(oid, WriteOp{}.exec(f::record(cls_rgw_fsio_record_op{}))),
    sys::errc::no_such_file_or_directory);
  co_await execute(oid, WriteOp{}.create(false));
  cls_rgw_fsio_record_op op;
  op.size = 4096;
  op.mtime = ceph::real_time(std::chrono::seconds(10));
  R ret;
  co_await execute(oid, WriteOp{}.exec(f::record(op, &ret)));
  EXPECT_EQ(R::DONE, ret.result);
  EXPECT_EQ(4096u, ret.record.size);
  op.size = 0;
  co_await execute(oid, WriteOp{}.exec(f::trunc_begin(op, &ret)));
  EXPECT_EQ(R::DONE, ret.result);
  EXPECT_TRUE(ret.record.intent);
  op.size = 8192;
  co_await execute(oid, WriteOp{}.exec(f::record(op, &ret)));
  EXPECT_EQ(R::INTENT, ret.result);
  EXPECT_EQ(4096u, ret.record.size);
  op.n = 1;
  co_await execute(oid, WriteOp{}.exec(f::trunc_done(op, &ret)));
  EXPECT_EQ(0u, ret.record.size);
  EXPECT_EQ(1u, ret.record.tc);
  co_await execute(oid, WriteOp{}.exec(f::trunc_done(op, &ret)));
  EXPECT_EQ(1u, ret.record.tc) << "finished twice";
  op.n = 2;
  {
    /* ESTALE, whatever the category the OSD's reply carries it in */
    int got = 0;
    try {
      co_await execute(oid, WriteOp{}.exec(f::trunc_done(op)));
    } catch (const sys::system_error& e) {
      got = e.code().value();
    }
    EXPECT_EQ(ESTALE, got);
  }
  /* the record, read back */
  ceph::buffer::list bl;
  co_await execute(oid, ReadOp{}.get_xattr("user.rgw.fsio.rec", &bl));
  cls_rgw_fsio_record stored;
  auto it = bl.cbegin();
  decode(stored, it);
  EXPECT_EQ(ret.record, stored);
  co_return;
}

/* §3.7:  a finalize fences the shadow head, then clones it, its record
 * with it:  an update after the fence would be lost, so each is refused
 * and changes nothing */
CORO_TEST_F(NeoRadosClsRgwFsio, FencedShadowHeadTakesNoRecord, FsioTest) {
  auto stored = [&]() -> boost::asio::awaitable<cls_rgw_fsio_record> {
    ceph::buffer::list bl;
    co_await execute(oid, ReadOp{}.get_xattr("user.rgw.fsio.rec", &bl));
    cls_rgw_fsio_record r;
    auto it = bl.cbegin();
    decode(r, it);
    co_return r;
  };
  co_await execute(oid, WriteOp{}.create(false));
  cls_rgw_fsio_record_op op;
  op.size = 4096;
  op.mtime = ceph::real_time(std::chrono::seconds(10));
  co_await execute(oid, WriteOp{}.exec(f::record(op)));
  op.size = 1024;
  co_await execute(oid, WriteOp{}.exec(f::trunc_begin(op)));
  const auto before = co_await stored();
  EXPECT_EQ(4096u, before.size);
  EXPECT_TRUE(before.intent);
  /* a truncate is under way, so that fsio_trunc_done would finish it */
  co_await execute(oid, WriteOp{}.setxattr("user.rgw.fsio.fence",
					   to_buffer_list("data")));
  op.size = 8192;
  op.n = 1;
  auto refused = [&](WriteOp&& w) -> boost::asio::awaitable<int> {
    try {
      co_await execute(oid, std::move(w));
    } catch (const sys::system_error& e) {
      co_return e.code().value();
    }
    co_return 0;
  };
  EXPECT_EQ(ECANCELED, co_await refused(WriteOp{}.exec(f::record(op))));
  EXPECT_EQ(ECANCELED, co_await refused(WriteOp{}.exec(f::trunc_begin(op))));
  EXPECT_EQ(ECANCELED, co_await refused(WriteOp{}.exec(f::trunc_done(op))));
  EXPECT_EQ(before, co_await stored());
  co_return;
}

/* [P10]:  a cut makes the object if it is not there, empties it but never
 * removes it, and keeps its number;  that truncate again, or an older one,
 * changes nothing, though data has been written since */
CORO_TEST_F(NeoRadosClsRgwFsio, CutKeepsItsNumber, FsioTest) {
  auto size = [&]() -> boost::asio::awaitable<uint64_t> {
    uint64_t s = 0;
    co_await execute(oid, ReadOp{}.stat(&s, nullptr));
    co_return s;
  };
  co_await execute(oid, WriteOp{}.exec(f::cut(cls_rgw_fsio_cut_op{1, 100})));
  EXPECT_EQ(100u, co_await size()) << "made, and extended";
  co_await execute(oid, WriteOp{}.exec(f::cut(cls_rgw_fsio_cut_op{2, 0})));
  EXPECT_EQ(0u, co_await size()) << "emptied, not removed";
  co_await execute(oid, WriteOp{}.write_full(to_buffer_list("written since")));
  co_await execute(oid, WriteOp{}.exec(f::cut(cls_rgw_fsio_cut_op{2, 0})));
  co_await execute(oid, WriteOp{}.exec(f::cut(cls_rgw_fsio_cut_op{1, 0})));
  EXPECT_EQ(13u, co_await size()) << "a truncate again, or an older one, cut";
  co_await execute(oid, WriteOp{}.exec(f::cut(cls_rgw_fsio_cut_op{3, 5})));
  EXPECT_EQ(5u, co_await size());
  co_return;
}

/* recovery core step 2:  an incarnation's id is the sequence's next
 * number, kept in the object's omap header and started at the first add's
 * seed;  a number whose key is there already is passed over, and 0 is
 * never one */
CORO_TEST_F(NeoRadosClsRgwFsioOmap, IncarnationAddTakesTheSequence, FsioOmapTest) {
  auto add = [&](uint64_t seed, uint64_t client)
    -> boost::asio::awaitable<uint64_t> {
    cls_rgw_fsio_inc_add_op op;
    op.rec.node = "node1";
    op.rec.client = client;
    op.seed = seed;
    cls_rgw_fsio_inc_add_ret ret;
    co_await execute(oid, WriteOp{}.exec(f::inc_add(op, &ret)));
    co_return ret.incarnation;
  };
  auto key = [&](uint64_t inc) -> boost::asio::awaitable<
      std::optional<cls_rgw_fsio_incarnation>> {
    const auto name = cls_rgw_fsio_incarnation_key(inc);
    boost::container::flat_map<std::string, ceph::buffer::list> vals;
    co_await execute(oid, ReadOp{}.get_omap_vals_by_keys({name}, &vals));
    if (!vals.contains(name)) {
      co_return std::nullopt;
    }
    cls_rgw_fsio_incarnation k;
    auto it = vals[name].cbegin();
    decode(k, it);
    co_return k;
  };
  const uint64_t first = co_await add(0x500, 41);
  EXPECT_EQ(0x500u, first) << "the seed starts the sequence";
  const auto k = co_await key(first);
  EXPECT_TRUE(k && k->client == 41 && k->node == "node1");
  EXPECT_EQ(0x501u, co_await add(0x9000, 42)) << "the seed only starts it";
  /* a key from before the sequence, at its next number */
  boost::container::flat_map<std::string, ceph::buffer::list> kv;
  encode(cls_rgw_fsio_incarnation{{}, "old"}, kv[cls_rgw_fsio_incarnation_key(0x502)]);
  co_await execute(oid, WriteOp{}.set_omap(kv));
  EXPECT_EQ(0x503u, co_await add(0, 43)) << "a key there already passed over";
  const auto old = co_await key(0x502);
  EXPECT_TRUE(old && old->node == "old") << "and left as it was";
  co_return;
}

CORO_TEST_F(NeoRadosClsRgwFsioOmap, IncarnationAddNeverZero, FsioOmapTest) {
  cls_rgw_fsio_inc_add_op op;
  op.seed = 0;
  cls_rgw_fsio_inc_add_ret ret;
  co_await execute(oid, WriteOp{}.exec(f::inc_add(op, &ret)));
  EXPECT_EQ(1u, ret.incarnation);
  co_return;
}

CORO_TEST_F(NeoRadosClsRgwFsioOmap, IncarnationKey, FsioOmapTest) {
  const uint64_t dead = 0x1234, peer = 0x99;
  const std::string name = "0000000000001234_00000000";
  EXPECT_EQ(name, cls_rgw_fsio_incarnation_key(dead));
  EXPECT_EQ("0000000000001234_00000002", cls_rgw_fsio_incarnation_key(dead, 2));
  auto read = [&]() -> boost::asio::awaitable<
      std::optional<cls_rgw_fsio_incarnation>> {
    boost::container::flat_map<std::string, ceph::buffer::list> vals;
    co_await execute(oid, ReadOp{}.get_omap_vals_by_keys({name, "other"},
                                                         &vals));
    EXPECT_TRUE(vals.contains("other"));
    if (!vals.contains(name)) {
      co_return std::nullopt;
    }
    cls_rgw_fsio_incarnation k;
    auto it = vals[name].cbegin();
    decode(k, it);
    co_return k;
  };
  boost::container::flat_map<std::string, ceph::buffer::list> kv;
  encode(cls_rgw_fsio_incarnation{{}, "node1"}, kv[name]);
  kv["other"] = to_buffer_list("x");
  co_await execute(oid, WriteOp{}.create(false).set_omap(kv));

  cls_rgw_fsio_inc_op op;
  op.incarnation = dead;
  op.actor = peer;
  cls_rgw_fsio_inc_ret ret;
  /* it rearms with no window:  a peer's end or window decided before that
   * changes nothing */
  co_await execute(oid, WriteOp{}.exec(f::inc_rearm(op, &ret)));
  EXPECT_EQ(1u, ret.rearms);
  EXPECT_FALSE(ret.declared_by);
  const auto rearmed = co_await read();
  EXPECT_TRUE(rearmed && !rearmed->window && !rearmed->declared_by);
  co_await expect_error_code(execute(oid, WriteOp{}.exec(f::inc_end(op))),
                             sys::errc::operation_canceled);
  co_await expect_error_code(execute(oid, WriteOp{}.exec(f::inc_open(op))),
                             sys::errc::operation_canceled);
  EXPECT_TRUE(rearmed == co_await read());

  /* its window opened, which declares it dead (R-13, 2026-12-29):  a rearm
   * after is told so, and the window stays */
  op.rearms = 1;
  co_await execute(oid, WriteOp{}.exec(f::inc_open(op, &ret)));
  EXPECT_EQ(1u, ret.window_ver);
  auto k = co_await read();
  EXPECT_TRUE(k && k->window && k->declared_by);
  if (!k || !k->window || !k->declared_by) {
    co_return;
  }
  EXPECT_EQ("node1", k->node);
  EXPECT_EQ(cls_rgw_fsio_window_state::OPEN, k->window->state);
  EXPECT_EQ(peer, k->window->runner);
  EXPECT_EQ(peer, k->declared_by->writer);
  co_await execute(oid, WriteOp{}.exec(f::inc_rearm(op, &ret)));
  EXPECT_EQ(2u, ret.rearms);
  EXPECT_TRUE(ret.declared_by && ret.declared_by->writer == peer);
  k = co_await read();
  EXPECT_TRUE(k && k->window) << "its clients' window gone";
  if (!k || !k->window) {
    co_return;
  }

  op.rearms = 2;
  op.window_ver = k->window_ver;
  co_await execute(oid, WriteOp{}.exec(f::inc_adopt(op, &ret)));
  op.window_ver = ret.window_ver;
  co_await execute(oid, WriteOp{}.exec(f::inc_end(op, &ret)));
  EXPECT_TRUE(ret.declared_by && ret.declared_by->writer == peer);
  int r = 0;
  try {
    co_await execute(oid, WriteOp{}.exec(f::inc_succeed(op)));
  } catch (const sys::system_error& e) {
    r = ceph::from_error_code(e.code());
  }
  EXPECT_EQ(-ESTALE, r);
  op.window_ver = ret.window_ver;
  co_await execute(oid, WriteOp{}.exec(f::inc_remove(op, &ret)));
  EXPECT_TRUE(ret.key_removed);
  EXPECT_FALSE(co_await read());
  co_await expect_error_code(execute(oid, WriteOp{}.exec(f::inc_open(op))),
                             sys::errc::no_such_file_or_directory);
  co_return;
}
