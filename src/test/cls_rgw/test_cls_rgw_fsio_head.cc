// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* fsio_replace_head on an OSD, in librados compound ops built as RGW's
 * head writes are (FSIO_RADOS_DESIGN.md §3):  the leaf clone, the
 * recreated head, the ordering rule, the publish. */

#include <cstdlib>

#include <fmt/format.h>

#include "cls/rgw/cls_rgw_client.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "cls/rgw/cls_rgw_fsio.h"
#include "gtest/gtest.h"
#include "include/rados/librados.hpp"
#include "test/librados/test_cxx.h"

namespace fsio = cls_rgw_fsio;
using namespace librados;

namespace {

/* two gateways, each its own RADOS client:  an incarnation is the op's
 * origin (§3, Z28);  set once the clients connect */
cls_rgw_fsio_handle GW1, GW2;
const std::string MARKER = "zone.4125.1";
const std::string HDR = "user.rgw.fsio.hdr";

class FsioHead : public ::testing::Test {
protected:
  static Rados rados, rados2;
  static std::string pool;
  static bool own_pool;
  IoCtx ioctx, ioctx2;
  static uint64_t next;

  static void SetUpTestSuite() {
    /* FSIO_TEST_POOL:  an existing pool to run on, kept;  else one of
     * the test's own */
    if (const char* p = std::getenv("FSIO_TEST_POOL")) {
      pool = p;
      ASSERT_EQ("", connect_cluster_pp(rados));
    } else {
      pool = get_temp_pool_name();
      ASSERT_EQ("", create_one_pool_pp(pool, rados));
      own_pool = true;
    }
    ASSERT_EQ("", connect_cluster_pp(rados2));
    GW1 = cls_rgw_fsio_handle{rados.get_instance_id(), 1};
    GW2 = cls_rgw_fsio_handle{rados2.get_instance_id(), 1};
  }
  static void TearDownTestSuite() {
    rados2.shutdown();
    if (own_pool) {
      ASSERT_EQ(0, destroy_one_pool_pp(pool, rados));
    } else {
      rados.shutdown();
    }
  }
  void SetUp() override {
    ASSERT_EQ(0, rados.ioctx_create(pool.c_str(), ioctx));
    ASSERT_EQ(0, rados2.ioctx_create(pool.c_str(), ioctx2));
  }

  /* a fresh RGW head:  <marker>_<key>, data, ID tag and manifest */
  std::string make_head(std::string& key) {
    key = fmt::format("key{}", next++);
    const auto head = MARKER + "_" + key;
    ObjectWriteOperation op;
    op.create(true);
    buffer::list d, t, m, l;
    d.append("old");
    t.append("t0");
    m.append("C0");
    l.append("l0");
    op.write_full(d);
    op.setxattr("user.rgw.idtag", t);
    op.setxattr("user.rgw.manifest", m);
    op.setxattr("user.rgw.tail_tag", l);	// RGW's write sets one
    EXPECT_EQ(0, ioctx.operate(head, &op));
    return head;
  }

  /* sent from `io`, GW1's client unless given */
  template <typename Method, typename In, typename Ret>
  int call(const std::string& oid, const Method& method, const In& in,
	   Ret* ret, IoCtx* io = nullptr) {
    ObjectWriteOperation op;
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    op.exec(method, inbl, &out, &rval);
    int r = (io ? *io : ioctx).operate(oid, &op, OPERATION_RETURNVEC);
    if (r == 0 && ret) {
      auto it = out.cbegin();
      decode(*ret, it);
    }
    return r;
  }

  cls_rgw_fsio_join_ret join(const std::string& head, uint64_t seq,
			     bool writer, cls_rgw_fsio_handle caller = GW1,
			     const std::string& instance = {}) {
    cls_rgw_fsio_join_op op;
    op.caller = caller;
    op.seq = seq;
    op.writer = writer;
    op.instance = instance;
    op.nonce = 1;
    op.counter_seed = 10;
    op.marker = MARKER;
    cls_rgw_fsio_join_ret ret;
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_join, op, &ret,
		      caller == GW2 ? &ioctx2 : nullptr));
    /* §4.1:  a writer bound to no shadow constructs at its first data
     * write, sequence number seq + 1;  the reply as the join's was */
    const auto st = static_cast<cls_rgw_fsio_cs_state>(ret.state);
    if (writer && st != cls_rgw_fsio_cs_state::CONSTRUCTING &&
	st != cls_rgw_fsio_cs_state::READY &&
	st != cls_rgw_fsio_cs_state::PUBLISHING) {
      const auto c = construct(head, seq + 1, ret.bound, caller);
      ret.bound = c.bound;
      ret.construct = c.construct;
      ret.state = c.state;
      ret.others = c.others;
      ret.trunc_epoch = c.trunc_epoch;
      ret.size_hint = c.size_hint;
      ret.mtime_hint = c.mtime_hint;
      ret.last_run = c.last_run;
    }
    return ret;
  }

  /* §4.1:  fsio_construct on the chunk set a writer is bound to */
  cls_rgw_fsio_construct_ret construct(const std::string& head, uint64_t seq,
				       const cls_rgw_fsio_id& cs,
				       cls_rgw_fsio_handle caller = GW1) {
    cls_rgw_fsio_construct_op op;
    op.caller = caller;
    op.seq = seq;
    op.cs = cs;
    op.marker = MARKER;
    cls_rgw_fsio_construct_ret ret;
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_construct, op, &ret,
		      caller == GW2 ? &ioctx2 : nullptr));
    return ret;
  }

  cls_rgw_fsio_replace_op replace(fsio::replace_mode mode, uint64_t r) {
    cls_rgw_fsio_replace_op op;
    op.mode = static_cast<uint8_t>(mode);
    op.r = cls_rgw_fsio_id{r, 7};
    op.keep_attr_prefixes = {"user.rgw.olh."};
    op.marker = MARKER;
    return op;
  }

  std::string read(const std::string& oid, const IoCtx& io) {
    buffer::list bl;
    EXPECT_LE(0, const_cast<IoCtx&>(io).read(oid, bl, 0, 0));
    return bl.to_str();
  }
  int getxattr(const std::string& oid, const std::string& name,
	       std::string* v = nullptr) {
    buffer::list bl;
    int r = ioctx.getxattr(oid, name.c_str(), bl);
    if (r >= 0 && v) {
      *v = bl.to_str();
    }
    return r;
  }
  /* a clone's io context:  the head's name as its locator */
  IoCtx keyed(const std::string& head) {
    IoCtx io;
    io.dup(ioctx);
    io.locator_set_key(head);
    return io;
  }
  /* GW1's write open on head, its shadow readied and its last leave
   * made:  the shadow publishing */
  cls_rgw_fsio_id write_and_close(const std::string& head) {
    const auto j = join(head, 11, true);	// constructs as 12
    EXPECT_TRUE(j.construct);
    cls_rgw_fsio_runs_op rop;
    rop.caller = GW1;
    rop.cs = j.bound;
    rop.runs = {{0, 0}};
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		      static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
    cls_rgw_fsio_leave_op lop;
    lop.caller = GW1;
    lop.seq = 13;
    lop.cs = j.bound;
    lop.writer = true;
    cls_rgw_fsio_leave_ret lret;
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret));
    EXPECT_TRUE(lret.publishing);
    return j.bound;
  }
  /* the publish in the head write's op, RGW's writes after it */
  int publish(const std::string& head, const cls_rgw_fsio_id& s, uint64_t r,
	      cls_rgw_fsio_replace_ret& ret,
	      std::optional<std::string> expected = std::nullopt) {
    ObjectWriteOperation op;
    buffer::list out, t, m;
    int rval = 0;
    auto in = replace(fsio::replace_mode::PUBLISH, r);
    in.caller = GW1;
    in.shadow = s;
    if (expected) {
      in.expected_tags.emplace().append(*expected);
    }
    cls_rgw_fsio_replace_head(op, in, &out, &rval);
    t.append("t1");
    m.append("S");
    op.setxattr("user.rgw.idtag", t);
    op.setxattr("user.rgw.manifest", m);
    int rc = ioctx.operate(head, &op, OPERATION_RETURNVEC);
    if (rc == 0) {
      auto it = out.cbegin();
      decode(ret, it);
    }
    return rc;
  }
  std::string leaf(const std::string& key, uint64_t r) {
    return fmt::format("{}~fsio_G{}_{}", MARKER,
		       cls_rgw_fsio_id{r, 7}.to_str(), key);
  }
};
Rados FsioHead::rados;
Rados FsioHead::rados2;
std::string FsioHead::pool;
bool FsioHead::own_pool = false;
uint64_t FsioHead::next = 0;

} // anonymous namespace

/* an overwrite with a reader open:  the leaf clone keeps the old
 * content for the reader, the head takes the new, its FSIO state kept */
TEST_F(FsioHead, SupersedeWithReaderKeepsTheOldContent)
{
  std::string key;
  const auto head = make_head(key);
  join(head, 1, false);
  ObjectWriteOperation op;
  buffer::list out, d, t, m;
  int rval = 0;
  cls_rgw_fsio_replace_head(op, replace(fsio::replace_mode::SUPERSEDE, 1000),
			    &out, &rval);
  d.append("new");
  t.append("t1");
  m.append("C1");
  op.write_full(d);
  op.setxattr("user.rgw.idtag", t);
  op.setxattr("user.rgw.manifest", m);
  ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  cls_rgw_fsio_replace_ret ret;
  auto it = out.cbegin();
  decode(ret, it);
  EXPECT_TRUE(ret.keep_tail);
  EXPECT_EQ("new", read(head, ioctx));
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
  EXPECT_EQ("t1", v);
  EXPECT_LE(0, getxattr(head, HDR));
  auto io = keyed(head);
  EXPECT_EQ("old", read(leaf(key, 1000), io));
  buffer::list g;
  EXPECT_LE(0, io.getxattr(leaf(key, 1000), "user.rgw.fsio.gen", g));
}

/* E5:  the leaf clone's record names the head's tail tag when it has one
 * (a copy's), else its ID tag:  RGW collects the tail under it */
