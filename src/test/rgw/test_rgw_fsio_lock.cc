// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §4 (the plan's D0b, L5):  the inbox and the
 * lock writes on a RADOS cluster, two gateways each its own client:
 * unicast with a reply;  every gateway writing its own clients' rows
 * against the version it holds;  a waiter woken across gateways */

#include <atomic>
#include <future>
#include <set>
#include <string>
#include <thread>

#include "common/dout.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "gtest/gtest.h"
#include "include/neorados/RADOS.hpp"
#include "include/rados/librados.hpp"
#include "rgw/driver/rados/rgw_fsio_inbox.h"
#include "rgw/driver/rados/rgw_fsio_lock.h"
#include "rgw/driver/rados/rgw_fsio_watch.h"
#include "test/librados/test_cxx.h"

namespace {

class FsioLock : public ::testing::Test {
protected:
  static librados::Rados ra, rb;
  static std::string pool;
  static std::optional<neorados::RADOS> na, nb;
  static int64_t poolid;
  static uint64_t next;
  neorados::IOContext ioc;

  static void SetUpTestSuite() {
    pool = get_temp_pool_name();
    ASSERT_EQ("", create_one_pool_pp(pool, ra));
    ASSERT_EQ("", connect_cluster_pp(rb));
    na.emplace(neorados::RADOS::make_with_librados(ra));
    nb.emplace(neorados::RADOS::make_with_librados(rb));
    poolid = ra.pool_lookup(pool.c_str());
    ASSERT_GE(poolid, 0);
  }
  static void TearDownTestSuite() {
    na.reset();
    nb.reset();
    rb.shutdown();
    ASSERT_EQ(0, destroy_one_pool_pp(pool, ra));
  }
  void SetUp() override {
    ioc.set_pool(poolid);
  }
  CephContext* cct() {
    return static_cast<CephContext*>(ra.cct());
  }
  /* a fresh head:  data and an ID tag */
  std::string make_head() {
    const auto head = fmt::format("zone.4125.1_lock{}", next++);
    librados::IoCtx io;
    EXPECT_EQ(0, ra.ioctx_create(pool.c_str(), io));
    librados::ObjectWriteOperation op;
    op.create(true);
    ceph::buffer::list d, t;
    d.append("old");
    t.append("t0");
    op.write_full(d);
    op.setxattr("user.rgw.idtag", t);
    EXPECT_EQ(0, io.operate(head, &op));
    return head;
  }
  static cls_rgw_fsio_lockf_delta grant(uint64_t row, uint64_t inc) {
    cls_rgw_fsio_lockf_delta d;
    rgw::fsio::lock_client c;
    c.owner_type =
      static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
    c.incarnation = inc;
    c.client_id = row;
    c.client_owner = fmt::format("host{}", row);
    d.add_clients[row] = c;
    d.add_delegs.push_back({row, rgw::fsio::lock_deleg::READ});
    return d;
  }
};
librados::Rados FsioLock::ra, FsioLock::rb;
std::string FsioLock::pool;
std::optional<neorados::RADOS> FsioLock::na, FsioLock::nb;
int64_t FsioLock::poolid = -1;
uint64_t FsioLock::next = 0;

/* records what it was handed, and answers with `result` */
struct Sink : rgw::fsio::InboxSink {
  std::atomic<int> result{0};
  std::atomic<int> handled{0};
  rgw_fsio_lock_msg last;
  uint64_t from = 0;
  int handle(const rgw_fsio_lock_msg& m, uint64_t notifier_id) override {
    last = m;
    from = notifier_id;
    ++handled;
    return result;
  }
};

} // anonymous namespace

/* §4.3:  a message to one incarnation's inbox reaches its sink, and its
 * reply comes back;  an incarnation with no inbox is ENOENT */
