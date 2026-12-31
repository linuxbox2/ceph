// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §7.4, §7.6 (the plan's D0b, D1a):  delegations
 * and their events on a librgw mount, on a RADOS vstart whose zonegroup
 * has the fsio feature.  Another RADOS client, another incarnation, sends
 * RECALLs to this process's inbox and holds opens of its own;  a RECALL
 * reaches the callback of the mount that holds the delegation, on
 * librgw's own thread, in order, naming the file by the handle key librgw
 * gives it. */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "include/neorados/RADOS.hpp"
#include "include/rados/librados.hpp"
#include "include/rados/librgw.h"
#include "include/rados/rgw_file.h"
#include "common/async/blocked_completion.h"
#include "common/ceph_argparse.h"
#include "common/dout.h"
#include "include/scope_guard.h"
#include "rgw_acl.h"
#include "rgw_lib.h"
#include "rgw_file_int.h"
#include "driver/rados/rgw_sal_rados.h"
#include "driver/rados/rgw_fsio_inbox.h"
#include "driver/rados/rgw_fsio_incarnations.h"
#include "driver/rados/rgw_fsio_lock.h"
#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "neorados/cls/rgw_fsio.h"
#include "global/global_context.h"
#include "gtest/gtest.h"

namespace {

librgw_t lrgw = nullptr;
struct rgw_fs* fs = nullptr;
struct rgw_file_handle* bucket_fh = nullptr;
std::string uid("testid");
std::string access_key, secret_key;
std::string bucket_name = fmt::format("fsio-lock-{}", getpid());
std::string control_pool = "default.rgw.control";
bool ready = false;

librados::Rados cluster;			// the sender, another incarnation
std::optional<neorados::RADOS> sender;
/* the sender's gateway's lock coordinator:  its lock writes as a gateway
 * sends them;  every incarnation live, no WAKE sent (a test sends its own) */
std::optional<rgw::fsio::LockCoordinator> sender_locks;
neorados::IOContext control;

struct {
  int argc;
  char** argv;
} saved_args;

/* what the callback saw:  each event, and the thread it ran on */
struct Seen {
  std::mutex mtx;
  std::condition_variable cv;
  std::vector<rgw_lock_event> events;
  std::thread::id thread;
  int result = 0;
};
Seen seen;

int on_event(void* arg, const struct rgw_lock_event* ev)
{
  auto* s = static_cast<Seen*>(arg);
  std::lock_guard l{s->mtx};
  s->events.push_back(*ev);
  s->thread = std::this_thread::get_id();
  s->cv.notify_all();
  return s->result;
}

/* waits until `n` events have been seen, or `for_` passes */
bool wait_for(size_t n, std::chrono::seconds for_ = std::chrono::seconds(10))
{
  std::unique_lock l{seen.mtx};
  return seen.cv.wait_for(l, for_, [n] { return seen.events.size() >= n; });
}

uint64_t incarnation()
{
  return static_cast<rgw::sal::RadosStore*>(rgw::g_rgwlib->get_driver())
    ->getRados()->fsio_incarnation();
}

int recall(const std::string& key, uint64_t client)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  rgw_fsio_lock_msg m;
  m.type = rgw_fsio_lock_msg::RECALL;
  m.origin = sender->instance_id();
  m.bucket = bucket_name;
  m.key = key;
  m.client_id = client;
  rgw_fsio_lock_reply reply;
  int r = rgw::fsio::send(&dp, *sender, control, incarnation(), m,
			  std::chrono::seconds(10), &reply);
  return r < 0 ? r : reply.result;
}

/* an NFSv4 client, as FSAL_RGW passes it */
struct Client {
  uint64_t id;
  std::string reclaim;
  rgw_state_owner owner() const {
    rgw_state_owner o{};
    o.owner_type = RGW_STATE_OWNER_NFS4_CLIENT;
    o.client_id = id;
    o.reclaim_len = reclaim.size();
    o.reclaim = reclaim.data();
    return o;
  }
};

int deleg(struct rgw_file_handle* fh, rgw_open_fd fd, const Client& c,
	  uint32_t type)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const auto o = c.owner();
  ldpp_dout_fmt(&dp, 1, "rgw_deleg client {} type {}", c.id, type);
  const int r = rgw_deleg(fs, fh, fd, &o, type, RGW_DELEG_FLAG_NONE);
  ldpp_dout_fmt(&dp, 1, "rgw_deleg client {} type {}:  {}", c.id, type, r);
  return r;
}

/* a file and a per-open read open of it */
struct File {
  struct rgw_file_handle* fh = nullptr;
  std::vector<rgw_open_fd> fds;
};

/* a per-open open of `fh` by client `id`'s open-owner, as FSAL_RGW makes one */
int open_as(struct rgw_file_handle* fh, uint64_t id, int posix_flags,
	    rgw_open_fd* fd)
{
  rgw_state_owner o{};
  o.owner_type = RGW_STATE_OWNER_NFS4_OPEN;
  o.client_id = id;
  o.owner_len = 2;
  o.owner = "oo";
  rgw_open_args args{};
  args.owner = &o;
  return rgw_open2(fs, fh, fd, &args, posix_flags, RGW_OPEN_FLAG_NONE);
}

void make_file(const std::string& name, File* f, int opens = 1)
{
  struct stat st{};
  st.st_mode = 0644;
  ASSERT_EQ(0, rgw_create(fs, bucket_fh, name.c_str(), &st, RGW_SETATTR_MODE,
			  &f->fh, 0, RGW_CREATE_FLAG_NONE));
  for (int i = 0; i < opens; ++i) {
    rgw_open_fd fd = nullptr;
    ASSERT_EQ(0, rgw_open2(fs, f->fh, &fd, nullptr, O_RDONLY,
			   RGW_OPEN_FLAG_NONE));
    f->fds.push_back(fd);
  }
}

void drop_file(File* f)
{
  for (auto fd : f->fds) {
    (void)rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
    (void)rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  }
  (void)rgw_fh_rele(fs, f->fh, RGW_FH_RELE_FLAG_NONE);
}

/* `name`'s head as the sender reaches it:  its oid, pool and the bucket's
 * marker */
struct Head {
  std::string oid;
  neorados::IOContext ioc;
  std::string marker;
};

int head_of(const std::string& name, Head* hd,
	    const std::string& bkt = bucket_name)
{
  auto* store = static_cast<rgw::sal::RadosStore*>(rgw::g_rgwlib->get_driver());
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = store->load_bucket(&dp, rgw_bucket("", bkt), &b,
				 null_yield); r < 0) {
    return r;
  }
  rgw_raw_obj raw;
  store->getRados()->obj_to_raw(b->get_info().placement_rule,
				rgw_obj(b->get_key(), rgw_obj_key(name)), &raw);
  const auto pool = cluster.pool_lookup(raw.pool.name.c_str());
  if (pool < 0) {
    return static_cast<int>(pool);
  }
  hd->oid = raw.oid;
  hd->ioc = neorados::IOContext(pool);
  hd->marker = b->get_info().bucket.marker;
  return 0;
}

int foreign_join(const std::string& name, bool writer, uint64_t handle);
int foreign_join(const Head& hd, bool writer, uint64_t handle);

/* the sender's row `n`:  its incarnation's (rows numbered per
 * incarnation) */
rgw::fsio::lock_row srow(uint64_t n)
{
  return {sender->instance_id(), n};
}

/* the sender's gateway writes `d` to hd's lock record through its
 * coordinator, `expired` the incarnations presumed dead whose rows it
 * removes;  under its open 9, a reader, as lock state is only added under
 * an open on the head ((g3), 2026-12-27) */
int foreign_lockf(const Head& hd, const cls_rgw_fsio_lockf_delta& d,
		  boost::container::flat_set<uint64_t> expired = {})
{
  if (int r = foreign_join(hd, false, 9); r < 0) {
    return r;
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  return sender_locks->update(
    &dp, hd.ioc, hd.oid, hd.marker,
    [&](const std::optional<cls_rgw_fsio_lockf>&) {
      rgw::fsio::LockPlanned p{d};
      p.handles = {9};
      p.expired = expired;
      return p;
    });
}

/* the sender, another incarnation, joins `name` as a reader:  an open of
 * another gateway, through the object class as its gateway would */
int foreign_reader(const std::string& name)
{
  return foreign_join(name, false, 1);
}

/* the sender's handle `handle` joins `name`, as a writer or a reader */
int foreign_join(const std::string& name, bool writer, uint64_t handle)
{
  Head hd;
  if (int r = head_of(name, &hd); r < 0) {
    return r;
  }
  return foreign_join(hd, writer, handle);
}

/* the same, on hd;  a join again is answered already applied */
int foreign_join(const Head& hd, bool writer, uint64_t handle)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const auto& raw_oid = hd.oid;
  const auto& ioc = hd.ioc;
  cls_rgw_fsio_join_op in;
  in.caller = cls_rgw_fsio_handle{sender->instance_id(), handle};
  /* versioned:  a reader names the instance the OLH names, as its gateway
   * does */
  {
    ceph::buffer::list bl;
    boost::system::error_code ec;
    sender->execute(neorados::Object{raw_oid}, ioc,
		    neorados::ReadOp{}.get_xattr(RGW_ATTR_OLH_INFO, &bl),
		    nullptr, ceph::async::use_blocked[ec]);
    if (!ec) {
      RGWOLHInfo info;
      auto it = bl.cbegin();
      decode(info, it);
      in.instance = info.target.key.instance;
    }
  }
  in.seq = 1;
  in.writer = writer;
  in.nonce = handle;
  in.counter_seed = 10;
  in.marker = hd.marker;
  neorados::WriteOp op;
  op.exec(neorados::cls::rgw_fsio::join(in, nullptr));
  boost::system::error_code ec;
  ldpp_dout_fmt(&dp, 1, "foreign join of {} by {}", raw_oid,
		sender->instance_id());
  sender->execute(neorados::Object{raw_oid}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
  ldpp_dout_fmt(&dp, 1, "foreign join of {}:  {}", raw_oid, ec.message());
  return ceph::from_error_code(ec);
}

size_t seen_count()
{
  std::lock_guard l{seen.mtx};
  return seen.events.size();
}

} // anonymous namespace

TEST(FsioLock, INIT) {
  ASSERT_EQ(0, librgw_create(&lrgw, saved_args.argc, saved_args.argv));
  ASSERT_EQ(0, rgw_mount2(lrgw, uid.c_str(), access_key.c_str(),
			  secret_key.c_str(), "/", &fs, RGW_MOUNT_FLAG_NONE));
  struct stat st{};
  st.st_mode = 0755;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, bucket_name.c_str(), &st,
			 RGW_SETATTR_MODE, &bucket_fh, RGW_MKDIR_FLAG_NONE));
  ASSERT_EQ(0, cluster.init_with_context(g_ceph_context));
  ASSERT_EQ(0, cluster.connect());
  sender.emplace(neorados::RADOS::make_with_librados(cluster));
  sender_locks.emplace(*sender, [](uint64_t) { return true; });
  const auto id = cluster.pool_lookup(control_pool.c_str());
  ASSERT_GE(id, 0) << "no control pool " << control_pool;
  control.set_pool(id);
  /* the other gateway's key, naming its client (recovery core step 2:
   * liveness goes by the key's client), its client id its incarnation */
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  rgw::fsio::incarnation_record rec{ceph::real_clock::now(), ""};
  rec.client = sender->instance_id();
  ASSERT_EQ(0, rgw::fsio::incarnation_add(&dp, *sender, control,
					  sender->instance_id(), rec));
  ready = true;
}

/* a RECALL of a delegation the mount holds reaches its callback, on
 * librgw's own thread, with the handle key of the file it names and the
 * client;  several arrive in the order sent;  one for a client holding
 * none reaches no callback.  Each client's read delegation on its own
 * open (§7.4:  one per open) */
TEST(FsioLock, RecallReachesTheCallbackInOrder) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "recalled";
  File f;
  make_file(name, &f, 6);
  auto* fh = f.fh;
  ASSERT_EQ(0, deleg(fh, f.fds[0], Client{7, "host7"}, RGW_DELEG_READ));
  for (uint64_t c = 10; c < 15; ++c) {
    ASSERT_EQ(0, deleg(fh, f.fds[c - 9], Client{c, fmt::format("host{}", c)},
		       RGW_DELEG_READ))
      << "read delegations of different clients";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  ASSERT_EQ(0, recall(name, 7));
  ASSERT_TRUE(wait_for(1));
  {
    std::lock_guard l{seen.mtx};
    const auto& ev = seen.events.at(0);
    EXPECT_EQ(static_cast<uint32_t>(RGW_LOCK_EVENT_RECALL), ev.event);
    EXPECT_EQ(7u, ev.client_id);
    EXPECT_EQ(fh->fh_hk.bucket, ev.fh_hk.bucket) << "the file's own key";
    EXPECT_EQ(fh->fh_hk.object, ev.fh_hk.object);
    EXPECT_NE(std::this_thread::get_id(), seen.thread)
      << "delivered on librgw's thread";
  }
  for (uint64_t c = 10; c < 15; ++c) {
    ASSERT_EQ(0, recall(name, c));
  }
  ASSERT_TRUE(wait_for(6));
  {
    std::lock_guard l{seen.mtx};
    for (size_t i = 1; i < 6; ++i) {
      EXPECT_EQ(9 + i, seen.events.at(i).client_id) << "in the order sent";
    }
  }
  /* a client holding no delegation here */
  ASSERT_EQ(0, recall(name, 99));
  EXPECT_FALSE(wait_for(7, std::chrono::seconds(2)))
    << "a RECALL of a delegation this mount does not hold delivered";
  drop_file(&f);
}

/* §7.4, §6:  the grant check is the record's re-check against other
 * gateways' opens:  another incarnation's reader denies a write
 * delegation (-EAGAIN) and allows a read one */
