// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §4 (the plan's D0b, L5):  the inbox and the
 * lock writes on a RADOS cluster, two gateways each its own client:
 * unicast with a reply;  every gateway writing its own clients' rows
 * against the version it holds;  a waiter woken across gateways */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "common/async/blocked_completion.h"
#include "common/dout.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "gtest/gtest.h"
#include "include/neorados/RADOS.hpp"
#include "include/rados/librados.hpp"
#include "neorados/cls/rgw_fsio.h"
#include "rgw/driver/rados/rgw_fsio_inbox.h"
#include "rgw/driver/rados/rgw_fsio_incarnations.h"
#include "rgw/driver/rados/rgw_fsio_lock.h"
#include "rgw/driver/rados/rgw_fsio_watch.h"
#include "test/librados/test_cxx.h"

namespace {

/* lock state is only added under an open on the head ((g3), 2026-12-27):
 * a client's lock calls, and their requests, are made on its gateway's
 * handle 1, opened by open() */
const boost::container::flat_set<uint64_t> H{1};
rgw::fsio::LockPlanned under(rgw::fsio::LockPlanned p)
{
  p.handles = H;
  return p;
}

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
  /* `r`'s incarnation opens `head` for reading, its handle 1, as its
   * gateway's object layer would */
  void open(const std::string& head, neorados::RADOS& r) {
    cls_rgw_fsio_join_op in;
    in.caller = cls_rgw_fsio_handle{r.instance_id(), 1};
    in.seq = 1;
    in.nonce = 1;
    in.counter_seed = 10;
    in.marker = "zone.4125.1";
    neorados::WriteOp op;
    op.exec(neorados::cls::rgw_fsio::join(in, nullptr));
    boost::system::error_code ec;
    r.execute(neorados::Object{head}, ioc, std::move(op),
	      ceph::async::use_blocked[ec]);
    EXPECT_FALSE(ec) << "join:  " << ec.message();
  }
  static cls_rgw_fsio_lockf_delta grant(uint64_t row, uint64_t inc) {
    cls_rgw_fsio_lockf_delta d;
    rgw::fsio::lock_client c;
    c.owner_type =
      static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
    c.incarnation = inc;
    c.client_id = row;
    c.client_owner = fmt::format("host{}", row);
    d.add_clients[{inc, row}] = c;
    d.add_delegs.push_back({{inc, row}, rgw::fsio::lock_deleg::READ});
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
  open(head, *na);
  open(head, *nb);
  const auto A = na->instance_id(), B = nb->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  cls_rgw_fsio_lockf_ret ret;
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A), H, &ret));
  EXPECT_EQ(A, ret.version.incarnation);
  const auto read_a = ca.reads();
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(2, A), H, &ret));
  EXPECT_EQ(read_a, ca.reads()) << "the fast path:  one write, no read";

  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", grant(3, B), H, &ret))
    << "A alive, B writes its own";
  EXPECT_EQ(B, ret.version.incarnation);
  cls_rgw_fsio_lockf_delta theirs;
  theirs.remove_clients = {{A, 1}};
  EXPECT_EQ(-EPERM, cb.apply(&dpp, ioc, head, "zone.4125.1", theirs, H))
    << "another gateway's row";

  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(4, A), H, &ret));
  EXPECT_EQ(read_a, ca.reads())
    << "B wrote between:  no version condition, still no read";
  EXPECT_EQ(A, ret.version.incarnation);

  cls_rgw_fsio_lockf_delta rma, rmb;
  rma.remove_clients = {{A, 1}, {A, 2}, {A, 4}};
  rmb.remove_clients = {{B, 3}};
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", rma, H));
  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", rmb, H, &ret));
  EXPECT_FALSE(ret.present);
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  EXPECT_FALSE(rec) << "the emptied record went";
}

/* §9 (R2, DECISIONS 2026-12-11):  a release whose write fails is kept in
 * memory and retried by the periodic re-check until it applies;  an
 * acquisition is not kept */
TEST_F(FsioLock, AFailedReleaseIsRetried)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  const auto A = na->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A), H));
  ca.inject_write_error = -EIO;
  EXPECT_EQ(-EIO, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(2, A), H));
  EXPECT_EQ(0u, ca.unreleased()) << "an acquisition kept";
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients = {{A, 1}};
  ca.inject_write_error = -EIO;
  EXPECT_EQ(-EIO, ca.update(&dpp, ioc, head, "zone.4125.1",
			    [&rm](const std::optional<cls_rgw_fsio_lockf>&) {
			      return rgw::fsio::LockPlanned{rm};
			    }, true));
  EXPECT_EQ(1u, ca.unreleased()) << "the failed release not kept";
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_TRUE(rec->table.clients.contains({A, 1}))
    << "the release applied, though its write failed";
  ca.recheck(&dpp);
  EXPECT_EQ(0u, ca.unreleased()) << "the retry kept it still";
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  EXPECT_FALSE(rec) << "the retried release did not apply";
}

/* (k1), R4:  a failed release kept goes first in the file's next write,
 * so the re-check finds nothing left to retry over a later grant (the
 * punch list's 2026-12-13 defect) */
TEST_F(FsioLock, AKeptReleaseGoesFirst)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  const auto A = na->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A), H));
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients = {{A, 1}};
  ca.inject_write_error = -EIO;
  EXPECT_EQ(-EIO, ca.update(&dpp, ioc, head, "zone.4125.1",
			    [&rm](const std::optional<cls_rgw_fsio_lockf>&) {
			      return rgw::fsio::LockPlanned{rm};
			    }, true));
  ASSERT_EQ(1u, ca.unreleased());
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(2, A), H));
  EXPECT_EQ(0u, ca.unreleased()) << "carried in the next write";
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_FALSE(rec->table.clients.contains({A, 1})) << "the kept release";
  EXPECT_TRUE(rec->table.clients.contains({A, 2})) << "the later grant";
  ca.recheck(&dpp);
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_TRUE(rec->table.clients.contains({A, 2}))
    << "the re-check removed nothing granted since";
}