TEST_F(FsioLock, InboxUnicastWithReply)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  Sink sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*nb);
  rgw_pool cp(pool);
  ASSERT_EQ(0, inbox->start(&dpp, cp, &sink));
  rgw_fsio_lock_msg m;
  m.type = rgw_fsio_lock_msg::RECALL;
  m.origin = na->instance_id();
  m.bucket = "b";
  m.key = "k";
  m.client_id = 7;
  rgw_fsio_lock_reply reply;
  ASSERT_EQ(0, rgw::fsio::send(&dpp, *na, ioc, nb->instance_id(), m,
			       std::chrono::seconds(5), &reply));
  EXPECT_EQ(0, reply.result);
  EXPECT_EQ(1, sink.handled);
  EXPECT_EQ("k", sink.last.key);
  EXPECT_EQ(7u, sink.last.client_id);
  EXPECT_EQ(na->instance_id(), sink.from) << "the sender's incarnation";
  sink.result = -EAGAIN;
  ASSERT_EQ(0, rgw::fsio::send(&dpp, *na, ioc, nb->instance_id(), m,
			       std::chrono::seconds(5), &reply));
  EXPECT_EQ(-EAGAIN, reply.result) << "the sink's answer, carried";
  EXPECT_EQ(-ENOENT, rgw::fsio::send(&dpp, *na, ioc, 987654321, m,
				     std::chrono::seconds(5), &reply))
    << "no inbox";
  inbox->stop();
  EXPECT_EQ(-ENOENT, rgw::fsio::send(&dpp, *na, ioc, nb->instance_id(), m,
				     std::chrono::seconds(5), &reply))
    << "an orderly stop removes the inbox";
}

/* §4 (L5):  both gateways write while both live, each its own rows;
 * another's is EPERM;  a write after its own, nobody writing between,
 * reads nothing;  one after another's, ESTALE, reads and plans again */
TEST_F(FsioLock, EveryGatewayWritesItsOwn)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  const auto A = na->instance_id(), B = nb->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  cls_rgw_fsio_lockf_ret ret;
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A), &ret));
  EXPECT_EQ(A, ret.version.incarnation);
  const auto read_a = ca.reads();
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(2, A), &ret));
  EXPECT_EQ(read_a, ca.reads()) << "the fast path:  one write, no read";

  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", grant(3, B), &ret))
    << "A alive, B writes its own";
  EXPECT_EQ(B, ret.version.incarnation);
  cls_rgw_fsio_lockf_delta theirs;
  theirs.remove_clients = {1};
  EXPECT_EQ(-EPERM, cb.apply(&dpp, ioc, head, "zone.4125.1", theirs))
    << "another gateway's row";

  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(4, A), &ret));
  EXPECT_LT(read_a, ca.reads()) << "B wrote between:  read again";
  EXPECT_EQ(A, ret.version.incarnation);

  cls_rgw_fsio_lockf_delta rma, rmb;
  rma.remove_clients = {1, 2, 4};
  rmb.remove_clients = {3};
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", rma));
  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", rmb, &ret));
  EXPECT_FALSE(ret.present);
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  EXPECT_FALSE(rec) << "the emptied record went";
}

/* §4.2:  a delta is applied only to the version it was planned from:
 * another gateway writes between the plan and the write, adding a row
 * or removing one;  the delta is planned again */
TEST_F(FsioLock, PlansAgainAfterAnotherGatewaysWrite)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id(), B = nb->instance_id();
  for (const bool removes : {false, true}) {
    SCOPED_TRACE(removes);
    const auto head = make_head();
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
    ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A)));
    ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", grant(2, B)));
    cls_rgw_fsio_lockf_delta rm;
    rm.remove_clients = {1};
    int made = 0, ended = 0;
    cls_rgw_fsio_lockf_ret ret;
    EXPECT_EQ(0, cb.update(
      &dpp, ioc, head, "zone.4125.1",
      [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
	if (made++ == 0) {
	  EXPECT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1",
				removes ? rm : grant(3, A)));
	}
	return rgw::fsio::LockPlanned{
	  grant(rec ? rec->table.next_row : 1, B)};
      }, false, &ret, [&](int r) {
	EXPECT_EQ(0, r);
	++ended;
      }));
    EXPECT_EQ(2, made) << "made again from the record as it then was";
    EXPECT_EQ(1, ended);
    EXPECT_EQ(B, ret.version.incarnation);
    std::optional<cls_rgw_fsio_lockf> rec;
    ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
    ASSERT_TRUE(rec);
    EXPECT_EQ(removes ? 2u : 4u, rec->table.clients.size());
    EXPECT_EQ(removes ? 2u : 4u, rec->table.delegs.size());
  }
}