TEST(FsioLock, DelegationConflictsWithAnotherIncarnationsOpen) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "foreign-reader";
  File f;
  make_file(name, &f);
  ASSERT_EQ(0, foreign_reader(name));
  EXPECT_EQ(-EAGAIN, deleg(f.fh, f.fds[0], Client{21, "host21"},
			   RGW_DELEG_WRITE));
  EXPECT_EQ(0, deleg(f.fh, f.fds[0], Client{21, "host21"}, RGW_DELEG_READ));
  drop_file(&f);
}

/* the sender's inbox, as another NFS gateway's:  the messages it
 * receives */
struct ForeignInbox : rgw::fsio::InboxSink {
  std::mutex mtx;
  std::condition_variable cv;
  std::vector<rgw_fsio_lock_msg> got;
  int handle(const rgw_fsio_lock_msg& m, uint64_t) override {
    std::lock_guard l{mtx};
    got.push_back(m);
    cv.notify_all();
    return 0;
  }
  bool wait(size_t n) {
    std::unique_lock l{mtx};
    return cv.wait_for(l, std::chrono::seconds(10),
		       [&] { return got.size() >= n; });
  }
};

/* §9 (R6):  the sender listed live, as a running gateway is:  a watch on
 * a liveness object (FSIO_RADOS_DESIGN.md §4.3);  a recall skips a
 * holder presence does not list */
struct ForeignLive : librados::WatchCtx2 {
  librados::IoCtx io;
  uint64_t handle = 0;
  void handle_notify(uint64_t id, uint64_t cookie, uint64_t,
		     ceph::buffer::list&) override {
    ceph::buffer::list none;
    io.notify_ack("fsio.live.0", id, cookie, none);
  }
  void handle_error(uint64_t, int) override {}
  int start() {
    if (int r = cluster.ioctx_create(control_pool.c_str(), io); r < 0) {
      return r;
    }
    (void)io.create("fsio.live.0", false);
    return io.watch2("fsio.live.0", &handle, this);
  }
  ~ForeignLive() override {
    if (handle) {
      io.unwatch2(handle);
    }
  }
};

/* §6 (D1b):  an open conflicting with another gateway's client's
 * delegation returns EAGAIN, and that gateway's inbox receives the
 * RECALL, naming the file and the client;  once it is returned, the open
 * succeeds */
TEST(FsioLock, OpenRecallsAnotherGatewaysDelegation) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const std::string name = "held-elsewhere";
  File f;
  make_file(name, &f, 0);
  Head hd;
  ASSERT_EQ(0, head_of(name, &hd));
  ForeignLive live;
  ASSERT_EQ(0, live.start()) << "the sender's liveness watch";
  ForeignInbox sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
  ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  /* stopped before `sink` goes, past a fatal failure too */
  auto stop_inbox = make_scope_guard([&inbox] { inbox->stop(); });
  /* the other gateway's coordinator grants its client a write delegation */
  const uint64_t other = sender->instance_id();
  {
    cls_rgw_fsio_lockf_delta d;
    rgw::fsio::lock_client c;
    c.owner_type = RGW_STATE_OWNER_NFS4_CLIENT;
    c.incarnation = other;
    c.client_id = 51;
    c.client_owner = "host51";
    d.add_clients[srow(1)] = c;
    d.add_delegs.push_back({srow(1), rgw::fsio::lock_deleg::WRITE});
    ASSERT_EQ(0, foreign_lockf(hd, d));
  }
  rgw_open_fd fd = nullptr;
  EXPECT_EQ(-EAGAIN, rgw_open2(fs, f.fh, &fd, nullptr, O_RDONLY,
			       RGW_OPEN_FLAG_NONE))
    << "opened against another gateway's write delegation";
  ASSERT_TRUE(sink.wait(1)) << "no RECALL reached the holder's inbox";
  {
    std::lock_guard l{sink.mtx};
    EXPECT_EQ(rgw_fsio_lock_msg::RECALL, sink.got.at(0).type);
    EXPECT_EQ(name, sink.got.at(0).key);
    EXPECT_EQ(51u, sink.got.at(0).client_id);
  }
  /* returned:  the open goes ahead */
  {
    cls_rgw_fsio_lockf_delta d;
    d.remove_delegs.push_back({srow(1), rgw::fsio::lock_deleg::WRITE});
    ASSERT_EQ(0, foreign_lockf(hd, d));
  }
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &fd, nullptr, O_RDONLY,
			 RGW_OPEN_FLAG_NONE));
  f.fds.push_back(fd);
  inbox->stop();
  drop_file(&f);
}

/* the sender's gateway grants its client `client` a delegation of
 * `type` on hd's file (`grant`), or takes it back */
int foreign_deleg(const Head& hd, uint64_t client, uint8_t type, bool grant)
{
  const uint64_t other = sender->instance_id();
  cls_rgw_fsio_lockf_delta d;
  if (grant) {
    rgw::fsio::lock_client c;
    c.owner_type = RGW_STATE_OWNER_NFS4_CLIENT;
    c.incarnation = other;
    c.client_id = client;
    c.client_owner = fmt::format("host{}", client);
    d.add_clients[srow(1)] = c;
    d.add_delegs.push_back({srow(1), type});
  } else {
    d.remove_delegs.push_back({srow(1), type});
  }
  return foreign_lockf(hd, d);
}

/* an S3 PUT of `name`, as radosgw writes it:  in a bucket with
 * versioning enabled, a new version */
int s3_put(const std::string& name, const std::string& data,
	   const std::string& bkt = bucket_name)
{
  auto* store = static_cast<rgw::sal::RadosStore*>(rgw::g_rgwlib->get_driver());
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = store->load_bucket(&dp, rgw_bucket("", bkt), &b,
				 null_yield); r < 0) {
    return r;
  }
  auto obj = b->get_object(rgw_obj_key(name));
  if (b->versioning_enabled()) {
    obj->gen_rand_obj_instance_name();
  }
  ACLOwner owner;
  owner.id = b->get_owner();
  auto writer = store->get_atomic_writer(
    &dp, null_yield, obj.get(), owner, nullptr, 0,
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
  req_context rctx{&dp, null_yield, nullptr};
  return writer->complete(data.size(), "", &mtime, ceph::real_time(),
			  attrs, std::nullopt, ceph::real_time(), nullptr,
			  nullptr, nullptr, nullptr, nullptr, rctx, 0);
}

/* the delegations hd's lock record holds:  none without one */
size_t delegs_on(const Head& hd)
{
  ceph::buffer::list bl;
  boost::system::error_code ec;
  neorados::ReadOp op;
  op.get_xattr("user.rgw.fsio.lockf", &bl, &ec);
  sender->execute(neorados::Object{hd.oid}, hd.ioc, std::move(op), nullptr,
		  ceph::async::use_blocked[ec]);
  if (ec || !bl.length()) {
    return 0;
  }
  cls_rgw_fsio_lockf l;
  auto it = bl.cbegin();
  decode(l, it);
  return l.table.delegs.size();
}

/* §6.3 (DECISIONS 2026-12-19):  an S3 PUT passes another gateway's
 * delegation, read or write, at once, its holder live or not:  nothing is
 * recalled, and the delegation stays */
TEST(FsioLock, S3PutPassesDelegations) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const auto lease = g_ceph_context->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_lease");
  const std::string name = "put-over-deleg";
  File f;
  make_file(name, &f, 0);
  Head hd;
  ASSERT_EQ(0, head_of(name, &hd));
  ForeignInbox sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
  ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  /* stopped before `sink` goes, past a fatal failure too */
  auto stop_inbox = make_scope_guard([&inbox] { inbox->stop(); });
  uint64_t client = 61;
  auto passes = [&](uint8_t type) {
    ++client;
    ASSERT_EQ(0, foreign_deleg(hd, client, type, true));
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(0, s3_put(name, "new content"));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, lease)
      << "waited on a delegation";
    EXPECT_EQ(1u, delegs_on(hd)) << "the delegation did not stay";
    EXPECT_EQ(0, foreign_deleg(hd, client, type, false));
  };
  for (const auto type : {rgw::fsio::lock_deleg::READ,
			  rgw::fsio::lock_deleg::WRITE}) {
    SCOPED_TRACE(fmt::format("type {}, its holder not live", int(type)));
    passes(type);
  }
  ForeignLive live;
  ASSERT_EQ(0, live.start()) << "the sender's liveness watch";
  for (const auto type : {rgw::fsio::lock_deleg::READ,
			  rgw::fsio::lock_deleg::WRITE}) {
    SCOPED_TRACE(fmt::format("type {}, its holder live", int(type)));
    passes(type);
  }
  {
    std::lock_guard l{sink.mtx};
    EXPECT_TRUE(sink.got.empty()) << "an S3 PUT recalled a delegation";
  }
  inbox->stop();
  drop_file(&f);
}

/* the bucket `name`, versioning enabled, made at its first use */
void versioned_bucket(const std::string& name, rgw_file_handle** fh)
{
  if (rgw_lookup(fs, fs->root_fh, name.c_str(), fh, nullptr, 0,
		 RGW_LOOKUP_FLAG_NONE) == 0) {
    return;
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  struct stat st{};
  st.st_mode = 0755;
  ASSERT_EQ(0, rgw_mkdir(fs, fs->root_fh, name.c_str(), &st, RGW_SETATTR_MODE,
			 fh, RGW_MKDIR_FLAG_NONE));
  auto* store = static_cast<rgw::sal::RadosStore*>(rgw::g_rgwlib->get_driver());
  std::unique_ptr<rgw::sal::Bucket> b;
  ASSERT_EQ(0, store->load_bucket(&dp, rgw_bucket("", name), &b, null_yield));
  b->get_info().flags |= BUCKET_VERSIONED;
  ASSERT_EQ(0, b->put_info(&dp, false, ceph::real_time(), null_yield));
}

/* the same through a versioned PUT, whose link makes the new current
 * version (set_olh):  the read delegation on the key's OLH head stays */
TEST(FsioLock, VersionedPutPassesAReadDelegation) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const auto lease = g_ceph_context->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_lease");
  const std::string vb = bucket_name + "-v";
  rgw_file_handle* vfh = nullptr;
  ASSERT_NO_FATAL_FAILURE(versioned_bucket(vb, &vfh));
  (void)rgw_fh_rele(fs, vfh, RGW_FH_RELE_FLAG_NONE);
  const std::string name = "vput-over-deleg";
  ASSERT_EQ(0, s3_put(name, "v1", vb));
  Head hd;
  ASSERT_EQ(0, head_of(name, &hd, vb));
  ForeignLive live;
  ASSERT_EQ(0, live.start()) << "the sender's liveness watch";
  ForeignInbox sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
  ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  /* stopped before `sink` goes, past a fatal failure too */
  auto stop_inbox = make_scope_guard([&inbox] { inbox->stop(); });
  ASSERT_EQ(0, foreign_deleg(hd, 72, rgw::fsio::lock_deleg::READ, true));
  ASSERT_EQ(1u, delegs_on(hd));
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(0, s3_put(name, "v2", vb));
  EXPECT_LT(std::chrono::steady_clock::now() - t0, lease)
    << "waited on a read delegation";
  EXPECT_EQ(1u, delegs_on(hd)) << "the read delegation did not outlive the "
    "change of the current version";
  {
    std::lock_guard l{sink.mtx};
    EXPECT_TRUE(sink.got.empty()) << "an S3 PUT recalled a delegation";
  }
  inbox->stop();
}

/* §6.3 (2026-12-21):  an NFS remove or rename of a file another gateway's
 * client has a delegation of, read or write, returns EAGAIN with nothing
 * changed, that gateway's inbox receiving the RECALL;  a rename for either
 * name.  Returned, it goes ahead.  The same in a versioned bucket */
TEST(FsioLock, RemoveAndRenameRecallDelegations) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  ForeignLive live;
  ASSERT_EQ(0, live.start()) << "the sender's liveness watch";
  ForeignInbox sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
  ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  /* stopped before `sink` goes, past a fatal failure too */
  auto stop_inbox = make_scope_guard([&inbox] { inbox->stop(); });
  size_t recalls = 0;
  uint64_t client = 80;
  auto there = [](rgw_file_handle* dir, const std::string& name) {
    rgw_file_handle* fh = nullptr;
    const int r = rgw_lookup(fs, dir, name.c_str(), &fh, nullptr, 0,
			     RGW_LOOKUP_FLAG_NONE);
    if (r == 0) {
      (void)rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
    }
    return r == 0;
  };
  /* `op` while `held` is delegated, then once it is returned */
  auto recalls_first = [&](const std::string& bkt, const std::string& held,
			   uint8_t type, auto op, auto unchanged) {
    Head hd;
    ASSERT_EQ(0, head_of(held, &hd, bkt));
    ++client;
    ASSERT_EQ(0, foreign_deleg(hd, client, type, true));
    EXPECT_EQ(-EAGAIN, op());
    EXPECT_TRUE(unchanged());
    EXPECT_EQ(1u, delegs_on(hd));
    ASSERT_TRUE(sink.wait(++recalls)) << "no RECALL reached the holder's inbox";
    {
      std::lock_guard l{sink.mtx};
      EXPECT_EQ(rgw_fsio_lock_msg::RECALL, sink.got.back().type);
      EXPECT_EQ(held, sink.got.back().key);
      EXPECT_EQ(client, sink.got.back().client_id);
    }
    ASSERT_EQ(0, foreign_deleg(hd, client, type, false));
    EXPECT_EQ(0, op());
  };
  const std::string vb = bucket_name + "-v";
  rgw_file_handle* vfh = nullptr;
  ASSERT_NO_FATAL_FAILURE(versioned_bucket(vb, &vfh));
  for (const auto& [bkt, dir] : {std::pair{bucket_name, bucket_fh},
				 std::pair{vb, vfh}}) {
    for (const auto type : {rgw::fsio::lock_deleg::READ,
			    rgw::fsio::lock_deleg::WRITE}) {
      SCOPED_TRACE(fmt::format("{}, type {}", bkt, int(type)));
      const std::string a = fmt::format("gone-{}", int(type)), b = a + "-new";
      ASSERT_EQ(0, s3_put(a, "a", bkt));
      recalls_first(bkt, a, type,
		    [&] { return rgw_unlink(fs, dir, a.c_str(),
					    RGW_UNLINK_FLAG_NONE); },
		    [&] { return there(dir, a); });
      EXPECT_FALSE(there(dir, a));
      auto rename = [&] {
	return rgw_rename(fs, dir, a.c_str(), dir, b.c_str(),
			  RGW_RENAME_FLAG_NONE);
      };
      ASSERT_EQ(0, s3_put(a, "a", bkt));
      ASSERT_TRUE(there(dir, a));
      recalls_first(bkt, a, type, rename,
		    [&] { return there(dir, a) && !there(dir, b); });
      EXPECT_TRUE(there(dir, b) && !there(dir, a));
      /* the name it replaces */
      ASSERT_EQ(0, s3_put(a, "longer", bkt));
      ASSERT_TRUE(there(dir, a));
      recalls_first(bkt, b, type, rename,
		    [&] { return there(dir, a) && there(dir, b); });
      EXPECT_TRUE(there(dir, b) && !there(dir, a));
      EXPECT_EQ(0, rgw_unlink(fs, dir, b.c_str(), RGW_UNLINK_FLAG_NONE));
    }
  }
  (void)rgw_fh_rele(fs, vfh, RGW_FH_RELE_FLAG_NONE);
  inbox->stop();
}