/* (k1), R4 round 13's review H1:  a kept release that removes a dead
 * incarnation's rows (a drop's) keeps the `expired` that
 * let the class take it:  the next write carrying it applies, never EPERM
 * for rows not the caller's */
TEST_F(FsioLock, AKeptDropKeepsItsExpired)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  open(head, *nb);
  const auto A = na->instance_id(), B = nb->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", grant(1, B), H));
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients = {{B, 1}};
  ca.inject_write_error = -EIO;
  EXPECT_EQ(-EIO, ca.update(&dpp, ioc, head, "zone.4125.1",
			    [&](const std::optional<cls_rgw_fsio_lockf>&) {
			      rgw::fsio::LockPlanned p{rm};
			      p.expired = {B};
			      return p;
			    }, true));
  ASSERT_EQ(1u, ca.unreleased());
  ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A), H));
  EXPECT_EQ(0u, ca.unreleased()) << "carried in the next write";
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_FALSE(rec->table.clients.contains({B, 1})) << "the kept drop";
  EXPECT_TRUE(rec->table.clients.contains({A, 1})) << "the later grant";
}

/* §9 (R6), R4 round 15's review H1:  a deny reclaim's removal ends
 * whatever became of the dead deny, and never spins on ESTALE */
TEST_F(FsioLock, ADenyRebindEnds)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id(), B = nb->instance_id();
  auto held = grant(1, B);
  held.add_delegs.clear();
  held.add_denies.push_back({{B, 1}, 7, rgw::fsio::lock_deny::READ});
  cls_rgw_fsio_lockf_delta drop;
  drop.remove_clients = {{B, 1}};
  enum { KEPT_DROP, WINDOW_ENDS, FAILS };
  for (const int c : {KEPT_DROP, WINDOW_ENDS, FAILS}) {
    SCOPED_TRACE(c);
    const auto head = make_head();
    open(head, *nb);
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
    ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", held, H));
    if (c == KEPT_DROP) {
      ca.inject_write_error = -EIO;
      EXPECT_EQ(-EIO, ca.update(
	&dpp, ioc, head, "zone.4125.1",
	[&](const std::optional<cls_rgw_fsio_lockf>&) {
	  rgw::fsio::LockPlanned p{drop};
	  p.expired = {B};
	  return p;
	}, true));
      ASSERT_EQ(1u, ca.unreleased());
    }
    size_t removed = 0;
    bool ended = false;
    auto rebind = [&] {
      return ca.update(
	&dpp, ioc, head, "zone.4125.1",
	[&](const std::optional<cls_rgw_fsio_lockf>& rec) {
	  auto p = rgw::fsio::plan_deny_rebind(
	    rec, [&](const auto&, const auto& n) {
	      return n.incarnation() == B;
	    });
	  removed = p.delta ? p.delta->remove_denies.size() : 0;
	  if (c == WINDOW_ENDS && removed && !ended) {
	    ended = true;		// between the plan and its write
	    EXPECT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", drop, H));
	  }
	  return p;
	});
    };
    if (c == FAILS) {
      ca.inject_write_error = -EIO;
      EXPECT_EQ(-EIO, rebind());
      EXPECT_EQ(0u, ca.unreleased()) << "a rebind kept";
    }
    EXPECT_EQ(0, rebind());
    EXPECT_EQ(c == WINDOW_ENDS, ended);
    EXPECT_EQ(c == FAILS ? 1u : 0u, removed)
      << "the client's to rebind only while the dead deny stands";
    EXPECT_EQ(0u, ca.unreleased()) << "the kept drop landed";
    std::optional<cls_rgw_fsio_lockf> rec;
    ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
    EXPECT_TRUE(!rec || rec->table.denies.empty());
  }
}

/* §4 (semantic writes):  another gateway's write between the plan and
 * the write -- a row added or removed -- costs nothing:  the write applies
 * first time, planned once, and the rows are each gateway's own */
TEST_F(FsioLock, AnotherGatewaysWriteCostsNothing)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id(), B = nb->instance_id();
  for (const bool removes : {false, true}) {
    SCOPED_TRACE(removes);
    const auto head = make_head();
    open(head, *na);
    open(head, *nb);
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
    ASSERT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1", grant(1, A), H));
    ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", grant(1, B), H));
    cls_rgw_fsio_lockf_delta rm;
    rm.remove_clients = {{A, 1}};
    int made = 0, ended = 0;
    const auto reads = cb.reads();
    cls_rgw_fsio_lockf_ret ret;
    EXPECT_EQ(0, cb.update(
      &dpp, ioc, head, "zone.4125.1",
      [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
	if (made++ == 0) {
	  EXPECT_EQ(0, ca.apply(&dpp, ioc, head, "zone.4125.1",
				removes ? rm : grant(2, A), H));
	}
	return under(rgw::fsio::LockPlanned{
	  grant(rec ? rec->table.next_row(B).n : 1, B)});
      }, false, &ret, [&](int r) {
	EXPECT_EQ(0, r);
	++ended;
      }));
    EXPECT_EQ(1, made) << "planned once";
    EXPECT_EQ(1, ended);
    EXPECT_EQ(reads, cb.reads()) << "and nothing read";
    EXPECT_EQ(B, ret.version.incarnation);
    std::optional<cls_rgw_fsio_lockf> rec;
    ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
    ASSERT_TRUE(rec);
    EXPECT_EQ(removes ? 2u : 4u, rec->table.clients.size());
    EXPECT_EQ(removes ? 2u : 4u, rec->table.delegs.size());
  }
}