/* §4 (L5):  a request another gateway's lock blocks:  its gateway listed as
 * waiting;  the unlock wakes it, and the wake grants it */
TEST_F(FsioLock, WakeTellsTheWaitingGateway)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  const auto A = na->instance_id(), B = nb->instance_id();
  std::vector<std::pair<std::string, uint64_t>> woke;
  rgw::fsio::LockCoordinator ca(
    *na, [](uint64_t) { return true; }, {},
    [&woke](const std::string& oid, uint64_t inc) {
      woke.emplace_back(oid, inc);
    });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  constexpr auto W = rgw::fsio::lock_type::WRITE;
  auto client = [](uint64_t inc) {
    rgw::fsio::lock_client c;
    c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NLM);
    c.incarnation = inc;
    c.client = fmt::format("host{}", inc);
    return c;
  };
  const rgw::fsio::lock_owner key{0, 1, 1, "", false, false};
  /* A's lock */
  rgw::fsio::lock_plan pa;
  ASSERT_EQ(0, ca.update(
    &dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      pa = rgw::fsio::plan_lock(rec ? rec->table : rgw::fsio::lock_table{},
				{}, {0, key, W, {0, 10}, {}, client(A)});
      return rgw::fsio::planned(pa);
    }));
  ASSERT_EQ(0, pa.result);
  /* B's, queued behind it */
  bool granted = false;
  rgw::fsio::lock_plan pb;
  ASSERT_EQ(0, cb.update(
    &dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      pb = rgw::fsio::plan_lock(rec ? rec->table : rgw::fsio::lock_table{},
				cb.waits_of(head),
				{7, key, W, {0, 10}, {}, client(B)});
      return rgw::fsio::planned(pb);
    }, false, nullptr,
    [&](int e) {
      ASSERT_EQ(0, e);
      cb.waiters()[7] = [&granted] { granted = true; };
      (void)cb.take_granted(head, pb);
    }));
  ASSERT_EQ(-EINPROGRESS, pb.result);
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_EQ(std::set<uint64_t>{B}, rec->waiting) << "B listed as waiting";
  /* A unlocks:  B is told */
  ASSERT_EQ(0, ca.update(
    &dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& r) {
      pa = rgw::fsio::plan_unlock(r ? r->table : rgw::fsio::lock_table{},
				  ca.waits_of(head), client(A), key, {0, 10});
      return rgw::fsio::planned(pa);
    }, true));
  ASSERT_EQ(1u, woke.size());
  EXPECT_EQ(head, woke[0].first);
  EXPECT_EQ(B, woke[0].second);
  EXPECT_FALSE(granted);
  ASSERT_EQ(0, cb.wake(&dpp, head));
  EXPECT_TRUE(granted) << "the wake granted it";
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_TRUE(rec->waiting.empty()) << "and B left the waiting set";
  EXPECT_EQ(1u, rec->table.owners().size()) << "B's lock, A's gone";
}

/* update():  each write's delta made from the record as read, under one
 * mutex, so concurrent writes from one process choose distinct rows:  two
 * threads each adding a client at the record's next_row both succeed */