/* the sender's gateway live, its inbox read:  what a delegation of its client's
 * is recalled by */
struct RecallsSeen {
  ForeignLive live;
  ForeignInbox sink;
  std::shared_ptr<rgw::fsio::Inbox> inbox;
  size_t recalls = 0;

  void start() {
    const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
    ASSERT_EQ(0, live.start()) << "the sender's liveness watch";
    inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
    ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  }
  /* stopped before `sink` goes, past a fatal failure too */
  ~RecallsSeen() {
    if (inbox) {
      inbox->stop();
    }
  }
  /* one more, of `client`'s on `name` */
  void one(const std::string& name, uint64_t client) {
    ASSERT_TRUE(sink.wait(++recalls)) << "no RECALL reached the holder's inbox";
    std::lock_guard l{sink.mtx};
    EXPECT_EQ(rgw_fsio_lock_msg::RECALL, sink.got.back().type);
    EXPECT_EQ(name, sink.got.back().key);
    EXPECT_EQ(client, sink.got.back().client_id);
  }
};

/* a new object of S3's, and its handle */
void put_file(const std::string& name, File* f,
	      rgw_file_handle* dir = bucket_fh,
	      const std::string& bkt = bucket_name)
{
  ASSERT_EQ(0, s3_put(name, "a", bkt));
  ASSERT_EQ(0, rgw_lookup(fs, dir, name.c_str(), &f->fh, nullptr, 0,
			  RGW_LOOKUP_FLAG_NONE));
}

bool name_there(rgw_file_handle* dir, const std::string& name)
{
  rgw_file_handle* fh = nullptr;
  const int r = rgw_lookup(fs, dir, name.c_str(), &fh, nullptr, 0,
			   RGW_LOOKUP_FLAG_NONE);
  if (r == 0) {
    (void)rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  }
  return r == 0;
}

int chmod_of(struct rgw_file_handle* fh, mode_t mode)
{
  struct stat st{};
  st.st_mode = mode;
  return rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE, RGW_SETATTR_FLAG_NONE);
}

mode_t mode_of(struct rgw_file_handle* fh)
{
  struct stat st{};
  EXPECT_EQ(0, rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE));
  return st.st_mode & 07777;
}

rgw::RGWLibFS* lib_fs() {
  return static_cast<rgw::RGWLibFS*>(fs->fs_private);
}

/* §6.3 (C3):  an NFS attribute change of a file while another gateway's client
 * has a delegation of it, read or write, changes nothing:  the delegation is
 * recalled, and the client told to try again */
TEST(FsioLock, AttrChangeRecallsDelegations) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  RecallsSeen seen;
  ASSERT_NO_FATAL_FAILURE(seen.start());
  uint64_t client = 90;
  for (const auto type : {rgw::fsio::lock_deleg::READ,
			  rgw::fsio::lock_deleg::WRITE}) {
    SCOPED_TRACE(fmt::format("type {}", int(type)));
    const auto name = fmt::format("chmod-{}", int(type));
    File f;
    ASSERT_NO_FATAL_FAILURE(put_file(name, &f));
    ASSERT_EQ(0, chmod_of(f.fh, 0640));
    Head hd;
    ASSERT_EQ(0, head_of(name, &hd));
    ++client;
    ASSERT_EQ(0, foreign_deleg(hd, client, type, true));
    EXPECT_EQ(-EAGAIN, chmod_of(f.fh, 0600));
    EXPECT_EQ(0640u, mode_of(f.fh));
    ASSERT_NO_FATAL_FAILURE(seen.one(name, client));
    EXPECT_EQ(1u, delegs_on(hd));
    ASSERT_EQ(0, foreign_deleg(hd, client, type, false));
    EXPECT_EQ(0, chmod_of(f.fh, 0600));
    EXPECT_EQ(0600u, mode_of(f.fh));
    drop_file(&f);
  }
}

/* the same, versioned, a delete marker current:  the change is one call on the
 * OLH head, which looks at the delegations itself.  By the driver, librgw's
 * handle being of a name S3 has removed */
TEST(FsioLock, AttrChangeOverAMarkerRecallsDelegations) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  RecallsSeen seen;
  ASSERT_NO_FATAL_FAILURE(seen.start());
  const std::string vb = bucket_name + "-v";
  rgw_file_handle* vfh = nullptr;
  ASSERT_NO_FATAL_FAILURE(versioned_bucket(vb, &vfh));
  (void)rgw_fh_rele(fs, vfh, RGW_FH_RELE_FLAG_NONE);
  std::unique_ptr<rgw::sal::Bucket> b;
  ASSERT_EQ(0, rgw::g_rgwlib->get_driver()->load_bucket(
	      &dp, rgw_bucket("", vb), &b, null_yield));
  auto* fd = lib_fs()->fsio_driver(b.get());
  ASSERT_NE(nullptr, fd);
  uint64_t client = 100;
  for (const auto type : {rgw::fsio::lock_deleg::READ,
			  rgw::fsio::lock_deleg::WRITE}) {
    SCOPED_TRACE(fmt::format("type {}", int(type)));
    const auto name = fmt::format("chmod-marker-{}", int(type));
    ASSERT_EQ(0, s3_put(name, "a", vb));
    Head hd;
    ASSERT_EQ(0, head_of(name, &hd, vb));
    ++client;
    ASSERT_EQ(0, foreign_deleg(hd, client, type, true));
    {
      auto obj = b->get_object(rgw_obj_key(name));
      auto del = obj->get_delete_op();
      del->params.bucket_owner = b->get_owner();
      del->params.versioning_status = b->get_info().versioning_status();
      ASSERT_EQ(0, del->delete_obj(&dp, null_yield, 0));
    }
    ASSERT_EQ(1u, delegs_on(hd)) << "S3's delete does not end it";
    auto change = [&] {
      rgw::sal::FSIOAttrSet set;
      set.mode = 0600;
      rgw::sal::FSIOView view;
      return fd->setattrs(&dp, rgw_obj_key(name), set, {}, nullptr, view,
			  nullptr, nullptr, 0);
    };
    EXPECT_EQ(-EAGAIN, change());
    ASSERT_NO_FATAL_FAILURE(seen.one(name, client));
    EXPECT_EQ(1u, delegs_on(hd));
    ASSERT_EQ(0, foreign_deleg(hd, client, type, false));
    /* the holder's open is there still:  a success, applied nowhere (RADOS
     * design §3.9, step 5a) */
    EXPECT_EQ(0, change());
  }
}

/* a directory's attributes are its object's:  a change that is denied, here for
 * the object's owner, leaves the handle's as they were */
TEST(FsioLock, AFailedChangeOfADirectoryIsNotReported) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const std::string name = "chmod-dir";
  struct stat st{};
  st.st_mode = 0755;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_mkdir(fs, bucket_fh, name.c_str(), &st, RGW_SETATTR_MODE,
			 &fh, RGW_MKDIR_FLAG_NONE));
  ASSERT_EQ(0, chmod_of(fh, 0750));
  std::unique_ptr<rgw::sal::Bucket> b;
  ASSERT_EQ(0, rgw::g_rgwlib->get_driver()->load_bucket(
	      &dp, rgw_bucket("", bucket_name), &b, null_yield));
  auto owned_by = [&](const rgw_owner& owner) {
    RGWAccessControlPolicy acl;
    acl.create_default(owner, "");
    ceph::buffer::list bl;
    encode(acl, bl);
    return b->get_object(rgw_obj_key(name + "/"))->modify_obj_attrs(
      RGW_ATTR_ACL, bl, null_yield, &dp, 0);
  };
  ASSERT_EQ(0, owned_by(rgw_user("", "someone-else")));
  EXPECT_EQ(-EACCES, chmod_of(fh, 0700));
  EXPECT_EQ(0750u, mode_of(fh));
  ASSERT_EQ(0, owned_by(b->get_owner()));
  /* the object changed since the handle read it:  the client sends it again
   * (RADOS design §3.9, step 2) */
  EXPECT_EQ(-EAGAIN, chmod_of(fh, 0700));
  EXPECT_EQ(0750u, mode_of(fh));
  EXPECT_EQ(0, chmod_of(fh, 0700));
  EXPECT_EQ(0700u, mode_of(fh));
  (void)rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  EXPECT_EQ(0, rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE));
}

/* §6.3 (C9):  a delegation granted to another gateway's client after the look
 * that rgw_unlink() and rgw_rename() take first:  the change itself is refused,
 * the delegation recalled and the client told to try again, a rename's hold not
 * left.  Here that look is passed by */
TEST(FsioLock, AGrantThatCrossesARemoveOrRenameIsRecalled) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  RecallsSeen seen;
  ASSERT_NO_FATAL_FAILURE(seen.start());
  auto* dir = rgw::get_rgwfh(bucket_fh);
  uint64_t client = 110;
  for (const auto type : {rgw::fsio::lock_deleg::READ,
			  rgw::fsio::lock_deleg::WRITE}) {
    for (const bool rename : {false, true}) {
      SCOPED_TRACE(fmt::format("{}, type {}", rename ? "a rename" : "a remove",
			       int(type)));
      const auto name = fmt::format("crossed-{}-{}", rename ? "mv" : "rm",
				    int(type));
      const auto to = name + "-new";
      auto change = [&] {
	return rename ?
	  lib_fs()->rename(dir, dir, name.c_str(), to.c_str(),
			   RGW_RENAME_FLAG_NONE) :
	  lib_fs()->unlink(dir, name.c_str());
      };
      File f;
      ASSERT_NO_FATAL_FAILURE(put_file(name, &f));
      Head hd;
      ASSERT_EQ(0, head_of(name, &hd));
      ++client;
      ASSERT_EQ(0, foreign_deleg(hd, client, type, true));
      EXPECT_EQ(-EAGAIN, change());
      ASSERT_NO_FATAL_FAILURE(seen.one(name, client));
      EXPECT_TRUE(name_there(bucket_fh, name));
      EXPECT_FALSE(name_there(bucket_fh, to));
      EXPECT_EQ(1u, delegs_on(hd));
      ASSERT_EQ(0, foreign_deleg(hd, client, type, false));
      EXPECT_EQ(0, change());
      EXPECT_FALSE(name_there(bucket_fh, name));
      EXPECT_EQ(rename, name_there(bucket_fh, to));
      drop_file(&f);
    }
  }
}

/* §6.3:  a delegation of the gateway's own client's is ganesha's to check:  the
 * driver and the class refuse no attribute change, remove or rename for it */
TEST(FsioLock, ItsOwnClientsDelegationRefusesNoChange) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const Client own{120, "host120"};
  for (const uint32_t type : {RGW_DELEG_READ, RGW_DELEG_WRITE}) {
    for (const bool rename : {false, true}) {
      if (rename && type == RGW_DELEG_WRITE) {
	continue;		// open for writing:  a rename is refused (EPERM)
      }
      SCOPED_TRACE(fmt::format("type {}{}", type, rename ? ", a rename" : ""));
      auto name = fmt::format("own-{}-{}", type, rename ? "mv" : "rm");
      File f;
      ASSERT_NO_FATAL_FAILURE(put_file(name, &f));
      rgw_open_fd fd = nullptr;
      ASSERT_EQ(0, open_as(f.fh, own.id,
			   type == RGW_DELEG_WRITE ? O_RDWR : O_RDONLY, &fd));
      f.fds.push_back(fd);
      ASSERT_EQ(0, deleg(f.fh, fd, own, type));
      Head hd;
      ASSERT_EQ(0, head_of(name, &hd));
      ASSERT_EQ(1u, delegs_on(hd));
      EXPECT_EQ(0, chmod_of(f.fh, 0600));
      EXPECT_EQ(0600u, mode_of(f.fh));
      EXPECT_EQ(1u, delegs_on(hd));
      if (rename) {
	EXPECT_EQ(0, rgw_rename(fs, bucket_fh, name.c_str(), bucket_fh,
				(name + "-new").c_str(), RGW_RENAME_FLAG_NONE));
	EXPECT_TRUE(name_there(bucket_fh, name + "-new"));
      } else {
	EXPECT_EQ(0, rgw_unlink(fs, bucket_fh, name.c_str(),
				RGW_UNLINK_FLAG_NONE));
      }
      EXPECT_FALSE(name_there(bucket_fh, name));
      drop_file(&f);
    }
  }
}

