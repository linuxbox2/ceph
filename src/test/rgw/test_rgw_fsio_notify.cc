// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4:  FSIO's message in the control objects'
 * envelope, and the *present* protocol's count, over a transport that
 * delivers to every gateway as RADOS's notify does */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

#include "common/versioned_variant.h"
#include "global/global_context.h"
#include "rgw_cache.h"
#include "rgw_fsio_notify.h"
#include "driver/rados/rgw_fsio_presence.h"
#include "driver/rados/rgw_fsio_notifier.h"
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
 * and its reply comes back as an ack;  a consumer that takes the ack
 * answers later, and the notify waits for it, as RADOS's does, up to a
 * timeout */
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
      auto done = std::make_shared<Done>();
      RGWSI_Notify::FSIOCB::Ack ack = [done](ceph::buffer::list&&) {
	std::lock_guard l{done->m};
	done->acked = true;
	done->cv.notify_all();
      };
      q.p->handle_fsio(dpp, n, from_of(n), reply, ack);
      if (ack) {
	ack(std::move(reply));		// not taken:  acked on return
      }
      std::unique_lock l{done->m};
      if (!done->cv.wait_for(l, std::chrono::seconds(5),
			     [&] { return done->acked; })) {
	continue;			// timed out
      }
      if (acks) {
	acks->push_back({q.client, 1, std::move(reply)});
      }
    }
    return 0;
  }
  struct Done {
    std::mutex m;
    std::condition_variable cv;
    bool acked = false;
  };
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

namespace {

/* a receiver that records what it is given, in order, and acks a barrier
 * event at once unless told to hold it */
struct Recorder : rgw::fsio::Receiver {
  std::mutex m;
  std::vector<rgw_fsio_notify> got;
  std::vector<bool> had_ack;
  bool hold = false;
  Ack held;
  void changes(const rgw_fsio_notify& n, Ack ack) override {
    std::lock_guard l{m};
    got.push_back(n);
    had_ack.push_back(bool(ack));
    if (ack && hold) {
      held = std::move(ack);
    } else if (ack) {
      ack();
    }
  }
  void trusted(bool) override {}
  /* this gateway's own changes, with their origin mount;  acked at once */
  std::vector<std::pair<rgw_fsio_notify, uint64_t>> local_got;
  size_t local_acks = 0;
  void local(const rgw_fsio_notify& n, uint64_t origin_mount,
	     Ack ack) override {
    std::lock_guard l{m};
    local_got.emplace_back(n, origin_mount);
    if (ack) {
      ++local_acks;
      ack();
    }
  }
};

/* two NFS gateways, each counting the other */
struct TwoGateways {
  Bus bus;
  rgw::fsio::Presence a{g_ceph_context, bus, 1001, true};
  rgw::fsio::Presence b{g_ceph_context, bus, 1002, true};
  Recorder rb;
  rgw::fsio::Notifier na{g_ceph_context, bus, a, 1001};
  TwoGateways() {
    bus.peers = {{&a, 501}, {&b, 502}};
    bus.client_by_incarnation = {{1001, 501}, {1002, 502}};
    a.set_enabled(true);
    a.run_once();
    b.set_receiver(&rb);
  }
  static rgw_fh_hk key(const std::string& name) {
    return rgw::fh_hk_object("b", name);
  }
};

const DoutPrefix test_dp(g_ceph_context, ceph_subsys_rgw, "fsio notify test: ");

} // anonymous namespace

/* §4.4, 2026-12-05:  a batch is acked at once;  the barrier sends what is
 * pending as a barrier event, whose ack the receiver holds until it has
 * applied it and all before it;  a change a batch already carried gets
 * the event alone;  a clean stream, nothing */
TEST(FSIONotifier, BarrierFlushesAsABarrierEvent)
{
  TwoGateways g;
  ASSERT_EQ(1u, g.a.others());
  g.na.add(TwoGateways::key("x"), std::nullopt);
  g.na.flush();
  g.na.add(TwoGateways::key("y"), std::nullopt);
  ASSERT_EQ(0, g.na.barrier(&test_dp));
  ASSERT_EQ(2u, g.rb.got.size());
  EXPECT_FALSE(g.rb.got[0].reliable);
  EXPECT_FALSE(g.rb.had_ack[0]) << "a batch is acked on receipt";
  EXPECT_TRUE(g.rb.got[1].reliable);
  EXPECT_TRUE(g.rb.had_ack[1]) << "a barrier event's ack is the receiver's";
  EXPECT_EQ(1u, g.rb.got[1].changes.size());

  ASSERT_EQ(0, g.na.barrier(&test_dp));
  EXPECT_EQ(2u, g.rb.got.size()) << "a clean stream sends nothing";

  g.na.add(TwoGateways::key("z"), std::nullopt);
  g.na.flush();
  ASSERT_EQ(0, g.na.barrier(&test_dp));
  g.na.stop();
  ASSERT_EQ(4u, g.rb.got.size());
  EXPECT_TRUE(g.rb.got[3].reliable);
  EXPECT_TRUE(g.rb.got[3].changes.empty())
    << "the event alone, behind the batch that carried the change";
}

