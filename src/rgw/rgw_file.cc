// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#include "include/compat.h"
#include "include/rados/rgw_file.h"

#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <thread>

#include "rgw_lib.h"
#include "rgw_resolve.h"
#include "rgw_op.h"
#include "rgw_rest.h"
#include "rgw_acl.h"
#include "rgw_acl_s3.h"
#include "rgw_frontend.h"
#include "rgw_request.h"
#include "rgw_process.h"
#include "rgw_rest_user.h"
#include "rgw_rest_s3.h"
#include "rgw_os_lib.h"
#include "rgw_auth_s3.h"
#include "rgw_bucket.h"
#include "rgw_zone.h"
#include "rgw_file_int.h"

static_assert(rgw::unix_fields::ATTR_UNIX1 == RGW_ATTR_UNIX1);
static_assert(rgw::unix_fields::META_PREFIX == RGW_ATTR_META_PREFIX);
#include "rgw_lib_frontend.h"
#include "rgw_perf_counters.h"
#include "common/errno.h"
#include "common/split.h"
#include "include/scope_guard.h"

#include "services/svc_zone.h"

#include <atomic>
#include <cstdint>

#define dout_subsys ceph_subsys_rgw

using namespace std;
using namespace rgw;

namespace rgw {

  const string RGWFileHandle::root_name = "/";

  std::atomic<uint32_t> RGWLibFS::fs_inst_counter;

  uint32_t RGWLibFS::write_completion_interval_s = 10;

  ceph::timer<ceph::mono_clock> RGWLibFS::write_timer{
    ceph::construct_suspended};

  std::atomic<RGWLibFS::StatelessTimerMode> RGWLibFS::stateless_timer_mode{
    RGWLibFS::StatelessTimerMode::NORMAL};

  std::atomic<bool> RGWLibFS::stateless_ledger{false};
  std::mutex RGWLibFS::stateless_pin_mtx;
  std::condition_variable RGWLibFS::stateless_pin_cv;
  std::unordered_map<const RGWFileHandle*, uint32_t> RGWLibFS::stateless_pins;
  std::unordered_set<uint64_t> RGWLibFS::stateless_armed_ids;

  bool RGWLibFS::sweep_on_drain = false;
  std::atomic<uint64_t> RGWLibFS::sweep_leaks{0};

  std::atomic<void (*)(RGWFileHandle::file::Open*)>
    RGWFileHandle::io_admitted_hook{nullptr};

  void RGWLibFS::pin_stateless(RGWFileHandle* fh)
  {
    if (likely(! stateless_ledger.load(std::memory_order_relaxed))) {
      fh->get_fs()->ref(fh);
      return;
    }
    lock_guard guard(stateless_pin_mtx);
    ++stateless_pins[fh];
    fh->get_fs()->ref(fh);
  } /* RGWLibFS::pin_stateless */

  void RGWLibFS::unpin_stateless(RGWFileHandle* fh)
  {
    if (likely(! stateless_ledger.load(std::memory_order_relaxed))) {
      fh->get_fs()->unref(fh);
      return;
    }
    {
      lock_guard guard(stateless_pin_mtx);
      auto it = stateless_pins.find(fh);
      if (it != stateless_pins.end()) {
	if (--(it->second) == 0) {
	  stateless_pins.erase(it);
	}
      }
      /* the unref is inside the lock so that an observer never sees the
       * ledger fall before the reference does;  it may free the handle,
       * which is why the ledger entry goes first and the pointer is only
       * ever used as a key */
      fh->get_fs()->unref(fh);
    }
    stateless_pin_cv.notify_all();
  } /* RGWLibFS::unpin_stateless */

  uint32_t RGWLibFS::stateless_pins_for(const RGWFileHandle* fh)
  {
    auto it = stateless_pins.find(fh);
    return (it == stateless_pins.end()) ? 0 : it->second;
  } /* RGWLibFS::stateless_pins_for */

  uint64_t RGWLibFS::quiesce_stateless_timers()
  {
    /* suppress re-arming before draining, so the count can only fall */
    stateless_timer_mode = StatelessTimerMode::DISARMED;

    std::unordered_set<uint64_t> ids;
    {
      lock_guard guard(stateless_pin_mtx);
      ids = stateless_armed_ids;
    }
    /* pull each armed event forward to now;  adjust_event() returns false
     * for one which has already fired or is running, which is harmless--
     * the wait below is on the ledger, not on this set */
    uint64_t advanced{0};
    for (const auto id : ids) {
      if (write_timer.adjust_event(id, std::chrono::seconds(0))) {
	++advanced;
      }
    }

    unique_lock guard(stateless_pin_mtx);
    stateless_pin_cv.wait(guard, []() { return stateless_pins.empty(); });
    /* every recorded id has now fired */
    stateless_armed_ids.clear();
    return advanced;
  } /* RGWLibFS::quiesce_stateless_timers */

  inline int valid_fs_bucket_name(const string& name) {
    int rc = valid_s3_bucket_name(name, false /* relaxed */);
    if (rc != 0) {
      if (name.size() > 255)
        return -ENAMETOOLONG;
      return -EINVAL;
    }
    return 0;
  }

  inline int valid_fs_object_name(const string& name) {
    int rc = valid_s3_object_name(name);
    if (rc != 0) {
      if (name.size() > 1024)
        return -ENAMETOOLONG;
      return -EINVAL;
    }
    return 0;
  }

  class XattrHash
  {
  public:
    std::size_t operator()(const rgw_xattrstr& att) const noexcept {
      return XXH64(att.val, att.len, 5882300);
    }
  };

  class XattrEqual
  {
  public:
    bool operator()(const rgw_xattrstr& lhs, const rgw_xattrstr& rhs) const {
      return ((lhs.len == rhs.len) &&
	      (strncmp(lhs.val, rhs.val, lhs.len) == 0));
    }
  };

  /* well-known attributes */
  static const std::unordered_set<
    rgw_xattrstr, XattrHash, XattrEqual> rgw_exposed_attrs = {
    rgw_xattrstr{const_cast<char*>(RGW_ATTR_ETAG), sizeof(RGW_ATTR_ETAG)-1}
  };

  static inline bool is_exposed_attr(const rgw_xattrstr& k) {
    return (rgw_exposed_attrs.find(k) != rgw_exposed_attrs.end());
  }

  /* An exposed attribute's NFS name is its key without the "user."
   * namespace, which the NFS client supplies:  RGW_ATTR_ETAG,
   * "user.rgw.etag", travels as "rgw.etag" and applications see
   * user.rgw.etag.  The key itself went out as the name, so they saw
   * user.user.rgw.etag. */
  static constexpr std::string_view xattr_user_ns{"user."};

  static inline std::optional<std::string>
  exposed_attr_key(const rgw_xattrstr& name) {
    std::string k{xattr_user_ns};
    k.append(name.val, name.len);
    if (is_exposed_attr(rgw_xattrstr{k.data(), uint32_t(k.length())})) {
      return k;
    }
    return std::nullopt;
  }

  static inline std::string_view exposed_attr_name(std::string_view key) {
    key.remove_prefix(xattr_user_ns.length());
    return key;
  }

  LookupFHResult RGWLibFS::stat_bucket(RGWFileHandle* parent, const char *path,
				       RGWLibFS::BucketStats& bs,
				       uint32_t flags)
  {
    LookupFHResult fhr{nullptr, 0};
    std::string bucket_name{path};
    RGWStatBucketRequest req(cct, user->clone(), bucket_name, bs);

    int rc = g_rgwlib->get_fe()->execute_req(&req);
    if ((rc == 0) &&
	(req.get_ret() == 0) &&
	(req.matched())) {
      fhr = lookup_fh(parent, path,
		      (flags & RGWFileHandle::FLAG_LOCKED)|
		      RGWFileHandle::FLAG_CREATE|
		      RGWFileHandle::FLAG_BUCKET);
      if (get<0>(fhr)) {
	RGWFileHandle* rgw_fh = get<0>(fhr);
	if (! (flags & RGWFileHandle::FLAG_LOCKED)) {
	  rgw_fh->mtx.lock();
	}
	rgw_fh->set_times(req.get_ctime());
	/* restore attributes */
	auto ux_key = req.get_attr(RGW_ATTR_UNIX_KEY1);
	auto ux_attrs = req.get_attr(RGW_ATTR_UNIX1);
	if (ux_key && ux_attrs) {
	  [[maybe_unused]] DecodeAttrsResult dar = rgw_fh->decode_attrs(ux_key, ux_attrs);
	}
	if (! (flags & RGWFileHandle::FLAG_LOCKED)) {
	  rgw_fh->mtx.unlock();
	}
      }
    }
    return fhr;
  }

  LookupFHResult RGWLibFS::fake_leaf(RGWFileHandle* parent,
				     const char *path,
				     enum rgw_fh_type type,
				     struct stat *st, uint32_t st_mask,
				     uint32_t flags)
  {
    /* synthesize a minimal handle from parent, path, type, and st */
    using std::get;

    flags |= RGWFileHandle::FLAG_CREATE;

    switch (type) {
    case RGW_FS_TYPE_DIRECTORY:
      flags |= RGWFileHandle::FLAG_DIRECTORY;
      break;
    default:
      /* file */
      break;
    };

    LookupFHResult fhr = lookup_fh(parent, path, flags);
    if (get<0>(fhr)) {
      RGWFileHandle* rgw_fh = get<0>(fhr);
      if (st) {	
	lock_guard guard(rgw_fh->mtx);
	if (st_mask & RGW_SETATTR_SIZE) {
	  rgw_fh->set_size(st->st_size);
	}
	if (st_mask & RGW_SETATTR_MTIME) {
	  rgw_fh->set_times(st->st_mtim);
	}
      } /* st */
    } /* rgw_fh */
    return fhr;
  } /* RGWLibFS::fake_leaf */

  /* the bucket's driver if it takes attribute changes in place:  an empty
   * change returns 0 there (A.1, §7) */
  rgw::sal::FSIODriver* RGWLibFS::fsio_in_place_driver(
    const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket)
  {
    auto* fd = fsio_driver(bucket);
    rgw::sal::FSIOView probe;
    return (fd && fd->setattrs(dpp, rgw_obj_key{}, {}, {}, nullptr, probe,
			       nullptr, nullptr, 0) == 0) ? fd : nullptr;
  }

  LookupFHResult RGWLibFS::stat_leaf(RGWFileHandle* parent,
				     const char *path,
				     enum rgw_fh_type type,
				     uint32_t flags)
  {
    /* find either-of <object_name>, <object_name/>, only one of
     * which should exist;  atomicity? */
    using std::get;

    LookupFHResult fhr{nullptr, 0};

    std::string obj_path = parent->format_child_name(path, false);

    /* a driver that takes a directory's changes in place, and its bucket */
    std::unique_ptr<rgw::sal::Bucket> sal_bucket;
    rgw::sal::FSIODriver* dir_fd = nullptr;
    bool no_dir_object = false;

    /* Resolve the NFS view directly, when the driver has one.  The
     * fallback below synthesizes an S3 GET, which cannot see a shadow
     * and brings a lookup-time s3:GetObject check that is the wrong
     * permission for a lookup;  it is kept only for drivers with no
     * positional view, and should not be extended. */
    {
      const DoutPrefix dp(cct, dout_subsys, "rgw stat_leaf: ");
      int rc = g_rgwlib->get_driver()->load_bucket(
	&dp, rgw_bucket(user->get_tenant(), parent->bucket_name()),
	&sal_bucket, null_yield);
      if (rc == 0) {
	auto* fd = fsio_driver(sal_bucket.get());
	dir_fd = fsio_in_place_driver(&dp, sal_bucket.get());
	/* a file this mount has a handle of:  its attributes are looked up one
	 * at a time, with GETATTR's (D-14) */
	if (fd && type != RGW_FS_TYPE_DIRECTORY) {
	  LookupFHResult have = lookup_fh(parent->make_fhk(path));
	  if (RGWFileHandle* h = get<0>(have)) {
	    bool viewed = false;
	    {
	      lock_guard guard(h->mtx);
	      auto* f = std::get_if<RGWFileHandle::file>(&h->variant_type);
	      viewed = f && f->fsio_view.valid && ! h->deleted();
	    }
	    if (viewed) {
	      const auto l = lookup_attrs(&dp, h, true);
	      if (l.rc == 0 && ! l.dir) {
		return have;
	      }
	      if (l.rc < 0 && l.rc != -ENOTSUP) {
		unref(h);
		if (l.rc == -EAGAIN) {
		  get<1>(fhr) |= RGWFileHandle::FLAG_RETRY;
		}
		return fhr;
	      }
	    }
	    unref(h);			// the name is another kind's:  below
	  }
	}
	struct stat st;
	rgw::sal::Attrs attrs;
	rgw::sal::FSIOView view;
	memset(&st, 0, sizeof(st));

	rc = fd ? fd->stat_view(&dp, rgw_obj_key(obj_path), &st, &attrs,
				&view, 0) : -ENOTSUP;
	if (rc == 0) {
	  /* st_mode carries the type, so one call disambiguates what
	   * the fallback needs two round trips for */
	  bool is_dir = S_ISDIR(st.st_mode);
	  if (((type == RGW_FS_TYPE_DIRECTORY) && !is_dir) ||
	      ((type == RGW_FS_TYPE_FILE) && is_dir)) {
	    return fhr; /* wrong type for the hint given */
	  }

	  fhr = lookup_fh(parent, path,
			  is_dir ? RGWFileHandle::FLAG_DIRECTORY
				 : RGWFileHandle::FLAG_CREATE);
	  if (get<0>(fhr)) {
	    RGWFileHandle* rgw_fh = get<0>(fhr);
	    unique_lock guard(rgw_fh->mtx);
	    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
	    if (! view.valid || ! f ||
		((get<1>(fhr) & RGWFileHandle::FLAG_CREATE) &&
		 ! f->lookups_begun && ! f->inval_seq)) {
	      install_leaf(rgw_fh, st, view, attrs);
	      return fhr;
	    }
	    /* another made the handle since:  its attributes are read in turn
	     * (D-14), this read perhaps the older */
	    guard.unlock();
	    const auto l = lookup_attrs(&dp, rgw_fh, true);
	    if (l.rc == 0 && ! l.dir) {
	      return fhr;
	    }
	    unref(rgw_fh);
	    fhr = {nullptr, l.rc == -EAGAIN ? RGWFileHandle::FLAG_RETRY : 0};
	  }
	  return fhr;
	}
	if (rc == -EAGAIN) {
	  /* the name's view moved twice while it was read (the change
	   * value's pair, 2026-12-22):  it exists;  the client is told to
	   * try again, never that it does not */
	  get<1>(fhr) |= RGWFileHandle::FLAG_RETRY;
	  return fhr;
	}
	if (rc != -ENOTSUP) {
	  /* the name does not exist in the NFS view */
	  return fhr;
	}
      }
    }

    /* XXX the need for two round-trip operations to identify file or
     * directory leaf objects is unnecessary--the current proposed
     * mechanism to avoid this is to store leaf object names with an
     * object locator w/o trailing slash */

    for (auto ix : { 0, 1, 2 }) {
      switch (ix) {
      case 0:
      {
	/* type hint */
	if (type == RGW_FS_TYPE_DIRECTORY)
	  continue;

	RGWStatObjRequest req(cct, user->clone(),
			      parent->bucket_name(), obj_path,
			      RGWStatObjRequest::FLAG_NONE);
	int rc = g_rgwlib->get_fe()->execute_req(&req);
	if ((rc == 0) &&
	    (req.get_ret() == 0)) {
	  fhr = lookup_fh(parent, path, RGWFileHandle::FLAG_CREATE);
	  if (get<0>(fhr)) {
	    RGWFileHandle* rgw_fh = get<0>(fhr);
	    lock_guard guard(rgw_fh->mtx);
	    rgw_fh->set_size(req.get_size());
	    rgw_fh->set_times(req.get_mtime());
	    /* restore attributes */
	    auto ux_key = req.get_attr(RGW_ATTR_UNIX_KEY1);
	    auto ux_attrs = req.get_attr(RGW_ATTR_UNIX1);
	    auto p_etag = req.get_attr(RGW_ATTR_ETAG);
	    auto p_acl = req.get_attr(RGW_ATTR_ACL);
	    if (p_etag) {
	      rgw_fh->set_etag(*p_etag);
	    }
	    if (p_acl) {
	      rgw_fh->set_acls(*p_acl);
	    }
            if (ux_key && ux_attrs) {
              /* restores unix attrs */
              [[maybe_unused]] DecodeAttrsResult dar = rgw_fh->decode_attrs(ux_key, ux_attrs);
            }
	  }
	  goto done;
	}
      }
      break;
      case 1:
      {
	/* try dir form */
	/* type hint */
	if (type == RGW_FS_TYPE_FILE)
	  continue;

	obj_path += "/";
	if (dir_fd) {
	  /* §4.6:  its object as a file's, by the driver */
	  const DoutPrefix dp(cct, dout_subsys, "rgw stat_leaf: ");
	  struct stat st{};
	  rgw::sal::Attrs attrs;
	  rgw::sal::FSIOView view;
	  const int r = dir_fd->stat_view(&dp, rgw_obj_key(obj_path), &st,
					  &attrs, &view, 0);
	  if (r == -ENOTSUP || r == -ENOENT) {
	    no_dir_object = true;
	    continue;
	  }
	  if (r < 0) {
	    if (r == -EAGAIN) {
	      get<1>(fhr) |= RGWFileHandle::FLAG_RETRY;
	    }
	    goto done;
	  }
	  fhr = lookup_fh(parent, path, RGWFileHandle::FLAG_DIRECTORY);
	  if (RGWFileHandle* rgw_fh = get<0>(fhr)) {
	    lock_guard guard(rgw_fh->mtx);
	    if (auto* d = std::get_if<RGWFileHandle::directory>(
		  &rgw_fh->variant_type)) {
	      if (get<1>(fhr) & RGWFileHandle::FLAG_CREATE) {
		rgw_fh->set_times(view.mtime);
		rgw_fh->set_dir_stat(st, view);
	      } else {
		d->expire_attrs();	// this read may be the older
	      }
	      if (auto i = attrs.find(RGW_ATTR_ETAG); i != attrs.end()) {
		rgw_fh->set_etag(i->second);
	      }
	      if (auto i = attrs.find(RGW_ATTR_ACL); i != attrs.end()) {
		rgw_fh->set_acls(i->second);
	      }
	    }
	  }
	  goto done;
	}
	RGWStatObjRequest req(cct, user->clone(),
			      parent->bucket_name(), obj_path,
			      RGWStatObjRequest::FLAG_NONE);
	int rc = g_rgwlib->get_fe()->execute_req(&req);
	if ((rc == 0) &&
	    (req.get_ret() == 0)) {
	  fhr = lookup_fh(parent, path, RGWFileHandle::FLAG_DIRECTORY);
	  if (get<0>(fhr)) {
	    RGWFileHandle* rgw_fh = get<0>(fhr);
	    lock_guard guard(rgw_fh->mtx);
	    rgw_fh->set_size(req.get_size());
	    rgw_fh->set_times(req.get_mtime());
	    /* restore attributes */
	    auto ux_key = req.get_attr(RGW_ATTR_UNIX_KEY1);
	    auto ux_attrs = req.get_attr(RGW_ATTR_UNIX1);
	    auto p_etag = req.get_attr(RGW_ATTR_ETAG);
	    auto p_acl = req.get_attr(RGW_ATTR_ACL);
	    if (p_etag) {
	      rgw_fh->set_etag(*p_etag);
	    }
	    if (p_acl) {
	      rgw_fh->set_acls(*p_acl);
	    }
            if (ux_key && ux_attrs) {
              /* restores unix attrs */
              [[maybe_unused]] DecodeAttrsResult dar =
                rgw_fh->decode_attrs(ux_key, ux_attrs);
            } /* ux_key && ux_attrs */
	  }
	  goto done;
	}
      }
      break;
      case 2:
      {
	std::string object_name{path};
	RGWStatLeafRequest req(cct, user->clone(),
			       parent, object_name);
	int rc = g_rgwlib->get_fe()->execute_req(&req);
	if ((rc == 0) &&
	    (req.get_ret() == 0)) {
	  if (req.matched) {
	    /* we need rgw object's key name equal to file name, if
	     * not return NULL */
	    if ((flags & RGWFileHandle::FLAG_EXACT_MATCH) &&
		!req.exact_matched) {
	      ldpp_dout_fmt(this, 15, "{}: stat leaf not exact match file name = {}",
			    __func__, path);
	      goto done;
	    }
	    fhr = lookup_fh(parent, path,
			    RGWFileHandle::FLAG_CREATE|
			    ((req.is_dir) ?
			      RGWFileHandle::FLAG_DIRECTORY :
			      RGWFileHandle::FLAG_NONE));
	    /* XXX we don't have an object--in general, there need not
	     * be one (just a path segment in some other object).  In
	     * actual leaf an object exists, but we'd need another round
	     * trip to get attrs */
	    if (get<0>(fhr)) {
	      /* for now use the parent object's mtime */
	      RGWFileHandle* rgw_fh = get<0>(fhr);
	      lock_guard guard(rgw_fh->mtx);
	      rgw_fh->set_mtime(parent->get_mtime());
	      auto* d = std::get_if<RGWFileHandle::directory>(
		&rgw_fh->variant_type);
	      if (d && dir_fd) {
		if (get<1>(fhr) & RGWFileHandle::FLAG_CREATE) {
		  rgw_fh->set_dir_stat({}, {});
		}
		if (! (get<1>(fhr) & RGWFileHandle::FLAG_CREATE) ||
		    ! no_dir_object) {
		  d->expire_attrs();
		}
	      }
	    }
	  }
	}
      }
      break;
      default:
	/* not reached */
	break;
      }
    }
  done:
    return fhr;
  } /* RGWLibFS::stat_leaf */

  int RGWLibFS::read(RGWFileHandle* rgw_fh, uint64_t offset, size_t length,
		     size_t* bytes_read, void* buffer, uint32_t flags)
  {
    if (! rgw_fh->is_file())
      return -EINVAL;

    if (rgw_fh->deleted())
      return -ESTALE;

    RGWReadRequest req(get_context(), user->clone(), rgw_fh, offset, length, buffer);

    int rc = g_rgwlib->get_fe()->execute_req(&req);
    if ((rc == 0) &&
        ((rc = req.get_ret()) == 0)) {
      lock_guard guard(rgw_fh->mtx);
      rgw_fh->set_atime(real_clock::to_timespec(real_clock::now()));
      *bytes_read = req.nread;
    }

    return rc;
  }

  int RGWLibFS::readlink(RGWFileHandle* rgw_fh, uint64_t offset, size_t length,
                     size_t* bytes_read, void* buffer, uint32_t flags)
  {
    if (! rgw_fh->is_link())
      return -EINVAL;

    if (rgw_fh->deleted())
      return -ESTALE;

    RGWReadRequest req(get_context(), user->clone(), rgw_fh, offset, length, buffer);

    int rc = g_rgwlib->get_fe()->execute_req(&req);
    if ((rc == 0) &&
        ((rc = req.get_ret()) == 0)) {
      lock_guard guard(rgw_fh->mtx);
      rgw_fh->set_atime(real_clock::to_timespec(real_clock::now()));
      *bytes_read = req.nread;
    }

    return rc;
  }

  int RGWLibFS::unlink(RGWFileHandle* rgw_fh, const char* name, uint32_t flags,
		       const struct rgw_call_ctx* ctx,
		       const rgw::sal::FSIORenameUnlink* rename)
  {
    int rc = 0;
    BucketStats bs;
    RGWFileHandle* parent = nullptr;
    RGWFileHandle* bkt_fh = nullptr;
    /* the global record's finalize:  what to return once mtx is released */
    bool fin_last_open{false};
    bool fin_drop_ref{false};

    if (unlikely(flags & RGWFileHandle::FLAG_UNLINK_THIS)) {
      /* LOCKED */
      parent = rgw_fh->get_parent();
    } else {
      /* atomicity */
      parent = rgw_fh;
      LookupFHResult fhr = lookup_fh(parent, name, RGWFileHandle::FLAG_LOCK);
      rgw_fh = get<0>(fhr);
      /* LOCKED */
    }

    if (parent->is_root()) {
      /* a bucket may have an object storing Unix attributes, check
       * for and delete it */
      LookupFHResult fhr;
      fhr = stat_bucket(parent, name, bs, (rgw_fh) ?
			RGWFileHandle::FLAG_LOCKED :
			RGWFileHandle::FLAG_NONE);
      bkt_fh = get<0>(fhr);
      if (unlikely(! bkt_fh)) {
	/* implies !rgw_fh, so also !LOCKED */
	return -ENOENT;
      }
      assert(rgw_fh);

      if (bs.num_entries > 1) {
	unref(bkt_fh); /* return stat_bucket ref */
	if (likely(!! rgw_fh)) { /* return lock and ref from
				  * lookup_fh (or caller in the
				  * special case of
				  * RGWFileHandle::FLAG_UNLINK_THIS) */
	  rgw_fh->mtx.unlock();
	  unref(rgw_fh);
	}
	return -ENOTEMPTY;
      } else {
	/* delete object w/key "<bucket>/" (uxattrs), if any */
	string oname{"/"};
	RGWDeleteObjRequest req(cct, user->clone(), bkt_fh->bucket_name(), oname);
	req.set_fsio_origin(mount_id);
	rc = g_rgwlib->get_fe()->execute_req(&req);
	/* don't care if ENOENT */
	unref(bkt_fh);
      }

      string bname{name};
      RGWDeleteBucketRequest req(cct, user->clone(), bname);
      rc = g_rgwlib->get_fe()->execute_req(&req);
      if (! rc) {
	rc = req.get_ret();
      }
    } else {
      /*
       * leaf object
       */
      if (! rgw_fh) {
	/* XXX for now, perform a hard lookup to deduce the type of
	 * object to be deleted ("foo" vs. "foo/")--also, ensures
	 * atomicity at this endpoint */
	struct rgw_file_handle *fh;
	rc = rgw_lookup(get_fs(), parent->get_fh(), name, &fh,
			nullptr /* st */, 0 /* mask */,
			RGW_LOOKUP_FLAG_NONE);
	if (!! rc)
	  return rc;

	/* rgw_fh ref+ */
	rgw_fh = get_rgwfh(fh);
	rgw_fh->mtx.lock(); /* LOCKED */
      }

      std::string oname = rgw_fh->relative_object_name();
      if (rgw_fh->is_dir()) {
	/* for the duration of our cache timer, trust positive
	 * child cache */
	if (rgw_fh->has_children()) {
	  rgw_fh->mtx.unlock();
	  unref(rgw_fh);
	  return(-ENOTEMPTY);
	}
	oname += "/";
      } else {
	/* a v3 write session ends before its object does:  discarded if the
	 * remover was its only writer, else published first (the writer-tag
	 * rules) */
	(void) rgw_fh->finalize_global_for_unlink(ctx ? ctx->client_tag : 0,
						  &fin_last_open,
						  &fin_drop_ref);
      }
      RGWDeleteObjRequest req(cct, user->clone(), parent->bucket_name(), oname);
      req.set_fsio_unlink();	/* the client's own removal hides the name */
      req.set_fsio_origin(mount_id);
      if (rename) {
	req.set_fsio_rename(rename);
      }
      rc = g_rgwlib->get_fe()->execute_req(&req);
      if (! rc) {
	rc = req.get_ret();
      }
    }

    /* the finalize above discarded a session whose create was never
     * published:  the discard removed the name, so the delete had nothing
     * left to remove */
    if ((rc == -ENOENT) && fin_drop_ref) {
      rc = 0;
    }

    /* ENOENT when raced with other s3 gateway */
    if (! rc || rc == -ENOENT) {
      // coverity[var_deref_op:SUPPRESS]
      rgw_fh->flags |= RGWFileHandle::FLAG_DELETED;
      /* open descriptors keep working;  a write they hold still
       * publishes at the last close, last writer wins (FSIO design §3.6) */
      rgw_fh->discard_shadow();
      fh_cache.remove(rgw_fh->fh.fh_hk.object, rgw_fh,
		      RGWFileHandle::FHCache::FLAG_LOCK);
    }

    if (! rc) {
      real_time t = real_clock::now();
      parent->set_mtime(real_clock::to_timespec(t));
      parent->set_ctime(real_clock::to_timespec(t));
    }

    rgw_fh->mtx.unlock();
    if (fin_last_open) {
      closed(rgw_fh);
    }
    if (fin_drop_ref) {
      unref(rgw_fh);
    }
    unref(rgw_fh);

    /* another gateway's client was granted a delegation since the caller's
     * fsio_reclaim_hold():  recalled, and the remove tried again */
    if (rc == -CLS_RGW_ERR_FSIO_DELEGATED) {
      (void) parent->fsio_reclaim_hold(name);
      rc = -EAGAIN;
    }
    return rc;
  } /* RGWLibFS::unlink */

  int RGWLibFS::rename(RGWFileHandle* src_fh, RGWFileHandle* dst_fh,
		       const char *_src_name, const char *_dst_name,
		       uint32_t flags, const struct rgw_call_ctx* ctx)

  {
    /* XXX initial implementation: try-copy, and delete if copy
     * succeeds */
    int rc = -EINVAL;
    real_time t;
    bool fin_published{false};
    bool fin_last_open{false};
    bool fin_drop_ref{false};

    std::string src_name{_src_name};
    std::string dst_name{_dst_name};

    /* atomicity */
    LookupFHResult fhr = lookup_fh(src_fh, _src_name, RGWFileHandle::FLAG_LOCK);
    RGWFileHandle* rgw_fh = get<0>(fhr);

    /* should not happen */
    if (! rgw_fh) {
      ldpp_dout_fmt(this, 0, "{} BUG no such src renaming path={}", __func__,
		    src_name);
      goto out;
    }

    /* forbid renaming of directories (unreasonable at scale) */
    if (rgw_fh->is_dir()) {
      ldpp_dout_fmt(this, 12, "{} rejecting attempt to rename directory path={}",
		    __func__, rgw_fh->full_object_name());
      rc = -EPERM;
      goto unlock;
    }

    /* inflight/fsio-rename.md P-2.2:  onto itself, nothing to do (the copy
     * would copy the file onto itself and the delete remove it) */
    if (src_fh == dst_fh && src_name == dst_name) {
      rc = 0;
      goto unlock;
    }

    /* forbid renaming files open for writing (design 6.3);  a reader does
     * not block it (Z27, P-2.3) where FSIO serves the bucket, whose hold
     * leaves readers their content */
    if (rgw_fh->is_open()) {
      const bool fsio = [&] {
	const DoutPrefix dp(cct, dout_subsys, "rgw rename: ");
	std::unique_ptr<rgw::sal::Bucket> b;
	return g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(user->get_tenant(), src_fh->bucket_name()),
	  &b, null_yield) == 0 && fsio_driver(b.get());
      }();
      /* design 6.3 (T15(k)):  a v3 session the renamer alone wrote is
       * published now, as its idle finalize would, and then renamed */
      if (fsio && rgw_fh->global_sole_writer_is(ctx ? ctx->client_tag : 0)) {
	fin_published = true;
	if (int r = rgw_fh->finalize_global(RGW_CLOSE_FLAG_NONE, 0, false,
					    &fin_last_open, &fin_drop_ref);
	    r < 0) {
	  rc = r;
	  goto unlock;
	}
      }
      if (rgw_fh->has_write_open() || ! fsio) {
	ldpp_dout_fmt(this, 12, "{} rejecting attempt to rename open file path={}",
		      __func__, rgw_fh->full_object_name());
	rc = -EPERM;
	goto unlock;
      }
    }

    t = real_clock::now();