/* §4 (L5):  a request another gateway's lock blocks:  its gateway listed as
 * waiting;  the unlock wakes it, and the wake, carrying the unlock's delta,
 * grants it with no read */
TEST_F(FsioLock, WakeTellsTheWaitingGateway)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  open(head, *nb);
  const auto A = na->instance_id(), B = nb->instance_id();
  std::vector<std::tuple<std::string, uint64_t, cls_rgw_fsio_lockf_delta>> woke;
  rgw::fsio::LockCoordinator ca(
    *na, [](uint64_t) { return true; }, {},
    [&woke](const std::string& oid, uint64_t inc,
	    const cls_rgw_fsio_lockf_delta& delta) {
      woke.emplace_back(oid, inc, delta);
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
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  /* A's lock */
  rgw::fsio::lock_plan pa;
  ASSERT_EQ(0, ca.update(
    &dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      pa = rgw::fsio::plan_lock(rec ? rec->table : rgw::fsio::lock_table{},
				{}, {0, key, W, {0, 10}, {}, client(A), false, 1});
      return under(rgw::fsio::planned(pa));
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
				{7, key, W, {0, 10}, {}, client(B), false, 1});
      return under(rgw::fsio::planned(pb));
    }, false, nullptr,
    [&](int e) {
      ASSERT_EQ(0, e);
      cb.add_waiter(7, [&granted] { granted = true; });
      (void)cb.take_granted(head, pb);
    }));
  ASSERT_EQ(-EINPROGRESS, pb.result);
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_EQ(rgw::fsio::lock_set<uint64_t>{B}, rec->waiting)
    << "B listed as waiting";
  /* A unlocks:  B is told */
  ASSERT_EQ(0, ca.update(
    &dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& r) {
      pa = rgw::fsio::plan_unlock(r ? r->table : rgw::fsio::lock_table{},
				  ca.waits_of(head), client(A), key, {0, 10});
      return under(rgw::fsio::planned(pa));
    }, true));
  ASSERT_EQ(1u, woke.size());
  EXPECT_EQ(head, std::get<0>(woke[0]));
  EXPECT_EQ(B, std::get<1>(woke[0]));
  EXPECT_FALSE(granted);
  const auto reads = cb.reads();
  ASSERT_EQ(0, cb.wake(&dpp, head, &std::get<2>(woke[0])));
  EXPECT_TRUE(granted) << "the wake granted it";
  EXPECT_EQ(reads, cb.reads())
    << "the unlock's delta in the wake (the narrow push):  no read";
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
  open(head, *na);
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
		       const auto row = rec ? rec->table.next_row(A) :
			 rgw::fsio::lock_row{A, 1};
		       d.add_clients[row] = c;
		       d.add_delegs.push_back(
			 {row, rgw::fsio::lock_deleg::READ});
		       /* both threads read before either applies, but for the
			* mutex */
		       std::this_thread::sleep_for(std::chrono::milliseconds(50));
		       return under({d});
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
  open(head, *nb);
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
  d.add_clients[{B, 1}] = c;
  d.add_owners[{B, 2}] = rgw::fsio::lock_owner{{B, 1}, 5, 7, "", true, true};
  d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {B, 2}, W, {0, 10}});
  ASSERT_EQ(0, cb.apply(&dpp, ioc, head, "zone.4125.1", d, H));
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

namespace {

/* FSIO_LOCK_BENCH=1:  the lock protocol's latency and throughput (the L5
 * write-up's §8);  skipped otherwise */
bool bench_on()
{
  const char* b = getenv("FSIO_LOCK_BENCH");
  return b && std::string_view(b) == "1";
}
int bench_iterations()
{
  const char* n = getenv("FSIO_LOCK_BENCH_N");
  return n ? std::max(1, atoi(n)) : 2000;
}

/* microseconds, as collected */
struct Lat {
  std::vector<double> us;
  void add(std::chrono::steady_clock::duration d) {
    us.push_back(std::chrono::duration<double, std::micro>(d).count());
  }
  std::string show() {
    if (us.empty()) {
      return "none";
    }
    std::sort(us.begin(), us.end());
    auto at = [&](double q) {
      return us[std::min(us.size() - 1, static_cast<size_t>(q * us.size()))];
    };
    double sum = 0;
    for (auto u : us) {
      sum += u;
    }
    return fmt::format("n {}  mean {:.0f} us  p50 {:.0f}  p90 {:.0f}  p99 {:.0f}  "
		       "max {:.0f}", us.size(), sum / us.size(), at(0.5),
		       at(0.9), at(0.99), us.back());
  }
};

rgw::fsio::lock_client nlm_client(uint64_t inc, uint64_t n)
{
  rgw::fsio::lock_client c;
  c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NLM);
  c.incarnation = inc;
  c.client = fmt::format("host{}", n);
  return c;
}

