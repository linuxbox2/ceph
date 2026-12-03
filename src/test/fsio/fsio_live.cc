// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The live open2 checker (layer 2):  random walks over librgw's file API
 * and S3 operations through the SAL, in one process against a RADOS
 * vstart, each step's observations compared with the content oracle
 * (fsio_content_oracle.h) fed the walk's own events.
 *
 * Stage 1 (inflight/fsio-live-checker.md):  one gateway, one mount, as
 * nfs-ganesha has one export of a bucket:  clients A and B, and an
 * observer OBS, reach an object through its one handle, so every answer
 * is exact;  unversioned;  no crashes;  per-open opens only.  The
 * observer's lookups are fresh each time.  After every step:  A's and
 * B's GETATTR size and each open's read of the whole file, the
 * observer's lookup and GETATTR, and S3 GET.
 *
 * Configuration, in the environment:
 *   FSIO_LIVE_WALKS    walks (20)          FSIO_LIVE_SEED    seed (1)
 *   FSIO_LIVE_KEYS     keys per walk (1)   FSIO_LIVE_S3      S3 ops (0)
 *   FSIO_LIVE_CREATE   keys start absent, creates among the opens (0)
 *   FSIO_LIVE_STEPS    a walk's steps before its quiesce, MIN-MAX (20-40)
 *   FSIO_LIVE_SECONDS  a time cap
 *   FSIO_LIVE_PREFIX   a vector:  its steps replayed as one walk
 *   FSIO_LIVE_UID      the user (testid), with AWS_ACCESS_KEY_ID and
 *                      AWS_SECRET_ACCESS_KEY
 * Its output is the model checker's (fsio_model.cc), so
 * fsio_model_runs.rs reads it:  the summary line, and the first
 * violation's steps, which are a vector.
 *
 * Sizes reach the head only at a writer's leave and a truncate:  the
 * checker sets rgw_fsio_hint_interval out of reach (the oracle's
 * "Reports"). */

#include <sys/stat.h>
#include <sys/uio.h>

#include <chrono>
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
#include <unistd.h>

#include "include/rados/librgw.h"
#include "include/rados/rgw_file.h"
#include "common/ceph_argparse.h"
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

constexpr int WORKING = 2;		// mounts A and B;  the observer is 2
constexpr int OBSERVER = 2;
constexpr size_t READ_MAX = 256;	// a walk's files stay well under it
/* the oracle's handle:  the instance, whichever mount */
constexpr co::HandleId GW = 1;

const char* mount_name(int m) { return m == 0 ? "A" : m == 1 ? "B" : "OBS"; }

struct Mount {
  rgw_fs* fs = nullptr;
  rgw_file_handle* bucket = nullptr;
};

/* one step of a walk, as a vector line */
struct Step {
  std::string op;			// open write close setsize truncate
					// s3put s3delete s3copyself
  int m = 0;				// mount
  int k = 0;				// key
  int o = 0;				// open id
  bool writer = false, create = false, excl = false, trunc = false;
  uint64_t off = 0, size = 0;
  std::string bytes;

  std::string str() const {
    if (op == "open") {
      return fmt::format("open {} {} {} {}{}{}{}", mount_name(m), k, o,
			 writer ? "w" : "r", create ? " create" : "",
			 excl ? " excl" : "", trunc ? " trunc" : "");
    }
    if (op == "write") {
      return fmt::format("write {} {} {} {} {}", mount_name(m), k, o, off,
			 bytes);
    }
    if (op == "close") {
      return fmt::format("close {} {} {}", mount_name(m), k, o);
    }
    if (op == "setsize" || op == "truncate") {
      return fmt::format("{} {} {} {}", op, mount_name(m), k, size);
    }
    if (op == "s3put") {
      return fmt::format("s3put {} {}", k, bytes.empty() ? "-" : bytes);
    }
    return fmt::format("{} {}", op, k);
  }