TEST_F(FsioLock, UpdateSerializesRowChoice)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  const auto A = na->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  auto add = [&](uint64_t client) {
    return ca.update(&dpp, ioc, head, "zone.4125.1",
		     [&](const std::optional<cls_rgw_fsio_lockf>& rec)
		       -> rgw::fsio::LockPlanned {
		       cls_rgw_fsio_lockf_delta d;
		       rgw::fsio::lock_client c;
		       c.owner_type = static_cast<uint32_t>(
			 rgw::fsio::lock_owner_type::NFS4_CLIENT);
		       c.incarnation = A;
		       c.client_id = client;
		       const uint64_t row = rec ? rec->table.next_row : 1;
		       d.add_clients[row] = c;
		       d.add_delegs.push_back(
			 {row, rgw::fsio::lock_deleg::READ});
		       /* both threads read before either applies, but for the
			* mutex */
		       std::this_thread::sleep_for(std::chrono::milliseconds(50));
		       return {d};
		     });
  };
  int ra = -1, rb = -1;
  std::thread ta([&] { ra = add(1); });
  std::thread tb([&] { rb = add(2); });
  ta.join();
  tb.join();
  EXPECT_EQ(0, ra);
  EXPECT_EQ(0, rb);
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_EQ(2u, rec->table.clients.size()) << "two clients, on distinct rows";
  EXPECT_EQ(2u, rec->table.delegs.size());
}

/* §6.2 (L4b):  a confirm is answered once every I/O admitted before it is
 * released, and not held up by I/O admitted since;  a second confirm waits
 * for its own */
TEST_F(FsioLock, ConfirmWaitsForTheIoBeforeIt)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  const auto A = na->instance_id(), B = nb->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  auto m = ca.mandatory_of(ioc, head);
  EXPECT_EQ(m, ca.mandatory_of(ioc, head)) << "one for the file";
  constexpr auto W = rgw::fsio::lock_type::WRITE;
  auto confirm = [&m] {
    auto p = std::make_shared<std::promise<int>>();
    auto f = p->get_future();
    m->confirm([p](int r) { p->set_value(r); });
    return f;
  };
  auto answered = [](std::future<int>& f, int ms) {
    return f.wait_for(std::chrono::milliseconds(ms)) ==
      std::future_status::ready;
  };
  auto idle = confirm();
  ASSERT_TRUE(answered(idle, 10000)) << "no I/O:  at once";
  EXPECT_EQ(0, idle.get());

  const auto before = m->admit(A, 1, W, 0, 10);
  ASSERT_TRUE(before);
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  cls_rgw_fsio_lockf_delta d;
  rgw::fsio::lock_client c;
  c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::SMB);
  c.incarnation = B;
  d.add_clients[1] = c;
  d.add_owners[2] = rgw::fsio::lock_owner{1, 5, 7, "", true, true};
  d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, 2, W, {0, 10}});
  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", d));
  auto first = confirm();
  EXPECT_FALSE(answered(first, 500)) << "a write from before it remains";
  EXPECT_FALSE(m->admit(A, 1, W, 5, 1)) << "new conflicting I/O";
  const auto since = m->admit(A, 1, W, 10, 10);
  ASSERT_TRUE(since) << "I/O that does not conflict";
  auto second = confirm();
  EXPECT_FALSE(answered(second, 500));
  m->release(*before);
  ASSERT_TRUE(answered(first, 10000)) << "not held up by later I/O";
  EXPECT_EQ(0, first.get());
  EXPECT_FALSE(answered(second, 500)) << "its own remains";
  m->release(*since);
  ASSERT_TRUE(answered(second, 10000));
  EXPECT_EQ(0, second.get());
}

/* §4.3:  presence's verdict:  an incarnation watching a liveness object */
TEST_F(FsioLock, LiveIncarnationsAreTheWatchers)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  auto w = std::make_shared<rgw::fsio::Watch>(*na);
  ASSERT_EQ(0, w->start(&dpp, rgw_pool(pool), 2));
  std::set<uint64_t> live;
  ASSERT_EQ(0, rgw::fsio::live_incarnations(&dpp, *nb, ioc, 2, &live));
  EXPECT_TRUE(live.count(na->instance_id()));
  EXPECT_FALSE(live.count(nb->instance_id()));
  w->stop();
}