    /* Try a real move first.
     *
     * A driver whose namespace is a filesystem can move the name and its
     * version history without copying data, so the cost does not scale with
     * object size and the object keeps its inode, etag and version ids.
     * -ENOTSUP means the driver cannot, and the copy-and-delete below runs
     * unchanged -- which is the path rados takes.
     *
     * This calls the SAL directly rather than through an op, so it does not
     * run the op layer's verify_permissions() as RGWCopyObjRequest does.
     * For librgw the mount is authenticated as one user and the export is
     * the authorization boundary;  noted because it is a real difference
     * from the fallback path rather than an oversight. */
    {
      auto* driver = g_rgwlib->get_driver();
      const DoutPrefix dp(cct, dout_subsys, "rgw rename: ");
      std::string src_obj_name =
	src_fh->format_child_name(src_name, false /* is_dir */);
      std::string dst_obj_name =
	dst_fh->format_child_name(dst_name, false /* is_dir */);

      std::unique_ptr<rgw::sal::Bucket> sal_src, sal_dst;
      int sr = driver->load_bucket(
	&dp, rgw_bucket(user->get_tenant(), src_fh->bucket_name()),
	&sal_src, null_yield);
      if (sr == 0) {
	sr = driver->load_bucket(
	  &dp, rgw_bucket(user->get_tenant(), dst_fh->bucket_name()),
	  &sal_dst, null_yield);
      }
      if (sr == 0) {
	auto sal_obj = sal_src->get_object(rgw_obj_key(src_obj_name));
	uint32_t sal_flags = rgw::sal::Object::FLAG_RENAME_NONE;
	if (flags & RGW_RENAME_FLAG_SLICE_VERSIONS) {
	  sal_flags |= rgw::sal::Object::FLAG_SLICE_VERSIONS;
	}
	sr = sal_obj->rename(&dp, null_yield, sal_dst.get(),
			     rgw_obj_key(dst_obj_name), sal_flags);
      }

      if (sr == 0) {
	/* Re-key the handle rather than evict it.  release_evict() would
	 * surrender the sentinel reference and force a retire cycle;  the
	 * handle is still live and correct, only its name is wrong, so move
	 * it.  name and fhk are marked const-by-convention in the class
	 * because they are the cache key -- this is the exception, and the
	 * one place it is sanctioned. */
	fh_key old_fhk = rgw_fh->fhk;
	fh_key new_fhk = dst_fh->make_fhk(dst_name);
	fh_cache.remove(old_fhk.fh_hk.object, rgw_fh,
			RGWFileHandle::FHCache::FLAG_LOCK);
	rgw_fh->fhk = new_fhk;
	rgw_fh->name = dst_name;
	rgw_fh->parent = dst_fh;
	rgw_fh->bucket = dst_fh->is_bucket() ? dst_fh : dst_fh->bucket;
	fh_cache.insert(new_fhk.fh_hk.object, rgw_fh,
			RGWFileHandle::FHCache::FLAG_LOCK);

	/* The client's filehandle is a hash of the old path and now names
	 * nothing -- re-keying repairs our bookkeeping, not the client's.
	 * Tell the consumer to drop it. */
	rgw_fh->invalidate();

	/* both directories changed;  a Linux client watches the change
	 * attribute to decide when to re-resolve */
	dst_fh->set_times(t);
	src_fh->set_times(t);

	ldpp_dout_fmt(&dp, 12, "{} moved {}/{} -> {}/{}", __func__,
		      src_fh->full_object_name(), src_name,
		      dst_fh->full_object_name(), dst_name);
	rc = 0;
	goto unlock;
      }
      if (sr != -ENOTSUP) {
	rc = sr;
	goto unlock;
      }
      /* driver cannot move a name;  fall through */
    }

    /* inflight/fsio-rename.md P-2, P-3:  where FSIO serves both buckets,
     * alike in versioning, its steps;  -ENOTSUP from them, today's copy
     * and delete below */
    if (int fr = fsio_rename(rgw_fh, src_fh, dst_fh, src_name, dst_name, t);
	fr != -ENOTSUP) {
      rc = fr;			/* !LOCKED, -ref:  the steps' unlink, or theirs */
      goto out;
    }

    for (int ix : {0, 1}) {
      switch (ix) {
      case 0:
      {
	RGWCopyObjRequest req(cct, user->clone(), src_fh, dst_fh, src_name, dst_name);
	req.set_fsio_origin(mount_id);
	/* not `rc':  a local of that name here shadowed the function's, so a
	 * failed copy returned rename()'s initial -EINVAL and the real errno
	 * was visible only at debug_rgw=1 */
	int crc = g_rgwlib->get_fe()->execute_req(&req);
	if ((crc != 0) ||
	    ((crc = req.get_ret()) != 0)) {
	  rc = crc;
	  ldpp_dout_fmt(this, 1, "{} rename step 0 failed src={} {} dst={} {} rc {}",
			__func__, src_fh->full_object_name(), src_name,
			dst_fh->full_object_name(), dst_name, rc);
	  goto unlock;
	}
	ldpp_dout_fmt(this, 12, "{} rename step 0 success src={} {} dst={} {} rc {}",
		      __func__, src_fh->full_object_name(), src_name,
		      dst_fh->full_object_name(), dst_name, crc);
	/* update dst change id */
	dst_fh->set_times(t);
      }
      break;
      case 1:
      {
	rc = this->unlink(rgw_fh /* LOCKED */, _src_name,
			  RGWFileHandle::FLAG_UNLINK_THIS);
	/* !LOCKED, -ref */
	if (! rc) {
	  ldpp_dout_fmt(this, 12, "{} rename step 1 success src={} {} dst={} {} rc {}",
			__func__, src_fh->full_object_name(), src_name,
			dst_fh->full_object_name(), dst_name, rc);
	  /* update src change id */
	  src_fh->set_times(t);
	} else {
	  ldpp_dout_fmt(this, 1, "{} rename step 1 failed src={} {} dst={} {} rc {}",
			__func__, src_fh->full_object_name(), src_name,
			dst_fh->full_object_name(), dst_name, rc);
	}
      }
      goto out;
      default:
	ceph_abort();
      } /* switch */
    } /* ix */
  unlock:
    rgw_fh->mtx.unlock(); /* !LOCKED */
    unref(rgw_fh); /* -ref */