/* the sender's gateway writes (`add`) or removes its open 9's share
 * deny `deny` on hd's file, under its client's row (DECISIONS
 * 2026-12-11);  the removal takes the client with it */
int foreign_deny(const Head& hd, uint8_t deny, bool add)
{
  static uint64_t n = 0;
  const uint64_t other = sender->instance_id();
  cls_rgw_fsio_lockf_delta d;
  if (add) {
    rgw::fsio::lock_client c;
    c.owner_type = RGW_STATE_OWNER_NFS4_CLIENT;
    c.incarnation = other;
    c.client_id = 9;
    d.add_clients[{other, ++n}] = c;
    d.add_denies.push_back({{other, n}, 9, deny});
  } else {
    d.remove_denies.push_back({{other, n}, 9, deny});
  }
  return foreign_lockf(hd, d);
}

/* an open's owner:  a v4 open owner of client 501 */
const rgw_state_owner open_owner{RGW_STATE_OWNER_NFS4_OPEN, 501, 0, 0,
				 nullptr, 2, "oo", 7, "host501"};

/* an open;  with share denies, under open_owner (rgw_open_args.owner) */
int open_fd(struct rgw_file_handle* fh, rgw_open_fd* fd, uint32_t posix,
	    uint32_t flags, const rgw_state_owner* owner = &open_owner)
{
  *fd = nullptr;
  rgw_open_args args{};
  args.owner = owner;
  const bool v3 = flags & RGW_OPEN_FLAG_V3;
  return rgw_open2(fs, fh, fd, v3 && !(flags & RGW_OPEN_FLAG_DENY_MASK) ?
		   nullptr : &args, posix, flags);
}

void drop_fd(rgw_open_fd fd)
{
  if (fd) {
    (void)rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
    (void)rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  }
}

/* §6, §7.5 (D2):  another gateway's share deny refuses this gateway's
 * open, with librgw's own code:  deny read any open, deny write a write
 * open;  DENY_WRITE not a write through the global open_fd,
 * DENY_WRITE_MAND that too */
TEST(FsioLock, AnotherGatewaysShareDenyRefusesAnOpen) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  using deny = rgw::fsio::lock_deny;
  struct Case {
    uint8_t d;
    uint32_t posix, flags;
    int want;
    const char* what;
  };
  const Case cases[] = {
    {deny::READ, O_RDONLY, RGW_OPEN_FLAG_NONE, -RGW_ERR_SHARE_DENIED,
     "deny read refuses a read open"},
    {deny::WRITE, O_RDONLY, RGW_OPEN_FLAG_NONE, 0,
     "deny write passes a read open"},
    {deny::WRITE, O_RDWR, RGW_OPEN_FLAG_NONE, -RGW_ERR_SHARE_DENIED,
     "deny write refuses a write open"},
    {deny::WRITE, O_RDWR, RGW_OPEN_FLAG_V3, 0,
     "deny write passes the global open's write"},
    {deny::WRITE_MAND, O_RDWR, RGW_OPEN_FLAG_V3, -RGW_ERR_SHARE_DENIED,
     "DENY_WRITE_MAND refuses even the global open's write"},
  };
  int i = 0;
  for (const auto& c : cases) {
    const std::string name = fmt::format("denied-{}", i++);
    File f;
    make_file(name, &f, 0);
    Head hd;
    ASSERT_EQ(0, head_of(name, &hd));
    ASSERT_EQ(0, foreign_deny(hd, c.d, true));
    rgw_open_fd fd = nullptr;
    EXPECT_EQ(c.want, open_fd(f.fh, &fd, c.posix, c.flags)) << c.what;
    if (c.want == 0) {
      if (c.flags & RGW_OPEN_FLAG_V3) {
	fd = nullptr;			// the global:  the file's
      }
      drop_fd(fd);
    } else {
      EXPECT_EQ(nullptr, fd) << c.what << ":  an open handed back";
    }
    EXPECT_EQ(0, foreign_deny(hd, c.d, false));
    drop_file(&f);
  }
}

/* §7.5:  this gateway's share deny refuses another gateway's join, and is
 * refused against another gateway's open;  a downgrade (rgw_reopen2)
 * replaces it, the close removes it;  denies on the global open_fd, a
 * deny with no owner (at the open or its downgrade), or other flags on
 * rgw_reopen2, are -EINVAL */
TEST(FsioLock, ShareDenyAgainstAnotherGateway) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  /* refused against another gateway's reader:  the open not made */
  {
    File f;
    make_file("deny-vs-reader", &f, 0);
    ASSERT_EQ(0, foreign_join("deny-vs-reader", false, 1));
    rgw_open_fd fd = nullptr;
    EXPECT_EQ(-RGW_ERR_SHARE_DENIED,
	      open_fd(f.fh, &fd, O_RDONLY, RGW_OPEN_FLAG_DENY_READ))
      << "deny read against another gateway's reader";
    EXPECT_EQ(nullptr, fd);
    EXPECT_EQ(0, open_fd(f.fh, &fd, O_RDONLY, RGW_OPEN_FLAG_DENY_WRITE))
      << "deny write beside another gateway's reader";
    drop_fd(fd);
    drop_file(&f);
  }
  /* enforced on another gateway's joins, until downgraded */
  {
    File f;
    make_file("deny-enforced", &f, 0);
    rgw_open_fd fd = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &fd, O_RDWR, RGW_OPEN_FLAG_DENY_WRITE_MAND));
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_SHARE_DENIED,
	      foreign_join("deny-enforced", true, 2))
      << "another gateway's writer past DENY_WRITE_MAND";
    EXPECT_EQ(0, foreign_join("deny-enforced", false, 3))
      << "another gateway's reader";
    ASSERT_EQ(0, rgw_reopen2(fd, O_RDWR, RGW_OPEN_FLAG_NONE));
    EXPECT_EQ(0, foreign_join("deny-enforced", true, 4))
      << "the downgrade removed the deny";
    drop_fd(fd);
    drop_file(&f);
  }
  /* removed at the close */
  {
    File f;
    make_file("deny-closed", &f, 0);
    rgw_open_fd fd = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &fd, O_RDONLY, RGW_OPEN_FLAG_DENY_READ));
    drop_fd(fd);
    EXPECT_EQ(0, foreign_join("deny-closed", false, 5))
      << "the close removed the deny";
    drop_file(&f);
  }
  /* validation */
  {
    File f;
    make_file("deny-validation", &f, 1);
    rgw_open_fd g = nullptr;
    EXPECT_EQ(-EINVAL, open_fd(f.fh, &g, O_RDONLY,
			       RGW_OPEN_FLAG_V3 | RGW_OPEN_FLAG_DENY_READ))
      << "denies on the global open_fd";
    EXPECT_EQ(-EINVAL, rgw_reopen2(f.fds[0], O_RDONLY, RGW_OPEN_FLAG_CREATE))
      << "a flag other than the denies on rgw_reopen2";
    EXPECT_EQ(-EINVAL, open_fd(f.fh, &g, O_RDONLY, RGW_OPEN_FLAG_DENY_READ,
			       nullptr))
      << "a deny with no owner";
    EXPECT_EQ(nullptr, g);
    EXPECT_EQ(-EINVAL, rgw_reopen2(f.fds[0], O_RDONLY, RGW_OPEN_FLAG_DENY_READ))
      << "a downgrade's deny on an open made with no owner";
    drop_file(&f);
  }
}

/* the file's content, through a read open of its own */
std::string read_all(struct rgw_file_handle* fh)
{
  rgw_open_fd fd = nullptr;
  if (rgw_open2(fs, fh, &fd, nullptr, O_RDONLY, RGW_OPEN_FLAG_NONE) < 0) {
    return "<open failed>";
  }
  char buf[256];
  struct iovec iov{buf, sizeof(buf)};
  uint64_t n = 0;
  const int r = rgw_readv(fd, &iov, 1, 0, &n, RGW_READ_FLAG_NONE);
  (void)rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  (void)rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  return r < 0 ? "<read failed>" : std::string(buf, n);
}

/* §7.5 (D-13):  a reopen whose deny another gateway's open refuses leaves its
 * open as it was:  no write access gained or given up, nothing truncated.  One
 * not refused does both */
TEST(FsioLock, ARefusedReopenChangesNothing) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string data = "0123456789";
  auto write_x = [](rgw_open_fd fd) {
    char x[] = "x";
    struct iovec iov{x, 1};
    uint64_t n = 0;
    return rgw_writev2(fd, &iov, 1, 0, &n, nullptr, RGW_WRITE_FLAG_NONE);
  };
  int n = 0;
  for (const int from : {O_RDONLY, O_RDWR}) {
    for (const int to : {O_RDONLY, O_RDWR, O_RDWR | O_TRUNC}) {
      SCOPED_TRACE(fmt::format("from {:o} to {:o}", from, to));
      const auto name = fmt::format("reopened{}", n++);
      File f;
      ASSERT_EQ(0, s3_put(name, data));
      ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &f.fh, nullptr, 0,
			      RGW_LOOKUP_FLAG_NONE));
      Head hd;
      ASSERT_EQ(0, head_of(name, &hd));
      ASSERT_EQ(0, foreign_join(name, false, 1));
      rgw_open_fd fd = nullptr;
      ASSERT_EQ(0, open_fd(f.fh, &fd, from, RGW_OPEN_FLAG_NONE));
      EXPECT_EQ(-RGW_ERR_SHARE_DENIED,
		rgw_reopen2(fd, to, RGW_OPEN_FLAG_DENY_READ))
	<< "a deny of reads, another gateway's reader there";
      EXPECT_EQ(data, read_all(f.fh));
      if (from == O_RDONLY) {
	/* no writer here:  another gateway's client may be promised so */
	EXPECT_EQ(0, foreign_deleg(hd, 131, rgw::fsio::lock_deleg::READ, true))
	  << "the refused writer still counted";
	EXPECT_EQ(0, foreign_deleg(hd, 131, rgw::fsio::lock_deleg::READ, false));
	EXPECT_GT(0, write_x(fd)) << "a read open writes";
      } else {
	EXPECT_EQ(0, write_x(fd)) << "its write access gone";
      }
      /* a deny that nobody's open refuses */
      EXPECT_EQ(0, rgw_reopen2(fd, to, RGW_OPEN_FLAG_DENY_WRITE));
      EXPECT_EQ(-CLS_RGW_ERR_FSIO_SHARE_DENIED, foreign_join(name, true, 2));
      if (to & O_RDWR) {
	EXPECT_EQ(0, write_x(fd));
      } else {
	EXPECT_GT(0, write_x(fd));
      }
      drop_fd(fd);
      const auto want = (to & O_TRUNC) ? std::string("x") :
	(from == O_RDWR || (to & O_RDWR)) ? "x" + data.substr(1) : data;
      EXPECT_EQ(want, read_all(f.fh));
      drop_file(&f);
    }
  }
}

/* §6.3 (2026-12-09):  a write delegation is a forward proposal, a write
 * open from the grant, bound to the content as of then:  an S3 PUT passes
 * it at once;  the delegated client's later write builds from the content
 * it joined, not the PUT's, and publishes over the PUT (last writer
 * wins);  one that wrote nothing publishes nothing, the PUT's content
 * staying */
TEST(FsioLock, WriteDelegationIsAForwardProposal) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const auto lease = g_ceph_context->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_lease");
  for (const bool writes : {true, false}) {
    const std::string name = writes ? "forward-written" : "forward-unwritten";
    File f;
    make_file(name, &f, 0);
    ASSERT_EQ(0, s3_put(name, "0123456789"));
    rgw_open_fd fd = nullptr;
    ASSERT_EQ(0, rgw_open2(fs, f.fh, &fd, nullptr, O_RDWR,
			   RGW_OPEN_FLAG_NONE));
    ASSERT_EQ(0, deleg(f.fh, fd, Client{71, "host71"}, RGW_DELEG_WRITE));
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(0, s3_put(name, "SSSSSSSSSSSSSSSS"));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, lease)
      << "the PUT waited on a write delegation";
    if (writes) {
      char ab[] = "ab";
      struct iovec iov{ab, 2};
      uint64_t n = 0;
      ASSERT_EQ(0, rgw_writev2(fd, &iov, 1, 0, &n, nullptr,
			       RGW_WRITE_FLAG_NONE));
    }
    /* the close returns the delegation, publishing first */
    ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
    (void)rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
    if (writes) {
      EXPECT_EQ("ab23456789", read_all(f.fh))
	<< "the write built from the content it joined, published last";
    } else {
      EXPECT_EQ("SSSSSSSSSSSSSSSS", read_all(f.fh))
	<< "a write delegation that wrote nothing reverted the PUT";
    }
    drop_file(&f);
  }
}

/* §6.3 (C9):  no delegation while a rename of another gateway's holds the file, or
 * while the current version of a versioned one is changing, S3's change too:  none
 * granted, -EAGAIN, and granted once that is over */