TEST_F(FsioHead, CloneRecordsTheTailTag)
{
  std::string key;
  const auto head = make_head(key);
  {
    ObjectWriteOperation op;
    buffer::list tt, rc;
    tt.append("tail0");
    rc.append("tags");
    op.setxattr("user.rgw.tail_tag", tt);
    op.setxattr("refcount", rc);     // a head a copy or dedup referenced
    ASSERT_EQ(0, ioctx.operate(head, &op));
  }
  join(head, 1, false);
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  auto in = replace(fsio::replace_mode::DELETE, 1002);
  in.expected_id_tag = "t0";
  cls_rgw_fsio_replace_head(op, in, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  auto io = keyed(head);
  buffer::list g;
  ASSERT_LE(0, io.getxattr(leaf(key, 1002), "user.rgw.fsio.gen", g));
  cls_rgw_fsio_gen rec;
  auto it = g.cbegin();
  decode(rec, it);
  EXPECT_EQ("tail0", rec.gc_tag);
  EXPECT_EQ("C0", rec.manifest.to_str());
  /* A7, A8:  the clone drops the head's manifest (its record carries it)
   * and cls_refcount's tags (X16) */
  buffer::list m;
  EXPECT_EQ(-ENODATA, io.getxattr(leaf(key, 1002), "user.rgw.manifest", m));
  EXPECT_EQ(-ENODATA, io.getxattr(leaf(key, 1002), "refcount", m));
}

/* §3.6, Y2:  a tail-keeping supersede (an append, a copy onto itself):
 * the leaf clone's record names no manifest, so its drain collects the
 * clone and never the tail the live object reuses */
TEST_F(FsioHead, KeepTailSupersedeRecordsNoManifest)
{
  std::string key;
  const auto head = make_head(key);
  join(head, 1, false);
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  auto in = replace(fsio::replace_mode::SUPERSEDE, 1003);
  in.keep_tail = true;
  cls_rgw_fsio_replace_head(op, in, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  auto io = keyed(head);
  buffer::list g;
  ASSERT_LE(0, io.getxattr(leaf(key, 1003), "user.rgw.fsio.gen", g));
  cls_rgw_fsio_gen rec;
  auto it = g.cbegin();
  decode(rec, it);
  EXPECT_EQ(0u, rec.manifest.length());
  EXPECT_EQ("l0", rec.gc_tag) << "the tail tag, as CloneRecordsTheTailTag";
}

/* a DELETE with a reader open:  a tracking-only head, no ID tag or
 * manifest, its FSIO state kept (§2.2) */
TEST_F(FsioHead, DeleteWithReaderLeavesTrackingOnly)
{
  std::string key;
  const auto head = make_head(key);
  join(head, 1, false);
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  auto in = replace(fsio::replace_mode::DELETE, 1001);
  in.expected_id_tag = "t0";
  cls_rgw_fsio_replace_head(op, in, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.idtag"));
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.manifest"));
  EXPECT_LE(0, getxattr(head, HDR));
}

/* Z7:  a DELETE that read another ID tag than the head's changes nothing
 * and returns ERR_FSIO_CONFLICT, for its caller to re-read */
TEST_F(FsioHead, DeleteWithStaleIdTagConflicts)
{
  std::string key;
  const auto head = make_head(key);
  join(head, 1, false);
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  auto in = replace(fsio::replace_mode::DELETE, 1006);
  in.expected_id_tag = "stale";
  cls_rgw_fsio_replace_head(op, in, &out, &rval);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    ioctx.operate(head, &op, OPERATION_RETURNVEC));
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
  EXPECT_EQ("t0", v);                  // the head as it was
  EXPECT_EQ("old", read(head, ioctx));
}

namespace {
/* a version's instance head:  <marker>__:<instance>_<key> */
std::string instance_of(const std::string& key)
{
  return MARKER + "__:i1_" + key;
}
}

/* §2.5:  a version held by an open count is cloned to its sibling, its
 * instance head reset to the open count alone, its tail kept */
TEST_F(FsioHead, RemoveCountedVersionKeepsItsTail)
{
  std::string key;
  make_head(key);                      // for its key;  the instance next
  const auto ih = instance_of(key);
  {
    ObjectWriteOperation op;
    buffer::list d, t, m, tt;
    op.create(true);
    d.append("v1");
    t.append("i0");
    m.append("C0");
    tt.append("tail0");
    op.write_full(d);
    op.setxattr("user.rgw.idtag", t);
    op.setxattr("user.rgw.manifest", m);
    op.setxattr("user.rgw.tail_tag", tt);
    ASSERT_EQ(0, ioctx.operate(ih, &op));
  }
  cls_rgw_fsio_ocnt_op add;
  add.holder = GW1;
  ASSERT_EQ(0, call(ih, cls::rgw::method::fsio_ocnt_add, add,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  cls_rgw_fsio_remove_version_op rv;
  rv.r = cls_rgw_fsio_id{1007, 7};
  rv.marker = MARKER;
  cls_rgw_fsio_remove_version(op, rv, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(ih, &op, OPERATION_RETURNVEC));
  cls_rgw_fsio_remove_version_ret ret;
  auto it = out.cbegin();
  decode(ret, it);
  EXPECT_TRUE(ret.keep_tail);
  /* the instance head reset:  its open count alone */
  EXPECT_EQ(-ENODATA, getxattr(ih, "user.rgw.idtag"));
  EXPECT_EQ(-ENODATA, getxattr(ih, "user.rgw.manifest"));
  EXPECT_LE(0, getxattr(ih, "user.rgw.fsio.ocnt"));
  EXPECT_EQ("", read(ih, ioctx));
  /* its content on the sibling, after the bucket's heads (§2.7) */
  const auto sib = fmt::format("{}~fsio_G{}_{}", MARKER,
			       cls_rgw_fsio_id{1007, 7}.to_str(),
			       ih.substr(MARKER.size() + 1));
  auto io = keyed(ih);
  EXPECT_EQ("v1", read(sib, io));
  /* E5:  its record, and the open count's, name the tail tag */
  buffer::list g;
  ASSERT_LE(0, io.getxattr(sib, "user.rgw.fsio.gen", g));
  cls_rgw_fsio_gen rec;
  auto git = g.cbegin();
  decode(rec, git);
  EXPECT_EQ("tail0", rec.gc_tag);
  buffer::list o;
  ASSERT_LE(0, ioctx.getxattr(ih, "user.rgw.fsio.ocnt", o));
  cls_rgw_fsio_ocnt oc;
  auto oit = o.cbegin();
  decode(oc, oit);
  ASSERT_EQ(1u, oc.deferred.size());
  EXPECT_EQ("tail0", oc.deferred[0].gc_tag);
  EXPECT_EQ(-ENODATA, getxattr(ih, "user.rgw.tail_tag"));
}

/* stage 3 (§4.2 step 3a):  a version a publish displaces, rewritten in
 * place by a lifecycle transition or an admin rewrite, keeps the
 * publish's displacement tag, with an open count and without one:  RGW's
 * head write splits FSIO's records out of what it writes */
TEST_F(FsioHead, RewriteKeepsTheDisplacementTag)
{
  for (const bool counted : {false, true}) {
    std::string key;
    make_head(key);
    const auto ih = instance_of(key);
    {
      ObjectWriteOperation op;
      buffer::list d, t, m, tt, k;
      op.create(true);
      d.append("v1");
      t.append("i0");
      m.append("C0");
      tt.append("tail0");
      k.append("k7");
      op.write_full(d);
      op.setxattr("user.rgw.idtag", t);
      op.setxattr("user.rgw.manifest", m);
      op.setxattr("user.rgw.tail_tag", tt);
      op.setxattr("user.rgw.fsio.displaced_by", k);
      ASSERT_EQ(0, ioctx.operate(ih, &op));
    }
    if (counted) {
      cls_rgw_fsio_ocnt_op add;
      add.holder = GW1;
      ASSERT_EQ(0, call(ih, cls::rgw::method::fsio_ocnt_add, add,
			static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
    }
    ObjectWriteOperation op;
    buffer::list out, d2, t2, m2;
    int rval = 0;
    auto in = replace(fsio::replace_mode::SUPERSEDE, counted ? 1015 : 1014);
    cls_rgw_fsio_replace_head(op, in, &out, &rval);
    d2.append("v2");
    t2.append("i1");
    m2.append("C1");
    op.write_full(d2);
    op.setxattr("user.rgw.idtag", t2);
    op.setxattr("user.rgw.manifest", m2);
    ASSERT_EQ(0, ioctx.operate(ih, &op, OPERATION_RETURNVEC));
    std::string v;
    ASSERT_LE(0, getxattr(ih, "user.rgw.idtag", &v));
    EXPECT_EQ("i1", v) << "counted " << counted;
    ASSERT_LE(0, getxattr(ih, "user.rgw.fsio.displaced_by", &v))
      << "the tag lost, counted " << counted;
    EXPECT_EQ("k7", v);
  }
}

/* §2.5, Y6 (A13):  a version rewritten in place under its open count,
 * as a lifecycle transition or an admin rewrite writes it:  the head
 * write's supersede clones it to the sibling and defers it in the count,
 * which the recreated instance head keeps;  RGW's write then lands */
TEST_F(FsioHead, RewriteCountedVersionKeepsItsTail)
{
  std::string key;
  make_head(key);                      // for its key;  the instance next
  const auto ih = instance_of(key);
  {
    ObjectWriteOperation op;
    buffer::list d, t, m, tt;
    op.create(true);
    d.append("v1");
    t.append("i0");
    m.append("C0");
    tt.append("tail0");
    op.write_full(d);
    op.setxattr("user.rgw.idtag", t);
    op.setxattr("user.rgw.manifest", m);
    op.setxattr("user.rgw.tail_tag", tt);
    ASSERT_EQ(0, ioctx.operate(ih, &op));
  }
  cls_rgw_fsio_ocnt_op add;
  add.holder = GW1;
  ASSERT_EQ(0, call(ih, cls::rgw::method::fsio_ocnt_add, add,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  ObjectWriteOperation op;
  buffer::list out, d2, t2, m2;
  int rval = 0;
  auto in = replace(fsio::replace_mode::SUPERSEDE, 1013);
  cls_rgw_fsio_replace_head(op, in, &out, &rval);
  d2.append("v2");
  t2.append("i1");
  m2.append("C1");
  op.write_full(d2);
  op.setxattr("user.rgw.idtag", t2);
  op.setxattr("user.rgw.manifest", m2);
  ASSERT_EQ(0, ioctx.operate(ih, &op, OPERATION_RETURNVEC));
  cls_rgw_fsio_replace_ret ret;
  auto it = out.cbegin();
  decode(ret, it);
  EXPECT_TRUE(ret.keep_tail);
  /* the version rewritten:  RGW's write stands, the count kept */
  std::string v;
  ASSERT_LE(0, getxattr(ih, "user.rgw.idtag", &v));
  EXPECT_EQ("i1", v);
  EXPECT_EQ("v2", read(ih, ioctx));
  /* the old content on the sibling, deferred in the count */
  const auto sib = fmt::format("{}~fsio_G{}_{}", MARKER,
			       cls_rgw_fsio_id{1013, 7}.to_str(),
			       ih.substr(MARKER.size() + 1));
  auto io = keyed(ih);
  EXPECT_EQ("v1", read(sib, io));
  buffer::list o;
  ASSERT_LE(0, ioctx.getxattr(ih, "user.rgw.fsio.ocnt", o));
  cls_rgw_fsio_ocnt oc;
  auto oit = o.cbegin();
  decode(oc, oit);
  EXPECT_EQ(1u, oc.holders.size());
  EXPECT_FALSE(oc.removed);
  ASSERT_EQ(1u, oc.deferred.size());
  EXPECT_EQ("tail0", oc.deferred[0].gc_tag);
  EXPECT_EQ("C0", oc.deferred[0].manifest.to_str());
}

/* §2.5:  a version no open count holds goes, as it always has */
TEST_F(FsioHead, RemoveUncountedVersionRemovesIt)
{
  std::string key;
  make_head(key);
  const auto ih = instance_of(key);
  {
    ObjectWriteOperation op;
    buffer::list d, t;
    op.create(true);
    d.append("v1");
    t.append("i0");
    op.write_full(d);
    op.setxattr("user.rgw.idtag", t);
    ASSERT_EQ(0, ioctx.operate(ih, &op));
  }
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  cls_rgw_fsio_remove_version_op rv;
  rv.r = cls_rgw_fsio_id{1008, 7};
  rv.marker = MARKER;
  cls_rgw_fsio_remove_version(op, rv, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(ih, &op, OPERATION_RETURNVEC));
  cls_rgw_fsio_remove_version_ret ret;
  auto it = out.cbegin();
  decode(ret, it);
  EXPECT_FALSE(ret.keep_tail);
  uint64_t size;
  time_t mtime;
  EXPECT_EQ(-ENOENT, ioctx.stat(ih, &size, &mtime));
}

/* §4.2:  a versioned publish is a standalone call on the OLH head after
 * the version is linked:  nothing is superseded or cloned, the head is
 * not recreated, the publisher's writer open goes, and the tail is kept */
TEST_F(FsioHead, VersionedPublish)
{
  const auto key = fmt::format("key{}", next++);
  const auto head = MARKER + "_" + key;
  {
    ObjectWriteOperation op;
    buffer::list olh;
    RGWOLHInfo oi;
    oi.target.key.instance = "i1";
    encode(oi, olh);
    op.create(true);
    op.setxattr("user.rgw.olh.info", olh);
    ASSERT_EQ(0, ioctx.operate(head, &op));
  }
  /* GW1 joins on the OLH head as writer, the OLH naming i1;  its shadow
   * readied, it gives up its write open with the intent for i2 */
  const auto j = join(head, 11, true, GW1, "i1");	// constructs as 12
  ASSERT_TRUE(j.construct);
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = j.bound;
  rop.runs = {{0, 0}};
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 13;
  lop.cs = j.bound;
  lop.writer = true;
  lop.intent = cls_rgw_fsio_intent{"i2", "tok", 5};
  cls_rgw_fsio_leave_ret lret;
  const auto ns = [] {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      ceph::real_clock::now().time_since_epoch()).count());
  };
  const auto before = ns();
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret));
  const auto after = ns();
  ASSERT_TRUE(lret.publishing);
  /* §4.2, X31:  the OSD's time, never the caller's 5 */
  EXPECT_LE(before, lret.olh_epoch);
  EXPECT_GE(after, lret.olh_epoch);
  EXPECT_EQ("i2", lret.instance);

  auto in = replace(fsio::replace_mode::PUBLISH, 1009);
  in.caller = GW1;
  in.shadow = j.bound;
  in.versioned = true;
  cls_rgw_fsio_replace_ret ret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_replace_head, in, &ret));
  EXPECT_TRUE(ret.keep_tail);          // the previous version keeps its tail
  EXPECT_FALSE(ret.born_drained);

  /* the head as it was:  the OLH, no content, no clone */
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.olh.info", &v));
  {
    buffer::list bl;
    bl.append(v);
    RGWOLHInfo oi;
    auto it = bl.cbegin();
    decode(oi, it);
    EXPECT_EQ("i1", oi.target.key.instance) << "the OLH info kept";
  }
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.idtag"));
  EXPECT_EQ("", read(head, ioctx));
  uint64_t size;
  time_t mtime;
  auto io = keyed(head);
  EXPECT_EQ(-ENOENT, io.stat(leaf(key, 1009), &size, &mtime));

  /* §2.2:  an entry lives only while opens are bound to it or it is
   * retired;  GW1's write open was the shadow's last, so the published
   * entry is settled away, and the header and GW1's record with it (the
   * transition itself is the core's, checked by its unit test and the
   * model's cluster tier) */
  EXPECT_EQ(-ENODATA, getxattr(head, HDR));
  EXPECT_EQ(-ENODATA, getxattr(head, fmt::format("user.rgw.fsio.m.{:016x}",
						  GW1.incarnation)));
}

/* a DELETE with no FSIO state:  the head goes, as cls_rgw_remove_obj */
TEST_F(FsioHead, DeleteWithoutFsioStateRemoves)
{
  std::string key;
  const auto head = make_head(key);
  ObjectWriteOperation op;
  buffer::list out;
  int rval = 0;
  auto in = replace(fsio::replace_mode::DELETE, 1002);
  in.expected_id_tag = "t0";
  cls_rgw_fsio_replace_head(op, in, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  uint64_t size;
  time_t mtime;
  EXPECT_EQ(-ENOENT, ioctx.stat(head, &size, &mtime));
}

/* §3, the ordering rule:  a write before the replacement is discarded,
 * one after it stays */
TEST_F(FsioHead, WritesBeforeTheReplacementAreDiscarded)
{
  std::string key;
  const auto head = make_head(key);
  join(head, 1, false);
  ObjectWriteOperation op;
  buffer::list out, b, a;
  int rval = 0;
  b.append("b");
  a.append("a");
  op.setxattr("user.rgw.before", b);
  cls_rgw_fsio_replace_head(op, replace(fsio::replace_mode::SUPERSEDE, 1003),
			    &out, &rval);
  op.setxattr("user.rgw.after", a);
  ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.before"));
  EXPECT_LE(0, getxattr(head, "user.rgw.after"));
}

/* an unversioned publish with no open left:  the old content to its
 * leaf clone, and the header, idle, goes (§2.2, §3.5) */
TEST_F(FsioHead, UnversionedPublish)
{
  std::string key;
  const auto head = make_head(key);
  const auto s = write_and_close(head);
  cls_rgw_fsio_replace_ret ret;
  ASSERT_EQ(0, publish(head, s, 1004, ret));
  EXPECT_TRUE(ret.born_drained);       // no reader of the old content
  EXPECT_EQ(-ENODATA, getxattr(head, HDR));
  EXPECT_EQ(-ENODATA, getxattr(head, fmt::format("user.rgw.fsio.m.{:016x}",
						  GW1.incarnation)));
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
  EXPECT_EQ("t1", v);                  // RGW's write after the call stands
  auto io = keyed(head);
  EXPECT_EQ("old", read(leaf(key, 1004), io));
}

/* an unversioned publish with a reader open:  the reader's chunk set
 * retired onto the leaf clone, the shadow published as the head's
 * content (§2.2, §3.5) */
TEST_F(FsioHead, UnversionedPublishWithReader)
{
  std::string key;
  const auto head = make_head(key);
  const auto rd = join(head, 1, false, GW2);
  const auto s = write_and_close(head);
  cls_rgw_fsio_replace_ret ret;
  ASSERT_EQ(0, publish(head, s, 1005, ret));
  EXPECT_FALSE(ret.born_drained);
  buffer::list hb;
  ASSERT_LE(0, ioctx.getxattr(head, HDR.c_str(), hb));
  cls_rgw_fsio_hdr hdr;
  auto hit = hb.cbegin();
  decode(hdr, hit);
  /* §2.2:  an entry only for a chunk set with bound opens, or retired;
   * nobody is bound to the published one, the head's content by
   * position */
  EXPECT_FALSE(hdr.find(s));
  const auto* old = hdr.find(rd.bound);
  ASSERT_TRUE(old);
  EXPECT_EQ(cls_rgw_fsio_cs_state::RETIRED, old->state);
  ASSERT_TRUE(old->clone);
  EXPECT_EQ((cls_rgw_fsio_id{1005, 7}), *old->clone);
  auto io = keyed(head);
  EXPECT_EQ("old", read(leaf(key, 1005), io));
}

/* §3.5, C1, A.1:  a publish keeps the head's tags, its content
 * unreplaced;  after a DELETE the deleted object's */
TEST_F(FsioHead, PublishKeepsTags)
{
  {
    std::string key;
    const auto head = make_head(key);
    buffer::list tg;
    tg.append("tagA");
    ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-tagging", tg));
    const auto s = write_and_close(head);
    cls_rgw_fsio_replace_ret ret;
    ASSERT_EQ(0, publish(head, s, 1010, ret));
    std::string v;
    ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-tagging", &v));
    EXPECT_EQ("tagA", v);
  }
  {
    std::string key;
    const auto head = make_head(key);
    buffer::list tg;
    tg.append("tagA");
    ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-tagging", tg));
    const auto s = write_and_close(head);
    ObjectWriteOperation op;
    buffer::list out;
    int rval = 0;
    auto in = replace(fsio::replace_mode::DELETE, 1011);
    in.expected_id_tag = "t0";
    cls_rgw_fsio_replace_head(op, in, &out, &rval);
    ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
    ASSERT_EQ(-ENODATA, getxattr(head, "user.rgw.idtag"));   // tracking-only
    ASSERT_EQ(-ENODATA, getxattr(head, "user.rgw.x-amz-tagging"));
    cls_rgw_fsio_replace_ret ret;
    ASSERT_EQ(0, publish(head, s, 1012, ret));
    std::string v;
    ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-tagging", &v));
    EXPECT_EQ("tagA", v) << "the deleted object's";
  }
}

/* §3.5, C1:  a publish whose expected tags differ from those it would
 * keep returns ECANCELED, and its op changes nothing:  RGW's writes after
 * it do not land, the shadow stays publishing;  with them it applies */
TEST_F(FsioHead, PublishComparesTags)
{
  {
    std::string key;
    const auto head = make_head(key);
    buffer::list tg;
    tg.append("tagA");
    ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-tagging", tg));
    const auto s = write_and_close(head);
    std::string hdr0;
    ASSERT_LE(0, getxattr(head, HDR, &hdr0));
    cls_rgw_fsio_replace_ret ret;
    EXPECT_EQ(-ECANCELED, publish(head, s, 1020, ret, "tagB"));
    std::string v;
    ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
    EXPECT_EQ("t0", v) << "RGW's writes landed";
    std::string hdr1;
    ASSERT_LE(0, getxattr(head, HDR, &hdr1));
    EXPECT_EQ(hdr0, hdr1);
    ASSERT_EQ(0, publish(head, s, 1020, ret, "tagA"));
    ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-tagging", &v));
    EXPECT_EQ("tagA", v);
  }
  {
    std::string key;                   // no tags:  absent matches empty
    const auto head = make_head(key);
    const auto s = write_and_close(head);
    cls_rgw_fsio_replace_ret ret;
    ASSERT_EQ(0, publish(head, s, 1021, ret, ""));
    EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.x-amz-tagging"));
  }
  {
    std::string key;                   // deleted:  the deleted object's
    const auto head = make_head(key);
    buffer::list tg;
    tg.append("tagA");
    ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-tagging", tg));
    const auto s = write_and_close(head);
    ObjectWriteOperation op;
    buffer::list out;
    int rval = 0;
    auto in = replace(fsio::replace_mode::DELETE, 1022);
    in.expected_id_tag = "t0";
    cls_rgw_fsio_replace_head(op, in, &out, &rval);
    ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
    cls_rgw_fsio_replace_ret ret;
    EXPECT_EQ(-ECANCELED, publish(head, s, 1023, ret, ""));
    ASSERT_EQ(0, publish(head, s, 1023, ret, "tagA"));
    std::string v;
    ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-tagging", &v));
    EXPECT_EQ("tagA", v);
  }
}

/* §3.1 steps 0 and 1, Z24:  a writer's create of an absent name makes
 * the head object, holding only its FSIO records, the header created and
 * no head clone;  an exclusive create of the created name fails, and the
 * name exists from its create (§3.1, 2026-11-25):  a reader, a plain
 * write open and an unchecked create join it, the reader bound to its
 * shadow;  an exclusive create of an S3 object fails */
TEST_F(FsioHead, CreateMakesACreatedHead)
{
  const auto head = MARKER + fmt::format("_created{}", next++);
  auto create = [&] (uint8_t mode, bool writer, cls_rgw_fsio_handle who,
		     uint64_t seq, cls_rgw_fsio_join_ret* ret) {
    cls_rgw_fsio_join_op op;
    op.caller = who;
    op.seq = seq;
    op.writer = writer;
    op.nonce = 1;
    op.counter_seed = 10;
    op.marker = MARKER;
    op.create = mode;
    return call(head, cls::rgw::method::fsio_join, op, ret,
		who == GW2 ? &ioctx2 : nullptr);
  };
  cls_rgw_fsio_join_ret ret;
  EXPECT_EQ(-ENOENT, create(0, true, GW1, 1, &ret));
  EXPECT_EQ(-ENOENT, create(1, false, GW1, 1, &ret));
  uint64_t size = 0;
  EXPECT_EQ(-ENOENT, ioctx.stat(head, &size, nullptr)) << "a failed join made it";
  ASSERT_EQ(0, create(1, true, GW1, 1, &ret));
  EXPECT_TRUE(ret.construct);
  ASSERT_EQ(0, ioctx.stat(head, &size, nullptr));
  EXPECT_EQ(0u, size);
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.idtag"));
  std::string hb;
  ASSERT_LE(0, getxattr(head, HDR, &hb));
  cls_rgw_fsio_hdr hdr;
  {
    buffer::list bl;
    bl.append(hb);
    auto it = bl.cbegin();
    decode(hdr, it);
  }
  EXPECT_TRUE(hdr.created);
  auto io = keyed(head);
  for (const char role : {'a', 'd'}) {
    EXPECT_EQ(-ENOENT, io.stat(cls_rgw_fsio_clone_name(MARKER, role, ret.bound, head),
			       &size, nullptr)) << "a created head was cloned";
  }
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = ret.bound;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  cls_rgw_fsio_join_ret r2, rr, rw;
  EXPECT_EQ(-EEXIST, create(2, true, GW2, 1, &r2));
  ASSERT_EQ(0, create(0, false, GW2, 1, &rr));
  EXPECT_EQ(ret.bound, rr.bound) << "a reader of a created name binds its shadow";
  ASSERT_EQ(0, create(0, true, GW2, 2, &rw));
  EXPECT_EQ(ret.bound, rw.bound) << "a plain write open joins the creation";
  ASSERT_EQ(0, create(1, true, GW2, 3, &r2));
  EXPECT_EQ(ret.bound, r2.bound) << "two creators meet on one file";
  {
    std::string key;
    const auto s3 = make_head(key);
    cls_rgw_fsio_join_op op;
    op.caller = GW1;
    op.seq = 1;
    op.writer = true;
    op.nonce = 1;
    op.counter_seed = 10;
    op.marker = MARKER;
    op.create = 2;
    EXPECT_EQ(-EEXIST, call(s3, cls::rgw::method::fsio_join, op, &ret));
    EXPECT_EQ(-ENODATA, getxattr(s3, HDR));
  }
}

/* §3.4, §3.8, 8j:  through the methods:  a released shadow handed off
 * keeps its data, ready, uncompleted_publish set;  fsio_expire takes it,
 * the taker its publisher */
TEST_F(FsioHead, HandoffAndTakeUncompleted)
{
  std::string key;
  const auto head = make_head(key);
  const auto s = write_and_close(head);	// publishing, GW1's
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_publish_release,
		    cls_rgw_fsio_cs_op{GW1, s}, static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 14;
  lop.cs = s;
  lop.writer = true;
  lop.handoff = true;
  cls_rgw_fsio_leave_ret lret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret));
  EXPECT_FALSE(lret.publishing);
  auto entry = [&] {
    std::string hb;
    EXPECT_LE(0, getxattr(head, HDR, &hb));
    buffer::list bl;
    bl.append(hb);
    cls_rgw_fsio_hdr hdr;
    auto it = bl.cbegin();
    decode(hdr, it);
    for (const auto& e : hdr.chunk_sets) {
      if (e.id == s) {
	return std::optional(e);
      }
    }
    return std::optional<cls_rgw_fsio_chunk_set>{};
  };
  auto e = entry();
  ASSERT_TRUE(e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, e->state);
  EXPECT_TRUE(e->uncompleted_publish);
  cls_rgw_fsio_expire_op eop;
  eop.caller = GW2;
  eop.uncompleted = s;
  cls_rgw_fsio_expire_ret eret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_expire, eop, &eret, &ioctx2));
  e = entry();
  ASSERT_TRUE(e && e->publishing);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHING, e->state);
  EXPECT_EQ(GW2, e->publishing->publisher);
}

