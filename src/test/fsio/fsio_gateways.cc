// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4, §4.6:  invalidations between two gateways.
 * librgw is one instance per process, so the second gateway is a child
 * process on the same vstart, driven over a pipe by one-line commands;
 * the parent is the first, and runs the cases.  Each gateway re-reads
 * cached attributes only past an hour, so what the other shows changes
 * only by an invalidation.  Run by fsio_validate.rs's `gateways` step,
 * once relaxed and once with FSIO_GATEWAYS_DELIVERY=reliable, every mount
 * then reliable (rgw_mount3), and the reliable cases run. */

#include <fcntl.h>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "include/function2.hpp"
#include "include/rados/librgw.h"
#include "include/rados/rgw_file.h"
#include "common/dout.h"
#include "global/global_context.h"
#include "rgw_lib.h"
#include "rgw_sal.h"

namespace {

std::string uid, akey, skey;
std::string bucket;
librgw_t h = nullptr;
/* §4.4:  every mount's delivery mode */
rgw_mount_args margs{RGW_FSIO_DELIVERY_RELAXED};
bool reliable() { return margs.fsio_delivery == RGW_FSIO_DELIVERY_RELIABLE; }

/* the invalidate up-calls a mount received, by handle key */
struct Upcalls {
  std::mutex mtx;
  std::map<std::pair<uint64_t, uint64_t>, int> seen;
  static void cb(void* arg, struct rgw_fh_hk hk) {
    auto* u = static_cast<Upcalls*>(arg);
    std::lock_guard l{u->mtx};
    ++u->seen[{hk.bucket, hk.object}];
  }
  int count(const rgw_file_handle* fh) {
    std::lock_guard l{mtx};
    auto i = seen.find({fh->fh_hk.bucket, fh->fh_hk.object});
    return i == seen.end() ? 0 : i->second;
  }
};

std::vector<const char*> librgw_args(const char* argv0)
{
  static std::vector<std::string> extra;
  /* the FSIO expirer's grace and interval short, for the crash case */
  std::vector<const char*> a{argv0, "--rgw-nfs-attr-revalidate-secs", "3600",
			     "--rgw-fsio-op-timeout", "5",
			     "--rgw-fsio-expirer-interval", "5"};
  return a;
}

/* §4.4 (C):  this gateway's count of other FSIO gateways */
int others()
{
  std::map<std::string, std::string> out;
  if (rgw::g_rgwlib->get_driver()->driver_hint(
	rgw::g_rgwlib, "fsio-presence", {}, &out) < 0) {
    return -1;
  }
  return std::stoi(out["others"]);
}

/* F12:  "0", this gateway's watches as if lost;  "1", set again */
int trust(const std::string& t)
{
  std::map<std::string, std::string> out;
  return rgw::g_rgwlib->get_driver()->driver_hint(
    rgw::g_rgwlib, "fsio-presence", {{"trust", t}}, &out);
}

bool eventually(fu2::function_view<bool()> f, int secs = 10)
{
  const auto until = std::chrono::steady_clock::now() +
    std::chrono::seconds(secs);
  while (std::chrono::steady_clock::now() < until) {
    if (f()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return f();
}

/* --- the second gateway:  a command loop on its pipes --- */

struct Child {
  rgw_fs* fs = nullptr;
  rgw_file_handle* bfh = nullptr;
  Upcalls up;
  std::map<std::string, rgw_file_handle*> fhs;
  std::map<std::string, rgw_open_fd> fds;

  std::string run(const std::string& line) {
    std::istringstream in(line);
    std::string cmd, name;
    in >> cmd >> name;
    if (cmd == "others") {
      return std::to_string(others());
    }
    if (cmd == "trust") {
      return std::to_string(trust(name));
    }
    if (cmd == "lookup") {
      rgw_file_handle* fh = nullptr;
      int r = rgw_lookup(fs, bfh, name.c_str(), &fh, nullptr, 0,
			 RGW_LOOKUP_FLAG_NONE);
      if (r == 0) {
	fhs[name] = fh;
      }
      return std::to_string(r);
    }
    if (cmd == "getattr") {
      struct stat st{};
      int r = rgw_getattr(fs, fhs.at(name), &st, RGW_GETATTR_FLAG_NONE);
      return fmt::format("{} {} {:o}", r, st.st_size, st.st_mode & 07777);
    }
    if (cmd == "upcalls") {
      return std::to_string(up.count(name == "." ? bfh : fhs.at(name)));
    }
    /* "open" a read open, "openw" a write open (its fd "w:name") */
    if (cmd == "open" || cmd == "openw") {
      const bool w = cmd == "openw";
      rgw_open_fd fd = nullptr;
      int r = rgw_open2(fs, fhs.at(name), &fd, nullptr, w ? O_RDWR : O_RDONLY,
			RGW_OPEN_FLAG_NONE);
      if (r == 0) {
	fds[w ? "w:" + name : name] = fd;
      }
      return std::to_string(r);
    }
    if (cmd == "read" || cmd == "readw") {
      char buf[64]{};
      struct iovec iov{buf, sizeof(buf)};
      uint64_t n = 0;
      int r = rgw_readv(fds.at(cmd == "readw" ? "w:" + name : name), &iov, 1,
			0, &n, RGW_READ_FLAG_NONE);
      return fmt::format("{} {}", r, std::string(buf, n));
    }
    /* "write name data":  at 0, through its write open */
    if (cmd == "write") {
      std::string data;
      in >> data;
      struct iovec iov{data.data(), data.size()};
      uint64_t n = 0;
      int r = rgw_writev(fds.at("w:" + name), &iov, 1, 0, &n,
			 RGW_WRITE_FLAG_NONE);
      return fmt::format("{} {}", r, n);
    }
    /* the gateway dies:  no close, no umount, no reply */
    if (cmd == "crash") {
      kill(getpid(), SIGKILL);
    }
    if (cmd == "close" || cmd == "closew") {
      const auto k = cmd == "closew" ? "w:" + name : name;
      int r = rgw_close2(fds.at(k), RGW_CLOSE_FLAG_NONE);
      rgw_release2(fds.at(k), RGW_RELEASE_FLAG_NONE);
      fds.erase(k);
      return std::to_string(r);
    }
    return "?";
  }

  int serve(int in, int out) {
    if (int r = rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(), "/",
			   &margs, &fs, RGW_MOUNT_FLAG_NONE); r < 0) {
      return r;
    }
    rgw_register_invalidate(fs, &Upcalls::cb, &up,
			    RGW_REG_INVALIDATE_FLAG_NONE);
    if (int r = rgw_lookup(fs, fs->root_fh, bucket.c_str(), &bfh, nullptr, 0,
			   RGW_LOOKUP_FLAG_NONE); r < 0) {
      return r;
    }
    FILE* fin = fdopen(in, "r");
    FILE* fout = fdopen(out, "w");
    char line[256];
    fputs("ready\n", fout);
    fflush(fout);
    while (fgets(line, sizeof(line), fin)) {
      std::string l(line);
      l.erase(l.find_last_not_of("\n") + 1);
      if (l == "quit") {
	break;
      }
      fputs((run(l) + "\n").c_str(), fout);
      fflush(fout);
    }
    for (auto& [n, fh] : fhs) {
      rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
    }
    rgw_fh_rele(fs, bfh, RGW_FH_RELE_FLAG_NONE);
    rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
    return 0;
  }
};

/* --- the first gateway:  the cases --- */

FILE* to_child = nullptr;
FILE* from_child = nullptr;
rgw_fs* fs = nullptr;
rgw_file_handle* bfh = nullptr;

std::string ask(const std::string& cmd)
{
  fputs((cmd + "\n").c_str(), to_child);
  fflush(to_child);
  char line[256];
  if (!fgets(line, sizeof(line), from_child)) {
    return "EOF";
  }
  std::string l(line);
  l.erase(l.find_last_not_of("\n") + 1);
  return l;
}

/* the object's published content, read as S3 reads it, through the SAL:
 * an NFS open would join a live session instead (§4.7, D4) */
std::string published(const std::string& name)
{
  const DoutPrefix dp{g_ceph_context, ceph_subsys_rgw, "fsio gateways: "};
  std::unique_ptr<rgw::sal::Bucket> b;
  if (rgw::g_rgwlib->get_driver()->load_bucket(
	&dp, rgw_bucket(std::string(), bucket), &b, null_yield) < 0) {
    return "<no bucket>";
  }
  auto obj = b->get_object(rgw_obj_key(name));
  auto rop = obj->get_read_op();
  if (int r = rop->prepare(null_yield, &dp); r < 0) {
    return fmt::format("<prepare {}>", r);
  }
  ceph::buffer::list bl;
  const int64_t size = obj->get_size();
  for (int64_t ofs = 0; ofs < size; ) {
    ceph::buffer::list part;
    const int r = rop->read(ofs, size - 1, part, null_yield, &dp);
    if (r <= 0) {
      return fmt::format("<read {}>", r);
    }
    ofs += r;
    bl.claim_append(part);
  }
  return bl.to_str();
}

/* a file written and published by this gateway */
rgw_file_handle* write_file(const std::string& name, const std::string& data)
{
  rgw_file_handle* fh = nullptr;
  if (rgw_lookup(fs, bfh, name.c_str(), &fh, nullptr, 0,
		 RGW_LOOKUP_FLAG_CREATE) < 0) {
    return nullptr;
  }
  rgw_open_args args{};
  args.createmode = RGW_CREATEMODE_UNCHECKED;
  rgw_open_fd fd = nullptr;
  if (rgw_open2(fs, fh, &fd, &args, O_RDWR | O_TRUNC,
		RGW_OPEN_FLAG_NONE) < 0) {
    return nullptr;
  }
  struct iovec iov{const_cast<char*>(data.data()), data.size()};
  uint64_t n = 0;
  rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE);
  rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  return fh;
}

} // anonymous namespace

