// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The live checker's stage 2 (inflight/fsio-live-checker.md):  random walks
 * across two gateway processes on one RADOS vstart -- mount A in this
 * process, mount B in a child it forks and drives over pipes -- checked by
 * the content oracle (fsio_content_oracle.h) with A and B as two handles.
 * What crosses gateways:  NFS changes only (open, write, close, a size set,
 * a mode set);  observed, each gateway's GETATTR size and mode, each open's
 * read, its overwrite access check's identity (stage 4, §4.6), and S3
 * GET.  Both gateways keep cached attributes for an hour, so
 * one sees the other's changes only by FSIO's invalidations (design §4.4,
 * §4.6).  Single-gateway detail -- times, xattrs, S3 HEAD -- is stage 1's
 * (fsio_live.cc).
 *
 * FSIO_LIVE2_MODE=reliable, the default:  reliable mounts (rgw_mount3);
 * every call returns once the other gateway applied it, so everything is
 * checked after every step.
 * FSIO_LIVE2_MODE=relaxed:  relaxed mounts and a wide coalescing window;
 * the walk syncs at random -- each gateway's barrier, after which all it
 * sent is applied -- and checks the gateways' views only there, S3 GET
 * after every step.  Freshness between syncs is timing, not checked.  The
 * run fails unless the notifiers coalesced:  a batch of more than one
 * change, and a change replaced by a later one for the same object --
 * else the walks proved nothing of batching (a send path serialized).
 *
 * Environment:  FSIO_LIVE2_MODE, FSIO_LIVE2_WALKS (20), FSIO_LIVE2_SEED
 * (1), FSIO_LIVE2_KEYS (2), FSIO_LIVE2_STEPS (20-40), FSIO_LIVE2_PREFIX (a
 * vector, replayed as one walk), FSIO_LIVE2_LOG (a path prefix:  each
 * gateway's librgw log at debug_rgw 10, <prefix>.A.log and <prefix>.B.log),
 * FSIO_LIVE2_UID (testid) with
 * AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY.  Its summary line is
 * "<n> of <n> walks as expected" (fsio_validate.rs), a violation's steps
 * after it, a vector. */

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "include/rados/librgw.h"
#include "include/rados/rgw_file.h"
#include "common/dout.h"
#include "global/global_context.h"
#include "rgw_lib.h"
#include "rgw_sal.h"

#include "fsio_content_oracle.h"

#define dout_subsys ceph_subsys_rgw

namespace co = fsio::oracle::content;

namespace {

int env_int(const char* name, int dflt)
{
  const char* v = getenv(name);
  return v ? atoi(v) : dflt;
}

std::string env_str(const char* name, const char* dflt)
{
  const char* v = getenv(name);
  return v ? v : dflt;
}

constexpr size_t READ_MAX = 256;	// a walk's files stay well under it
const char* mount_name(int m) { return m == 0 ? "A" : "B"; }
/* the oracle's handles:  a gateway's, whichever of its clients */
co::HandleId handle_of(int m) { return co::HandleId(m + 1); }

std::string hex(const std::string& s)
{
  std::string out;
  for (unsigned char c : s) {
    out += fmt::format("{:02x}", c);
  }
  return out.empty() ? "-" : out;
}

std::string unhex(const std::string& h)
{
  std::string out;
  for (size_t i = 0; h != "-" && i + 1 < h.size(); i += 2) {
    out.push_back(char(std::stoi(h.substr(i, 2), nullptr, 16)));
  }
  return out;
}

/* --- one gateway's calls:  here, or over the pipes to the child --- */

struct Ops {
  virtual ~Ops() = default;
  /* a walk's keys looked up;  its handles and opens released */
  virtual int begin(const std::string& tag, int keys) = 0;
  virtual void end() = 0;
  virtual int open(int k, int o, bool writer) = 0;
  virtual int write(int k, int o, uint64_t off, const std::string& b) = 0;
  virtual int close(int k, int o) = 0;
  virtual int setsize(int k, uint64_t size) = 0;
  virtual int chmod(int k, uint32_t mode) = 0;
  virtual int getattr(int k, uint64_t* size, uint32_t* mode) = 0;
  virtual int read(int k, int o, std::string* out) = 0;
  /* §4.6, stage 4:  rgw_get_overwrite_identity() on its handle */
  virtual int overwrite(int k, rgw_overwrite_identity* id) = 0;
  /* §4.4:  its stream flushed and applied by the other gateway */
  virtual int barrier() = 0;
  virtual int counters(uint64_t* batched, uint64_t* replaced) = 0;
};

class Local : public Ops {
  rgw_fs* fs;
  rgw_file_handle* bucket;
  const DoutPrefix dp{g_ceph_context, dout_subsys, "fsio live2: "};
  std::vector<rgw_file_handle*> fhs;
  std::map<std::pair<int, int>, rgw_open_fd> fds;
public:
  Local(rgw_fs* fs, rgw_file_handle* bucket) : fs(fs), bucket(bucket) {}
  ~Local() override { end(); }

  int begin(const std::string& tag, int keys) override {
    end();
    for (int k = 0; k < keys; ++k) {
      rgw_file_handle* fh = nullptr;
      const auto name = fmt::format("{}k{}", tag, k);
      if (int r = rgw_lookup(fs, bucket, name.c_str(), &fh, nullptr, 0,
			     RGW_LOOKUP_FLAG_NONE); r < 0) {
	return r;
      }
      fhs.push_back(fh);
    }
    return 0;
  }
  void end() override {
    for (auto& [ko, fd] : fds) {
      rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
      rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
    }
    fds.clear();
    for (auto* fh : fhs) {
      rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
    }
    fhs.clear();
  }
  int open(int k, int o, bool writer) override {
    rgw_open_fd fd = nullptr;
    int r = rgw_open2(fs, fhs.at(k), &fd, nullptr, writer ? O_RDWR : O_RDONLY,
		      RGW_OPEN_FLAG_NONE);
    if (r == 0) {
      fds[{k, o}] = fd;
    }
    return r;
  }
  int write(int k, int o, uint64_t off, const std::string& b) override {
    struct iovec iov{const_cast<char*>(b.data()), b.size()};
    uint64_t n = 0;
    int r = rgw_writev(fds.at({k, o}), &iov, 1, off, &n, RGW_WRITE_FLAG_NONE);
    return r == 0 && n != b.size() ? -EIO : r;
  }
  int close(int k, int o) override {
    auto fd = fds.at({k, o});
    fds.erase({k, o});
    int r = rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
    rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
    return r;
  }
  int setsize(int k, uint64_t size) override {
    struct stat st{};
    st.st_size = size;
    return rgw_setattr(fs, fhs.at(k), &st, RGW_SETATTR_SIZE,
		       RGW_SETATTR_FLAG_NONE);
  }
  int chmod(int k, uint32_t mode) override {
    struct stat st{};
    st.st_mode = mode;
    return rgw_setattr(fs, fhs.at(k), &st, RGW_SETATTR_MODE,
		       RGW_SETATTR_FLAG_NONE);
  }
  int getattr(int k, uint64_t* size, uint32_t* mode) override {
    struct stat st{};
    int r = rgw_getattr(fs, fhs.at(k), &st, RGW_GETATTR_FLAG_NONE);
    *size = st.st_size;
    *mode = st.st_mode & 07777;
    return r;
  }
  int read(int k, int o, std::string* out) override {
    std::string buf(READ_MAX, '\0');
    struct iovec iov{buf.data(), buf.size()};
    uint64_t n = 0;
    int r = rgw_readv(fds.at({k, o}), &iov, 1, 0, &n, RGW_READ_FLAG_NONE);
    buf.resize(n);
    *out = std::move(buf);
    return r;
  }
  int overwrite(int k, rgw_overwrite_identity* id) override {
    return rgw_get_overwrite_identity(fs, fhs.at(k), id,
				      RGW_OVERWRITE_FLAG_NONE);
  }
  int barrier() override {
    return rgw::g_rgwlib->get_driver()->fsio_barrier(&dp);
  }
  int counters(uint64_t* batched, uint64_t* replaced) override {
    std::map<std::string, std::string> out;
    if (int r = rgw::g_rgwlib->get_driver()->driver_hint(
	  &dp, "fsio-presence", {}, &out); r < 0) {
      return r;
    }
    *batched = std::stoull(out["batched"]);
    *replaced = std::stoull(out["replaced"]);
    return 0;
  }

  /* the child's side of Remote:  one command, its one-line answer */
  std::string serve(const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    int k = 0, o = 0;
    if (cmd == "begin") {
      std::string tag;
      int keys = 0;
      in >> tag >> keys;
      return std::to_string(begin(tag, keys));
    }
    if (cmd == "end") {
      end();
      return "0";
    }
    if (cmd == "open") {
      std::string rw;
      in >> k >> o >> rw;
      return std::to_string(open(k, o, rw == "w"));
    }
    if (cmd == "write") {
      uint64_t off = 0;
      std::string b;
      in >> k >> o >> off >> b;
      return std::to_string(write(k, o, off, unhex(b)));
    }
    if (cmd == "close") {
      in >> k >> o;
      return std::to_string(close(k, o));
    }
    if (cmd == "setsize") {
      uint64_t size = 0;
      in >> k >> size;
      return std::to_string(setsize(k, size));
    }
    if (cmd == "chmod") {
      uint32_t mode = 0;
      in >> k >> mode;
      return std::to_string(chmod(k, mode));
    }
    if (cmd == "getattr") {
      in >> k;
      uint64_t size = 0;
      uint32_t mode = 0;
      int r = getattr(k, &size, &mode);
      return fmt::format("{} {} {}", r, size, mode);
    }
    if (cmd == "read") {
      in >> k >> o;
      std::string data;
      int r = read(k, o, &data);
      return fmt::format("{} {}", r, hex(data));
    }
    if (cmd == "overwrite") {
      in >> k;
      rgw_overwrite_identity id{};
      int r = overwrite(k, &id);
      return fmt::format("{} {} {} {} {}", r, id.mask, id.uid, id.gid,
			 id.mode);
    }
    if (cmd == "barrier") {
      return std::to_string(barrier());
    }
    if (cmd == "counters") {
      uint64_t b = 0, rp = 0;
      int r = counters(&b, &rp);
      return fmt::format("{} {} {}", r, b, rp);
    }
    return "-22";
  }
};

class Remote : public Ops {
  FILE* to;
  FILE* from;
  std::string ask(const std::string& cmd) {
    fputs((cmd + "\n").c_str(), to);
    fflush(to);
    char line[2 * READ_MAX + 64];
    if (!fgets(line, sizeof(line), from)) {
      return "-5";			// the child is gone:  EIO
    }
    std::string l(line);
    l.erase(l.find_last_not_of("\n") + 1);
    return l;
  }
  int rc(const std::string& cmd) { return std::stoi(ask(cmd)); }
public:
  Remote(FILE* to, FILE* from) : to(to), from(from) {}
  int begin(const std::string& tag, int keys) override {
    return rc(fmt::format("begin {} {}", tag, keys));
  }
  void end() override { ask("end"); }
  int open(int k, int o, bool writer) override {
    return rc(fmt::format("open {} {} {}", k, o, writer ? "w" : "r"));
  }
  int write(int k, int o, uint64_t off, const std::string& b) override {
    return rc(fmt::format("write {} {} {} {}", k, o, off, hex(b)));
  }
  int close(int k, int o) override {
    return rc(fmt::format("close {} {}", k, o));
  }
  int setsize(int k, uint64_t size) override {
    return rc(fmt::format("setsize {} {}", k, size));
  }
  int chmod(int k, uint32_t mode) override {
    return rc(fmt::format("chmod {} {}", k, mode));
  }
  int getattr(int k, uint64_t* size, uint32_t* mode) override {
    std::istringstream in(ask(fmt::format("getattr {}", k)));
    int r = -5;
    in >> r >> *size >> *mode;
    return r;
  }
  int read(int k, int o, std::string* out) override {
    std::istringstream in(ask(fmt::format("read {} {}", k, o)));
    int r = -5;
    std::string h;
    in >> r >> h;
    *out = unhex(h);
    return r;
  }
  int overwrite(int k, rgw_overwrite_identity* id) override {
    std::istringstream in(ask(fmt::format("overwrite {}", k)));
    int r = -5;
    in >> r >> id->mask >> id->uid >> id->gid >> id->mode;
    return r;
  }
  int barrier() override { return rc("barrier"); }
  int counters(uint64_t* batched, uint64_t* replaced) override {
    std::istringstream in(ask("counters"));
    int r = -5;
    in >> r >> *batched >> *replaced;
    return r;
  }
};

/* --- a walk --- */

/* one step, as a vector line */
struct Step {
  std::string op;			// open write close setsize chmod
  int m = 0, k = 0, o = 0;
  bool writer = false;
  uint64_t off = 0, size = 0;
  uint32_t mode = 0;
  std::string bytes;

  std::string str() const {
    if (op == "open") {
      return fmt::format("open {} {} {} {}", mount_name(m), k, o,
			 writer ? "w" : "r");
    }
    if (op == "write") {
      return fmt::format("write {} {} {} {} {}", mount_name(m), k, o, off,
			 bytes);
    }
    if (op == "close") {
      return fmt::format("close {} {} {}", mount_name(m), k, o);
    }
    if (op == "setsize") {
      return fmt::format("setsize {} {} {}", mount_name(m), k, size);
    }
    if (op == "chmod") {
      return fmt::format("chmod {} {} 0{:o}", mount_name(m), k, mode);
    }
    return op;				// sync
  }

  static std::optional<Step> parse(const std::string& line) {
    std::istringstream in(line);
    Step s;
    in >> s.op;
    if (s.op == "sync") {
      return s;
    }
    std::string w;
    if (!(in >> w) || (w != "A" && w != "B")) {
      return std::nullopt;
    }
    s.m = w == "A" ? 0 : 1;
    if (s.op == "open") {
      std::string rw;
      if (!(in >> s.k >> s.o >> rw)) {
	return std::nullopt;
      }
      s.writer = rw == "w";
      return s;
    }
    if (s.op == "write") {
      return (in >> s.k >> s.o >> s.off >> s.bytes) ? std::optional(s)
						     : std::nullopt;
    }
    if (s.op == "close") {
      return (in >> s.k >> s.o) ? std::optional(s) : std::nullopt;
    }
    if (s.op == "setsize") {
      return (in >> s.k >> s.size) ? std::optional(s) : std::nullopt;
    }
    if (s.op == "chmod") {
      std::string m;
      if (!(in >> s.k >> m)) {
	return std::nullopt;
      }
      s.mode = std::stoul(m, nullptr, 8);
      return s;
    }
    return std::nullopt;
  }
};

struct Violation { std::string what; };

struct Walk {
  Ops* gw[2];
  bool reliable;
  int keys;
  std::string bucket;
  std::vector<std::string> names;
  std::vector<co::State> st;		// the content oracle, per key
  std::vector<std::optional<uint32_t>> mode;	// the last mode set, per key
  /* §4.6, stage 4, per key:  each shadow's parent size, the published
   * content's when it was built;  and the current overwrite, the
   * session's first call below it, with the mode then shown (no chmod
   * yet:  the S3 object has no key, the handle's default, RGW_RWMODE) */
  std::vector<std::map<co::ShadowId, uint64_t>> parent;
  struct Over {
    co::ShadowId sid;
    uint32_t mode;
  };
  std::vector<std::optional<Over>> over;
  std::map<std::pair<int, int>, std::map<int, bool>> opens;  // (m, k) -> open -> writer
  int next_open = 1;
  uint64_t steps = 0;
  std::vector<std::string> trace;
  const DoutPrefix dp{g_ceph_context, dout_subsys, "fsio live2: "};

  [[noreturn]] void fail(const std::string& what) { throw Violation{what}; }

  std::unique_ptr<rgw::sal::Bucket> sal_bucket() {
    std::unique_ptr<rgw::sal::Bucket> b;
    if (rgw::g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(std::string(), bucket), &b, null_yield) < 0) {
      return nullptr;
    }
    return b;
  }

  /* the walk's seed content, through the SAL as S3 writes it */
  int s3_put(const std::string& name, const std::string& data) {
    auto* driver = rgw::g_rgwlib->get_driver();
    auto b = sal_bucket();
    if (!b) {
      return -EIO;
    }
    auto obj = b->get_object(rgw_obj_key(name));
    ACLOwner owner;
    owner.id = b->get_owner();
    auto w = driver->get_atomic_writer(&dp, null_yield, obj.get(), owner,
				       nullptr, 0,
				       gen_rand_alphanumeric(g_ceph_context, 16));
    if (int r = w->prepare(null_yield); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    bl.append(data);
    if (int r = w->process(std::move(bl), 0); r < 0) {
      return r;
    }
    if (int r = w->process({}, data.size()); r < 0) {
      return r;
    }
    ceph::real_time mtime;
    rgw::sal::Attrs attrs;
    req_context rctx{&dp, null_yield, nullptr};
    return w->complete(data.size(), "", &mtime, ceph::real_time(), attrs,
		       std::nullopt, ceph::real_time(), nullptr, nullptr,
		       nullptr, nullptr, nullptr, rctx, 0);
  }

  int s3_get(const std::string& name, std::string* data) {
    auto b = sal_bucket();
    if (!b) {
      return -EIO;
    }
    auto obj = b->get_object(rgw_obj_key(name));
    auto rop = obj->get_read_op();
    if (int r = rop->prepare(null_yield, &dp); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    const int64_t size = obj->get_size();
    for (int64_t ofs = 0; ofs < size; ) {
      ceph::buffer::list part;
      int r = rop->read(ofs, size - 1, part, null_yield, &dp);
      if (r <= 0) {
	return r < 0 ? r : -EIO;
      }
      ofs += r;
      bl.claim_append(part);
    }
    *data = bl.to_str();
    return 0;
  }

  int start(const std::string& tag) {
    for (int k = 0; k < keys; ++k) {
      names.push_back(fmt::format("{}k{}", tag, k));
      const std::string seed = fmt::format("seed{}", k);
      if (int r = s3_put(names[k], seed); r < 0) {
	std::cerr << "the walk's initial PUT:  " << r << "\n";
	return r;
      }
      st.emplace_back();
      co::apply(st.back(), co::S3Put{seed});
      mode.emplace_back();
      parent.emplace_back();
      over.emplace_back();
    }
    for (auto* g : gw) {
      if (int r = g->begin(tag, keys); r < 0) {
	std::cerr << "a gateway's lookups:  " << r << "\n";
	return r;
      }
    }
    return 0;
  }

  void end() {
    for (auto* g : gw) {
      g->end();
    }
  }

  void expect_rc(const Step& s, int got, int want) {
    if (got != want) {
      fail(fmt::format("{}:  returned {}, the oracle expects {}", s.str(), got,
		       want));
    }
  }

  /* §3.9 step 2, A.3:  an attribute change against a stale view returns
   * EAGAIN, the view refreshed, and the client resends;  relaxed, a view
   * may be stale until the other gateway's changes arrive.  Reliable,
   * every view is fresh:  EAGAIN is the call's answer */
  template <typename F>
  int resent(const Step& s, F&& call) {
    int r = call();
    for (int t = 0; r == -EAGAIN && !reliable && t < 5; ++t) {
      r = call();
    }
    return r;
  }

  /* §4.6, stage 4:  after a step on key k, the shadows it built record
   * their parent size;  a write or size set below the parent size of the
   * current shadow it went to begins that session's overwrite, once */
  void follow_overwrite(const Step& s, const co::State& before) {
    const int k = s.k;
    const uint64_t published = co::s3_get(before).value_or("").size();
    for (const auto& [id, sh] : st[k].shadows) {
      if (!before.shadows.contains(id)) {
	parent[k][id] = published;
      }
    }
    if (s.op != "write" && s.op != "setsize") {
      return;
    }
    /* the session it went to:  its handle's;  a size set with no write
     * open joins the current session, truncates it and leaves (one it
     * built itself published at once, ended) */
    std::optional<co::ShadowId> to;
    if (auto hh = st[k].handles.find(handle_of(s.m));
	hh != st[k].handles.end() && hh->second.writing) {
      to = hh->second.writing;
    } else if (s.op == "setsize") {
      to = st[k].cur;
    }
    if (!to || st[k].cur != to) {
      return;
    }
    if (auto sh = st[k].shadows.find(*to);
	sh == st[k].shadows.end() || sh->second.ended) {
      return;
    }
    const auto sid = *to;
    auto p = parent[k].find(sid);
    const uint64_t at = s.op == "write" ? s.off : s.size;
    if (p == parent[k].end() || at >= p->second ||
	(over[k] && over[k]->sid == sid)) {
      return;
    }
    over[k] = Over{sid, mode[k].value_or(0666)};	// RGW_RWMODE
  }

  void run(const Step& s, bool sync) {
    trace.push_back(s.str());
    ++steps;
    const auto h = handle_of(s.m);
    Ops& g = *gw[s.m];
    if (s.op == "sync") {
      expect_rc(s, gw[0]->barrier(), 0);
      expect_rc(s, gw[1]->barrier(), 0);
      observe();
      return;
    }
    const co::State before = st[s.k];
    if (s.op == "open") {
      expect_rc(s, g.open(s.k, s.o, s.writer), 0);
      if (!co::apply(st[s.k], co::Open{h, co::OpenId(s.o), s.writer})) {
	fail(fmt::format("{}:  the oracle cannot open it", s.str()));
      }
      opens[{s.m, s.k}][s.o] = s.writer;
    } else if (s.op == "write") {
      expect_rc(s, g.write(s.k, s.o, s.off, s.bytes), 0);
      co::apply(st[s.k], co::Write{h, s.off, s.bytes});
    } else if (s.op == "close") {
      expect_rc(s, g.close(s.k, s.o), 0);
      opens[{s.m, s.k}].erase(s.o);
      co::apply(st[s.k], co::Close{h, co::OpenId(s.o)});
    } else if (s.op == "setsize") {
      expect_rc(s, resent(s, [&] { return g.setsize(s.k, s.size); }), 0);
      co::apply(st[s.k], co::Truncate{h, s.size});
    } else if (s.op == "chmod") {
      expect_rc(s, resent(s, [&] { return g.chmod(s.k, s.mode); }), 0);
      mode[s.k] = s.mode;
    }
    follow_overwrite(s, before);
    if (reliable || sync) {
      if (!reliable) {
	trace.push_back("sync");
	expect_rc(s, gw[0]->barrier(), 0);
	expect_rc(s, gw[1]->barrier(), 0);
      }
      observe();
    } else {
      check_s3();
    }
  }

  /* S3 GET:  the published content, exactly;  a publish returns once it
   * is the object */
  void check_s3() {
    for (int k = 0; k < keys; ++k) {
      std::string got;
      const int g = s3_get(names[k], &got);
      const auto want = co::s3_get(st[k]);
      if (want && (g != 0 || got != *want)) {
	fail(fmt::format("S3 GET key {}:  returned {} {:?}, the oracle "
			 "expects {:?}", k, g, got, *want));
      }
    }
  }

  /* §4.6, stage 4:  gateway m's overwrite access check identity, after
   * its GETATTR:  the current overwrite's, as the object showed when it
   * began, unless m writes that session (its clients read it) */
  void check_overwrite(int m, int k, const std::string& who) {
    std::optional<uint32_t> want;
    if (over[k] && st[k].cur == over[k]->sid) {
      auto sh = st[k].shadows.find(over[k]->sid);
      auto hh = st[k].handles.find(handle_of(m));
      const bool writes = hh != st[k].handles.end() &&
	hh->second.writing == over[k]->sid;
      if (sh != st[k].shadows.end() && !sh->second.ended && !writes) {
	want = over[k]->mode;
      }
    }
    rgw_overwrite_identity id{};
    const int r = gw[m]->overwrite(k, &id);
    if (r < 0) {
      fail(fmt::format("{}:  rgw_get_overwrite_identity returned {}", who, r));
    }
    if (!want) {
      if (r != 0) {
	fail(fmt::format("{}:  an overwrite identity (mode 0{:o}), the oracle "
			 "has no current overwrite this gateway does not "
			 "write", who, id.mode & 07777));
      }
      return;
    }
    const uint32_t all = RGW_OVERWRITE_UID | RGW_OVERWRITE_GID |
      RGW_OVERWRITE_MODE;
    if (r != 1 || id.mask != all || id.uid != 0 || id.gid != 0 ||
	(id.mode & 07777) != *want) {
      fail(fmt::format("{}:  overwrite identity {} mask {:x} {}:{} 0{:o}, the "
		       "oracle expects 0:0 0{:o} (shadow {})", who, r, id.mask,
		       id.uid, id.gid, id.mode & 07777, *want,
		       over[k]->sid));
    }
  }

  /* every gateway's view, after the other's changes reached it:  its
   * GETATTR's size and mode, its opens' reads */
  void observe() {
    for (int k = 0; k < keys; ++k) {
      for (int m = 0; m < 2; ++m) {
	const auto h = handle_of(m);
	uint64_t size = 0;
	uint32_t md = 0;
	const int r = gw[m]->getattr(k, &size, &md);
	/* the gateway learned of every change by its invalidation, a
	 * session's from its first write (§4.4), and its GETATTR re-read
	 * the head:  its readers follow at their next READ, its write open
	 * not written at this GETATTR (§4.7 rules 6, 7) */
	co::apply(st[k], co::Getattr{h, true});
	const auto want = co::getattr(st[k], h);
	const std::string who = fmt::format("{} key {}", mount_name(m), k);
	if (!want || r < 0 || !want->has(size)) {
	  fail(fmt::format("{}:  GETATTR returned {} size {}, the oracle "
			   "expects {}", who, r, size,
			   want ? fmt::format("{}..{}", want->lo, want->hi)
				: "no such key"));
	}
	if (mode[k] && md != *mode[k]) {
	  fail(fmt::format("{}:  GETATTR mode 0{:o}, the oracle expects 0{:o}",
			   who, md, *mode[k]));
	}
	check_overwrite(m, k, who);
	for (const auto& [o, writer] : opens[{m, k}]) {
	  std::string got;
	  if (int rr = gw[m]->read(k, o, &got); rr < 0) {
	    fail(fmt::format("{} open {}:  read returned {}", who, o, rr));
	  }
	  const auto w = co::read(st[k], h, co::OpenId(o));
	  if (!w || !co::admits(*w, got)) {
	    fail(fmt::format("{} open {}:  read {:?}:  {}", who, o, got,
			     w ? co::explain(*w, got) : "no such open"));
	  }
	}
      }
    }
    check_s3();
  }

  Step choose(std::mt19937_64& rng) {
    auto coin = [&](double p) { return std::bernoulli_distribution(p)(rng); };
    auto pick = [&](int n) {
      return std::uniform_int_distribution<int>(0, n - 1)(rng);
    };
    std::vector<std::pair<double, Step>> c;
    for (int k = 0; k < keys; ++k) {
      const uint64_t size = co::s3_get(st[k]).value_or("").size();
      for (int m = 0; m < 2; ++m) {
	const auto& os = opens[{m, k}];
	Step s;
	s.m = m;
	s.k = k;
	if (os.size() < 2) {
	  Step o = s;
	  o.op = "open";
	  o.o = next_open;
	  o.writer = coin(0.6);
	  c.push_back({1.0, o});
	}
	for (const auto& [o, writer] : os) {
	  if (writer) {
	    Step w = s;
	    w.op = "write";
	    w.o = o;
	    w.off = pick(int(size) + 5);
	    const int len = 1 + pick(5);
	    /* A writes lower case, B upper:  a byte names its writer */
	    const char base = (m == 0 ? 'a' : 'A') + char(pick(26));
	    for (int i = 0; i < len; ++i) {
	      w.bytes.push_back(char(base + i > (m == 0 ? 'z' : 'Z') ?
				     base : base + i));
	    }
	    c.push_back({2.0, w});
	  }
	  Step cl = s;
	  cl.op = "close";
	  cl.o = o;
	  c.push_back({1.0, cl});
	}
	Step t = s;
	t.op = "setsize";
	t.size = pick(9);
	c.push_back({0.3, t});
	static const uint32_t modes[] = {0644, 0600, 0755, 0640};
	Step md = s;
	md.op = "chmod";
	md.mode = modes[pick(4)];
	c.push_back({0.4, md});
      }
    }
    double total = 0;
    for (auto& [w, s] : c) {
      total += w;
    }
    double r = std::uniform_real_distribution<double>(0, total)(rng);
    for (auto& [w, s] : c) {
      if ((r -= w) <= 0) {
	if (s.op == "open") {
	  ++next_open;
	}
	return s;
      }
    }
    return c.back().second;
  }

  /* every open closed, then a sync:  the publishes done, the last look */
  void quiesce() {
    for (int m = 0; m < 2; ++m) {
      for (int k = 0; k < keys; ++k) {
	while (!opens[{m, k}].empty()) {
	  Step s;
	  s.op = "close";
	  s.m = m;
	  s.k = k;
	  s.o = opens[{m, k}].begin()->first;
	  run(s, false);
	}
      }
    }
    Step s;
    s.op = "sync";
    run(s, false);
  }
};

/* the child:  gateway B, its mount, serving the parent's commands */
int child_main(std::vector<const char*>& args, const rgw_mount_args& margs,
	       const std::string& uid, const std::string& akey,
	       const std::string& skey, const std::string& bucket,
	       int in, int out)
{
  char go;
  if (::read(in, &go, 1) != 1) {
    return 2;
  }
  librgw_t h = nullptr;
  if (librgw_create(&h, int(args.size()), const_cast<char**>(args.data())) < 0) {
    return 2;
  }
  rgw_fs* fs = nullptr;
  rgw_file_handle* bfh = nullptr;
  int rc = 2;
  if (rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(), "/", &margs, &fs,
		 RGW_MOUNT_FLAG_NONE) == 0 &&
      rgw_lookup(fs, fs->root_fh, bucket.c_str(), &bfh, nullptr, 0,
		 RGW_LOOKUP_FLAG_NONE) == 0) {
    FILE* fin = fdopen(in, "r");
    FILE* fout = fdopen(out, "w");
    {
      Local b(fs, bfh);
      fputs("ready\n", fout);
      fflush(fout);
      char line[2 * READ_MAX + 64];
      while (fgets(line, sizeof(line), fin)) {
	std::string l(line);
	l.erase(l.find_last_not_of("\n") + 1);
	if (l == "quit") {
	  break;
	}
	fputs((b.serve(l) + "\n").c_str(), fout);
	fflush(fout);
      }
    }
    rgw_fh_rele(fs, bfh, RGW_FH_RELE_FLAG_NONE);
    rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
    rc = 0;
  }
  librgw_shutdown(h);
  return rc;
}

} // anonymous namespace

int main(int argc, char** argv)
{
  const std::string uid = env_str("FSIO_LIVE2_UID", "testid");
  const std::string akey = env_str("AWS_ACCESS_KEY_ID", "");
  const std::string skey = env_str("AWS_SECRET_ACCESS_KEY", "");
  if (akey.empty() || skey.empty()) {
    std::cerr << "needs AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY\n";
    return 2;
  }
  const bool reliable = env_str("FSIO_LIVE2_MODE", "reliable") != "relaxed";
  const rgw_mount_args margs{reliable ? uint32_t(RGW_FSIO_DELIVERY_RELIABLE)
				      : uint32_t(RGW_FSIO_DELIVERY_RELAXED)};
  /* cached attributes kept an hour:  only an invalidation refreshes them;
   * sizes reach the head only at a leave and a truncate;  relaxed, a
   * window wide enough for several steps' changes to coalesce */
  std::vector<const char*> args{argv[0], "--rgw-nfs-attr-revalidate-secs",
				"3600", "--rgw-fsio-hint-interval", "86400"};
  if (!reliable) {
    args.insert(args.end(), {"--rgw-fsio-invalidate-window-ms", "300"});
  }
  for (int i = 1; i < argc; ++i) {
    args.push_back(argv[i]);
  }
  const std::string bucket = fmt::format("fsio-live2-{}", getpid());
  int down[2], up[2];
  if (pipe(down) < 0 || pipe(up) < 0) {
    return 2;
  }
  /* FSIO_LIVE2_LOG:  each gateway its own log, for a replay */
  const std::string log = env_str("FSIO_LIVE2_LOG", "");
  std::string log_arg;
  auto add_log = [&](const char* gw) {
    if (log.empty()) {
      return;
    }
    log_arg = fmt::format("--log-file={}.{}.log", log, gw);
    for (const char* a : {log_arg.c_str(), "--debug-rgw=10", "--debug-ms=0"}) {
      args.push_back(a);
    }
  };
  const pid_t child = fork();
  if (child == 0) {
    close(down[1]);
    close(up[0]);
    add_log("B");
    _exit(child_main(args, margs, uid, akey, skey, bucket, down[0], up[1]));
  }
  add_log("A");
  close(down[0]);
  close(up[1]);

  librgw_t h = nullptr;
  if (librgw_create(&h, int(args.size()), const_cast<char**>(args.data())) < 0) {
    std::cerr << "librgw_create failed\n";
    return 2;
  }
  rgw_fs* fs = nullptr;
  rgw_file_handle* bfh = nullptr;
  struct stat bst{};
  bst.st_mode = 0755;
  rgw_file_handle* made = nullptr;
  if (rgw_mount3(h, uid.c_str(), akey.c_str(), skey.c_str(), "/", &margs, &fs,
		 RGW_MOUNT_FLAG_NONE) < 0 ||
      rgw_mkdir(fs, fs->root_fh, bucket.c_str(), &bst, RGW_SETATTR_MODE, &made,
		RGW_MKDIR_FLAG_NONE) < 0) {
    std::cerr << "the mount or its bucket failed\n";
    librgw_shutdown(h);
    return 2;
  }
  rgw_fh_rele(fs, made, RGW_FH_RELE_FLAG_NONE);
  if (rgw_lookup(fs, fs->root_fh, bucket.c_str(), &bfh, nullptr, 0,
		 RGW_LOOKUP_FLAG_NONE) < 0) {
    librgw_shutdown(h);
    return 2;
  }
  FILE* to = fdopen(down[1], "w");
  FILE* from = fdopen(up[0], "r");
  fputc('g', to);
  fflush(to);
  char ready[64];
  if (!fgets(ready, sizeof(ready), from) || std::string(ready) != "ready\n") {
    std::cerr << "gateway B did not start\n";
    librgw_shutdown(h);
    return 2;
  }

  const int seed = env_int("FSIO_LIVE2_SEED", 1);
  int walks = env_int("FSIO_LIVE2_WALKS", 20);
  const int keys = std::max(1, env_int("FSIO_LIVE2_KEYS", 2));
  int lo = 20, hi = 40;
  if (const char* s = getenv("FSIO_LIVE2_STEPS")) {
    sscanf(s, "%d-%d", &lo, &hi);
  }
  std::vector<Step> prefix;
  if (const char* p = getenv("FSIO_LIVE2_PREFIX")) {
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') {
	continue;
      }
      auto s = Step::parse(line);
      if (!s) {
	std::cout << fmt::format("prefix step {:?} is not available;  the "
				 "actions are:  open write close setsize chmod "
				 "sync\n", line);
	fputs("quit\n", to);
	fflush(to);
	librgw_shutdown(h);
	return 1;
      }
      prefix.push_back(*s);
    }
    walks = 1;
  }

  int rc = 0;
  int done = 0;
  uint64_t states = 0;
  std::vector<std::string> found;
  {
    Local a(fs, bfh);
    Remote b(to, from);
    for (int i = 0; i < walks && found.empty(); ++i) {
      std::seed_seq ss{seed, i};
      std::mt19937_64 rng(ss);
      Walk w;
      w.gw[0] = &a;
      w.gw[1] = &b;
      w.reliable = reliable;
      w.keys = keys;
      w.bucket = bucket;
      if (w.start(fmt::format("s{}w{}", seed, i)) < 0) {
	rc = 2;
	break;
      }
      try {
	w.observe();
	if (!prefix.empty()) {
	  for (const auto& s : prefix) {
	    w.run(s, false);
	  }
	} else {
	  const int n = std::uniform_int_distribution<int>(lo, hi)(rng);
	  for (int j = 0; j < n; ++j) {
	    /* relaxed:  a sync about one step in five */
	    const bool sync = !reliable &&
	      std::bernoulli_distribution(0.2)(rng);
	    w.run(w.choose(rng), sync);
	  }
	}
	w.quiesce();
      } catch (const Violation& v) {
	std::cerr << fmt::format("[fsio-live2] walk {} of seed {}:\n", i, seed);
	found = w.trace;
	found.push_back("=> " + v.what);
      }
      states += w.steps;
      w.end();
      ++done;
    }
    std::string batching;
    if (!reliable && found.empty() && rc == 0) {
      uint64_t batched = 0, replaced = 0;
      for (Ops* g : {static_cast<Ops*>(&a), static_cast<Ops*>(&b)}) {
	uint64_t bt = 0, rp = 0;
	if (g->counters(&bt, &rp) == 0) {
	  batched += bt;
	  replaced += rp;
	}
      }
      batching = fmt::format(", {} batches of several changes, {} changes "
			     "replaced", batched, replaced);
      if (batched == 0 || replaced == 0) {
	found.push_back("=> the notifiers never coalesced:  " +
			batching.substr(2));
      }
    }
    if (found.empty() && rc == 0) {
      std::cout << fmt::format("{} of {} walks as expected, {} steps, {}{}\n",
			       done, walks, states,
			       reliable ? "reliable" : "relaxed", batching);
    } else if (!found.empty()) {
      rc = 1;
      std::cout << fmt::format("{} walks, {} steps, {}:  a violation\n", done,
			       states, reliable ? "reliable" : "relaxed");
      std::cout << "\n--- " << found.back().substr(3) << "\n";
      for (const auto& s : found) {
	std::cout << "    " << s << "\n";
      }
    }
  }
  fputs("quit\n", to);
  fflush(to);
  int status = 0;
  waitpid(child, &status, 0);
  rgw_fh_rele(fs, bfh, RGW_FH_RELE_FLAG_NONE);
  rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
  librgw_shutdown(h);
  return rc;
}