/* one exclusive lock call of `client` over [ofs, ofs+len):  its result */
int bench_lock(rgw::fsio::LockCoordinator& co, const DoutPrefixProvider* dpp,
	       const neorados::IOContext& ioc, const std::string& head,
	       const rgw::fsio::lock_client& client,
	       const rgw::fsio::lock_owner& key, uint64_t ofs, uint64_t len,
	       uint64_t wait_id = 0, fu2::unique_function<void()> granted = {})
{
  rgw::fsio::lock_plan p;
  const int r = co.update(
    dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      return under(rgw::fsio::plan_lock_call(
	rec, co.waits_of(head),
	{wait_id, key, rgw::fsio::lock_type::WRITE, {ofs, len}, {}, client, false,
	 1},
	client.incarnation, &p));
    }, false, nullptr,
    [&](int e) {
      if (e == 0 && p.result == -EINPROGRESS) {
	co.add_waiter(wait_id, std::move(granted));
      }
      if (e == 0) {
	(void)co.take_granted(head, p);
      }
    });
  return r < 0 ? r : p.result;
}

int bench_unlock(rgw::fsio::LockCoordinator& co, const DoutPrefixProvider* dpp,
		 const neorados::IOContext& ioc, const std::string& head,
		 const rgw::fsio::lock_client& client,
		 const rgw::fsio::lock_owner& key, uint64_t ofs, uint64_t len)
{
  rgw::fsio::lock_plan p;
  std::vector<rgw::fsio::LockCoordinator::Waiter> grants;
  const int r = co.update(
    dpp, ioc, head, "zone.4125.1",
    [&](const std::optional<cls_rgw_fsio_lockf>& rec) {
      p = rgw::fsio::plan_unlock(rec ? rec->table : rgw::fsio::lock_table{},
				 co.waits_of(head), client, key, {ofs, len});
      return under(rgw::fsio::planned(p));
    }, true, nullptr,
    [&](int e) {
      if (e == 0) {
	grants = co.take_granted(head, p);
      }
    });
  for (auto& g : grants) {
    g();
  }
  return r < 0 ? r : p.result;
}

/* another gateway's pass, having presumed the row's incarnation dead,
 * drops one client with everything under it */
int drop_client(rgw::fsio::LockCoordinator& by, const DoutPrefixProvider* dpp,
		const neorados::IOContext& ioc, const std::string& head,
		const rgw::fsio::lock_row& row)
{
  return by.update(dpp, ioc, head, "zone.4125.1",
		   [&row](const std::optional<cls_rgw_fsio_lockf>&) {
		     rgw::fsio::LockPlanned p;
		     p.delta.emplace();
		     p.delta->remove_clients = {row};
		     p.expired = {row.incarnation};
		     return p;
		   });
}

int drop_client_of(rgw::fsio::LockCoordinator& by,
		   const DoutPrefixProvider* dpp,
		   const neorados::IOContext& ioc, const std::string& head,
		   const rgw::fsio::lock_client& client)
{
  std::optional<cls_rgw_fsio_lockf> rec;
  if (int r = by.read(dpp, ioc, head, &rec); r < 0 || !rec) {
    return r < 0 ? r : -ENODATA;
  }
  for (const auto& [row, c] : rec->table.clients) {
    if (c == client) {
      return drop_client(by, dpp, ioc, head, row);
    }
  }
  return -ENODATA;
}

} // anonymous namespace

/* this gateway presumed dead, its rows dropped by another, and rearmed:
 * its kept copy names rows the record no longer has.  A lock planned from
 * it is planned again from the record:  granted under new rows, or the
 * conflict;  never an error of the write's */
TEST_F(FsioLock, AStaleCopyIsReadAgain)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id(), B = nb->instance_id();
  const auto c = nlm_client(A, 1), other = nlm_client(B, 2);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  const rgw::fsio::lock_owner key2{{}, 1, 2, "", false, false};
  enum { SAME_OWNER, NEW_OWNER, HELD_ELSEWHERE };
  for (const int how : {SAME_OWNER, NEW_OWNER, HELD_ELSEWHERE}) {
    SCOPED_TRACE(how);
    const auto head = make_head();
    open(head, *na);
    open(head, *nb);
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
    ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c, key, 0, 10));
    std::optional<cls_rgw_fsio_lockf> rec;
    ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
    ASSERT_TRUE(rec);
    ASSERT_EQ(0, drop_client(cb, &dpp, ioc, head,
			     rec->table.clients.begin()->first));
    if (how == HELD_ELSEWHERE) {
      ASSERT_EQ(0, bench_lock(cb, &dpp, ioc, head, other, key, 0, 10));
    }
    const auto reads = ca.reads();
    EXPECT_EQ(how == HELD_ELSEWHERE ? -EAGAIN : 0,
	      bench_lock(ca, &dpp, ioc, head, c,
			 how == NEW_OWNER ? key2 : key, 0, 10));
    EXPECT_EQ(reads + 1, ca.reads())
      << "planned first from the stale copy, then from the record";
    ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
    ASSERT_TRUE(rec);
    ASSERT_EQ(1u, rec->table.owners().size());
    EXPECT_EQ(how == HELD_ELSEWHERE ? B : A,
	      rec->table.owners().begin()->first.incarnation);
  }
}

/* its rows dropped by another while it was presumed dead, a gateway that
 * rearms does not answer from its copy:  a lock the copy says its client
 * holds is asked of the record, and written again */
TEST_F(FsioLock, ARearmForgetsItsCopies)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  const auto c = nlm_client(na->instance_id(), 1);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c, key, 0, 10));
  ASSERT_EQ(0, drop_client_of(cb, &dpp, ioc, head, c));
  ca.forget_copies();
  ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c, key, 0, 10));
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  EXPECT_EQ(1u, rec->table.owners().size()) << "granted from the copy";
}

/* an unlock that grants a waiter whose rows have gone since:  the unlock
 * is applied and the waiter granted under new rows, neither lost */