  static std::optional<Step> parse(const std::string& line) {
    std::istringstream in(line);
    Step s;
    in >> s.op;
    auto mount = [&]() {
      std::string w;
      in >> w;
      s.m = w == "A" ? 0 : w == "B" ? 1 : -1;
      return s.m >= 0;
    };
    if (s.op == "open") {
      std::string rw, flag;
      if (!mount() || !(in >> s.k >> s.o >> rw)) {
	return std::nullopt;
      }
      s.writer = rw == "w";
      while (in >> flag) {
	s.create |= flag == "create";
	s.excl |= flag == "excl";
	s.trunc |= flag == "trunc";
      }
      return s;
    }
    if (s.op == "write") {
      if (!mount() || !(in >> s.k >> s.o >> s.off >> s.bytes)) {
	return std::nullopt;
      }
      return s;
    }
    if (s.op == "close") {
      if (!mount() || !(in >> s.k >> s.o)) {
	return std::nullopt;
      }
      return s;
    }
    if (s.op == "setsize" || s.op == "truncate") {
      if (!mount() || !(in >> s.k >> s.size)) {
	return std::nullopt;
      }
      return s;
    }
    if (s.op == "s3put") {
      if (!(in >> s.k >> s.bytes)) {
	return std::nullopt;
      }
      if (s.bytes == "-") {
	s.bytes.clear();
      }
      return s;
    }
    if (s.op == "s3delete" || s.op == "s3copyself") {
      if (!(in >> s.k)) {
	return std::nullopt;
      }
      return s;
    }
    return std::nullopt;
  }
};

struct Violation { std::string what; };

class Live {
  Mount mounts[3];
  std::string bucket;
  const DoutPrefix dp{g_ceph_context, dout_subsys, "fsio live: "};

public:
  int keys = 1;
  bool s3 = false;
  bool create = false;

  int setup(librgw_t h, const std::string& uid, const std::string& akey,
	    const std::string& skey) {
    bucket = fmt::format("fsio-live-{}", getpid());
    /* one mount:  A, B and OBS are clients of it */
    if (int r = rgw_mount2(h, uid.c_str(), akey.c_str(), skey.c_str(), "/",
			   &mounts[0].fs, RGW_MOUNT_FLAG_NONE); r < 0) {
      std::cerr << "rgw_mount2:  " << r << "\n";
      return r;
    }
    struct stat st{};
    st.st_mode = 0755;
    rgw_file_handle* bfh = nullptr;
    if (int r = rgw_mkdir(mounts[0].fs, mounts[0].fs->root_fh, bucket.c_str(),
			  &st, RGW_SETATTR_MODE, &bfh, RGW_MKDIR_FLAG_NONE);
	r < 0) {
      std::cerr << "rgw_mkdir " << bucket << ":  " << r << "\n";
      return r;
    }
    rgw_fh_rele(mounts[0].fs, bfh, RGW_FH_RELE_FLAG_NONE);
    if (int r = rgw_lookup(mounts[0].fs, mounts[0].fs->root_fh,
			   bucket.c_str(), &mounts[0].bucket, nullptr, 0,
			   RGW_LOOKUP_FLAG_NONE); r < 0) {
      std::cerr << "rgw_lookup " << bucket << ":  " << r << "\n";
      return r;
    }
    mounts[1] = mounts[2] = mounts[0];
    return 0;
  }

  void teardown() {
    auto& m = mounts[0];
    if (m.bucket) {
      rgw_fh_rele(m.fs, m.bucket, RGW_FH_RELE_FLAG_NONE);
    }
    if (m.fs) {
      rgw_umount(m.fs, RGW_UMOUNT_FLAG_NONE);
    }
  }

  /* --- S3, through the SAL --- */

  std::unique_ptr<rgw::sal::Bucket> sal_bucket() {
    auto* driver = rgw::g_rgwlib->get_driver();
    std::unique_ptr<rgw::sal::Bucket> b;
    if (driver->load_bucket(&dp, rgw_bucket(std::string(), bucket), &b,
			    null_yield) < 0) {
      return nullptr;
    }
    return b;
  }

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