  out:
    /* the publish's record references, which keep rgw_fh alive;  a renamed
     * source's name is gone, so only a failed rename sends its update */
    if (fin_published && (rc != 0)) {
      rgw_fh->publish_update();		// A.6
    }
    if (fin_last_open) {
      closed(rgw_fh);
    }
    if (fin_drop_ref) {
      unref(rgw_fh);
    }
    return rc;
  } /* RGWLibFS::rename */

  void RGWLibFS::inject_delay(std::string_view pattern)
  {
    if (cct->_conf->rgw_inject_delay_sec > 0 &&
	std::string_view(cct->_conf->rgw_inject_delay_pattern) == pattern) {
      std::this_thread::sleep_for(
	ceph::make_timespan(cct->_conf->rgw_inject_delay_sec));
    }
  }

  /* inflight/fsio-rename.md P-3, unversioned:  the hold, the copy guarded
   * on the destination its renamer read before the hold (Q5), the unlink
   * guarded on the hold and the copy's source (P-7, Q4), the release.
   * rgw_fh LOCKED;  on any return but -ENOTSUP it is unlocked and its
   * reference returned */
  int RGWLibFS::fsio_rename(RGWFileHandle* rgw_fh, RGWFileHandle* src_fh,
			    RGWFileHandle* dst_fh, const std::string& src_name,
			    const std::string& dst_name, real_time t)
  {
    const DoutPrefix dp(cct, dout_subsys, "rgw rename: ");
    auto* driver = g_rgwlib->get_driver();
    std::unique_ptr<rgw::sal::Bucket> sb, db;
    if (driver->load_bucket(&dp, rgw_bucket(user->get_tenant(),
					     src_fh->bucket_name()),
			    &sb, null_yield) < 0 ||
	driver->load_bucket(&dp, rgw_bucket(user->get_tenant(),
					     dst_fh->bucket_name()),
			    &db, null_yield) < 0) {
      return -ENOTSUP;
    }
    auto* fd = fsio_driver(sb.get());
    /* P-9:  the source bucket's driver;  the destination FSIO-served too,
     * its versioning the same */
    if (! fd || ! fsio_driver(db.get()) ||
	sb->versioned() != db->versioned()) {
      return -ENOTSUP;
    }
    const rgw_obj_key src_key{src_fh->format_child_name(src_name, false)};
    const rgw_obj_key dst_key{dst_fh->format_child_name(dst_name, false)};
    if (int r = fd->rename(&dp, src_key, db.get(), dst_key); r != -ENOTSUP) {
      if (r == 0) {
	dst_fh->set_times(t);
	src_fh->set_times(t);
      }
      rgw_fh->mtx.unlock();
      unref(rgw_fh);
      return r;
    }
    auto renamer = fd->renamer(&dp, src_key);
    if (! renamer) {
      return -ENOTSUP;
    }
    /* P-3.4:  the destination's ID tag before the hold;  absent (or a
     * tracking-only head, absent to S3), none */
    rgw::sal::FSIORenameCopy copy;
    if (db->versioned()) {
      /* 3b, V-4:  its current version, which the copy's link requires */
      if (int r = fsio_driver(db.get())->rename_destination(&dp, dst_key, &copy);
	  r < 0) {
	if (r == -ENOTSUP) {
	  return r;
	}
	rgw_fh->mtx.unlock();
	unref(rgw_fh);
	return r;
      }
    } else {
      auto dobj = db->get_object(dst_key);
      if (int r = dobj->load_obj_state(&dp, null_yield); r < 0 && r != -ENOENT) {
	rgw_fh->mtx.unlock();
	unref(rgw_fh);
	return r == -ENOTSUP ? -EIO : r;
      }
      if (dobj->exists()) {
	if (auto i = dobj->get_attrs().find(RGW_ATTR_ID_TAG);
	    i != dobj->get_attrs().end()) {
	  copy.dst_id_tag = i->second;
	}
      }
    }
    if (int r = renamer->rename_hold(&dp); r < 0) {
      if (r == -ENOTSUP) {
	return r;			/* versioned (Q6):  the caller's path */
      }
      rgw_fh->mtx.unlock();
      unref(rgw_fh);
      return r;
    }
    /* for testing:  hold the rename after its hold, before its copy */
    inject_delay("delay_rename_copy");
    int rc = 0;
    {
      RGWCopyObjRequest req(cct, user->clone(), src_fh, dst_fh, src_name,
			    dst_name);
      req.set_fsio_origin(mount_id);
      req.set_fsio_rename(&copy);
      rc = g_rgwlib->get_fe()->execute_req(&req);
      if (! rc) {
	rc = req.get_ret();
      }
    }
    if (rc < 0) {
      /* Q5:  the destination not the one read before the hold:  the
       * rename fails, the source in place, not retried (DECISIONS
       * 2026-12-23) */
      ldpp_dout_fmt(&dp, 1, "{} copy failed src={} {} dst={} {} rc {}",
		    __func__, src_fh->full_object_name(), src_name,
		    dst_fh->full_object_name(), dst_name, rc);
      if (rc == -ECANCELED || rc == -EEXIST ||
	  rc == -CLS_RGW_ERR_FSIO_RETARGET) {
	rc = -EAGAIN;
      }
      (void) renamer->rename_release(&dp);
      rgw_fh->mtx.unlock();
      unref(rgw_fh);
      return rc;
    }
    dst_fh->set_times(t);
    /* for testing:  hold the rename after its copy, before its unlink */
    inject_delay("delay_rename_unlink");
    rgw::sal::FSIORenameUnlink un;
    renamer->rename_unlink(&un);
    un.src_id_tag = copy.src_id_tag;
    un.src_instance = copy.src_instance;
    rc = this->unlink(rgw_fh /* LOCKED */, src_name.c_str(),
		      RGWFileHandle::FLAG_UNLINK_THIS, nullptr, &un);
    /* !LOCKED, -ref */
    if (rc == -ENOENT) {
      rc = 0;			/* P-3.5:  the source deleted after the copy */
    } else if (rc == -ERR_FSIO_CONFLICT || rc == -CLS_RGW_ERR_FSIO_RETARGET) {
      rc = -EAGAIN;		/* P-7, V-3:  the hold or the copy's source gone */
    }
    if (rc == 0) {
      src_fh->set_times(t);
    } else {
      ldpp_dout_fmt(&dp, 1, "{} unlink failed src={} {} dst={} {} rc {}",
		    __func__, src_fh->full_object_name(), src_name,
		    dst_fh->full_object_name(), dst_name, rc);
    }
    (void) renamer->rename_release(&dp);
    return rc;
  } /* RGWLibFS::fsio_rename */

  MkObjResult RGWLibFS::mkdir(RGWFileHandle* parent, const char *name,
			      struct stat *st, uint32_t mask, uint32_t flags)
  {
    int rc, rc2;
    rgw_file_handle *lfh;

    rc = rgw_lookup(get_fs(), parent->get_fh(), name, &lfh,
		    nullptr /* st */, 0 /* mask */,
		    RGW_LOOKUP_FLAG_NONE);
    if (! rc) {
      /* conflict! */
      rc = rgw_fh_rele(get_fs(), lfh, RGW_FH_RELE_FLAG_NONE);
      // ignore return code
      return MkObjResult{nullptr, -EEXIST};
    }

    /* for testing: hold the mkdir after its lookup and before its put, no
     * handle locked */
    if (get_context()->_conf->rgw_inject_delay_sec > 0 &&
	std::string_view(get_context()->_conf->rgw_inject_delay_pattern) ==
	"delay_mkdir_put") {
      std::this_thread::sleep_for(
	ceph::make_timespan(get_context()->_conf->rgw_inject_delay_sec));
    }

    MkObjResult mkr{nullptr, -EINVAL};
    LookupFHResult fhr;
    RGWFileHandle* rgw_fh = nullptr;
    buffer::list ux_key, ux_attrs;

    fhr = lookup_fh(parent, name,
		    RGWFileHandle::FLAG_CREATE|
		    RGWFileHandle::FLAG_DIRECTORY|
		    RGWFileHandle::FLAG_LOCK);
    rgw_fh = get<0>(fhr);
    if (rgw_fh) {
      rgw_fh->create_stat(st, mask);
      rgw_fh->set_times(real_clock::now());
      /* save attrs */
      rgw_fh->encode_attrs(ux_key, ux_attrs);
      if (st)
        rgw_fh->stat(st, RGWFileHandle::FLAG_LOCKED);
      get<0>(mkr) = rgw_fh;
    } else {
      get<1>(mkr) = -EIO;
      return mkr;
    }

    if (parent->is_root()) {
      /* bucket */
      string bname{name};
      /* enforce S3 name restrictions */
      rc = valid_fs_bucket_name(bname);
      if (rc != 0) {
	rgw_fh->flags |= RGWFileHandle::FLAG_DELETED;
	fh_cache.remove(rgw_fh->fh.fh_hk.object, rgw_fh,
			RGWFileHandle::FHCache::FLAG_LOCK);
	rgw_fh->mtx.unlock();
	unref(rgw_fh);
	get<0>(mkr) = nullptr;
	get<1>(mkr) = rc;
	return mkr;
      }

      RGWCreateBucketRequest req(get_context(), user->clone(), bname);

      /* save attrs */
      req.emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
      req.emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));

      rc = g_rgwlib->get_fe()->execute_req(&req);
      rc2 = req.get_ret();
    } else {
      /* create an object representing the directory */
      buffer::list bl;
      string dir_name = parent->format_child_name(name, true);

      /* need valid S3 name (characters, length <= 1024, etc) */
      rc = valid_fs_object_name(dir_name);
      if (rc != 0) {
	rgw_fh->flags |= RGWFileHandle::FLAG_DELETED;
	fh_cache.remove(rgw_fh->fh.fh_hk.object, rgw_fh,
			RGWFileHandle::FHCache::FLAG_LOCK);
	rgw_fh->mtx.unlock();
	unref(rgw_fh);
	get<0>(mkr) = nullptr;
	get<1>(mkr) = rc;
	return mkr;
      }

      RGWPutObjRequest req(get_context(), user->clone(), parent->bucket_name(), dir_name, bl);
      /* the directory's object only if absent:  a cut-off gateway's put,
       * landing after the client's retried mkdir, would reset what was
       * set on it since (DECISIONS 2026-12-23) */
      req.create_only = true;

      /* save attrs:  the fields, where the driver changes them in place */
      const DoutPrefix dp(cct, dout_subsys, "rgw mkdir: ");
      std::unique_ptr<rgw::sal::Bucket> b;
      if (g_rgwlib->get_driver()->load_bucket(
	    &dp, rgw_bucket(user->get_tenant(), parent->bucket_name()), &b,
	    null_yield) == 0 && fsio_in_place_driver(&dp, b.get())) {
	namespace uf = rgw::unix_fields;
	auto put = [&req](std::string_view k, const std::string& v) {
	  buffer::list f;
	  f.append(v);
	  req.emplace_attr(std::string{k}, std::move(f));
	};
	put(uf::FILE_OWNER, uf::format_id(rgw_fh->state.owner_uid));
	put(uf::FILE_GROUP, uf::format_id(rgw_fh->state.owner_gid));
	put(uf::FILE_PERMISSIONS,
	    uf::format_permissions(rgw_fh->state.unix_mode));
      } else {
	req.emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
	req.emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));
      }

      rc = g_rgwlib->get_fe()->execute_req(&req);
      rc2 = req.get_ret();
      if (rc2 == -ERR_PRECONDITION_FAILED) {
	rc2 = -EEXIST;
      }
    }

    if (! ((rc == 0) &&
	   (rc2 == 0))) {
      /* op failed */
      rgw_fh->flags |= RGWFileHandle::FLAG_DELETED;
      rgw_fh->mtx.unlock(); /* !LOCKED */
      unref(rgw_fh);
      get<0>(mkr) = nullptr;
      /* fixup rc */
      if (!rc)
	rc = rc2;
    } else {
      real_time t = real_clock::now();
      parent->set_mtime(real_clock::to_timespec(t));
      parent->set_ctime(real_clock::to_timespec(t));
      rgw_fh->mtx.unlock(); /* !LOCKED */
    }

    get<1>(mkr) = rc;

    return mkr;
  } /* RGWLibFS::mkdir */

  MkObjResult RGWLibFS::create(RGWFileHandle* parent, const char *name,
			      struct stat *st, uint32_t mask, uint32_t flags)
  {
    int rc, rc2;

    using std::get;

    rgw_file_handle *lfh;
    rc = rgw_lookup(get_fs(), parent->get_fh(), name, &lfh,
		    nullptr /* st */, 0 /* mask */,
		    RGW_LOOKUP_FLAG_NONE);
    if (! rc) {
      /* conflict! */
      rc = rgw_fh_rele(get_fs(), lfh, RGW_FH_RELE_FLAG_NONE);
      // ignore return code
      return MkObjResult{nullptr, -EEXIST};
    }

    /* expand and check name */
    std::string obj_name = parent->format_child_name(name, false);
    rc = valid_fs_object_name(obj_name);
    if (rc != 0) {
      return MkObjResult{nullptr, rc};
    }

    /* create it */
    buffer::list bl;
    RGWPutObjRequest req(cct, user->clone(), parent->bucket_name(), obj_name, bl);
    MkObjResult mkr{nullptr, -EINVAL};

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();

    if ((rc == 0) &&
	(rc2 == 0)) {
      /* XXX atomicity */
      LookupFHResult fhr = lookup_fh(parent, name, RGWFileHandle::FLAG_CREATE |
                                                   RGWFileHandle::FLAG_LOCK);
      RGWFileHandle* rgw_fh = get<0>(fhr);
      if (rgw_fh) {
	if (get<1>(fhr) & RGWFileHandle::FLAG_CREATE) {
	  /* fill in stat data */
	  real_time t = real_clock::now();
	  rgw_fh->create_stat(st, mask);
	  rgw_fh->set_times(t);

	  parent->set_mtime(real_clock::to_timespec(t));
	  parent->set_ctime(real_clock::to_timespec(t));
	}
        if (st)
	  (void) rgw_fh->stat(st, RGWFileHandle::FLAG_LOCKED);

	{
	  auto p_etag = req.get_attr(RGW_ATTR_ETAG);
	  auto p_acl = req.get_attr(RGW_ATTR_ACL);
	  if (p_etag) {
	    rgw_fh->set_etag(*p_etag);
	  }
	  if (p_acl) {
	    rgw_fh->set_acls(*p_acl);
	  }
	}

	get<0>(mkr) = rgw_fh;
	rgw_fh->file_ondisk_version = 0; // inital version
	rgw_fh->mtx.unlock();
      } else
	rc = -EIO;
    }

    get<1>(mkr) = rc;
   
    /* case like : quota exceed will be considered as fail too*/
    if(rc2 < 0)
       get<1>(mkr) = rc2;

    return mkr;
  } /* RGWLibFS::create */

  MkObjResult RGWLibFS::symlink(RGWFileHandle* parent, const char *name,
            const char* link_path, struct stat *st, uint32_t mask, uint32_t flags)
  {
    int rc, rc2;

    using std::get;

    rgw_file_handle *lfh;
    rc = rgw_lookup(get_fs(), parent->get_fh(), name, &lfh,
		    nullptr /* st */, 0 /* mask */,
                    RGW_LOOKUP_FLAG_NONE);
    if (! rc) {
      /* conflict! */
      rc = rgw_fh_rele(get_fs(), lfh, RGW_FH_RELE_FLAG_NONE);
      // ignore return code
      return MkObjResult{nullptr, -EEXIST};
    }

    MkObjResult mkr{nullptr, -EINVAL};
    LookupFHResult fhr;
    RGWFileHandle* rgw_fh = nullptr;
    buffer::list ux_key, ux_attrs;

    fhr = lookup_fh(parent, name,
      RGWFileHandle::FLAG_CREATE|
      RGWFileHandle::FLAG_SYMBOLIC_LINK|
      RGWFileHandle::FLAG_LOCK);
    rgw_fh = get<0>(fhr);
    if (rgw_fh) {
      rgw_fh->create_stat(st, mask);
      rgw_fh->set_times(real_clock::now());
      /* save attrs */
      rgw_fh->encode_attrs(ux_key, ux_attrs);
      if (st)
        rgw_fh->stat(st);
      get<0>(mkr) = rgw_fh;
    } else {
      get<1>(mkr) = -EIO;
      return mkr;
    }

    /* need valid S3 name (characters, length <= 1024, etc) */
    rc = valid_fs_object_name(name);
    if (rc != 0) {
      rgw_fh->flags |= RGWFileHandle::FLAG_DELETED;
      fh_cache.remove(rgw_fh->fh.fh_hk.object, rgw_fh,
        RGWFileHandle::FHCache::FLAG_LOCK);
      rgw_fh->mtx.unlock();
      unref(rgw_fh);
      get<0>(mkr) = nullptr;
      get<1>(mkr) = rc;
      return mkr;
    }

    string obj_name = std::string(name);
    /* create an object representing the directory */
    buffer::list bl;

    /* XXXX */
#if 0
    bl.push_back(
      buffer::create_static(len, static_cast<char*>(buffer)));
#else

    bl.push_back(
      buffer::copy(link_path, strlen(link_path)));
#endif

    RGWPutObjRequest req(get_context(), user->clone(), parent->bucket_name(), obj_name, bl);

    /* save attrs */
    req.emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
    req.emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();
    if (! ((rc == 0) &&
        (rc2 == 0))) {
      /* op failed */
      rgw_fh->flags |= RGWFileHandle::FLAG_DELETED;
      rgw_fh->mtx.unlock(); /* !LOCKED */
      unref(rgw_fh);
      get<0>(mkr) = nullptr;
      /* fixup rc */
      if (!rc)
        rc = rc2;
    } else {
      real_time t = real_clock::now();
      parent->set_mtime(real_clock::to_timespec(t));
      parent->set_ctime(real_clock::to_timespec(t));
      rgw_fh->mtx.unlock(); /* !LOCKED */
    }

    get<1>(mkr) = rc;

    return mkr;
  } /* RGWLibFS::symlink */

  int RGWLibFS::getattr(RGWFileHandle* rgw_fh, struct stat* st,
			 uint64_t* change)
  {
    int r = getattr_stat(rgw_fh, st);
    if (r == 0) {
      lock_guard guard(rgw_fh->mtx);
      const uint64_t c = rgw_fh->fsio_report(st);
      ldout_fmt(get_context(), 10, "{}: {} change {} size {} mtime {}.{:09}",
		__func__, rgw_fh->object_name(), c, st->st_size,
		st->st_mtim.tv_sec, st->st_mtim.tv_nsec);
      if (change) {
	*change = c;
      }
    }
    return r;
  }

  void RGWLibFS::install_leaf(RGWFileHandle* rgw_fh, const struct stat& st,
			      const rgw::sal::FSIOView& view,
			      rgw::sal::Attrs& attrs)
  {
    if (view.valid) {
      /* §4.6:  the driver's identity and times, from the fields;
       * UNIX1 is the driver's to read */
      rgw_fh->set_fsio_stat(st, view);
      attrs.erase(RGW_ATTR_UNIX1);
    } else {
      rgw_fh->set_size(st.st_size);
      rgw_fh->set_times(st.st_mtim);
    }

    auto find_attr = [&attrs](const char* k) -> buffer::list* {
      auto it = attrs.find(k);
      return (it != attrs.end()) ? &(it->second) : nullptr;
    };
    auto ux_key = find_attr(RGW_ATTR_UNIX_KEY1);
    auto ux_attrs = find_attr(RGW_ATTR_UNIX1);
    auto p_etag = find_attr(RGW_ATTR_ETAG);
    auto p_acl = find_attr(RGW_ATTR_ACL);
    if (p_etag) {
      rgw_fh->set_etag(*p_etag);
    }
    if (p_acl) {
      rgw_fh->set_acls(*p_acl);
    }
    if (ux_key && ux_attrs) {
      [[maybe_unused]] DecodeAttrsResult dar =
	rgw_fh->decode_attrs(ux_key, ux_attrs);
    }
  }

  RGWFileHandle::file::AttrLookup RGWLibFS::lookup_attrs(
    const DoutPrefixProvider* dpp, RGWFileHandle* rgw_fh, bool by_name)
  {
    auto& f = std::get<RGWFileHandle::file>(rgw_fh->variant_type);
    unique_lock guard(rgw_fh->mtx);
    const std::shared_ptr<rgw::sal::Object::FSIOObject> live =
      by_name ? nullptr : f.fsio_hdl;
    const bool session = live && live->written({});
    while (f.lookups_over != f.lookups_begun) {
      rgw_fh->attrs_cond.wait(guard, [&f, n = f.lookups_begun] {
	return f.lookups_over >= n;
      });
      if (f.last_lookup.session == session) {
	return f.last_lookup;
      }
    }
    ++f.lookups_begun;
    RGWFileHandle::file::AttrLookup l;
    struct stat hst;
    rgw::sal::FSIOView view;
    rgw::sal::Attrs attrs;
    bool settled = false;
    static constexpr int passes = 4;	// each a change or invalidation between
    for (int pass = 0; pass < passes && ! settled; ++pass) {
      const uint64_t seq = f.inval_seq;
      /* a driver that keeps no view has its GETATTR read no more than the
       * stat, as before */
      const bool want_attrs = f.fsio_view.valid;
      guard.unlock();
      memset(&hst, 0, sizeof(hst));
      view = {};
      attrs.clear();
      std::unique_ptr<rgw::sal::Bucket> b;
      int r = g_rgwlib->get_driver()->load_bucket(
	dpp, rgw_bucket(user->get_tenant(), rgw_fh->bucket_name()), &b,
	null_yield);
      auto* fd = (r == 0) ? fsio_driver(b.get()) : nullptr;
      /* §4.7 rule 13, Z3:  while the handle writes, its session's view,
       * which an S3 write replacing the head does not change;  as its
       * xattrs (fgetattrs()) */
      r = (fd && live) ? live->stat_view(dpp, &hst, nullptr, &view, 0) :
	-ENOTSUP;
      l.session = r != -ENOTSUP;
      if (! l.session) {
	r = fd ? fd->stat_view(dpp, rgw_obj_key(rgw_fh->relative_object_name()),
			       &hst, want_attrs ? &attrs : nullptr, &view, 0) :
	  -ENOTSUP;
      }
      l.rc = r;
      l.served = fd != nullptr;
      l.dir = r == 0 && S_ISDIR(hst.st_mode);
      ldpp_dout_fmt(dpp, 10, "{} re-read {}:  {} size {} view {} by name {}",
		    rgw_fh->object_name(), rgw_fh->relative_object_name(), r,
		    hst.st_size, view.valid, ! l.session);
      inject_delay("delay_attrs_lookup");
      guard.lock();
      /* A.5:  an invalidation, or a change made here, since the read began:
       * it may be older than that, so read again */
      settled = f.inval_seq == seq;
    }
    if (l.rc == 0 && ! l.dir) {
      if (view.valid) {
	install_leaf(rgw_fh, hst, view, attrs);
      } else {
	rgw_fh->set_size(hst.st_size);
	rgw_fh->set_mtime(hst.st_mtim);
	rgw_fh->set_ctime(hst.st_ctim);
	rgw_fh->set_atime(hst.st_atim);
	f.attrs_read = ceph::mono_clock::now();
      }
    } else if (! l.served) {
      f.attrs_read = ceph::mono_clock::now();	// asked again past the bound
    } else if ((l.rc == -ENOENT || l.rc == -ENOTSUP) && f.fsio_hdl) {
      /* a name the instance still has open:  the attributes it has */
      f.attrs_read = ceph::mono_clock::now();
      f.removed = true;			// §4.7 rule 8
    }
    if (! settled) {
      f.attrs_read = {};		// used once, and read again
    }
    f.last_lookup = l;
    f.lookups_over = f.lookups_begun;
    rgw_fh->attrs_cond.notify_all();
    return l;
  }

  int RGWLibFS::getattr_stat(RGWFileHandle* rgw_fh, struct stat* st)
  {
    switch(rgw_fh->fh.fh_type) {
    case RGW_FS_TYPE_FILE:
    {
      if (rgw_fh->deleted())
	return -ESTALE;
    }
    break;
    default:
      break;
    };
    if (auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type)) {
      /* the gateway's live view, if it has the file open:  it answers
       * while the gateway writes, or once the name is gone (R6, as
       * clarified 2026-12-02);  otherwise the head */
      const std::shared_ptr<rgw::sal::Object::FSIOObject> live = f->fsio_hdl;
      bool writes, expired;
      {
	lock_guard guard(rgw_fh->mtx);
	writes = f->write_opens > 0;
	/* never read from the head (a handle a lookup made without a
	 * view):  due now;  and while cached attributes are untrusted
	 * (F12) */
	expired = ! fsio_trusted ||
	  ceph::mono_clock::now() - f->attrs_read >=
	  cct->_conf.get_val<std::chrono::seconds>(
	    "rgw_nfs_attr_revalidate_secs");
      }
      bool missing = false;
      ldout_fmt(cct, 10, "rgw getattr: {} due {} live {}",
		rgw_fh->object_name(), expired, !!live);
      if (expired) {
	/* the cached attributes are past their bound (§4.6 Freshness):
	 * the head */
	const DoutPrefix dp(cct, dout_subsys, "rgw getattr: ");
	const auto l = lookup_attrs(&dp, rgw_fh);
	if (l.rc < 0 && l.served) {
	  if (l.rc != -ENOENT && l.rc != -ENOTSUP) {
	    return l.rc;
	  }
	  /* stat_view()'s ENOTSUP is "the S3 op path's":  for a file, no
	   * object.  A name the instance still has open (a session an S3
	   * DELETE deferred) has the attributes it had */
	  if (! live) {
	    return -ESTALE;
	  }
	  missing = true;
	}
      }
      if (! (live && (writes || missing))) {
	return rgw_fh->stat(st, RGWFileHandle::FLAG_STAT_HEAD);
      }
      /* §4.7 rule 6 (2026-12-05):  a write open before its first write
       * follows the view once the gateway learns it moved -- here, so
       * the size reported is what the next READ returns.  Best effort:  a
       * failure reports what is bound */
      if (writes && live->before_first_write()) {
	bool due;
	{
	  lock_guard guard(rgw_fh->mtx);
	  due = f->view_changed;
	  f->view_changed = false;
	}
	if (due) {
	  const DoutPrefix dp(cct, dout_subsys, "rgw getattr: ");
	  if (int r = live->revalidate(&dp, 0); r < 0) {
	    ldpp_dout_fmt(&dp, 1, "{}:  revalidate at a GETATTR:  {}",
			  rgw_fh->object_name(), r);
	  }
	}
      }
      if (writes && live->written({})) {
	/* its writes, recorded or not, are fsio_report()'s to add, with the
	 * change value (§4.3a Part 2, item 5):  no read here */
	return rgw_fh->stat(st, RGWFileHandle::FLAG_STAT_HEAD);
      }
    }
    /* §4.6 Freshness:  a directory's owner and mode, past their bound */
    if (auto* d = std::get_if<RGWFileHandle::directory>(
	  &rgw_fh->variant_type);
	d && ! rgw_fh->is_root() && ! rgw_fh->is_bucket()) {
      bool expired;
      {
	lock_guard guard(rgw_fh->mtx);
	expired = ! fsio_trusted ||
	  ceph::mono_clock::now() - d->attrs_read >=
	  cct->_conf.get_val<std::chrono::seconds>(
	    "rgw_nfs_attr_revalidate_secs");
      }
      if (expired) {
	const DoutPrefix dp(cct, dout_subsys, "rgw getattr: ");
	if (int r = lookup_dir_attrs(&dp, rgw_fh); r < 0) {
	  return r;
	}
      }
    }
    /* if rgw_fh is a directory, mtime will be advanced */
    return rgw_fh->stat(st);
  } /* RGWLibFS::getattr */

  int RGWLibFS::lookup_dir_attrs(const DoutPrefixProvider* dpp,
				 RGWFileHandle* rgw_fh)
  {
    std::unique_ptr<rgw::sal::Bucket> b;
    int r = g_rgwlib->get_driver()->load_bucket(
      dpp, rgw_bucket(user->get_tenant(), rgw_fh->bucket_name()), &b,
      null_yield);
    if (r < 0) {
      return r;
    }
    auto* fd = fsio_in_place_driver(dpp, b.get());
    const rgw_obj_key key(rgw_fh->relative_object_name() + "/");
    unique_lock guard(rgw_fh->mtx);
    auto& d = std::get<RGWFileHandle::directory>(rgw_fh->variant_type);
    if (! fd) {
      d.attrs_read = ceph::mono_clock::now();	// asked again past the bound
      return 0;
    }
    struct stat st;
    rgw::sal::FSIOView view;
    bool settled = false;
    static constexpr int passes = 4;	// each a change or invalidation between
    for (int pass = 0; pass < passes && ! settled; ++pass) {
      const uint64_t seq = d.inval_seq;
      guard.unlock();
      memset(&st, 0, sizeof(st));
      view = {};
      r = fd->stat_view(dpp, key, &st, nullptr, &view, 0);
      guard.lock();
      settled = d.inval_seq == seq;
    }
    if (r == -ENOTSUP || r == -ENOENT) {
      st = {};				// no object:  the defaults
      view = {};
    } else if (r < 0) {
      return r;
    }
    rgw_fh->set_dir_stat(st, view);
    if (! settled) {
      d.attrs_read = {};		// used once, and read again
    }
    return 0;
  }

  int RGWLibFS::fsio_dir_change(RGWFileHandle* rgw_fh,
				const rgw::sal::FSIOAttrSet& set,
				unique_lock& guard)
  {
    const DoutPrefix dp(cct, dout_subsys, "rgw fsio_dir_change: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    int rc = g_rgwlib->get_driver()->load_bucket(
      &dp, rgw_bucket(user->get_tenant(), rgw_fh->bucket_name()), &b,
      null_yield);
    if (rc < 0) {
      return rc;
    }
    auto* fd = fsio_in_place_driver(&dp, b.get());
    if (! fd) {
      return -ENOTSUP;
    }
    if (! set.uid && ! set.gid && ! set.mode && ! set.atime) {
      return 0;				// its mtime is not a client's to set
    }
    auto& d = std::get<RGWFileHandle::directory>(rgw_fh->variant_type);
    const std::string obj_name = rgw_fh->relative_object_name() + "/";
    const rgw_obj_key key(obj_name);
    struct stat st{};
    static constexpr int tries = 3;	// its object made, or removed, between
    rc = -ENOENT;
    for (int t = 0; t < tries && rc == -ENOENT; ++t) {
      if (! d.fsio_view.valid) {
	rgw::sal::FSIOView view;
	rc = fd->stat_view(&dp, key, &st, nullptr, &view, 0);
	if (rc == -ENOTSUP || rc == -ENOENT) {
	  /* materialize it, with nothing set;  another may have since */
	  buffer::list bl;
	  RGWPutObjRequest req(get_context(), user->clone(),
			       rgw_fh->bucket_name(), obj_name, bl);
	  req.create_only = true;
	  rc = g_rgwlib->get_fe()->execute_req(&req);
	  if (rc == 0) {
	    rc = req.get_ret();
	  }
	  if (rc < 0 && rc != -ERR_PRECONDITION_FAILED) {
	    return rc;
	  }
	  view = {};
	  rc = fd->stat_view(&dp, key, &st, nullptr, &view, 0);
	  if (rc == -ENOTSUP) {
	    rc = -ENOENT;		// removed again
	  }
	}
	if (rc == -ENOENT) {
	  continue;
	}
	if (rc < 0) {
	  return rc;
	}
	d.fsio_view = view;
      }
      st = {};
      RGWFSIOSetAttrsRequest req(
	cct, user->clone(), rgw_fh->bucket_name(), obj_name,
	[&](const DoutPrefixProvider* rdp) {
	  return fd->setattrs(rdp, key, set, {}, nullptr, d.fsio_view, &st,
			      nullptr, 0);
	});
      rc = g_rgwlib->get_fe()->execute_req(&req);
      if (rc == 0) {
	rc = req.get_ret();
      }
      if (rc == -ENOENT) {
	d.fsio_view.valid = false;
      }
    }
    if (rc == -ECANCELED) {
      /* as a file's (§3.9 step 2):  the client checks and sends it again */
      d.fsio_view.valid = false;
      d.expire_attrs();
      guard.unlock();
      rgw_fh->invalidate();
      return -EAGAIN;
    }
    if (rc == -ERR_FSIO_BUSY) {
      return -EAGAIN;
    }
    if (rc == -ENOENT) {
      return -ESTALE;
    }
    if (rc == 0) {
      ++d.inval_seq;			// a read under way may be the older
      if (st.st_mode) {
	rgw_fh->set_dir_stat(st, d.fsio_view);
      } else {
	d.expire_attrs();		// made, but its re-read failed
      }
    }
    return rc;
  }

  int RGWLibFS::fsio_change(RGWFileHandle* rgw_fh,
			    const rgw::sal::FSIOAttrSet& set,
			    const std::set<std::string>& remove,
			    uint32_t flags, unique_lock& guard)
  {
    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
    if (! f) {
      return -ENOTSUP;
    }
    const DoutPrefix dp(cct, dout_subsys, "rgw fsio_change: ");
    std::unique_ptr<rgw::sal::Bucket> sal_bucket;
    int rc = g_rgwlib->get_driver()->load_bucket(
      &dp, rgw_bucket(user->get_tenant(), rgw_fh->bucket_name()),
      &sal_bucket, null_yield);
    if (rc < 0) {
      return rc;
    }
    auto* fd = fsio_driver(sal_bucket.get());
    if (! fd) {
      return -ENOTSUP;
    }
    const rgw_obj_key key(rgw_fh->relative_object_name());
    struct stat st;
    memset(&st, 0, sizeof(st));
    /* a handle no lookup gave a view (a create's, an open's):  its view
     * as of now, once */
    const bool empty = ! set.uid && ! set.gid && ! set.mode && ! set.mtime &&
      ! set.atime && set.xattrs.empty() && remove.empty();
    if (! empty && (! f->fsio_view.valid || f->view_refused)) {
      rgw::sal::FSIOView view;
      if (fd->stat_view(&dp, key, &st, nullptr, &view, 0) == 0 &&
	  view.valid) {
	f->fsio_view = view;
	f->view_refused = false;
      }
      memset(&st, 0, sizeof(st));
    }
    rc = f->fsio_hdl ?
      f->fsio_hdl->fsetattrs(&dp, set, remove, nullptr, f->fsio_view, &st,
			     nullptr, flags) :
      fd->setattrs(&dp, key, set, remove, nullptr, f->fsio_view, &st, nullptr,
		   flags);
    if (rc == -ENOTSUP && f->fsio_hdl) {
      rc = fd->setattrs(&dp, key, set, remove, nullptr, f->fsio_view, &st,
			nullptr, flags);
    }
    if (rc == -ECANCELED) {
      /* §3.9 step 2, A.3:  the handle's view is stale, and so are the
       * attributes ganesha checked this change against:  they expire,
       * up-call, and have the client resend */
      f->expire_attrs();
      f->view_refused = true;
      guard.unlock();
      rgw_fh->invalidate();
      return -EAGAIN;
    }
    if (rc == -ERR_FSIO_BUSY) {
      return -EAGAIN;			// a rename, or the mtime still racing
    }
    if (rc == -ENOENT) {
      return -ESTALE;			// §3.9 step 4, by handle
    }
    /* an empty change sends nothing and returns no stat (C4) */
    if (rc == 0 && ! empty && f->fsio_view.valid) {
      ++f->inval_seq;			// a read under way may be the older
      if (st.st_mode) {
	rgw_fh->set_fsio_stat(st, f->fsio_view);	// the post-change stat
      } else {
	f->expire_attrs();		// made, but its re-read failed
      }
    }
    return rc;
  }

  int RGWLibFS::setattr(RGWFileHandle* rgw_fh, struct stat* st, uint32_t mask,
			uint32_t flags)
  {
    int rc, rc2;
    buffer::list ux_key, ux_attrs;
    buffer::list etag = rgw_fh->get_etag();
    buffer::list acls = rgw_fh->get_acls();

    bool truncated{false};

    if ((mask & RGW_SETATTR_SIZE) && st && rgw_fh->is_file()) {
      if (int r = rgw_fh->fsio_reclaim_hold(); r < 0) {
	return r;			// §9 (R6, M2)
      }
      /* a size change is a data operation--apply it to the shadow
       * before the attribute pass (which takes rgw_fh->mtx) */
      rc = rgw_fh->truncate(st->st_size);
      if (!! rc) {
        return rc;
      }
      truncated = true;
    }

    unique_lock guard(rgw_fh->mtx);

    switch(rgw_fh->fh.fh_type) {
    case RGW_FS_TYPE_FILE:
    {
      if (rgw_fh->deleted())
	return -ESTALE;
    }
    break;
    default:
      if (unlikely(rgw_fh->is_root() || rgw_fh->is_bucket())) {
	/* treat buckets like immutable, namespace roots */
	return 0; /* it's not an error, we just won't do it */
      }
      break;
    };

    /* §3.9:  an FSIO-served file's change goes to the object in place,
     * open or not;  a size alone is the truncate's, done above.  The
     * handle's attributes change once it is made:  refused, a GETATTR would
     * report it */
    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
    const uint32_t attr_mask = mask & ~(RGW_SETATTR_SIZE | RGW_SETATTR_CTIME);
    if (f && rgw_fh->is_file() && attr_mask) {
      rgw::sal::FSIOAttrSet change;
      if (mask & RGW_SETATTR_UID) {
	change.uid = st->st_uid;
      }
      if (mask & RGW_SETATTR_GID) {
	change.gid = st->st_gid;
      }
      if (mask & RGW_SETATTR_MODE) {
	change.mode = st->st_mode | S_IFREG;	// as create_stat() ORs it
      }
      if (mask & RGW_SETATTR_MTIME) {
	change.mtime = real_clock::from_timespec(st->st_mtim);
      }
      if (mask & RGW_SETATTR_ATIME) {
	change.atime = real_clock::from_timespec(st->st_atim);
      }
      rc = fsio_change(rgw_fh, change, {}, 0, guard);
      if (rc != -ENOTSUP) {
	if (rc == 0 && ! f->fsio_view.valid) {
	  rgw_fh->create_stat(st, mask);	// no stat of it came back
	}
	return rc;
      }
    } else if (f && rgw_fh->is_file()) {
      /* C4:  an empty change sends nothing;  a driver that keeps its own
       * path (-ENOTSUP) takes it below */
      rc = fsio_change(rgw_fh, {}, {}, 0, guard);
      if (rc != -ENOTSUP) {
	if (rc == 0) {
	  rgw_fh->create_stat(st, mask);
	}
	return rc;
      }
    }

    if (std::holds_alternative<RGWFileHandle::directory>(
	  rgw_fh->variant_type)) {
      rgw::sal::FSIOAttrSet change;
      if (mask & RGW_SETATTR_UID) {
	change.uid = st->st_uid;
      }
      if (mask & RGW_SETATTR_GID) {
	change.gid = st->st_gid;
      }
      if (mask & RGW_SETATTR_MODE) {
	change.mode = (st->st_mode & ~S_IFMT) | S_IFDIR;
      }
      if (mask & RGW_SETATTR_ATIME) {
	change.atime = real_clock::from_timespec(st->st_atim);
      }
      rc = fsio_dir_change(rgw_fh, change, guard);
      if (rc != -ENOTSUP) {
	return rc;
      }
    }

    /* a directory's, or a driver's that has no change in place:  stored as
     * encoded from the handle's attributes, put back if that fails */
    const auto was = rgw_fh->state;
    bool stored = false;
    auto put_back = make_scope_guard([&] {
      if (! stored) {
	rgw_fh->state = was;
      }
    });
    rgw_fh->create_stat(st, mask);

    /* if FSIO handle is active, write attrs to the shadow */
    if (f && f->fsio_hdl) {
      rgw_fh->encode_attrs(ux_key, ux_attrs);
      rgw::sal::Attrs attrs;
      attrs[RGW_ATTR_UNIX_KEY1] = std::move(ux_key);
      attrs[RGW_ATTR_UNIX1] = std::move(ux_attrs);
      if (etag.length()) {
	attrs[RGW_ATTR_ETAG] = std::move(etag);
      }
      if (acls.length()) {
	attrs[RGW_ATTR_ACL] = std::move(acls);
      }
      const DoutPrefix adp(cct, dout_subsys, "rgw setattr: ");
      rc = f->fsio_hdl->fsetattrs(&adp, attrs, 0);
      if (rc == 0) {
	stored = true;
	rgw_fh->set_ctime(real_clock::to_timespec(real_clock::now()));
      }
      return rc;
    }

    string obj_name{rgw_fh->relative_object_name()};

    if (rgw_fh->is_dir() &&
	(likely(! rgw_fh->is_bucket()))) {
      obj_name += "/";
    }

    RGWSetAttrsRequest req(cct, user->clone(), rgw_fh->bucket_name(), obj_name);

    rgw_fh->encode_attrs(ux_key, ux_attrs);

    /* save attrs */
    req.emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
    req.emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));
    /* only write etag and acl when we have them--writing an empty
     * buffer::list over a good policy leaves it undecodable.  after a
     * truncate, publish() has already written an etag for the new
     * content, so the handle's cached one is stale as well */
    if ((! truncated) && etag.length()) {
      req.emplace_attr(RGW_ATTR_ETAG, std::move(etag));
    }
    if (acls.length()) {
      req.emplace_attr(RGW_ATTR_ACL, std::move(acls));
    }

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();

    if (rc == -ENOENT) {
      /* special case:  materialize placeholder dir */
      buffer::list bl;
      RGWPutObjRequest req(get_context(), user->clone(), rgw_fh->bucket_name(), obj_name, bl);

      rgw_fh->encode_attrs(ux_key, ux_attrs); /* because std::moved */

      /* save attrs */
      req.emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
      req.emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));

      rc = g_rgwlib->get_fe()->execute_req(&req);
      rc2 = req.get_ret();
    }

    if ((rc != 0) || (rc2 != 0)) {
      return -EIO;
    }

    stored = true;
    rgw_fh->set_ctime(real_clock::to_timespec(real_clock::now()));

    return 0;
  } /* RGWLibFS::setattr */

  /* RGW's own attributes under RGW_ATTR_META_PREFIX -- Swift's SLO
   * indicator, the website subdir marker -- are not user metadata:  NFS
   * may neither see nor set them */
  static inline bool is_internal_meta_key(std::string_view k) {
    return (k == RGW_ATTR_SLO_UINDICATOR) || (k == RGW_ATTR_SUBDIR_MARKER);
  }

  static inline std::string prefix_xattr_keystr(const rgw_xattrstr& key) {
    std::string keystr;
    keystr.reserve(sizeof(RGW_ATTR_META_PREFIX) + key.len);
    keystr += string{RGW_ATTR_META_PREFIX};
    keystr += string{key.val, key.len};
    return keystr;
  }

  static inline std::string_view unprefix_xattr_keystr(const std::string& key)
  {
    if (is_internal_meta_key(key)) {
      return std::string_view{""};
    }
    std::string_view svk{key};
    auto pos = svk.find(RGW_ATTR_META_PREFIX);
    if (pos == std::string_view::npos) {
      return std::string_view{""};
    } else if (pos == 0) {
      svk.remove_prefix(sizeof(RGW_ATTR_META_PREFIX)-1);
    }
    return svk;
  }

  int RGWLibFS::getxattrs(RGWFileHandle* rgw_fh, rgw_xattrlist *attrs,
			  rgw_getxattr_cb cb, void *cb_arg,
			  uint32_t flags)
  {
    /* cannot store on fs_root, should not on buckets? */
    if ((rgw_fh->is_bucket()) ||
	(rgw_fh->is_root()))  {
      return -EINVAL;
    }

    /* if FSIO handle is active, read xattrs from shadow */
    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
    if (f && f->fsio_hdl) {
      const DoutPrefix xdp(cct, dout_subsys, "rgw getxattrs: ");
      for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
	auto& xattr = attrs->xattrs[ix];
	auto ek = exposed_attr_key(xattr.key);
	std::string k = ek ? *ek : prefix_xattr_keystr(xattr.key);

	buffer::list bl;
	int rc = f->fsio_hdl->fgetattr(&xdp, k, bl, 0);
	if (rc < 0) {
	  continue;
	}

	std::string_view svk =
	  ek
	  ? std::string_view{xattr.key.val, xattr.key.len}
	  : unprefix_xattr_keystr(k);

	if (svk.empty()) {
	  continue;
	}

	/* FSIO's attribute calls return exact values, the driver having
	 * converted from its representation (§4.6):  librgw converts
	 * nothing */
	std::string val = bl.to_str();
	rgw_xattrstr xattr_k = { const_cast<char*>(svk.data()),
				  uint32_t(svk.length()) };
	rgw_xattrstr xattr_v = { const_cast<char*>(val.c_str()),
				  uint32_t(val.length()) };
	rgw_xattr xa = { xattr_k, xattr_v };
	rgw_xattrlist xattrlist = { &xa, 1 };

	cb(&xattrlist, cb_arg, RGW_GETXATTR_FLAG_NONE);
      }
      return 0;
    }

    int rc, rc2, rc3;
    string obj_name{rgw_fh->relative_object_name2()};

    RGWGetAttrsRequest req(cct, user->clone(), rgw_fh->bucket_name(), obj_name);

    for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
      auto& xattr = attrs->xattrs[ix];

      /* map exposed attr names to their keys, else prefix */
      auto ek = exposed_attr_key(xattr.key);
      std::string k = ek ? *ek : prefix_xattr_keystr(xattr.key);

      req.emplace_key(std::move(k));
    }

    if (ldlog_p1(get_context(), ceph_subsys_rgw, 15)) {
      ldpp_dout_fmt(this, 15, "{} get keys for: {} keys:", __func__,
		    rgw_fh->object_name());
      for (const auto& attr: req.get_attrs()) {
	ldpp_dout_fmt(this, 15, "\tkey: {}", attr.first);
      }
    }

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();
    rc3 = rc ? rc : rc2;

    /* call back w/xattr data */
    if (rc3 == 0) {
      const auto& attrs = req.get_attrs();
      for (const auto& attr : attrs) {

	if (!attr.second.has_value())
	  continue;

	const auto& k = attr.first;
	const auto& v = attr.second.value();

	/* return exposed attr keys as given, else unprefix --
	 * yes, we could have memoized the exposed check, but
	 * to be efficient it would need to be saved with
	 * RGWGetAttrs::attrs, I think */
	std::string_view svk =
	  is_exposed_attr(rgw_xattrstr{const_cast<char*>(k.c_str()),
				       uint32_t(k.length())})
	  ? exposed_attr_name(k)
	  : unprefix_xattr_keystr(k);

	/* skip entries not matching prefix */
	if (svk.empty())
	  continue;

	rgw_xattrstr xattr_k = { const_cast<char*>(svk.data()),
				 uint32_t(svk.length())};
	/* the terminator is representation, not value:  an S3 write
	 * stores one (rgw_get_request_metadata()), which the HTTP layer
	 * strips (rgw_sanitized_hdrval()), and so does this path;  FSIO's
	 * branch above gets exact values from the driver */
	std::string val = const_cast<buffer::list&>(v).to_str();
	if (!val.empty() && (val.back() == '\0')) {
	  val.pop_back();
	}
	rgw_xattrstr xattr_v = { const_cast<char*>(val.c_str()),
				 uint32_t(val.length()) };
	rgw_xattr xattr = { xattr_k, xattr_v };
	rgw_xattrlist xattrlist = { &xattr, 1 };

	cb(&xattrlist, cb_arg, RGW_GETXATTR_FLAG_NONE);
      }
    }

    return rc3;
  } /* RGWLibFS::getxattrs */

  int RGWLibFS::lsxattrs(
    RGWFileHandle* rgw_fh, rgw_xattrstr *filter_prefix, rgw_getxattr_cb cb,
    void *cb_arg, uint32_t flags)
  {
    /* cannot store on fs_root, should not on buckets? */
    if ((rgw_fh->is_bucket()) ||
	(rgw_fh->is_root()))  {
      return -EINVAL;
    }

    /* if FSIO handle is active, list xattrs from shadow */
    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
    if (f && f->fsio_hdl) {
      const DoutPrefix xdp(cct, dout_subsys, "rgw lsxattrs: ");
      rgw::sal::Attrs shadow_attrs;
      int rc = f->fsio_hdl->fgetattrs(&xdp, shadow_attrs, 0);
      if (rc < 0) {
	return rc;
      }
      for (const auto& [k, v] : shadow_attrs) {
	std::string_view svk =
	  is_exposed_attr(rgw_xattrstr{const_cast<char*>(k.c_str()),
				       uint32_t(k.length())})
	  ? exposed_attr_name(k)
	  : unprefix_xattr_keystr(k);

	/* the S3 Files identity is GETATTR's, not an xattr (§4.6) */
	if (svk.empty() || rgw::unix_fields::reserved_meta_name(svk)) {
	  continue;
	}

	rgw_xattrstr xattr_k = { const_cast<char*>(svk.data()),
				  uint32_t(svk.length()) };
	rgw_xattrstr xattr_v = { nullptr, 0 };
	rgw_xattr xattr = { xattr_k, xattr_v };
	rgw_xattrlist xattrlist = { &xattr, 1 };

	auto cbr = cb(&xattrlist, cb_arg, RGW_LSXATTR_FLAG_NONE);
	if (cbr & RGW_LSXATTR_FLAG_STOP) {
	  break;
	}
      }
      return 0;
    }

    int rc, rc2, rc3;
    string obj_name{rgw_fh->relative_object_name2()};

    RGWGetAttrsRequest req(cct, user->clone(), rgw_fh->bucket_name(), obj_name);

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();
    rc3 = rc ? rc : rc2;

    /* call back w/xattr data--check for eof */
    if (rc3 == 0) {
      const auto& keys = req.get_attrs();
      for (const auto& k : keys) {

	/* return exposed attrs by their names, else unprefix */
	std::string_view svk =
	  is_exposed_attr(rgw_xattrstr{const_cast<char*>(k.first.c_str()),
				       uint32_t(k.first.length())})
	  ? exposed_attr_name(k.first)
	  : unprefix_xattr_keystr(k.first);

	/* skip entries not matching prefix, and the S3 Files identity,
	 * which is GETATTR's (§4.6) */
	if (svk.empty() || rgw::unix_fields::reserved_meta_name(svk))
	  continue;

	rgw_xattrstr xattr_k = { const_cast<char*>(svk.data()),
				 uint32_t(svk.length())};
	rgw_xattrstr xattr_v = { nullptr, 0 };
	rgw_xattr xattr = { xattr_k, xattr_v };
	rgw_xattrlist xattrlist = { &xattr, 1 };

	auto cbr = cb(&xattrlist, cb_arg, RGW_LSXATTR_FLAG_NONE);
	if (cbr & RGW_LSXATTR_FLAG_STOP)
	  break;
      }
    }

    return rc3;
  } /* RGWLibFS::lsxattrs */

  int RGWLibFS::setxattrs(RGWFileHandle* rgw_fh, rgw_xattrlist *attrs,
			  uint32_t flags)
  {
    /* cannot store on fs_root, should not on buckets? */
    if ((rgw_fh->is_bucket()) ||
	(rgw_fh->is_root()))  {
      return -EINVAL;
    }

    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
    /* §3.9:  an FSIO-served file's xattrs, in place through the driver;
     * the S3 Files identity names reserved (§4.6) */
    if (f && rgw_fh->is_file()) {
      rgw::sal::FSIOAttrSet change;
      std::set<std::string> remove;
      bool skipped = false;
      for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
	auto& xattr = attrs->xattrs[ix];
	if (!(xattr.key.len > 0)) {
	  continue;
	}
	if (exposed_attr_key(xattr.key) ||
	    rgw::unix_fields::reserved_meta_name(
	      std::string_view{xattr.key.val, xattr.key.len})) {
	  skipped = true;
	  continue;
	}
	string k = prefix_xattr_keystr(xattr.key);
	if (is_internal_meta_key(k)) {
	  skipped = true;
	  continue;
	}
	buffer::list bl;
	bl.append(xattr.val.val, xattr.val.len);
	change.xattrs[k] = std::move(bl);
      }
      if (change.xattrs.empty()) {
	return skipped ? 0 : -EINVAL;
      }
      unique_lock guard(rgw_fh->mtx);
      int rc = fsio_change(rgw_fh, change, remove, 0, guard);
      if (rc != -ENOTSUP) {
	return rc;
      }
    }

    /* if FSIO handle is active, write xattrs to shadow */
    if (f && f->fsio_hdl) {
      const DoutPrefix xdp(cct, dout_subsys, "rgw setxattrs: ");
      for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
	auto& xattr = attrs->xattrs[ix];
	if (!(xattr.key.len > 0)) {
	  continue;
	}
	if (exposed_attr_key(xattr.key)) {
	  continue;
	}
	string k = prefix_xattr_keystr(xattr.key);
	if (is_internal_meta_key(k)) {
	  continue;
	}
	buffer::list bl;
	bl.append(xattr.val.val, xattr.val.len);
	int rc = f->fsio_hdl->fsetattr(&xdp, k, bl, 0);
	if (rc < 0) {
	  return rc;
	}
      }
      return 0;
    }

    int rc, rc2;
    string obj_name{rgw_fh->relative_object_name2()};

    RGWSetAttrsRequest req(cct, user->clone(), rgw_fh->bucket_name(), obj_name);
    bool skipped = false;

    for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
      auto& xattr = attrs->xattrs[ix];
      buffer::list attr_bl;
      /* don't allow storing at RGW_ATTR_META_PREFIX */
      if (! (xattr.key.len > 0))
	continue;

      /* skip any exposed attr:  not writable, and not failed, so the
       * rest of a batch is applied */
      if (exposed_attr_key(xattr.key)) {
	skipped = true;
	continue;
      }

      string k = prefix_xattr_keystr(xattr.key);
      if (is_internal_meta_key(k)) {
	skipped = true;
	continue;
      }
      attr_bl.append(xattr.val.val, xattr.val.len);
      req.emplace_attr(k.c_str(), std::move(attr_bl));
    }

    /* don't send null requests;  one made only of unwritable names
     * succeeds, as each such name does in a batch */
    if (! (req.get_attrs().size() > 0)) {
      return skipped ? 0 : -EINVAL;
    }

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();

    return (rc ? rc : rc2);
  } /* RGWLibFS::setxattrs */

  int RGWLibFS::rmxattrs(RGWFileHandle* rgw_fh, rgw_xattrlist* attrs,
			 uint32_t flags)
  {
    /* cannot store on fs_root, should not on buckets? */
    if ((rgw_fh->is_bucket()) ||
	(rgw_fh->is_root()))  {
      return -EINVAL;
    }

    auto* f = std::get_if<RGWFileHandle::file>(&rgw_fh->variant_type);
    /* §3.9:  an FSIO-served file's xattrs, removed in place */
    if (f && rgw_fh->is_file()) {
      rgw::sal::FSIOAttrSet change;
      std::set<std::string> remove;
      bool skipped = false;
      for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
	auto& xattr = attrs->xattrs[ix];
	if (!(xattr.key.len > 0)) {
	  continue;
	}
	if (exposed_attr_key(xattr.key) ||
	    rgw::unix_fields::reserved_meta_name(
	      std::string_view{xattr.key.val, xattr.key.len})) {
	  skipped = true;
	  continue;
	}
	string k = prefix_xattr_keystr(xattr.key);
	if (is_internal_meta_key(k)) {
	  skipped = true;
	  continue;
	}
	remove.insert(std::move(k));
      }
      if (remove.empty()) {
	return skipped ? 0 : -EINVAL;
      }
      unique_lock guard(rgw_fh->mtx);
      int rc = fsio_change(rgw_fh, change, remove, 0, guard);
      if (rc != -ENOTSUP) {
	return rc;
      }
    }

    /* if FSIO handle is active, remove xattrs from shadow */
    if (f && f->fsio_hdl) {
      const DoutPrefix xdp(cct, dout_subsys, "rgw rmxattrs: ");
      for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
	auto& xattr = attrs->xattrs[ix];
	if (!(xattr.key.len > 0)) {
	  continue;
	}
	if (exposed_attr_key(xattr.key)) {
	  continue;
	}
	string k = prefix_xattr_keystr(xattr.key);
	if (is_internal_meta_key(k)) {
	  continue;
	}
	int rc = f->fsio_hdl->fremovexattr(&xdp, k, 0);
	if (rc < 0 && rc != -ENODATA) {
	  return rc;
	}
      }
      return 0;
    }

    int rc, rc2;
    string obj_name{rgw_fh->relative_object_name2()};

    RGWRMAttrsRequest req(cct, user->clone(), rgw_fh->bucket_name(), obj_name);
    bool skipped = false;

    for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
      auto& xattr = attrs->xattrs[ix];
      /* don't allow storing at RGW_ATTR_META_PREFIX */
      if (! (xattr.key.len > 0)) {
	continue;
      }
      /* an exposed attr is not removable, and its name must not reach a
       * user-metadata key of the same spelling */
      if (exposed_attr_key(xattr.key)) {
	skipped = true;
	continue;
      }
      string k = prefix_xattr_keystr(xattr.key);
      if (is_internal_meta_key(k)) {
	skipped = true;
	continue;
      }
      req.emplace_key(std::move(k));
    }

    /* don't send null requests;  one made only of unwritable names
     * succeeds, as each such name does in a batch */
    if (! (req.get_attrs().size() > 0)) {
      return skipped ? 0 : -EINVAL;
    }

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();

    return (rc ? rc : rc2);

  } /* RGWLibFS::rmxattrs */

  /* called with rgw_fh->mtx held */
  void RGWLibFS::update_fh(RGWFileHandle *rgw_fh)
  {
    int rc, rc2;
    string obj_name{rgw_fh->relative_object_name()};
    buffer::list ux_key, ux_attrs;

    if (rgw_fh->is_dir() &&
	(likely(! rgw_fh->is_bucket()))) {
      obj_name += "/";
    }

    ldpp_dout_fmt(this, 17, "{} update old versioned fh : {}", __func__,
		  obj_name);

    RGWSetAttrsRequest req(cct, user->clone(), rgw_fh->bucket_name(), obj_name);

    rgw_fh->encode_attrs(ux_key, ux_attrs, false);

    req.emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
    req.emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));

    rc = g_rgwlib->get_fe()->execute_req(&req);
    rc2 = req.get_ret();

    if ((rc != 0) || (rc2 != 0)) {
      ldpp_dout_fmt(this, 17, "{} update fh failed : {}", __func__, obj_name);
    }
  } /* RGWLibFS::update_fh */

  std::vector<RGWFileHandle*> RGWLibFS::held_open_fhs()
  {
    lock_guard guard(open_mtx);
    std::vector<RGWFileHandle*> fhs;
    fhs.reserve(open_fhs.size());
    for (auto* fh : open_fhs) {
      fhs.push_back(ref(fh));
    }
    return fhs;
  }

  void RGWLibFS::opened(RGWFileHandle* fh)
  {
    ref(fh);
    lock_guard guard(open_mtx);
    open_fhs.insert(fh);
  }

  void RGWLibFS::closed(RGWFileHandle* fh)
  {
    {
      lock_guard guard(open_mtx);
      open_fhs.erase(fh);
      if (open_fhs.empty()) {
	open_cv.notify_all();
      }
    }
    unref(fh);
  }

  void RGWLibFS::begin_drain()
  {
    draining = true;
    for (auto* fh : held_open_fhs()) {
      {
	RGWFileHandle::lock_guard guard(fh->mtx);
	auto* f = std::get_if<RGWFileHandle::file>(&fh->variant_type);
	if (f && f->stateless_timer_id) {
	  write_timer.adjust_event(f->stateless_timer_id,
				   std::chrono::seconds(0));
	}
      }
      unref(fh);
    }
  }

  void RGWLibFS::finish_drain(std::chrono::steady_clock::time_point deadline)
  {
    {
      unique_lock guard(open_mtx);
      open_cv.wait_until(guard, deadline, [this] { return open_fhs.empty(); });
    }
    for (auto* fh : held_open_fhs()) {
      ldpp_dout_fmt(this, 1, "{} {} still open, closing", __func__,
		    fh->object_name());
      fh->close_all();
      unref(fh);
    }
  }

  void RGWLibFS::drain()
  {
    begin_drain();
    finish_drain(std::chrono::steady_clock::now() + shutdown_grace(cct));
  }

  void RGWLibFS::close()
  {
    fsio_unwarm();
    drain();
    state.flags |= FLAG_CLOSED;

    /* the drain closed every open;  freeing a per-open record is its
     * holder's, and one not released by now outlives the fs it uses.
     * Reported, not asserted, as the sweep below is */
    if (const auto n = unreleased_opens(); n > 0) {
      ldpp_dout_fmt(this, 0, "{} {} per-open records never released",
		    __func__, n);
      sweep_leaks += n;
    }

    class ObjUnref
    {
      RGWLibFS* fs;
    public:
      explicit ObjUnref(RGWLibFS* _fs) : fs(_fs) {}
      void operator()(RGWFileHandle* fh) const {
	ldpp_dout_fmt(fs, 5, "{} {} before ObjUnref refs={}",
		      __PRETTY_FUNCTION__, fh->name, fh->get_refcnt());
	/* Whole-cache leak sweep.  The per-entry checks a test makes only
	 * cover handles it enumerated;  this sees every handle the cache
	 * still holds.  At drain the only references left should be the
	 * sentinel and any finalize event still pending, so anything above
	 * that was leaked by a path which never gave its reference back.
	 * Reported, not asserted:  close() runs on the umount path, where
	 * aborting would lose the rest of the teardown. */
	/* Files only.  A directory carries one reference per live child
	 * (lookup_fh() refs the parent), and drain pops the queue in no
	 * particular order, so a directory's expected count changes as its
	 * children go and is not knowable here.  A leaked handle is a file
	 * handle in every case this screens for. */
	if (sweep_on_drain && (! fh->is_dir())) {
	  lock_guard guard(stateless_pin_mtx);
	  const auto refcnt = fh->get_refcnt();
	  const auto expected = 1 /* sentinel */ + stateless_pins_for(fh);
	  if (refcnt != expected) {
	    ldpp_dout_fmt(fs, 0, "LEAK {} refs={} expected={}", fh->name,
			  refcnt, expected);
	    ++sweep_leaks;
	  }
	}
	fs->unref(fh);
      }
    };

    /* force cache drain, forces objects to evict */
    fh_cache.drain(ObjUnref(this),
		  RGWFileHandle::FHCache::FLAG_LOCK);
    g_rgwlib->get_fe()->get_process()->unregister_fs(this);
    rele();
  } /* RGWLibFS::close */




  void RGWLibFS::gc()
  {
    using std::get;
    using directory = RGWFileHandle::directory;

    /* dirent invalidate timeout--basically, the upper-bound on
     * inconsistency with the S3 namespace */
    auto expire_s
      = get_context()->_conf->rgw_nfs_namespace_expire_secs;

    /* max events to gc in one cycle */
    uint32_t max_ev = get_context()->_conf->rgw_nfs_max_gc;

    struct timespec now, expire_ts;
    event_vector ve;
    bool stop = false;
    std::deque<event> &events = state.events;

    do {
      (void) clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
      ldpp_dout_fmt(this, 15, "GC: top of expire loop now=<timespec: tv_sec={}; "
		    "tv_nsec={}> expire_s={}", now.tv_sec, now.tv_nsec, expire_s);
      {
	lock_guard guard(state.mtx); /* LOCKED */
	ldpp_dout_fmt(this, 15, "GC: processing count={} events",
		      events.size());
        /* just return if no events */
	if (events.empty()) {
	  return;
	}
	uint32_t _max_ev =
	  (events.size() < 500) ? max_ev : (events.size() / 4);
	for (uint32_t ix = 0; (ix < _max_ev) && (events.size() > 0); ++ix) {
	  event& ev = events.front();
	  expire_ts = ev.ts;
	  expire_ts.tv_sec += expire_s;
	  if (expire_ts > now) {
	    stop = true;
	    break;
	  }
	  ve.push_back(ev);
	  events.pop_front();
	}
      } /* anon */
      /* !LOCKED */
      for (auto& ev : ve) {
	ldpp_dout_fmt(this, 15, "try-expire ev: {}", ev);
	if (likely(ev.t == event::type::READDIR)) {
	  RGWFileHandle* rgw_fh = lookup_handle(ev.fhk.fh_hk);
	  ldpp_dout_fmt(this, 15, "ev rgw_fh: {}", fmt::ptr(rgw_fh));
	  if (rgw_fh) {
	    RGWFileHandle::directory* d;
	    if (unlikely(! rgw_fh->is_dir())) {
	      ldpp_dout_fmt(this, 0, "{} BUG non-directory found with READDIR event ({},{})",
			    __func__, rgw_fh->bucket_name(),
			    rgw_fh->object_name());
	      goto rele;
	    }
	    /* maybe clear state */
	    d = std::get_if<directory>(&rgw_fh->variant_type);
	    if (d) {
	      struct timespec ev_ts = ev.ts;
	      lock_guard guard(rgw_fh->mtx);
	      struct timespec d_last_readdir = d->last_readdir;
	      if (unlikely(ev_ts < d_last_readdir)) {
		/* readdir cycle in progress, don't invalidate */
		ldpp_dout_fmt(this, 15, "GC: delay expiration for {} "
			      "ev.ts=<timespec: tv_sec={}; tv_nsec={}> "
			      "last_readdir=<timespec: tv_sec={}; tv_nsec={}>",
			      rgw_fh->object_name(), ev_ts.tv_sec,
			      ev_ts.tv_nsec, d_last_readdir.tv_sec,
			      d_last_readdir.tv_nsec);
		continue;
	      } else {
		ldpp_dout_fmt(this, 15, "GC: expiring {}",
			      rgw_fh->object_name());
		rgw_fh->clear_state();
		rgw_fh->invalidate();
	      }
	    }
	  rele:
	    unref(rgw_fh);
	  } /* rgw_fh */
	} /* event::type::READDIR */
      } /* ev */
      ve.clear();
    } while (! (stop || shutdown));
  } /* RGWLibFS::gc */


  RGWFileHandle::~RGWFileHandle() {
    /* !recycle case, handle may STILL be in handle table, BUT
     * the partition lock is not held in this path */
    if (fh_hook.is_linked()) {
      fs->fh_cache.remove(fh.fh_hk.object, this, FHCache::FLAG_LOCK);
    }
    /* cond-unref parent */
    if (parent && (! parent->is_mount())) {
      /* safe because if parent->unref causes its deletion,
       * there are a) by refcnt, no other objects/paths pointing
       * to it and b) by the semantics of valid iteration of
       * fh_lru (observed, e.g., by cohort_lru<T,...>::drain())
       * no unsafe iterators reaching it either--n.b., this constraint
       * is binding oncode which may in future attempt to e.g.,
       * cause the eviction of objects in LRU order */
      (void) get_fs()->unref(parent);
    }
  }

  /* §3, the key's version 3 (DECISIONS 2026-12-04):  a bucket by its full
   * name, an object by its bucket's and its key, with no mounting user, so
   * an object has one key through every mount and on every gateway */
  fh_key RGWFileHandle::make_fhk(const std::string& name)
  {
    if (depth == 0) {
      /* a bucket under "/":  its own tenant, which its user's lookups
       * resolve in, only telling a tenanted installation's same-named
       * buckets apart (tenants are deprecated);  usually empty */
      return fh_key(rgw::fh_hk_bucket(
	rgw_bucket(get_fs()->get_user()->user_id.tenant, name)
	  .get_namespaced_name()));
    }
    /* the object's key within its bucket, as RGW names it (rgw_obj_key),
     * not librgw's path, which begins with the bucket */
    std::string key_name{full_object_name(true /* omit_bucket */)};
    if (! key_name.empty()) {
      key_name += "/";
    }
    key_name += name;
    return fh_key(rgw_fh_hk{fhk.fh_hk.bucket, rgw::fh_key_hash(key_name)});
  }

  void RGWFileHandle::encode_attrs(ceph::buffer::list& ux_key1,
				   ceph::buffer::list& ux_attrs1,
				   bool inc_ov)
  {
    using ceph::encode;
    fh_key fhk(this->fh.fh_hk);
    encode(fhk, ux_key1);
    bool need_ondisk_version =
      (fh.fh_type == RGW_FS_TYPE_FILE ||
       fh.fh_type == RGW_FS_TYPE_SYMBOLIC_LINK);
    if (need_ondisk_version &&
	file_ondisk_version < 0) {
      file_ondisk_version = 0;
    }
    encode(*this, ux_attrs1);
    if (need_ondisk_version && inc_ov) {
      file_ondisk_version++;
    }
  } /* RGWFileHandle::encode_attrs */

  /* called with rgw_fh->mtx held */
  DecodeAttrsResult RGWFileHandle::decode_attrs(const ceph::buffer::list* ux_key1,
                                                const ceph::buffer::list* ux_attrs1)
  {
    using ceph::decode;
    DecodeAttrsResult dar { false, false };
    fh_key fhk;
    auto bl_iter_key1 = ux_key1->cbegin();
    decode(fhk, bl_iter_key1);
    get<0>(dar) = true;

    // decode to a temporary file handle which may not be
    // copied to the current file handle if its file_ondisk_version
    // is not newer
    RGWFileHandle tmp_fh(fs);
    tmp_fh.fh.fh_type = fh.fh_type;
    auto bl_iter_unix1 = ux_attrs1->cbegin();
    decode(tmp_fh, bl_iter_unix1);

    fh.fh_type = tmp_fh.fh.fh_type;
    /* XXXX the merged logic for fh versions is not sound--we are decoding
     * an on-disk handle, so the most basic scenario of restoring an object
     * with saved attributes fails in the common case:  make object, setattr,
     * restart nfs, consult attr:  now on lookup the protype filehandle has
     * version 0, and on-disk version is also 0, and attributes are not
     * restored.
     *
     * It seems likely that the reasoning here was influenced by former calls
     * to update_fh(...) in stat paths--which in retrospect seems unwise.  The
     * stat paths (incl. lookups) are reading in attrs, why should we immediately
     * write them back?
     */
    state.dev = tmp_fh.state.dev;
    state.size = tmp_fh.state.size;
    state.nlink = tmp_fh.state.nlink;
    state.owner_uid = tmp_fh.state.owner_uid;
    state.owner_gid = tmp_fh.state.owner_gid;
    state.unix_mode = tmp_fh.state.unix_mode;
    state.ctime = tmp_fh.state.ctime;
    state.mtime = tmp_fh.state.mtime;
    state.atime = tmp_fh.state.atime;
    state.version = tmp_fh.state.version;

    if (this->state.version < 2) {
      get<1>(dar) = true;
    }

    return dar;
  } /* RGWFileHandle::decode_attrs */

  bool RGWFileHandle::reclaim(const cohort::lru::ObjectFactory* newobj_fac) {
    ldpp_dout_fmt(fs, 17, "{} {}", __func__, *this);
    auto factory = dynamic_cast<const RGWFileHandle::Factory*>(newobj_fac);
    if (factory == nullptr) {
      return false;
    }
    if (fh_hook.is_linked()) {
      if (fs->fh_cache.is_same_partition(fh.fh_hk.object,
					 factory->fhk.fh_hk.object)) {
	fs->fh_cache.remove(fh.fh_hk.object, this, FHCache::FLAG_NONE);
      } else {
	fs->fh_cache.unlock_for(factory->fhk.fh_hk.object);
	fs->fh_cache.remove(fh.fh_hk.object, this, FHCache::FLAG_LOCK);
	fs->fh_cache.lock_for(factory->fhk.fh_hk.object);
      }
    }
    return true;
  } /* RGWFileHandle::reclaim */

  bool RGWFileHandle::has_children() const
  {
    if (unlikely(! is_dir()))
      return false;

    RGWRMdirCheck req(fs->get_context(),
		      g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
		      this);
    int rc = g_rgwlib->get_fe()->execute_req(&req);
    if (! rc) {
      return req.valid && req.has_children;
    }

    return false;
  }

  /* a readdir offset as text:  the cookie, the marker, or "(nil)" */
  static std::string offset_str(RGWFileHandle::readdir_offset const &offset)
  {
    if (unlikely(!!std::get_if<uint64_t*>(&offset))) {
      return fmt::format("{}", *get<uint64_t*>(offset));
    }
    const char* name = get<const char*>(offset);
    return name ? name : "(nil)";
  }

  int RGWFileHandle::readdir(rgw_readdir_cb rcb, void *cb_arg,
			     readdir_offset offset,
			     bool *eof, uint32_t flags)
  {
    using event = RGWLibFS::event;
    using boost::get;
    int rc = 0;
    struct timespec now;
    CephContext* cct = fs->get_context();

    ldpp_dout_fmt(fs, 10, "{} readdir called on {}", __func__, object_name());

    directory* d = std::get_if<directory>(&variant_type);
    if (d) {
      (void) clock_gettime(CLOCK_MONOTONIC_COARSE, &now); /* !LOCKED */
      lock_guard guard(mtx);
      d->last_readdir = now;
    }

    bool initial_off;
    char* mk{nullptr};

    if (likely(!!std::get_if<const char*>(&offset))) {
      mk = const_cast<char*>(get<const char*>(offset));
      initial_off = !mk;
    } else {
      initial_off = (*get<uint64_t*>(offset) == 0);
    }

    if (is_root()) {
      RGWListBucketsRequest req(cct, g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
				this, rcb, cb_arg, offset);
      rc = g_rgwlib->get_fe()->execute_req(&req);
      if (! rc) {
	(void) clock_gettime(CLOCK_MONOTONIC_COARSE, &now); /* !LOCKED */
	lock_guard guard(mtx);
	state.atime = now;
	if (initial_off)
	  set_nlink(2);
	inc_nlink(req.d_count);
	*eof = req.eof();
      }
    } else {
      RGWReaddirRequest req(cct, g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
			    this, rcb, cb_arg, offset);
      rc = g_rgwlib->get_fe()->execute_req(&req);
      if (! rc) {
	(void) clock_gettime(CLOCK_MONOTONIC_COARSE, &now); /* !LOCKED */
	lock_guard guard(mtx);
	state.atime = now;
	if (initial_off)
	  set_nlink(2);
	inc_nlink(req.d_count);
	*eof = req.eof();
      }
    }

    event ev(event::type::READDIR, get_key(), state.atime);
    lock_guard sguard(fs->state.mtx);
    fs->state.push_event(ev);

    ldpp_dout_fmt(fs, 15, "{} final link count={}", __func__, state.nlink);

    return rc;
  } /* RGWFileHandle::readdir */

  int RGWFileHandle::write(uint64_t off, size_t len, size_t *bytes_written,
			   void *buffer)
  {
    using std::get;
    using WriteCompletion = RGWLibFS::WriteCompletion;

    lock_guard guard(mtx);

    int rc = 0;

    file* f = std::get_if<file>(&variant_type);
    if (! f)
      return -EISDIR;

    if (deleted()) {
      ldpp_dout_fmt(fs, 5, "{} write attempted on deleted object {}", __func__,
		    this->object_name());
      /* zap write transaction, if any */
      if (f->write_req) {
	delete f->write_req;
	f->write_req = nullptr;
      }
      return -ESTALE;
    }

    if (! f->write_req) {
      /* guard--we do not support (e.g., COW-backed) partial writes */
      if (off != 0) {
	ldpp_dout_fmt(fs, 5, "{} {} non-0 initial write position {} (mounting with -o sync required)",
		      __func__, object_name(), off);
	return -EIO;
      }

      const RGWProcessEnv& penv = g_rgwlib->get_fe()->get_process()->get_env();

      /* start */
      std::string object_name = relative_object_name();
      f->write_req =
	new RGWWriteRequest(g_rgwlib->get_driver(), penv,
			    g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
			    this, bucket_name(), object_name);
      rc = g_rgwlib->get_fe()->start_req(f->write_req);
      if (rc < 0) {
	ldpp_dout_fmt(fs, 5, "{} {} write start failed {} ({})", __func__,
		      this->object_name(), off, rc);
	/* zap failed write transaction */
	delete f->write_req;
	f->write_req = nullptr;
        return -EIO;
      } else {
	if (stateless_open() &&
	    ! (f->global_open && f->global_open->established))  {
	  /* start write timer;  a global record's idle event finishes the
	   * transaction instead */
	  f->write_req->timer_id =
	    RGWLibFS::write_timer.add_event(
	      std::chrono::seconds(RGWLibFS::write_completion_interval_s),
	      WriteCompletion(*this));
	}
      }
    }

    int overlap = 0;
    if ((static_cast<off_t>(off) < f->write_req->real_ofs) &&
        ((f->write_req->real_ofs - off) <= len)) {
      overlap = f->write_req->real_ofs - off;
      off = f->write_req->real_ofs;
      buffer = static_cast<char*>(buffer) + overlap;
      len -= overlap;
    }

    buffer::list bl;
    /* XXXX */
#if 0
    bl.push_back(
      buffer::create_static(len, static_cast<char*>(buffer)));
#else
    bl.push_back(
      buffer::copy(static_cast<char*>(buffer), len));
#endif

    f->write_req->put_data(off, bl);
    rc = f->write_req->exec_continue();

    if (rc == 0) {
      size_t min_size = off + len;
      if (min_size > get_size())
	set_size(min_size);
      if (stateless_open() && f->write_req->timer_id) {
	/* bump write timer */
	RGWLibFS::write_timer.adjust_event(
	  f->write_req->timer_id, std::chrono::seconds(10));
      }
    } else {
      /* continuation failed (e.g., non-contiguous write position) */
      ldpp_dout_fmt(fs, 5, "{} {} failed write at position {} (fails write transaction) ",
		    __func__, object_name(), off);
      /* zap failed write transaction */
      delete f->write_req;
      f->write_req = nullptr;
      rc = -EIO;
    }

    *bytes_written = (rc == 0) ? (len + overlap) : 0;
    return rc;
  } /* RGWFileHandle::write */

  int RGWFileHandle::write_finish(uint32_t flags)
  {
    unique_lock guard{mtx, std::defer_lock};
    int rc = 0;

    if (! (flags & FLAG_LOCKED)) {
      guard.lock();
    }

    file* f = std::get_if<file>(&variant_type);
    if (f && (f->write_req)) {
      ldpp_dout_fmt(fs, 10, "{} finishing write trans on {}", __func__,
		    object_name());
      rc = g_rgwlib->get_fe()->finish_req(f->write_req);
      if (! rc) {
	rc = f->write_req->get_ret();
      }
      delete f->write_req;
      f->write_req = nullptr;
    }

    return rc;
  } /* RGWFileHandle::write_finish */

  /* backward-compatible open, no open tracking */
  int
  RGWFileHandle::open(uint32_t rgw_openflags)
  {
    lock_guard guard(mtx);
    if (! is_open()) {
      if (rgw_openflags & RGW_OPEN_FLAG_V3) {
        flags |= FLAG_STATELESS_OPEN;
      }
      flags |= FLAG_OPEN;
	return 0;
      }
    return -EPERM;
  } /*  RGWFileHandle::open */

  int RGWFileHandle::open2(file::Open** out, uint32_t posix_flags,
                           uint32_t rgw_openflags,
                           const struct rgw_open_args* args,
                           const rgw::sal::Object::FSIOReclaim* reclaim)
  {
    if (!is_file()) {
      return -EINVAL;
    }

    first_open fo;
    bool fsio;
    if (int rc = choose_path(posix_flags, rgw_openflags, &fo, &fsio); rc < 0) {
      return rc;
    }
    lock_guard guard(mtx);
    return do_open(out, posix_flags, rgw_openflags, args, &fo, nullptr,
                   reclaim);
  } /* RGWFileHandle::open2(...) */

  /* mtx must be held */
  bool RGWFileHandle::fsio_name_gone()
  {
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw open: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    if (g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(fs->get_user()->user_id.tenant, bucket_name()), &b,
	  null_yield) < 0) {
      return false;
    }
    auto* fd = fs->fsio_driver(b.get());
    if (! fd) {
      return false;
    }
    struct stat st;
    rgw::sal::FSIOView v;
    const int r = fd->stat_view(&dp, rgw_obj_key(relative_object_name()), &st,
                                nullptr, &v, 0);
    return r == -ENOENT || r == -ENOTSUP;
  }

  int RGWFileHandle::fsio_reclaim_open(
    const rgw::sal::Object::FSIOObject::LockClient& client,
    const std::string& owner, bool writer,
    boost::container::flat_map<uint64_t, uint64_t>* from,
    boost::container::flat_set<uint64_t>* recorded, bool* delegated)
  {
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw open: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    if (int r = g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(fs->get_user()->user_id.tenant, bucket_name()), &b,
	  null_yield); r < 0) {
      return r == -ENOENT ? -ESTALE : r;
    }
    auto* fd = fs->fsio_driver(b.get());
    return fd ? fd->reclaim_open(&dp, rgw_obj_key(relative_object_name()),
				 client, owner, writer, from, recorded,
				 delegated) : -ESRCH;
  }

  int RGWFileHandle::fsio_client_delegated(
    const rgw::sal::Object::FSIOObject::LockClient& client, bool writer)
  {
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw open: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    if (int r = g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(fs->get_user()->user_id.tenant, bucket_name()), &b,
	  null_yield); r < 0) {
      return r == -ENOENT ? -ESTALE : r;
    }
    auto* fd = fs->fsio_driver(b.get());
    return fd ? fd->client_delegated(&dp, rgw_obj_key(relative_object_name()),
				     client, writer) : -ESRCH;
  }

  int RGWFileHandle::fsio_retire_client_open(
    const rgw::sal::Object::FSIOObject::LockClient& client,
    const std::string& owner, const boost::container::flat_set<uint64_t>& incs)
  {
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw open: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    if (int r = g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(fs->get_user()->user_id.tenant, bucket_name()), &b,
	  null_yield); r < 0) {
      return r == -ENOENT ? -ESTALE : r;
    }
    auto* fd = fs->fsio_driver(b.get());
    return fd ? fd->retire_client_open(&dp,
				       rgw_obj_key(relative_object_name()),
				       client, owner, incs) : -ESRCH;
  }

  void RGWFileHandle::fsio_client_open(file::Open* open, bool add)
  {
    using t = rgw::fsio::lock_owner_type;
    if (open->global || !open->owner_client ||
	open->owner_client->client_owner.empty() ||
	open->owner_client->owner_type != static_cast<uint32_t>(t::NFS4_OPEN) ||
	add == open->client_open) {
      return;
    }
    auto* f = std::get_if<file>(&variant_type);
    if (!f || !f->sal_bucket) {
      return;
    }
    auto* fd = fs->fsio_driver(f->sal_bucket.get());
    if (!fd) {
      return;
    }
    const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw open: ");
    fd->client_open(&dp, rgw_obj_key(relative_object_name()),
		    *open->owner_client, open->owner, add);
    open->client_open = add;
  }

  int RGWFileHandle::fsio_reclaim_hold(const char* name)
  {
    if (is_root() || (name && is_root())) {
      return 0;			// a bucket:  no lock state
    }
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw reclaim hold: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    if (g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(fs->get_user()->user_id.tenant, bucket_name()), &b,
	  null_yield) < 0) {
      return 0;			// the operation's own errors answer it
    }
    auto* fd = fs->fsio_driver(b.get());
    if (!fd) {
      return 0;
    }
    std::string key;
    if (name) {
      key = is_bucket() ? std::string{} : full_object_name(true);
      if (!key.empty()) {
	key += "/";
      }
      key += name;
    } else {
      key = relative_object_name();
    }
    return fd->reclaim_hold(&dp, rgw_obj_key(key), name != nullptr);
  }

  int RGWFileHandle::do_open(file::Open** out, uint32_t posix_flags,
                             uint32_t rgw_openflags,
                             const struct rgw_open_args* args,
                             first_open* fo, file::Open* reuse,
                             const rgw::sal::Object::FSIOReclaim* reclaim)
  {

    /*
     * posixflags
     *
     * O_RDWR
     * O_RDONLY
     * O_WRONLY
     * O_TRUNC
     * O_EXCL
     *
     */

    auto* fs = get_fs();
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw open: ");

    file* f = get_if<file>(&variant_type);
    if (!f) {
      return -EISDIR;
    }

    /* the drain's step 1 (FSIO_RADOS_DESIGN.md §4.3) */
    if (fs->is_draining()) {
      return -EAGAIN;
    }

    bool write_open = ((posix_flags & O_WRONLY) || (posix_flags & O_RDWR));

    if (write_open) {
      /* content may change from here, so the etag cached at lookup can
       * no longer be written to the object--publish() computes the
       * authoritative one, and stat_leaf repopulates this at the next
       * lookup.  ganesha issues a truncate and a setattr as two calls,
       * so without this the second would put the pre-truncate etag back
       * over the one the first just published */
      etag.clear();
    }

    /* Optional arguments.  Absent, the create disposition is what it has
     * always been:  RGW_OPEN_FLAG_CREATE plus O_EXCL. */
    uint32_t createmode = RGW_CREATEMODE_NONE;
    if (args) {
      if (args->acl || args->acl_len ||
	  (args->acl_encoding != RGW_ACL_ENCODING_NONE)) {
	/* reserved.  refused rather than dropped:  a caller which believes
	 * it set an ACL at create must not be told it succeeded */
	return -ENOTSUP;
      }
      if (args->attr_mask && ! args->attrs) {
	return -EINVAL;
      }
      createmode = args->createmode;

      /* the create disposition holds on every open, not only a file's
       * first:  rgw_lookup(CREATE) leaves a handle creating() only where
       * the name did not exist, and the first open to act on it clears
       * that, under mtx -- so a guarded open of a handle not creating()
       * names something that exists, or that another open created.
       * Tested before create_stat(), which would put this caller's
       * attributes on that file */
      if ((createmode >= RGW_CREATEMODE_GUARDED) && ! creating() &&
	  ! (is_file() && fsio_name_gone())) {
	return -EEXIST;
      }

      /* Initial attributes go onto the handle *before* the create, because
       * encode_attrs() serialises handle state and the write below is what
       * makes them durable.  This is also how an exclusive-create verifier
       * arrives:  ganesha's set_common_verifier() puts it in atime/mtime, so
       * it needs no special handling here -- but it does mean those two must
       * survive byte-exact, since check_verifier compares tv_sec. */
      if (args->attr_mask) {
	create_stat(args->attrs, args->attr_mask);
      }
    }

    if (f->fsio_path) {
      std::string obj_name = relative_object_name();
      bool created = false;
      /* What a create should apply, handed to the driver rather than
       * written by us afterwards.  The driver builds the shadow away from
       * its name and links it into place only once complete, so there is no
       * window in which another opener adopts a half-built view and no
       * half-built shadow left behind if it fails.  encode_attrs() reads
       * handle state, which create_stat() populated above. */
      ceph::buffer::list ux_key, ux_attrs;
      rgw::sal::Attrs iattrs;
      struct timespec cts[2];
      sal::Object::FSIOCreateSpec spec;
      rgw::sal::FSIOAttrSet cset;
      /* the spec, as above, for the driver at key */
      auto make_spec = [&] (rgw::sal::FSIODriver* fd, const rgw_obj_key& key)
	-> sal::Object::FSIOCreateSpec* {
        sal::Object::FSIOCreateSpec* specp = nullptr;
        if (args && args->attr_mask) {
          encode_attrs(ux_key, ux_attrs);
          iattrs[RGW_ATTR_UNIX_KEY1] = std::move(ux_key);
          iattrs[RGW_ATTR_UNIX1] = std::move(ux_attrs);
          spec.attrs = &iattrs;
          if (args->attr_mask & RGW_SETATTR_SIZE) {
            spec.size = args->attrs->st_size;
          }
          if (args->attr_mask & (RGW_SETATTR_ATIME|RGW_SETATTR_MTIME)) {
            cts[0] = (args->attr_mask & RGW_SETATTR_ATIME)
              ? args->attrs->st_atim : timespec{0, UTIME_OMIT};
            cts[1] = (args->attr_mask & RGW_SETATTR_MTIME)
              ? args->attrs->st_mtim : timespec{0, UTIME_OMIT};
            spec.times = cts;
          }
          /* A.1, §7:  the same, as a change a driver applies in the call
           * that creates the name */
          const uint32_t m = args->attr_mask;
          if (m & RGW_SETATTR_UID) {
            cset.uid = args->attrs->st_uid;
          }
          if (m & RGW_SETATTR_GID) {
            cset.gid = args->attrs->st_gid;
          }
          if (m & RGW_SETATTR_MODE) {
            cset.mode = args->attrs->st_mode | S_IFREG;
          }
          if (m & RGW_SETATTR_MTIME) {
            cset.mtime = real_clock::from_timespec(args->attrs->st_mtim);
          }
          if (m & RGW_SETATTR_ATIME) {
            cset.atime = real_clock::from_timespec(args->attrs->st_atim);
          }
          spec.set = &cset;
          specp = &spec;
        }
        /* a create with no attributes of its own:  the handle's identity,
         * which a close used to write after it, with the name instead --
         * for a driver that takes changes in place (A.1, §7) */
        if (! specp && fd) {
          rgw::sal::FSIOView probe;
          if (fd->setattrs(&dp, key, {}, {}, nullptr,
                           probe, nullptr, nullptr, 0) == 0) {
            /* the spec applies only if the driver creates:  a new file.
             * A handle the lookup made for this create holds its
             * identity;  a cached one holds a removed file's, and the new
             * file takes a new handle's (owner 0, group 0, RGW_RWMODE) */
            const bool fresh = creating();
            cset.uid = fresh ? state.owner_uid : 0;
            cset.gid = fresh ? state.owner_gid : 0;
            if (! fresh) {
              cset.mode = RGW_RWMODE | S_IFREG;
            } else if (state.unix_mode) {
              cset.mode = state.unix_mode | S_IFREG;
            }
            spec.set = &cset;
            specp = &spec;
          }
        }
        /* G8:  a create given no times takes the create's time as its
         * mtime and atime, as POSIX creat sets all three (§4.6, A.4);  the
         * driver applies the change only if it creates */
        if (specp && specp->set) {
          const auto now = real_clock::now();
          if (! cset.mtime) {
            cset.mtime = now;
          }
          if (! cset.atime) {
            cset.atime = now;
          }
        }
        return specp;
      };

      if (! f->fsio_hdl) {
        /* the file's first open:  choose_path() ran its request */
        if (! fo || ! fo->sal_object) {
          ldpp_dout_fmt(&dp, 0, "{} {}: an FSIO open with no request behind it",
			__func__, obj_name);
          return -EINVAL;
        }

        uint32_t hopen_flags = sal::Object::FSIOObject::OPEN_FLAG_NONE;
        if ((rgw_openflags & RGW_OPEN_FLAG_CREATE) ||
	    (createmode >= RGW_CREATEMODE_UNCHECKED)) {
          hopen_flags |= sal::Object::FSIOObject::OPEN_FLAG_CREATE;
        }
        if (posix_flags & O_TRUNC) {
	  /* deliberately not implied by UNCHECKED:  that mode means "create
	   * if absent, do not fail if present", and a client asking to
	   * truncate says so with a size in the attributes.  Truncating here
	   * would silently destroy an existing object on an ordinary
	   * create-open */
          hopen_flags |= sal::Object::FSIOObject::OPEN_FLAG_TRUNC;
        }
        if ((posix_flags & O_EXCL) ||
	    (createmode >= RGW_CREATEMODE_GUARDED)) {
	  /* GUARDED and both EXCLUSIVE modes all fail on an existing object.
	   * Distinguishing a replay from a genuine conflict is the caller's
	   * job:  ganesha compares the verifier it stored in atime/mtime
	   * against what getattr returns, so all this layer owes it is
	   * -EEXIST and attributes that come back unchanged */
          hopen_flags |= sal::Object::FSIOObject::OPEN_FLAG_EXCL;
        }
        if (write_open) {
          hopen_flags |= sal::Object::FSIOObject::OPEN_FLAG_WRITE;
          /* §7.5:  the global open's writer passes DENY_WRITE */
          if (rgw_openflags & RGW_OPEN_FLAG_V3) {
            hopen_flags |= sal::Object::FSIOObject::OPEN_FLAG_BYPASS_DENY_WRITE;
          }
        }
        auto* fd = fs->fsio_driver(fo->sal_bucket.get());
        sal::Object::FSIOCreateSpec* specp =
	  make_spec(fd, fo->sal_object->get_key());
        const rgw_owner writer = fs->fsio_writer();
        auto f_result = fd ?
          fd->open(&dp, fo->sal_object->get_key(), hopen_flags, specp,
                   &writer, reclaim) :
          rgw::sal::Object::FSIOResult{-ENOTSUP, nullptr};
        created = true;
        if (!get<0>(f_result)) {
          f->sal_bucket = std::move(fo->sal_bucket);
          f->sal_object = std::move(fo->sal_object);
          f->fsio_hdl = std::move(get<1>(f_result));
          f->fsio_live.store(f->fsio_hdl, std::memory_order_release);
        } else {
          ldpp_dout_fmt(&dp, 0, "{} {}: attempt to open FSIO handle failed rc=={}",
			__func__, obj_name, std::get<0>(f_result));
          return std::get<0>(f_result);
        }
      }

      /* §3.1 step 1, R6:  an open without create joining an open the
       * handle holds, of a name that is gone, fails as any new open of it
       * does;  the handle's reading or writing asks the head nothing */
      const bool creates = (rgw_openflags & RGW_OPEN_FLAG_CREATE) ||
        (createmode >= RGW_CREATEMODE_UNCHECKED);
      if (! creates && f->fsio_hdl && ! created &&
          f->sal_bucket && f->sal_object) {
        if (auto* fd = fs->fsio_driver(f->sal_bucket.get())) {
          struct stat hst;
          rgw::sal::FSIOView v;
          const int r = fd->stat_view(&dp, f->sal_object->get_key(), &hst,
                                      nullptr, &v, 0);
          if (r == -ENOENT || r == -ENOTSUP) {
            return -ENOENT;
          }
        }
      }

      /* W12:  a read open after the file's first */
      if (! write_open && f->fsio_hdl && ! created) {
        if (int rc = f->fsio_hdl->revalidate(&dp, 0); rc < 0) {
          ldpp_dout_fmt(&dp, 0, "{} {} failed to revalidate for a read open "
			"rc={}", __func__, obj_name, rc);
          return rc;
        }
      }

      /* G9 (D3, D4):  a create of a name that is gone, on a handle whose
       * readers hold the removed content:  they keep it in the held slot,
       * and the create begins the new file, the view (rule 8) */
      if (write_open && creates && f->fsio_hdl && ! created &&
          ! f->held && f->sal_bucket && f->sal_object) {
        auto* fd = fs->fsio_driver(f->sal_bucket.get());
        struct stat hst;
        rgw::sal::FSIOView v;
        const int sr = fd ? fd->stat_view(&dp, f->sal_object->get_key(),
                                          &hst, nullptr, &v, 0) : 0;
        if (sr == -ENOENT || sr == -ENOTSUP) {
          sal::Object::FSIOObject::BindingId b{0};
          uint32_t moved = 0;
          if (f->read_opens > 0) {
            if (int rc = f->fsio_hdl->hold(&dp, &b); rc < 0) {
              ldpp_dout_fmt(&dp, 0, "{} {}:  holding the removed content's "
                            "readers:  {}", __func__, obj_name, rc);
              return rc;
            }
            for (auto& o : f->opens) {
              if (o.is_read_open() && ! o.held) {
                o.held = true;
                ++moved;
              }
            }
            f->held = file::Held{b, moved, false};
            f->read_opens -= moved;
          }
          f->removed = false;
          const rgw_owner writer = fs->fsio_writer();
          const bool excl = (posix_flags & O_EXCL) ||
            (createmode >= RGW_CREATEMODE_GUARDED);
          int rc = f->fsio_hdl->begin_create(
            &dp, excl, &writer, make_spec(fd, f->sal_object->get_key()));
          if (rc < 0) {
            if (f->held) {		// the readers back in the view
              for (auto& o : f->opens) {
                o.held = false;
              }
              f->read_opens += f->held->opens;
              (void) f->fsio_hdl->merge(&dp, f->held->binding);
              f->held.reset();
            }
            ldpp_dout_fmt(&dp, 0, "{} {}:  a create of the removed name:  {}",
                          __func__, obj_name, rc);
            return rc;
          }
          created = true;
        }
      }

      /* this handle's first write open, on a handle an earlier open made:
       * the driver joins as a writer (one this open made with
       * OPEN_FLAG_WRITE already is) */
      std::optional<Admitted> resize{Admitted{}};
      if (write_open && (posix_flags & O_TRUNC) &&
          ! (resize = admit_size(f, nullptr, 0))) {
        return -RGW_ERR_LOCKED;	// §6.2, before a write session begins
      }
      if (write_open && f->fsio_hdl && ! created && (f->write_opens == 0)) {
        const rgw_owner writer = fs->fsio_writer();
        /* §7.5:  the global open's writer passes DENY_WRITE;  §9 (R6):  an
         * open reclaim's join passes its client's own dead delegation */
        f->fsio_hdl->set_reclaim(reclaim);
        int rc = f->fsio_hdl->begin_write(
          &dp, (rgw_openflags & RGW_OPEN_FLAG_V3) ?
	  rgw::sal::Object::FSIOObject::WRITE_FLAG_BYPASS_DENY_WRITE :
	  rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE, &writer);
        f->fsio_hdl->set_reclaim(nullptr);
        if (!!rc) {
          ldpp_dout_fmt(&dp, 0, "{} {} failed to establish shadow for write open",
			__func__, obj_name);
          return rc;
        }
      }

      /* O_TRUNC is consumed by FSIODriver::open() only when the shadow is
       * acquired here;  on a handle which already existed it has to be
       * applied in place, so that clients rendezvoused on the shadow
       * follow the truncation */
      if (write_open && (posix_flags & O_TRUNC) && f->fsio_hdl) {
        int rc = f->fsio_hdl->ftruncate(&dp, 0, 0);
        local_change();
        if (!!rc) {
          ldpp_dout_fmt(&dp, 0, "{} {} failed to truncate shadow", __func__,
			obj_name);
          return rc;
        }
      }

    } /* have fsio */

    /* save on open list.  A global record is established in place:  its
     * access mode only (O_TRUNC and O_EXCL acted for this call and are
     * not kept), and the reference an Open's constructor would take */
    file::Open* open{reuse};
    if (open) {
      /* read-only or read-write:  a shared record is never write-only,
       * which would refuse every other caller's read */
      open->posix_flags = write_open ? O_RDWR : O_RDONLY;
      open->closing = false;
      fs->ref(this);
    } else {
      open = new file::Open(*this, posix_flags);
      open->established = true;
    }
    f->opens.push_back(*open);
    if (f->opens.size() == 1) {
      fs->opened(this);
    }
    *out = open;

    if (rgw_openflags & RGW_OPEN_FLAG_V3) {
      flags |= FLAG_STATELESS_OPEN;
    }

    if (open->is_read_open()) {
      (f->read_opens)++;
    }
    if (open->is_write_open()) {
      (f->write_opens)++;
    }

    if (creating()) {
      /* the parent's times move as RGWLibFS::create() moves them;  clients
       * revalidate a directory by its change attribute, which ganesha
       * derives from mtime and ctime */
      const auto ts = real_clock::to_timespec(real_clock::now());
      parent->set_mtime(ts);
      parent->set_ctime(ts);
    }

    /* The create intent recorded by rgw_lookup(RGW_LOOKUP_FLAG_CREATE) has
     * now been acted on, whichever API got here.  Cleared in do_open()
     * rather than at an entry point because rgw_open() and rgw_open2() both
     * funnel through here, and only the former used to clear it -- so an
     * open2 consumer left the flag set on the handle for good, and a later
     * rgw_open() on that handle would infer a create it was not asked for. */
    clear_creating(FLAG_LOCKED);

    flags |= FLAG_OPEN;

    /* ganesha's open2 fills attrs_out;  everything it wants was just
     * written, so returning it here saves the caller a getattr */
    open_report(args);

    return 0;
  } /* RGWFileHandle::do_open(...) */

  int RGWFileHandle::choose_path(uint32_t posix_flags, uint32_t rgw_openflags,
                                 first_open* fo, bool* fsio, bool io)
  {
    *fsio = false;
    auto* driver = g_rgwlib->get_driver();
    if (! driver->have_fsio()) {
      return 0;              /* no request:  this driver's path, as today */
    }
    const bool writes = (posix_flags & (O_WRONLY | O_RDWR)) ||
      (rgw_openflags & RGW_OPEN_FLAG_CREATE);
    /* the global record is read-write once written, whatever its clients
     * asked for:  its reads are authorized as they come (readv()) */
    const bool reads = ! (posix_flags & O_WRONLY) &&
      ! (writes && (rgw_openflags & RGW_OPEN_FLAG_V3));
    {
      lock_guard guard(mtx);
      file* f = get_if<file>(&variant_type);
      if (! f) {
        return -EISDIR;
      }
      if (is_open()) {
        const file::Open* g = f->global_open;
        if (! f->fsio_path ||
            (io && g && g->established &&
             (writes ? f->global_open->is_write_open() : g->reads_allowed))) {
          *fsio = f->fsio_path;
          return 0;
        }
      }
    }
    auto* fs = get_fs();
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    /* the permission check needs this object's bucket and its full
     * key, not the immediate parent's name and the leaf--those agree
     * only for an object at the root of a bucket, which is why this
     * went unnoticed:  a nested object looked its bucket up by the
     * name of its containing directory and got NoSuchBucket */
    const std::string& bkt_name = bucket_name();
    std::string obj_name = relative_object_name();
    std::optional<RGWOpenRequest> req0;
    auto ask = [&] (uint32_t op_flags) {
      req0.emplace(cct, driver->get_user(fs->get_user()->user_id), bkt_name,
		   obj_name, op_flags);
      return g_rgwlib->get_fe()->execute_req(&*req0);
    };
    int rc = 0;
    if (reads) {
      rc = ask(RGWOpenRequest::FLAG_NONE);
      /* S3 says EACCES, not ENOENT, of a name with no object to a user who
       * may not list the bucket:  which it is, by the object.  Published
       * since, it is asked of again */
      if (rc == -EACCES) {
        const DoutPrefix dp(cct, dout_subsys, "rgw open: ");
        std::unique_ptr<rgw::sal::Bucket> b;
        if (driver->load_bucket(
	      &dp, rgw_bucket(fs->get_user()->user_id.tenant, bkt_name), &b,
	      null_yield) == 0) {
          const int r = b->get_object(rgw_obj_key(obj_name))->get_obj_attrs(
	    null_yield, &dp);
          rc = r == -ENOENT ? r :
	    r == 0 ? ask(RGWOpenRequest::FLAG_NONE) : rc;
        }
      }
      /* §3.1 step 1:  a name created and not yet published has no S3
       * object, which a read open's object load requires;  bucket-only,
       * and the driver's join returns ENOENT for a name that does not exist
       * (2026-12-02) */
      if (rc == -ENOENT) {
        rc = ask(RGWOpenRequest::FLAG_UNPUBLISHED);
      }
    }
    if (rc == 0 && writes) {
      rc = ask(RGWOpenRequest::FLAG_WRITE |
	       ((rgw_openflags & RGW_OPEN_FLAG_CREATE) ?
		RGWOpenRequest::FLAG_CREATE : RGWOpenRequest::FLAG_NONE));
    }
    if (rc < 0) {
      return rc;
    }
    RGWOpenRequest& req = *req0;
    const bool serves = req.sal_bucket->have_fsio();
    if (! serves) {
      ldpp_dout_fmt(fs, 4, "{} {}: bucket {} does not serve FSIO;  the legacy path",
		    __func__, obj_name, bkt_name);
    }
    {
      lock_guard guard(mtx);
      file* f = get_if<file>(&variant_type);
      if (! f) {
        return -EISDIR;
      }
      if (! is_open()) {
        f->fsio_path = serves;
        f->versioned_bucket = req.sal_bucket->get_info().versioned();
      }
      *fsio = f->fsio_path;
    }
    if (*fsio && fo) {
      fo->sal_bucket = std::move(req.sal_bucket);
      fo->sal_object = std::move(req.sal_object);
    }
    return 0;
  } /* RGWFileHandle::choose_path */

  void RGWFileHandle::arm_stateless_timer()
  {
    using StatelessFinalize = RGWLibFS::StatelessFinalize;

    file* f = get_if<file>(&variant_type);
    if (! f) {
      return;
    }

    /* an idle timer, not a deadline:  i/o on the stateless open
     * defers it, so a slow but active writer never trips it.
     *
     * Two intervals, because the timer means two different things.  On
     * an unversioned bucket it is an S3-visibility SLA -- the pause
     * after which a v3 writer's data becomes visible.  On a versioned
     * one every publish mints a permanent version, so it is instead the
     * length of pause treated as still-writing, and wants to exceed
     * application think-time.  v3 carries no signal that a write has
     * finished, so quiescence is the only thing to infer it from, and
     * the interval is the only lever. */
    auto& conf = fs->get_context()->_conf;
    auto interval = std::chrono::seconds(
      f->versioned_bucket
	? conf->rgw_nfs_stateless_finalize_versioned_secs
	: conf->rgw_nfs_stateless_finalize_secs);
    if (! f->fsio_path) {
      /* no FSIO view:  the legacy write transaction's interval, which
       * finished a stateless writer's object before this record did */
      interval = std::chrono::seconds(RGWLibFS::write_completion_interval_s);
    }

    /* tests which assert on reference counts pin the timer's contribution
     * to a known constant;  see RGWLibFS::StatelessTimerMode */
    const auto mode = RGWLibFS::stateless_timer_mode.load();
    if (mode == RGWLibFS::StatelessTimerMode::DISARMED) {
      return;
    }
    if (mode == RGWLibFS::StatelessTimerMode::HELD) {
      interval = RGWLibFS::stateless_held_interval;
    }

    if (f->stateless_timer_id) {
      RGWLibFS::write_timer.adjust_event(f->stateless_timer_id, interval);
      return;
    }

    /* the event is this write session's:  gen tells it apart from any
     * session established after a finalize it outlives */
    const uint64_t gen = f->global_open ? f->global_open->gen : 0;
    f->stateless_timer_id =
      RGWLibFS::write_timer.add_event(interval, StatelessFinalize(*this, gen));
    if (RGWLibFS::stateless_ledger.load(std::memory_order_relaxed)) {
      /* Gated on the ledger, not on the mode:  the barrier's own mode
       * runs as NORMAL until it fires, so gating on the mode recorded
       * nothing and left quiesce_stateless_timers() waiting out the real
       * interval instead of pulling the events forward.  The ledger flag
       * is the "a test is accounting for these" signal, which is exactly
       * when the set is wanted--nothing erases an id when its event
       * fires, so recording them in a live gateway would grow without
       * bound. */
      RGWLibFS::lock_guard guard(RGWLibFS::stateless_pin_mtx);
      RGWLibFS::stateless_armed_ids.insert(f->stateless_timer_id);
    }
  } /* RGWFileHandle::arm_stateless_timer */

  /* Write this handle's unix attrs onto the shadow, immediately before
   * it is published.  mtx must be held.
   *
   * The legacy write path did this in RGWWriteRequest::exec_finish():
   * it set size and mtime from what it had written, encoded, and
   * emplaced UNIX_KEY1/UNIX1 as part of finishing the write.  The FSIO
   * path had no equivalent, so a file created through open2/write/close
   * carried no owner, group or mode at all.
   *
   * Doing it at publish rather than at create also captures a setattr
   * issued while the open was held.  Size and mtime are refreshed from
   * the shadow first:  encode_attrs() serializes the whole state, so
   * writing the handle's cached values would persist a size which
   * disagrees with the data, and decode_attrs() would hand that back at
   * the next lookup. */
  void RGWFileHandle::write_unix_attrs()
  {
    file* f = get_if<file>(&variant_type);
    if (! f || ! f->fsio_hdl) {
      return;
    }

    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw write_unix_attrs: ");

    /* §3.9:  the publish that follows changes the head;  the handle's
     * view is read again at its next change */
    f->fsio_view.valid = false;

    struct stat shadow_st;
    if (f->fsio_hdl->fstat(&shadow_st, 0) == 0) {
      state.size = shadow_st.st_size;
#ifdef HAVE_STAT_ST_MTIMESPEC_TV_NSEC
      state.mtime = shadow_st.st_mtimespec;
#else
      state.mtime = shadow_st.st_mtim;
#endif
    }

    /* §7, A.1:  a driver that takes changes in place keeps no unix
     * attributes in the session;  they are on the object already */
    if (fsio_in_place(&dp)) {
      return;
    }

    ceph::buffer::list ux_key, ux_attrs;
    encode_attrs(ux_key, ux_attrs);

    rgw::sal::Attrs attrs;
    attrs[RGW_ATTR_UNIX_KEY1] = std::move(ux_key);
    attrs[RGW_ATTR_UNIX1] = std::move(ux_attrs);

    int rc = f->fsio_hdl->fsetattrs(&dp, attrs, 0);
    if (!! rc) {
      ldpp_dout_fmt(&dp, 0, "{} {} failed to write unix attrs rc={}", __func__,
		    object_name(), rc);
    }
  } /* RGWFileHandle::write_unix_attrs */

  /* §7, A.1:  whether this file's driver takes attribute changes in
   * place (FSIODriver::setattrs()):  an empty change returns 0 there,
   * -ENOTSUP from a driver keeping its own path */
  bool RGWFileHandle::fsio_in_place(const DoutPrefixProvider* dpp)
  {
    file* f = get_if<file>(&variant_type);
    if (! f || ! f->sal_bucket) {
      return false;
    }
    auto* fd = fs->fsio_driver(f->sal_bucket.get());
    rgw::sal::FSIOView guard;
    return fd && fd->setattrs(dpp, rgw_obj_key(relative_object_name()), {},
			      {}, nullptr, guard, nullptr, nullptr, 0) == 0;
  }

  /* mtx must be held */
  void RGWFileHandle::discard_shadow()
  {
    file* f = get_if<file>(&variant_type);
    if (! f || ! f->fsio_hdl) {
      return;
    }

    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw discard_shadow: ");

    int rc = f->fsio_hdl->discard(&dp, 0);
    if ((!! rc) && (rc != -ENOTSUP)) {
      ldpp_dout_fmt(&dp, 0, "{} {} failed to discard shadow rc={}", __func__,
		    object_name(), rc);
    }
  } /* RGWFileHandle::discard_shadow */

  /* Move an existing open between read-only and write access.
   * mtx must be held.
   *
   * An upgrade establishes the shadow, since a reader may be bound to
   * the published object.  A downgrade publishes if it returns the last
   * write open:  returning the last write open is what publishes,
   * whether it is returned by closing or by giving up write intent.
   * Keeping those two as one rule matters--close2() keys its publish
   * off the closing open's mode, so a downgraded last writer would
   * otherwise close through the read arm and leave the write
   * unpublished with nothing left to publish it.  The cost when a
   * client upgrades again is one COW fork.
   *
   * read_opens counts read-*only* opens;  an O_RDWR open is counted in
   * write_opens only (cf. Open::is_read_open), so a change of access
   * moves the open between the two counts rather than adjusting one. */
  int RGWFileHandle::change_open_mode(file::Open* open, uint32_t posix_flags)
  {
    auto* fs = get_fs();
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw change_open_mode: ");

    file* f = get_if<file>(&variant_type);
    if (! f) {
      return -EISDIR;
    }

    bool want_write = ((posix_flags & O_WRONLY) || (posix_flags & O_RDWR));

    if (want_write == open->is_write_open()) {
      return 0;			// same access class
    }

    if (want_write) {
      if (f->fsio_hdl && (f->write_opens == 0)) {
        const rgw_owner writer = fs->fsio_writer();
        /* §7.5:  the global open's writer passes DENY_WRITE */
        int rc = f->fsio_hdl->begin_write(
          &dp, open->global ?
	  rgw::sal::Object::FSIOObject::WRITE_FLAG_BYPASS_DENY_WRITE :
	  rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE, &writer);
        if (!! rc) {
          ldpp_dout_fmt(&dp, 0, "{} {} failed to establish shadow for write upgrade",
			__func__, object_name());
          return rc;
        }
      }
      if (open->held && f->held) {
        /* the global open's rule:  an upgrade goes where a new write open
         * would, to the view, out of the held slot (D3) */
        open->held = false;
        if (--(f->held->opens) == 0) {
          if (f->fsio_hdl) {
            if (int r = f->fsio_hdl->release(&dp, f->held->binding); r < 0) {
              ldpp_dout_fmt(&dp, 1, "{} {}:  releasing the held readers:  {}",
                            __func__, object_name(), r);
            }
          }
          f->held.reset();
        }
      } else {
        (f->read_opens)--;
      }
      open->posix_flags = (open->posix_flags & ~O_ACCMODE) | O_RDWR;
      (f->write_opens)++;
      return 0;
    }

    /* downgrade */
    (f->write_opens)--;
    open->posix_flags = (open->posix_flags & ~O_ACCMODE) | O_RDONLY;
    (f->read_opens)++;

    if ((f->write_opens == 0) && f->fsio_hdl && ! deleted()) {
      write_unix_attrs();
      int rc = f->fsio_hdl->end_write(
        &dp, rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE);
      if (!! rc) {
        ldpp_dout_fmt(&dp, 0, "{} {} failed to publish on last writer downgrade",
		      __func__, object_name());
        return rc;
      }
    }
    return 0;
  } /* RGWFileHandle::change_open_mode */

  /* §7.5 (D-13):  the mode and the deny both change, or neither.  First what
   * can be refused and undone, write access and then the deny;  last what
   * cannot, a truncate, or write access given up, whose last writer
   * publishes */
  int RGWFileHandle::reopen2(file::Open* open, uint32_t posix_flags,
			     uint32_t rgw_deny)
  {
    if (! open) {
      return -EBADF;
    }

    const bool writes = posix_flags & (O_WRONLY | O_RDWR);
    /* §3.5:  what access it adds is authorized, before the lock is taken */
    {
      bool add_read = ! (posix_flags & O_WRONLY), add_write = writes;
      {
        lock_guard guard(mtx);
        if (! open->global && ! open->established) {
          return -EBADF;	/* closed, not yet released */
        }
        add_read = add_read && (open->posix_flags & O_WRONLY);
        add_write = add_write && ! open->is_write_open();
      }
      if (add_read || add_write) {
        first_open fo;
        bool fsio;
        if (int rc = choose_path(! add_write ? O_RDONLY :
				 add_read ? O_RDWR : O_WRONLY,
				 RGW_OPEN_FLAG_NONE, &fo, &fsio); rc < 0) {
          return rc;
        }
      }
    }

    lock_guard guard(mtx);
    if (! open->global && ! open->established) {
      return -EBADF;	/* closed, not yet released */
    }
    auto* f = get_if<file>(&variant_type);
    if (! f) {
      return -EISDIR;
    }
    const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw reopen2: ");
    const bool wrote = open->is_write_open();
    const bool truncs = writes && (posix_flags & O_TRUNC);

    std::optional<Admitted> resize{Admitted{}};
    if (truncs && ! (resize = admit_size(f, open, 0))) {
      return -RGW_ERR_LOCKED;	// §6.2, before a write session begins
    }

    /* the recovery core 2.2:  a downgrade is a barrier, of the mode or of
     * a deny, before anything changes.  The last writer's publishes, which
     * records */
    if (f->fsio_hdl && ! deleted() &&
	(open->deny || (wrote && ! writes && f->write_opens > 1))) {
      if (int r = f->fsio_hdl->commit(&dp, 0); r < 0) {
	return r;
      }
    }

    const uint8_t denied = open->deny;
    int rc = 0;
    if (writes && ! wrote) {
      rc = change_open_mode(open, posix_flags);
    }
    if (rc == 0) {
      rc = set_deny(open, deny_of(rgw_deny), nullptr);
    }
    if (rc == 0 && truncs && f->fsio_hdl) {
      rc = f->fsio_hdl->ftruncate(&dp, 0, 0);
      local_change();
      if (rc != 0) {
	ldpp_dout_fmt(&dp, 0, "{} {} failed to truncate on reopen:  {}", __func__,
		      object_name(), rc);
	(void) set_deny(open, denied, nullptr);
      }
    }
    if (rc != 0 && ! wrote && open->is_write_open()) {
      /* nothing was written under it, the caller having had no reply */
      if (int r = change_open_mode(open, O_RDONLY); r != 0) {
	ldpp_dout_fmt(&dp, 0, "{} {} failed to give up a refused reopen's write "
		      "access:  {}", __func__, object_name(), r);
      }
    }
    if (rc == 0 && ! writes && wrote) {
      rc = change_open_mode(open, posix_flags);
    }
    if (rc == 0 && f->global_open == open) {
      arm_stateless_timer();
    }
    return rc;
  } /* RGWFileHandle::reopen2 */

  int RGWFileHandle::open_global(uint32_t posix_flags,
                                 uint32_t rgw_openflags,
                                 first_open* fo,
                                 const struct rgw_open_args* args,
                                 file::Open** out)
  {
    if (!is_file()) {
      return -EINVAL;
    }

    auto* fs = get_fs();
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw open_global: ");

    const bool want_write = (posix_flags & (O_WRONLY | O_RDWR));
    first_open own;

    /* a pass ends without an answer only when the request choose_path()
     * ran had nothing to hand over -- another open existed, and has
     * since gone -- so asking again settles it;  bounded regardless */
    for (int pass = 0; pass < 4; ++pass) {
      /* chosen before the lock is taken:  the request takes locks of its
       * own and does i/o, and holding a handle mutex across a driver call
       * is a hazard we do not need */
      if (! fo || (pass > 0)) {
        own = first_open{};
        bool fsio;
        if (int rc = choose_path(posix_flags, rgw_openflags, &own, &fsio);
            rc < 0) {
          return rc;
        }
        fo = &own;
      }

      lock_guard guard(mtx);

      file* f = get_if<file>(&variant_type);
      if (! f) {
        return -EISDIR;
      }
      if (! f->global_open) {
        f->global_open = new file::Open(*this, O_RDONLY, true /* global */);
      }
      file::Open* g = f->global_open;
      /* a session that is ending is established again once it has ended */
      io_cond.wait(mtx, [g] { return ! g->finalizing; });

      if (g->established) {
        /* established:  an open has acted on the name, so it exists */
        if (args && (args->createmode >= RGW_CREATEMODE_GUARDED)) {
          return -EEXIST;
        }
        std::optional<Admitted> trunc{Admitted{}}, resize{Admitted{}};
        if ((want_write && (posix_flags & O_TRUNC) &&
             ! (trunc = admit_size(f, g, 0))) ||
            (args && (args->attr_mask & RGW_SETATTR_SIZE) &&
             ! (resize = admit_size(f, g, args->attrs->st_size)))) {
          return -RGW_ERR_LOCKED;	// §6.2
        }
        /* shared by every v3 client of the file:  upgraded, never
         * downgraded, since a downgrade that returned the last write open
         * would publish another caller's write */
        if (want_write && ! g->is_write_open()) {
          if (int rc = change_open_mode(g, O_RDWR); rc < 0) {
            return rc;
          }
        }
        if (want_write && (posix_flags & O_TRUNC) && f->fsio_hdl) {
          int rc = f->fsio_hdl->ftruncate(&dp, 0, 0);
          local_change();
          if (rc < 0) {
            return rc;
          }
        }
        if (args && args->attr_mask) {
          /* the record exists, so its attributes are a setattr */
          create_stat(args->attrs, args->attr_mask);
          local_change();
          if (args->attr_mask & RGW_SETATTR_SIZE) {
            if (f->fsio_hdl) {
              if (int rc = f->fsio_hdl->ftruncate(&dp, args->attrs->st_size, 0);
                  rc < 0) {
                return rc;
              }
            }
            set_size(args->attrs->st_size);
          }
        }
        open_report(args);
        if (want_write) {
          arm_stateless_timer();
        } else {
          g->reads_allowed = true;	// choose_path() asked
        }
        if (out) {
          *out = g;
        }
        return 0;
      }

      if (deleted()) {
        return -ESTALE;
      }

      /* choose_path() answered from an open which has since closed:  its
       * first_open is empty and there is no FSIO handle to join */
      if (f->fsio_path && ! f->fsio_hdl && ! fo->sal_object) {
        continue;
      }

      file::Open* opened{nullptr};
      if (int rc = do_open(&opened, posix_flags, rgw_openflags | RGW_OPEN_FLAG_V3,
                           args, fo, g); rc < 0) {
        return rc;
      }
      /* a new write session:  its own idle event, matched by gen */
      g->established = true;
      g->reads_allowed = ! want_write;	// choose_path() asked
      ++g->gen;
      g->sole_writer = 0;
      g->mixed = false;
      f->stateless_timer_id = 0;
      /* every stateless open is armed, not just a writer's:  nothing
       * else reclaims one.  v4 tells us when it is done;  v3 does not,
       * so we infer the close, and the cost of inferring it is a held
       * descriptor and a pinned handle until the idle interval */
      arm_stateless_timer();
      if (out) {
        *out = g;
      }
      return 0;
    }
    ldpp_dout_fmt(&dp, 1, "{} {}: no open to join after repeated passes",
                  __func__, object_name());
    return -EAGAIN;
  } /* RGWFileHandle::open_global */

  /* mtx must be held */
  int RGWFileHandle::finalize_global(uint32_t flags, uint64_t gen,
                                     bool discard, bool* last_open,
                                     bool* drop_ref)
  {
    *last_open = false;
    *drop_ref = false;
    file* f = get_if<file>(&variant_type);
    if (! f || ! f->global_open) {
      return 0;
    }
    file::Open* g = f->global_open;
    /* a second finalize (the idle event, an unlink, a close) waits for
     * the first, then finds the session ended */
    io_cond.wait(mtx, [g] { return ! g->finalizing; });
    /* idempotent, and an idle event armed for an earlier session is a
     * no-op:  the pending event holds a reference on this handle and
     * releases it when it runs, so it is left to fire rather than
     * cancelled */
    if (! g->established || (gen && (gen != g->gen))) {
      return 0;
    }
    int rc = finalize_open(g, flags, discard, last_open);
    g->established = false;
    ++g->gen;
    f->stateless_timer_id = 0;
    if (rc < 0) {
      /* a v3 client never closes, so its COMMIT is where it can hear */
      g->publish_err = rc;
    }
    *drop_ref = true;
    return rc;
  } /* RGWFileHandle::finalize_global */

  /* mtx must be held */
  bool RGWFileHandle::global_sole_writer_is(uint64_t client_tag)
  {
    file* f = get_if<file>(&variant_type);
    if (! f || ! f->global_open || ! f->global_open->established) {
      return false;
    }
    file::Open* g = f->global_open;
    /* unknown tags (0) are taken as the same writer */
    const bool last_writer = g->is_write_open() && (f->write_opens == 1);
    return last_writer && ! g->mixed &&
      ((client_tag == 0) || (g->sole_writer == 0) ||
       (g->sole_writer == client_tag));
  } /* RGWFileHandle::global_sole_writer_is */

  /* mtx must be held */
  int RGWFileHandle::finalize_global_for_unlink(uint64_t remover_tag,
                                                bool* last_open,
                                                bool* drop_ref)
  {
    *last_open = false;
    *drop_ref = false;
    file* f = get_if<file>(&variant_type);
    if (! f || ! f->global_open || ! f->global_open->established) {
      return 0;
    }
    /* the writer-tag rules:  the client removing the file may discard a
     * session only it wrote to;  anyone else's data is published first */
    const bool discard = global_sole_writer_is(remover_tag);
    return finalize_global(RGW_CLOSE_FLAG_NONE, 0, discard, last_open,
                           drop_ref);
  } /* RGWFileHandle::finalize_global_for_unlink */

  int RGWFileHandle::close_global(uint32_t flags, uint64_t gen)
  {
    bool last_open{false};
    bool drop_ref{false};
    int rc{0};
    {
      lock_guard guard(mtx);
      rc = finalize_global(flags, gen, false, &last_open, &drop_ref);
    }
    publish_update();			// A.6, before the reference goes
    /* out of the drain's record, then the record's own reference, which
     * may be the handle's last */
    if (last_open) {
      fs->closed(this);
    }
    if (drop_ref) {
      fs->unref(this);
    }
    return rc;
  } /* RGWFileHandle::close_global */

  /* A record's i/o is counted on it from admission to return;  a finalize
   * waits for the count to drain and admits none meanwhile.  A global
   * record's i/o arriving during a finalize goes to the session
   * established after it;  a per-open record's returns -EBADF.  A global
   * record finalized, or (for a write) read-only, is established or
   * upgraded first, outside mtx. */
  static constexpr int global_io_attempts = 3;

  namespace {
    uint64_t iov_bytes(const struct iovec* iov, int cnt)
    {
      uint64_t n{0};
      for (int i = 0; i < cnt; ++i) {
	n += iov[i].iov_len;
      }
      return n;
    }
  } // anonymous namespace

  int RGWFileHandle::readv(file::Open* open,
                           const struct iovec* iov, int iov_cnt,
                           uint64_t offset,
                           uint64_t* bytes_read,
                           uint32_t flags)
  {
    *bytes_read = 0;
    for (int attempt = 0; attempt < global_io_attempts; ++attempt) {
      /* snapshot the handle:  a concurrent close (the idle reaper, or
       * the ULP) may drop the file's reference while i/o is in flight */
      std::shared_ptr<sal::Object::FSIOObject> hdl;
      uint64_t gen{0};
      bool legacy{false};
      uint64_t open_id{0};
      /* D3:  an open of the held slot reads its held binding */
      std::optional<sal::Object::FSIOObject::BindingId> held;
      {
        unique_lock guard(mtx);
        auto f = get_if<file>(&variant_type);
        if (unlikely(! f)) {
          return -EINVAL; // or EISDIR
        }
        if (! open->global && ! open->established) {
          return -EBADF;	/* closed, not yet released */
        }
        if (open->finalizing) {
          if (! open->global) {
            return -EBADF;	/* its holder is closing it */
          }
          /* i/o after the session ends goes to the next one */
          io_cond.wait(guard, [open] { return ! open->finalizing; });
          continue;
        }
        if (open->global && (! open->established || ! open->reads_allowed)) {
          guard.unlock();
          if (int rc = open_global(O_RDONLY, RGW_OPEN_FLAG_V3); rc < 0) {
            return rc == -ENOENT ? -ESTALE : rc;	// §3.1 step 1:  by handle
          }
          continue;
        }
        if (open->posix_flags & O_WRONLY) {
          return -EBADF;
        }
        if (open->global && ! open->is_write_open()) {
          /* only a read-only record's reads defer its finalize:  a
           * writer's session ends at the interval after its last write,
           * however long readers keep reading */
          arm_stateless_timer();
        }
        if (open->held && f->held && f->held->moves && f->fsio_hdl) {
          /* D2:  the name published again:  the held readers join the
           * view.  Best effort:  a failure leaves their reads bound */
          const auto b = f->held->binding;
          for (auto& o : f->opens) {
            o.held = false;
          }
          f->read_opens += f->held->opens;
          f->held.reset();
          CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
          const DoutPrefix dp(cct, dout_subsys, "rgw readv: ");
          if (int r = f->fsio_hdl->merge(&dp, b); r < 0) {
            ldpp_dout_fmt(&dp, 1, "{} {}:  merging the held readers:  {}",
                          __func__, object_name(), r);
          }
        }
        if (open->held && f->held) {
          held = f->held->binding;
        } else if (f->view_changed && f->fsio_hdl &&
                   ((f->write_opens == 0) ||
                    f->fsio_hdl->before_first_write())) {
          /* §4.7 rule 7:  a head read showed the published content
           * replaced, or another gateway's live session:  rebind or follow
           * before reading.  A writing handle's readers follow its writer
           * (rules 2, 6), which moves only before its first write;  the
           * flag stays for the last write's close.  Best effort:  a
           * failure reads what is bound */
          f->view_changed = false;
          CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
          const DoutPrefix dp(cct, dout_subsys, "rgw readv: ");
          if (int r = f->fsio_hdl->revalidate(&dp, 0); r < 0) {
            ldpp_dout_fmt(&dp, 1, "{} {}:  revalidate before a read:  {}",
                          __func__, object_name(), r);
          }
        }
        hdl = f->fsio_hdl;
        gen = open->gen;
        open_id = open->open_id;
        legacy = ! f->fsio_path;
        ++open->in_flight;
      }
      auto admitted = make_scope_guard([this, open] { io_done(open); });
      if (auto hook = io_admitted_hook.load(); unlikely(hook != nullptr)) {
        hook(open);
      }

      if (legacy) {
        /* no FSIO view on this bucket:  the read a handle-based
         * rgw_read() makes */
        for (int i = 0; i < iov_cnt; ++i) {
          size_t nread{0};
          int rc = fs->read(this, offset + *bytes_read, iov[i].iov_len,
                            &nread, iov[i].iov_base, flags);
          if (rc < 0) {
            return rc;
          }
          *bytes_read += nread;
          if (nread < iov[i].iov_len) {
            break;
          }
        }
        return 0;
      }

      if (! hdl) {
        return -EBADF;
      }

      std::optional<Admitted> io{Admitted{}};
      if (open->smb && ! (io = admit(hdl, open_id, RGW_LOCK_READ, offset,
				     iov_bytes(iov, iov_cnt)))) {
        return -RGW_ERR_LOCKED;	// §6.2
      }
      int rc = held ?
        hdl->preadv_held(*held, iov, iov_cnt, offset, bytes_read, flags) :
        hdl->preadv(iov, iov_cnt, offset, bytes_read, flags);
      if ((rc == -EBADF) && open->global) {
        lock_guard guard(mtx);
        if (open->gen != gen) {
          continue;
        }
      }
      return rc;
    }
    return -EBADF;
  } /* readv */

  int RGWFileHandle::writev(file::Open* open,
                            const struct iovec* iov, int iov_cnt,
                            uint64_t offset,
                            uint64_t* bytes_written,
                            uint32_t flags,
                            const struct rgw_call_ctx* ctx)
  {
    *bytes_written = 0;
    for (int attempt = 0; attempt < global_io_attempts; ++attempt) {
      std::shared_ptr<sal::Object::FSIOObject> hdl;
      uint64_t gen{0};
      bool legacy{false};
      uint64_t open_id{0};
      {
        unique_lock guard(mtx);
        auto f = get_if<file>(&variant_type);
        if (unlikely(! f)) {
          return -EINVAL; // or EISDIR
        }
        if (! open->global && ! open->established) {
          return -EBADF;	/* closed, not yet released */
        }
        if (open->finalizing) {
          if (! open->global) {
            return -EBADF;	/* its holder is closing it */
          }
          /* i/o after the session ends goes to the next one */
          io_cond.wait(guard, [open] { return ! open->finalizing; });
          continue;
        }
        if (open->global &&
            (! open->established || ! open->is_write_open())) {
          guard.unlock();
          if (int rc = open_global(O_RDWR, RGW_OPEN_FLAG_V3); rc < 0) {
            return rc == -ENOENT ? -ESTALE : rc;	// §3.1 step 1:  by handle
          }
          continue;
        }
        if (! open->is_write_open()) {
          return -EBADF;
        }
        if (open->global) {
          /* the session's writers, for an unlink's finalize */
          if (ctx && ctx->client_tag) {
            if (! open->sole_writer) {
              open->sole_writer = ctx->client_tag;
            } else if (open->sole_writer != ctx->client_tag) {
              open->mixed = true;
            }
          }
          /* activity on the stateless open defers the idle finalizer */
          arm_stateless_timer();
        }
        /* no shadow check:  every write lies between the handle's
         * begin_write() and its end_write() */
        hdl = f->fsio_hdl;
        gen = open->gen;
        open_id = open->open_id;
        legacy = ! f->fsio_path;
        ++open->in_flight;
      }
      auto admitted = make_scope_guard([this, open] { io_done(open); });
      if (auto hook = io_admitted_hook.load(); unlikely(hook != nullptr)) {
        hook(open);
      }

      if (legacy) {
        /* no FSIO view on this bucket:  the legacy write transaction,
         * which the open's finalize (or close) finishes */
        for (int i = 0; i < iov_cnt; ++i) {
          size_t nwritten{0};
          int rc = write(offset + *bytes_written, iov[i].iov_len, &nwritten,
                         iov[i].iov_base);
          if (rc < 0) {
            return rc;
          }
          *bytes_written += nwritten;
        }
        return 0;
      }

      if (! hdl) {
        return -EBADF;
      }

      const auto io = admit(hdl, open_id, RGW_LOCK_WRITE, offset,
			    iov_bytes(iov, iov_cnt));
      if (! io) {
        return -RGW_ERR_LOCKED;	// §6.2
      }
      int rc = hdl->pwritev(iov, iov_cnt, offset, bytes_written, flags);
      if ((rc == -EBADF) && open->global) {
        lock_guard guard(mtx);
        if (open->gen != gen) {
          continue;
        }
      }
      return rc;
    }
    return -EBADF;
  } /* writev */

  void RGWFileHandle::io_done(file::Open* open)
  {
    lock_guard guard(mtx);
    if ((--open->in_flight == 0) && open->finalizing) {
      io_cond.notify_all();
    }
  } /* RGWFileHandle::io_done */

  int RGWFileHandle::commit(uint64_t offset, uint64_t length, uint32_t flags)
  {
    std::shared_ptr<sal::Object::FSIOObject> hdl;
    {
      unique_lock guard{mtx, std::defer_lock};
      if (likely(! (flags & FLAG_LOCKED))) {
        guard.lock();
      }
      auto f = get_if<file>(&variant_type);
      if (! f) {
        return 0; /* not a file--nothing to make durable */
      }
      if (f->global_open && f->global_open->publish_err) {
        /* an idle finalize failed to publish a v3 writer's data:  the
         * client's COMMIT is the first call that can tell it, once */
        return std::exchange(f->global_open->publish_err, 0);
      }
      hdl = f->fsio_hdl;
    }

    if (! hdl) {
      /* no shadow is attached:  a legacy write cycle, or nothing has
       * been written through this handle.  COMMIT still succeeds */
      return 0;
    }

    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw commit: ");

    return hdl->commit(&dp,
		       rgw::sal::Object::FSIOObject::COMMIT_FLAG_NONE);
  } /* RGWFileHandle::commit */

  std::optional<RGWFileHandle::Admitted> RGWFileHandle::admit(
    const std::shared_ptr<rgw::sal::Object::FSIOObject>& hdl,
    uint64_t open_id, uint8_t access, uint64_t ofs, uint64_t length)
  {
    if (auto slot = hdl->io_admit(open_id, access, ofs, length)) {
      return Admitted{hdl, *slot};
    }
    return std::nullopt;
  }

  std::optional<RGWFileHandle::Admitted> RGWFileHandle::admit_size(
    file* f, file::Open* open, uint64_t size)
  {
    struct stat st;
    if (! f->fsio_hdl || f->fsio_hdl->fstat(&st, 0) != 0) {
      return Admitted{};
    }
    const uint64_t cur = st.st_size;
    const uint64_t lo = std::min(cur, size);
    return admit(f->fsio_hdl, open ? open->open_id : 0, RGW_LOCK_WRITE, lo,
		 std::max(cur, size) - lo);
  }

  int RGWFileHandle::truncate(uint64_t size)
  {
    first_open fo;
    bool fsio;
    if (int rc = choose_path(O_WRONLY, RGW_OPEN_FLAG_NONE, &fo, &fsio); rc < 0) {
      return rc;
    }
    if (! fsio) {
      /* legacy path:  size is advisory until the write cycle ends */
      return 0;
    }

    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw truncate: ");

    file::Open* open{nullptr};
    int rc{0};

    {
      lock_guard guard(mtx);

      file* f = get_if<file>(&variant_type);
      if (! f) {
        return -EISDIR;
      }
      if (deleted()) {
        return -ESTALE;
      }

      if (! f->fsio_hdl) {
        /* no open is held:  the truncate is the whole operation, so
         * take a write open and publish it below */
        rc = do_open(&open, O_RDWR, RGW_OPEN_FLAG_NONE, nullptr, &fo);
        if (!! rc) {
          return rc;
        }
      }
      std::optional<Admitted> resize{Admitted{}};
      if (! open && ! (resize = admit_size(f, nullptr, size))) {
        return -RGW_ERR_LOCKED;	// §6.2, before a write session begins
      }
      const uint32_t writers = f->write_opens;
      if (open) {
        /* its own open does the publish */
      } else if (writers == 0) {
        /* no writer holds it:  the truncate is this handle's write */
        const rgw_owner writer = fs->fsio_writer();
        rc = f->fsio_hdl->begin_write(
          &dp, rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE, &writer);
        if (!! rc) {
          return rc;
        }
      }

      rc = f->fsio_hdl->ftruncate(&dp, size, 0);
      if (!! rc) {
        ldpp_dout_fmt(&dp, 0, "{} {} failed to truncate shadow to {} rc={}",
		      __func__, object_name(), size, rc);
      } else {
        set_size(size);
        if (! open && (writers == 0)) {
          /* readers may be attached, but no writer will publish this */
          f->fsio_view.valid = false;	// §3.9:  the publish moves the head
          /* the session it leaves may live on, another's (§4.6:  an
           * overwrite this truncate began):  GETATTR re-reads the head,
           * as after a writer's close */
          rc = f->fsio_hdl->end_write(
            &dp, rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE);
          f->expire_attrs();
        }
      }
    } /* !LOCKED */

    if (open) {
      /* last (only) writer:  publishes */
      int rc2 = release2(open, RGW_CLOSE_FLAG_NONE);
      if (! rc) {
        rc = rc2;
      }
    }

    return rc;
  } /* RGWFileHandle::truncate */

  int RGWFileHandle::close()
  {
    lock_guard guard(mtx);

    int rc = write_finish(FLAG_LOCKED);

    flags &= ~FLAG_OPEN;
    flags &= ~FLAG_STATELESS_OPEN;

    return rc;
  } /* RGWFileHandle::close */

  /* mtx must be held */
  int RGWFileHandle::finalize_open(file::Open* open, uint32_t flags,
                                   bool discard, bool* last_open)
  {
    int rc{0};
    CephContext* cct = static_cast<CephContext*>(fs->get_fs()->rgw);
    const DoutPrefix dp(cct, dout_subsys, "rgw close2: ");

    *last_open = false;

    /* the session ends with no i/o on the record:  neither FSIO backend
     * orders an i/o in flight against the end of its session (RADOS
     * tests the session before it counts the i/o;  nsfs closes the fd
     * under it) */
    open->finalizing = true;
    io_cond.wait(mtx, [open] { return open->in_flight == 0; });
    auto finalized = make_scope_guard([this, open] {
      open->finalizing = false;
      io_cond.notify_all();
    });

    bool read_open = open->is_read_open();
    bool write_open = open->is_write_open();

    uint32_t close_flags{rgw::sal::Object::FSIOObject::CLOSE_FLAG_NONE};
    uint32_t write_flags{rgw::sal::Object::FSIOObject::WRITE_FLAG_NONE};

    if (unlikely(flags & RGW_CLOSE_FLAG_DETACH)) {
      close_flags |= rgw::sal::Object::FSIOObject::CLOSE_FLAG_DETACH;
    }
    if (discard) {
      close_flags |= rgw::sal::Object::FSIOObject::CLOSE_FLAG_DISCARD;
      write_flags |= rgw::sal::Object::FSIOObject::WRITE_FLAG_DISCARD;
    }

    auto f = std::get_if<file>(&variant_type);
    if (f) {
      /* publish when the last write open is
       * returned, close when all opens returned */
      bool should_close{false};

      if (read_open && open->held && f->held) {
        /* D3:  the held slot's last open gives its binding up */
        if (--(f->held->opens) == 0) {
          if (f->fsio_hdl) {
            if (int r = f->fsio_hdl->release(&dp, f->held->binding); r < 0) {
              ldpp_dout_fmt(&dp, 1, "{} {}:  releasing the held readers:  {}",
                            __func__, object_name(), r);
            }
          }
          f->held.reset();
        }
      } else if (read_open) {
        (f->read_opens)--;
      }
      open->held = false;	// the global record's next establish is the view's
      if (write_open) {
        (f->write_opens)--;
      }
      const bool held_opens = f->held.has_value();

      int publish_rc{0};

      if (write_open) {
        if (f->write_opens == 0) {
          if (f->fsio_hdl && ! deleted()) {
            write_unix_attrs();
            /* a delegation held on this open is returned below, before
             * the handle closes, and after what was written under it is
             * published (FSIO_LOCKING_DESIGN.md §7.4):  the publish
             * first, with the handle live */
            if (f->read_opens > 0 || held_opens || open->deleg_type) {
              publish_rc = f->fsio_hdl->end_write(&dp, write_flags);
              if (!!publish_rc) {
                ldpp_dout_fmt(&dp, 0, "{} {} failed to publish fsio handle ",
			      __func__, object_name());
              } else {
                record_alias();		// A.5
                f->published = true;
              }
            }
            /* write_unix_attrs() cached the session's view;  the publish
             * (end_write(), or close() below) may have rebased it, and
             * sets times and identity only the head holds:  GETATTR
             * re-reads the head */
            f->expire_attrs();
          } else if (! f->fsio_path) {
            /* no FSIO view:  the last writer finishes the legacy write
             * transaction its writes started, or abandons it */
            if (discard) {
              delete f->write_req;
              f->write_req = nullptr;
            } else {
              publish_rc = write_finish(FLAG_LOCKED);
            }
          }
          if (f->read_opens == 0 && ! held_opens) {
            /* last open is returned */
            should_close = true;
          }
        } /* write_opens == 0 */
      } else {
        /* read_open */
        if (f->read_opens == 0 && ! held_opens) {
          /* there is no general action to take here? */
          if (f->write_opens == 0) {
            should_close = true;
          }
        }
      }

      /* the recovery core 2.2:  a close is a barrier, before what the open
       * holds goes;  it cannot be refused, so a failure is its result.  The
       * last writer's publishes, which records */
      if (!open->global && f->fsio_hdl && ! deleted() &&
	  ((write_open && f->write_opens > 0) || open->open_id ||
	   open->deleg_type)) {
	if (int r = f->fsio_hdl->commit(&dp, 0); r < 0) {
	  ldpp_dout_fmt(&dp, 0, "ERROR: {} {}:  the barrier of a close:  {}",
			__func__, object_name(), r);
	  if (!publish_rc) {
	    publish_rc = r;
	  }
	}
      }
      /* §7.4:  released with its open_fd, once its writes are
       * published, while the handle is live */
      return_deleg(open);
      /* §7.2:  a per-open open_fd's locks and queued requests with it */
      if (!open->global && open->open_id && f->fsio_hdl) {
	if (int r = f->fsio_hdl->lock_release(&dp, open->open_id); r < 0) {
	  ldpp_dout_fmt(&dp, 0, "ERROR: {} {}:  releasing open {}'s locks:  "
			"{}", __func__, object_name(), open->open_id, r);
	}
      }
      /* §7.5:  its share deny with it */
      if (open->deny && f->fsio_hdl && open->owner_client) {
	if (int r = f->fsio_hdl->share(&dp, *open->owner_client,
				       open->open_id, 0, open->owner);
	    r < 0) {
	  ldpp_dout_fmt(&dp, 0, "ERROR: {} {}:  removing open {}'s share "
			"deny:  {}", __func__, object_name(), open->open_id, r);
	}
	open->deny = 0;
      }
      /* §9 (R6, (B′)):  no longer reclaimable */
      fsio_client_open(open, false);

      if (should_close) {
        if (f->fsio_hdl) {
          rc = f->fsio_hdl->close(&dp, close_flags);
          if (!! rc) {
            ldpp_dout_fmt(&dp, 0, "{} {} failed to close via fsio handle ",
			  __func__, object_name());
          } else if (f->fsio_hdl->last_publish()) {
            record_alias();		// A.5:  this close published
            f->published = true;
          }
          /* reset fsio handles so re-opens see correct state */
          f->fsio_hdl.reset();
          f->fsio_live.store(nullptr, std::memory_order_release);
          f->held.reset();		// D3:  closed with the handle
          f->removed = false;		// §4.7 rule 8:  its last open ended
          f->content_base.reset();
          f->sal_object.reset();
          f->sal_bucket.reset();    /* nsfs keeps the bucket directory open */
        }

        this->flags &= ~FLAG_OPEN;
        this->flags &= ~FLAG_STATELESS_OPEN;
      }

      if (!! publish_rc) {
        /* the caller's data did not reach the namespace;  that matters
         * more than how the release itself went */
        rc = publish_rc;
      }

      /* remove from opens list */
      auto it = file::open_list::s_iterator_to(*open);
      f->opens.erase(it);
      *last_open = f->opens.empty();
    }

    return rc;
  } /* RGWFileHandle::finalize_open */

  int RGWFileHandle::deleg(file::Open* open,
			   const rgw::sal::Object::FSIOObject::LockClient& client,
			   uint32_t type)
  {
    using FSIOObject = rgw::sal::Object::FSIOObject;
    if (open->global) {
      return -EINVAL;			// no delegation without an open
    }
    lock_guard guard(mtx);
    if (!open->established) {
      return -EBADF;
    }
    auto* f = std::get_if<file>(&variant_type);
    if (!f || !f->fsio_hdl) {
      return -ENOTSUP;
    }
    const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw deleg: ");
    /* §7.4:  no write delegation while another client has the file open here,
     * reading or not, or one whose client is not known:  the class checks
     * other gateways' opens, and ganesha only its own clients' for writing.
     * Not the global open:  NFSv3 i/o looks at delegations each time */
    if (type == RGW_DELEG_WRITE) {
      for (const auto& o : f->opens) {
	const auto& c = o.owner_client ? o.owner_client : o.deleg_client;
	if (&o != open && !o.global &&
	    (!c || c->client_id != client.client_id ||
	     (c->owner_type != RGW_STATE_OWNER_NFS4_OPEN &&
	      c->owner_type != RGW_STATE_OWNER_NFS4_CLIENT))) {
	  return -EAGAIN;
	}
      }
    }
    /* another client's delegation on this open returned first */
    if (open->deleg_type && open->deleg_client->client_id != client.client_id) {
      if (int e = f->fsio_hdl->commit(&dp, 0); e < 0) {
	return e;
      }
      return_deleg(open);
    }
    const uint32_t t = type == RGW_DELEG_WRITE ? FSIOObject::DELEG_WRITE :
      type == RGW_DELEG_READ ? FSIOObject::DELEG_READ : FSIOObject::DELEG_NONE;
    /* the recovery core 2.2:  a delegation's return is a barrier */
    if (!t) {
      if (int e = f->fsio_hdl->commit(&dp, 0); e < 0) {
	return e;
      }
    }
    const int r = f->fsio_hdl->deleg(&dp, client, t);
    if (r < 0) {
      return r;
    }
    const bool held = open->deleg_type != 0;
    if (t && !held) {
      fs->deleg_held(fh.fh_hk, client.client_id, true, t);
    } else if (!t && held) {
      fs->deleg_held(fh.fh_hk, client.client_id, false);
    }
    /* §6.3:  a write delegation is a forward proposal against what the
     * session joined:  its build keeps that generation (fsio_construct) */
    f->fsio_hdl->set_write_delegated(t == FSIOObject::DELEG_WRITE);
    open->deleg_type = t;
    if (t) {
      open->deleg_client = client;
    } else {
      open->deleg_client.reset();
    }
    return 0;
  }

  uint8_t RGWFileHandle::deny_of(uint32_t rgw_deny)
  {
    using deny_t = rgw::fsio::lock_deny;
    return ((rgw_deny & RGW_OPEN_FLAG_DENY_READ) ? deny_t::READ : 0) |
      ((rgw_deny & RGW_OPEN_FLAG_DENY_WRITE) ? deny_t::WRITE : 0) |
      ((rgw_deny & RGW_OPEN_FLAG_DENY_WRITE_MAND) ? deny_t::WRITE_MAND : 0);
  }

  int RGWFileHandle::share(file::Open* open, uint32_t rgw_deny,
			     const rgw::sal::Object::FSIOReclaim* reclaim)
  {
    if (open->global) {
      return rgw_deny ? -EINVAL : 0;
    }
    lock_guard guard(mtx);
    if (!open->established) {
      return -EBADF;
    }
    return set_deny(open, deny_of(rgw_deny), reclaim);
  }

  int RGWFileHandle::set_deny(file::Open* open, uint8_t d,
			      const rgw::sal::Object::FSIOReclaim* reclaim)
  {
    auto* f = std::get_if<file>(&variant_type);
    if (!f || !f->fsio_hdl) {
      return 0;			// without FSIO the caller's alone
    }
    if (d == open->deny) {
      return 0;
    }
    if (!open->owner_client) {
      return -EINVAL;			// a deny is its owner's client's
    }
    const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw share: ");
    const int r = f->fsio_hdl->share(&dp, *open->owner_client,
				     open_id_of(open), d, open->owner, reclaim);
    if (r == 0) {
      open->deny = d;
    }
    return r;
  }

  uint64_t RGWFileHandle::open_id_of(file::Open* open)
  {
    static std::atomic<uint64_t> next_open_id{1};
    if (!open->open_id) {
      open->open_id = next_open_id++;
    }
    return open->open_id;
  }

  int RGWFileHandle::lock(file::Open* open,
			  const rgw::sal::Object::FSIOObject::LockOwner& o_in,
			  uint32_t op, uint8_t type,
			  const rgw::fsio::lock_range& r, void* cookie,
			  bool wait, bool notify,
			  rgw::fsio::lock_conflict* conflict)
  {
    lock_guard guard(mtx);
    if (!open->established) {
      return -EBADF;
    }
    auto* f = std::get_if<file>(&variant_type);
    if (!f || !f->fsio_hdl) {
      return -ENOTSUP;
    }
    const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw lock: ");
    auto o = o_in;
    o.open_id = open_id_of(open);
    switch (op) {
    case RGW_LOCK_OP_TEST:
      return f->fsio_hdl->lock_test(&dp, o, type, r, conflict);
    case RGW_LOCK_OP_UNLOCK:
      /* the recovery core 2.2:  an unlock is a barrier */
      if (int e = f->fsio_hdl->commit(&dp, 0); e < 0) {
	return e;
      }
      return f->fsio_hdl->unlock(&dp, o, r);
    case RGW_LOCK_OP_LOCK:
      /* and a downgrade, which a read lock may be */
      if (type == static_cast<uint8_t>(rgw::fsio::lock_type::READ)) {
	if (int e = f->fsio_hdl->commit(&dp, 0); e < 0) {
	  return e;
	}
      }
      break;
    default:
      return -EINVAL;
    }
    if (!wait) {
      return f->fsio_hdl->lock(&dp, o, type, r, 0, false, {}, conflict);
    }
    /* pending before it is queued:  its event may come at once */
    if (int e = fs->pending_add(cookie, {this, open, o, r, notify});
	e < 0) {
      return e;
    }
    const rgw_fh_hk hk = fh.fh_hk;
    const uint64_t mount = fs->mount_id;
    const uint32_t event = notify ? RGW_LOCK_EVENT_AVAILABLE :
      RGW_LOCK_EVENT_GRANT;
    const int ret = f->fsio_hdl->lock(
      &dp, o, type, r, reinterpret_cast<uintptr_t>(cookie), notify,
      [hk, cookie, mount, event] {
	g_rgwlib->fsio_grant(hk, cookie, mount, event);
      }, conflict);
    if (ret != -EINPROGRESS) {
      fs->pending_remove(cookie);
    }
    return ret;
  }

  int RGWFileHandle::lock_cancel(file::Open* open, void* cookie)
  {
    lock_guard guard(mtx);
    auto* f = std::get_if<file>(&variant_type);
    if (!f || !f->fsio_hdl) {
      return -ENOENT;
    }
    const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw lock: ");
    return f->fsio_hdl->lock_cancel(&dp, reinterpret_cast<uintptr_t>(cookie));
  }

  int RGWLibFS::grant_event(const rgw_lock_event& ev)
  {
    rgw_lock_event_cb cb;
    void* arg;
    {
      std::lock_guard l{pending_mtx};
      auto i = pending_locks.find(ev.cookie);
      if (i == pending_locks.end()) {
	return 0;			// cancelled, or its open closed
      }
      i->second.delivering = true;
    }
    {
      std::lock_guard l{lock_cb_mtx};
      cb = lock_cb;
      arg = lock_cb_arg;
    }
    const int r = cb ? cb(arg, &ev) : -ENOENT;
    PendingLock p;
    {
      std::lock_guard l{pending_mtx};
      auto i = pending_locks.find(ev.cookie);
      p = std::move(i->second);
      pending_locks.erase(i);
    }
    pending_cv.notify_all();
    if (r == -ENOENT && ev.event == RGW_LOCK_EVENT_GRANT) {
      /* nobody waits for it:  the grant released */
      (void)p.fh->lock(p.open, p.owner, RGW_LOCK_OP_UNLOCK, 0, p.range,
		       nullptr, false, false, nullptr);
    }
    return 0;
  }

  void RGWFileHandle::return_deleg(file::Open* open)
  {
    if (!open->deleg_type) {
      return;
    }
    auto* f = std::get_if<file>(&variant_type);
    if (f && f->fsio_hdl) {
      const DoutPrefix dp(fs->get_context(), dout_subsys, "rgw deleg: ");
      if (int r = f->fsio_hdl->deleg(&dp, *open->deleg_client,
				     rgw::sal::Object::FSIOObject::DELEG_NONE);
	  r < 0) {
	ldpp_dout_fmt(&dp, 0, "ERROR: {}: returning the delegation of client {}"
		      " on {}:  {}", __func__, open->deleg_client->client_id,
		      object_name(), r);
      }
    }
    fs->deleg_held(fh.fh_hk, open->deleg_client->client_id, false);
    if (f && f->fsio_hdl &&
	open->deleg_type == rgw::sal::Object::FSIOObject::DELEG_WRITE) {
      f->fsio_hdl->set_write_delegated(false);
    }
    open->deleg_type = 0;
    open->deleg_client.reset();
  }

  int RGWFileHandle::close2(file::Open* open, uint32_t flags)
  {
    if (open->global) {
      /* finalized, never freed:  the file owns it */
      return close_global(flags);
    }

    /* the file's last open returned:  out of the drain's record once mtx
     * is released */
    bool last_open{false};
    auto* lfs = fs;
    auto unrecord = make_scope_guard([&] {
      publish_update();		// A.6, mtx released
      if (last_open) {
	lfs->closed(this);
      }
    });

    lock_guard guard(mtx);
    if (! open->established) {
      return 0;			/* closed already */
    }
    int rc = finalize_open(open, flags, false, &last_open);
    open->established = false;
    return rc;
  } /* RGWFileHandle::close2 */

  int RGWFileHandle::release2(file::Open* open, uint32_t flags)
  {
    bool last_open{false};
    int rc{0};
    {
      lock_guard guard(mtx);
      if (open->established) {
	rc = finalize_open(open, flags, false, &last_open);
	open->established = false;
      }
      ceph_assert(open->in_flight == 0);	/* the caller's i/o has returned */
    }
    publish_update();			// A.6
    /* the record's reference goes first:  the drain's, which closed()
     * returns, keeps the handle until then, and an umount waiting on
     * the drain finds no reference of the record's left */
    auto* lfs = fs;
    delete open;
    if (last_open) {
      lfs->closed(this);
    }
    return rc;
  } /* RGWFileHandle::release2 */

  void RGWFileHandle::close_all()
  {
    if (int rc = close_global(RGW_CLOSE_FLAG_NONE); rc < 0) {
      ldpp_dout_fmt(fs, 0, "{} {} stateless close returned {}", __func__,
		    object_name(), rc);
    }
    for (;;) {
      file::Open* open{nullptr};
      {
	lock_guard guard(mtx);
	file* f = get_if<file>(&variant_type);
	if (! f) {
	  return;
	}
	for (auto& o : f->opens) {
	  if (! o.closing) {
	    open = &o;
	    break;
	  }
	}
	if (! open) {
	  return;
	}
	open->closing = true;
      }
      if (int rc = close2(open, RGW_CLOSE_FLAG_NONE); rc < 0) {
	ldpp_dout_fmt(fs, 0, "{} {} close returned {}", __func__,
		      object_name(), rc);
      }
    }
  } /* RGWFileHandle::close_all */

  RGWFileHandle::file::Open::Open(RGWFileHandle& _fh, uint32_t _posix_flags,
				  bool _global)
    : fh(_fh), posix_flags(_posix_flags), global(_global)
  {
    if (! global) {
      fh.get_fs()->ref(&fh);
      fh.get_fs()->open_made();
    }
  }

  RGWFileHandle::file::Open::~Open()
  {
    if (! global) {
      fh.get_fs()->open_freed();
      fh.get_fs()->unref(&fh);
    }
  }

  RGWFileHandle::file::~file()
  {
    /* an established record holds a reference, so the file cannot be
     * destroyed under one */
    ceph_assert(! global_open || ! global_open->established);
    delete global_open;
    delete write_req;
  }

  void RGWFileHandle::clear_state()
  {
    directory* d = std::get_if<directory>(&variant_type);
    if (d) {
      state.nlink = 2;
      d->last_marker = rgw_obj_key{};
    }
  }

  void RGWFileHandle::advance_mtime(uint32_t flags) {
    /* intended for use on directories, fast-forward mtime so as to
     * ensure a new, higher value for the change attribute */
    unique_lock uniq(mtx, std::defer_lock);
    if (likely(! (flags & RGWFileHandle::FLAG_LOCKED))) {
      uniq.lock();
    }

    /* advance mtime only if stored mtime is older than the
     * configured namespace expiration */
    auto now = real_clock::now();
    auto cmptime = state.mtime;
    cmptime.tv_sec +=
      fs->get_context()->_conf->rgw_nfs_namespace_expire_secs;
    if (cmptime < real_clock::to_timespec(now)) {
      /* sets ctime as well as mtime, to avoid masking updates should
       * ctime inexplicably hold a higher value */
      set_times(now);
    }
  }

  void RGWFileHandle::record_alias()
  {
      auto* f = std::get_if<file>(&variant_type);
      if (! f || ! f->fsio_hdl) {
	return;
      }
      /* the view's mtime is the head this handle last observed:
       * write_unix_attrs() marks the view stale before the publish, so
       * the next change reads it again, and leaves the mtime;  one never
       * read is zero, and no publish's prior is */
      /* DECISIONS 2026-12-22, W4 row 3:  the head as this handle last
       * observed it, and the session's record naming only this handle:
       * another writer's data reaches the record, by its barriers or the
       * shared-file cadence, and names it */
      auto p = f->fsio_hdl->last_publish();
      if (p && p->sole_recorder && p->prior == f->fsio_view.mtime &&
	  f->reported.change != 0 &&
	  f->reported.local_changes == local_changes.load()) {
	f->alias = file::Alias{p->published, f->reported};
      } else {
	f->alias.reset();
      }
      ldout_fmt(fs->get_context(), 10,
		"FSIO:  {}'s alias {}:  publish {}, sole recorder {}, prior {}, "
		"observed {}, reported {}, changed since {}",
		object_name(), f->alias ? "recorded" : "none", !!p,
		p && p->sole_recorder,
		p ? p->prior.time_since_epoch().count() : 0,
		f->fsio_view.mtime.time_since_epoch().count(),
		f->reported.change,
		f->reported.local_changes != local_changes.load());
    }

  void RGWFileHandle::show_written(
    const std::optional<rgw::sal::FSIOWritten>& w, struct stat* st)
  {
    auto* f = std::get_if<file>(&variant_type);
    if (! f || ! w) {
      return;
    }
    /* one no write or truncate has reached starts as the head, and says
     * nothing new */
    const bool newer = w->recorded &&
      w->record_mtime > f->fsio_view.record_mtime;
    if (! newer && ! w->unrecorded) {
      return;				// the view has it all
    }
    uint64_t size = newer ? w->record_size : st->st_size;
    auto mtime = newer ? w->record_mtime :
      real_clock::from_timespec(st->st_mtim);
    if (w->unrecorded) {
      size = std::max(size, w->end);
      mtime = std::max(mtime, w->last);
    }
    st->st_size = state.size = size;
    st->st_blocks = size / 512;
    st->st_mtim = state.mtime = real_clock::to_timespec(mtime);
    if (mtime > real_clock::from_timespec(st->st_ctim)) {
      st->st_ctim = state.ctime = st->st_mtim;	// T9(2)
    }
  }

  uint64_t RGWFileHandle::fsio_report(struct stat* st)
  {
      const auto w = fsio_written();
      show_written(w, st);
      uint64_t c = fsio_change_of(w);
      auto* f = std::get_if<file>(&variant_type);
      if (! f || c == 0) {
	return c;
      }
      if (f->alias) {
	/* any change since ends it:  one made here, a write moving no head
	 * mtime;  a session in the view, this gateway's or another's */
	const auto now = local_changes.load();
	const bool session = f->fsio_view.live || ! f->fsio_view.session.empty();
	if (f->fsio_view.mtime == f->alias->published && ! session &&
	    f->alias->last.local_changes == now) {
	  c = f->alias->last.change;
	  st->st_mtim = f->alias->last.mtime;
	  st->st_ctim = f->alias->last.ctime;
	} else {
	  ldout_fmt(fs->get_context(), 10,
		    "FSIO:  {}'s alias dropped:  head {}, published {}, "
		    "session {}, changed here {}", object_name(),
		    f->fsio_view.mtime.time_since_epoch().count(),
		    f->alias->published.time_since_epoch().count(), session,
		    f->alias->last.local_changes != now);
	  f->alias.reset();
	}
      }
      f->reported = file::Reported{c, st->st_mtim, st->st_ctim,
				   local_changes.load()};
      return c;
    }

  void RGWFileHandle::open_report(const struct rgw_open_args* args)
  {
    if (! args || (! args->attrs_out && ! args->change_out)) {
      return;
    }
    struct stat st;
    struct stat* out = args->attrs_out ? args->attrs_out : &st;
    (void) stat(out, FLAG_LOCKED);
    const uint64_t c = fsio_report(out);
    if (args->change_out) {
      *args->change_out = c;
    }
  }

  void RGWFileHandle::fsio_changed(
    const std::optional<cls_rgw_fsio_view_token>& token)
  {
    using kind = cls_rgw_fsio_view_token::kind;
    lock_guard guard(mtx);
    if (auto* f = std::get_if<file>(&variant_type)) {
      f->expire_attrs();
      if (! token) {
	f->view_changed = true;		// "changed"
      } else if (token->k == kind::published) {
	if (! f->content_base || *f->content_base != token->tail_tag) {
	  f->view_changed = true;
	}
      } else if (token->k == kind::session) {
	f->view_changed = true;
      }
      return;
    }
    /* its own attributes may be what changed */
    std::get<directory>(variant_type).expire_attrs();
    /* a directory's entries:  a forced, monotone advance, its clients'
     * next GETATTR seeing a changed directory (A.5) */
    const auto now = real_clock::now();
    if (real_clock::from_timespec(state.mtime) < now) {
      set_times(now);
    }
  }

  void RGWLibFS::fsio_changed(const rgw_fsio_change& c)
  {
    if (c.key_version != rgw::fh_key_version) {
      return;				// a key no handle here has
    }
    RGWFileHandle* fh = lookup_handle_ref(rgw_fh_hk{c.bucket_hash,
						    c.object_hash});
    if (! fh) {
      return;				// not held by this mount
    }
    fh->fsio_changed(c.token);
    fh->invalidate();			// the up-call, off the watch thread
    if (fh != &root_fh) {
      unref(fh);
    }
  }

  /* §4.4:  a reliable export's changing call returns once every live
   * FSIO gateway has applied what it changed;  a clean stream returns at
   * once.  Best effort:  a failed send is logged, and the call's own
   * result stands */
  void RGWLibFS::fsio_barrier()
  {
    if (fsio_delivery != RGW_FSIO_DELIVERY_RELIABLE) {
      return;
    }
    const DoutPrefix dp(cct, dout_subsys, "rgw fsio barrier: ");
    if (int r = g_rgwlib->get_driver()->fsio_barrier(&dp); r < 0) {
      ldpp_dout_fmt(&dp, 1, "the barrier:  {}", r);
    }
  }

  void RGWLibFS::fsio_entries_changed(RGWFileHandle* dir, const char* name)
  {
    if (dir->is_root()) {
      return;				// "/" lists buckets:  not an object
    }
    const DoutPrefix dp(cct, dout_subsys, "rgw entries changed: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    if (g_rgwlib->get_driver()->load_bucket(
	  &dp, rgw_bucket(user->get_tenant(), dir->bucket_name()), &b,
	  null_yield) < 0) {
      return;
    }
    if (auto* fd = fsio_driver(b.get())) {
      fd->entries_changed(&dp, dir->is_bucket() ? std::string{} :
			  dir->full_object_name(true /* omit_bucket */));
      if (name && b->versioned()) {
	fd->entries_changed(&dp, dir->format_child_name(name,
							false /* is_dir */));
      }
    }
  }

  void RGWLibFS::fsio_trust(bool t)
  {
    const bool was = fsio_trusted.exchange(t);
    /* changes missed while untrusted:  ganesha cached through them */
    if (!t || was) {
      return;
    }
    std::vector<RGWFileHandle*> held;
    fh_cache.for_each([this, &held](RGWFileHandle* fh) {
      if (fh_lru.ref(fh, cohort::lru::FLAG_NONE)) {
	held.push_back(fh);
      }
    }, RGWFileHandle::FHCache::FLAG_LOCK);
    for (auto* fh : held) {
      fh->fsio_changed(std::nullopt);
      fh->invalidate();
      unref(fh);
    }
  }

  void RGWFileHandle::invalidate() {
    RGWLibFS *fs = get_fs();
    if (fs->invalidate_cb) {
      fs->invalidate_cb(fs->invalidate_arg, get_key().fh_hk);
    }
  }

  int RGWFileHandle::overwrite_identity(struct rgw_overwrite_identity* id) const
  {
    const auto* f = get_if<file>(&variant_type);
    if (! f) {
      return 0;
    }
    if (! f->has_overwrite.load(std::memory_order_relaxed)) {
      return 0;				// none under way:  the common case
    }
    const auto o = f->overwrite.load(std::memory_order_acquire);
    if (! o) {
      return 0;
    }
    if (const auto h = f->fsio_live.load(std::memory_order_acquire);
	h && h->writes_session(o->session)) {
      return 0;				// its writers read the session
    }
    /* each member as the object showed it when the overwrite began:  an
     * absent key is the default a handle shows for one (the S3-native
     * identity's per-export defaults, once built, replace these), never
     * the object's current value, which a later change may have widened */
    id->mask = RGW_OVERWRITE_UID | RGW_OVERWRITE_GID | RGW_OVERWRITE_MODE;
    id->uid = (o->present & cls_rgw_fsio_identity::UID) ? o->uid : 0;
    id->gid = (o->present & cls_rgw_fsio_identity::GID) ? o->gid : 0;
    id->mode = (o->present & cls_rgw_fsio_identity::MODE) ? o->mode :
      (RGW_FSIO_DEFAULT_MODE | S_IFREG);
    return 1;
  }

  void RGWFileHandle::publish_update() {
    {
      lock_guard guard(mtx);
      auto* f = get_if<file>(&variant_type);
      if (! f || ! f->published) {
	return;
      }
      f->published = false;
    }
    RGWLibFS *fs = get_fs();
    if (! fs->update_cb) {
      invalidate();
      return;
    }
    struct stat st{};
    uint64_t change{0};
    if (fs->getattr(this, &st, &change) < 0) {
      invalidate();
      return;
    }
    fs->update_cb(fs->update_arg, get_key().fh_hk, &st, change);
  }

  /* eof() runs after the request, whose req_state RGWOp's prefix reads */
  bool RGWListBucketsRequest::eof() {
    ldpp_dout_fmt(rgw_fh->get_fs(), 15, "READDIR offset: {} is_truncated: {}",
		  offset_str(offset), is_truncated);
    return !is_truncated && !rcb_eof;
  }

  bool RGWReaddirRequest::eof() {
    ldpp_dout_fmt(rgw_fh->get_fs(), 15, "READDIR offset: {} next marker: {} is_truncated: {}",
		  offset_str(offset), next_marker, is_truncated);
    return !is_truncated && !rcb_eof;
  }

  int RGWWriteRequest::exec_start() {
    req_state* state = get_state();

    /* Object needs a bucket from this point */
    state->object->set_bucket(state->bucket.get());

    auto compression_type =
      get_driver()->get_compression_type(state->bucket->get_placement_rule());

    /* not obviously supportable */
    ceph_assert(! dlo_manifest);
    ceph_assert(! slo_info);

    counters = rgw::op_counters::get(state);
    rgw::op_counters::inc(counters, l_rgw_op_put_obj, 1);
    op_ret = -EINVAL;

    if (state->object->empty()) {
      ldpp_dout_fmt(this, 0, "{} called on empty object", __func__);
      goto done;
    }

    op_ret = get_params(null_yield);
    if (op_ret < 0)
      goto done;

    op_ret = get_system_versioning_params(state, &olh_epoch, &version_id);
    if (op_ret < 0) {
      goto done;
    }

    /* user-supplied MD5 check skipped (not supplied) */
    /* early quota check skipped--we don't have size yet */
    /* skipping user-supplied etag--we might have one in future, but
     * like data it and other attrs would arrive after open */

    aio.emplace(state->cct->_conf->rgw_put_obj_min_window_size);

    if (state->bucket->versioning_enabled()) {
      if (!version_id.empty()) {
        state->object->set_instance(version_id);
      } else {
	state->object->gen_rand_obj_instance_name();
        version_id = state->object->get_instance();
      }
    }
    processor = get_driver()->get_atomic_writer(this, state->yield, state->object.get(),
					 state->bucket_owner,
					 &state->dest_placement, 0, state->req_id);

    op_ret = processor->prepare(state->yield);
    if (op_ret < 0) {
      ldpp_dout_fmt(this, 20, "processor->prepare() returned ret={}", op_ret);
      goto done;
    }
    filter = &*processor;
    if (compression_type != "none") {
      plugin = Compressor::create(state->cct, compression_type);
      if (! plugin) {
        ldpp_dout_fmt(this, 1, "Cannot load plugin for rgw_compression_type {}",
		      compression_type);
      } else {
        compressor.emplace(state->cct, plugin, filter);
        filter = &*compressor;
      }
    }

  done:
    return op_ret;
  } /* exec_start */

  int RGWWriteRequest::exec_continue()
  {
    req_state* state = get_state();
    op_ret = 0;

    /* check guards (e.g., contig write) */
    if (eio) {
      ldpp_dout_fmt(this, 5, " chunks arrived in wrong order (mounting with -o sync required)");
      return -EIO;
    }

    op_ret = state->bucket->check_quota(this, quota, real_ofs, null_yield, true);
    /* max_size exceed */
    if (op_ret < 0)
      return -EIO;

    size_t len = data.length();
    if (! len)
      return 0;

    hash.Update((const unsigned char *)data.c_str(), data.length());
    op_ret = filter->process(std::move(data), ofs);
    if (op_ret < 0) {
      goto done;
    }
    bytes_written += len;

  done:
    return op_ret;
  } /* exec_continue */

  int RGWWriteRequest::exec_finish()
  {
    buffer::list bl, aclbl, ux_key, ux_attrs;
    map<string, string>::iterator iter;
    unsigned char m[CEPH_CRYPTO_MD5_DIGESTSIZE];
    req_state* state = get_state();
    const req_context rctx{this, state->yield, nullptr};

    size_t osize = rgw_fh->get_size();
    struct timespec octime = rgw_fh->get_ctime();
    struct timespec omtime = rgw_fh->get_mtime();
    real_time appx_t = real_clock::now();

    state->obj_size = bytes_written;
    rgw::op_counters::inc(counters, l_rgw_op_put_obj_b, state->obj_size);

    // flush data in filters
    op_ret = filter->process({}, state->obj_size);
    if (op_ret < 0) {
      goto done;
    }

    op_ret = state->bucket->check_quota(this, quota, state->obj_size, null_yield, true);
    /* max_size exceed */
    if (op_ret < 0) {
      goto done;
    }

    hash.Final(m);

    if (compressor && compressor->is_compressed()) {
      bufferlist tmp;
      RGWCompressionInfo cs_info;
      cs_info.compression_type = plugin->get_type_name();
      cs_info.orig_size = state->obj_size;
      cs_info.compressor_message = compressor->get_compressor_message();
      cs_info.blocks = std::move(compressor->get_compression_blocks());
      encode(cs_info, tmp);
      attrs[RGW_ATTR_COMPRESSION] = tmp;
      ldpp_dout_fmt(this, 20, "storing {} with type={}, orig_size={}, compressor_message={}, blocks={}",
		    RGW_ATTR_COMPRESSION, cs_info.compression_type,
		    cs_info.orig_size, cs_info.compressor_message,
		    cs_info.blocks.size());
    }

    etag.clear();
    etag.reserve(CEPH_CRYPTO_MD5_DIGESTSIZE * 2);
    buf_to_hex(m, std::back_inserter(etag));

    /* bare hex, no trailing NUL:  dump_etag() emits the attribute
     * verbatim, and a stored NUL makes If-Match compare unequal --
     * rgw_string_unquote() yields 32 bytes against a 33-byte value */
    bl.append(etag.c_str(), etag.size());
    emplace_attr(RGW_ATTR_ETAG, std::move(bl));

    policy.encode(aclbl);
    emplace_attr(RGW_ATTR_ACL, std::move(aclbl));

    /* unix attrs */
    rgw_fh->set_mtime(real_clock::to_timespec(appx_t));
    rgw_fh->set_ctime(real_clock::to_timespec(appx_t));
    rgw_fh->set_size(bytes_written);
    rgw_fh->encode_attrs(ux_key, ux_attrs);

    emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));
    emplace_attr(RGW_ATTR_UNIX1, std::move(ux_attrs));

    for (iter = state->generic_attrs.begin(); iter != state->generic_attrs.end();
	 ++iter) {
      buffer::list& attrbl = attrs[iter->first];
      const string& val = iter->second;
      attrbl.append(val.c_str(), val.size() + 1);
    }

    op_ret = rgw_get_request_metadata(this, state->cct, state->info, attrs);
    if (op_ret < 0) {
      goto done;
    }
    encode_delete_at_attr(delete_at, attrs);

    /* Add a custom metadata to expose the information whether an object
     * is an SLO or not. Appending the attribute must be performed AFTER
     * processing any input from user in order to prohibit overwriting. */
    if (unlikely(!! slo_info)) {
      buffer::list slo_userindicator_bl;
      using ceph::encode;
      encode("True", slo_userindicator_bl);
      emplace_attr(RGW_ATTR_SLO_UINDICATOR, std::move(slo_userindicator_bl));
    }

    op_ret = processor->complete(state->obj_size, etag, &mtime, real_time(), attrs,
                                 rgw::cksum::no_cksum, (delete_at ? *delete_at : real_time()),
				 if_match, if_nomatch, nullptr, nullptr, nullptr,
				 rctx, rgw::sal::FLAG_LOG_OP);
    if (op_ret != 0) {
      /* revert attr updates */
      rgw_fh->set_mtime(omtime);
      rgw_fh->set_ctime(octime);
      rgw_fh->set_size(osize);
    }

  done:
    rgw::op_counters::tinc(counters, l_rgw_op_put_obj_lat, state->time_elapsed());
    return op_ret;
  } /* exec_finish */

} /* namespace rgw */

