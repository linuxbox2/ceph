// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The live open2 checker (layer 2):  random walks over librgw's file API
 * and S3 operations through the SAL, in one process against a RADOS
 * vstart, each step's observations compared with the content oracle
 * (fsio_content_oracle.h) and the attribute oracle (fsio_attr_oracle.h)
 * fed the walk's own events.
 *
 * Stage 1 (inflight/fsio-live-checker.md):  one gateway, one mount, as
 * nfs-ganesha has one export of a bucket:  clients A and B, and an
 * observer OBS, reach an object through its one handle, so every answer
 * is exact;  unversioned;  no crashes;  per-open opens only.  The
 * observer's lookups are fresh each time.  After every step:  A's and
 * B's GETATTR size and each open's read of the whole file, the
 * observer's lookup and GETATTR, and S3 GET.
 *
 * Increment 2a:  the attributes.  The attribute oracle follows the
 * content oracle's sessions (a shadow built is a Join, one ended a
 * Publish or a Discard, a write or truncate between them a DataWrite);
 * setattr (uid, gid, mode), setxattr and rmxattr are steps, and about a
 * third of writes are unprivileged.  After every step, on A, B and the
 * observer:  the identity GETATTR shows where the head has a key (an
 * absent key is the export's default, which the handle keeps from its
 * own state, unchecked), and the xattrs, exactly;  and S3 HEAD's user
 * metadata and identity keys, exactly.
 *
 * Increment 2b:  the times.  The attribute oracle's times are event
 * indices;  each event's call is bracketed by this process's clock, the
 * clock librgw stamps with, and an observed time must fall in the
 * bracket of the event the oracle names (the bracket's end widened by
 * 1 us for the 1 ns steps an in-place change and max(now, previous +
 * 1 ns) add, one per change;  events are milliseconds apart), a client-set time
 * exactly (a literal, far above any index).  A create given no times
 * takes the create's time as its mtime and atime, with mtime_set (G8).
 * S3 HEAD's stored time fields are checked always;  GETATTR's times
 * against the head's view (rule 15) while the gateway does not write the
 * object (rule 13:  a write open or a kept binding) and no session with
 * data written is live:  the writer's own unrecorded writes (the
 * recovery core 2.4) and the publish alias (A.6) are not modelled here,
 * and the writer's own view is left unchecked while they apply.  A self-copy's ctime (round 24) is attribute stage
 * 2's, with set_copy_attrs():  unchecked from one until the next event
 * that writes ctime.  An S3 PUT re-creating a removed key while the
 * gateway still holds opens on the removed content is a step since D2
 * (2026-12-03, built 2026-12-04):  the readers move to the new object at
 * their next READ once the gateway learns of it.
 *
 * Versioned (stage 3, FSIO_LIVE_VERSIONED):  the bucket's versioning
 * enabled before the walk, the attribute oracle's versioned rules from
 * its first event:  NFS changes go to the version the OLH names, an S3
 * PUT and a self-copy link a version, a publish links its own.  S3
 * DELETE is not a step:  the content oracle's DELETE is unversioned (a
 * delete marker, and a version removal reviving an older one, are the
 * model's and the harness's).  Writes are privileged:  a versioned
 * session's unprivileged clear is not built (the CLS instance form
 * returns EINVAL for it).
 *
 * Configuration, in the environment:
 *   FSIO_LIVE_WALKS    walks (20)          FSIO_LIVE_SEED    seed (1)
 *   FSIO_LIVE_KEYS     keys per walk (1)   FSIO_LIVE_S3      S3 ops (0)
 *   FSIO_LIVE_CREATE   keys start absent, creates among the opens (0)
 *   FSIO_LIVE_VERSIONED  the bucket versioned (0)
 *   FSIO_LIVE_STEPS    a walk's steps before its quiesce, MIN-MAX (20-40)
 *   FSIO_LIVE_SECONDS  a time cap
 *   FSIO_LIVE_PREFIX   a vector:  its steps replayed as one walk
 *   FSIO_LIVE_UID      the user (testid), with AWS_ACCESS_KEY_ID and
 *                      AWS_SECRET_ACCESS_KEY
 * Its output is the model checker's (fsio_model.cc), so
 * fsio_model_runs.rs reads it:  the summary line, and the first
 * violation's steps, which are a vector.
 *
 * Sizes reach the shadow's record only at a writer's barriers and a
 * truncate (the oracle's "Reports"). */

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

#include "rgw_unix_fields.h"

#include "fsio_attr_oracle.h"
#include "fsio_content_oracle.h"

#define dout_subsys ceph_subsys_rgw

namespace co = fsio::oracle::content;
namespace ao = fsio::oracle;
namespace uf = rgw::unix_fields;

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
					// setattr setxattr rmxattr
					// s3put s3delete s3copyself
  int m = 0;				// mount
  int k = 0;				// key
  int o = 0;				// open id
  bool writer = false, create = false, excl = false, trunc = false;
  bool unpriv = false;			// a write without CAP_FSETID
  uint64_t off = 0, size = 0;
  std::string bytes;
  std::optional<uint32_t> uid, gid, mode;	// setattr
  std::optional<int64_t> atime, mtime;	// setattr:  client times, in ns
  std::string name, value;		// setxattr, rmxattr

  std::string str() const {
    if (op == "open") {
      return fmt::format("open {} {} {} {}{}{}{}", mount_name(m), k, o,
			 writer ? "w" : "r", create ? " create" : "",
			 excl ? " excl" : "", trunc ? " trunc" : "");
    }
    if (op == "write") {
      return fmt::format("write {} {} {} {} {}{}", mount_name(m), k, o, off,
			 bytes, unpriv ? " unpriv" : "");
    }
    if (op == "setattr") {
      std::string a = fmt::format("setattr {} {}", mount_name(m), k);
      if (uid) {
	a += fmt::format(" uid {}", *uid);
      }
      if (gid) {
	a += fmt::format(" gid {}", *gid);
      }
      if (mode) {
	a += fmt::format(" mode 0{:o}", *mode);
      }
      if (atime) {
	a += fmt::format(" atime {}", *atime);
      }
      if (mtime) {
	a += fmt::format(" mtime {}", *mtime);
      }
      return a;
    }
    if (op == "setxattr") {
      return fmt::format("setxattr {} {} {} {}", mount_name(m), k, name, value);
    }
    if (op == "rmxattr") {
      return fmt::format("rmxattr {} {} {}", mount_name(m), k, name);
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
      std::string flag;
      s.unpriv = (in >> flag) && flag == "unpriv";
      return s;
    }
    if (s.op == "setattr") {
      if (!mount() || !(in >> s.k)) {
	return std::nullopt;
      }
      std::string f, v;
      while (in >> f >> v) {
	if (f == "atime" || f == "mtime") {
	  (f == "atime" ? s.atime : s.mtime) = std::stoll(v);
	  continue;
	}
	const uint32_t n = std::stoul(v, nullptr, f == "mode" ? 8 : 10);
	if (f == "uid") {
	  s.uid = n;
	} else if (f == "gid") {
	  s.gid = n;
	} else if (f == "mode") {
	  s.mode = n;
	} else {
	  return std::nullopt;
	}
      }
      return s;
    }
    if (s.op == "setxattr") {
      if (!mount() || !(in >> s.k >> s.name >> s.value)) {
	return std::nullopt;
      }
      return s;
    }
    if (s.op == "rmxattr") {
      if (!mount() || !(in >> s.k >> s.name)) {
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
  bool versioned = false;
  std::string uid;			// the mount's user:  S3's owner, the publisher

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
    if (versioned) {
      auto b = sal_bucket();
      if (!b) {
	return -EIO;
      }
      b->get_info().flags |= BUCKET_VERSIONED;
      if (int r = b->put_info(&dp, false, ceph::real_time(), null_yield);
	  r < 0) {
	std::cerr << "versioning " << bucket << ":  " << r << "\n";
	return r;
      }
    }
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

  /* the COPY directive:  the attributes kept, which the oracle states;
   * REPLACE's identity carry is the attribute build's stage 2
   * (set_copy_attrs()) */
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
			    nullptr, nullptr, rgw::sal::ATTRSMOD_NONE,
			    false, attrs, RGWObjCategory::Main, 0,
			    boost::none, nullptr, &tag, &etag, nullptr,
			    nullptr, nullptr, &dp, null_yield);
  }

  /* S3 HEAD's attributes:  0 and the object's xattrs, or -ENOENT */
  int s3_head(const std::string& name, rgw::sal::Attrs* attrs) {
    auto b = sal_bucket();
    if (!b) {
      return -EIO;
    }
    auto obj = b->get_object(rgw_obj_key(name));
    if (int r = obj->get_obj_attrs(null_yield, &dp); r < 0) {
      return r;
    }
    *attrs = obj->get_attrs();
    return 0;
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
    std::vector<ao::State> at;		// the attribute oracle, per key
    /* per key:  a self-copy's ctime, stage 2's, not yet overwritten */
    std::vector<bool> copy_ctime;
    /* §4.6, A.5:  per key, the times its last GETATTR returned, on any
     * client (A, B and OBS are clients of one mount, so one handle);  and
     * the publish alias the handle may hold:  those times, while the head
     * shows what the publish left.  The checker observes after every
     * step, so the last report is never older than a change before the
     * publish;  the alias is admitted, not required (librgw also requires
     * the head it last observed) */
    struct Seen {
      int64_t mtime = 0, ctime = 0;
    };
    struct Alias {
      Seen times;
      ao::Shown head;
    };
    std::vector<std::optional<Seen>> seen;
    std::vector<std::optional<Alias>> alias;
    /* the attribute oracle's times, an event's index;  each index's
     * bracket on this process's clock, in ns:  the step's start, and the
     * time the event was taken, after its call returned */
    ao::Time now = 0;
    std::vector<std::pair<int64_t, int64_t>> brackets{{0, 0}};
    int64_t step_start = 0;

    static int64_t wall() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(
	ceph::real_clock::now().time_since_epoch()).count();
    }

    ao::Time tick() {
      brackets.emplace_back(step_start, wall());
      return ++now;
    }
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
      at.resize(L.keys);
      copy_ctime.resize(L.keys);
      seen.resize(L.keys);
      alias.resize(L.keys);
      slots.resize(L.keys);
    }

    ~Walk() {
      for (int k = 0; k < static_cast<int>(slots.size()); ++k) {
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
	if (L.versioned) {
	  ao::apply(at[k], ao::Versioning{});
	}
	if (!L.create) {
	  const std::string seed = fmt::format("{}{}", "seed", k);
	  step_start = wall();
	  if (int r = L.s3_put(names[k], seed); r < 0) {
	    std::cerr << "the walk's initial PUT:  " << r << "\n";
	    return r;
	  }
	  co::apply(st[k], co::S3Put{seed});
	  ao::apply(at[k], ao::S3Put{L.uid, {}, tick()});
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

    /* The attribute oracle follows the content oracle's sessions, from
     * its state before a step and after:  a shadow built is a Join;  a
     * write or truncate (`data`, its privilege) a DataWrite on the shadow
     * it wrote;  a shadow ended a Publish if it wrote, or was the current
     * creation, else a Discard -- the content oracle's own rule
     * (finish()). */
    /* the attribute session of a write open not yet built:  the core's
     * begins at the join (§4.1), the content oracle's shadow at the first
     * write, which keys it (D4) */
    static constexpr ao::SessionId PENDING = 0x80000000u;
    static bool has_write_open(const co::State& c) {
      auto h = c.handles.find(GW);
      return h != c.handles.end() &&
	std::any_of(h->second.opens.begin(), h->second.opens.end(),
		    [](const auto& kv) { return kv.second.writer; });
    }

    void follow(int k, const co::State& before,
		std::optional<bool> data = std::nullopt) {
      const co::State& after = st[k];
      ao::State& a = at[k];
      const auto gw = after.handles.find(GW);
      const std::optional<co::ShadowId> writing =
	gw != after.handles.end() ? gw->second.writing : std::nullopt;
      if (has_write_open(after) && !writing) {
	if (!a.sessions.contains(PENDING)) {
	  ao::apply(a, ao::Join{PENDING, GW, true});
	}
      } else if (a.sessions.contains(PENDING)) {
	if (writing && !before.shadows.contains(*writing)) {
	  /* built:  the session is the new shadow's.  Versioned, the
	   * writer followed the view first (§4.7 rule 6):  every step's
	   * observation is a GETATTR, by which the gateway learned of any
	   * version linked since the open */
	  if (L.versioned) {
	    ao::apply(a, ao::Rejoin{PENDING});
	  }
	  auto nh = a.sessions.extract(PENDING);
	  nh.key() = *writing;
	  a.sessions.insert(std::move(nh));
	} else {
	  /* joined a session already built, or closed with nothing written */
	  ao::apply(a, ao::Discard{PENDING});
	}
      }
      for (const auto& [id, sh] : after.shadows) {
	if (!before.shadows.contains(id)) {
	  if (sh.created) {
	    /* a create with no attributes of its own carries the handle's
	     * identity in its creating join (A.1):  a new file handle's,
	     * owner 0, group 0, RGW_RWMODE */
	    ao::RgwFileChange c;
	    c.privileged = true;
	    c.creation = true;
	    c.uid = 0;
	    c.gid = 0;
	    c.mode = 0666;
	    /* G8:  given no times, the create's time as mtime and atime, as
	     * POSIX creat sets all three */
	    c.now = tick();
	    c.mtime_set = c.now;
	    c.atime = c.now;
	    ao::apply(a, c);
	  }
	  ao::apply(a, ao::Join{id, GW, true});
	  if (sh.created) {
	    ao::apply(a, ao::Build{id});	// a create's join builds it
	  }
	}
      }
      if (data) {
	std::optional<co::ShadowId> sid;
	if (auto h = after.handles.find(GW);
	    h != after.handles.end() && h->second.writing) {
	  sid = *h->second.writing;
	} else {
	  /* a truncate with no open:  it joined, truncated and left */
	  for (const auto& [id, sh] : after.shadows) {
	    auto b = before.shadows.find(id);
	    if (sh.ended && (b == before.shadows.end() || !b->second.ended)) {
	      sid = id;
	    }
	  }
	}
	if (sid) {
	  const ao::Time t = tick();
	  ao::apply(a, ao::DataWrite{*sid, GW, *data, t, a.own});
	}
      }
      for (const auto& [id, sh] : after.shadows) {
	auto b = before.shadows.find(id);
	const bool was = b != before.shadows.end();
	if (!sh.ended || (was && b->second.ended)) {
	  continue;
	}
	/* current when it ended:  the current shadow before the step, or
	 * one this step built and ended */
	const bool current = (before.cur && *before.cur == id) || !was;
	if (sh.written || (sh.created && current)) {
	  ao::apply(a, ao::Publish{id, L.uid, tick()});
	  copy_ctime[k] = false;
	  alias[k].reset();
	  if (sh.written && seen[k]) {
	    alias[k] = Alias{*seen[k], ao::shown(a)};
	  }
	} else {
	  ao::apply(a, ao::Discard{id});
	}
      }
    }

    void run(const Step& s) {
      trace.push_back(s.str());
      ++steps;
      step_start = wall();
      if (s.op == "open") {
	open(s);
      } else if (s.op == "write") {
	write(s);
      } else if (s.op == "close") {
	close(s);
      } else if (s.op == "setsize" || s.op == "truncate") {
	truncate(s);
      } else if (s.op == "setattr") {
	setattr(s);
      } else if (s.op == "setxattr" || s.op == "rmxattr") {
	xattr(s);
      } else if (s.op == "s3put") {
	expect_rc(s, L.s3_put(names[s.k], s.bytes), 0);
	co::apply(st[s.k], co::S3Put{s.bytes});
	ao::apply(at[s.k], ao::S3Put{L.uid, {}, tick()});
	copy_ctime[s.k] = false;
      } else if (s.op == "s3delete") {
	const bool had = co::s3_get(st[s.k]).has_value();
	const int r = L.s3_delete(names[s.k]);
	if (r != 0 && !(r == -ENOENT && !had)) {
	  expect_rc(s, r, 0);
	}
	/* a DELETE of a name with no S3 object changes nothing, the FSIO
	 * head and a creation under way included */
	if (had) {
	  co::apply(st[s.k], co::S3Delete{});
	  ao::apply(at[s.k], ao::S3Delete{tick()});
	  copy_ctime[s.k] = false;
	}
      } else if (s.op == "s3copyself") {
	expect_rc(s, L.s3_copy_self(names[s.k]), 0);
	co::apply(st[s.k], co::S3CopySelf{});
	ao::S3Copy c;
	c.self = true;
	c.owner = L.uid;
	c.now = tick();
	ao::apply(at[s.k], c);
	copy_ctime[s.k] = true;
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
	const co::State before = std::move(st[s.k]);
	st[s.k] = std::move(next);
	follow(s.k, before, s.trunc ? std::optional<bool>(true) : std::nullopt);
      }
    }

    void write(const Step& s) {
      auto& slot = slots[s.k][s.m];
      struct iovec iov{const_cast<char*>(s.bytes.data()), s.bytes.size()};
      uint64_t n = 0;
      const rgw_call_ctx ctx{uint64_t(s.m + 1), s.unpriv ? 0u : 1u};
      const int r = rgw_writev2(slot.opens.at(s.o).fd, &iov, 1, s.off, &n,
				&ctx, RGW_WRITE_FLAG_NONE);
      expect_rc(s, r, 0);
      if (n != s.bytes.size()) {
	fail(fmt::format("{}:  wrote {} of {} bytes", s.str(), n,
			 s.bytes.size()));
      }
      slot.wrote = true;
      const co::State before = st[s.k];
      co::apply(st[s.k], co::Write{GW, s.off, s.bytes});
      follow(s.k, before, !s.unpriv);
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
      const co::State before = st[s.k];
      co::apply(st[s.k], co::Close{GW, co::OpenId(s.o)});
      follow(s.k, before);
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
	const co::State before = std::move(st[s.k]);
	st[s.k] = std::move(next);
	follow(s.k, before, true);
      } else if (r >= 0) {
	fail(fmt::format("{}:  returned {} on a key with no content", s.str(),
			 r));
      }
    }

    /* an rgw_file attribute change:  through the head, in place (A.1) */
    void setattr(const Step& s) {
      auto& slot = slots[s.k][s.m];
      struct stat sb{};
      uint32_t mask = 0;
      ao::RgwFileChange c;
      c.privileged = true;
      if (s.uid) {
	sb.st_uid = *s.uid;
	mask |= RGW_SETATTR_UID;
	c.uid = s.uid;
      }
      if (s.gid) {
	sb.st_gid = *s.gid;
	mask |= RGW_SETATTR_GID;
	c.gid = s.gid;
      }
      if (s.mode) {
	sb.st_mode = *s.mode;
	mask |= RGW_SETATTR_MODE;
	c.mode = s.mode;
      }
      auto ts = [](int64_t ns) {
	return timespec{time_t(ns / 1000000000), long(ns % 1000000000)};
      };
      if (s.atime) {
	sb.st_atim = ts(*s.atime);
	mask |= RGW_SETATTR_ATIME;
	c.atime = s.atime;
      }
      if (s.mtime) {
	sb.st_mtim = ts(*s.mtime);
	mask |= RGW_SETATTR_MTIME;
	c.mtime_set = s.mtime;
      }
      expect_rc(s, rgw_setattr(L.mounts[s.m].fs, slot.fh, &sb, mask,
			       RGW_SETATTR_FLAG_NONE), 0);
      c.head_time = at[s.k].own;
      c.now = tick();
      ao::apply(at[s.k], c);
      copy_ctime[s.k] = false;
    }

    void xattr(const Step& s) {
      auto& slot = slots[s.k][s.m];
      rgw_xattr x{{const_cast<char*>(s.name.data()), uint32_t(s.name.size())},
		  {const_cast<char*>(s.value.data()), uint32_t(s.value.size())}};
      rgw_xattrlist xl{&x, 1};
      ao::RgwFileChange c;
      c.privileged = true;
      if (s.op == "setxattr") {
	expect_rc(s, rgw_setxattrs(L.mounts[s.m].fs, slot.fh, &xl,
				   RGW_SETXATTR_FLAG_NONE), 0);
	c.user_meta[s.name] = s.value;
      } else {
	x.val = {nullptr, 0};
	expect_rc(s, rgw_rmxattrs(L.mounts[s.m].fs, slot.fh, &xl,
				  RGW_RMXATTR_FLAG_NONE), 0);
	c.user_meta[s.name] = std::nullopt;
      }
      c.head_time = at[s.k].own;
      c.now = tick();
      ao::apply(at[s.k], c);
      copy_ctime[s.k] = false;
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

    static std::string show(const std::map<std::string, std::string>& m) {
      std::string out = "{";
      for (const auto& [k, v] : m) {
	out += fmt::format("{}{}={:?}", out.size() > 1 ? " " : "", k, v);
      }
      return out + "}";
    }

    /* --- times --- */

    /* a client's literal time is far above any event index */
    static constexpr ao::Time LITERAL = ao::Time(1) << 40;

    static int64_t ns_of(const struct timespec& t) {
      return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }

    std::string show_time(const std::optional<ao::Time>& t) const {
      if (!t) {
	return "none (0)";
      }
      if (*t >= LITERAL) {
	return fmt::format("{} (set)", *t);
      }
      return fmt::format("event {}'s [{}, {}]", *t, brackets.at(*t).first,
			 brackets.at(*t).second + SLACK);
    }

    /* the oracle's time, observed:  none is 0;  a literal exactly;  an
     * event's index within its bracket, its end widened for the 1 ns
     * steps (SLACK) */
    static constexpr int64_t SLACK = 1000;
    bool admits(const std::optional<ao::Time>& want, int64_t got) const {
      if (!want) {
	return got == 0;
      }
      if (*want >= LITERAL) {
	return got == *want;
      }
      const auto& [lo, hi] = brackets.at(*want);
      return lo <= got && got <= hi + SLACK;
    }

    void check_time(const std::string& who, const char* field,
		    const std::optional<ao::Time>& want, int64_t got) {
      if (!admits(want, got)) {
	fail(fmt::format("{}:  {} {}, the oracle expects {}", who, field, got,
			 show_time(want)));
      }
    }

    /* the gateway writes the object (rule 13:  a write open, or a kept
     * binding), or a session with data written is live:  the writer's own
     * view counts its unrecorded writes (the recovery core 2.4), and other
     * gateways' read the session's record */
    static bool live_data(const co::State& c) {
      if (auto h = c.handles.find(GW);
	  h != c.handles.end() &&
	  (h->second.writing || h->second.kept ||
	   std::any_of(h->second.opens.begin(), h->second.opens.end(),
		       [](const auto& kv) { return kv.second.writer; }))) {
	return true;			// a write open, written or not (§4.1)
      }
      for (const auto& [id, sh] : c.shadows) {
	if (!sh.ended && sh.written) {
	  return true;
	}
      }
      return false;
    }

    /* the gateway's built write session, which the attribute oracle
     * follows */
    std::optional<co::ShadowId> writing_session(int k) const {
      auto h = st[k].handles.find(GW);
      if (h == st[k].handles.end() || !h->second.writing ||
	  !at[k].sessions.contains(*h->second.writing)) {
	return std::nullopt;
      }
      return h->second.writing;
    }

    /* the attributes a view shows (§4.7 rules 13, 15;  Z3, 2026-12-04):
     * while the gateway writes a built session, that session's live
     * attributes, on every mount -- the mounts are one user's, so one
     * handle (the user-salted key), as the content oracle's GW;  the
     * current session with data written, NFS's one mutable view, over an
     * object or none (D6), that session's;  else the head's */
    ao::Attrs want_attrs(int k) const {
      if (has_write_open(st[k])) {
	if (auto w = writing_session(k)) {
	  return ao::live(at[k], *w);
	}
      }
      const auto& c = st[k];
      if (c.cur && at[k].sessions.contains(*c.cur)) {
	auto sh = c.shadows.find(*c.cur);
	if (sh != c.shadows.end() && sh->second.written && !sh->second.ended) {
	  return ao::live(at[k], *c.cur);
	}
      }
      return at[k].head;
    }

    /* GETATTR's times, against the head's view */
    void check_times(const std::string& who, int k, const struct stat& sb) {
      const Seen got{ns_of(sb.st_mtim), ns_of(sb.st_ctim)};
      seen[k] = got;
      if (live_data(st[k]) || !co::exists(st[k])) {
	return;
      }
      const ao::Shown want = ao::shown(at[k]);
      auto& al = alias[k];
      if (al && al->head != want) {
	al.reset();			// the head moved:  librgw drops it
      }
      if (al && got.mtime == al->times.mtime &&
	  (copy_ctime[k] || got.ctime == al->times.ctime)) {
	/* the publisher's own report, aliased */
      } else {
	check_time(who + " GETATTR", "mtime", want.mtime, got.mtime);
	if (!copy_ctime[k]) {
	  check_time(who + " GETATTR", "ctime", want.ctime, got.ctime);
	}
      }
      check_time(who + " GETATTR", "atime", want.atime, ns_of(sb.st_atim));
    }

    /* the identity GETATTR shows:  each key the head has, exactly */
    void check_identity(const std::string& who, const ao::Identity& want,
			const struct stat& sb) {
      if (want.has(ao::Identity::UID) && sb.st_uid != want.uid) {
	fail(fmt::format("{}:  GETATTR uid {}, the oracle expects {}", who,
			 sb.st_uid, want.uid));
      }
      if (want.has(ao::Identity::GID) && sb.st_gid != want.gid) {
	fail(fmt::format("{}:  GETATTR gid {}, the oracle expects {}", who,
			 sb.st_gid, want.gid));
      }
      if (want.has(ao::Identity::MODE) &&
	  (sb.st_mode & 07777) != (want.mode & 07777)) {
	fail(fmt::format("{}:  GETATTR mode 0{:o}, the oracle expects 0{:o}",
			 who, sb.st_mode & 07777, want.mode & 07777));
      }
    }

    static int names_cb(rgw_xattrlist* xl, void* arg, uint32_t) {
      auto* v = static_cast<std::vector<std::string>*>(arg);
      for (uint32_t i = 0; i < xl->xattr_cnt; ++i) {
	v->emplace_back(xl->xattrs[i].key.val, xl->xattrs[i].key.len);
      }
      return 0;
    }

    static int values_cb(rgw_xattrlist* xl, void* arg, uint32_t) {
      auto* m = static_cast<std::map<std::string, std::string>*>(arg);
      for (uint32_t i = 0; i < xl->xattr_cnt; ++i) {
	const auto& x = xl->xattrs[i];
	(*m)[std::string(x.key.val, x.key.len)] =
	  std::string(x.val.val ? x.val.val : "", x.val.len);
      }
      return 0;
    }

    /* the xattrs an NFS client lists, and their values:  the user
     * metadata, exactly;  the exposed attributes (rgw.etag) aside */
    void check_xattrs(const std::string& who, rgw_fs* fs, rgw_file_handle* fh,
		      const ao::Attrs& want) {
      std::vector<std::string> names;
      if (int r = rgw_lsxattrs(fs, fh, nullptr, names_cb, &names,
			       RGW_LSXATTR_FLAG_NONE); r < 0) {
	fail(fmt::format("{}:  lsxattrs returned {}", who, r));
      }
      std::map<std::string, std::string> got;
      for (auto& n : names) {
	if (n.starts_with("rgw.")) {
	  continue;
	}
	rgw_xattr x{{n.data(), uint32_t(n.size())}, {nullptr, 0}};
	rgw_xattrlist xl{&x, 1};
	std::map<std::string, std::string> v;
	if (int r = rgw_getxattrs(fs, fh, &xl, values_cb, &v,
				  RGW_GETXATTR_FLAG_NONE); r < 0) {
	  fail(fmt::format("{}:  getxattrs {} returned {}", who, n, r));
	}
	auto it = v.find(n);
	if (it == v.end()) {
	  fail(fmt::format("{}:  lsxattrs listed {}, getxattrs found none", who,
			   n));
	}
	got[n] = it->second;
      }
      if (got != want.user_meta) {
	fail(fmt::format("{}:  xattrs {}, the oracle expects {}", who,
			 show(got), show(want.user_meta)));
      }
    }

    /* S3 HEAD:  the user metadata and the identity keys, exactly, with
     * the terminator an S3 write stores taken off, as emission does */
    void check_s3_head(int k) {
      const bool want = at[k].exists;
      if (want != co::s3_get(st[k]).has_value()) {
	fail(fmt::format("key {}:  the attribute oracle {} an object, the "
			 "content oracle {}", k, want ? "has" : "has no",
			 want ? "none" : "has one"));
      }
      if (!want) {
	return;
      }
      rgw::sal::Attrs attrs;
      if (int r = L.s3_head(names[k], &attrs); r < 0) {
	fail(fmt::format("S3 HEAD key {}:  returned {}", k, r));
      }
      std::map<std::string, std::string> meta;
      ao::Identity id;
      for (const auto& [key, bl] : attrs) {
	if (!key.starts_with(uf::META_PREFIX)) {
	  continue;
	}
	std::string v = bl.to_str();
	if (!v.empty() && v.back() == '\0') {
	  v.pop_back();
	}
	if (key == uf::FILE_OWNER) {
	  if (auto x = uf::parse_id(v)) {
	    id.set_uid(*x);
	  }
	} else if (key == uf::FILE_GROUP) {
	  if (auto x = uf::parse_id(v)) {
	    id.set_gid(*x);
	  }
	} else if (key == uf::FILE_PERMISSIONS) {
	  if (auto x = uf::parse_permissions(v)) {
	    id.set_mode(*x & 07777);
	  }
	} else {
	  std::string name = key.substr(uf::META_PREFIX.size());
	  if (!uf::reserved_meta_name(name)) {
	    meta[name] = v;
	  }
	}
      }
      const ao::Attrs& w = at[k].head;
      if (meta != w.user_meta) {
	fail(fmt::format("S3 HEAD key {}:  user metadata {}, the oracle "
			 "expects {}", k, show(meta), show(w.user_meta)));
      }
      /* the stored time fields:  present as the oracle's are, each in its
       * event's bracket or exactly */
      auto stored = [&](std::string_view name) -> std::optional<int64_t> {
	auto i = attrs.find(std::string(name));
	if (i == attrs.end()) {
	  return std::nullopt;
	}
	auto t = uf::decode_time(i->second);
	if (!t) {
	  fail(fmt::format("S3 HEAD key {}:  {} does not decode", k, name));
	}
	return t->sec * 1000000000 + t->nsec;
      };
      const std::pair<std::string_view, const std::optional<ao::Time>*>
	fields[] = {{uf::ATTR_MTIME, &w.mtime}, {uf::ATTR_ATIME, &w.atime},
		    {uf::ATTR_CTIME, &w.ctime}, {uf::ATTR_MTIME_SET, &w.mtime_set},
		    {uf::ATTR_WTIME, &w.wtime},
		    {uf::ATTR_PUBLISH_TIME, &w.publish_time}};
      for (const auto& [name, want] : fields) {
	if (copy_ctime[k] && name == uf::ATTR_CTIME) {
	  continue;
	}
	const auto got = stored(name);
	const std::string who = fmt::format("S3 HEAD key {} {}", k, name);
	if (got.has_value() != want->has_value()) {
	  fail(fmt::format("{}:  {}, the oracle {}", who,
			   got ? fmt::format("stored {}", *got) : "absent",
			   *want ? "expects " + show_time(**want) :
			   "has none"));
	}
	if (got) {
	  check_time(who, "stored", *want, *got);
	}
      }
      if (attrs.contains(std::string(uf::ATTR_MTIME_SERVER)) != w.mtime_server) {
	fail(fmt::format("S3 HEAD key {}:  mtime_server {}, the oracle {}", k,
			 !w.mtime_server ? "present" : "absent",
			 w.mtime_server ? "sets it" : "does not"));
      }
      ao::Identity wid = w.identity;
      wid.mode &= 07777;
      if (!wid.has(ao::Identity::UID)) wid.uid = 0;
      if (!wid.has(ao::Identity::GID)) wid.gid = 0;
      if (!wid.has(ao::Identity::MODE)) wid.mode = 0;
      if (id != wid) {
	auto fmt_id = [](const ao::Identity& i) {
	  return fmt::format("{}{}{}",
			     i.has(ao::Identity::UID) ?
			       fmt::format("uid {} ", i.uid) : "",
			     i.has(ao::Identity::GID) ?
			       fmt::format("gid {} ", i.gid) : "",
			     i.has(ao::Identity::MODE) ?
			       fmt::format("mode 0{:o}", i.mode) : "");
	};
	fail(fmt::format("S3 HEAD key {}:  identity [{}], the oracle expects "
			 "[{}]", k, fmt_id(id), fmt_id(wid)));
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
	    const std::string who = fmt::format("{} key {}", mount_name(m), k);
	    /* the head re-read (bound 0) marks the view;  a write open that
	     * has not written follows it at this GETATTR (§4.7 rule 6), the
	     * reads below revalidate (rule 7);  a GETATTR without a writer
	     * reports the head either way */
	    co::apply(st[k], co::Getattr{GW});
	    check_size(who, co::getattr(st[k], GW), r, sb);
	    const ao::Attrs want = want_attrs(k);
	    check_identity(who, want.identity, sb);
	    if (co::exists(st[k])) {
	      check_xattrs(who, L.mounts[m].fs, slot.fh, want);
	    }
	    check_times(who, k, sb);
	    /* §4.6, stage 4:  the one handle is the writing gateway's, whose
	     * clients read the session:  never restricted */
	    struct rgw_overwrite_identity oi{};
	    if (const int ow = rgw_get_overwrite_identity(
		  L.mounts[m].fs, slot.fh, &oi, RGW_OVERWRITE_FLAG_NONE);
		ow != 0) {
	      fail(fmt::format("{}:  rgw_get_overwrite_identity returned {} "
			       "(mode 0{:o}) on the one gateway's handle", who,
			       ow, oi.mode));
	    }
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
	  const std::string who = fmt::format("OBS key {}", k);
	  co::apply(st[k], co::Getattr{GW});	// as observe()'s:  rule 6
	  try {
	    check_size(who, co::getattr(st[k], GW), r, sb);
	    const ao::Attrs want = want_attrs(k);
	    check_identity(who, want.identity, sb);
	    check_xattrs(who, obs.fs, fh, want);
	    check_times(who, k, sb);
	  } catch (...) {
	    rgw_fh_rele(obs.fs, fh, RGW_FH_RELE_FLAG_NONE);
	    throw;
	  }
	  rgw_fh_rele(obs.fs, fh, RGW_FH_RELE_FLAG_NONE);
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
	check_s3_head(k);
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
	      /* about a third without CAP_FSETID (Q4);  versioned, none */
	      w.unpriv = !L.versioned && coin(1.0 / 3);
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
	  /* the attribute changes, on a name that exists */
	  if (co::exists(st[k]) && !slot.minted) {
	    static const uint32_t ids[] = {1000, 1001, 2000};
	    static const uint32_t modes[] = {0644, 0600, 0755, 04755, 02755,
					     06755, 02745};
	    Step a = s;
	    a.op = "setattr";
	    /* a client's times:  2008 and on, whole seconds and not */
	    auto client_time = [&]() {
	      return int64_t(1200000000) * 1000000000 +
		int64_t(pick(1000)) * 1000000000 + pick(2) * 500000000;
	    };
	    do {
	      if (coin(0.4)) a.uid = ids[pick(3)];
	      if (coin(0.4)) a.gid = ids[pick(3)];
	      if (coin(0.5)) a.mode = modes[pick(7)];
	      if (coin(0.3)) a.atime = client_time();
	      if (coin(0.3)) a.mtime = client_time();
	    } while (!a.uid && !a.gid && !a.mode && !a.atime && !a.mtime);
	    c.push_back({0.3, a});
	    static const char* xnames[] = {"color", "shape"};
	    Step x = s;
	    x.op = "setxattr";
	    x.name = xnames[pick(2)];
	    x.value = fmt::format("v{}", steps % 100);
	    c.push_back({0.3, x});
	    const auto& um = at[k].head.user_meta;
	    if (!um.empty()) {
	      Step rx = s;
	      rx.op = "rmxattr";
	      auto it = um.begin();
	      std::advance(it, pick(int(um.size())));
	      rx.name = it->first;
	      c.push_back({0.15, rx});
	    }
	  }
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
	  if (!L.versioned) {
	    c.push_back({0.15, d});
	  }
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
  /* FSIO_LIVE_LOG:  librgw's log at debug_rgw 10, for a replay */
  std::string log_arg;
  if (const char* l = std::getenv("FSIO_LIVE_LOG")) {
    log_arg = fmt::format("--log-file={}", l);
    for (const char* a : {log_arg.c_str(), "--debug-rgw=10", "--debug-ms=0"}) {
      args.push_back(a);
    }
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
  L.versioned = env_int("FSIO_LIVE_VERSIONED", 0);
  L.uid = uid;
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
				 "truncate setattr setxattr rmxattr s3put "
				 "s3delete s3copyself\n", line);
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