  int s3_delete(const std::string& name) {
    auto b = sal_bucket();
    if (!b) {
      return -EIO;
    }
    auto obj = b->get_object(rgw_obj_key(name));
    auto del = obj->get_delete_op();
    del->params.bucket_owner = b->get_owner();
    return del->delete_obj(&dp, null_yield, 0);
  }

  int s3_copy_self(const std::string& name) {
    auto b = sal_bucket();
    if (!b) {
      return -EIO;
    }
    auto obj = b->get_object(rgw_obj_key(name));
    auto dst = b->get_object(rgw_obj_key(name));
    ACLOwner owner;
    owner.id = b->get_owner();
    rgw::sal::Attrs attrs;
    std::string etag, tag;
    return obj->copy_object(owner, rgw_user(), nullptr, rgw_zone_id(),
			    dst.get(), b.get(), b.get(), rgw_placement_rule(),
			    nullptr, nullptr, nullptr, nullptr, false,
			    nullptr, nullptr, rgw::sal::ATTRSMOD_REPLACE,
			    false, attrs, RGWObjCategory::Main, 0,
			    boost::none, nullptr, &tag, &etag, nullptr,
			    nullptr, nullptr, &dp, null_yield);
  }

  /* S3 GET as radosgw's RGWGetObj reads it:  iterate() */
  struct Collect : public RGWGetDataCB {
    std::string data;
    int handle_data(ceph::buffer::list& bl, off_t ofs, off_t len) override {
      data.append(bl.c_str() + ofs, len);
      return 0;
    }
  };
  int s3_get_iterate(const std::string& name, std::string* data) {
    auto b = sal_bucket();
    if (!b) {
      return -EIO;
    }
    auto obj = b->get_object(rgw_obj_key(name));
    auto rop = obj->get_read_op();
    if (int r = rop->prepare(null_yield, &dp); r < 0) {
      return r;
    }
    Collect c;
    const int64_t size = obj->get_size();
    if (size > 0) {
      if (int r = rop->iterate(&dp, 0, size - 1, &c, null_yield); r < 0) {
	return r;
      }
    }
    *data = std::move(c.data);
    return 0;
  }

  /* S3 GET:  0 and the content, or -ENOENT */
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

  /* --- one walk --- */

  struct Walk {
    Live& L;
    std::vector<std::string> names;
    std::vector<co::State> st;		// the oracle, per key
    /* per key, per working mount:  its handle, and its opens */
    struct Opened { rgw_open_fd fd = nullptr;  bool writer = false; };
    struct Slot {
      rgw_file_handle* fh = nullptr;
      std::map<int, Opened> opens;
      bool wrote = false;		// since its last close
      /* made by lookup(CREATE) for a key that never existed:  nothing an
       * NFS client could GETATTR, until the key exists */
      bool minted = false;
    };
    std::vector<std::array<Slot, WORKING>> slots;
    std::vector<std::string> trace;
    int next_open = 1;
    uint64_t steps = 0;

    Walk(Live& l, const std::string& tag) : L(l) {
      for (int k = 0; k < L.keys; ++k) {
	names.push_back(fmt::format("{}k{}", tag, k));
      }
      st.resize(L.keys);
      slots.resize(L.keys);
    }

    ~Walk() {
      for (int k = 0; k < (int)slots.size(); ++k) {
	for (int m = 0; m < WORKING; ++m) {
	  auto& s = slots[k][m];
	  for (auto& [o, op] : s.opens) {
	    rgw_release2(op.fd, RGW_RELEASE_FLAG_NONE);
	  }
	  if (s.fh) {
	    rgw_fh_rele(L.mounts[m].fs, s.fh, RGW_FH_RELE_FLAG_NONE);
	  }
	}
      }
    }

    [[noreturn]] void fail(const std::string& what) {
      throw Violation{what};
    }

    void expect_rc(const Step& s, int got, int want) {
      if (got != want) {
	fail(fmt::format("{}:  returned {}, the oracle expects {}", s.str(),
			 got, want));
      }
    }