/* librgw */
extern "C" {

void rgwfile_version(int *major, int *minor, int *extra)
{
  if (major)
    *major = LIBRGW_FILE_VER_MAJOR;
  if (minor)
    *minor = LIBRGW_FILE_VER_MINOR;
  if (extra)
    *extra = LIBRGW_FILE_VER_EXTRA;
}

/*
 attach rgw namespace
*/
  int rgw_mount(librgw_t rgw, const char *uid, const char *acc_key,
		const char *sec_key, struct rgw_fs **rgw_fs,
		uint32_t flags)
{
  return rgw_mount3(rgw, uid, acc_key, sec_key, "/", nullptr, rgw_fs, flags);
}

int rgw_mount2(librgw_t rgw, const char *uid, const char *acc_key,
               const char *sec_key, const char *root, struct rgw_fs **rgw_fs,
               uint32_t flags)
{
  return rgw_mount3(rgw, uid, acc_key, sec_key, root, nullptr, rgw_fs, flags);
}

int rgw_mount3(librgw_t rgw, const char *uid, const char *acc_key,
               const char *sec_key, const char *root,
               const struct rgw_mount_args *args, struct rgw_fs **rgw_fs,
               uint32_t flags)
{
  int rc = 0;

  if (args && args->fsio_delivery != RGW_FSIO_DELIVERY_RELAXED &&
      args->fsio_delivery != RGW_FSIO_DELIVERY_RELIABLE) {
    return -EINVAL;
  }

  /* An init that failed leaves no driver, and every path below needs
   * one.  Returning the error is what the caller can act on;  the
   * alternative was a null dereference in the DoutPrefix below, which
   * crashed the whole embedding process -- ganesha, in the case that
   * matters -- instead of reporting a configuration fault. */
  if (! g_rgwlib || ! g_rgwlib->get_driver()) {
    return -EIO;
  }

  /* if the config has no value for path/root, choose "/" */
  RGWLibFS* new_fs{nullptr};
  if(root &&
     (!strcmp(root, ""))) {
    /* stash access data for "mount" */
    new_fs = new RGWLibFS(
      static_cast<CephContext*>(rgw), uid, acc_key, sec_key, "/");
  }
  else {
    /* stash access data for "mount" */
    new_fs = new RGWLibFS(
      static_cast<CephContext*>(rgw), uid, acc_key, sec_key, root);
  }

  ceph_assert(new_fs); /* should we be using ceph_assert? */

  const DoutPrefix dp(g_rgwlib->get_driver()->ctx(), dout_subsys, "rgw mount: ");
  rc = new_fs->authorize(&dp, g_rgwlib->get_driver());
  if (rc != 0) {
    delete new_fs;
    return -EINVAL;
  }
  new_fs->key_root();
  if (args) {
    new_fs->fsio_delivery = args->fsio_delivery;
  }

  /* register fs for shared gc;  §7, a conflicting export refused */
  rc = g_rgwlib->get_fe()->get_process()->register_fs(new_fs);
  if (rc < 0) {
    ldpp_dout_fmt(&dp, 1, "a mount of {} in another delivery mode is live",
		  root ? root : "/");
    delete new_fs;
    return rc;
  }

  struct rgw_fs *fs = new_fs->get_fs();
  fs->rgw = rgw;
  new_fs->fsio_warm();			// §9 (R3), before any reclaim

  /* XXX we no longer assume "/" is unique, but we aren't tracking the
   * roots atm */

  *rgw_fs = fs;

  return 0;
}

namespace rgw {

void RGWLibFS::fsio_warm()
{
  if (!root_is_slash) {
    return;			// an export of a bucket:  not looked up (R3)
  }
  std::vector<std::pair<rgw_bucket, std::string>> heads;
  if (int r = g_rgwlib->get_driver()->fsio_predecessor_heads(this, &heads);
      r < 0) {
    ldpp_dout_fmt(this, 0, "ERROR: FSIO:  the predecessors' heads:  {}",
		  cpp_strerror(-r));
    return;
  }
  if (heads.empty()) {
    return;
  }
  const auto& tenant = get_user()->user_id.tenant;
  size_t found = 0;
  for (const auto& [b, name] : heads) {
    if (b.tenant != tenant) {
      continue;			// its handle key carries its bucket's tenant
    }
    rgw_file_handle* fh = nullptr;
    if (rgw_lookup(get_fs(), get_fs()->root_fh, b.name.c_str(), &fh, nullptr,
		   0, RGW_LOOKUP_FLAG_NONE) < 0) {
      continue;
    }
    for (const auto part : ceph::split(name, "/")) {
      rgw_file_handle* next = nullptr;
      const std::string c{part};
      const int r = rgw_lookup(get_fs(), fh, c.c_str(), &next, nullptr, 0,
			       RGW_LOOKUP_FLAG_NONE);
      rgw_fh_rele(get_fs(), fh, RGW_FH_RELE_FLAG_NONE);
      fh = r < 0 ? nullptr : next;
      if (!fh) {
	break;
      }
    }
    if (fh) {
      std::lock_guard l{fsio_warm_mtx};
      fsio_warmed.push_back(get_rgwfh(fh));
      ++found;
    }
  }
  ldpp_dout_fmt(this, 1, "FSIO:  {} of the predecessors' {} heads looked up, "
		"held until grace's end", found, heads.size());
}

RGWFileHandle* RGWLibFS::fsio_resolve_handle(const rgw_fh_hk& want)
{
  if (!root_is_slash) {
    return nullptr;
  }
  std::vector<std::pair<rgw_bucket, std::string>> heads;
  if (g_rgwlib->get_driver()->fsio_window_heads(this, &heads) < 0 ||
      heads.empty()) {
    return nullptr;
  }
  const auto& tenant = get_user()->user_id.tenant;
  for (const auto& [b, name] : heads) {
    if (b.tenant != tenant) {
      continue;
    }
    /* the key make_fhk() gives the head:  its bucket's, and its name's */
    const auto bucket_hk = rgw::fh_hk_bucket(
      rgw_bucket(tenant, b.name).get_namespaced_name());
    if (bucket_hk.bucket != want.bucket ||
	rgw::fh_key_hash(name) != want.object) {
      continue;
    }
    rgw_file_handle* fh = nullptr;
    if (rgw_lookup(get_fs(), get_fs()->root_fh, b.name.c_str(), &fh, nullptr,
		   0, RGW_LOOKUP_FLAG_NONE) < 0) {
      return nullptr;
    }
    for (const auto part : ceph::split(name, "/")) {
      rgw_file_handle* next = nullptr;
      const std::string c{part};
      const int r = rgw_lookup(get_fs(), fh, c.c_str(), &next, nullptr, 0,
			       RGW_LOOKUP_FLAG_NONE);
      rgw_fh_rele(get_fs(), fh, RGW_FH_RELE_FLAG_NONE);
      if (r < 0) {
	return nullptr;
      }
      fh = next;
    }
    ldpp_dout_fmt(this, 10, "FSIO:  a missed handle found in a reclaim "
		  "window:  {}/{}", b.name, name);
    return get_rgwfh(fh);
  }
  return nullptr;
}

void RGWLibFS::fsio_unwarm()
{
  std::vector<RGWFileHandle*> held;
  {
    std::lock_guard l{fsio_warm_mtx};
    held.swap(fsio_warmed);
  }
  for (auto* fh : held) {
    unref(fh);
  }
}

} // namespace rgw

/*
 register invalidate callbacks
*/
int rgw_register_invalidate(struct rgw_fs *rgw_fs, rgw_fh_callback_t cb,
			    void *arg, uint32_t flags)

{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  return fs->register_invalidate(cb, arg, flags);
}

int rgw_get_overwrite_identity(struct rgw_fs *rgw_fs,
			       struct rgw_file_handle *fh,
			       struct rgw_overwrite_identity *id,
			       uint32_t flags)
{
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh || ! id) {
    return -EINVAL;
  }
  return rgw_fh->overwrite_identity(id);
}