/* §3.4, §3.5 item 4, 8h:  through the methods:  a publish released, its
 * writer's open kept, then refused:  the discard leave retires the shadow
 * and, nothing else bound, reports its drain */
TEST_F(FsioHead, ReleasedThenDiscarded)
{
  std::string key;
  const auto head = make_head(key);
  const auto s = write_and_close(head);	// publishing, GW1's
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_publish_release,
		    cls_rgw_fsio_cs_op{GW1, s}, static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 14;
  lop.cs = s;
  lop.writer = true;
  lop.discard = true;
  cls_rgw_fsio_leave_ret lret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret));
  EXPECT_FALSE(lret.publishing);
  EXPECT_EQ(std::optional(s), lret.drained);
  std::string hb;
  ASSERT_LE(0, getxattr(head, HDR, &hb));
  buffer::list bl;
  bl.append(hb);
  cls_rgw_fsio_hdr hdr;
  auto it = bl.cbegin();
  decode(hdr, it);
  EXPECT_FALSE(hdr.cur_shadow);
  const auto e = std::find_if(hdr.chunk_sets.begin(), hdr.chunk_sets.end(),
			      [&](const auto& x) { return x.id == s; });
  ASSERT_NE(hdr.chunk_sets.end(), e);
  EXPECT_EQ(cls_rgw_fsio_cs_state::RETIRED, e->state);
  EXPECT_TRUE(e->drained);
}