    int start() {
      for (int k = 0; k < L.keys; ++k) {
	if (!L.create) {
	  const std::string seed = fmt::format("{}{}", "seed", k);
	  if (int r = L.s3_put(names[k], seed); r < 0) {
	    std::cerr << "the walk's initial PUT:  " << r << "\n";
	    return r;
	  }
	  co::apply(st[k], co::S3Put{seed});
	}
	for (int m = 0; m < WORKING; ++m) {
	  slots[k][m].minted = L.create;
	  if (int r = rgw_lookup(L.mounts[m].fs, L.mounts[m].bucket,
				 names[k].c_str(), &slots[k][m].fh, nullptr, 0,
				 RGW_LOOKUP_FLAG_CREATE); r < 0) {
	    std::cerr << "rgw_lookup " << names[k] << ":  " << r << "\n";
	    return r;
	  }
	}
      }
      return 0;
    }

    /* --- a step's call and its oracle event --- */

    void run(const Step& s) {
      trace.push_back(s.str());
      ++steps;
      if (s.op == "open") {
	open(s);
      } else if (s.op == "write") {
	write(s);
      } else if (s.op == "close") {
	close(s);
      } else if (s.op == "setsize" || s.op == "truncate") {
	truncate(s);
      } else if (s.op == "s3put") {
	expect_rc(s, L.s3_put(names[s.k], s.bytes), 0);
	co::apply(st[s.k], co::S3Put{s.bytes});
      } else if (s.op == "s3delete") {
	const bool had = co::s3_get(st[s.k]).has_value();
	const int r = L.s3_delete(names[s.k]);
	if (r != 0 && !(r == -ENOENT && !had)) {
	  expect_rc(s, r, 0);
	}
	co::apply(st[s.k], co::S3Delete{});
      } else if (s.op == "s3copyself") {
	expect_rc(s, L.s3_copy_self(names[s.k]), 0);
	co::apply(st[s.k], co::S3CopySelf{});
      }
      observe();
    }

    void open(const Step& s) {
      auto& slot = slots[s.k][s.m];
      rgw_open_args args{};
      rgw_open_args* argp = nullptr;
      if (s.create) {
	args.createmode = s.excl ? RGW_CREATEMODE_GUARDED :
	  RGW_CREATEMODE_UNCHECKED;
	argp = &args;
      }
      uint32_t posix = s.writer ? O_RDWR : O_RDONLY;
      if (s.trunc) {
	posix |= O_TRUNC;
      }
      rgw_open_fd fd = nullptr;
      const int r = rgw_open2(L.mounts[s.m].fs, slot.fh, &fd, argp, posix,
			      RGW_OPEN_FLAG_NONE);
      if (s.create && s.excl && co::exists(st[s.k])) {
	expect_rc(s, r, -EEXIST);
	return;
      }
      co::State next = st[s.k];
      const bool can = co::apply(next, co::Open{GW,
						co::OpenId(s.o), s.writer,
						s.create, s.trunc});
      /* §3.1 step 1:  an open is by handle;  a lookup is by name */
      expect_rc(s, r, can ? 0 : -ESTALE);
      if (r == 0) {
	slot.opens[s.o] = Opened{fd, s.writer};
	st[s.k] = std::move(next);
      }
    }

    void write(const Step& s) {
      auto& slot = slots[s.k][s.m];
      struct iovec iov{const_cast<char*>(s.bytes.data()), s.bytes.size()};
      uint64_t n = 0;
      const rgw_call_ctx ctx{uint64_t(s.m + 1), 1};
      const int r = rgw_writev2(slot.opens.at(s.o).fd, &iov, 1, s.off, &n,
				&ctx, RGW_WRITE_FLAG_NONE);
      expect_rc(s, r, 0);
      if (n != s.bytes.size()) {
	fail(fmt::format("{}:  wrote {} of {} bytes", s.str(), n,
			 s.bytes.size()));
      }
      slot.wrote = true;
      co::apply(st[s.k], co::Write{GW, s.off, s.bytes});
    }