TEST(FsioLock, NoDelegationDuringARenameOrAVersionsChange) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const Client c{37, "host37"};
  auto run = [](const Head& hd, neorados::WriteOp op) {
    boost::system::error_code ec;
    sender->execute(neorados::Object{hd.oid}, hd.ioc, std::move(op),
		    ceph::async::use_blocked[ec]);
    return ceph::from_error_code(ec);
  };
  /* the renamer alive:  its key there, so that its hold stands */
  const auto control = rgw::init_iocontext(
    &dp, *sender, rgw_pool(control_pool), rgw::create, ceph::async::use_blocked);
  const uint64_t renamer = sender->instance_id();
  rgw::fsio::incarnation_record rec{ceph::real_clock::now(), ""};
  rec.client = renamer;
  ASSERT_EQ(0, rgw::fsio::incarnation_add(&dp, *sender, control, renamer, rec));
  auto remove_key = make_scope_guard([&] {
    (void)rgw::fsio::incarnation_remove(&dp, *sender, control, renamer);
  });
  const std::string vb = bucket_name + "-v";
  rgw_file_handle* vfh = nullptr;
  ASSERT_NO_FATAL_FAILURE(versioned_bucket(vb, &vfh));
  for (const bool version : {false, true}) {
    SCOPED_TRACE(version ? "a version's change" : "a rename");
    const std::string name = version ? "deleg-changing" : "deleg-renamed";
    File f;
    ASSERT_NO_FATAL_FAILURE(put_file(name, &f, version ? vfh : bucket_fh,
				     version ? vb : bucket_name));
    Head hd;
    ASSERT_EQ(0, head_of(name, &hd, version ? vb : bucket_name));
    rgw_open_fd fd = nullptr;
    ASSERT_EQ(0, open_as(f.fh, c.id, O_RDONLY, &fd));
    f.fds.push_back(fd);
    const std::string pending = RGW_ATTR_OLH_PENDING_PREFIX "fsio-lock-test";
    auto change = [&](bool begins) {
      neorados::WriteOp op;
      if (version && begins) {
	ceph::buffer::list bl;
	bl.append("x");
	op.setxattr(pending, std::move(bl));
      } else if (version) {
	op.rmxattr(pending);
      } else {
	cls_rgw_fsio_replace_op in;
	in.mode = static_cast<uint8_t>(
	  begins ? cls_rgw_fsio::replace_mode::RENAME_HOLD :
	  cls_rgw_fsio::replace_mode::RELEASE_HOLD);
	in.caller = {renamer, 77};
	in.marker = hd.marker;
	op.exec(neorados::cls::rgw_fsio::replace_head(in, nullptr));
      }
      return run(hd, std::move(op));
    };
    ASSERT_EQ(0, change(true));
    EXPECT_EQ(-EAGAIN, deleg(f.fh, fd, c, RGW_DELEG_READ));
    EXPECT_EQ(0u, delegs_on(hd));
    ASSERT_EQ(0, change(false));
    EXPECT_EQ(0, deleg(f.fh, fd, c, RGW_DELEG_READ));
    EXPECT_EQ(1u, delegs_on(hd));
    drop_file(&f);
  }
  (void)rgw_fh_rele(fs, vfh, RGW_FH_RELE_FLAG_NONE);
}

/* §7.4 (2026-12-30):  no write delegation while another client has the file
 * open at this gateway, reading or not, nor beside an open whose client is not
 * known:  ganesha looks only at its writers.  The client's own opens, the
 * global one and a read delegation are no matter */
TEST(FsioLock, NoWriteDelegationBesideAnotherClientsOpen) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const Client a{35, "host35"};
  struct {
    const char* what;
    std::optional<uint64_t> client;	// none:  opened with no owner
    int posix_flags;
    uint32_t flags;
    int expected;
  } const cases[] = {
    {"another's, reading", 36, O_RDONLY, RGW_OPEN_FLAG_NONE, -EAGAIN},
    {"another's, writing", 36, O_RDWR, RGW_OPEN_FLAG_NONE, -EAGAIN},
    {"nobody's", std::nullopt, O_RDONLY, RGW_OPEN_FLAG_NONE, -EAGAIN},
    {"its own", 35, O_RDONLY, RGW_OPEN_FLAG_NONE, 0},
    {"the global", std::nullopt, O_RDONLY, RGW_OPEN_FLAG_V3, 0},
  };
  int n = 0;
  for (const auto& c : cases) {
    SCOPED_TRACE(c.what);
    File f;
    ASSERT_NO_FATAL_FAILURE(make_file(fmt::format("beside{}", n++), &f, 0));
    rgw_open_fd fd = nullptr, other = nullptr;
    ASSERT_EQ(0, open_as(f.fh, a.id, O_RDONLY, &fd));
    f.fds.push_back(fd);
    ASSERT_EQ(0, c.client ? open_as(f.fh, *c.client, c.posix_flags, &other) :
	      rgw_open2(fs, f.fh, &other, nullptr, c.posix_flags, c.flags));
    EXPECT_EQ(c.expected, deleg(f.fh, fd, a, RGW_DELEG_WRITE));
    EXPECT_EQ(0, deleg(f.fh, fd, a, RGW_DELEG_NONE));
    if (!(c.posix_flags & O_RDWR)) {
      EXPECT_EQ(0, deleg(f.fh, fd, a, RGW_DELEG_READ));
      EXPECT_EQ(0, deleg(f.fh, fd, a, RGW_DELEG_NONE));
    }
    if (!(c.flags & RGW_OPEN_FLAG_V3)) {
      ASSERT_EQ(0, rgw_close2(other, RGW_CLOSE_FLAG_NONE));
      (void)rgw_release2(other, RGW_RELEASE_FLAG_NONE);
      EXPECT_EQ(0, deleg(f.fh, fd, a, RGW_DELEG_WRITE)) << "the other closed";
    }
    drop_file(&f);
  }
}

/* §7.4:  returned by RGW_DELEG_NONE, and released when its open_fd
 * closes:  after either, a RECALL of it reaches no callback */
TEST(FsioLock, DelegationReturnedAndReleasedAtClose) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "returned";
  File f;
  make_file(name, &f);
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  const Client a{31, "host31"}, b{32, "host32"};
  ASSERT_EQ(0, deleg(f.fh, f.fds[0], a, RGW_DELEG_WRITE));
  ASSERT_EQ(0, deleg(f.fh, f.fds[0], a, RGW_DELEG_NONE));
  ASSERT_EQ(0, deleg(f.fh, f.fds[0], a, RGW_DELEG_NONE)) << "returned twice";
  const auto n = seen_count();
  ASSERT_EQ(0, recall(name, a.id));
  EXPECT_FALSE(wait_for(n + 1, std::chrono::seconds(2))) << "returned";
  /* another client's, on an open of its own once the first is closed,
   * released with that open_fd */
  ASSERT_EQ(0, rgw_close2(f.fds[0], RGW_CLOSE_FLAG_NONE));
  (void)rgw_release2(f.fds[0], RGW_RELEASE_FLAG_NONE);
  f.fds.clear();
  rgw_open_fd second = nullptr;
  ASSERT_EQ(0, open_as(f.fh, b.id, O_RDONLY, &second));
  ASSERT_EQ(0, deleg(f.fh, second, b, RGW_DELEG_WRITE));
  ASSERT_EQ(0, rgw_close2(second, RGW_CLOSE_FLAG_NONE));
  (void)rgw_release2(second, RGW_RELEASE_FLAG_NONE);
  ASSERT_EQ(0, recall(name, b.id));
  EXPECT_FALSE(wait_for(n + 1, std::chrono::seconds(2)))
    << "kept past its open_fd's close";
  /* closed:  the record has room for another client's write delegation */
  rgw_open_fd third = nullptr;
  ASSERT_EQ(0, open_as(f.fh, a.id, O_RDONLY, &third));
  f.fds.push_back(third);
  EXPECT_EQ(0, deleg(f.fh, third, a, RGW_DELEG_WRITE));
  drop_file(&f);
}

/* §7.1, §7.4:  the owner's checks, and the global open_fd */
TEST(FsioLock, DelegationValidation) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "validated";
  File f;
  make_file(name, &f);
  auto o = Client{41, "host41"}.owner();
  o.owner_type = RGW_STATE_OWNER_NFS4_LOCK;
  EXPECT_EQ(-EINVAL, rgw_deleg(fs, f.fh, f.fds[0], &o, RGW_DELEG_READ,
			       RGW_DELEG_FLAG_NONE)) << "not a client";
  o = Client{41, "host41"}.owner();
  o.reclaim_len = RGW_STATE_OWNER_MAX + 1;
  EXPECT_EQ(-EINVAL, rgw_deleg(fs, f.fh, f.fds[0], &o, RGW_DELEG_READ,
			       RGW_DELEG_FLAG_NONE)) << "over the cap";
  o = Client{41, "host41"}.owner();
  o.owner_len = 4;
  o.owner = nullptr;
  EXPECT_EQ(-EINVAL, rgw_deleg(fs, f.fh, f.fds[0], &o, RGW_DELEG_READ,
			       RGW_DELEG_FLAG_NONE)) << "NULL with a length";
  EXPECT_EQ(-EINVAL, deleg(f.fh, f.fds[0], Client{41, "host41"}, 3))
    << "no such type";
  rgw_open_fd g = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &g, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3));
  EXPECT_EQ(-EINVAL, deleg(f.fh, g, Client{41, "host41"}, RGW_DELEG_READ))
    << "the global open_fd";
  drop_file(&f);
}

/* --- byte-range locks (FSIO_LOCKING_DESIGN.md §7.2, §7.3;  L3b) --- */

namespace {

/* a lock owner, as FSAL_RGW passes one:  v4 by default */
struct Locker {
  uint32_t type = RGW_STATE_OWNER_NFS4_LOCK;
  uint64_t client_id = 0;
  std::string owner;
  uint64_t owner_id = 0;
  std::string client;
  std::string reclaim;
  rgw_state_owner get() const {
    rgw_state_owner o{};
    o.owner_type = type;
    o.client_id = client_id;
    o.owner_id = owner_id;
    o.owner_len = owner.size();
    o.owner = owner.data();
    o.client_len = client.size();
    o.client = client.data();
    o.reclaim_len = reclaim.size();
    o.reclaim = reclaim.data();
    return o;
  }
};

int lk(rgw_open_fd fd, struct rgw_file_handle* fh, const Locker& who,
       uint32_t op, uint32_t type, uint64_t off, uint64_t len,
       uint32_t flags = RGW_LOCK_FLAG_NONE, void* cookie = nullptr,
       rgw_lock_conflict* c = nullptr)
{
  const auto o = who.get();
  return rgw_lock(fs, fh, fd, &o, op, type, off, len, c, cookie, flags);
}

/* the GRANT events seen for `cookie`, in any test:  a test's cookies are
 * static, so no other test's events carry their addresses */
size_t grants_for(void* cookie)
{
  std::lock_guard l{seen.mtx};
  return std::count_if(seen.events.begin(), seen.events.end(),
		       [cookie](const rgw_lock_event& e) {
			 return e.event == RGW_LOCK_EVENT_GRANT &&
			   e.cookie == cookie;
		       });
}

bool wait_event(void* cookie, uint32_t event, std::chrono::seconds for_)
{
  std::unique_lock l{seen.mtx};
  return seen.cv.wait_for(l, for_, [cookie, event] {
    return std::any_of(seen.events.begin(), seen.events.end(),
		       [cookie, event](const rgw_lock_event& e) {
			 return e.event == event && e.cookie == cookie;
		       });
  });
}

bool wait_grant(void* cookie, std::chrono::seconds for_ =
		std::chrono::seconds(10))
{
  return wait_event(cookie, RGW_LOCK_EVENT_GRANT, for_);
}

} // anonymous namespace

/* §7.2, §7.3:  a conflict returns -EAGAIN with the lock in the way;  TEST
 * answers alike and takes nothing;  POSIX same-owner semantics (a
 * downgrade, then the other owner's read fits) */
TEST(FsioLock, LocksConflictAndReport) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  File f;
  make_file("ranges", &f, 2);
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 101, "a"};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 102, "b"};
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  rgw_lock_conflict c{};
  EXPECT_EQ(-EAGAIN, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_READ,
			5, 10, RGW_LOCK_FLAG_NONE, nullptr, &c));
  EXPECT_EQ(static_cast<uint32_t>(RGW_LOCK_WRITE), c.type);
  EXPECT_EQ(0u, c.offset);
  EXPECT_EQ(10u, c.length);
  EXPECT_EQ(0u, c.flags);
  EXPECT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 10, 10))
    << "adjacent";
  EXPECT_EQ(-EAGAIN, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_TEST, RGW_LOCK_READ,
			9, 1));
  EXPECT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 10, 10))
    << "TEST took nothing;  the adjacent range is free";
  /* a's downgrade:  b's read now fits beside it */
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10));
  EXPECT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 5, 5));
  /* to end of file:  from 15 it meets b's write at [10, 20), from 100 not;
   * a lock to end of file reported as such */
  EXPECT_EQ(-EAGAIN, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			15, 0, RGW_LOCK_TO_EOF, nullptr, &c));
  EXPECT_EQ(static_cast<uint32_t>(RGW_LOCK_WRITE), c.type);
  EXPECT_EQ(10u, c.offset);
  EXPECT_EQ(10u, c.length);
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_UNLOCK, 0, 0, 0,
		  RGW_LOCK_TO_EOF));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 100, 0,
		  RGW_LOCK_TO_EOF));
  EXPECT_EQ(-EAGAIN, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_TEST, RGW_LOCK_READ,
			1000, 1, RGW_LOCK_FLAG_NONE, nullptr, &c));
  EXPECT_EQ(RGW_LOCK_CONFLICT_TO_EOF, c.flags);
  EXPECT_EQ(100u, c.offset);
  drop_file(&f);
}

/* §3, §7.4:  a client's locks outlive its delegation's return, as after a
 * recall, when it sends the server its locks and then returns it;  the
 * record goes with the last of them */
TEST(FsioLock, LocksOutliveTheDelegationsReturn) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "lock-and-return";
  File f;
  make_file(name, &f, 2);
  const Client c{181, "host181"};
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, c.id, "a", 0, "", c.reclaim};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 182, "b", 0, "", "host182"};
  ASSERT_EQ(0, deleg(f.fh, f.fds[0], c, RGW_DELEG_READ));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(0, deleg(f.fh, f.fds[0], c, RGW_DELEG_NONE));
  EXPECT_EQ(-EAGAIN, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_READ,
			0, 10)) << "the return dropped the client's lock";
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  Head hd;
  ASSERT_EQ(0, head_of(name, &hd));
  ceph::buffer::list bl;
  boost::system::error_code ec;
  sender->execute(neorados::Object{hd.oid}, hd.ioc,
		  neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl),
		  nullptr, ceph::async::use_blocked[ec]);
  EXPECT_EQ(-ENODATA, ceph::from_error_code(ec))
    << "the record outlived its last lock";
  drop_file(&f);
}