/* §3, Z28 (A14):  a call naming an incarnation that is not its op's
 * origin returns EPERM and changes nothing */
TEST_F(FsioHead, ForeignIncarnationReturnsEperm)
{
  std::string key;
  const auto head = make_head(key);
  cls_rgw_fsio_join_op op;
  op.caller = GW2;                     // sent from GW1's client
  op.seq = 1;
  op.nonce = 1;
  op.counter_seed = 10;
  op.marker = MARKER;
  cls_rgw_fsio_join_ret ret;
  EXPECT_EQ(-EPERM, call(head, cls::rgw::method::fsio_join, op, &ret));
  EXPECT_EQ(-ENODATA, getxattr(head, HDR));
  EXPECT_EQ(0, call(head, cls::rgw::method::fsio_join, op, &ret, &ioctx2));
  EXPECT_LE(0, getxattr(head, HDR));
}

/* A23, §3.5, Y16, Z14:  a writer's join carries its identity, a later
 * write open's fsio_writer_identity updates it, and the freeze records
 * the publisher's in the publishing record */
TEST_F(FsioHead, PublishingRecordNamesTheIdentity)
{
  std::string key;
  const auto head = make_head(key);
  cls_rgw_fsio_join_op op;
  op.caller = GW1;
  op.seq = 21;
  op.writer = true;
  op.nonce = 1;
  op.counter_seed = 10;
  op.marker = MARKER;
  op.identity = "alice";
  cls_rgw_fsio_join_ret j;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_join, op, &j));
  const auto c = construct(head, 22, j.bound);	// §4.1
  ASSERT_TRUE(c.construct);
  j.bound = c.bound;
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = j.bound;
  rop.runs = {{0, 0}};
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  cls_rgw_fsio_identity_op iop;
  iop.caller = GW1;
  iop.cs = j.bound;
  iop.identity = "carol";
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_writer_identity, iop,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 23;
  lop.cs = j.bound;
  lop.writer = true;
  cls_rgw_fsio_leave_ret lret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret));
  ASSERT_TRUE(lret.publishing);
  buffer::list hb;
  ASSERT_LE(0, ioctx.getxattr(head, HDR.c_str(), hb));
  cls_rgw_fsio_hdr hdr;
  auto it = hb.cbegin();
  decode(hdr, it);
  const auto* e = hdr.find(j.bound);
  ASSERT_TRUE(e && e->publishing);
  EXPECT_EQ("carol", e->publishing->identity);
}

/* A11, §3.1:  the join's reply, from the OSD, carries what the joining
 * gateway needs:  a second writer learns the shadow's state, its hint
 * and its highest run, and that another handle is bound */
TEST_F(FsioHead, JoinReplyCarriesTheShadow)
{
  std::string key;
  const auto head = make_head(key);
  const auto w1 = join(head, 31, true);
  ASSERT_TRUE(w1.construct);
  EXPECT_FALSE(w1.others);
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = w1.bound;
  rop.runs = {{0, 2}};
  rop.size = 42;
  /* the head's time, as the constructor took it (2026-12-22, N-7) */
  uint64_t size;
  struct timespec cur;
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  rop.mtime = ceph::real_clock::from_timespec(cur);
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  const auto w2 = join(head, 32, true, GW2);
  EXPECT_EQ(w1.bound, w2.bound);
  EXPECT_FALSE(w2.construct);
  EXPECT_EQ(static_cast<uint8_t>(cls_rgw_fsio_cs_state::READY), w2.state);
  EXPECT_TRUE(w2.others);
  EXPECT_EQ(42u, w2.size_hint);
  EXPECT_EQ(rop.mtime, w2.mtime_hint);
  ASSERT_TRUE(w2.last_run);
  EXPECT_EQ((cls_rgw_fsio_run{0, 2}), *w2.last_run);
}