    void close(const Step& s) {
      auto& slot = slots[s.k][s.m];
      auto it = slot.opens.find(s.o);
      const int r = rgw_close2(it->second.fd, RGW_CLOSE_FLAG_NONE);
      rgw_release2(it->second.fd, RGW_RELEASE_FLAG_NONE);
      slot.opens.erase(it);
      if (slot.opens.empty()) {
	slot.wrote = false;
      }
      expect_rc(s, r, 0);
      co::apply(st[s.k], co::Close{GW, co::OpenId(s.o)});
    }

    void truncate(const Step& s) {
      auto& slot = slots[s.k][s.m];
      int r;
      if (s.op == "setsize") {
	struct stat sb{};
	sb.st_size = s.size;
	r = rgw_setattr(L.mounts[s.m].fs, slot.fh, &sb, RGW_SETATTR_SIZE,
			RGW_SETATTR_FLAG_NONE);
      } else {
	r = rgw_truncate(L.mounts[s.m].fs, slot.fh, s.size,
			 RGW_TRUNCATE_FLAG_NONE);
      }
      co::State next = st[s.k];
      const bool can = co::apply(next, co::Truncate{GW,
						    s.size});
      if (can) {
	expect_rc(s, r, 0);
	st[s.k] = std::move(next);
      } else if (r >= 0) {
	fail(fmt::format("{}:  returned {} on a key with no content", s.str(),
			 r));
      }
    }

    /* --- the observations --- */

    void check_size(const std::string& who, const std::optional<co::Range>& want,
		    int r, const struct stat& sb) {
      if (!want) {
	if (r >= 0) {
	  fail(fmt::format("{}:  GETATTR found size {}, the oracle has no "
			   "such key", who, sb.st_size));
	}
	return;
      }
      if (r < 0) {
	fail(fmt::format("{}:  GETATTR returned {}, the oracle expects size "
			 "{}..{}", who, r, want->lo, want->hi));
      }
      if (!want->has(sb.st_size)) {
	fail(fmt::format("{}:  GETATTR size {}, the oracle expects {}..{}",
			 who, sb.st_size, want->lo, want->hi));
      }
    }

    void observe() {
      for (int k = 0; k < L.keys; ++k) {
	for (int m = 0; m < WORKING; ++m) {
	  auto& slot = slots[k][m];
	  slot.minted = slot.minted && ! co::exists(st[k]);
	  if (! slot.minted) {
	    struct stat sb{};
	    const int r = rgw_getattr(L.mounts[m].fs, slot.fh, &sb,
				      RGW_GETATTR_FLAG_NONE);
	    check_size(fmt::format("{} key {}", mount_name(m), k),
		       co::getattr(st[k], GW), r, sb);
	    /* the head re-read (bound 0) marks the view;  the reads below
	     * revalidate (§4.7 rule 7) */
	    co::apply(st[k], co::Getattr{GW});
	  }
	  for (auto& [o, op] : slot.opens) {
	    std::string buf(READ_MAX, '\0');
	    struct iovec iov{buf.data(), buf.size()};
	    uint64_t n = 0;
	    const int rr = rgw_readv(op.fd, &iov, 1, 0, &n, RGW_READ_FLAG_NONE);
	    if (rr < 0) {
	      fail(fmt::format("{} key {} open {}:  read returned {}",
			       mount_name(m), k, o, rr));
	    }
	    buf.resize(n);
	    auto want = co::read(st[k], GW, co::OpenId(o));
	    if (!want || !co::admits(*want, buf)) {
	      fail(fmt::format("{} key {} open {}:  read {:?}:  {}",
			       mount_name(m), k, o, buf,
			       want ? co::explain(*want, buf) : "no such open"));
	    }
	  }
	}
	/* the observer:  a fresh lookup finds the name if it exists (a
	 * deleted key's open session notwithstanding, §3.1 step 1), then
	 * GETATTR */
	auto& obs = L.mounts[OBSERVER];
	rgw_file_handle* fh = nullptr;
	int r = rgw_lookup(obs.fs, obs.bucket, names[k].c_str(), &fh, nullptr,
			   0, RGW_LOOKUP_FLAG_NONE);
	if (co::exists(st[k]) != (r == 0)) {
	  if (r == 0) {
	    rgw_fh_rele(obs.fs, fh, RGW_FH_RELE_FLAG_NONE);
	  }
	  fail(fmt::format("OBS key {}:  lookup returned {}, the oracle {}", k,
			   r, co::exists(st[k]) ? "has the name" :
			   "has no such name"));
	}
	if (r == 0) {
	  struct stat sb{};
	  r = rgw_getattr(obs.fs, fh, &sb, RGW_GETATTR_FLAG_NONE);
	  rgw_fh_rele(obs.fs, fh, RGW_FH_RELE_FLAG_NONE);
	  check_size(fmt::format("OBS key {}", k), co::getattr(st[k], GW), r,
		     sb);
	  co::apply(st[k], co::Getattr{GW});
	}
	std::string got;
	const int g = L.s3_get(names[k], &got);
	const auto want = co::s3_get(st[k]);
	if (!want && g != -ENOENT) {
	  fail(fmt::format("S3 GET key {}:  returned {} ({} bytes), the oracle "
			   "has no object", k, g, got.size()));
	}
	if (want && (g != 0 || got != *want)) {
	  fail(fmt::format("S3 GET key {}:  returned {} {:?}, the oracle "
			   "expects {:?}", k, g, got, *want));
	}
	std::string iter;
	const int gi = L.s3_get_iterate(names[k], &iter);
	if (want && (gi != 0 || iter != *want)) {
	  fail(fmt::format("S3 GET (iterate) key {}:  returned {} {:?}, the "
			   "oracle expects {:?}", k, gi, iter, *want));
	}
      }
    }