TEST_F(FsioLock, AReleaseOutlivesAStaleGrant)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id();
  const auto head = make_head();
  open(head, *na);
  const auto c1 = nlm_client(A, 1), c2 = nlm_client(A, 2);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c1, key, 0, 10));
  ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c2, key, 100, 10));
  bool granted = false;
  ASSERT_EQ(-EINPROGRESS, bench_lock(ca, &dpp, ioc, head, c2, key, 0, 10, 7,
				     [&granted] { granted = true; }));
  ASSERT_EQ(0, drop_client_of(cb, &dpp, ioc, head, c2));
  EXPECT_EQ(0, bench_unlock(ca, &dpp, ioc, head, c1, key, 0, 10));
  EXPECT_EQ(0u, ca.unreleased());
  EXPECT_TRUE(granted);
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  ASSERT_EQ(1u, rec->table.clients.size()) << "the unlocked lock left behind";
  EXPECT_EQ(c2.client, rec->table.clients.begin()->second.client);
}

/* a request waiting behind a client of its own gateway, whose lock a reclaim
 * then takes to another gateway, and which is unlocked there:  its gateway is
 * not in the record's waiting set, so nobody wakes it, and its periodic
 * re-check grants it, not before the lock is free */
TEST_F(FsioLock, AWaiterBehindAClientThatMovedIsGranted)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id(), B = nb->instance_id();
  const auto head = make_head();
  open(head, *na);
  open(head, *nb);
  const auto c1 = nlm_client(A, 1), c2 = nlm_client(A, 2),
    moved = nlm_client(B, 1);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c1, key, 0, 10));
  bool granted = false;
  ASSERT_EQ(-EINPROGRESS, bench_lock(ca, &dpp, ioc, head, c2, key, 0, 10, 7,
				     [&granted] { granted = true; }));
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  ASSERT_FALSE(rec->waiting.contains(A)) << "listed:  not the case tested";
  ASSERT_EQ(0, drop_client_of(cb, &dpp, ioc, head, c1));
  ASSERT_EQ(0, bench_lock(cb, &dpp, ioc, head, moved, key, 0, 10));
  ca.recheck(&dpp);
  EXPECT_FALSE(granted) << "granted beside the lock, now the other gateway's";
  EXPECT_EQ(0, bench_unlock(cb, &dpp, ioc, head, moved, key, 0, 10));
  ca.recheck(&dpp);
  EXPECT_TRUE(granted) << "left waiting with no lock in its way";
  ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
  ASSERT_TRUE(rec);
  ASSERT_EQ(1u, rec->table.clients.size());
  EXPECT_EQ(A, rec->table.clients.begin()->first.incarnation);
  EXPECT_EQ(c2.client, rec->table.clients.begin()->second.client);
}

/* why the class answers such a write ESTALE, not ENOENT, as it did:  ENOENT
 * is the head's, its state gone with it, so the release is not kept, and
 * its lock stays on a head that is there */
TEST_F(FsioLock, AReleaseAnsweredNoentIsNotKept)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id();
  const auto c = nlm_client(A, 1);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  for (const int e : {-ENOENT, -ESTALE}) {
    SCOPED_TRACE(e);
    const auto head = make_head();
    open(head, *na);
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c, key, 0, 10));
    ca.inject_write_error = e;
    EXPECT_EQ(e == -ESTALE ? 0 : e,
	      bench_unlock(ca, &dpp, ioc, head, c, key, 0, 10));
    EXPECT_EQ(0u, ca.unreleased());
    ca.recheck(&dpp);
    std::optional<cls_rgw_fsio_lockf> rec;
    ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
    EXPECT_EQ(e == -ENOENT, rec.has_value());
  }
}

/* calls sharing a write (the group commit), one of them planned from rows
 * gone since:  each answered for itself, the unlock beside it applied */
TEST_F(FsioLock, AStaleCallFailsNoOther)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id();
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  const auto c1 = nlm_client(A, 1), c2 = nlm_client(A, 2),
    c3 = nlm_client(A, 3);
  int shared = 0;
  for (int i = 0; i < 100 && shared < 3; ++i) {
    SCOPED_TRACE(i);
    const auto head = make_head();
    open(head, *na);
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
    ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c1, key, 0, 10));
    ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c2, key, 100, 10));
    ASSERT_EQ(0, drop_client_of(cb, &dpp, ioc, head, c2));
    /* the last two arriving while the first's write is out go together:
     * seen by the stale call planned for the shared write, then alone,
     * then from the record read again */
    int lead = -1, unlock = -1, stale = -1, plans = 0;
    std::thread t0([&] {
      lead = bench_lock(ca, &dpp, ioc, head, c3, key, 300, 10);
    });
    std::thread t1([&] {
      unlock = bench_unlock(ca, &dpp, ioc, head, c1, key, 0, 10);
    });
    std::thread t2([&] {
      rgw::fsio::lock_plan p;
      const int r = ca.update(
	&dpp, ioc, head, "zone.4125.1",
	[&](const std::optional<cls_rgw_fsio_lockf>& rec) {
	  ++plans;
	  return under(rgw::fsio::plan_lock_call(
	    rec, ca.waits_of(head),
	    {0, key, rgw::fsio::lock_type::WRITE, {200, 10}, {}, c2, false, 1}, A,
	    &p));
	});
      stale = r < 0 ? r : p.result;
    });
    t0.join();
    t1.join();
    t2.join();
    EXPECT_EQ(0, lead);
    EXPECT_EQ(0, unlock);
    EXPECT_EQ(0, stale);
    EXPECT_EQ(0u, ca.unreleased());
    std::optional<cls_rgw_fsio_lockf> rec;
    ASSERT_EQ(0, cb.read(&dpp, ioc, head, &rec));
    ASSERT_TRUE(rec);
    std::set<std::string> held;
    for (const auto& [row, cl] : rec->table.clients) {
      held.insert(cl.client);
    }
    EXPECT_EQ((std::set<std::string>{c2.client, c3.client}), held)
      << "the unlocked lock left behind, or a grant lost";
    shared += plans > 2;
  }
  EXPECT_LT(0, shared) << "no calls shared a write";
}

