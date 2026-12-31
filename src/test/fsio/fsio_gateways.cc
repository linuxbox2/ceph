// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4, §4.6:  invalidations between two gateways.
 * librgw is one instance per process, so the second gateway is a child
 * process on the same vstart, driven over a pipe by one-line commands;
 * the parent is the first, and runs the cases.  Each gateway re-reads
 * cached attributes only past an hour, so what the other shows changes
 * only by an invalidation.  Run by fsio_validate.rs's `gateways` step,
 * once relaxed and once with FSIO_GATEWAYS_DELIVERY=reliable, every mount
 * then reliable (rgw_mount3), and the reliable cases run.  The second
 * gateway has a node (rgw_fsio_node_id);  a restart of it is this program
 * run again in the child's mode, on the same node (FSIO_LOCKING_DESIGN.md
 * §9). */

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
std::string argv0;
std::vector<std::string> passed;	// the command line's, after gtest's
/* the second gateway's node, kept across its restarts */
std::string child_node() { return "--rgw-fsio-node-id=" + bucket + "-child"; }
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
			     "--rgw-fsio-expirer-interval", "5",
			     /* R6:  its floor, the lease (20 s) */
			     "--rgw-fsio-reclaim-window", "10"};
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

/* §9 (R3):  a lock owner of the client "client-A" (a v4 client's
 * long-form identity), its clientid `client_id` -- new at each restart */
rgw_state_owner owner_a(uint32_t type, const std::string& owner,
			uint64_t client_id)
{
  static const std::string client = "client-A";
  rgw_state_owner o{};
  o.owner_type = type;
  o.client_id = client_id;
  o.owner_len = owner.size();
  o.owner = owner.data();
  o.reclaim_len = client.size();
  o.reclaim = client.data();
  return o;
}

/* a lock owner of the NFSv3 client host "host-A" (its caller name, which
 * its reclaims are matched by) */
rgw_state_owner owner_nlm(const std::string& owner)
{
  static const std::string host = "host-A";
  rgw_state_owner o{};
  o.owner_type = RGW_STATE_OWNER_NLM;
  o.owner_id = 401;
  o.client_len = host.size();
  o.client = host.data();
  o.owner_len = owner.size();
  o.owner = owner.data();
  return o;
}

/* the owners' ranges:  "o1" [0, 10), "o2" [20, 30), "o3" [40, 50);  an
 * NFSv3 client's, "n1" [60, 70), "n2" [80, 90) */