int rgw_register_update(struct rgw_fs *rgw_fs, rgw_fh_update_callback_t cb,
			void *arg, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  return fs->register_update(cb, arg, flags);
}

/*
 register lock and delegation event callbacks (FSIO_LOCKING_DESIGN.md §7.6)
*/
int rgw_register_lock_events(struct rgw_fs *rgw_fs, rgw_lock_event_cb cb,
			     void *arg, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  return fs->register_lock_events(cb, arg, flags);
}

/*
 detach rgw namespace
*/
int rgw_umount(struct rgw_fs *rgw_fs, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  fs->close();
  return 0;
}

/*
  get filesystem attributes
*/
int rgw_statfs(struct rgw_fs *rgw_fs,
	       struct rgw_file_handle *parent_fh,
	       struct rgw_statvfs *vfs_st, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  /* zeroed, not left to the driver:  a driver which does not implement
   * cluster_stat() returns 0 without touching this, and reporting stack
   * garbage as free space is worse than reporting nothing */
  RGWClusterStat stats{};

  int rc = g_rgwlib->get_driver()->cluster_stat(stats);
  if (rc < 0) {
    ldpp_dout_fmt(fs, -1, "ERROR: getting total cluster usage: {}",
		  cpp_strerror(-rc));
    return rc;
  }

  //Set block size to 1M.
  constexpr uint32_t CEPH_BLOCK_SHIFT = 20;
  vfs_st->f_bsize = 1 << CEPH_BLOCK_SHIFT;
  vfs_st->f_frsize = 1 << CEPH_BLOCK_SHIFT;
  vfs_st->f_blocks = stats.kb >> (CEPH_BLOCK_SHIFT - 10);
  vfs_st->f_bfree = stats.kb_avail >> (CEPH_BLOCK_SHIFT - 10);
  vfs_st->f_bavail = stats.kb_avail >> (CEPH_BLOCK_SHIFT - 10);
  vfs_st->f_files = stats.num_objects;
  vfs_st->f_ffree = -1;
  vfs_st->f_fsid[0] = fs->get_fsid();
  vfs_st->f_fsid[1] = fs->get_fsid();
  vfs_st->f_flag = 0;
  vfs_st->f_namemax = 4096;
  return 0;
}