/* `name`'s size as another gateway's GETATTR finds it:  read by name, the
 * shadow's record while there is a session, nothing of this mount's */
int64_t recorded_size(const std::string& name)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = rgw::g_rgwlib->get_driver()->load_bucket(
	&dp, rgw_bucket("", bucket_name), &b, null_yield); r < 0) {
    return r;
  }
  auto* fd = b->fsio();
  if (!fd) {
    return -ENOTSUP;
  }
  struct stat st{};
  const int r = fd->stat_view(&dp, rgw_obj_key(name), &st, nullptr, nullptr, 0);
  return r < 0 ? r : st.st_size;
}

/* FSIO_RADOS_DESIGN.md §4.3a, Part 2 item 2 (DECISIONS 2026-12-28,
 * (43a-4)):  each NFS barrier records what this gateway has written before
 * it returns, while another writer keeps the session, so no publish does
 * it.  Before each, the record still has the last barrier's size */
TEST(FsioLock, EveryBarrierRecordsWhatWasWritten) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "barriers";
  File f;
  make_file(name, &f, 0);
  rgw_open_fd w = nullptr;		// the writer that stays
  ASSERT_EQ(0, open_fd(f.fh, &w, O_RDWR, RGW_OPEN_FLAG_NONE));
  int64_t size = 0;
  auto grow = [&](rgw_open_fd fd) {
    char data[] = "0123456789";
    struct iovec iov{data, 10};
    uint64_t n = 0;
    ASSERT_EQ(0, rgw_writev(fd, &iov, 1, size, &n, RGW_WRITE_FLAG_NONE));
    ASSERT_EQ(10u, n);
    ASSERT_EQ(size, recorded_size(name)) << "recorded before the barrier";
    size += 10;
  };
  const Client c1{191, "host191"}, c2{192, "host192"};
  const Locker o{RGW_STATE_OWNER_NFS4_LOCK, c1.id, "o", 0, "", c1.reclaim};

  {
    SCOPED_TRACE("COMMIT");
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, rgw_commit(fs, f.fh, 0, 0, RGW_COMMIT_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
  }
  {
    SCOPED_TRACE("a stable write's fsync");
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, rgw_fsync(fs, f.fh, RGW_FSYNC_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
  }
  {
    SCOPED_TRACE("a lock's downgrade, then its unlock");
    ASSERT_EQ(0, lk(w, f.fh, o, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, lk(w, f.fh, o, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10));
    EXPECT_EQ(size, recorded_size(name));
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, lk(w, f.fh, o, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
    EXPECT_EQ(size, recorded_size(name));
  }
  {
    SCOPED_TRACE("a delegation making way for another client's, its return");
    rgw_open_fd d = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &d, O_RDONLY, RGW_OPEN_FLAG_NONE));
    ASSERT_EQ(0, deleg(f.fh, d, c1, RGW_DELEG_READ));
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, deleg(f.fh, d, c2, RGW_DELEG_READ));
    EXPECT_EQ(size, recorded_size(name));
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, deleg(f.fh, d, c2, RGW_DELEG_NONE));
    EXPECT_EQ(size, recorded_size(name));
    drop_fd(d);
  }
  {
    SCOPED_TRACE("a write open's downgrade");
    rgw_open_fd d = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &d, O_RDWR, RGW_OPEN_FLAG_NONE));
    ASSERT_NO_FATAL_FAILURE(grow(d));
    EXPECT_EQ(0, rgw_reopen2(d, O_RDONLY, RGW_OPEN_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
    drop_fd(d);
  }
  {
    SCOPED_TRACE("a deny given up, the mode kept");
    rgw_open_fd d = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &d, O_RDWR, RGW_OPEN_FLAG_DENY_WRITE));
    ASSERT_NO_FATAL_FAILURE(grow(d));
    EXPECT_EQ(0, rgw_reopen2(d, O_RDWR, RGW_OPEN_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
    drop_fd(d);
  }
  {
    SCOPED_TRACE("a write open's close");
    rgw_open_fd d = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &d, O_RDWR, RGW_OPEN_FLAG_NONE));
    ASSERT_NO_FATAL_FAILURE(grow(d));
    EXPECT_EQ(0, rgw_close2(d, RGW_CLOSE_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
    (void)rgw_release2(d, RGW_RELEASE_FLAG_NONE);
  }
  {
    SCOPED_TRACE("the close of a read open that holds a lock");
    rgw_open_fd d = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &d, O_RDONLY, RGW_OPEN_FLAG_NONE));
    ASSERT_EQ(0, lk(d, f.fh, o, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, rgw_close2(d, RGW_CLOSE_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
    (void)rgw_release2(d, RGW_RELEASE_FLAG_NONE);
  }
  {
    SCOPED_TRACE("the close of a read open that holds a delegation");
    rgw_open_fd d = nullptr;
    ASSERT_EQ(0, open_fd(f.fh, &d, O_RDONLY, RGW_OPEN_FLAG_NONE));
    ASSERT_EQ(0, deleg(f.fh, d, c1, RGW_DELEG_READ));
    ASSERT_NO_FATAL_FAILURE(grow(w));
    EXPECT_EQ(0, rgw_close2(d, RGW_CLOSE_FLAG_NONE));
    EXPECT_EQ(size, recorded_size(name));
    (void)rgw_release2(d, RGW_RELEASE_FLAG_NONE);
  }
  drop_fd(w);
  EXPECT_EQ(size, recorded_size(name)) << "published";
  drop_file(&f);
}

/* §7.2:  WAIT queues a conflicting request, and its GRANT, with its
 * cookie, follows the release that unblocks it;  a later request is
 * granted past a waiting one ((a));  the grant holds */
TEST(FsioLock, WaitedForAndGranted) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  File f;
  make_file("waited", &f, 3);
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 111, "a"};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 112, "b"};
  const Locker r{RGW_STATE_OWNER_NFS4_LOCK, 113, "r"};
  static int cookie = 0;
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT, &cookie));
  EXPECT_EQ(0, lk(f.fds[2], f.fh, r, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10))
    << "(a):  a reader past the waiting writer";
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  EXPECT_FALSE(wait_grant(&cookie, std::chrono::seconds(2)))
    << "still blocked by the second reader";
  ASSERT_EQ(0, lk(f.fds[2], f.fh, r, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  ASSERT_TRUE(wait_grant(&cookie));
  EXPECT_EQ(1u, grants_for(&cookie));
  EXPECT_EQ(-EAGAIN, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_READ,
			0, 1)) << "the waiter holds its write";
  drop_file(&f);
}

/* the sender's client takes (`take`) or releases a write lock on
 * [0, 10) of hd's file, an NLM owner's */
int foreign_lock(const Head& hd, bool take)
{
  cls_rgw_fsio_lockf_delta d;
  const rgw::fsio::lock_range r{0, 10};
  if (take) {
    rgw::fsio::lock_client c;
    c.owner_type = RGW_STATE_OWNER_NLM;
    c.incarnation = sender->instance_id();
    c.client = "host401";
    d.add_clients[srow(1)] = c;
    d.add_owners[srow(2)] = rgw::fsio::lock_owner{srow(1), 77, 401, "", false,
						    false};
    d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, srow(2),
				 rgw::fsio::lock_type::WRITE, r});
  } else {
    d.lock_ops.push_back({rgw::fsio::lock_op::UNLOCK, srow(2),
				 rgw::fsio::lock_type::READ, r});
  }
  return foreign_lockf(hd, d);
}

/* §4 (L5):  a request another gateway's lock blocks lists this gateway as
 * waiting;  that gateway's release and WAKE grant it;  with the WAKE lost,
 * the periodic re-check does, within a lease */
TEST(FsioLock, AnotherGatewaysReleaseWakesAWaiter) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const auto lease = g_ceph_context->_conf.get_val<std::chrono::seconds>(
    "rgw_fsio_lease");
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 402, "b"};
  const Locker c{RGW_STATE_OWNER_NFS4_LOCK, 403, "c"};
  static int woken = 0, rechecked = 0;
  for (const bool wake : {true, false}) {
    SCOPED_TRACE(wake);
    const std::string name = wake ? "woken-elsewhere" : "rechecked-elsewhere";
    void* const cookie = wake ? &woken : &rechecked;
    File f;
    make_file(name, &f, 1);
    Head hd;
    ASSERT_EQ(0, head_of(name, &hd));
    ASSERT_EQ(0, foreign_lock(hd, true));
    ASSERT_EQ(-EINPROGRESS, lk(f.fds[0], f.fh, b, RGW_LOCK_OP_LOCK,
			       RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT, cookie));
    {
      ceph::buffer::list bl;
      boost::system::error_code ec;
      sender->execute(neorados::Object{hd.oid}, hd.ioc,
		      neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl),
		      nullptr, ceph::async::use_blocked[ec]);
      ASSERT_FALSE(ec);
      cls_rgw_fsio_lockf l;
      auto it = bl.cbegin();
      decode(l, it);
      EXPECT_EQ(rgw::fsio::lock_set<uint64_t>{incarnation()}, l.waiting)
	<< "listed as waiting on another gateway's lock";
    }
    ASSERT_EQ(0, foreign_lock(hd, false));
    const auto t0 = std::chrono::steady_clock::now();
    if (wake) {
      rgw_fsio_lock_msg m;
      m.type = rgw_fsio_lock_msg::WAKE;
      m.origin = sender->instance_id();
      m.key = hd.oid;
      rgw_fsio_lock_reply reply;
      ASSERT_EQ(0, rgw::fsio::send(&dp, *sender, control, incarnation(), m,
				   std::chrono::seconds(5), &reply));
      EXPECT_EQ(0, reply.result);
      ASSERT_TRUE(wait_grant(cookie)) << "the wake granted nothing";
      EXPECT_LT(std::chrono::steady_clock::now() - t0, lease)
	<< "granted by the re-check, not the wake";
    } else {
      ASSERT_TRUE(wait_grant(cookie, lease + std::chrono::seconds(10)))
	<< "the re-check granted nothing";
    }
    EXPECT_EQ(1u, grants_for(cookie));
    EXPECT_EQ(-EAGAIN, lk(f.fds[0], f.fh, c, RGW_LOCK_OP_TEST, RGW_LOCK_READ,
			  0, 1)) << "the waiter holds its write";
    drop_file(&f);
  }
}

/* this gateway's rows dropped by another that presumed it dead, its kept
 * copy naming them still:  a lock is granted, or the conflict reported;
 * the write's ESTALE never reaches rgw_lock()'s caller */
TEST(FsioLock, RowsDroppedElsewhere) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 411, "a"};
  const Locker a2{RGW_STATE_OWNER_NFS4_LOCK, 411, "a2"};
  enum { SAME_OWNER, NEW_OWNER, HELD_ELSEWHERE };
  for (const int how : {SAME_OWNER, NEW_OWNER, HELD_ELSEWHERE}) {
    SCOPED_TRACE(how);
    const std::string name = fmt::format("rows-dropped-{}", how);
    File f;
    make_file(name, &f, 1);
    Head hd;
    ASSERT_EQ(0, head_of(name, &hd));
    ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
		    0, 10));
    {
      ceph::buffer::list bl;
      boost::system::error_code ec;
      sender->execute(neorados::Object{hd.oid}, hd.ioc,
		      neorados::ReadOp{}.get_xattr("user.rgw.fsio.lockf", &bl),
		      nullptr, ceph::async::use_blocked[ec]);
      ASSERT_FALSE(ec);
      cls_rgw_fsio_lockf l;
      auto it = bl.cbegin();
      decode(l, it);
      cls_rgw_fsio_lockf_delta d;
      for (const auto& [row, c] : l.table.clients) {
	d.remove_clients.push_back(row);
      }
      ASSERT_EQ(1u, d.remove_clients.size());
      ASSERT_EQ(0, foreign_lockf(hd, d, {incarnation()}));
    }
    if (how == HELD_ELSEWHERE) {
      ASSERT_EQ(0, foreign_lock(hd, true));
    }
    const auto co = static_cast<rgw::sal::RadosStore*>(
      rgw::g_rgwlib->get_driver())->getRados()->fsio_lock_coordinator;
    const auto reads = co->reads();
    EXPECT_EQ(how == HELD_ELSEWHERE ? -EAGAIN : 0,
	      lk(f.fds[0], f.fh, how == NEW_OWNER ? a2 : a, RGW_LOCK_OP_LOCK,
		 RGW_LOCK_WRITE, 0, 10));
    EXPECT_LT(reads, co->reads())
      << "planned from the record, its copy not stale as the test needs";
    if (how == HELD_ELSEWHERE) {
      ASSERT_EQ(0, foreign_lock(hd, false));
    }
    drop_file(&f);
  }
}

/* §5, (a):  one release grants to two waiters, whose clients hold nothing
 * else on the file:  an unlock, then a close */
TEST(FsioLock, OneReleaseGrantsTwoNewClients) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  static int cookies[2][2];
  for (const bool closes : {false, true}) {
    SCOPED_TRACE(closes);
    File f;
    make_file(closes ? "two-by-close" : "two-by-unlock", &f, 4);
    const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 191, "a"};
    const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 192, "b"};
    const Locker c{RGW_STATE_OWNER_NFS4_LOCK, 193, "c"};
    const Locker d{RGW_STATE_OWNER_NFS4_LOCK, 194, "d"};
    auto& ck = cookies[closes];
    ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
		    0, 10));
    ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			       RGW_LOCK_READ, 0, 10, RGW_LOCK_WAIT, &ck[0]));
    ASSERT_EQ(-EINPROGRESS, lk(f.fds[2], f.fh, c, RGW_LOCK_OP_LOCK,
			       RGW_LOCK_READ, 0, 10, RGW_LOCK_WAIT, &ck[1]));
    if (closes) {
      EXPECT_EQ(0, rgw_close2(f.fds[0], RGW_CLOSE_FLAG_NONE));
      (void)rgw_release2(f.fds[0], RGW_RELEASE_FLAG_NONE);
      f.fds.erase(f.fds.begin());
    } else {
      EXPECT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
    }
    EXPECT_TRUE(wait_grant(&ck[0]));
    EXPECT_TRUE(wait_grant(&ck[1]));
    const auto last = f.fds.back();
    EXPECT_EQ(0, lk(last, f.fh, d, RGW_LOCK_OP_TEST, RGW_LOCK_READ, 0, 10))
      << "a's write lock is gone";
    EXPECT_EQ(-EAGAIN, lk(last, f.fh, d, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE,
			  0, 10)) << "b and c hold their reads";
    drop_file(&f);
  }
}