uint64_t range_of(const std::string& owner)
{
  return owner == "o1" ? 0 : owner == "o2" ? 20 : owner == "n1" ? 60 :
    owner == "n2" ? 80 : 40;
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
    /* "create name":  a file of this gateway's, empty, looked up here */
    if (cmd == "create") {
      struct stat st{};
      st.st_mode = 0644;
      rgw_file_handle* fh = nullptr;
      int r = rgw_create(fs, bfh, name.c_str(), &st, RGW_SETATTR_MODE, &fh,
			 0, RGW_CREATE_FLAG_NONE);
      if (r == 0) {
	fhs[name] = fh;
      }
      return std::to_string(r);
    }
    /* "fhk name":  its handle's key, as a client holds it */
    if (cmd == "fhk") {
      const auto* fh = fhs.at(name);
      return fmt::format("{} {}", fh->fh_hk.bucket, fh->fh_hk.object);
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
    /* "lock name owner client_id", "reclaim ...":  a write lock of the
     * owner's range, through the write open */
    if (cmd == "lock" || cmd == "reclaim") {
      std::string owner;
      uint64_t client_id = 0;
      in >> owner >> client_id;
      const auto o = owner_a(RGW_STATE_OWNER_NFS4_LOCK, owner, client_id);
      return std::to_string(rgw_lock(
	fs, fhs.at(name), fds.at("w:" + name), &o, RGW_LOCK_OP_LOCK,
	RGW_LOCK_WRITE, range_of(owner), 10, nullptr, nullptr,
	cmd == "reclaim" ? RGW_LOCK_RECLAIM : RGW_LOCK_FLAG_NONE));
    }
    /* "nlm name owner":  a write lock of the NFSv3 client's owner's range,
     * through the file's global open, as NLM's are */
    if (cmd == "nlm") {
      std::string owner;
      in >> owner;
      rgw_open_fd g = nullptr;
      if (int r = rgw_open2(fs, fhs.at(name), &g, nullptr, O_RDWR,
			    RGW_OPEN_FLAG_V3); r < 0) {
	return std::to_string(r);
      }
      const auto o = owner_nlm(owner);
      return std::to_string(rgw_lock(
	fs, fhs.at(name), g, &o, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
	range_of(owner), 10, nullptr, nullptr, RGW_LOCK_FLAG_NONE));
    }
    /* "opendeny name client_id", "reclaimdeny ...":  a write open denying
     * writes (its fd "d:name") */
    if (cmd == "opendeny" || cmd == "reclaimdeny") {
      uint64_t client_id = 0;
      in >> client_id;
      static const std::string oo = "oo";
      const auto o = owner_a(RGW_STATE_OWNER_NFS4_OPEN, oo, client_id);
      rgw_open_args args{};
      args.owner = &o;
      rgw_open_fd fd = nullptr;
      int r = rgw_open2(fs, fhs.at(name), &fd, &args, O_RDWR,
			RGW_OPEN_FLAG_DENY_WRITE_MAND |
			(cmd == "reclaimdeny" ? RGW_OPEN_FLAG_RECLAIM : 0));
      if (r == 0) {
	fds["d:" + name] = fd;
      }
      return std::to_string(r);
    }
    /* "openo name client_id":  client-A's open-owner "oo"'s write open,
     * denying nothing (its fd "o:name");  "deleg name client_id":  a write
     * delegation for client-A through it */
    if (cmd == "openo") {
      uint64_t client_id = 0;
      in >> client_id;
      static const std::string oo = "oo";
      const auto o = owner_a(RGW_STATE_OWNER_NFS4_OPEN, oo, client_id);
      rgw_open_args args{};
      args.owner = &o;
      rgw_open_fd fd = nullptr;
      int r = rgw_open2(fs, fhs.at(name), &fd, &args, O_RDWR,
			RGW_OPEN_FLAG_NONE);
      if (r == 0) {
	fds["o:" + name] = fd;
      }
      return std::to_string(r);
    }
    if (cmd == "deleg") {
      uint64_t client_id = 0;
      in >> client_id;
      const auto o = owner_a(RGW_STATE_OWNER_NFS4_CLIENT, {}, client_id);
      return std::to_string(rgw_deleg(fs, fhs.at(name), fds.at("o:" + name),
				      &o, RGW_DELEG_WRITE, RGW_DELEG_FLAG_NONE));
    }
    /* "delegown name client_id":  as ganesha, a write delegation for client-A
     * through an open of the delegation's own (its fd "g:name");  "writeg name
     * data":  a write under it;  "closeo name":  the client's open closed */
    if (cmd == "delegown") {
      uint64_t client_id = 0;
      in >> client_id;
      rgw_open_fd fd = nullptr;
      if (int r = rgw_open2(fs, fhs.at(name), &fd, nullptr, O_RDWR,
			    RGW_OPEN_FLAG_NONE); r < 0) {
	return std::to_string(r);
      }
      fds["g:" + name] = fd;
      const auto o = owner_a(RGW_STATE_OWNER_NFS4_CLIENT, {}, client_id);
      return std::to_string(rgw_deleg(fs, fhs.at(name), fd, &o, RGW_DELEG_WRITE,
				      RGW_DELEG_FLAG_NONE));
    }
    if (cmd == "writeg") {
      std::string data;
      in >> data;
      struct iovec iov{data.data(), data.size()};
      uint64_t n = 0;
      int r = rgw_writev(fds.at("g:" + name), &iov, 1, 0, &n,
			 RGW_WRITE_FLAG_NONE);
      return fmt::format("{} {}", r, n);
    }
    if (cmd == "grace") {
      return std::to_string(rgw_grace_ended(h, RGW_GRACE_FLAG_NONE));
    }
    /* the gateway dies:  no close, no umount, no reply */
    if (cmd == "crash") {
      kill(getpid(), SIGKILL);
    }
    if (cmd == "close" || cmd == "closew" || cmd == "closeo") {
      const auto k = cmd == "closew" ? "w:" + name :
	cmd == "closeo" ? "o:" + name : name;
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
pid_t restarted = 0;			// the second gateway's latest restart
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

/* §9:  the second gateway started again, on its node:  this program
 * run in the child's mode, its pipes fds 3 and 4.  Not a fork alone:  this
 * process's librgw has threads */
bool restart_child()
{
  if (to_child) {
    fclose(to_child);
    fclose(from_child);
    to_child = from_child = nullptr;
  }
  int down[2], up[2];
  if (pipe(down) < 0 || pipe(up) < 0) {
    return false;
  }
  if (restarted) {
    waitpid(restarted, nullptr, 0);
    restarted = 0;
  }
  const pid_t pid = fork();
  if (pid == 0) {
    dup2(down[0], 3);
    dup2(up[1], 4);
    for (int fd : {down[0], down[1], up[0], up[1]}) {
      if (fd > 4) {
	close(fd);
      }
    }
    std::vector<const char*> a{argv0.c_str(), "--fsio-gateways-restarted",
			       bucket.c_str()};
    for (const auto& s : passed) {
      a.push_back(s.c_str());
    }
    a.push_back(nullptr);
    execv(argv0.c_str(), const_cast<char**>(a.data()));
    _exit(2);
  }
  restarted = pid;
  close(down[0]);
  close(up[1]);
  to_child = fdopen(down[1], "w");
  from_child = fdopen(up[0], "r");
  char line[64];
  return fgets(line, sizeof(line), from_child) &&
    std::string(line) == "ready\n";
}

/* a write lock of "client-P"'s at `offset`, length 10, through `fd` */
int parent_lock(rgw_file_handle* fh, rgw_open_fd fd, uint64_t offset)
{
  static const std::string client = "client-P", owner = "p";
  rgw_state_owner o{};
  o.owner_type = RGW_STATE_OWNER_NFS4_LOCK;
  o.client_id = 9;
  o.owner_len = owner.size();
  o.owner = owner.data();
  o.reclaim_len = client.size();
  o.reclaim = client.data();
  return rgw_lock(fs, fh, fd, &o, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, offset,
		  10, nullptr, nullptr, RGW_LOCK_FLAG_NONE);
}

/* §9 (R6):  a reclaim, through `fd`, of what client-A's `owner` held at
 * `offset` (length 10) through a dead gateway:  this gateway as the one
 * a failed-over client reaches */
int reclaim_as_a(rgw_file_handle* fh, rgw_open_fd fd, const std::string& owner,
		 uint64_t offset)
{
  const auto o = owner_a(RGW_STATE_OWNER_NFS4_LOCK, owner, 9);
  return rgw_lock(fs, fh, fd, &o, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE, offset,
		  10, nullptr, nullptr, RGW_LOCK_RECLAIM);
}

/* §9 (R6):  client-A's open reclaim of open-owner `owner` here, through a
 * dead gateway:  0 its open made (*fd), else the error */
int reclaim_open_as_a(rgw_file_handle* fh, const std::string& owner,
		      rgw_open_fd* fd)
{
  const auto o = owner_a(RGW_STATE_OWNER_NFS4_OPEN, owner, 9);
  rgw_open_args args{};
  args.owner = &o;
  return rgw_open2(fs, fh, fd, &args, O_RDWR, RGW_OPEN_FLAG_RECLAIM);
}

void close_fd(rgw_open_fd fd)
{
  rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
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

/* §9 (R3, FSIO_LOCKING_DESIGN.md):  the second gateway, holding two lock
 * owners' locks and a share deny, dies and starts again on its node.  Its
 * client reclaims one owner and the open:  the reclaims take over what the
 * predecessor held, and what no client reclaimed is held until grace's
 * end, then dropped.  After the crash case */
TEST(FSIOGateways, ARestartReclaimsItsLocks)
{
  (void)ask("crash");			// if the crash case did not run
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("reclaim", "locks");
  rgw_file_handle* dfh = write_file("reclaimdeny", "deny");
  ASSERT_NE(nullptr, fh);
  ASSERT_NE(nullptr, dfh);
  ASSERT_EQ("0", ask("lookup reclaim"));
  ASSERT_EQ("0", ask("openw reclaim"));
  ASSERT_EQ("0", ask("lock reclaim o1 1"));
  ASSERT_EQ("0", ask("lock reclaim o2 1"));
  ASSERT_EQ("0", ask("lookup reclaimdeny"));
  ASSERT_EQ("0", ask("opendeny reclaimdeny 1"));
  /* this gateway's own lock, which neither the reclaims nor grace's end
   * touch */
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, parent_lock(fh, fd, 40));
  EXPECT_EQ("EOF", ask("crash"));

  /* the same node:  the dead incarnation its predecessor, its client
   * with a new clientid */
  ASSERT_TRUE(restart_child());
  ASSERT_EQ("0", ask("lookup reclaim"));
  ASSERT_EQ("0", ask("openw reclaim"));
  /* its replacement declared it dead as it started (§4.3a, 1.1), so the
   * first reclaim is granted, its watches lapsed or not */
  ASSERT_EQ("0", ask("reclaim reclaim o1 2"));
  /* the deny reclaimed once the predecessor's opens are expired */
  ASSERT_EQ("0", ask("lookup reclaimdeny"));
  EXPECT_TRUE(eventually([] {
    return ask("reclaimdeny reclaimdeny 2") == "0";
  }, 60));

  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 0)) << "o1, reclaimed";
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 20)) << "o2, held through grace";
  ASSERT_EQ("0", ask("grace"));
  EXPECT_EQ(0, parent_lock(fh, fd, 20)) << "o2, dropped at grace's end";
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 0)) << "o1, still held";
  EXPECT_EQ(std::to_string(-EAGAIN), ask("lock reclaim o3 2"))
    << "this gateway's lock, untouched";
  rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);

  /* the reclaimed deny refuses this gateway's writer */
  rgw_open_fd dfd = nullptr;
  EXPECT_EQ(-RGW_ERR_SHARE_DENIED,
	    rgw_open2(fs, dfh, &dfd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  rgw_fh_rele(fs, dfh, RGW_FH_RELE_FLAG_NONE);
}

/* §9 (R6, DECISIONS 2026-12-12):  the second gateway dies holding a lock
 * and starts no successor:  this gateway's expirer opens its reclaim
 * window, ends it after its length, and drops what no client reclaimed
 * -- recovery by the gateways running then, with no successor.  Last:  it
 * ends the second gateway */
/* §9 (R6, DECISIONS 2026-12-12):  the second gateway dies holding two
 * owners' locks for client-A, and no successor starts.  Client-A fails
 * over to this gateway and reclaims one owner here:  -EBUSY while the dead
 * gateway is still listed and while its reclaim window is pending, then
 * rebound once the window is open.  While it is open the file is not
 * removed, renamed, renamed over or resized, by an open that truncates
 * included (M2, (43a-2)), the reclaimed range is the client's, the other still the
 * dead gateway's;  after its end, the other is free */
TEST(FSIOGateways, AFailedOverClientReclaimsHere)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("failover", "held");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup failover"));
  ASSERT_EQ("0", ask("openw failover"));
  ASSERT_EQ("0", ask("lock failover o1 1"));
  ASSERT_EQ("0", ask("lock failover o2 1"));
  EXPECT_EQ("EOF", ask("crash"));
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EBUSY, reclaim_as_a(fh, fd, "o1", 0)) << "the dead still listed";
  /* its watches lapse, its grace, its window opened by this gateway */
  int r = -EBUSY;
  EXPECT_TRUE(eventually([&] {
    r = reclaim_as_a(fh, fd, "o1", 0);
    return r != -EBUSY;
  }, 180)) << "the reclaim never left -EBUSY";
  ASSERT_EQ(0, r) << "the reclaim in the open window";
  EXPECT_EQ(-EBUSY, rgw_unlink(fs, bfh, "failover", RGW_UNLINK_FLAG_NONE))
    << "removed while the dead gateway's state awaits reclaim";
  {
    auto* src = write_file("failover-src", "src");
    ASSERT_NE(nullptr, src);
    rgw_fh_rele(fs, src, RGW_FH_RELE_FLAG_NONE);
    EXPECT_EQ(-EBUSY, rgw_rename(fs, bfh, "failover", bfh, "failover-2",
				 RGW_RENAME_FLAG_NONE));
    EXPECT_EQ(-EBUSY, rgw_rename(fs, bfh, "failover-src", bfh, "failover",
				 RGW_RENAME_FLAG_NONE)) << "renamed over";
    struct stat st{};
    st.st_size = 1;
    EXPECT_EQ(-EBUSY, rgw_setattr(fs, fh, &st, RGW_SETATTR_SIZE,
				  RGW_SETATTR_FLAG_NONE));
    EXPECT_EQ(-EBUSY, rgw_truncate(fs, fh, 1, RGW_TRUNCATE_FLAG_NONE));
    rgw_open_fd t = nullptr;
    EXPECT_EQ(-EBUSY, rgw_open2(fs, fh, &t, nullptr, O_RDWR | O_TRUNC,
				RGW_OPEN_FLAG_NONE));
    EXPECT_EQ(-EBUSY, rgw_open2(fs, fh, &t, nullptr, O_RDWR | O_TRUNC,
				RGW_OPEN_FLAG_V3)) << "NFSv3's";
    rgw_open_args args{};
    args.createmode = RGW_CREATEMODE_UNCHECKED;
    args.attr_mask = RGW_SETATTR_SIZE;
    args.attrs = &st;
    EXPECT_EQ(-EBUSY, rgw_open2(fs, fh, &t, &args, O_RDWR,
				RGW_OPEN_FLAG_NONE)) << "a create's size";
    EXPECT_EQ(-EBUSY, rgw_open(fs, fh, O_RDWR | O_TRUNC, RGW_OPEN_FLAG_V3));
    EXPECT_EQ(-EBUSY, rgw_reopen2(fd, O_RDWR | O_TRUNC, RGW_OPEN_FLAG_NONE));
    EXPECT_EQ("held", published("failover"));
    /* one that does not truncate is not held off */
    ASSERT_EQ(0, rgw_open2(fs, fh, &t, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
    close_fd(t);
  }
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 0)) << "o1:  reclaimed, client-A's";
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 20)) << "o2:  still the dead's";
  EXPECT_EQ(-RGW_ERR_NO_GRACE, reclaim_as_a(fh, fd, "o3", 40))
    << "nothing of o3's";
  /* the window's end:  o2 dropped, o1 the client's still */
  EXPECT_TRUE(eventually([&] { return parent_lock(fh, fd, 20) == 0; }, 120))
    << "o2 outlived the reclaim window";
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 0)) << "o1:  reclaimed, kept";
  {
    rgw_open_fd t = nullptr;
    EXPECT_EQ(0, rgw_open2(fs, fh, &t, nullptr, O_RDWR | O_TRUNC,
			   RGW_OPEN_FLAG_NONE))
      << "a live gateway's lock holds off no truncate";
    if (t) {
      close_fd(t);
    }
  }
  rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  EXPECT_EQ("", published("failover"));
  EXPECT_EQ(0, rgw_rename(fs, bfh, "failover-src", bfh, "failover",
			  RGW_RENAME_FLAG_NONE))
    << "renamed over once the window ended";
  EXPECT_EQ(0, rgw_unlink(fs, bfh, "failover", RGW_UNLINK_FLAG_NONE))
    << "removed once the window ended";
}