/* §3.4, 2026-11-25:  through the OSD, a writer's leave carries its size
 * report:  merged before the freeze;  stale, nothing applied, the call's
 * number left for the plain leave that follows */
TEST_F(FsioHead, LeaveCarriesTheSizeReport)
{
  auto hdr_of = [this] (const std::string& head) {
    std::string hb;
    EXPECT_LE(0, getxattr(head, HDR, &hb));
    cls_rgw_fsio_hdr hdr;
    buffer::list bl;
    bl.append(hb);
    auto it = bl.cbegin();
    decode(hdr, it);
    return std::make_pair(hdr, hb);
  };
  auto ready = [this] (const std::string& head, const cls_rgw_fsio_id& cs) {
    cls_rgw_fsio_runs_op rop;
    rop.caller = GW1;
    rop.cs = cs;
    rop.runs = {{0, 0}};
    ASSERT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		      static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  };
  auto leave = [this] (const std::string& head, const cls_rgw_fsio_id& cs,
		       uint64_t seq, std::optional<cls_rgw_fsio_size_report> rep,
		       cls_rgw_fsio_leave_ret* ret) {
    cls_rgw_fsio_leave_op lop;
    lop.caller = GW1;
    lop.seq = seq;
    lop.cs = cs;
    lop.writer = true;
    lop.report = rep;
    return call(head, cls::rgw::method::fsio_leave, lop, ret);
  };
  {
    std::string key;
    const auto head = make_head(key);
    const auto w = join(head, 41, true);	// constructs as 42
    ready(head, w.bound);
    cls_rgw_fsio_leave_ret ret;
    ASSERT_EQ(0, leave(head, w.bound, 43,
		       cls_rgw_fsio_size_report{0, 77,
			 ceph::real_time(std::chrono::seconds(11))}, &ret));
    EXPECT_FALSE(ret.stale);
    EXPECT_TRUE(ret.publishing);
    const auto hdr = hdr_of(head).first;
    const auto* e = hdr.find(w.bound);
    ASSERT_TRUE(e && e->shadow);
    EXPECT_EQ(77u, e->shadow->size_hint);
  }
  {
    std::string key;
    const auto head = make_head(key);
    const auto w = join(head, 51, true);	// constructs as 52
    ready(head, w.bound);
    cls_rgw_fsio_truncate_op top;
    top.caller = GW1;
    top.seq = 53;
    top.cs = w.bound;
    top.size = 5;
    cls_rgw_fsio_truncate_ret tret;
    ASSERT_EQ(0, call(head, cls::rgw::method::fsio_truncate, top, &tret));
    const auto before = hdr_of(head).second;
    cls_rgw_fsio_leave_ret ret;
    ASSERT_EQ(0, leave(head, w.bound, 54,
		       cls_rgw_fsio_size_report{0, 77, {}}, &ret));
    EXPECT_TRUE(ret.stale);
    EXPECT_FALSE(ret.publishing);
    EXPECT_EQ(before, hdr_of(head).second) << "a stale leave changed the header";
    cls_rgw_fsio_leave_ret again;
    ASSERT_EQ(0, leave(head, w.bound, 54, std::nullopt, &again));
    EXPECT_FALSE(again.already_applied) << "the stale leave took its number";
    EXPECT_TRUE(again.publishing);
  }
}

/* §3, §4.3:  fsio_ocnt_add on a version that is gone adds nothing and
 * returns gone, with held;  on an absent instance head it creates
 * nothing */
TEST_F(FsioHead, OcntAddOnAGoneVersionReturnsHeld)
{
  std::string key;
  make_head(key);
  const auto ih = instance_of(key);
  {
    ObjectWriteOperation op;
    buffer::list d, t, m, tt;
    op.create(true);
    d.append("v1");
    t.append("i0");
    m.append("C0");
    tt.append("tail0");
    op.write_full(d);
    op.setxattr("user.rgw.idtag", t);
    op.setxattr("user.rgw.manifest", m);
    op.setxattr("user.rgw.tail_tag", tt);
    ASSERT_EQ(0, ioctx.operate(ih, &op));
  }
  cls_rgw_fsio_ocnt_op add;
  add.holder = GW1;
  cls_rgw_fsio_ocnt_add_ret ret;
  ASSERT_EQ(0, call(ih, cls::rgw::method::fsio_ocnt_add, add, &ret));
  EXPECT_FALSE(ret.gone);
  {
    ObjectWriteOperation op;
    buffer::list out;
    int rval = 0;
    cls_rgw_fsio_remove_version_op rv;
    rv.r = cls_rgw_fsio_id{1011, 7};
    rv.marker = MARKER;
    cls_rgw_fsio_remove_version(op, rv, &out, &rval);
    ASSERT_EQ(0, ioctx.operate(ih, &op, OPERATION_RETURNVEC));
  }
  ASSERT_EQ(0, call(ih, cls::rgw::method::fsio_ocnt_add, add, &ret));
  EXPECT_TRUE(ret.gone);
  EXPECT_TRUE(ret.held);
  add.holder = GW2;                    // from GW2's own client (Z28)
  ASSERT_EQ(0, call(ih, cls::rgw::method::fsio_ocnt_add, add, &ret,
		    &ioctx2));
  EXPECT_TRUE(ret.gone);
  EXPECT_FALSE(ret.held);
  /* an absent instance head:  gone, nothing held, nothing created */
  const auto absent = ih + "-absent";
  ASSERT_EQ(0, call(absent, cls::rgw::method::fsio_ocnt_add, add, &ret,
		    &ioctx2));
  EXPECT_TRUE(ret.gone);
  EXPECT_FALSE(ret.held);
  uint64_t size;
  time_t mtime;
  EXPECT_EQ(-ENOENT, ioctx.stat(absent, &size, &mtime));
}

/* §3.9:  fsio_setattrs in the head op, the op's mtime the OSD's:  the
 * change stored as the S3 Files POSIX metadata, the first-setattr wtime,
 * the new ID tag, the replication trace gone;  a mtime not above the
 * head's fails with CLS_RGW_ERR_FSIO_MTIME, its reply the head's mtime
 * (a failed write returning its output), and changes nothing */
TEST_F(FsioHead, SetattrsStoresTheChangeAndEnforcesTheMtime)
{
  std::string key;
  const auto head = make_head(key);
  buffer::list tr;
  tr.append("zone-a");
  ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.replication-trace", tr));
  uint64_t size = 0;
  struct timespec cur;
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  const auto head_mtime = ceph::real_clock::from_timespec(cur);
  auto send = [&](ceph::real_time mtime, const std::string& guard,
		  cls_rgw_fsio_setattrs_ret* ret) {
    cls_rgw_fsio_setattrs_op in;
    in.expected_id_tag = guard;
    in.id_tag = "t1";
    in.change.mode = 0100600;
    in.change.uid = 1000;
    in.mtime = mtime;
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    ObjectWriteOperation op;
    auto ts = ceph::real_clock::to_timespec(mtime);
    op.mtime2(&ts);
    op.exec(cls::rgw::method::fsio_setattrs, inbl, &out, &rval);
    int r = ioctx.operate(head, &op, OPERATION_RETURNVEC);
    if (ret && out.length()) {
      auto it = out.cbegin();
      decode(*ret, it);
    }
    return r;
  };
  EXPECT_EQ(-ECANCELED, send(head_mtime + std::chrono::seconds(1), "t-stale",
			     nullptr));
  cls_rgw_fsio_setattrs_ret ret;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_MTIME, send(head_mtime, "t0", &ret));
  EXPECT_EQ(head_mtime, ret.mtime) << "the reply of a failed write";
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.x-amz-meta-file-permissions"));
  ASSERT_EQ(0, send(ret.mtime + std::chrono::nanoseconds(1), "t0", nullptr));
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-meta-file-permissions", &v));
  EXPECT_EQ("0100600", v);
  ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-meta-file-owner", &v));
  EXPECT_EQ("1000", v);
  EXPECT_LE(0, getxattr(head, "user.rgw.unix.wtime")) << "first-setattr wtime";
  EXPECT_LE(0, getxattr(head, "user.rgw.unix.ctime"));
  ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
  EXPECT_EQ("t1", v);
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.replication-trace"));
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  EXPECT_EQ(head_mtime + std::chrono::nanoseconds(1),
	    ceph::real_clock::from_timespec(cur));
}

/* §3.9 (stage 3):  fsio_setattrs on a version's instance head:  the
 * fields stored, the new ID tag, the mtime the op's;  a displacement tag
 * BUSY, a placeholder (a claim, no ID tag) ENOENT, neither revealed;  an
 * OLH head named as an instance head EINVAL, never reinterpreted */
TEST_F(FsioHead, SetattrsOnAnInstanceHead)
{
  const auto key = fmt::format("key{}", next++);
  const auto ih = MARKER + "__:i1_" + key;
  {
    ObjectWriteOperation op;
    buffer::list t;
    t.append("i0");
    op.create(true);
    op.setxattr("user.rgw.idtag", t);
    ASSERT_EQ(0, ioctx.operate(ih, &op));
  }
  uint64_t size = 0;
  struct timespec cur;
  ASSERT_EQ(0, ioctx.stat2(ih, &size, &cur));
  const auto mtime = ceph::real_clock::from_timespec(cur) +
    std::chrono::seconds(1);
  auto send = [&](const std::string& oid, const std::string& guard) {
    cls_rgw_fsio_setattrs_op in;
    in.target = cls_rgw_fsio_setattrs_target::INSTANCE_HEAD;
    in.expected_id_tag = guard;
    in.id_tag = "t1";
    in.change.mode = 0100600;
    in.mtime = mtime;
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    ObjectWriteOperation op;
    auto ts = ceph::real_clock::to_timespec(mtime);
    op.mtime2(&ts);
    op.exec(cls::rgw::method::fsio_setattrs, inbl, &out, &rval);
    return ioctx.operate(oid, &op, OPERATION_RETURNVEC);
  };
  {
    buffer::list d;
    d.append("token");
    ASSERT_EQ(0, ioctx.setxattr(ih, "user.rgw.fsio.displaced_by", d));
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, send(ih, "i0"));
    ASSERT_EQ(0, ioctx.rmxattr(ih, "user.rgw.fsio.displaced_by"));
  }
  EXPECT_EQ(-ECANCELED, send(ih, "t-stale"));
  ASSERT_EQ(0, send(ih, "i0"));
  std::string v;
  ASSERT_LE(0, getxattr(ih, "user.rgw.x-amz-meta-file-permissions", &v));
  EXPECT_EQ("0100600", v);
  ASSERT_LE(0, getxattr(ih, "user.rgw.idtag", &v));
  EXPECT_EQ("t1", v);
  ASSERT_EQ(0, ioctx.stat2(ih, &size, &cur));
  EXPECT_EQ(mtime, ceph::real_clock::from_timespec(cur));

  const auto ph = MARKER + "__:i2_" + key;	// a publish's placeholder
  {
    ObjectWriteOperation op;
    buffer::list c;
    c.append("token");
    op.create(true);
    op.setxattr("user.rgw.fsio.claim", c);
    ASSERT_EQ(0, ioctx.operate(ph, &op));
  }
  EXPECT_EQ(-ENOENT, send(ph, ""));
  EXPECT_EQ(-ENODATA, getxattr(ph, "user.rgw.idtag")) << "revealed";
  EXPECT_EQ(-ENOENT, send(MARKER + "__:i3_" + key, "i0"));
  EXPECT_EQ(-ENOENT, ioctx.stat(MARKER + "__:i3_" + key, &size, nullptr))
    << "created";

  const auto olh = MARKER + "_" + key;
  {
    ObjectWriteOperation op;
    buffer::list o, t;
    RGWOLHInfo oi;
    oi.target.key.instance = "i1";	// a real version current
    encode(oi, o);
    t.append("i0");
    op.create(true);
    op.setxattr("user.rgw.olh.info", o);
    op.setxattr("user.rgw.idtag", t);
    ASSERT_EQ(0, ioctx.operate(olh, &op));
  }
  EXPECT_EQ(-EINVAL, send(olh, "i0"));
}