/* the same of NLM's owners:  NFSv3 has no opens, so every lock is on the
 * global open_fd, and the owners, one svid, differ only by their hosts */
TEST(FsioLock, OneUnlockGrantsTwoNlmHosts) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  static int cookies[2];
  File f;
  make_file("two-nlm-hosts", &f, 0);
  rgw_open_fd g = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &g, nullptr, O_RDWR, RGW_OPEN_FLAG_V3));
  const Locker a{RGW_STATE_OWNER_NLM, 0, "", 4242, "nlm-a"};
  const Locker b{RGW_STATE_OWNER_NLM, 0, "", 4242, "nlm-b"};
  const Locker c{RGW_STATE_OWNER_NLM, 0, "", 4242, "nlm-c"};
  ASSERT_EQ(0, lk(g, f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(g, f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_READ,
			     0, 10, RGW_LOCK_WAIT, &cookies[0]));
  ASSERT_EQ(-EINPROGRESS, lk(g, f.fh, c, RGW_LOCK_OP_LOCK, RGW_LOCK_READ,
			     0, 10, RGW_LOCK_WAIT, &cookies[1]));
  EXPECT_EQ(0, lk(g, f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  EXPECT_TRUE(wait_grant(&cookies[0]));
  EXPECT_TRUE(wait_grant(&cookies[1]));
  /* each holds its own:  b's unlock leaves c's */
  EXPECT_EQ(0, lk(g, f.fh, b, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  EXPECT_EQ(-EAGAIN, lk(g, f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 0, 10))
    << "c still holds its read";
  EXPECT_EQ(0, lk(g, f.fh, c, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  EXPECT_EQ(0, lk(g, f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 0, 10));
  drop_file(&f);
}

/* §7.2:  CANCEL of a queued request removes it, and no GRANT follows;
 * CANCEL after the grant releases the range */
TEST(FsioLock, CancelBeforeAndAfterTheGrant) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  File f;
  make_file("cancelled", &f, 2);
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 121, "a"};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 122, "b"};
  static int before = 0, after = 0;
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT, &before));
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_CANCEL, RGW_LOCK_WRITE, 0,
		  10, RGW_LOCK_FLAG_NONE, &before));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  EXPECT_FALSE(wait_grant(&before, std::chrono::seconds(2)));
  EXPECT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 0, 10))
    << "the cancelled request holds nothing";
  /* granted, then cancelled:  released */
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT, &after));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  ASSERT_TRUE(wait_grant(&after));
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_CANCEL, RGW_LOCK_WRITE, 0,
		  10, RGW_LOCK_FLAG_NONE, &after));
  EXPECT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 0, 10))
    << "the granted range released";
  drop_file(&f);
}

/* §7.6:  a GRANT the callee does not take (-ENOENT) is released */
TEST(FsioLock, GrantNotTakenIsReleased) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  File f;
  make_file("untaken", &f, 2);
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 131, "a"};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 132, "b"};
  static int cookie = 0;
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT, &cookie));
  {
    std::lock_guard l{seen.mtx};
    seen.result = -ENOENT;
  }
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  ASSERT_TRUE(wait_grant(&cookie));
  {
    std::lock_guard l{seen.mtx};
    seen.result = 0;
  }
  /* released after the callback returned */
  bool clear = false;
  for (int i = 0; i < 100 && !clear; ++i) {
    clear = lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 0,
	       10) == 0;
    if (!clear) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  EXPECT_TRUE(clear) << "the untaken grant was not released";
  drop_file(&f);
}

/* §7.2:  a per-open open_fd's close releases its locks, granting what
 * they blocked, and its queued requests, which get no GRANT */
TEST(FsioLock, ReleasedAtClose) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  File f;
  make_file("closed", &f, 3);
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 141, "a"};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 142, "b"};
  const Locker w{RGW_STATE_OWNER_NFS4_LOCK, 143, "w"};
  static int unblocked = 0, closed = 0;
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT,
			     &unblocked));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[2], f.fh, w, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10, RGW_LOCK_WAIT, &closed));
  /* the third's queued request goes with its open */
  ASSERT_EQ(0, rgw_close2(f.fds[2], RGW_CLOSE_FLAG_NONE));
  /* the first's lock goes with its:  the second is granted */
  ASSERT_EQ(0, rgw_close2(f.fds[0], RGW_CLOSE_FLAG_NONE));
  ASSERT_TRUE(wait_grant(&unblocked));
  EXPECT_FALSE(wait_grant(&closed, std::chrono::seconds(2)));
  ASSERT_EQ(0, rgw_close2(f.fds[1], RGW_CLOSE_FLAG_NONE));
  /* every lock gone with its open:  a fresh open locks the whole file */
  rgw_open_fd g = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &g, nullptr, O_RDONLY, RGW_OPEN_FLAG_NONE));
  f.fds.push_back(g);
  EXPECT_EQ(0, lk(g, f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 0,
		  RGW_LOCK_TO_EOF));
  drop_file(&f);
}

/* §5:  POSIX and [MS-FSA] owners on one file:  a zero-length SMB lock
 * inside a POSIX range conflicts with its write, at its end does not;
 * an SMB owner's exclusive over its own shared fails */
TEST(FsioLock, PosixAndWindowsOwners) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  File f;
  make_file("mixed", &f, 2);
  const Locker p{RGW_STATE_OWNER_NFS4_LOCK, 151, "p"};
  Locker s{RGW_STATE_OWNER_SMB, 152, "", 7, "smbclient"};
  ASSERT_EQ(0, lk(f.fds[0], f.fh, p, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  rgw_lock_conflict c{};
  EXPECT_EQ(-EAGAIN, lk(f.fds[1], f.fh, s, RGW_LOCK_OP_LOCK, RGW_LOCK_READ,
			5, 0, RGW_LOCK_WINDOWS, nullptr, &c));
  EXPECT_EQ(0, lk(f.fds[1], f.fh, s, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 10, 0,
		  RGW_LOCK_WINDOWS));
  ASSERT_EQ(0, lk(f.fds[1], f.fh, s, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 20, 5,
		  RGW_LOCK_WINDOWS));
  EXPECT_EQ(-EAGAIN, lk(f.fds[1], f.fh, s, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			20, 5, RGW_LOCK_WINDOWS))
    << "[MS-FSA]:  exclusive over its own shared";
  EXPECT_EQ(-EAGAIN, lk(f.fds[0], f.fh, p, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE,
			22, 1)) << "a POSIX write over the SMB shared lock";
  EXPECT_EQ(0, lk(f.fds[1], f.fh, s, RGW_LOCK_OP_UNLOCK, 0, 20, 5,
		  RGW_LOCK_WINDOWS));
  EXPECT_EQ(-ENOENT, lk(f.fds[1], f.fh, s, RGW_LOCK_OP_UNLOCK, 0, 20, 5,
			RGW_LOCK_WINDOWS)) << "[MS-FSA]:  unlocks exactly";
  drop_file(&f);
}

/* §7.2:  RGW_LOCK_NOTIFY (NFSv4's polled blocking locks):  the queued
 * request is told AVAILABLE once nothing held conflicts, and nothing is
 * granted;  asked again, the lock is taken.  CANCEL with NOTIFY never
 * releases:  an upgrade's cancel leaves the read lock held */
TEST(FsioLock, NotifiedNotGranted) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, on_event, &seen,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  File f;
  make_file("notified", &f, 2);
  const Locker a{RGW_STATE_OWNER_NFS4_LOCK, 171, "a"};
  const Locker b{RGW_STATE_OWNER_NFS4_LOCK, 172, "b"};
  static int cookie = 0, upgrade = 0;
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10,
			     RGW_LOCK_WAIT | RGW_LOCK_NOTIFY, &cookie));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  ASSERT_TRUE(wait_event(&cookie, RGW_LOCK_EVENT_AVAILABLE,
			 std::chrono::seconds(10)));
  EXPECT_EQ(0u, grants_for(&cookie)) << "told, not granted";
  EXPECT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE, 0, 10))
    << "nothing held for the notified request";
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10))
    << "asked again, taken";
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  /* an upgrade:  b reads, a reads, b asks to write and is told;  its
   * cancel leaves its read lock */
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10));
  ASSERT_EQ(-EINPROGRESS, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK,
			     RGW_LOCK_WRITE, 0, 10,
			     RGW_LOCK_WAIT | RGW_LOCK_NOTIFY, &upgrade));
  ASSERT_EQ(0, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  ASSERT_TRUE(wait_event(&upgrade, RGW_LOCK_EVENT_AVAILABLE,
			 std::chrono::seconds(10)));
  ASSERT_EQ(0, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_CANCEL, RGW_LOCK_WRITE, 0,
		  10, RGW_LOCK_NOTIFY, &upgrade));
  EXPECT_EQ(-EAGAIN, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE,
			0, 10)) << "b's read lock kept";
  EXPECT_EQ(-EINVAL, lk(f.fds[1], f.fh, b, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			0, 10, RGW_LOCK_NOTIFY)) << "NOTIFY without WAIT";
  drop_file(&f);
}

/* §7.2:  the arguments' checks;  the global open_fd takes locks (NLM) */
TEST(FsioLock, LockValidation) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  File f;
  make_file("lockchecks", &f);
  Locker a{RGW_STATE_OWNER_NFS4_LOCK, 161, "a"};
  int cookie = 0;
  /* §9 (R3, R6):  a reclaim is a LOCK's;  with nothing of a dead
   * incarnation's to rebind, -RGW_ERR_NO_GRACE, never a fresh grant */
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE,
			0, 1, RGW_LOCK_RECLAIM)) << "RECLAIM on a TEST";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_UNLOCK, 0,
			0, 1, RGW_LOCK_RECLAIM)) << "RECLAIM on an UNLOCK";
  EXPECT_EQ(-RGW_ERR_NO_GRACE, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK,
				  RGW_LOCK_WRITE, 0, 1, RGW_LOCK_RECLAIM))
    << "RECLAIM, nothing to rebind";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			0, 1, RGW_LOCK_WAIT)) << "WAIT without a cookie";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_TEST, RGW_LOCK_WRITE,
			0, 1, RGW_LOCK_WAIT, &cookie)) << "WAIT on a TEST";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			0, 0)) << "a zero-length POSIX lock";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			0, 0, RGW_LOCK_WINDOWS | RGW_LOCK_TO_EOF))
    << "[MS-FSA] to end of file";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, 3, 0, 1))
    << "no such type";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, 9, RGW_LOCK_WRITE, 0, 1))
    << "no such op";
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			std::numeric_limits<uint64_t>::max(), 2))
    << "past the last byte";
  a.type = 9;
  EXPECT_EQ(-EINVAL, lk(f.fds[0], f.fh, a, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
			0, 1)) << "no such owner type";
  /* NLM through the global open_fd */
  rgw_open_fd g = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &g, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3));
  const Locker n{RGW_STATE_OWNER_NLM, 0, "", 4242, "nlmhost"};
  EXPECT_EQ(0, lk(g, f.fh, n, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10));
  EXPECT_EQ(0, lk(g, f.fh, n, RGW_LOCK_OP_UNLOCK, 0, 0, 10));
  drop_file(&f);
}

/* §6.2 (L4a):  mandatory locks block I/O, and size changes:  an exclusive
 * one other opens' writes, and an SMB open's reads;  a shared one every
 * open's writes, its [MS-FSA] owner's too;  an advisory one none */