/* the same of an NFSv3 client's locks:  its reclaim waits while the dead
 * gateway is listed and until its window opens, and NLM's caller sends it
 * again (-EBUSY, never a conflict, which would end it) */
TEST(FSIOGateways, AFailedOverNlmClientReclaimsHere)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("nlmfailover", "held");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup nlmfailover"));
  ASSERT_EQ("0", ask("nlm nlmfailover n1"));
  ASSERT_EQ("0", ask("nlm nlmfailover n2"));
  EXPECT_EQ("EOF", ask("crash"));
  rgw_open_fd g = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &g, nullptr, O_RDWR, RGW_OPEN_FLAG_V3));
  auto reclaim = [&] (const std::string& owner) {
    const auto o = owner_nlm(owner);
    return rgw_lock(fs, fh, g, &o, RGW_LOCK_OP_LOCK, RGW_LOCK_WRITE,
		    range_of(owner), 10, nullptr, nullptr, RGW_LOCK_RECLAIM);
  };
  EXPECT_EQ(-EBUSY, reclaim("n1")) << "the dead still listed";
  int r = -EBUSY;
  EXPECT_TRUE(eventually([&] {
    r = reclaim("n1");
    return r != -EBUSY;
  }, 180)) << "the reclaim never left -EBUSY";
  ASSERT_EQ(0, r) << "the reclaim in the open window";
  EXPECT_EQ(0, reclaim("n1")) << "sent again, its reply lost";
  EXPECT_EQ(-RGW_ERR_NO_GRACE, reclaim("n3")) << "nothing of n3's";
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 60)) << "n1:  reclaimed";
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 80)) << "n2:  still the dead's";
  EXPECT_TRUE(eventually([&] { return parent_lock(fh, fd, 80) == 0; }, 120))
    << "n2 outlived the reclaim window";
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 60)) << "n1:  reclaimed, kept";
  close_fd(fd);
  EXPECT_EQ(0, rgw_close(fs, fh, RGW_CLOSE_FLAG_NONE));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §9 (R6, DECISIONS 2026-12-12):  a handle this gateway never looked up,
 * of a file the second gateway held a lock on when it died, is not found
 * while the dead gateway is still listed, then is found once it is
 * presumed dead (its window pending, then open), and reclaimed through */