/* §4.4 (C):  each counts the other */
TEST(FSIOGateways, PresenceCountsEachOther)
{
  EXPECT_TRUE(eventually([] { return others() >= 1; }));
  EXPECT_TRUE(eventually([] { return ask("others") != "0"; }));
}

/* A.5:  a chmod on one gateway reaches the other's cached attributes and
 * its up-call */
TEST(FSIOGateways, SetattrReachesTheOther)
{
  auto* fh = write_file("gw-chmod", "one");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup gw-chmod"));
  const auto before = ask("getattr gw-chmod");
  struct stat st{};
  st.st_mode = 0600;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE,
			   RGW_SETATTR_FLAG_NONE));
  EXPECT_TRUE(eventually([] { return ask("upcalls gw-chmod") != "0"; }))
    << "no up-call";
  EXPECT_TRUE(eventually([] { return ask("getattr gw-chmod") == "0 3 600"; }))
    << "before " << before << ", after " << ask("getattr gw-chmod");
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* rule 7, §4.4:  a publish here moves the other gateway's reader to the
 * new content at its next READ */
TEST(FSIOGateways, PublishMovesTheOthersReader)
{
  auto* fh = write_file("gw-publish", "one");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup gw-publish"));
  ASSERT_EQ("0", ask("open gw-publish"));
  ASSERT_EQ("0 one", ask("read gw-publish"));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  fh = write_file("gw-publish", "two!");
  ASSERT_NE(nullptr, fh);
  EXPECT_TRUE(eventually([] { return ask("upcalls gw-publish") != "0"; }));
  EXPECT_EQ("0 two!", ask("read gw-publish"));
  EXPECT_EQ("0", ask("close gw-publish"));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* rule 11:  an unlink here:  the other's cached handle finds it gone */
TEST(FSIOGateways, UnlinkReachesTheOther)
{
  auto* fh = write_file("gw-unlink", "one");
  ASSERT_NE(nullptr, fh);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  ASSERT_EQ("0", ask("lookup gw-unlink"));
  ASSERT_EQ("0 3 ", ask("getattr gw-unlink").substr(0, 4));
  ASSERT_EQ(0, rgw_unlink(fs, bfh, "gw-unlink", RGW_UNLINK_FLAG_NONE));
  EXPECT_TRUE(eventually([] { return ask("upcalls gw-unlink") != "0"; }));
  EXPECT_NE('0', ask("getattr gw-unlink")[0]);
}

/* A.5:  a create here changes the bucket's entries there */
TEST(FSIOGateways, CreateChangesTheOthersDirectory)
{
  const int before = std::stoi(ask("upcalls ."));
  auto* fh = write_file("gw-create", "new");
  ASSERT_NE(nullptr, fh);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  EXPECT_TRUE(eventually([before] {
    return std::stoi(ask("upcalls .")) > before;
  }));
  (void) rgw_unlink(fs, bfh, "gw-create", RGW_UNLINK_FLAG_NONE);
}

/* §4.7 rule 6 (2026-12-05):  the other gateway's write open that has not
 * written, and its reader, follow this gateway's session once it has data
 * written, at their next READ after the invalidation;  their later reads
 * are the session's */
TEST(FSIOGateways, UnwrittenWriterFollowsTheOthersSession)
{
  auto* fh = write_file("gw-rejoin", "one");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup gw-rejoin"));
  ASSERT_EQ("0", ask("openw gw-rejoin"));
  ASSERT_EQ("0", ask("open gw-rejoin"));
  ASSERT_EQ("0 one", ask("readw gw-rejoin"));
  ASSERT_EQ("0 one", ask("read gw-rejoin"));
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  std::string two{"TWO"};
  struct iovec iov{two.data(), two.size()};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
  EXPECT_TRUE(eventually([] { return ask("readw gw-rejoin") == "0 TWO"; }))
    << "the write open reads " << ask("readw gw-rejoin");
  EXPECT_EQ("0 TWO", ask("read gw-rejoin")) << "its reader with it";
  EXPECT_EQ("0", ask("closew gw-rejoin"));
  EXPECT_EQ("0", ask("close gw-rejoin"));
  EXPECT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* F12, §4.6:  a change sent while the other's watches are lost does not
 * reach it;  set again, it invalidates every handle it holds, so the
 * change is seen and its up-call made */
TEST(FSIOGateways, TrustRegainedInvalidatesEveryHandle)
{
  auto* fh = write_file("gw-trust", "one");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup gw-trust"));
  ASSERT_EQ("0 3 ", ask("getattr gw-trust").substr(0, 4));
  ASSERT_EQ("0", ask("trust 0"));
  struct stat st{};
  st.st_mode = 0600;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE,
			   RGW_SETATTR_FLAG_NONE));
  /* well past rgw_fsio_invalidate_window_ms:  a change delivered would
   * have made its up-call by now */
  std::this_thread::sleep_for(std::chrono::seconds(1));
  EXPECT_EQ("0", ask("upcalls gw-trust")) << "the change was not dropped";
  /* untrusted, its attributes are read from the head */
  EXPECT_EQ("0 3 600", ask("getattr gw-trust"));
  ASSERT_EQ("0", ask("trust 1"));
  EXPECT_TRUE(eventually([] { return ask("upcalls gw-trust") != "0"; }))
    << "no up-call when trusted again";
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §4.4, reliable delivery:  a change through a reliable export returns
 * once every live FSIO gateway has applied it:  the other's up-call has
 * run by then, with no waiting here */
TEST(FSIOGateways, ReliableChangesAreAppliedOnReturn)
{
  if (!reliable()) {
    GTEST_SKIP() << "relaxed mounts";
  }
  auto* fh = write_file("gw-reliable", "one");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup gw-reliable"));
  ASSERT_EQ("0 3 ", ask("getattr gw-reliable").substr(0, 4));

  /* a setattr */
  struct stat st{};
  st.st_mode = 0600;
  ASSERT_EQ(0, rgw_setattr(fs, fh, &st, RGW_SETATTR_MODE,
			   RGW_SETATTR_FLAG_NONE));
  EXPECT_EQ("1", ask("upcalls gw-reliable")) << "setattr returned first";
  EXPECT_EQ("0 3 600", ask("getattr gw-reliable"));

  /* a first write that makes its session the view */
  ASSERT_EQ("0", ask("open gw-reliable"));
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  std::string two{"TWO"};
  struct iovec iov{two.data(), two.size()};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(fd, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
  EXPECT_EQ("2", ask("upcalls gw-reliable")) << "the write returned first";
  EXPECT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  EXPECT_EQ("0 TWO", ask("read gw-reliable"));
  EXPECT_EQ("0", ask("close gw-reliable"));

  /* an unlink */
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  const int before = std::stoi(ask("upcalls gw-reliable"));
  ASSERT_EQ(0, rgw_unlink(fs, bfh, "gw-reliable", RGW_UNLINK_FLAG_NONE));
  EXPECT_GT(std::stoi(ask("upcalls gw-reliable")), before)
    << "the unlink returned first";
  EXPECT_NE('0', ask("getattr gw-reliable")[0]);
}

/* §7:  one delivery mode per bucket in a process, "/" counting as every
 * bucket */
TEST(FSIOGateways, AMountInTheOtherModeIsRefused)
{
  rgw_mount_args other{reliable() ? uint32_t(RGW_FSIO_DELIVERY_RELAXED)
				  : uint32_t(RGW_FSIO_DELIVERY_RELIABLE)};
  rgw_fs* f = nullptr;
  EXPECT_EQ(-EINVAL, rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(),
				bucket.c_str(), &other, &f,
				RGW_MOUNT_FLAG_NONE)) << "beside a / mount";
  EXPECT_EQ(-EINVAL, rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(),
				"/", &other, &f, RGW_MOUNT_FLAG_NONE));
  ASSERT_EQ(0, rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(),
			  bucket.c_str(), &margs, &f, RGW_MOUNT_FLAG_NONE))
    << "the same mode";
  EXPECT_EQ(0, rgw_umount(f, RGW_UMOUNT_FLAG_NONE));
  rgw_mount_args bad{7};
  EXPECT_EQ(-EINVAL, rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(),
				bucket.c_str(), &bad, &f,
				RGW_MOUNT_FLAG_NONE)) << "an unknown mode";
}