    /* --- choosing a step --- */

    Step choose(std::mt19937_64& rng) {
      auto coin = [&](double p) { return std::bernoulli_distribution(p)(rng); };
      auto pick = [&](int n) {
	return std::uniform_int_distribution<int>(0, n - 1)(rng);
      };
      std::vector<std::pair<double, Step>> c;
      for (int k = 0; k < L.keys; ++k) {
	const uint64_t size = co::s3_get(st[k]).value_or("").size();
	for (int m = 0; m < WORKING; ++m) {
	  auto& slot = slots[k][m];
	  Step s;
	  s.m = m;
	  s.k = k;
	  if (slot.opens.size() < 2) {
	    s.op = "open";
	    s.o = next_open;
	    s.writer = coin(0.6);
	    if (s.writer && L.create) {
	      s.create = coin(0.5);
	      s.excl = s.create && coin(0.3);
	    }
	    s.trunc = s.writer && coin(0.1);
	    c.push_back({1.0, s});
	  }
	  for (auto& [o, op] : slot.opens) {
	    if (op.writer) {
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
	    c.push_back({slot.wrote ? 2.0 : 0.7, cl});
	  }
	  Step t = s;
	  t.op = coin(0.5) ? "setsize" : "truncate";
	  t.size = pick(9);
	  c.push_back({0.3, t});
	}
	if (L.s3) {
	  Step p;
	  p.k = k;
	  p.op = "s3put";
	  p.bytes = fmt::format("s{}", steps % 100);
	  c.push_back({0.3, p});
	  Step d = p;
	  d.op = "s3delete";
	  d.bytes.clear();
	  c.push_back({0.15, d});
	  if (co::s3_get(st[k])) {
	    Step x = d;
	    x.op = "s3copyself";
	    c.push_back({0.15, x});
	  }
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

    /* every open closed:  the publishes done, one last observation */
    void quiesce() {
      for (int k = 0; k < L.keys; ++k) {
	for (int m = 0; m < WORKING; ++m) {
	  while (!slots[k][m].opens.empty()) {
	    Step s;
	    s.op = "close";
	    s.m = m;
	    s.k = k;
	    s.o = slots[k][m].opens.begin()->first;
	    run(s);
	  }
	}
      }
    }
  };
};

} // anonymous namespace

int main(int argc, char** argv)
{
  const std::string uid = env_str("FSIO_LIVE_UID", "testid");
  const std::string akey = env_str("AWS_ACCESS_KEY_ID", "");
  const std::string skey = env_str("AWS_SECRET_ACCESS_KEY", "");
  if (akey.empty() || skey.empty()) {
    std::cerr << "needs AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY\n";
    return 2;
  }
  /* sizes reach the head only at a leave and a truncate;  every GETATTR
   * re-reads the head, so an S3 change is seen at once (§4.6:  the bound,
   * T12's pushes untested here) */
  std::vector<const char*> args{argv[0], "--rgw-fsio-hint-interval",
				"86400", "--rgw-nfs-attr-revalidate-secs",
				"0"};
  for (int i = 1; i < argc; ++i) {
    args.push_back(argv[i]);
  }
  librgw_t h = nullptr;
  if (int r = librgw_create(&h, int(args.size()),
			    const_cast<char**>(args.data())); r < 0) {
    std::cerr << "librgw_create:  " << r << "\n";
    return 2;
  }
  Live L;
  L.keys = std::max(1, env_int("FSIO_LIVE_KEYS", 1));
  L.s3 = env_int("FSIO_LIVE_S3", 0);
  L.create = env_int("FSIO_LIVE_CREATE", 0);
  if (L.setup(h, uid, akey, skey) < 0) {
    librgw_shutdown(h);
    return 2;
  }

  const int seed = env_int("FSIO_LIVE_SEED", 1);
  int walks = env_int("FSIO_LIVE_WALKS", 20);
  int lo = 20, hi = 40;
  if (const char* s = getenv("FSIO_LIVE_STEPS")) {
    sscanf(s, "%d-%d", &lo, &hi);
  }
  const int seconds = env_int("FSIO_LIVE_SECONDS", 0);
  std::vector<Step> prefix;
  if (const char* p = getenv("FSIO_LIVE_PREFIX")) {
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') {
	continue;
      }
      auto s = Step::parse(line);
      if (!s) {
	std::cout << fmt::format("prefix step {:?} is not available;  the "
				 "actions are:  open write close setsize "
				 "truncate s3put s3delete s3copyself\n", line);
	librgw_shutdown(h);
	return 1;
      }
      prefix.push_back(*s);
    }
    walks = 1;
  }