TEST(FSIOGateways, AFailedOverHandleIsFound)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  ASSERT_EQ("0", ask("create unseen"));
  ASSERT_EQ("0", ask("openw unseen"));
  ASSERT_EQ("0", ask("lock unseen o1 1"));
  rgw_fh_hk hk{};
  {
    std::istringstream in(ask("fhk unseen"));
    in >> hk.bucket >> hk.object;
  }
  ASSERT_NE(0u, hk.object);
  EXPECT_EQ("EOF", ask("crash"));
  rgw_file_handle* fh = nullptr;
  EXPECT_NE(0, rgw_lookup_handle(fs, &hk, &fh, RGW_LOOKUP_FLAG_NONE))
    << "found while the dead gateway is still listed";
  EXPECT_TRUE(eventually([&] {
    return rgw_lookup_handle(fs, &hk, &fh, RGW_LOOKUP_FLAG_NONE) == 0;
  }, 120)) << "never found among the dead gateway's heads";
  ASSERT_NE(nullptr, fh);
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  int r = -EBUSY;
  EXPECT_TRUE(eventually([&] {
    r = reclaim_as_a(fh, fd, "o1", 0);
    return r != -EBUSY;
  }, 180)) << "the reclaim never left -EBUSY";
  EXPECT_EQ(0, r) << "the reclaim through the found handle";
  rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §9 (R6, DECISIONS 2026-12-12 (B′)):  the second gateway dies with
 * client-A's open-owner "oo" holding a plain open (no deny, no lock).  Its
 * open reclaim here:  -EBUSY while the dead gateway is listed, then made;
 * an open-owner with no open recorded there, NO_GRACE */