/* a write stale each time it is planned:  EBUSY after a few, which a
 * client retries;  ESTALE, the class's word to the gateway, goes no
 * further */
TEST_F(FsioLock, AlwaysStaleIsBusy)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto A = na->instance_id();
  const auto head = make_head();
  open(head, *na);
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  cls_rgw_fsio_lockf_delta d;
  d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, {A, 900},
			rgw::fsio::lock_type::WRITE, {0, 10}});
  EXPECT_EQ(-EBUSY, ca.apply(&dpp, ioc, head, "zone.4125.1", d, H));
}

/* §8, case 1:  one gateway, uncontended:  a lock and an unlock per
 * iteration;  and a read of the record, what each call cost before L5
 * besides its write */
TEST_F(FsioLock, BenchOneGateway)
{
  if (!bench_on()) {
    GTEST_SKIP() << "FSIO_LOCK_BENCH=1 to run";
  }
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  const auto A = na->instance_id();
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  const auto c = nlm_client(A, 1);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  const int n = bench_iterations();
  Lat lock, unlock, read;
  const auto reads0 = ca.reads();
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < n; ++i) {
    auto s = std::chrono::steady_clock::now();
    ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c, key, 0, 10));
    lock.add(std::chrono::steady_clock::now() - s);
    s = std::chrono::steady_clock::now();
    ASSERT_EQ(0, bench_unlock(ca, &dpp, ioc, head, c, key, 0, 10));
    unlock.add(std::chrono::steady_clock::now() - s);
  }
  const double secs = std::chrono::duration<double>(
    std::chrono::steady_clock::now() - t0).count();
  const auto reads = ca.reads() - reads0;
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, c, key, 0, 10));
  for (int i = 0; i < n; ++i) {
    auto s = std::chrono::steady_clock::now();
    ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
    read.add(std::chrono::steady_clock::now() - s);
  }
  fmt::print("[bench] one gateway:  {:.0f} calls/s, {} reads "
			   "in {} calls\n  lock    {}\n  unlock  {}\n  "
			   "a read  {}  (before L5 each call read first)\n",
			   2 * n / secs, reads, 2 * n, lock.show(),
			   unlock.show(), read.show());
}

/* §8, case 2:  two gateways locking disjoint ranges of one file at once,
 * each its own thread:  every call after the other's write is planned
 * from a stale copy */