/*
  generic create -- create an empty regular file
*/
int rgw_create(struct rgw_fs *rgw_fs, struct rgw_file_handle *parent_fh,
	       const char *name, struct stat *st, uint32_t mask,
	       struct rgw_file_handle **fh, uint32_t posix_flags,
	       uint32_t flags)
{
  using std::get;

  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* parent = get_rgwfh(parent_fh);

  if ((! parent) ||
      (parent->is_root()) ||
      (parent->is_file())) {
    /* bad parent */
    return -EINVAL;
  }

  MkObjResult fhr = fs->create(parent, name, st, mask, flags);
  RGWFileHandle *nfh = get<0>(fhr); // nullptr if !success

  if (nfh) {
    *fh = nfh->get_fh();
    fs->fsio_entries_changed(parent);
    fs->fsio_barrier();
  }

  return get<1>(fhr);
} /* rgw_create */

/*
  create a symbolic link
 */
int rgw_symlink(struct rgw_fs *rgw_fs, struct rgw_file_handle *parent_fh,
        const char *name, const char *link_path, struct stat *st, uint32_t mask,
        struct rgw_file_handle **fh, uint32_t posix_flags,
        uint32_t flags)
{
  using std::get;

  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* parent = get_rgwfh(parent_fh);

  if ((! parent) ||
      (parent->is_root()) ||
      (parent->is_file())) {
    /* bad parent */
    return -EINVAL;
  }

  MkObjResult fhr = fs->symlink(parent, name, link_path, st, mask, flags);
  RGWFileHandle *nfh = get<0>(fhr); // nullptr if !success

  if (nfh) {
    *fh = nfh->get_fh();
    fs->fsio_entries_changed(parent);
    fs->fsio_barrier();
  }

  return get<1>(fhr);
} /* rgw_symlink */