TEST(FSIOGateways, AFailedOverOpenIsReclaimed)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("opened", "open");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup opened"));
  ASSERT_EQ("0", ask("openo opened 1"));
  EXPECT_EQ("EOF", ask("crash"));
  rgw_open_fd fd = nullptr;
  EXPECT_EQ(-EBUSY, reclaim_open_as_a(fh, "oo", &fd))
    << "the dead still listed";
  int r = -EBUSY;
  EXPECT_TRUE(eventually([&] {
    r = reclaim_open_as_a(fh, "oo", &fd);
    return r != -EBUSY;
  }, 180)) << "the open reclaim never left -EBUSY";
  ASSERT_EQ(0, r) << "the recorded open reclaimed";
  rgw_open_fd zfd = nullptr;
  EXPECT_EQ(-RGW_ERR_NO_GRACE, reclaim_open_as_a(fh, "zz", &zfd))
    << "an open-owner with nothing recorded";
  close_fd(fd);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §9 (R6, DECISIONS 2026-12-12):  the second gateway dies with client-A
 * holding a write delegation.  It is held:  another open here returns
 * -EAGAIN, before and during the reclaim window.  Client-A's open reclaim
 * passes its own delegation, and its delegation grant moves it here */
TEST(FSIOGateways, TheOthersDelegationIsHeld)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("delegated", "deleg");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup delegated"));
  ASSERT_EQ("0", ask("openo delegated 1"));
  ASSERT_EQ("0", ask("deleg delegated 1"));
  EXPECT_EQ("EOF", ask("crash"));
  rgw_open_fd other = nullptr;
  EXPECT_EQ(-EAGAIN, rgw_open2(fs, fh, &other, nullptr, O_RDWR,
			       RGW_OPEN_FLAG_NONE))
    << "an open beside the dead gateway's write delegation";
  rgw_open_fd fd = nullptr;
  int r = -EBUSY;
  EXPECT_TRUE(eventually([&] {
    r = reclaim_open_as_a(fh, "oo", &fd);
    return r != -EBUSY;
  }, 180)) << "the open reclaim never left -EBUSY";
  ASSERT_EQ(0, r) << "client-A's open, past its own delegation";
  const auto c = owner_a(RGW_STATE_OWNER_NFS4_CLIENT, {}, 9);
  EXPECT_EQ(0, rgw_deleg(fs, fh, fd, &c, RGW_DELEG_WRITE,
			 RGW_DELEG_FLAG_NONE)) << "its delegation, moved here";
  EXPECT_EQ(0, rgw_deleg(fs, fh, fd, &c, RGW_DELEG_NONE,
			 RGW_DELEG_FLAG_NONE));
  close_fd(fd);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* §9, DECISIONS 2026-12-28 (C1):  client-A has closed the file and keeps its
 * write delegation as the second gateway dies, some of its writes sent and some
 * not.  It reclaims an open by the delegation, a second open-owner's too, and
 * writes the rest:  nothing it wrote is lost.  The delegation returned, there
 * is nothing left to reclaim by */