/* 2026-12-21:  a change says whether an NFS client made it, for the
 * receiver's recall;  one of S3's coalesced over it does not hide it */
TEST(FSIONotifier, NFSChangeSaysSo)
{
  TwoGateways g;
  g.na.add(TwoGateways::key("s3"), std::nullopt);
  g.na.add(TwoGateways::key("nfs"), std::nullopt, 7);
  g.na.add(TwoGateways::key("both"), std::nullopt, 7);
  g.na.add(TwoGateways::key("both"), std::nullopt);
  ASSERT_EQ(0, g.na.barrier(&test_dp));
  g.na.stop();
  std::map<uint64_t, bool> nfs;
  for (const auto& n : g.rb.got) {
    for (const auto& c : n.changes) {
      nfs[c.object_hash] |= c.nfs;
    }
  }
  ASSERT_EQ(3u, nfs.size());
  EXPECT_FALSE(nfs.at(TwoGateways::key("s3").object));
  EXPECT_TRUE(nfs.at(TwoGateways::key("nfs").object));
  EXPECT_TRUE(nfs.at(TwoGateways::key("both").object));
}

/* the barrier returns only once the receiver acks its event */
TEST(FSIONotifier, BarrierWaitsForTheReceiver)
{
  TwoGateways g;
  g.rb.hold = true;
  g.na.add(TwoGateways::key("x"), std::nullopt);
  std::atomic<bool> done{false};
  std::thread t([&] {
    EXPECT_EQ(0, g.na.barrier(&test_dp));
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_FALSE(done) << "returned before the receiver applied it";
  {
    std::lock_guard l{g.rb.m};
    ASSERT_TRUE(g.rb.held);
    g.rb.held();
  }
  t.join();
  EXPECT_TRUE(done);
  g.na.stop();
}

/* alone, a barrier has nobody to wait for, and sends nothing */
TEST(FSIONotifier, BarrierAloneReturns)
{
  Bus bus;
  rgw::fsio::Presence a{g_ceph_context, bus, 1001, true};
  bus.peers = {{&a, 501}};
  bus.client_by_incarnation = {{1001, 501}};
  a.set_enabled(true);
  a.run_once();
  ASSERT_EQ(0u, a.others());
  rgw::fsio::Notifier na{g_ceph_context, bus, a, 1001};
  EXPECT_EQ(0, na.barrier(&test_dp));
  na.stop();
}

/* DECISIONS 2026-12-07:  a gateway's own change goes to its own
 * receiver too, for its other mounts, tagged with the mount it came from;
 * the barrier waits for that local delivery as for the remote one, and
 * only when one was queued */
TEST(FSIONotifier, OwnChangesReachItsOtherMounts)
{
  TwoGateways g;
  Recorder ra;
  g.a.set_receiver(&ra);
  ASSERT_EQ(0, g.na.barrier(&test_dp));
  EXPECT_EQ(0u, ra.local_acks) << "nothing queued:  no local barrier";
  g.na.add(TwoGateways::key("x"), std::nullopt, 7);
  ASSERT_EQ(1u, ra.local_got.size());
  EXPECT_EQ(7u, ra.local_got[0].second) << "its origin mount";
  ASSERT_EQ(1u, ra.local_got[0].first.changes.size());
  EXPECT_EQ(TwoGateways::key("x").object,
	    ra.local_got[0].first.changes[0].object_hash);
  ASSERT_EQ(0, g.na.barrier(&test_dp));
  EXPECT_EQ(1u, ra.local_acks) << "the barrier waited for the local delivery";
  ASSERT_EQ(0, g.na.barrier(&test_dp));
  EXPECT_EQ(1u, ra.local_acks) << "and not again, nothing new queued";
  g.a.set_receiver(nullptr);
}