TEST_F(FsioLock, BenchTwoGatewaysDisjoint)
{
  if (!bench_on()) {
    GTEST_SKIP() << "FSIO_LOCK_BENCH=1 to run";
  }
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  open(head, *nb);
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  const int n = bench_iterations();
  struct Side {
    rgw::fsio::LockCoordinator* co;
    uint64_t inc, ofs;
    Lat lat;
    int busy = 0, failed = 0;
    uint64_t reads = 0;
  };
  Side sides[2] = {{&ca, na->instance_id(), 0, {}},
		   {&cb, nb->instance_id(), 100, {}}};
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::thread> ts;
  for (auto& sd : sides) {
    ts.emplace_back([&, sp = &sd] {
      const auto c = nlm_client(sp->inc, 1);
      const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
      const auto r0 = sp->co->reads();
      for (int i = 0; i < n; ++i) {
	auto s = std::chrono::steady_clock::now();
	int r = bench_lock(*sp->co, &dpp, ioc, head, c, key, sp->ofs, 10);
	sp->lat.add(std::chrono::steady_clock::now() - s);
	if (r == -EBUSY) {
	  ++sp->busy;
	  continue;
	} else if (r < 0) {
	  ++sp->failed;
	  continue;
	}
	s = std::chrono::steady_clock::now();
	if (bench_unlock(*sp->co, &dpp, ioc, head, c, key, sp->ofs, 10) < 0) {
	  ++sp->failed;
	}
	sp->lat.add(std::chrono::steady_clock::now() - s);
      }
      sp->reads = sp->co->reads() - r0;
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  const double secs = std::chrono::duration<double>(
    std::chrono::steady_clock::now() - t0).count();
  fmt::print("[bench] two gateways, disjoint ranges of one "
			   "file:  {:.0f} calls/s together\n", 4 * n / secs);
  for (auto& sd : sides) {
    fmt::print("  gw{:x}:  reads {} in {} calls, -EBUSY {}, "
			     "failed {}\n    {}\n", sd.inc, sd.reads, 2 * n,
			     sd.busy, sd.failed, sd.lat.show());
    EXPECT_EQ(0, sd.failed);
  }
}

/* §8, case 3:  release to grant:  A holds a lock, B waits on it;  A's
 * unlock, the wake delivered in process, B granted.  The inbox's round
 * trip, which a WAKE adds, measured apart */
TEST_F(FsioLock, BenchReleaseToGrant)
{
  if (!bench_on()) {
    GTEST_SKIP() << "FSIO_LOCK_BENCH=1 to run";
  }
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  open(head, *nb);
  const auto A = na->instance_id(), B = nb->instance_id();
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  std::vector<uint64_t> woke;
  cls_rgw_fsio_lockf_delta woke_delta;
  rgw::fsio::LockCoordinator ca(
    *na, [](uint64_t) { return true; }, {},
    [&woke, &woke_delta](const std::string&, uint64_t inc,
			 const cls_rgw_fsio_lockf_delta& delta) {
      woke.push_back(inc);
      woke_delta = delta;
    });
  const auto ac = nlm_client(A, 1), bc = nlm_client(B, 2);
  const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
  const int n = std::max(1, bench_iterations() / 10);
  Lat unlock_to_grant, unlock, wake;
  const auto reads0 = cb.reads();
  uint64_t wake_reads = 0;
  for (int i = 0; i < n; ++i) {
    ASSERT_EQ(0, bench_lock(ca, &dpp, ioc, head, ac, key, 0, 10));
    bool granted = false;
    ASSERT_EQ(-EINPROGRESS, bench_lock(cb, &dpp, ioc, head, bc, key, 0, 10,
				       1000 + i, [&granted] { granted = true; }));
    woke.clear();
    const auto s = std::chrono::steady_clock::now();
    ASSERT_EQ(0, bench_unlock(ca, &dpp, ioc, head, ac, key, 0, 10));
    const auto u = std::chrono::steady_clock::now();
    ASSERT_EQ(std::vector<uint64_t>{B}, woke);
    const auto before = cb.reads();
    ASSERT_EQ(0, cb.wake(&dpp, head, &woke_delta));
    const auto g = std::chrono::steady_clock::now();
    wake_reads += cb.reads() - before;
    ASSERT_TRUE(granted);
    unlock.add(u - s);
    wake.add(g - u);
    unlock_to_grant.add(g - s);
    ASSERT_EQ(0, bench_unlock(cb, &dpp, ioc, head, bc, key, 0, 10));
  }
  /* the inbox's round trip:  a message and its reply */
  Sink sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*nb);
  ASSERT_EQ(0, inbox->start(&dpp, rgw_pool(pool), &sink));
  rgw_fsio_lock_msg m;
  m.type = rgw_fsio_lock_msg::WAKE;
  m.origin = A;
  m.key = head;
  Lat msg;
  for (int i = 0; i < n; ++i) {
    rgw_fsio_lock_reply reply;
    const auto s = std::chrono::steady_clock::now();
    ASSERT_EQ(0, rgw::fsio::send(&dpp, *na, ioc, B, m,
				 std::chrono::seconds(5), &reply));
    msg.add(std::chrono::steady_clock::now() - s);
  }
  inbox->stop();
  fmt::print("[bench] release to grant, the wake in process, "
			   "carrying the unlock's delta:\n"
			   "  A's unlock      {}\n  B's wake, grant {}\n"
			   "  unlock to grant {}\n  an inbox message, "
			   "its reply  {}\n  B's reads:  {} in its wakes, {} in "
			   "all;  WAKEs sent {}, idle {}\n", unlock.show(),
			   wake.show(), unlock_to_grant.show(), msg.show(),
			   wake_reads, cb.reads() - reads0,
			   ca.wakes_sent(), cb.wakes_idle());
}

/* §8, case 4:  two gateways contending for one range, no WAIT:  each in a
 * loop takes the range or is told it conflicts, and unlocks what it took.
 * The conflict path's reads:  a conflict found in a copy not read in the
 * call is read again before it is answered (the write-up's §10) */
TEST_F(FsioLock, BenchTwoGatewaysContended)
{
  if (!bench_on()) {
    GTEST_SKIP() << "FSIO_LOCK_BENCH=1 to run";
  }
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  open(head, *nb);
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  rgw::fsio::LockCoordinator cb(*nb, [](uint64_t) { return true; });
  const int n = bench_iterations();
  struct Side {
    rgw::fsio::LockCoordinator* co;
    uint64_t inc;
    Lat lat;
    int granted = 0, conflict = 0, busy = 0, failed = 0;
    uint64_t reads = 0;
  };
  Side sides[2] = {{&ca, na->instance_id(), {}}, {&cb, nb->instance_id(), {}}};
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::thread> ts;
  for (auto& sd : sides) {
    ts.emplace_back([&, sp = &sd] {
      const auto c = nlm_client(sp->inc, 1);
      const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
      const auto r0 = sp->co->reads();
      for (int i = 0; i < n; ++i) {
	auto s = std::chrono::steady_clock::now();
	const int r = bench_lock(*sp->co, &dpp, ioc, head, c, key, 0, 10);
	sp->lat.add(std::chrono::steady_clock::now() - s);
	if (r == -EAGAIN) {
	  ++sp->conflict;
	  continue;
	} else if (r == -EBUSY) {
	  ++sp->busy;
	  continue;
	} else if (r < 0) {
	  ++sp->failed;
	  continue;
	}
	++sp->granted;
	s = std::chrono::steady_clock::now();
	if (bench_unlock(*sp->co, &dpp, ioc, head, c, key, 0, 10) < 0) {
	  ++sp->failed;
	}
	sp->lat.add(std::chrono::steady_clock::now() - s);
      }
      sp->reads = sp->co->reads() - r0;
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  const double secs = std::chrono::duration<double>(
    std::chrono::steady_clock::now() - t0).count();
  fmt::print("[bench] two gateways contending for one range, "
			   "no WAIT:  {:.0f} calls/s together\n",
			   (2 * n + sides[0].granted + sides[1].granted) / secs);
  for (auto& sd : sides) {
    fmt::print("  gw{:x}:  granted {}, conflict {}, -EBUSY {}, "
			     "failed {};  reads {}\n    {}\n", sd.inc,
			     sd.granted, sd.conflict, sd.busy, sd.failed,
			     sd.reads, sd.lat.show());
    EXPECT_EQ(0, sd.failed);
  }
}

/* tactic 4, the group commit:  calls on one file arriving while a write is
 * out share the next write;  every call answered, and nothing left behind */
TEST_F(FsioLock, ConcurrentCallsShareWrites)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  const auto head = make_head();
  open(head, *na);
  rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
  constexpr int K = 8, N = 20;
  std::atomic<int> failed{0};
  std::vector<std::thread> ts;
  for (int k = 0; k < K; ++k) {
    ts.emplace_back([&, k] {
      const auto c = nlm_client(na->instance_id(), 200 + k);
      const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
      for (int i = 0; i < N; ++i) {
	if (bench_lock(ca, &dpp, ioc, head, c, key, 20 * k, 10) != 0 ||
	    bench_unlock(ca, &dpp, ioc, head, c, key, 20 * k, 10) != 0) {
	  ++failed;
	}
      }
    });
  }
  for (auto& t : ts) {
    t.join();
  }
  EXPECT_EQ(0, failed.load()) << "every call answered 0";
  EXPECT_LT(0u, ca.merged_writes()) << "some calls shared a write";
  std::optional<cls_rgw_fsio_lockf> rec;
  ASSERT_EQ(0, ca.read(&dpp, ioc, head, &rec));
  EXPECT_FALSE(rec) << "every lock released, the record gone";
}

/* §8, cases 6 and 7 (tactic 4):  one gateway, 8 threads, each its own
 * client locking and unlocking its own range:  of one file (what a group
 * commit would batch), and of 8 files (what one coordinator-wide mutex
 * serializes for nothing) */
TEST_F(FsioLock, BenchOneGatewayManyClients)
{
  if (!bench_on()) {
    GTEST_SKIP() << "FSIO_LOCK_BENCH=1 to run";
  }
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  constexpr int K = 8;
  const int n = std::max(1, bench_iterations() / 4);
  for (const bool one_file : {true, false}) {
    rgw::fsio::LockCoordinator ca(*na, [](uint64_t) { return true; });
    std::vector<std::string> heads;
    for (int k = 0; k < (one_file ? 1 : K); ++k) {
      heads.push_back(make_head());
      open(heads.back(), *na);
    }
    std::vector<Lat> lat(K);
    std::atomic<int> failed{0};
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> ts;
    for (int k = 0; k < K; ++k) {
      ts.emplace_back([&, k] {
	const auto& head = heads[one_file ? 0 : k];
	const auto c = nlm_client(na->instance_id(), 100 + k);
	const rgw::fsio::lock_owner key{{}, 1, 1, "", false, false};
	const uint64_t ofs = one_file ? 20 * k : 0;
	for (int i = 0; i < n; ++i) {
	  auto s = std::chrono::steady_clock::now();
	  if (bench_lock(ca, &dpp, ioc, head, c, key, ofs, 10) < 0) {
	    ++failed;
	    continue;
	  }
	  lat[k].add(std::chrono::steady_clock::now() - s);
	  s = std::chrono::steady_clock::now();
	  if (bench_unlock(ca, &dpp, ioc, head, c, key, ofs, 10) < 0) {
	    ++failed;
	  }
	  lat[k].add(std::chrono::steady_clock::now() - s);
	}
      });
    }
    for (auto& t : ts) {
      t.join();
    }
    const double secs = std::chrono::duration<double>(
      std::chrono::steady_clock::now() - t0).count();
    Lat all;
    for (auto& l : lat) {
      all.us.insert(all.us.end(), l.us.begin(), l.us.end());
    }
    fmt::print("[bench] one gateway, {} clients, {}:  {:.0f} calls/s together, "
	       "failed {};  merged writes {}, carrying {} calls\n  {}\n", K,
	       one_file ? "one file" : "a file each", 2 * K * n / secs,
	       failed.load(), ca.merged_writes(), ca.merged_calls(), all.show());
    EXPECT_EQ(0, failed.load());
  }
}

/* §4.3:  presence's verdict:  an incarnation watching a liveness object */
/* recovery core step 2:  an incarnation is live while the client its key
 * names watches;  a watching client with no key is no incarnation, and a
 * key whose client does not watch is not live */
TEST_F(FsioLock, LiveIncarnationsAreTheWatchers)
{
  NoDoutPrefix dpp(cct(), ceph_subsys_rgw);
  constexpr uint64_t A = 0x5100, B = 0x5101;
  rgw::fsio::incarnation_record ra{ceph::real_clock::now(), ""};
  ra.client = na->instance_id();
  auto rb = ra;
  rb.client = nb->instance_id();
  ASSERT_EQ(0, rgw::fsio::incarnation_add(&dpp, *na, ioc, A, ra));
  ASSERT_EQ(0, rgw::fsio::incarnation_add(&dpp, *na, ioc, B, rb));
  auto w = std::make_shared<rgw::fsio::Watch>(*na);
  ASSERT_EQ(0, w->start(&dpp, rgw_pool(pool), 2));
  boost::container::flat_set<uint64_t> live;
  ASSERT_EQ(0, rgw::fsio::live_incarnations(&dpp, *nb, ioc, 2, &live));
  EXPECT_TRUE(live.count(A)) << "its client watches";
  EXPECT_FALSE(live.count(B)) << "its client does not";
  EXPECT_FALSE(live.count(na->instance_id())) << "a client is no incarnation";
  w->stop();
  (void)rgw::fsio::incarnation_remove(&dpp, *na, ioc, A);
  (void)rgw::fsio::incarnation_remove(&dpp, *na, ioc, B);
}