TEST(FSIOGateways, AClosedFilesDelegationReclaimsItsOpens)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("closed-deleg", "before");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup closed-deleg"));
  ASSERT_EQ("0", ask("openo closed-deleg 1"));
  ASSERT_EQ("0", ask("delegown closed-deleg 1"));
  ASSERT_EQ("0", ask("closeo closed-deleg"));
  ASSERT_EQ("0 4", ask("writeg closed-deleg SENT"));
  EXPECT_EQ("EOF", ask("crash"));
  rgw_open_fd fd = nullptr;
  int r = -EBUSY;
  EXPECT_TRUE(eventually([&] {
    r = reclaim_open_as_a(fh, "oo", &fd);
    return r != -EBUSY && r != -EAGAIN;
  }, 180)) << "the open reclaim never answered";
  ASSERT_EQ(0, r) << "an open its delegation proves";
  const auto c = owner_a(RGW_STATE_OWNER_NFS4_CLIENT, {}, 9);
  EXPECT_EQ(0, rgw_deleg(fs, fh, fd, &c, RGW_DELEG_WRITE,
			 RGW_DELEG_FLAG_NONE)) << "the delegation, moved here";
  rgw_open_fd zfd = nullptr;
  EXPECT_EQ(0, reclaim_open_as_a(fh, "zz", &zfd))
    << "its other open-owner's, the delegation here";
  if (zfd) {
    close_fd(zfd);
  }
  char kept[] = "kept";
  struct iovec iov{kept, 4};
  uint64_t n = 0;
  EXPECT_EQ(0, rgw_writev(fd, &iov, 1, 4, &n, RGW_WRITE_FLAG_NONE));
  EXPECT_EQ(0, rgw_deleg(fs, fh, fd, &c, RGW_DELEG_NONE,
			 RGW_DELEG_FLAG_NONE));
  zfd = nullptr;
  EXPECT_EQ(-RGW_ERR_NO_GRACE, reclaim_open_as_a(fh, "yy", &zfd))
    << "nothing to reclaim by";
  close_fd(fd);
  EXPECT_EQ("SENTkept", published("closed-deleg"));
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(FSIOGateways, TheOthersLocksEndWithItsWindow)
{
  (void)ask("crash");			// a fresh second gateway
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("windowed", "locked");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup windowed"));
  ASSERT_EQ("0", ask("openw windowed"));
  ASSERT_EQ("0", ask("lock windowed o1 7"));
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 0)) << "the other's lock, held";
  EXPECT_EQ("EOF", ask("crash"));
  /* its watches lapse, its grace, the window opened, its length */
  EXPECT_TRUE(eventually([&] { return parent_lock(fh, fd, 0) == 0; }, 180))
    << "the dead gateway's lock not dropped at its window's end";
  rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
  rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
  rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* R6 (DECISIONS 2026-12-13):  this gateway's expirer held, the second
 * gateway starts, locks, dies, and its watches lapse:  no pass ever lists
 * it, so no pass sees the live set change.  Its key in fsio.incarnations
 * has the next pass presume it dead, and its window's end drops its lock */