TEST(FsioLock, MandatoryLocksBlockIo) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  File f;
  make_file("mandatory", &f, 0);
  auto open = [&](int oflags, uint32_t flags) {
    rgw_open_fd fd = nullptr;
    EXPECT_EQ(0, rgw_open2(fs, f.fh, &fd, nullptr, oflags, flags));
    f.fds.push_back(fd);
    return fd;
  };
  auto wr = [](rgw_open_fd fd, uint64_t off, size_t len) {
    std::string d(len, 'x');
    struct iovec iov{d.data(), d.size()};
    uint64_t n = 0;
    const int r = rgw_writev2(fd, &iov, 1, off, &n, nullptr,
			      RGW_WRITE_FLAG_NONE);
    EXPECT_EQ(r < 0 ? 0u : len, n);
    return r;
  };
  auto rd = [](rgw_open_fd fd, uint64_t off, size_t len) {
    std::string d(len, 0);
    struct iovec iov{d.data(), d.size()};
    uint64_t n = 0;
    return rgw_readv(fd, &iov, 1, off, &n, RGW_READ_FLAG_NONE);
  };
  const auto nfs = open(O_RDWR, RGW_OPEN_FLAG_NONE);
  const auto s1 = open(O_RDWR, RGW_OPEN_FLAG_SMB);
  const auto s2 = open(O_RDWR, RGW_OPEN_FLAG_SMB);
  ASSERT_EQ(0, wr(nfs, 0, 100));
  const Locker smb{RGW_STATE_OWNER_SMB, 201, "", 7, "smbclient"};
  constexpr uint32_t flags = RGW_LOCK_WINDOWS | RGW_LOCK_MANDATORY;
  /* advisory:  blocks nothing */
  ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 100,
		  RGW_LOCK_WINDOWS));
  EXPECT_EQ(0, wr(nfs, 0, 10));
  EXPECT_EQ(0, rd(s2, 0, 10));
  ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_UNLOCK, 0, 0, 100,
		  RGW_LOCK_WINDOWS));
  /* exclusive */
  ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 10, 10,
		  flags));
  EXPECT_EQ(-RGW_ERR_LOCKED, wr(nfs, 5, 6));
  EXPECT_EQ(-RGW_ERR_LOCKED, wr(s2, 19, 1));
  EXPECT_EQ(-RGW_ERR_LOCKED, rd(s2, 10, 1));
  EXPECT_EQ(0, rd(nfs, 10, 10)) << "not an SMB open";
  EXPECT_EQ(0, wr(s1, 10, 10)) << "its own open";
  EXPECT_EQ(0, rd(s1, 10, 10));
  EXPECT_EQ(0, wr(nfs, 0, 10)) << "up to it";
  EXPECT_EQ(0, wr(nfs, 20, 10)) << "past it";
  /* size changes, by name and by an open */
  EXPECT_EQ(0, rgw_truncate(fs, f.fh, 50, RGW_TRUNCATE_FLAG_NONE));
  EXPECT_EQ(-RGW_ERR_LOCKED,
	    rgw_truncate(fs, f.fh, 15, RGW_TRUNCATE_FLAG_NONE));
  rgw_open_fd t = nullptr;
  EXPECT_EQ(-RGW_ERR_LOCKED, rgw_open2(fs, f.fh, &t, nullptr,
				       O_RDWR | O_TRUNC, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(nullptr, t);
  EXPECT_EQ(0, rd(nfs, 40, 10)) << "nothing truncated";
  ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_UNLOCK, 0, 10, 10, flags));
  EXPECT_EQ(0, wr(nfs, 10, 10));
  EXPECT_EQ(0, rd(s2, 10, 10));
  /* shared */
  ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 10, 10,
		  flags));
  EXPECT_EQ(0, rd(s2, 10, 10));
  EXPECT_EQ(-RGW_ERR_LOCKED, wr(nfs, 10, 1));
  EXPECT_EQ(-RGW_ERR_LOCKED, wr(s1, 10, 1)) << "its own open's write";
  /* released with its open */
  f.fds.erase(std::find(f.fds.begin(), f.fds.end(), s1));
  ASSERT_EQ(0, rgw_close2(s1, RGW_CLOSE_FLAG_NONE));
  (void)rgw_release2(s1, RGW_RELEASE_FLAG_NONE);
  EXPECT_EQ(0, wr(nfs, 10, 1));
  rgw_open_fd g = nullptr;
  EXPECT_EQ(-EINVAL, rgw_open2(fs, f.fh, &g, nullptr, O_RDONLY,
			       RGW_OPEN_FLAG_V3 | RGW_OPEN_FLAG_SMB));
  drop_file(&f);
}

namespace {

/* the sender's inbox:  how it answers a MANDATORY, and how many came */
struct MandatorySink : rgw::fsio::InboxSink {
  std::atomic<int> result{0};
  std::atomic<int> got{0};
  int handle(const rgw_fsio_lock_msg&, uint64_t) override { return -EINVAL; }
  void handle_mandatory(const rgw_fsio_lock_msg&,
			fu2::unique_function<void(int)> reply) override {
    ++got;
    reply(result);
  }
};

int write_at(rgw_open_fd fd, uint64_t off, size_t len)
{
  std::string d(len, 'x');
  struct iovec iov{d.data(), d.size()};
  uint64_t n = 0;
  return rgw_writev2(fd, &iov, 1, off, &n, nullptr, RGW_WRITE_FLAG_NONE);
}

/* the sender's client takes an exclusive mandatory lock on [0, 10) of
 * hd's file, or releases it, in the record alone */
int foreign_mandatory(const Head& hd, bool take)
{
  cls_rgw_fsio_lockf_delta d;
  const rgw::fsio::lock_range r{0, 10};
  if (take) {
    rgw::fsio::lock_client c;
    c.owner_type = RGW_STATE_OWNER_SMB;
    c.incarnation = sender->instance_id();
    c.client_id = 301;
    d.add_clients[srow(1)] = c;
    d.add_owners[srow(2)] = rgw::fsio::lock_owner{srow(1), 77, 7, "", true, true};
    d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, srow(2),
				 rgw::fsio::lock_type::WRITE, r});
  } else {
    d.lock_ops.push_back({rgw::fsio::lock_op::UNLOCK, srow(2),
				 rgw::fsio::lock_type::READ, r});
  }
  return foreign_lockf(hd, d);
}

/* this gateway's answer to a MANDATORY for hd's file */
int send_mandatory(const Head& hd)
{
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  rgw_fsio_lock_msg m;
  m.type = rgw_fsio_lock_msg::MANDATORY;
  m.origin = sender->instance_id();
  m.key = hd.oid;
  rgw_fsio_lock_reply reply;
  const int r = rgw::fsio::send(&dp, *sender, control, incarnation(), m,
				std::chrono::seconds(10), &reply);
  return r < 0 ? r : reply.result;
}

} // anonymous namespace

/* §6.2 (L4b):  a mandatory lock is granted once the other gateway with the
 * file open confirms it;  one that answers with an error, or has no inbox,
 * leaves no lock and -EBUSY */
TEST(FsioLock, MandatoryLockNeedsTheOthersToConfirm) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const std::string name = "confirmed";
  File f;
  make_file(name, &f, 0);
  rgw_open_fd s1 = nullptr, n = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &s1, nullptr, O_RDWR, RGW_OPEN_FLAG_SMB));
  f.fds.push_back(s1);
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &n, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  f.fds.push_back(n);
  const Locker smb{RGW_STATE_OWNER_SMB, 302, "", 7, "smbclient"};
  constexpr uint32_t flags = RGW_LOCK_WINDOWS | RGW_LOCK_MANDATORY;
  auto lock = [&] {
    return lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10, flags);
  };
  ASSERT_EQ(0, foreign_join(name, true, 1));	// a writer elsewhere
  EXPECT_EQ(-EBUSY, lock()) << "no inbox to answer";
  EXPECT_EQ(0, write_at(n, 0, 10)) << "the lock was taken back out";
  MandatorySink sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
  ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  /* stopped before `sink` goes, past a fatal failure too */
  auto stop_inbox = make_scope_guard([&inbox] { inbox->stop(); });
  sink.result = -EIO;
  EXPECT_EQ(-EBUSY, lock());
  EXPECT_EQ(1, sink.got);
  EXPECT_EQ(0, write_at(n, 0, 10));
  sink.result = 0;
  EXPECT_EQ(0, lock());
  EXPECT_EQ(2, sink.got);
  EXPECT_EQ(-RGW_ERR_LOCKED, write_at(n, 0, 10));
  /* a shared lock over it, not confirmed:  taken back, the exclusive one
   * kept, which an [MS-FSA] unlock would have taken first */
  sink.result = -EIO;
  EXPECT_EQ(-EBUSY, lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_READ, 0, 10,
		       flags));
  EXPECT_EQ(3, sink.got);
  EXPECT_EQ(0, write_at(s1, 0, 10)) << "no shared lock of its own left";
  EXPECT_EQ(-RGW_ERR_LOCKED, write_at(n, 0, 10)) << "the exclusive lock lost";
  EXPECT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_UNLOCK, 0, 0, 10, flags));
  EXPECT_EQ(0, write_at(n, 0, 10));
  EXPECT_EQ(3, sink.got) << "a release sends nothing";
  static int cookie;
  EXPECT_EQ(-EINVAL, lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10,
			flags | RGW_LOCK_WAIT, &cookie)) << "without NOTIFY";
  inbox->stop();
  drop_file(&f);
}

/* §8, case 5 (FSIO_LOCK_BENCH=1):  a mandatory lock taken and released
 * while another gateway has the file open for writing, its inbox
 * confirming at once:  the lock's write, its own I/O's confirm, the read
 * of who has the file open, and the MANDATORY round trip */
TEST(FsioLock, BenchMandatoryLock) {
  const char* b = getenv("FSIO_LOCK_BENCH");
  if (!ready || !b || std::string_view(b) != "1") {
    GTEST_SKIP() << "FSIO_LOCK_BENCH=1 to run";
  }
  const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
  const std::string name = "bench-mandatory";
  File f;
  make_file(name, &f, 0);
  rgw_open_fd s1 = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &s1, nullptr, O_RDWR, RGW_OPEN_FLAG_SMB));
  f.fds.push_back(s1);
  const Locker smb{RGW_STATE_OWNER_SMB, 303, "", 7, "smbclient"};
  constexpr uint32_t flags = RGW_LOCK_WINDOWS | RGW_LOCK_MANDATORY;
  ASSERT_EQ(0, foreign_join(name, true, 1));	// a writer elsewhere
  MandatorySink sink;
  auto inbox = std::make_shared<rgw::fsio::Inbox>(*sender);
  ASSERT_EQ(0, inbox->start(&dp, rgw_pool(control_pool), &sink));
  /* stopped before `sink` goes, past a fatal failure too */
  auto stop_inbox = make_scope_guard([&inbox] { inbox->stop(); });
  const int n = 200;
  std::vector<double> lock_us, unlock_us;
  for (int i = 0; i < n; ++i) {
    auto t0 = std::chrono::steady_clock::now();
    ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, 0, 10,
		    flags));
    auto t1 = std::chrono::steady_clock::now();
    ASSERT_EQ(0, lk(s1, f.fh, smb, RGW_LOCK_OP_UNLOCK, 0, 0, 10, flags));
    auto t2 = std::chrono::steady_clock::now();
    lock_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    unlock_us.push_back(std::chrono::duration<double, std::micro>(t2 - t1).count());
  }
  auto show = [](std::vector<double> v) {
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (auto u : v) {
      sum += u;
    }
    auto at = [&](double q) {
      return v[std::min(v.size() - 1, static_cast<size_t>(q * v.size()))];
    };
    return fmt::format("n {}  mean {:.0f} us  p50 {:.0f}  p90 {:.0f}  p99 {:.0f}",
		       v.size(), sum / v.size(), at(0.5), at(0.9), at(0.99));
  };
  fmt::print("[bench] a mandatory lock, another gateway writing "
			   "and confirming:\n  lock    {}\n  unlock  {}\n"
			   "  MANDATORY confirms {}\n", show(lock_us),
			   show(unlock_us), sink.got.load());
  inbox->stop();
  drop_file(&f);
}

/* §6.2 (L4b):  another gateway's mandatory lock blocks this one's writes
 * once it has confirmed;  a file opened after the lock, without being told;
 * and a release it is not told of, found before it blocks */
TEST(FsioLock, AnotherGatewaysMandatoryLockBlocksWrites) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "foreign-mandatory";
  File f;
  make_file(name, &f, 0);
  Head hd;
  ASSERT_EQ(0, head_of(name, &hd));
  rgw_open_fd n = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &n, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(0, write_at(n, 0, 20));
  ASSERT_EQ(0, foreign_mandatory(hd, true));
  ASSERT_EQ(0, send_mandatory(hd));
  EXPECT_EQ(-RGW_ERR_LOCKED, write_at(n, 5, 1));
  EXPECT_EQ(0, write_at(n, 10, 10));
  ASSERT_EQ(0, foreign_mandatory(hd, false));
  EXPECT_EQ(0, write_at(n, 5, 1)) << "released:  read again before it blocks";
  ASSERT_EQ(0, rgw_close2(n, RGW_CLOSE_FLAG_NONE));
  (void)rgw_release2(n, RGW_RELEASE_FLAG_NONE);
  /* nothing here has it open:  confirmed at once;  the next open finds it */
  ASSERT_EQ(0, foreign_mandatory(hd, true));
  ASSERT_EQ(0, send_mandatory(hd));
  ASSERT_EQ(0, rgw_open2(fs, f.fh, &n, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  f.fds.push_back(n);
  EXPECT_EQ(-RGW_ERR_LOCKED, write_at(n, 5, 1)) << "opened after the lock";
  ASSERT_EQ(0, foreign_mandatory(hd, false));
  EXPECT_EQ(0, write_at(n, 5, 1));
  drop_file(&f);
}

/* unregistered, a RECALL is still accepted by the inbox but reaches no
 * callback */
TEST(FsioLock, UnregisteredReachesNoCallback) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  size_t before;
  {
    std::lock_guard l{seen.mtx};
    before = seen.events.size();
  }
  ASSERT_EQ(0, rgw_register_lock_events(fs, nullptr, nullptr,
					RGW_REG_LOCK_EVENTS_FLAG_NONE));
  ASSERT_EQ(0, recall("nobody", 1));
  EXPECT_FALSE(wait_for(before + 1, std::chrono::seconds(2)));
}

TEST(FsioLock, SHUTDOWN) {
  if (bucket_fh) {
    (void)rgw_fh_rele(fs, bucket_fh, RGW_FH_RELE_FLAG_NONE);
  }
  if (sender) {
    const DoutPrefix dp(g_ceph_context, ceph_subsys_rgw, "fsio_lock test: ");
    (void)rgw::fsio::incarnation_remove(&dp, *sender, control,
					sender->instance_id());
  }
  sender_locks.reset();
  sender.reset();
  cluster.shutdown();
  if (fs) {
    (void)rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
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
    if (ceph_argparse_witharg(args, i, &val, "--uid", static_cast<char*>(nullptr))) {
      uid = val;
    } else if (ceph_argparse_witharg(args, i, &val, "--control-pool",
				     static_cast<char*>(nullptr))) {
      control_pool = val;
    } else {
      ++i;
    }
  }
  if (access_key.empty() || secret_key.empty()) {
    std::cout << argv[0] << " no AWS credentials, exiting" << std::endl;
    return EPERM;
  }
  ::testing::InitGoogleTest(&argc, argv);
  saved_args.argc = argc;
  saved_args.argv = argv;
  return RUN_ALL_TESTS();
}