  const auto t0 = std::chrono::steady_clock::now();
  uint64_t states = 0;
  int done = 0, kinds = 0;
  std::vector<std::string> found;
  bool timed_out = false;
  for (int i = 0; i < walks && !kinds; ++i) {
    if (seconds && std::chrono::steady_clock::now() - t0 >
	std::chrono::seconds(seconds)) {
      timed_out = true;
      break;
    }
    std::seed_seq ss{seed, i};
    std::mt19937_64 rng(ss);
    Live::Walk w(L, fmt::format("s{}w{}", seed, i));
    if (w.start() < 0) {
      librgw_shutdown(h);
      return 2;
    }
    try {
      w.observe();
      if (!prefix.empty()) {
	for (const auto& s : prefix) {
	  w.run(s);
	}
      } else {
	const int n = std::uniform_int_distribution<int>(lo, hi)(rng);
	for (int j = 0; j < n; ++j) {
	  w.run(w.choose(rng));
	}
      }
      w.quiesce();
    } catch (const Violation& v) {
      std::cerr << fmt::format("[fsio-live] walk {} of seed {}:\n", i, seed);
      found = w.trace;
      found.push_back("=> " + v.what);
      kinds = 1;
    }
    states += w.steps;
    ++done;
  }
  if (timed_out) {
    std::cout << fmt::format("time limit reached after {} of {} walks\n",
			     done, walks);
  }
  std::cout << fmt::format("{} states (sampled by {} walks, seed {}), {} end "
			   "states, {} kinds of violation\n", states, done,
			   seed, done - kinds, kinds);
  if (kinds) {
    std::cout << "\n--- " << found.back().substr(3) << "\n";
    for (const auto& s : found) {
      std::cout << "    " << s << "\n";
    }
  }
  L.teardown();
  librgw_shutdown(h);
  return 0;
}
