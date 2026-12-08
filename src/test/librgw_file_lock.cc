// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §7.6 (the plan's D0b):  lock and delegation
 * events on a librgw mount, on a RADOS vstart whose zonegroup has the
 * fsio feature.  Another RADOS client sends RECALLs to this process's
 * inbox;  the mount's callback receives each, on librgw's own thread, in
 * order, naming the file by the handle key librgw gives it. */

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
#include "common/ceph_argparse.h"
#include "common/dout.h"
#include "rgw_lib.h"
#include "rgw_file_int.h"
#include "driver/rados/rgw_sal_rados.h"
#include "driver/rados/rgw_fsio_inbox.h"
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
  const auto id = cluster.pool_lookup(control_pool.c_str());
  ASSERT_GE(id, 0) << "no control pool " << control_pool;
  control.set_pool(id);
  ready = true;
}

/* a RECALL reaches the registered callback, on librgw's own thread, with
 * the handle key of the file it names and the client;  several arrive in
 * the order sent */
TEST(FsioLock, RecallReachesTheCallbackInOrder) {
  if (!ready) {
    GTEST_SKIP() << "INIT failed";
  }
  const std::string name = "recalled";
  struct stat st{};
  st.st_mode = 0644;
  struct rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, rgw_create(fs, bucket_fh, name.c_str(), &st, RGW_SETATTR_MODE,
			  &fh, 0, RGW_CREATE_FLAG_NONE));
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
  ASSERT_EQ(0, rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE));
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