/*
  create a new directory
*/
int rgw_mkdir(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *parent_fh,
	      const char *name, struct stat *st, uint32_t mask,
	      struct rgw_file_handle **fh, uint32_t flags)
{
  using std::get;

  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* parent = get_rgwfh(parent_fh);

  if (! parent) {
    /* bad parent */
    return -EINVAL;
  }

  MkObjResult fhr = fs->mkdir(parent, name, st, mask, flags);
  RGWFileHandle *nfh = get<0>(fhr); // nullptr if !success

  if (nfh) {
    *fh = nfh->get_fh();
    fs->fsio_entries_changed(parent);
    fs->fsio_barrier();
  }

  return get<1>(fhr);
} /* rgw_mkdir */

/*
  rename object
*/
int rgw_rename(struct rgw_fs *rgw_fs,
	       struct rgw_file_handle *src, const char* src_name,
	       struct rgw_file_handle *dst, const char* dst_name,
	       uint32_t flags)
{
  return rgw_rename2(rgw_fs, src, src_name, dst, dst_name, nullptr, flags);
}

int rgw_rename2(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *src, const char* src_name,
		struct rgw_file_handle *dst, const char* dst_name,
		const struct rgw_call_ctx* ctx, uint32_t flags)
{
  if (flags & ~RGW_RENAME_FLAG_MASK) {
    return -EINVAL;
  }
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);

  RGWFileHandle* src_fh = get_rgwfh(src);
  RGWFileHandle* dst_fh = get_rgwfh(dst);
  if ((! src_fh) || (! dst_fh)) {
    /* bad handle */
    return -EINVAL;
  }

  /* §9 (R6, M2):  neither name while a dead incarnation's lock state
   * there awaits its clients' reclaims */
  if (int r = src_fh->fsio_reclaim_hold(src_name); r < 0) {
    return r;
  }
  if (int r = dst_fh->fsio_reclaim_hold(dst_name); r < 0) {
    return r;
  }
  int rc = fs->rename(src_fh, dst_fh, src_name, dst_name, flags, ctx);
  if (rc == 0) {
    fs->fsio_entries_changed(src_fh, src_name);
    fs->fsio_entries_changed(dst_fh, dst_name);
    fs->fsio_barrier();
  }
  return rc;
}

/*
  remove file or directory
*/
int rgw_unlink(struct rgw_fs *rgw_fs, struct rgw_file_handle *parent_fh,
	       const char *name, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* parent = get_rgwfh(parent_fh);
  if (! parent) {
    /* bad handle */
    return -EINVAL;
  }

  if (int r = parent->fsio_reclaim_hold(name); r < 0) {
    return r;			// §9 (R6, M2)
  }
  int rc = fs->unlink(parent, name);
  if (rc == 0) {
    fs->fsio_entries_changed(parent, name);
    fs->fsio_barrier();
  }
  return rc;
}

int rgw_unlink2(struct rgw_fs *rgw_fs, struct rgw_file_handle *parent_fh,
		const char *name, const struct rgw_call_ctx* ctx,
		uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* parent = get_rgwfh(parent_fh);
  if (! parent) {
    /* bad handle */
    return -EINVAL;
  }

  if (int r = parent->fsio_reclaim_hold(name); r < 0) {
    return r;			// §9 (R6, M2)
  }
  int rc = fs->unlink(parent, name, RGWFileHandle::FLAG_NONE, ctx);
  if (rc == 0) {
    fs->fsio_entries_changed(parent, name);
    fs->fsio_barrier();
  }
  return rc;
}

/*
  object versions (S3 versioning)
*/
int rgw_set_versioning(struct rgw_fs *rgw_fs,
		       struct rgw_file_handle *bucket_fh,
		       uint32_t status, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* bucket = get_rgwfh(bucket_fh);
  if (!bucket || !bucket->is_bucket()) {
    return -EINVAL;
  }
  int s;
  switch (status) {
  case RGW_VERSIONING_ENABLED:
    s = VersioningEnabled;
    break;
  case RGW_VERSIONING_SUSPENDED:
    s = VersioningSuspended;
    break;
  default:
    return -EINVAL;
  }
  RGWSetVersioningRequest req(fs->get_context(), g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
			      bucket->bucket_name(), s);
  int rc = g_rgwlib->get_fe()->execute_req(&req);
  return rc ? rc : req.get_ret();
}

int rgw_list_versions(struct rgw_fs *rgw_fs,
		      struct rgw_file_handle *bucket_fh,
		      const char *prefix, const char *delimiter,
		      const char *key_marker, const char *version_id_marker,
		      uint32_t max,
		      rgw_version_cb cb, rgw_prefix_cb prefix_cb, void *arg,
		      bool *truncated, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* bucket = get_rgwfh(bucket_fh);
  if (!bucket || !bucket->is_bucket() || !cb) {
    return -EINVAL;
  }
  rgw_obj_key marker{key_marker ? key_marker : "",
		     version_id_marker ? version_id_marker : ""};
  RGWListVersionsRequest req(fs->get_context(), g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
			     bucket->bucket_name(), prefix ? prefix : "",
			     delimiter ? delimiter : "", std::move(marker),
			     max, cb, prefix_cb, arg);
  int rc = g_rgwlib->get_fe()->execute_req(&req);
  if (!rc) {
    rc = req.get_ret();
  }
  if (!rc && truncated) {
    *truncated = req.truncated();
  }
  return rc;
}

int rgw_unlink_version(struct rgw_fs *rgw_fs,
		       struct rgw_file_handle *bucket_fh, const char *name,
		       const char *version_id, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* bucket = get_rgwfh(bucket_fh);
  if (!bucket || !bucket->is_bucket() || !name || !version_id) {
    return -EINVAL;
  }
  const std::string oname{name}, vid{version_id};
  RGWDeleteVersionRequest req(fs->get_context(), g_rgwlib->get_driver()->get_user(fs->get_user()->user_id),
			      bucket->bucket_name(), oname, vid);
  int rc = g_rgwlib->get_fe()->execute_req(&req);
  rc = rc ? rc : req.get_ret();
  fs->fsio_barrier();
  return rc;
}

