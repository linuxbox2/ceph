// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4:  FSIO's message in the control objects'
 * envelope, and the *present* protocol's count, over a transport that
 * delivers to every gateway as RADOS's notify does */

#include <map>

#include <gtest/gtest.h>

#include "common/versioned_variant.h"
#include "global/global_context.h"
#include "rgw_cache.h"
#include "rgw_fsio_notify.h"
#include "driver/rados/rgw_fsio_presence.h"
#include "rgw_fh_key.h"

namespace {

RGWCacheNotifyInfo cache_message()
{
  RGWCacheNotifyInfo cni;
  cni.op = INVALIDATE_OBJ;
  cni.obj = rgw_raw_obj{rgw_pool{"control"}, "obj"};
  cni.ns = "ns";
  return cni;
}

rgw_fsio_notify changes_message()
{
  rgw_fsio_notify n;
  n.origin = 4100;
  rgw_fsio_change c;
  c.bucket_hash = 11;
  c.object_hash = 22;
  c.key_version = 3;
  cls_rgw_fsio_view_token t;
  t.k = cls_rgw_fsio_view_token::kind::session;
  t.shadow = cls_rgw_fsio_id{10, 7};
  c.token = t;
  n.changes.push_back(c);
  n.changes.push_back(rgw_fsio_change{});	// no token:  changed
  return n;
}

} // anonymous namespace

/* the cache's message is encoded in the envelope exactly as before, so an
 * old gateway decodes it unchanged */
TEST(FSIONotify, CacheMessageUnchangedInTheEnvelope)
{
  const auto cni = cache_message();
  ceph::buffer::list plain;
  encode(cni, plain);
  ceph::buffer::list enveloped;
  const rgw::fsio::notify_msg m{std::in_place_index<0>, cni};
  ceph::converted_variant::encode(m, enveloped);
  EXPECT_TRUE(plain.contents_equal(enveloped));
  EXPECT_FALSE(rgw::fsio::is_fsio_message(enveloped));
}

TEST(FSIONotify, RoundTrip)
{
  const auto n = changes_message();
  const auto bl = rgw::fsio::encode_notify(n);
  ASSERT_TRUE(rgw::fsio::is_fsio_message(bl));
  const auto d = rgw::fsio::decode_notify(bl);
  EXPECT_EQ(n.origin, d.origin);
  ASSERT_EQ(2u, d.changes.size());
  EXPECT_EQ(22u, d.changes[0].object_hash);
  EXPECT_EQ(3u, d.changes[0].key_version);
  ASSERT_TRUE(d.changes[0].token);
  EXPECT_EQ(n.changes[0].token, d.changes[0].token);
  EXPECT_FALSE(d.changes[1].token);
}

/* a gateway that knows only the cache's message fails FSIO's at the
 * compat check (§4.4) */
TEST(FSIONotify, OldReceiverRejectsFSIOMessage)
{
  const auto bl = rgw::fsio::encode_notify(changes_message());
  RGWCacheNotifyInfo cni;
  auto p = bl.cbegin();
  EXPECT_THROW(decode(cni, p), ceph::buffer::error);
}

TEST(FSIONotify, CacheMessageIsNotFSIOs)
{
  ceph::buffer::list bl;
  encode(cache_message(), bl);
  EXPECT_THROW(rgw::fsio::decode_notify(bl), ceph::buffer::error);
}

namespace {

/* RADOS's notify:  every watcher, the sender included, gets the message,
 * and its reply comes back as an ack */
struct Bus : rgw::fsio::Presence::Transport {
  struct Peer {
    rgw::fsio::Presence* p;
    uint64_t client;
    bool watching = true;
  };
  std::vector<Peer> peers;

  int send(const DoutPrefixProvider* dpp, const std::string& key,
	   const rgw_fsio_notify& n,
	   std::vector<RGWSI_Notify::fsio_ack>* acks) override {
    for (const auto& q : peers) {
      if (!q.watching) {
	continue;
      }
      ceph::buffer::list reply;
      q.p->handle_fsio(dpp, n, from_of(n), reply);
      acks->push_back({q.client, 1, std::move(reply)});
    }
    return 0;
  }
  int watchers(const DoutPrefixProvider*, const std::string&,
	       std::vector<uint64_t>* ids) override {
    for (const auto& q : peers) {
      if (q.watching) {
	ids->push_back(q.client);
      }
    }
    return 0;
  }
  /* the sending gateway's client id, by its incarnation */
  std::map<uint64_t, uint64_t> client_by_incarnation;
  uint64_t from_of(const rgw_fsio_notify& n) {
    return client_by_incarnation.at(n.origin);
  }
};

} // anonymous namespace

/* §4.4 (C), Y5, Z2:  two NFS gateways and an S3-only radosgw */
TEST(FSIOPresence, CountsOtherFSIOGateways)
{
  Bus bus;
  rgw::fsio::Presence a(g_ceph_context, bus, 1001, true);
  rgw::fsio::Presence b(g_ceph_context, bus, 1002, true);
  rgw::fsio::Presence s3(g_ceph_context, bus, 1003, false);
  bus.peers = {{&a, 501}, {&b, 502}, {&s3, 503}};
  bus.client_by_incarnation = {{1001, 501}, {1002, 502}, {1003, 503}};

  /* a's watches set:  its *present*, acked by b (FSIO) and s3 (empty) */
  a.set_enabled(true);
  EXPECT_FALSE(a.present_acked());
  a.run_once();
  EXPECT_TRUE(a.present_acked());
  EXPECT_EQ(1u, a.others());		// b, not itself, not s3
  EXPECT_EQ(1u, b.others());		// a's *present*
  EXPECT_EQ(1u, s3.others());		// a's *present*

  /* s3's *present*, not counted:  it counts a and b from their acks */
  s3.set_enabled(true);
  s3.run_once();
  EXPECT_EQ(2u, s3.others());
  EXPECT_EQ(1u, a.others());
  EXPECT_EQ(1u, b.others());

  /* b stops watching:  the refresh drops it */
  bus.peers[1].watching = false;
  a.run_once();
  s3.run_once();
  EXPECT_EQ(0u, a.others());
  EXPECT_EQ(1u, s3.others());

  /* a's watch lost:  it serves nothing until its next *present* is
   * acked (F12) */
  a.set_enabled(false);
  EXPECT_FALSE(a.present_acked());
  a.set_enabled(true);
  a.run_once();
  EXPECT_TRUE(a.present_acked());
}

/* §3, the key's version 3:  what a change record names an object by;  a
 * bucket's full name carries its tenant, an empty one adding nothing */
TEST(FSIOHandleKey, VersionThree)
{
  const auto b = rgw_bucket("", "b").get_namespaced_name();
  const auto tb = rgw_bucket("t", "b").get_namespaced_name();
  EXPECT_EQ("b", b);
  EXPECT_EQ("t/b", tb);
  EXPECT_NE(rgw::fh_hk_bucket(b).bucket, rgw::fh_hk_bucket(tb).bucket);
  const auto bk = rgw::fh_hk_bucket(b);
  EXPECT_EQ(bk.bucket, bk.object);
  const auto ok = rgw::fh_hk_object(b, "dir/file");
  EXPECT_EQ(bk.bucket, ok.bucket);
  EXPECT_EQ(rgw::fh_key_hash("dir/file"), ok.object);
  EXPECT_NE(ok.object, rgw::fh_hk_object(tb, "dir/file").bucket);
}