/* §3.9 (stage 3):  fsio_setattrs on the OLH head, CLS decoding what the
 * OLH names (DECISIONS 2026-12-06):  another version ECANCELED, the null
 * version EINVAL (the head form's), the named one accepted with no live
 * session to take it (found false), its mtime strictly the OLH head's */
TEST_F(FsioHead, SetattrsOnTheOlhHead)
{
  const auto key = fmt::format("key{}", next++);
  const auto olh = MARKER + "_" + key;
  auto olh_info = [](const std::string& instance) {
    RGWOLHInfo oi;
    oi.target.key.instance = instance;
    buffer::list bl;
    encode(oi, bl);
    return bl;
  };
  {
    ObjectWriteOperation op;
    op.create(true);
    op.setxattr("user.rgw.olh.info", olh_info("i2"));
    ASSERT_EQ(0, ioctx.operate(olh, &op));
  }
  uint64_t size = 0;
  struct timespec cur;
  ASSERT_EQ(0, ioctx.stat2(olh, &size, &cur));
  const auto mtime = ceph::real_clock::from_timespec(cur) +
    std::chrono::seconds(1);
  auto send = [&](const std::string& instance,
		  cls_rgw_fsio_setattrs_ret* ret) {
    cls_rgw_fsio_setattrs_op in;
    in.target = cls_rgw_fsio_setattrs_target::OLH_HEAD;
    in.change.mode = 0100600;
    in.instance = instance;
    in.instance_mtime = mtime;
    in.current_lineage_tag = "l9";
    in.mtime = mtime;
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    ObjectWriteOperation op;
    auto ts = ceph::real_clock::to_timespec(mtime);
    op.mtime2(&ts);
    op.exec(cls::rgw::method::fsio_setattrs, inbl, &out, &rval);
    int r = ioctx.operate(olh, &op, OPERATION_RETURNVEC);
    if (ret && out.length()) {
      auto it = out.cbegin();
      decode(*ret, it);
    }
    return r;
  };
  EXPECT_EQ(-ECANCELED, send("i1", nullptr));
  cls_rgw_fsio_setattrs_ret ret;
  ASSERT_EQ(0, send("i2", &ret));
  EXPECT_FALSE(ret.found) << "no live session to take it";
  EXPECT_EQ(-ENODATA, getxattr(olh, "user.rgw.fsio.ra"));
  auto null_info = olh_info("null");
  ASSERT_EQ(0, ioctx.setxattr(olh, "user.rgw.olh.info", null_info));
  EXPECT_EQ(-EINVAL, send("null", nullptr));
}

/* fsio_s3_setattrs (§3.9, DECISIONS 2026-12-05):  an S3 attribute writer's
 * sets and removes written as given, guarded on what it read;  the new ID
 * tag and the replication trace gone;  a logged write's mtime strictly
 * above the head's, an unlogged one's not moved;  a tracking-only head
 * fails ENOENT with its bit in the reply, nothing written */
TEST_F(FsioHead, S3SetattrsWritesGuardedAndKeepsTheRules)
{
  std::string key;
  const auto head = make_head(key);
  buffer::list tr, acl, old;
  tr.append("zone-a");
  acl.append("acl");
  old.append("1");
  ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.replication-trace", tr));
  ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.acl", acl));
  ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-meta-old", old));
  uint64_t size = 0;
  struct timespec cur;
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  const auto head_mtime = ceph::real_clock::from_timespec(cur);
  auto send = [&](const std::string& oid, cls_rgw_fsio_s3_setattrs_op in,
		  cls_rgw_fsio_s3_setattrs_ret* ret) {
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    ObjectWriteOperation op;
    /* unlogged:  an explicit zero op mtime, which the OSD does not apply
     * (librados sends now when given none) */
    auto ts = ceph::real_clock::to_timespec(in.log_op ? in.mtime :
					    ceph::real_time{});
    op.mtime2(&ts);
    op.exec(cls::rgw::method::fsio_s3_setattrs, inbl, &out, &rval);
    int r = ioctx.operate(oid, &op, OPERATION_RETURNVEC);
    if (ret && out.length()) {
      auto it = out.cbegin();
      decode(*ret, it);
    }
    return r;
  };
  cls_rgw_fsio_s3_setattrs_op in;
  in.expected["user.rgw.acl"] = acl;
  in.expected["user.rgw.x-amz-tagging"];	// absent when read
  in.set["user.rgw.x-amz-tagging"].append("tags");
  in.remove.insert("user.rgw.x-amz-meta-old");
  in.id_tag = "t1";
  in.mtime = head_mtime + std::chrono::seconds(1);
  auto stale = in;
  stale.expected["user.rgw.acl"].append("-changed");
  EXPECT_EQ(-ECANCELED, send(head, stale, nullptr));
  cls_rgw_fsio_s3_setattrs_ret ret;
  auto early = in;
  early.mtime = head_mtime;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_MTIME, send(head, early, &ret));
  EXPECT_EQ(head_mtime, ret.mtime) << "the reply of a failed write";
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.x-amz-tagging"));
  ASSERT_EQ(0, send(head, in, &ret));
  EXPECT_EQ(in.mtime, ret.mtime);
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.x-amz-tagging", &v));
  EXPECT_EQ("tags", v);
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.x-amz-meta-old"));
  ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
  EXPECT_EQ("t1", v);
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.replication-trace"));
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.unix.ctime"))
    << "an S3 writer makes no head look NFS-touched";
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  EXPECT_EQ(in.mtime, ceph::real_clock::from_timespec(cur));
  /* unlogged (GET's replication status):  no mtime sent, none moved */
  cls_rgw_fsio_s3_setattrs_op quiet;
  quiet.expected["user.rgw.x-amz-tagging"].append("tags");
  quiet.set["user.rgw.replication-status"].append("COMPLETED");
  quiet.id_tag = "t2";
  quiet.log_op = false;
  ASSERT_EQ(0, send(head, quiet, nullptr));
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  EXPECT_EQ(in.mtime, ceph::real_clock::from_timespec(cur));
  /* tracking-only (an S3 DELETE during a session):  ENOENT, the bit, no
   * write */
  std::string tkey;
  const auto tracking = make_head(tkey);
  ASSERT_EQ(0, ioctx.rmxattr(tracking, "user.rgw.idtag"));
  cls_rgw_fsio_s3_setattrs_ret tret;
  auto tin = in;
  tin.expected.erase("user.rgw.acl");
  EXPECT_EQ(-ENOENT, send(tracking, tin, &tret));
  EXPECT_TRUE(tret.tracking_only);
  EXPECT_EQ(-ENODATA, getxattr(tracking, "user.rgw.x-amz-tagging"));
  EXPECT_EQ(-ENODATA, getxattr(tracking, "user.rgw.idtag"));
}

/* fsio_s3_setattrs's load by name (§2.2):  a head with no FSIO header is
 * read only for what the method uses, every reader of FSIO's other records
 * going through the header.  Such a head may carry an opens record kept
 * for its last sequence numbers and a replaced-content record:  the write
 * is guarded and applied as on any head, those records are left as they
 * were, and the reply's view is the published one.  With a header, every
 * xattr is read, and the same write gives the same result */