/*
  lookup object by name (POSIX style)
*/
int rgw_lookup(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *parent_fh, const char* path,
	      struct rgw_file_handle **fh,
	      struct stat *st, uint32_t mask, uint32_t flags)
{
  if (flags & ~RGW_LOOKUP_FLAG_MASK) {
    return -EINVAL;
  }
  //CephContext* cct = static_cast<CephContext*>(rgw_fs->rgw);
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);

  RGWFileHandle* parent = get_rgwfh(parent_fh);
  if ((! parent) ||
      (! parent->is_dir())) {
    /* bad parent */
    return -EINVAL;
  }

  RGWFileHandle* rgw_fh;
  LookupFHResult fhr;

  if (parent->is_root()) {
    /* special: parent lookup--note lack of ref()! */
    if (unlikely((strcmp(path, "..") == 0) ||
		 (strcmp(path, "/") == 0))) {
      rgw_fh = parent;
    } else {
      RGWLibFS::BucketStats bstat;
      fhr = fs->stat_bucket(parent, path, bstat, RGWFileHandle::FLAG_NONE);
      rgw_fh = get<0>(fhr);
      if (! rgw_fh)
	return -ENOENT;
    }
  } else {
    /* special: after readdir--note extra ref()! */
    if (unlikely((strcmp(path, "..") == 0))) {
      rgw_fh = parent;
      ldpp_dout_fmt(fs, 17, "{} BANG {}", __func__, *rgw_fh);
      fs->ref(rgw_fh);
    } else {
      enum rgw_fh_type fh_type = fh_type_of(flags);

      uint32_t sl_flags = (flags & RGW_LOOKUP_FLAG_RCB)
	? RGWFileHandle::FLAG_IN_CB
	: RGWFileHandle::FLAG_EXACT_MATCH;

      bool fast_attrs= fs->get_context()->_conf->rgw_nfs_s3_fast_attrs;

      if ((flags & RGW_LOOKUP_FLAG_RCB) && fast_attrs) {
	/* FAKE STAT--this should mean, interpolate special
	 * owner, group, and perms masks */
	fhr = fs->fake_leaf(parent, path, fh_type, st, mask, sl_flags);
      } else {
	if ((fh_type == RGW_FS_TYPE_DIRECTORY) && fast_attrs) {
	  /* trust cached dir, if present */
	  fhr = fs->lookup_fh(parent, path, RGWFileHandle::FLAG_DIRECTORY);
	  if (get<0>(fhr)) {
	    rgw_fh = get<0>(fhr);
	    goto done;
	  }
	}
	fhr = fs->stat_leaf(parent, path, fh_type, sl_flags);
      }
      if (! get<0>(fhr)) {
	if (get<1>(fhr) & RGWFileHandle::FLAG_RETRY) {
	  return -EAGAIN;
	}
	if (! (flags & RGW_LOOKUP_FLAG_CREATE))
	  return -ENOENT;
	else {
	  fhr = fs->lookup_fh(parent, path, RGWFileHandle::FLAG_CREATE);
	  /* The object does not exist and the caller asked for it to be
	   * created:  both halves of the intent are known here and nowhere
	   * else, so record it on the handle.  rgw_open() needs it -- see
	   * the note there.  (RGWFileHandle::FLAG_CREATE in fhr's flags word
	   * is not this:  that is a transient "just minted" bit returned to
	   * the caller, not durable state.) */
	  if (get<0>(fhr)) {
	    get<0>(fhr)->open_for_create();
	  }
	}
      }
      rgw_fh = get<0>(fhr);
    }
  } /* !root */

done:
  struct rgw_file_handle *rfh = rgw_fh->get_fh();
  *fh = rfh;

  return 0;
} /* rgw_lookup */

/*
  lookup object by handle (NFS style)
*/
int rgw_lookup_handle(struct rgw_fs *rgw_fs, struct rgw_fh_hk *fh_hk,
		      struct rgw_file_handle **fh, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);

  RGWFileHandle* rgw_fh = fs->lookup_handle(*fh_hk);
  if (! rgw_fh) {
    /* §9 (R6):  a failed-over client's handle, a head a dead incarnation
     * held state on, while its reclaim window is open */
    rgw_fh = fs->fsio_resolve_handle(*fh_hk);
  }
  if (! rgw_fh) {
    /* not found */
    return -ENOENT;
  }

  struct rgw_file_handle *rfh = rgw_fh->get_fh();
  *fh = rfh;

  return 0;
}

/*
 * release file handle
 */
int rgw_fh_rele(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  ldpp_dout_fmt(fs, 17, "{} {}", __func__, *rgw_fh);

  fs->unref(rgw_fh);
  return 0;
}

/*
   get unix attributes for object
*/
int rgw_getattr(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *fh, struct stat *st, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  return fs->getattr(rgw_fh, st);
}

int rgw_getattr2(struct rgw_fs *rgw_fs,
		 struct rgw_file_handle *fh, struct stat *st,
		 uint64_t *change, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  return fs->getattr(rgw_fh, st, change);
}

/*
  set unix attributes for object
*/
int rgw_setattr(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *fh, struct stat *st,
		uint32_t mask, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  int rc = fs->setattr(rgw_fh, st, mask, flags);
  rgw_fh->local_change();
  fs->fsio_barrier();
  return rc;
}

/*
   truncate file
*/
int rgw_truncate(struct rgw_fs *rgw_fs,
		 struct rgw_file_handle *fh, uint64_t size, uint32_t flags)
{
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  if (! rgw_fh->is_file()) {
    return -EISDIR;
  }
  if (int r = rgw_fh->fsio_reclaim_hold(); r < 0) {
    return r;			// §9 (R6, M2)
  }

  int rc = rgw_fh->truncate(size);
  rgw_fh->local_change();
  rgw_fh->get_fs()->fsio_barrier();
  return rc;
}

/*
   open file
*/
int rgw_open(struct rgw_fs *rgw_fs,
	     struct rgw_file_handle *fh, uint32_t posix_flags, uint32_t flags)
{
  if (flags & ~RGW_OPEN_FLAG_MASK) {
    return -EINVAL;
  }
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  /* the stateless (NFSv3) open:  no open token is returned to the
   * ULP, so librgw keeps the Open on the file handle and reclaims it
   * from rgw_close(), or from the idle reaper if no close arrives */
  if (! rgw_fh->is_file()) {
    return -EISDIR;
  }

  /* v1 compatibility.  rgw_lookup(RGW_LOOKUP_FLAG_CREATE) on an object
   * which did not exist recorded the caller's intent to create it, so
   * supply what that implies rather than requiring the caller to say it
   * twice.
   *
   * This keeps one v1 contract across drivers.  Where there is no FSIO
   * view the open is bookkeeping and nothing had to be said:  the write
   * transaction created the object at rgw_close(), so
   * lookup(CREATE)/open/write/close worked with posix_flags 0.  Where the
   * open is a real openat(), the same sequence is an O_RDONLY open of an
   * object that does not exist -- -ENOENT, after which the write has no
   * open to use and returns -EPERM, one call downstream of the cause.
   * Inferring here means a v1 consumer moving from rados to a
   * filesystem-backed driver does not have to change.  Inferred before
   * the path is chosen, so the open's request sees the create;  the
   * legacy open keeps the caller's flags. */
  uint32_t fsio_posix = posix_flags, fsio_flags = flags;
  if (rgw_fh->creating()) {
    if (! (fsio_posix & (O_WRONLY|O_RDWR))) {
      fsio_posix |= O_RDWR;
    }
    fsio_flags |= RGW_OPEN_FLAG_CREATE;
  }

  RGWFileHandle::first_open fo;
  bool fsio;
  if (int rc = rgw_fh->choose_path(fsio_posix, fsio_flags, &fo, &fsio);
      rc < 0) {
    return rc;
  }

  /* No positional view:  the open is bookkeeping, as it was before the
   * FSIO path existed, and rgw_close() completes the write transaction
   * through close(). */
  if (! fsio) {
    return rgw_fh->open(flags);
  }

  if (fsio_posix & O_TRUNC) {
    if (int r = rgw_fh->fsio_reclaim_hold(); r < 0) {
      return r;			// §9 (R6, M2), as rgw_open2()'s
    }
  }
  /* do_open() clears FLAG_CREATING on success, for open2 as well as this
   * path -- see the note there */
  int rc = rgw_fh->open_global(fsio_posix, fsio_flags, &fo);
  rgw_fh->get_fs()->fsio_barrier();	// a create or truncate
  return rc;
}

namespace {
/* §9 (R6, M2;  DECISIONS 2026-12-28, (43a-2)):  an open that truncates is a
 * size change */
int open_resize_hold(RGWFileHandle* rgw_fh, uint32_t posix_flags,
		     const struct rgw_open_args* args = nullptr)
{
  if (! (posix_flags & O_TRUNC) &&
      ! (args && (args->attr_mask & RGW_SETATTR_SIZE))) {
    return 0;
  }
  return rgw_fh->fsio_reclaim_hold();
}
} // anonymous namespace

/*
   open file, tracking open file handles
*/
int rgw_open2(struct rgw_fs* rgw_fs, struct rgw_file_handle* fh,
              rgw_open_fd* open_fd /* OUT */, struct rgw_open_args* args,
              uint32_t posix_flags, uint32_t flags)
{
  if (flags & ~RGW_OPEN_FLAG_MASK) {
    return -EINVAL;
  }
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  if (!rgw_fh->is_file())
    return -EISDIR;

  /* §7.5:  share denies, on a per-open open_fd only, under its owner */
  const uint32_t deny = flags & RGW_OPEN_FLAG_DENY_MASK;
  const bool smb = flags & RGW_OPEN_FLAG_SMB;	// §6.2, likewise
  const bool reclaim = flags & RGW_OPEN_FLAG_RECLAIM;	// §9, likewise
  if ((deny || smb || reclaim) && (flags & RGW_OPEN_FLAG_V3)) {
    return -EINVAL;
  }
  const rgw_state_owner* owner = args ? args->owner : nullptr;
  if (owner && (flags & RGW_OPEN_FLAG_V3)) {
    return -EINVAL;
  }
  if (deny && !owner) {
    return -EINVAL;
  }
  std::optional<rgw::sal::Object::FSIOObject::LockClient> owner_client;
  if (owner) {
    auto bad = [](uint32_t len, const char* p) {
      return len > RGW_STATE_OWNER_MAX || (len && !p);
    };
    if (owner->owner_type < RGW_STATE_OWNER_NFS4_LOCK ||
	owner->owner_type > RGW_STATE_OWNER_SMB ||
	bad(owner->client_len, owner->client) ||
	bad(owner->owner_len, owner->owner) ||
	bad(owner->reclaim_len, owner->reclaim)) {
      return -EINVAL;
    }
    auto& c = owner_client.emplace();
    c.owner_type = owner->owner_type;
    c.client_id = owner->client_id;
    if (owner->client_len) {
      c.client.assign(owner->client, owner->client_len);
    }
    if (owner->reclaim_len) {
      c.client_owner.assign(owner->reclaim, owner->reclaim_len);
    }
  }
  std::string owner_bytes;
  if (owner && owner->owner_len) {
    owner_bytes.assign(owner->owner, owner->owner_len);
  }
  flags &= ~(RGW_OPEN_FLAG_DENY_MASK | RGW_OPEN_FLAG_SMB |
	     RGW_OPEN_FLAG_RECLAIM);
  if (int r = open_resize_hold(rgw_fh, posix_flags, args); r < 0) {
    return r;
  }
  /* §9 (R3, R6, DECISIONS 2026-12-12 (B′)):  the open recorded for its
   * open-owner at a dead incarnation, and its denies, retired before it
   * joins;  none, nothing to reclaim */
  std::optional<rgw::sal::Object::FSIOReclaim> rec;
  boost::container::flat_set<uint64_t> recorded;
  bool delegated = false;		// proved by its client's delegation
  const bool writer = posix_flags & (O_WRONLY | O_RDWR);
  if (reclaim && owner_client) {
    boost::container::flat_map<uint64_t, uint64_t> from;
    if (int r = rgw_fh->fsio_reclaim_open(*owner_client, owner_bytes, writer,
					  &from, &recorded, &delegated);
	r < 0) {
      return r == -ESRCH ? -RGW_ERR_NO_GRACE : r;
    }
    rec.emplace(rgw::sal::Object::FSIOReclaim{owner_client->client_owner,
					      std::move(from)});
  }
  RGWFileHandle::file::Open* open{nullptr};
  int rc;
  if (flags & RGW_OPEN_FLAG_V3) {
    /* the file's global open:  shared, persistent, librgw's to finalize */
    rc = rgw_fh->open_global(posix_flags, flags, nullptr, args, &open);
  } else {
    rc = rgw_fh->open2(&open, posix_flags, flags, args,
		       rec ? &*rec : nullptr);
  }
  if (rc == 0) {
    open->smb = smb;
    rgw_fh->set_owner(open, std::move(owner_client), std::move(owner_bytes));
  }
  if (rc == 0 && deny) {
    if (rc = rgw_fh->share(open, deny, rec ? &*rec : nullptr); rc < 0) {
      /* refused:  the open not made */
      (void)rgw_fh->close2(open, RGW_CLOSE_FLAG_NONE);
      (void)rgw_fh->release2(open, RGW_RELEASE_FLAG_NONE);
      open = nullptr;
    }
  }
  /* §9 (R6, (B′)):  the reclaimed open's record retired, guarded:  gone,
   * its window ended meanwhile, and the open is not kept.  So one proved by
   * its client's delegation, which stays for its own reclaim */
  if (rc == 0 && (delegated || !recorded.empty())) {
    if (int r = delegated ?
	rgw_fh->fsio_client_delegated(*open->owner_client, writer) :
	rgw_fh->fsio_retire_client_open(*open->owner_client, open->owner,
					recorded);
	r < 0) {
      (void)rgw_fh->close2(open, RGW_CLOSE_FLAG_NONE);
      (void)rgw_fh->release2(open, RGW_RELEASE_FLAG_NONE);
      open = nullptr;
      rc = r == -ESRCH ? -RGW_ERR_NO_GRACE : r;
    }
  }
  if (rc == 0 && open) {
    rgw_fh->fsio_client_open(open, true);	// §9 (R6, (B′)), not waited
  }
  *open_fd = open_to_fd(open);
  if (rc == -ETXTBSY) {
    /* a reclaim's deny meets only its predecessor's opens, until they are
     * expired (§9):  reclaimed again later */
    return reclaim ? -EAGAIN : -RGW_ERR_SHARE_DENIED;
  }
  /* §3.1 step 1:  an open is by handle -- the name was resolved by
   * rgw_lookup(), whose ENOENT a missing name gets -- so an object gone
   * since, with no create asked, is ESTALE */
  const bool creates = (flags & RGW_OPEN_FLAG_CREATE) ||
    (args && args->createmode != RGW_CREATEMODE_NONE);
  if (rc == -ENOENT && ! creates) {
    return -ESTALE;
  }
  /* §4.4, A.5:  a create by open changes its directory's entries, as
   * rgw_create() does;  an unchecked one of an existing name sends one
   * needlessly */
  if (rc == 0 && creates && rgw_fh->get_parent()) {
    static_cast<RGWLibFS*>(rgw_fs->fs_private)->fsio_entries_changed(
      rgw_fh->get_parent());
  }
  static_cast<RGWLibFS*>(rgw_fs->fs_private)->fsio_barrier();
  return rc;
}

/*
   close file
*/
int rgw_close(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *fh, uint32_t flags)
{
  if (flags & ~RGW_CLOSE_FLAG_MASK) {
    return -EINVAL;
  }
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }
  int rc;

  if (rgw_fh->get_global_open()) {
    /* established:  finalized now */
    rc = rgw_fh->close_global(flags);
  } else {
    /* legacy (non-FSIO) write transaction, if any */
    rc = rgw_fh->close();
  }

  auto fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  fs->fsio_barrier();			// a publish
  if (flags & RGW_CLOSE_FLAG_RELE) {
    fs->unref(rgw_fh);
  }

  return rc;
}

/*
   change the access mode of an open, without returning it
*/
int rgw_reopen2(rgw_open_fd open_fd, uint32_t posix_flags, uint32_t flags)
{
  /* the access mode from posix_flags;  flags the share denies alone
   * (§7.5), any other refused rather than ignored */
  if (flags & ~RGW_OPEN_FLAG_DENY_MASK) {
    return -EINVAL;
  }
  auto open = fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }
  if (open->global) {
    /* shared by every caller of the file:  its mode follows its i/o */
    return -EINVAL;
  }

  if (int r = open_resize_hold(&open->fh, posix_flags); r < 0) {
    return r;
  }
  const int rc = open->fh.reopen2(open, posix_flags,
				  flags & RGW_OPEN_FLAG_DENY_MASK);
  return rc == -ETXTBSY ? -RGW_ERR_SHARE_DENIED : rc;
}

int rgw_close2(rgw_open_fd open_fd, uint32_t flags)
{
  if (flags & ~RGW_CLOSE_FLAG_MASK) {
    return -EINVAL;
  }
  auto open = fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }

  auto& rgw_fh = open->fh;
  auto fs = rgw_fh.get_fs();

  /* §7.2:  no GRANT after the close, one in delivery waited for */
  if (!open->global) {
    fs->pending_drain(open);
  }
  int rc = rgw_fh.close2(open, flags);
  fs->fsio_barrier();			// a publish

  if (flags & RGW_CLOSE_FLAG_RELE) {
    fs->unref(&rgw_fh);
  }
  return rc;
}

/*
   a delegation (FSIO_LOCKING_DESIGN.md §7.4)
*/
int rgw_deleg(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	      rgw_open_fd open_fd, const struct rgw_state_owner *owner,
	      uint32_t type, uint32_t flags)
{
  if (flags != RGW_DELEG_FLAG_NONE || !owner || type > RGW_DELEG_WRITE) {
    return -EINVAL;
  }
  /* §7.1:  lengths within the cap, no NULL with a length;  a delegation's
   * owner is a v4 client */
  auto bad = [](uint32_t len, const char* p) {
    return len > RGW_STATE_OWNER_MAX || (len && !p);
  };
  if (owner->owner_type != RGW_STATE_OWNER_NFS4_CLIENT ||
      bad(owner->client_len, owner->client) ||
      bad(owner->owner_len, owner->owner) ||
      bad(owner->reclaim_len, owner->reclaim)) {
    return -EINVAL;
  }
  auto open = fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (&open->fh != rgw_fh) {
    return -EINVAL;
  }
  rgw::sal::Object::FSIOObject::LockClient c;
  c.owner_type = owner->owner_type;
  c.client_id = owner->client_id;
  if (owner->reclaim_len) {
    c.client_owner.assign(owner->reclaim, owner->reclaim_len);
  }
  return rgw_fh->deleg(open, c, type);
}

/*
   the caller's grace period has ended (FSIO_LOCKING_DESIGN.md §9)
*/
int rgw_grace_ended(librgw_t rgw, uint32_t flags)
{
  if (flags != RGW_GRACE_FLAG_NONE || !rgw::g_rgwlib) {
    return -EINVAL;
  }
  const DoutPrefix dp(static_cast<CephContext*>(rgw), dout_subsys,
		      "rgw grace: ");
  /* the predecessors' heads, held for reclaims since mount (R3) */
  rgw::g_rgwlib->get_fe()->get_process()->for_each_fs(
    [](rgw::RGWLibFS* fs) { fs->fsio_unwarm(); });
  return rgw::g_rgwlib->get_driver()->fsio_grace_ended(&dp);
}

/*
   a byte-range lock (FSIO_LOCKING_DESIGN.md §7.2)
*/
int rgw_lock(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	     rgw_open_fd open_fd, const struct rgw_state_owner *owner,
	     uint32_t op, uint32_t type, uint64_t offset, uint64_t length,
	     struct rgw_lock_conflict *conflict, void *cookie,
	     uint32_t flags)
{
  constexpr uint32_t known = RGW_LOCK_MANDATORY | RGW_LOCK_WINDOWS |
    RGW_LOCK_WAIT | RGW_LOCK_RECLAIM |
    RGW_LOCK_TO_EOF | RGW_LOCK_NOTIFY;
  if ((flags & ~known) || !owner || op < RGW_LOCK_OP_LOCK ||
      op > RGW_LOCK_OP_CANCEL ||
      ((flags & RGW_LOCK_RECLAIM) && op != RGW_LOCK_OP_LOCK)) {
    return -EINVAL;
  }
  const bool wait = flags & RGW_LOCK_WAIT;
  const bool notify = flags & RGW_LOCK_NOTIFY;
  if (notify && !wait && op != RGW_LOCK_OP_CANCEL) {
    return -EINVAL;
  }
  if ((flags & RGW_LOCK_MANDATORY) && wait && !notify) {
    return -EINVAL;			// §6.2:  granted only once confirmed
  }
  if ((op == RGW_LOCK_OP_LOCK || op == RGW_LOCK_OP_TEST) &&
      type != RGW_LOCK_READ && type != RGW_LOCK_WRITE) {
    return -EINVAL;
  }
  if ((wait && (op != RGW_LOCK_OP_LOCK || !cookie)) ||
      (op == RGW_LOCK_OP_CANCEL && !cookie)) {
    return -EINVAL;
  }
  auto bad = [](uint32_t len, const char* p) {
    return len > RGW_STATE_OWNER_MAX || (len && !p);
  };
  if (owner->owner_type < RGW_STATE_OWNER_NFS4_LOCK ||
      owner->owner_type > RGW_STATE_OWNER_SMB ||
      bad(owner->client_len, owner->client) ||
      bad(owner->owner_len, owner->owner) ||
      bad(owner->reclaim_len, owner->reclaim)) {
    return -EINVAL;
  }
  const bool windows = flags & RGW_LOCK_WINDOWS;
  const bool to_eof = flags & RGW_LOCK_TO_EOF;
  const rgw::fsio::lock_range r{offset, to_eof ? 0 : length, to_eof};
  if (!r.valid(windows)) {
    return -EINVAL;
  }
  auto open = fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (&open->fh != rgw_fh) {
    return -EINVAL;
  }
  rgw::sal::Object::FSIOObject::LockOwner o;
  o.client.owner_type = owner->owner_type;
  o.client.client_id = owner->client_id;
  if (owner->client_len) {
    o.client.client.assign(owner->client, owner->client_len);
  }
  if (owner->reclaim_len) {
    o.client.client_owner.assign(owner->reclaim, owner->reclaim_len);
  }
  o.owner_id = owner->owner_id;
  if (owner->owner_len) {
    o.owner.assign(owner->owner, owner->owner_len);
  }
  o.windows = windows;
  o.mandatory = flags & RGW_LOCK_MANDATORY;
  o.reclaim = flags & RGW_LOCK_RECLAIM;
  if (op == RGW_LOCK_OP_CANCEL) {
    /* §7.2:  queued, removed;  granted (or never queued), released;  no
     * GRANT for cookie after this returns */
    auto fs = rgw_fh->get_fs();
    if (fs->pending_cancel(cookie) && rgw_fh->lock_cancel(open, cookie) == 0) {
      return 0;
    }
    if (!notify) {
      (void)rgw_fh->lock(open, o, RGW_LOCK_OP_UNLOCK, 0, r, nullptr, false,
			 false, nullptr);
    }
    return 0;
  }
  rgw::fsio::lock_conflict c;
  const int ret = rgw_fh->lock(open, o, op, type, r, cookie, wait, notify,
			       &c);
  if (ret == -ESRCH && o.reclaim) {
    return -RGW_ERR_NO_GRACE;	// librgw's interface code (§9, R6)
  }
  if (ret == -EAGAIN && conflict) {
    conflict->type = static_cast<uint32_t>(c.type);
    conflict->offset = c.range.offset;
    conflict->length = c.range.length;
    conflict->flags = (c.range.to_eof ? RGW_LOCK_CONFLICT_TO_EOF : 0) |
      (!c.range.to_eof && c.range.length == 0 ?
       RGW_LOCK_CONFLICT_ZERO_LENGTH : 0);
  }
  return ret;
}

/*
   free a per-open open_fd
*/
int rgw_release2(rgw_open_fd open_fd, uint32_t flags)
{
  if (flags != RGW_RELEASE_FLAG_NONE) {
    return -EINVAL;
  }
  auto open = fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }
  if (open->global) {
    /* the file owns it */
    return -EINVAL;
  }
  open->fh.get_fs()->pending_drain(open);
  return open->fh.release2(open, RGW_CLOSE_FLAG_NONE);
}

int rgw_readdir(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *parent_fh, uint64_t *offset,
		rgw_readdir_cb rcb, void *cb_arg, bool *eof,
		uint32_t flags)
{
  if (flags & ~RGW_READDIR_FLAG_MASK) {
    return -EINVAL;
  }
  RGWFileHandle* parent = get_rgwfh(parent_fh);
  if (! parent) {
    /* bad parent */
    return -EINVAL;
  }

  ldpp_dout_fmt(parent->get_fs(), 15, "{} offset={}", __func__,
		*offset);

  if ((*offset == 0) &&
      (flags & RGW_READDIR_FLAG_DOTDOT)) {
    /* send '.' and '..' with their NFS-defined offsets */
    rcb(".", cb_arg, 1, nullptr, 0, RGW_LOOKUP_FLAG_DIR);
    rcb("..", cb_arg, 2, nullptr, 0, RGW_LOOKUP_FLAG_DIR);
  }

  int rc = parent->readdir(rcb, cb_arg, offset, eof, flags);
  return rc;
} /* rgw_readdir */

/* enumeration continuing from name */
int rgw_readdir2(struct rgw_fs *rgw_fs,
		 struct rgw_file_handle *parent_fh, const char *name,
		 rgw_readdir_cb rcb, void *cb_arg, bool *eof,
		 uint32_t flags)
{
  if (flags & ~RGW_READDIR_FLAG_MASK) {
    return -EINVAL;
  }
  RGWFileHandle* parent = get_rgwfh(parent_fh);
  if (! parent) {
    /* bad parent */
    return -EINVAL;
  }

  ldpp_dout_fmt(parent->get_fs(), 15, "{} offset={}", __func__,
		((name) ? name : "(nil)"));

  if ((! name) &&
      (flags & RGW_READDIR_FLAG_DOTDOT)) {
    /* send '.' and '..' with their NFS-defined offsets */
    rcb(".", cb_arg, 1, nullptr, 0, RGW_LOOKUP_FLAG_DIR);
    rcb("..", cb_arg, 2, nullptr, 0, RGW_LOOKUP_FLAG_DIR);
  }

  int rc = parent->readdir(rcb, cb_arg, name, eof, flags);
  return rc;
} /* rgw_readdir2 */

/* project offset of dirent name */
int rgw_dirent_offset(struct rgw_fs *rgw_fs,
		      struct rgw_file_handle *parent_fh,
		      const char *name, int64_t *offset,
		      uint32_t flags)
{
  RGWFileHandle* parent = get_rgwfh(parent_fh);
  if ((! parent)) {
    /* bad parent */
    return -EINVAL;
  }
  std::string sname{name};
  int rc = parent->offset_of(sname, offset, flags);
  return rc;
}

/*
   read data from file
*/
int rgw_read(struct rgw_fs *rgw_fs,
	     struct rgw_file_handle *fh, uint64_t offset,
	     size_t length, size_t *bytes_read, void *buffer,
	     uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  RGWFileHandle::first_open fo;
  bool fsio{false};
  if (rgw_fh->is_file()) {
    if (int rc = rgw_fh->choose_path(O_RDONLY, RGW_OPEN_FLAG_V3, &fo, &fsio,
				     true); rc < 0) {
      return rc;
    }
  }
  if (fsio) {
    /* stateless read:  attach to the shadow if one exists, else to
     * the published object;  a reader never creates a shadow.  The
     * record is the file's, so its pointer outlives a finalize */
    RGWFileHandle::file::Open* open{nullptr};
    int rc = rgw_fh->open_global(O_RDONLY, RGW_OPEN_FLAG_V3, &fo, nullptr,
				 &open);
    if (!! rc) {
      return rc;
    }
    struct iovec iov{buffer, length};
    uint64_t nread{0};
    rc = rgw_fh->readv(open, &iov, 1, offset, &nread, flags);
    *bytes_read = nread;
    return rc;
  }

  return fs->read(rgw_fh, offset, length, bytes_read, buffer, flags);
}

int rgw_readv(rgw_open_fd open_fd,
              const struct iovec* iov, int iov_cnt,
              uint64_t offset, uint64_t* bytes_read,    
              uint32_t flags)
{
  auto open = rgw::fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }
  return open->fh.readv(open, iov, iov_cnt, offset, bytes_read, flags);
}

/*
   read symbolic link
*/
int rgw_readlink(struct rgw_fs *rgw_fs,
	     struct rgw_file_handle *fh, uint64_t offset,
	     size_t length, size_t *bytes_read, void *buffer,
	     uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  return fs->readlink(rgw_fh, offset, length, bytes_read, buffer, flags);
}

/*
   write data to file
*/
int rgw_write(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *fh, uint64_t offset,
	      size_t length, size_t *bytes_written, void *buffer,
	      uint32_t flags)
{
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }
  int rc;

  *bytes_written = 0;

  if (! rgw_fh->is_file())
    return -EISDIR;

  /* both paths return EPERM for a v4 write with no open;  checked before
   * the choice, which would otherwise run the open's request */
  if (! rgw_fh->is_open() && ! (flags & RGW_OPEN_FLAG_V3)) {
    return -EPERM;
  }

  RGWFileHandle::first_open fo;
  bool fsio;
  rc = rgw_fh->choose_path(O_WRONLY, flags, &fo, &fsio, true);
  if (rc < 0) {
    return rc;
  }

  if (fsio) {
    /* a v4 write needs an open already;  a v3 one establishes the
     * file's global record, or upgrades it to write */
    if (! (flags & RGW_OPEN_FLAG_V3) && ! rgw_fh->get_global_open()) {
      return -EPERM;
    }
    RGWFileHandle::file::Open* open{nullptr};
    rc = rgw_fh->open_global(O_RDWR, flags, &fo, nullptr, &open);
    if (!! rc) {
      return rc;
    }
    struct iovec iov{buffer, length};
    uint64_t nwritten{0};
    /* flags here are rgw_write()'s, in the open namespace;  the write
     * takes none */
    rc = rgw_fh->writev(open, &iov, 1, offset, &nwritten,
			RGW_WRITE_FLAG_NONE);
    *bytes_written = nwritten;
    rgw_fh->local_change();
    rgw_fh->get_fs()->fsio_barrier();	// a first write's view switch
    return rc;
  }

  if (! rgw_fh->is_open()) {
    if (flags & RGW_OPEN_FLAG_V3) {
      rc = rgw_fh->open(flags);
      if (!! rc)
	return rc;
    } else
      return -EPERM;
  }

  rc = rgw_fh->write(offset, length, bytes_written, buffer);

  return rc;
} /* rgw_write */

int rgw_writev2(rgw_open_fd open_fd,
                const struct iovec* iov, int iov_cnt,
                uint64_t offset, uint64_t* bytes_written,
                const struct rgw_call_ctx* ctx, uint32_t flags)
{
  *bytes_written = 0;

  auto open = fd_to_open(open_fd);
  if (! open) {
    return -EBADF;
  }
  auto rgw_fh = &(open->fh);

  if (! rgw_fh->is_file())
    return -EISDIR;

  /* open_fd is a live open token, so no implicit open is required;  a
   * finalized global one is opened again by writev() */
  int rc = rgw_fh->writev(open, iov, iov_cnt, offset, bytes_written, flags,
			  ctx);
  rgw_fh->local_change();
  rgw_fh->get_fs()->fsio_barrier();	// a first write's view switch
  return rc;
}

int rgw_writev(rgw_open_fd open_fd,
               const struct iovec* iov, int iov_cnt,
               uint64_t offset, uint64_t* bytes_written,
               uint32_t flags)
{
  return rgw_writev2(open_fd, iov, iov_cnt, offset, bytes_written, nullptr,
		     flags);
}



/*
   sync written data
*/
int rgw_fsync(struct rgw_fs *rgw_fs, struct rgw_file_handle *handle,
	      uint32_t flags)
{
  RGWFileHandle* rgw_fh = get_rgwfh(handle);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  /* FSAL_RGW calls this for a stable (FILE_SYNC) write, so it has to
   * be a real fsync of the shadow, not a no-op */
  return rgw_fh->commit(0, 0, RGWFileHandle::FLAG_NONE);
}

int rgw_commit(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	       uint64_t offset, uint64_t length, uint32_t flags)
{
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  return rgw_fh->commit(offset, length, RGWFileHandle::FLAG_NONE);
}

/*
  extended attributes
 */

int rgw_getxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		  rgw_xattrlist *attrs, rgw_getxattr_cb cb, void *cb_arg,
		  uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  return fs->getxattrs(rgw_fh, attrs, cb, cb_arg, flags);
}

int rgw_lsxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		 rgw_xattrstr *filter_prefix /* ignored */,
		 rgw_getxattr_cb cb, void *cb_arg, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  return fs->lsxattrs(rgw_fh, filter_prefix, cb, cb_arg, flags);
}

int rgw_setxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		  rgw_xattrlist *attrs, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  int rc = fs->setxattrs(rgw_fh, attrs, flags);
  rgw_fh->local_change();
  fs->fsio_barrier();
  return rc;
}

int rgw_rmxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		 rgw_xattrlist *attrs, uint32_t flags)
{
  RGWLibFS *fs = static_cast<RGWLibFS*>(rgw_fs->fs_private);
  RGWFileHandle* rgw_fh = get_rgwfh(fh);
  if (! rgw_fh) {
    /* bad handle */
    return -EINVAL;
  }

  int rc = fs->rmxattrs(rgw_fh, attrs, flags);
  rgw_fh->local_change();
  fs->fsio_barrier();
  return rc;
}

} /* extern "C" */