/* step 10 (FSIO_RADOS_DESIGN.md §4.3, §3.7):  the other gateway dies
 * with a write open and a write it acknowledged:  once its watches lapse
 * and its grace passes, this gateway's FSIO expirer fence-finalizes its
 * shadow and publishes the write.  Last:  it ends the other gateway */
TEST(FSIOGateways, TheOthersCrashIsTakenOver)
{
  rgw_file_handle* fh = write_file("crash", "before");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup crash"));
  ASSERT_EQ("0", ask("openw crash"));
  ASSERT_EQ("0 6", ask("write crash after!"));
  EXPECT_EQ("EOF", ask("crash"));
  /* unpublished until a takeover:  its watches have not yet lapsed */
  ASSERT_EQ("before", published("crash"));
  /* the watch timeout, the grace, an expirer interval */
  EXPECT_TRUE(eventually([] { return published("crash") == "after!"; }, 180))
    << "the dead gateway's acknowledged write not published:  "
    << published("crash");
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

int main(int argc, char** argv)
{
  signal(SIGPIPE, SIG_IGN);		// the last case's child is gone
  uid = getenv("FSIO_GATEWAYS_UID") ? getenv("FSIO_GATEWAYS_UID") : "testid";
  akey = getenv("AWS_ACCESS_KEY_ID") ? getenv("AWS_ACCESS_KEY_ID") : "";
  skey = getenv("AWS_SECRET_ACCESS_KEY") ? getenv("AWS_SECRET_ACCESS_KEY") : "";
  if (akey.empty() || skey.empty()) {
    std::cerr << "needs AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY\n";
    return 2;
  }
  bucket = fmt::format("fsio-gw-{}", getpid());
  if (const char* d = getenv("FSIO_GATEWAYS_DELIVERY");
      d && std::string_view(d) == "reliable") {
    margs.fsio_delivery = RGW_FSIO_DELIVERY_RELIABLE;
  }

  int down[2], up[2];
  if (pipe(down) < 0 || pipe(up) < 0) {
    return 2;
  }
  /* the parent's bucket first, so the child finds it */
  auto args = librgw_args(argv[0]);
  ::testing::InitGoogleTest(&argc, argv);
  for (int i = 1; i < argc; ++i) {
    args.push_back(argv[i]);
  }
  const pid_t child = fork();
  if (child == 0) {
    close(down[1]);
    close(up[0]);
    /* wait for the parent's go:  its bucket exists */
    char go;
    if (read(down[0], &go, 1) != 1) {
      _exit(2);
    }
    if (librgw_create(&h, int(args.size()), const_cast<char**>(args.data()))
	< 0) {
      _exit(2);
    }
    Child c;
    const int r = c.serve(down[0], up[1]);
    librgw_shutdown(h);
    _exit(r < 0 ? 2 : 0);
  }
  close(down[0]);
  close(up[1]);
  if (librgw_create(&h, int(args.size()), const_cast<char**>(args.data()))
      < 0) {
    return 2;
  }
  int rc = 2;
  if (rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(), "/", &margs,
		 &fs, RGW_MOUNT_FLAG_NONE) == 0) {
    struct stat st{};
    st.st_mode = 0755;
    rgw_file_handle* made = nullptr;
    if (rgw_mkdir(fs, fs->root_fh, bucket.c_str(), &st, RGW_SETATTR_MODE,
		  &made, RGW_MKDIR_FLAG_NONE) == 0) {
      rgw_fh_rele(fs, made, RGW_FH_RELE_FLAG_NONE);
    }
    if (rgw_lookup(fs, fs->root_fh, bucket.c_str(), &bfh, nullptr, 0,
		   RGW_LOOKUP_FLAG_NONE) == 0) {
      to_child = fdopen(down[1], "w");
      from_child = fdopen(up[0], "r");
      fputc('g', to_child);
      fflush(to_child);
      char line[64];
      if (fgets(line, sizeof(line), from_child) &&
	  std::string(line) == "ready\n") {
	rc = RUN_ALL_TESTS();
      } else {
	std::cerr << "the second gateway did not start\n";
      }
      fputs("quit\n", to_child);
      fflush(to_child);
      rgw_fh_rele(fs, bfh, RGW_FH_RELE_FLAG_NONE);
    }
    rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
  }
  int status = 0;
  waitpid(child, &status, 0);
  librgw_shutdown(h);
  return rc;
}