TEST_F(FsioHead, S3SetattrsReadsByNameWithoutAHeader)
{
  auto send = [&](const std::string& oid, const cls_rgw_fsio_s3_setattrs_op& in,
		  cls_rgw_fsio_s3_setattrs_ret* ret) {
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    ObjectWriteOperation op;
    auto ts = ceph::real_clock::to_timespec(in.mtime);
    op.mtime2(&ts);
    op.exec(cls::rgw::method::fsio_s3_setattrs, inbl, &out, &rval);
    int r = ioctx.operate(oid, &op, OPERATION_RETURNVEC);
    if (ret && out.length()) {
      auto it = out.cbegin();
      decode(*ret, it);
    }
    return r;
  };
  auto prepare = [&](const std::string& head) {
    buffer::list tags, gone;
    tags.append("tags-0");
    gone.append("x");
    EXPECT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-tagging", tags));
    EXPECT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-meta-gone", gone));
    for (int k = 0; k < 40; ++k) {
      buffer::list m;
      m.append(std::string(64, 'm'));
      const auto name = fmt::format("user.rgw.x-amz-meta-k{}", k);
      EXPECT_EQ(0, ioctx.setxattr(head, name.c_str(), m));
    }
  };
  auto write = [&](const std::string& head, const std::string& read_tags,
		   cls_rgw_fsio_s3_setattrs_ret* ret) {
    uint64_t size = 0;
    struct timespec cur;
    EXPECT_EQ(0, ioctx.stat2(head, &size, &cur));
    cls_rgw_fsio_s3_setattrs_op in;
    in.expected["user.rgw.x-amz-tagging"].append(read_tags);
    in.set["user.rgw.x-amz-tagging"].append("tags-1");
    in.remove.insert("user.rgw.x-amz-meta-gone");
    in.remove.insert("user.rgw.x-amz-meta-never");	// absent:  not an error
    in.id_tag = "t1";
    in.mtime = ceph::real_clock::from_timespec(cur) + std::chrono::seconds(1);
    return send(head, in, ret);
  };
  /* no header, and the records that can be there without one */
  std::string key;
  const auto bare = make_head(key);
  prepare(bare);
  cls_rgw_fsio_opens kept;
  kept.seqs[7] = 42;
  buffer::list kept_bl;
  encode(kept, kept_bl);
  const std::string kept_name = "user.rgw.fsio.m.0000000000000001";
  ASSERT_EQ(0, ioctx.setxattr(bare, kept_name.c_str(), kept_bl));
  std::map<std::string, cls_rgw_fsio_replaced_attrs> replaced;
  replaced["r1"].replaced = true;
  buffer::list ra_bl;
  encode(replaced, ra_bl);
  ASSERT_EQ(0, ioctx.setxattr(bare, "user.rgw.fsio.ra", ra_bl));
  ASSERT_EQ(-ENODATA, getxattr(bare, "user.rgw.fsio.hdr"));
  EXPECT_EQ(-ECANCELED, write(bare, "tags-stale", nullptr));
  cls_rgw_fsio_s3_setattrs_ret ret;
  ASSERT_EQ(0, write(bare, "tags-0", &ret));
  std::string v;
  ASSERT_LE(0, getxattr(bare, "user.rgw.x-amz-tagging", &v));
  EXPECT_EQ("tags-1", v);
  EXPECT_EQ(-ENODATA, getxattr(bare, "user.rgw.x-amz-meta-gone"));
  ASSERT_LE(0, getxattr(bare, "user.rgw.idtag", &v));
  EXPECT_EQ("t1", v);
  ASSERT_LE(0, getxattr(bare, "user.rgw.x-amz-meta-k39", &v));
  EXPECT_EQ(std::string(64, 'm'), v);
  buffer::list now;
  ASSERT_LE(0, ioctx.getxattr(bare, kept_name.c_str(), now));
  EXPECT_TRUE(now.contents_equal(kept_bl)) << "the kept opens record changed";
  now.clear();
  ASSERT_LE(0, ioctx.getxattr(bare, "user.rgw.fsio.ra", now));
  EXPECT_TRUE(now.contents_equal(ra_bl)) << "the replaced record changed";
  ASSERT_TRUE(ret.token);
  EXPECT_EQ(cls_rgw_fsio_view_token::kind::published, ret.token->k);
  EXPECT_EQ("l0", ret.token->tail_tag);
  /* a header (a reader's join):  every xattr read, the same result */
  const auto with_hdr = make_head(key);
  prepare(with_hdr);
  join(with_hdr, 1, false);
  ASSERT_LE(0, getxattr(with_hdr, "user.rgw.fsio.hdr"));
  EXPECT_EQ(-ECANCELED, write(with_hdr, "tags-stale", nullptr));
  cls_rgw_fsio_s3_setattrs_ret hret;
  ASSERT_EQ(0, write(with_hdr, "tags-0", &hret));
  ASSERT_LE(0, getxattr(with_hdr, "user.rgw.x-amz-tagging", &v));
  EXPECT_EQ("tags-1", v);
  EXPECT_EQ(-ENODATA, getxattr(with_hdr, "user.rgw.x-amz-meta-gone"));
  ASSERT_TRUE(hret.token);
  EXPECT_EQ(cls_rgw_fsio_view_token::kind::published, hret.token->k);
}

/* fsio_s3_setattrs's guarded mtime (§3.9):  GET's replication status
 * writes COMPLETED only if the head is as is_sync_completed() saw it;  a
 * moved mtime fails -ECANCELED, nothing written;  unlogged, the write
 * moves no mtime of its own */
TEST_F(FsioHead, S3SetattrsGuardsTheMtime)
{
  std::string key;
  const auto head = make_head(key);
  auto send = [&](const cls_rgw_fsio_s3_setattrs_op& in) {
    buffer::list inbl, out;
    encode(in, inbl);
    int rval = 0;
    ObjectWriteOperation op;
    auto ts = ceph::real_clock::to_timespec(ceph::real_time{});
    op.mtime2(&ts);
    op.exec(cls::rgw::method::fsio_s3_setattrs, inbl, &out, &rval);
    return ioctx.operate(head, &op, OPERATION_RETURNVEC);
  };
  uint64_t size = 0;
  struct timespec cur;
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  const auto seen = ceph::real_clock::from_timespec(cur);
  cls_rgw_fsio_s3_setattrs_op in;
  in.set["user.rgw.amz-replication-status"].append("COMPLETED");
  in.id_tag = "t1";
  in.log_op = false;
  in.expected_mtime = seen - std::chrono::seconds(1);	// moved since
  EXPECT_EQ(-ECANCELED, send(in));
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.amz-replication-status"));
  std::string v;
  ASSERT_LE(0, getxattr(head, "user.rgw.idtag", &v));
  EXPECT_EQ("t0", v) << "a canceled write moved the ID tag";
  in.expected_mtime = seen;
  ASSERT_EQ(0, send(in));
  ASSERT_LE(0, getxattr(head, "user.rgw.amz-replication-status", &v));
  EXPECT_EQ("COMPLETED", v);
  ASSERT_EQ(0, ioctx.stat2(head, &size, &cur));
  EXPECT_EQ(seen, ceph::real_clock::from_timespec(cur));
}

/* fsio_stat (§4.7 rule 15, D6 rule 11, Z3, 2026-12-04):  after an S3
 * DELETE a live session survives, the name's view is the session, with
 * the deleted object's attributes, which the DELETE took off the head */
TEST_F(FsioHead, StatShowsARemovedNamesSessionWithItsParentsAttributes)
{
  std::string key;
  const auto head = make_head(key);
  {
    buffer::list c;
    c.append("blue");
    ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.x-amz-meta-color", c));
  }
  const auto j = join(head, 11, true);		// constructs as 12
  ASSERT_TRUE(j.construct);
  cls_rgw_fsio_runs_op rop;
  rop.caller = GW1;
  rop.cs = j.bound;
  rop.runs = {{0, 0}};
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		    static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
  {
    ObjectWriteOperation op;
    buffer::list out;
    int rval = 0;
    auto in = replace(fsio::replace_mode::DELETE, 1001);
    in.expected_id_tag = "t0";
    cls_rgw_fsio_replace_head(op, in, &out, &rval);
    ASSERT_EQ(0, ioctx.operate(head, &op, OPERATION_RETURNVEC));
  }
  ASSERT_EQ(-ENODATA, getxattr(head, "user.rgw.x-amz-meta-color"))
    << "the DELETE took it off the head";
  cls_rgw_fsio_stat_op sop;
  buffer::list inbl, out;
  encode(sop, inbl);
  int rval = 0;
  ObjectReadOperation op;
  op.exec(cls::rgw::method::fsio_stat, inbl, &out, &rval);
  ASSERT_EQ(0, ioctx.operate(head, &op, nullptr));
  cls_rgw_fsio_stat_ret ret;
  auto it = out.cbegin();
  decode(ret, it);
  EXPECT_EQ(static_cast<uint8_t>(fsio::stat_view_kind::SESSION), ret.view);
  EXPECT_TRUE(ret.live);
  EXPECT_TRUE(ret.id_tag.empty()) << "a tracking-only head";
  ASSERT_TRUE(ret.xattrs.count("user.rgw.x-amz-meta-color"));
  EXPECT_EQ("blue", ret.xattrs["user.rgw.x-amz-meta-color"].to_str());
  for (const auto& [k, v] : ret.xattrs) {
    EXPECT_FALSE(k.starts_with("user.rgw.fsio.")) << k;
  }
}

/* stage 4 (§4.6), the overwrite access check:  on an OSD, a first write below the
 * published size records the head's NFS identity as the session's
 * overwrite's identity, from the S3 Files POSIX keys load_head() decodes;  an
 * appender's fsio_overwrite records it later, its reply the parent size,
 * and a resend after a chmod keeps the first */
TEST_F(FsioHead, OverwriteRecordsItsIdentity)
{
  auto setid = [&](const std::string& head, const char* mode) {
    ObjectWriteOperation op;
    buffer::list p, o, g;
    p.append(mode);
    o.append("1000");
    g.append("1000");
    op.setxattr("user.rgw.x-amz-meta-file-permissions", p);
    op.setxattr("user.rgw.x-amz-meta-file-owner", o);
    op.setxattr("user.rgw.x-amz-meta-file-group", g);
    ASSERT_EQ(0, ioctx.operate(head, &op));
  };
  auto shadow = [&](const std::string& head, const cls_rgw_fsio_id& cs) {
    buffer::list hb;
    EXPECT_LE(0, ioctx.getxattr(head, HDR.c_str(), hb));
    cls_rgw_fsio_hdr hdr;
    auto it = hb.cbegin();
    decode(hdr, it);
    const auto* e = hdr.find(cs);
    EXPECT_TRUE(e && e->shadow);
    return e && e->shadow ? *e->shadow : cls_rgw_fsio_shadow{};
  };
  auto session = [&](const std::string& head, uint64_t seq,
		     std::optional<uint64_t> offset) {
    cls_rgw_fsio_join_op op;
    op.caller = GW1;
    op.seq = seq;
    op.writer = true;
    op.nonce = 1;
    op.counter_seed = 10;
    op.marker = MARKER;
    cls_rgw_fsio_join_ret j;
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_join, op, &j));
    cls_rgw_fsio_construct_op cop;
    cop.caller = GW1;
    cop.seq = seq + 1;
    cop.cs = j.bound;
    cop.marker = MARKER;
    cop.offset = offset;
    cop.parent_size = 10;
    cls_rgw_fsio_construct_ret c;
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_construct, cop, &c));
    EXPECT_TRUE(c.construct);
    cls_rgw_fsio_runs_op rop;
    rop.caller = GW1;
    rop.cs = c.bound;
    rop.runs = {{0, 0}};
    rop.size = 10;
    EXPECT_EQ(0, call(head, cls::rgw::method::fsio_ready, rop,
		      static_cast<cls_rgw_fsio_flags_ret*>(nullptr)));
    return c;
  };
  {
    std::string key;
    const auto head = make_head(key);
    setid(head, "0100600");
    const auto c = session(head, 31, 0);
    EXPECT_TRUE(c.overwriting);
    const auto sh = shadow(head, c.bound);
    EXPECT_EQ(10u, sh.parent_size);
    ASSERT_TRUE(sh.overwrite_identity);
    EXPECT_EQ((cls_rgw_fsio_identity{1000, 1000, 0100600}),
	      *sh.overwrite_identity) << "the mode keeps the file type";
    /* increment 2:  fsio_stat returns it with the attributes */
    cls_rgw_fsio_stat_op sop;
    buffer::list inbl, out;
    encode(sop, inbl);
    int rval = 0;
    ObjectReadOperation op;
    op.exec(cls::rgw::method::fsio_stat, inbl, &out, &rval);
    ASSERT_EQ(0, ioctx.operate(head, &op, nullptr));
    cls_rgw_fsio_stat_ret ret;
    auto it = out.cbegin();
    decode(ret, it);
    ASSERT_TRUE(ret.overwrite);
    EXPECT_EQ(c.bound, ret.overwrite->session);
    EXPECT_EQ(*sh.overwrite_identity, ret.overwrite->identity);
  }
  {
    std::string key;
    const auto head = make_head(key);
    setid(head, "0100600");
    const auto c = session(head, 41, 10);	// an append
    EXPECT_FALSE(c.overwriting);
    EXPECT_FALSE(shadow(head, c.bound).overwrite_identity);
    cls_rgw_fsio_overwrite_op oop;
    oop.caller = GW1;
    oop.cs = c.bound;
    oop.offset = 2;
    cls_rgw_fsio_overwrite_ret oret;
    ASSERT_EQ(0, call(head, cls::rgw::method::fsio_overwrite, oop, &oret));
    EXPECT_TRUE(oret.overwriting);
    EXPECT_EQ(10u, oret.parent_size);
    setid(head, "0100644");			// a chmod, then the resend
    ASSERT_EQ(0, call(head, cls::rgw::method::fsio_overwrite, oop, &oret));
    const auto sh = shadow(head, c.bound);
    ASSERT_TRUE(sh.overwrite_identity);
    EXPECT_EQ(0100600u, sh.overwrite_identity->mode) << "the first identity";
    oop.caller = GW2;			// no writer open on it
    EXPECT_EQ(-EINVAL, call(head, cls::rgw::method::fsio_overwrite, oop,
			    &oret, &ioctx2));
  }
}