TEST(FSIOGateways, ADeathNoPassListedIsFound)
{
  (void)ask("crash");			// a fresh second gateway
  /* hold "1" or "0", or nothing:  the expirer's passes and the listing */
  auto expirer = [](const char* hold) {
    std::map<std::string, std::string> params, out;
    if (hold) {
      params["hold"] = hold;
    }
    (void)rgw::g_rgwlib->get_driver()->driver_hint(
      rgw::g_rgwlib, "fsio-expirer", params, &out);
    return out;
  };
  auto passes = [&] { return std::stoull(expirer(nullptr)["passes"]); };
  /* the earlier second gateways' watches lapsed:  this one listed alone;
   * a pass that lists it alone, then the passes held */
  ASSERT_TRUE(eventually([&] { return expirer(nullptr)["listed"] == "1"; },
			 120)) << "an earlier second gateway still listed";
  const auto before = passes();
  ASSERT_TRUE(eventually([&] { return passes() > before; }, 30));
  (void)expirer("1");
  ASSERT_TRUE(restart_child());
  rgw_file_handle* fh = write_file("unlisted", "locked");
  ASSERT_NE(nullptr, fh);
  ASSERT_EQ("0", ask("lookup unlisted"));
  ASSERT_EQ("0", ask("openw unlisted"));
  ASSERT_EQ("0", ask("lock unlisted o1 8"));
  rgw_open_fd fd = nullptr;
  ASSERT_EQ(0, rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EAGAIN, parent_lock(fh, fd, 0)) << "the other's lock, held";
  EXPECT_EQ("EOF", ask("crash"));
  EXPECT_TRUE(eventually([&] { return expirer(nullptr)["listed"] == "1"; },
			 120)) << "the dead gateway's watches never lapsed";
  const auto held = passes();
  (void)expirer("0");
  /* the next pass's listing is the one the last pass took */
  EXPECT_TRUE(eventually([&] { return parent_lock(fh, fd, 0) == 0; }, 180))
    << "the lock of a gateway no pass listed was never dropped";
  EXPECT_GT(passes(), held);
  close_fd(fd);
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
  argv0 = argv[0];
  /* a restarted second gateway:  its bucket, its pipes fds 3 and 4 */
  if (argc > 2 && std::string_view(argv[1]) == "--fsio-gateways-restarted") {
    bucket = argv[2];
    if (const char* d = getenv("FSIO_GATEWAYS_DELIVERY");
	d && std::string_view(d) == "reliable") {
      margs.fsio_delivery = RGW_FSIO_DELIVERY_RELIABLE;
    }
    auto args = librgw_args(argv[0]);
    const std::string node = child_node();
    args.push_back(node.c_str());
    for (int i = 3; i < argc; ++i) {
      args.push_back(argv[i]);
    }
    if (librgw_create(&h, int(args.size()), const_cast<char**>(args.data()))
	< 0) {
      return 2;
    }
    Child c;
    const int r = c.serve(3, 4);
    librgw_shutdown(h);
    return r < 0 ? 2 : 0;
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
    passed.push_back(argv[i]);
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
    const std::string node = child_node();
    args.push_back(node.c_str());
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
      if (to_child) {
	fputs("quit\n", to_child);
	fflush(to_child);
      }
      rgw_fh_rele(fs, bfh, RGW_FH_RELE_FLAG_NONE);
    }
    rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
  }
  int status = 0;
  waitpid(child, &status, 0);
  if (restarted) {
    waitpid(restarted, &status, 0);
  }
  librgw_shutdown(h);
  return rc;
}