/* FSIO_LOCKING_DESIGN.md §3, §4 (the plan's D0):  the lock record on an
 * OSD:  the first write takes the claim, origin-checked;  a join reports
 * it;  it survives an S3 DELETE as a tracking-only head, which goes with
 * its last lock */
TEST_F(FsioHead, LockRecordClaimsAndKeepsATrackingOnlyHead)
{
  std::string key;
  const auto head = make_head(key);
  cls_rgw_fsio_lockf_op op;
  op.incarnation = GW1.incarnation;
  op.marker = MARKER;
  rgw::fsio::lock_client c;
  c.owner_type =
    static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
  c.incarnation = GW1.incarnation;
  c.client_id = 1;
  c.client_owner = "host1";
  op.delta.add_clients[{GW1.incarnation, 1}] = c;
  op.delta.add_delegs.push_back({{GW1.incarnation, 1},
				 rgw::fsio::lock_deleg::READ});
  op.seq = 1;				// a sequenced call, numbered upward
  cls_rgw_fsio_lockf_ret ret;
  EXPECT_EQ(-EPERM, call(head, cls::rgw::method::fsio_lockf, op, &ret,
			 &ioctx2)) << "origin-checked";
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, op, &ret));
  EXPECT_TRUE(ret.present);
  EXPECT_EQ((cls_rgw_fsio_lockf_version{GW1.incarnation, 1}), ret.version);
  EXPECT_LE(0, getxattr(head, "user.rgw.fsio.lockf"));
  /* its resend is answered already applied on the OSD too */
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, op, &ret));
  EXPECT_TRUE(ret.already_applied);
  /* a join reports the record;  another gateway's, whose leave keeps it */
  const auto j = join(head, 1, false, GW2);
  EXPECT_TRUE(j.lockf);
  cls_rgw_fsio_leave_op lop;
  lop.caller = GW2;
  lop.seq = 2;
  lop.cs = j.bound;
  cls_rgw_fsio_leave_ret lret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret, &ioctx2));
  /* an S3 DELETE:  the head stays, tracking-only, for the record */
  {
    ObjectWriteOperation w;
    buffer::list out;
    int rval = 0;
    auto in = replace(fsio::replace_mode::DELETE, 1003);
    in.expected_id_tag = "t0";
    cls_rgw_fsio_replace_head(w, in, &out, &rval);
    ASSERT_EQ(0, ioctx.operate(head, &w, OPERATION_RETURNVEC));
  }
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.idtag"));
  EXPECT_LE(0, getxattr(head, "user.rgw.fsio.lockf"))
    << "the lock record survives the DELETE";
  /* the last lock goes, and the head with it */
  cls_rgw_fsio_lockf_op rm;
  rm.incarnation = GW1.incarnation;
  rm.marker = MARKER;
  rm.seq = 2;
  rm.delta.remove_clients.push_back({GW1.incarnation, 1});
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, rm, &ret));
  EXPECT_FALSE(ret.present);
  uint64_t size;
  time_t mtime;
  EXPECT_EQ(-ENOENT, ioctx.stat(head, &size, &mtime));
}

/* FSIO_LOCKING_DESIGN.md §4.3:  what a gateway still has in the record ends
 * with its last open on the head, stored by the leave */
TEST_F(FsioHead, LocksEndWithTheLastOpen)
{
  std::string key;
  const auto head = make_head(key);
  const auto j = join(head, 1, false);
  cls_rgw_fsio_lockf_op op;
  op.incarnation = GW1.incarnation;
  op.marker = MARKER;
  op.seq = 1;
  rgw::fsio::lock_client c;
  c.owner_type =
    static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
  c.incarnation = GW1.incarnation;
  c.client_id = 1;
  op.delta.add_clients[{GW1.incarnation, 1}] = c;
  op.delta.add_delegs.push_back({{GW1.incarnation, 1},
				 rgw::fsio::lock_deleg::READ});
  cls_rgw_fsio_lockf_ret ret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, op, &ret));
  ASSERT_LE(0, getxattr(head, "user.rgw.fsio.lockf"));
  cls_rgw_fsio_leave_op lop;
  lop.caller = GW1;
  lop.seq = 2;
  lop.cs = j.bound;
  cls_rgw_fsio_leave_ret lret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_leave, lop, &lret));
  EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.fsio.lockf"));
  EXPECT_LE(0, getxattr(head, "user.rgw.idtag")) << "the object stays";
}

/* FSIO_LOCKING_DESIGN.md §4:  a lock write's number is stored with its
 * gateway's opens, so the resend of the write that emptied the record is
 * answered already applied */
TEST_F(FsioHead, LockWriteResentAfterTheRecordWent)
{
  std::string key;
  const auto head = make_head(key);
  join(head, 1, false);
  cls_rgw_fsio_lockf_op op;
  op.incarnation = GW1.incarnation;
  op.marker = MARKER;
  op.seq = 1;
  rgw::fsio::lock_client c;
  c.owner_type =
    static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
  c.incarnation = GW1.incarnation;
  c.client_id = 1;
  op.delta.add_clients[{GW1.incarnation, 1}] = c;
  op.delta.add_delegs.push_back({{GW1.incarnation, 1},
				 rgw::fsio::lock_deleg::READ});
  cls_rgw_fsio_lockf_ret ret;
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, op, &ret));
  EXPECT_FALSE(ret.already_applied);
  cls_rgw_fsio_lockf_op rm;
  rm.incarnation = GW1.incarnation;
  rm.marker = MARKER;
  rm.seq = 2;
  rm.delta.remove_delegs.push_back({{GW1.incarnation, 1},
				    rgw::fsio::lock_deleg::READ});
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, rm, &ret));
  EXPECT_FALSE(ret.present);
  EXPECT_FALSE(ret.already_applied);
  ASSERT_EQ(0, call(head, cls::rgw::method::fsio_lockf, rm, &ret));
  EXPECT_TRUE(ret.already_applied);
  EXPECT_FALSE(ret.present);
}

/* design §2.2 (DECISIONS 2026-12-08):  fsio_olh_clear, clear_olh()'s and
 * olh_cancel_modification()'s remove of an OLH head in a bucket FSIO
 * serves:  their guards, then the head removed, or stripped to
 * tracking-only while it holds FSIO state */
TEST_F(FsioHead, OlhClearRemovesOrStripsTheHead)
{
  auto olh = [this](const std::string& head, const char* ver) {
    ObjectWriteOperation op;
    buffer::list t, v;
    t.append("otag");
    v.append(ver);
    op.setxattr("user.rgw.olh.idtag", t);
    op.setxattr("user.rgw.olh.ver", v);
    ASSERT_EQ(0, ioctx.operate(head, &op));
  };
  auto clear = [this](const std::string& head, std::string tag,
		      std::optional<uint64_t> ver,
		      cls_rgw_fsio_olh_clear_ret* ret) {
    cls_rgw_fsio_olh_clear_op op;
    op.olh_tag = std::move(tag);
    op.olh_ver = ver;
    return call(head, cls::rgw::method::fsio_olh_clear, op, ret);
  };
  uint64_t size;
  time_t mtime;
  cls_rgw_fsio_olh_clear_ret ret;
  /* no FSIO state:  the guards, then the remove */
  {
    std::string key;
    const auto head = make_head(key);
    olh(head, "3");
    EXPECT_EQ(-ECANCELED, clear(head, "other", 3, &ret)) << "the OLH tag";
    EXPECT_EQ(-ECANCELED, clear(head, "otag", 4, &ret)) << "the OLH version";
    buffer::list p;
    ASSERT_EQ(0, ioctx.setxattr(head, "user.rgw.olh.pending.x", p));
    EXPECT_EQ(-ECANCELED, clear(head, "otag", 3, &ret)) << "a pending entry";
    ASSERT_EQ(0, ioctx.rmxattr(head, "user.rgw.olh.pending.x"));
    ASSERT_EQ(0, clear(head, "otag", 3, &ret));
    EXPECT_FALSE(ret.stripped);
    EXPECT_EQ(-ENOENT, ioctx.stat(head, &size, &mtime));
    EXPECT_EQ(-ENOENT, clear(head, "otag", 3, &ret)) << "removed already";
  }
  /* an empty OLH version compares as 0, as cmpxattr's u64 mode reads it;
   * the cancel's form (no version) needs no OLH info */
  {
    std::string key;
    const auto head = make_head(key);
    olh(head, "");
    ASSERT_EQ(0, clear(head, "otag", 0, &ret));
    EXPECT_EQ(-ENOENT, ioctx.stat(head, &size, &mtime));
    const auto head2 = make_head(key);
    olh(head2, "5");
    ASSERT_EQ(0, clear(head2, "otag", std::nullopt, &ret));
    EXPECT_EQ(-ENOENT, ioctx.stat(head2, &size, &mtime));
  }
  /* FSIO state (a reader's open):  stripped, the open kept */
  {
    std::string key;
    const auto head = make_head(key);
    olh(head, "3");
    join(head, 1, false);
    ASSERT_EQ(0, clear(head, "otag", 3, &ret));
    EXPECT_TRUE(ret.stripped);
    ASSERT_EQ(0, ioctx.stat(head, &size, &mtime));
    EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.olh.idtag"));
    EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.olh.ver"));
    EXPECT_EQ(-ENODATA, getxattr(head, "user.rgw.idtag"));
    EXPECT_LE(0, getxattr(head, "user.rgw.fsio.hdr"));
    EXPECT_LE(0, getxattr(head, fmt::format("user.rgw.fsio.m.{:016x}",
					    GW1.incarnation)));
    /* a retried clear_olh():  ENOENT, so RGW clears the index entry */
    EXPECT_EQ(-ENOENT, clear(head, "otag", 3, &ret));
  }
}
