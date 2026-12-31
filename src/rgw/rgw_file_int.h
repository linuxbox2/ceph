// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#pragma once

#include "rgw_sal.h"
#include "include/rados/rgw_file.h"

/* internal header */
#include <cstdint>
#include <memory>
#include <fcntl.h>
#include <string.h>
#include <string_view>
#include <sys/stat.h>
#include <stdint.h>
#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <deque>
#include <algorithm>
#include <functional>
#include <boost/intrusive_ptr.hpp>
#include <boost/range/adaptor/reversed.hpp>
#include <boost/container/flat_map.hpp>
#include <boost/optional.hpp>
#include "xxhash.h"
#include "rgw_fh_key.h"
#include "rgw_fsio_notify.h"
#include "include/buffer.h"
#include "common/cohort_lru.h"
#include "common/ceph_timer.h"
#include "common/dout_fmt.h"
#include "rgw_common.h"
#include "rgw_lib.h"
#include "rgw_ldap.h"
#include "rgw_token.h"
#include "rgw_putobj_processor.h"
#include "rgw_aio_throttle.h"
#include "rgw_compression.h"
#include "rgw_perf_counters.h"
#include "rgw_cksum.h"
#include "rgw_unix_fields.h"


/* XXX
 * ASSERT_H somehow not defined after all the above (which bring
 * in common/debug.h [e.g., dout])
 */
#include "include/ceph_assert.h"


#define RGW_RWXMODE  (S_IRWXU | S_IRWXG | S_IRWXO)

#define RGW_RWMODE (RGW_RWXMODE &			\
		      ~(S_IXUSR | S_IXGRP | S_IXOTH))

/* an FSIO-served file with no mode of its own (an S3 PUT's), AWS S3 Files'
 * default (FSIO_RADOS_DESIGN.md §4.6) */
#define RGW_FSIO_DEFAULT_MODE (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)

/* and a directory's */
#define RGW_FSIO_DEFAULT_DIR_MODE (S_IRWXU | S_IRGRP | S_IXGRP |	\
				   S_IROTH | S_IXOTH)


namespace rgw {

  template <typename T>
  static inline void ignore(T &&) {}


  namespace bi = boost::intrusive;
  typedef bi::link_mode<bi::safe_link> link_mode;  

  class RGWLibFS;
  class RGWFileHandle;
  class RGWWriteRequest;

  inline bool operator <(const struct timespec& lhs,
			 const struct timespec& rhs) {
    if (lhs.tv_sec == rhs.tv_sec)
      return lhs.tv_nsec < rhs.tv_nsec;
    else
      return lhs.tv_sec < rhs.tv_sec;
  }

  inline bool operator ==(const struct timespec& lhs,
			  const struct timespec& rhs) {
    return ((lhs.tv_sec == rhs.tv_sec) &&
	    (lhs.tv_nsec == rhs.tv_nsec));
  }

  /*
   * XXX
   * 64-bit, non-cryptographic (but extremely sensitive) hash.
   */
  struct fh_key
  {
    rgw_fh_hk fh_hk {};
    uint32_t version;

    static constexpr uint64_t seed = rgw::fh_key_seed;

    fh_key() : version(0) {}

    fh_key(const rgw_fh_hk& _hk)
      : fh_hk(_hk), version(0) {
      // nothing
    }

    fh_key(const uint64_t bk, const uint64_t ok)
      : version(0) {
      fh_hk.bucket = bk;
      fh_hk.object = ok;
    }

    void encode(buffer::list& bl) const {
      ENCODE_START(2, 1, bl);
      encode(fh_hk.bucket, bl);
      encode(fh_hk.object, bl);
      encode(rgw::fh_key_version, bl);
      ENCODE_FINISH(bl);
    }

    void decode(bufferlist::const_iterator& bl) {
      DECODE_START(2, bl);
      decode(fh_hk.bucket, bl);
      decode(fh_hk.object, bl);
      if (struct_v >= 2) {
	decode(version, bl);
      }
      DECODE_FINISH(bl);
    }
  }; /* fh_key */

} /* namespace rgw */

template <>
struct fmt::formatter<rgw::fh_key> {
  constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }
  auto format(const rgw::fh_key& fhk, format_context& ctx) const {
    return fmt::format_to(ctx.out(), "<fh_key: bucket={}; object={}>",
			  fhk.fh_hk.bucket, fhk.fh_hk.object);
  }
};

namespace rgw {

  WRITE_CLASS_ENCODER(fh_key);

  inline bool operator<(const fh_key& lhs, const fh_key& rhs)
  {
    return ((lhs.fh_hk.bucket < rhs.fh_hk.bucket) ||
	    ((lhs.fh_hk.bucket == rhs.fh_hk.bucket) &&
	      (lhs.fh_hk.object < rhs.fh_hk.object)));
  }

  inline bool operator>(const fh_key& lhs, const fh_key& rhs)
  {
    return (rhs < lhs);
  }

  inline bool operator==(const fh_key& lhs, const fh_key& rhs)
  {
    return ((lhs.fh_hk.bucket == rhs.fh_hk.bucket) &&
	    (lhs.fh_hk.object == rhs.fh_hk.object));
  }

  inline bool operator!=(const fh_key& lhs, const fh_key& rhs)
  {
    return !(lhs == rhs);
  }

  inline bool operator<=(const fh_key& lhs, const fh_key& rhs)
  {
    return (lhs < rhs) || (lhs == rhs);
  }

  using boost::container::flat_map;

  typedef std::tuple<bool, bool> DecodeAttrsResult;

  class RGWFileHandle : public cohort::lru::Object
  {
    struct rgw_file_handle fh;
    std::mutex mtx;
    /* a record's i/o drained, or its finalize done */
    std::condition_variable_any io_cond;
    /* a lookup of its attributes over (file::lookups_over) */
    std::condition_variable attrs_cond;

    RGWLibFS* fs;
    RGWFileHandle* bucket;
    RGWFileHandle* parent;
    std::atomic_int64_t file_ondisk_version; // version of unix attrs, file only
    /* const */ std::string name; /* XXX file or bucket name */
    /* const */ fh_key fhk;

    using lock_guard = std::lock_guard<std::mutex>;
    using unique_lock = std::unique_lock<std::mutex>;

    /* TODO: keeping just the last marker is sufficient for
     * nfs-ganesha 2.4.5; in the near future, nfs-ganesha will
     * be able to hint the name of the next dirent required,
     * from which we can directly synthesize a RADOS marker.
     * using marker_cache_t = flat_map<uint64_t, rgw_obj_key>;
     */

    struct State {
      uint64_t dev;
      uint64_t size;
      uint64_t nlink;
      uint32_t owner_uid; /* XXX need Unix attr */
      uint32_t owner_gid; /* XXX need Unix attr */
      mode_t unix_mode;
      struct timespec ctime;
      struct timespec mtime;
      struct timespec atime;
      uint32_t version;
      State() : dev(0), size(0), nlink(1), owner_uid(0), owner_gid(0), unix_mode(0),
		ctime{0,0}, mtime{0,0}, atime{0,0}, version(0) {}
    } state;

  public:
    struct file {

      std::atomic<int32_t> fd_next{2};

      typedef bi::list_member_hook<link_mode> list_hook;

      class Open {
      public:
        RGWFileHandle& fh;
        list_hook file_open_hook;
        uint32_t posix_flags;
        /* taken by a closer, under the handle's mtx, which close2()
         * releases before it takes it again:  the drain skips it */
        bool closing{false};
        /* D3:  its slot:  the view, or the held slot (file::held).  Under
         * the handle's mtx */
        bool held{false};

        /* the file's global (stateless, NFSv3) open:  one per file,
         * allocated at its first V3 open and freed with the file, so the
         * rgw_open_fd a consumer holds for it stays valid.  It is
         * established and finalized in place, never freed by a close;
         * its posix_flags hold the access mode only */
        const bool global;
        /* the record's session is live:  set when it is opened (a
         * per-open record) or established (the global), cleared by its
         * finalize.  A per-open record is freed by its release, never by
         * a close.  Under the handle's mtx;  the fields below it to mixed
         * are the global record's alone */
        bool established{false};
        /* the write session:  advanced at each establish and each
         * finalize, so an idle event armed for one session is a no-op
         * in any other */
        uint64_t gen{0};
        /* a finalize's failed publish, until COMMIT returns it */
        int publish_err{0};
        /* the session's one known writer (rgw_call_ctx::client_tag), 0
         * while none is known;  mixed once a second known writer wrote */
        uint64_t sole_writer{0};
        bool mixed{false};
        /* i/o admitted on the record and not yet returned, and a finalize
         * waiting for it:  a session ends with none in flight, and none is
         * admitted while it waits.  Both under the handle's mtx */
        uint32_t in_flight{0};
        bool finalizing{false};
        /* a global record's session:  a read of it has been authorized (its
         * write is, by is_write_open()).  Under the handle's mtx */
        bool reads_allowed{false};
        /* FSIO_LOCKING_DESIGN.md §7.4:  the delegation granted on this
         * open, returned at its close.  Under the handle's mtx */
        std::optional<rgw::sal::Object::FSIOObject::LockClient> deleg_client;
        uint32_t deleg_type{0};
        /* §7.5:  the share deny this open holds on the file (the lock
         * record's bits), removed at its close;  with open_id, the key of
         * its deny in the lock record.  Under the handle's mtx */
        uint8_t deny{0};
        /* §7.5:  its owner's client (rgw_open_args.owner), whose row its
         * deny is kept under;  none, it may deny nothing */
        std::optional<rgw::sal::Object::FSIOObject::LockClient> owner_client;
        /* its open-owner's bytes (rgw_open_args.owner), which its deny
         * and its CLIENT_OPEN hint carry (§9, R6) */
        std::string owner;
        /* §9 (R6, DECISIONS 2026-12-12 (B′)):  its CLIENT_OPEN hint set,
         * removed at its close */
        bool client_open{false};
        uint64_t open_id{0};
        /* §6.2:  RGW_OPEN_FLAG_SMB, set before the open_fd is returned */
        bool smb{false};

        /* a global record takes no handle reference here:  it holds one
         * only while established, taken and returned explicitly */
        Open(RGWFileHandle& _fh, uint32_t _posix_flags, bool _global = false);
        ~Open();

        inline bool is_read_open()
        {
          return !(posix_flags & (O_WRONLY | O_RDWR));
        }

        inline bool is_write_open()
        {
          return ((posix_flags & O_WRONLY) || (posix_flags & O_RDWR));
        }
      }; /* Open */

      using open_list =
          bi::list<Open, bi::member_hook<Open, bi::list_member_hook<link_mode>,
                                         &Open::file_open_hook>>;
      open_list opens;

      /* the global (stateless, NFSv3) record, once a V3 open made it:
       * on opens only while established;  owned here and freed with the
       * file;  returned by rgw_open2(RGW_OPEN_FLAG_V3) as an rgw_open_fd */
      Open* global_open{nullptr};
      uint64_t stateless_timer_id{0};

      /* whether this open's bucket is versioned, resolved once when the
       * stateless open is created and held for its life.  The finalize
       * interval differs between versioned and unversioned buckets and
       * arm_stateless_timer() runs on every writev, so it cannot ask
       * each time;  resolving per open keeps re-arms free while a new
       * write session still picks up the bucket's current state. */
      bool versioned_bucket{false};

      /* read_opens counts read-only opens;  an O_RDWR open is
       * counted in write_opens only (cf. Open::is_read_open) */
      uint32_t read_opens{0};
      uint32_t write_opens{0};

      inline open_list::size_type open_count() { return opens.size(); }

      std::unique_ptr<rgw::sal::Bucket> sal_bucket;
      std::unique_ptr<rgw::sal::Object> sal_object;
      /* shared so that in-flight i/o survives a concurrent close */
      std::shared_ptr<sal::Object::FSIOObject> fsio_hdl;
      /* stage 4:  fsio_hdl, published where it is set and reset, for the
       * overwrite access check's lock-free writer test */
      std::atomic<std::shared_ptr<sal::Object::FSIOObject>> fsio_live;
      /* design §7:  whether this file's opens take the FSIO path, from its
       * first open's RGWOpenRequest;  read only while it has an open */
      bool fsio_path{false};
      /* when the cached attributes last came from the head
       * (set_fsio_stat(), or GETATTR's re-read):  GETATTR re-reads past
       * rgw_nfs_attr_revalidate_secs, at once if never.  Under mtx */
      ceph::mono_time attrs_read{};
      /* §4.6, A.5:  bumped by every invalidation, and every change made
       * here, so a head read in flight when one comes installs nothing and
       * reads again.  Under mtx */
      uint64_t inval_seq{0};
      void expire_attrs() {
	attrs_read = {};		// GETATTR re-reads the head
	++inval_seq;
      }
      /* §4.3a Part 2, item 5 (D-14):  lookups of the attributes begun and
       * over, one at a time, and the last one's result, which whoever waited
       * for it uses (RGWLibFS::lookup_attrs()).  Under mtx */
      struct AttrLookup {
	int rc{0};			// the driver's
	bool served{true};		// the bucket's driver serves FSIO
	bool session{false};		// this handle's session's, not by name
	bool dir{false};		// the name is a directory's
      };
      uint64_t lookups_begun{0}, lookups_over{0};
      AttrLookup last_lookup;
      /* a change guarded on fsio_view was refused:  the next one reads a view
       * of its own first.  Under mtx */
      bool view_refused{false};
      /* §4.7 rule 7:  a head read showed the view changed since the
       * readers' binding (what a reader should rebind to or follow);  the
       * next READ revalidates first and clears it.  Under mtx */
      bool view_changed{false};
      /* §4.7 rule 7:  the published content the handle's readers follow
       * from, the last head view's tail tag:  kept when fsio_view is
       * dropped for a change's re-read;  none until the first.  Under mtx */
      std::optional<std::string> content_base;
      /* §4.7 rule 8:  a GETATTR found the name gone while the handle held
       * opens:  its readers keep their content, and follow nothing, until
       * its last open ends.  Under mtx */
      bool removed{false};
      /* §3.9:  the view its last stat, lookup or change gave it, which an
       * attribute change is guarded on;  under the handle's mtx */
      rgw::sal::FSIOView fsio_view;
      /* §4.6, A.5:  the change value, mtime and ctime getattr last
       * reported;  and the publish alias:  while the head's mtime is the
       * one this handle's own publish set, and nothing has changed since,
       * here or in a session of anybody's, those values as the session last
       * reported them.  Under the handle's mtx */
      struct Reported {
	uint64_t change = 0;
	struct timespec mtime{}, ctime{};
	uint64_t local_changes = 0;	// the handle's count when reported
      };
      Reported reported;
      struct Alias {
	ceph::real_time published;
	Reported last;
      };
      std::optional<Alias> alias;
      /* this handle's close published;  publish_update() sends its
       * attributes and clears it.  Under mtx */
      bool published{false};
      /* stage 4 (§4.6):  the current overwrite of the view last installed,
       * published with it by set_fsio_stat() before that view's stat
       * reaches the caller, so a caller never holds a mode newer than the
       * overwrite;  read lock-free (fsio_overwrite()), never under mtx */
      std::atomic<std::shared_ptr<const rgw::sal::FSIOOverwrite>> overwrite;
      /* whether `overwrite` holds one:  the check's common case is this
       * one relaxed load (libstdc++'s atomic shared_ptr takes a lock) */
      std::atomic<bool> has_overwrite{false};
      /* D3:  the held slot:  readers kept on removed content when a create
       * made the name again (G9), through a held binding of fsio_hdl,
       * until the name is published again (D2:  `moves`, set by a head
       * view showing published content, the next READ merges them into
       * the view) or their opens end.  At most one (D2 refined).  Its
       * opens are not in read_opens.  Under mtx */
      struct Held {
	sal::Object::FSIOObject::BindingId binding{0};
	uint32_t opens{0};
	bool moves{false};
      };
      std::optional<Held> held;
      RGWWriteRequest* write_req;

      file() : write_req(nullptr) {}
      ~file();

      /* XXX compiler required these to put a unique_ptr in one arm of std::variant */
      file &operator=(const file &) {
	ceph_assert(true); // not reached
        return *this;
      }

      file(const file& rhs) {
	ceph_assert(true); // not reached
      }

      file(file &&rhs) {
	ceph_assert(true); // not reached
      }
    }; /* file */

    // coverity[missing_lock:SUPPRESS]
    struct directory {
      static constexpr uint32_t FLAG_NONE =     0x0000;

      uint32_t flags;
      rgw_obj_key last_marker;
      struct timespec last_readdir;

      /* §4.6:  its object's view, for its changes;  when its attributes
       * were last read (zero:  due now);  and the changes and
       * invalidations since, as a file's.  Under mtx */
      rgw::sal::FSIOView fsio_view;
      ceph::mono_time attrs_read{};
      uint64_t inval_seq{0};

      void expire_attrs() {
	attrs_read = {};
	++inval_seq;
      }

      directory() : flags(FLAG_NONE), last_readdir{0,0} {}
    };

    void clear_state();
    void advance_mtime(uint32_t flags = FLAG_NONE);

    std::variant<file, directory> variant_type;

    uint16_t depth;
    uint32_t flags;

    /* A.5:  changes made through this gateway (writes, truncates,
     * attribute changes), counted after each is made;  an alias is
     * recorded only if none was made since getattr last reported */
    std::atomic<uint64_t> local_changes{0};

    ceph::buffer::list etag;
    ceph::buffer::list acls;

  public:
    const static std::string root_name;

    static constexpr uint16_t MAX_DEPTH = 256;

    static constexpr uint32_t FLAG_NONE =    0x0000;
    static constexpr uint32_t FLAG_OPEN =    0x0001;
    static constexpr uint32_t FLAG_ROOT =    0x0002;
    static constexpr uint32_t FLAG_CREATE =  0x0004;
    static constexpr uint32_t FLAG_CREATING =  0x0008;
    /* 0x4000, not 0x0009.  It was 0x0009, which is FLAG_OPEN|FLAG_CREATING
     * rather than a bit of its own -- so every symlink handle was born
     * reporting is_open() and creating() true, and the type test below is a
     * mask test which fires on either constituent bit.  Nothing misfired only
     * because no caller passes those two into lookup_fh();  FLAG_CREATING
     * becoming live made that a matter of luck rather than design.  The flags
     * word is in-memory only -- encode_attrs() does not serialise it -- so
     * moving the bit costs nothing on disk. */
    static constexpr uint32_t FLAG_SYMBOLIC_LINK = 0x4000;
    static constexpr uint32_t FLAG_DIRECTORY = 0x0010;
    static constexpr uint32_t FLAG_BUCKET = 0x0020;
    static constexpr uint32_t FLAG_LOCK =   0x0040;
    static constexpr uint32_t FLAG_DELETED = 0x0080;
    static constexpr uint32_t FLAG_UNLINK_THIS = 0x0100;
    static constexpr uint32_t FLAG_LOCKED = 0x0200;
    static constexpr uint32_t FLAG_STATELESS_OPEN = 0x0400;
    static constexpr uint32_t FLAG_EXACT_MATCH = 0x0800;
    static constexpr uint32_t FLAG_MOUNT = 0x1000;
    static constexpr uint32_t FLAG_IN_CB = 0x2000;
    /* stat():  the head's view, not the FSIO handle's (R6) */
    static constexpr uint32_t FLAG_STAT_HEAD = 0x8000;
    /* stat_leaf()'s result:  no handle, and the name may exist:  EAGAIN */
    static constexpr uint32_t FLAG_RETRY = 0x10000;

#define CREATE_FLAGS(x) \
    ((x) & ~(RGWFileHandle::FLAG_CREATE|RGWFileHandle::FLAG_LOCK))

    static constexpr uint32_t RCB_MASK = \
      RGW_SETATTR_MTIME|RGW_SETATTR_CTIME|RGW_SETATTR_ATIME|RGW_SETATTR_SIZE;

    friend class RGWLibFS;

  private:
    explicit RGWFileHandle(RGWLibFS* _fs)
      : fs(_fs), bucket(nullptr), parent(nullptr), file_ondisk_version(-1),
	variant_type{directory()}, depth(0), flags(FLAG_NONE)
      {
        fh.fh_hk.bucket = 0;
        fh.fh_hk.object = 0;
	/* root */
	fh.fh_type = RGW_FS_TYPE_DIRECTORY;
	variant_type = directory();
	/* stat */
	state.unix_mode = RGW_RWXMODE|S_IFDIR;
	/* pointer to self */
	fh.fh_private = this;
      }

    uint64_t init_fsid(std::string& uid) {
      return XXH64(uid.c_str(), uid.length(), fh_key::seed);
    }

    void init_rootfs(std::string& fsid, const std::string& object_name,
                     bool is_bucket) {
      /* fh_key */
      fh.fh_hk.bucket = XXH64(fsid.c_str(), fsid.length(), fh_key::seed);
      fh.fh_hk.object = XXH64(object_name.c_str(), object_name.length(),
			      fh_key::seed);
      fhk = fh.fh_hk;
      name = object_name;

      state.dev = init_fsid(fsid);

      if (is_bucket) {
        flags |= RGWFileHandle::FLAG_BUCKET | RGWFileHandle::FLAG_MOUNT;
        bucket = this;
        depth = 1;
      } else {
        flags |= RGWFileHandle::FLAG_ROOT | RGWFileHandle::FLAG_MOUNT;
      }
    }

    /* §4.4:  another gateway's change to this object:  cached attributes
     * dropped, and its readers' view due when the change's token differs
     * from what they read (a removal leaves them their content, rule 8);
     * a directory's entries:  its times advanced now (A.5) */
    void fsio_changed(const std::optional<cls_rgw_fsio_view_token>& token);

    /* §3, the key's version 3:  a bucket mount's root is its bucket, keyed
     * by the bucket's full name, which needs the tenant the mount's user
     * resolves buckets in:  known once the mount is authorized */
    void key_root_bucket(const std::string& tenant) {
      fh.fh_hk = rgw::fh_hk_bucket(
	rgw_bucket(tenant, name).get_namespaced_name());
      fhk = fh.fh_hk;
    }

    /* UNIX1:  its format is rgw::unix_fields::unix1's (FSIO design §4.6) */
    void encode(buffer::list& bl) const {
      rgw::unix_fields::unix1 u;
      u.fh_type = fh.fh_type;
      u.dev = state.dev;
      u.size = state.size;
      u.nlink = state.nlink;
      u.uid = state.owner_uid;
      u.gid = state.owner_gid;
      u.mode = state.unix_mode;
      u.ctime = rgw::unix_fields::utime::from_timespec(state.ctime);
      u.mtime = rgw::unix_fields::utime::from_timespec(state.mtime);
      u.atime = rgw::unix_fields::utime::from_timespec(state.atime);
      u.ondisk_version = file_ondisk_version.load();
      u.encode(bl);
    }

    //XXX: RGWFileHandle::decode method can only be called from
    //	   RGWFileHandle::decode_attrs, otherwise the file_ondisk_version
    //	   fied would be contaminated
    void decode(bufferlist::const_iterator& bl) {
      rgw::unix_fields::unix1 u;
      u.decode(bl);
      if ((fh.fh_type != u.fh_type) &&
	 (u.fh_type == RGW_FS_TYPE_SYMBOLIC_LINK))
        fh.fh_type = RGW_FS_TYPE_SYMBOLIC_LINK;
      state.dev = u.dev;
      state.size = u.size;
      state.nlink = u.nlink;
      state.owner_uid = u.uid;
      state.owner_gid = u.gid;
      state.unix_mode = u.mode;
      state.ctime = u.ctime.to_timespec();
      state.mtime = u.mtime.to_timespec();
      state.atime = u.atime.to_timespec();
      if (u.version) {
	state.version = *u.version;
      }
      if (u.ondisk_version) {
	file_ondisk_version = *u.ondisk_version;
      }
    }

    friend void encode(const RGWFileHandle& c, ::ceph::buffer::list &bl, uint64_t features);
    friend void decode(RGWFileHandle &c, ::ceph::bufferlist::const_iterator &p);
  public:
    RGWFileHandle(RGWLibFS* _fs, RGWFileHandle* _parent,
		  const fh_key& _fhk, std::string& _name, uint32_t _flags)
      : fs(_fs), bucket(nullptr), parent(_parent), file_ondisk_version(-1),
	name(std::move(_name)), fhk(_fhk), flags(_flags) {

      if (parent->is_root()) {
	fh.fh_type = RGW_FS_TYPE_DIRECTORY;
	variant_type = directory();
	flags |= FLAG_BUCKET;
      } else {
	bucket = parent->is_bucket() ? parent
	  : parent->bucket;
	if (flags & FLAG_DIRECTORY) {
	  fh.fh_type = RGW_FS_TYPE_DIRECTORY;
	  variant_type = directory();
        } else if (flags & FLAG_SYMBOLIC_LINK) {
	  fh.fh_type = RGW_FS_TYPE_SYMBOLIC_LINK;
          variant_type = file();
        } else {
	  fh.fh_type = RGW_FS_TYPE_FILE;
	  variant_type = file();
	}
      }

      depth = parent->depth + 1;

      /* save constant fhk */
      fh.fh_hk = fhk.fh_hk; /* XXX redundant in fh_hk */

      /* inherits parent's fsid */
      state.dev = parent->state.dev;

      switch (fh.fh_type) {
      case RGW_FS_TYPE_DIRECTORY:
	state.unix_mode = RGW_RWXMODE|S_IFDIR;
	/* virtual directories are always invalid */
	advance_mtime();
	break;
      case RGW_FS_TYPE_FILE:
	state.unix_mode = RGW_RWMODE|S_IFREG;
        break;
      case RGW_FS_TYPE_SYMBOLIC_LINK:
        state.unix_mode = RGW_RWMODE|S_IFLNK;
        break;
      default:
	break;
      }

      /* pointer to self */
      fh.fh_private = this;
    }

    const std::string& get_name() const {
      return name;
    }

    const fh_key& get_key() const {
      return fhk;
    }

    directory* get_directory() {
      return std::get_if<directory>(&variant_type);
    }

    size_t get_size() const { return state.size; }

    const char* stype() {
      return is_dir() ? "DIR" : "FILE";
    }

    uint16_t get_depth() const { return depth; }

    struct rgw_file_handle* get_fh() { return &fh; }

    RGWLibFS* get_fs() { return fs; }

    RGWFileHandle* get_parent() { return parent; }

    uint32_t get_owner_uid() const { return state.owner_uid; }
    uint32_t get_owner_gid() const { return state.owner_gid; }

    struct timespec get_ctime() const { return state.ctime; }
    struct timespec get_mtime() const { return state.mtime; }

    const ceph::buffer::list& get_etag() const { return etag; }
    const ceph::buffer::list& get_acls() const { return acls; }

    void create_stat(struct stat* st, uint32_t mask) {
      if (mask & RGW_SETATTR_UID)
	state.owner_uid = st->st_uid;

      if (mask & RGW_SETATTR_GID)
	state.owner_gid = st->st_gid;

      if (mask & RGW_SETATTR_MODE)  {
	switch (fh.fh_type) {
	case RGW_FS_TYPE_DIRECTORY:
	  state.unix_mode = st->st_mode|S_IFDIR;
	  break;
	case RGW_FS_TYPE_FILE:
	  state.unix_mode = st->st_mode|S_IFREG;
          break;
        case RGW_FS_TYPE_SYMBOLIC_LINK:
          state.unix_mode = st->st_mode|S_IFLNK;
          break;
      default:
	break;
	}
      }

      if (mask & RGW_SETATTR_ATIME)
	state.atime = st->st_atim;

      if (mask & RGW_SETATTR_MTIME) {
	if (fh.fh_type != RGW_FS_TYPE_DIRECTORY)
	  state.mtime = st->st_mtim;
      }

      if (mask & RGW_SETATTR_CTIME)
	state.ctime = st->st_ctim;
    }

    int stat(struct stat* st, uint32_t flags = FLAG_NONE) {
      /* partial Unix attrs */
      /* FIPS zeroization audit 20191115: this memset is not security
       * related. */
      memset(st, 0, sizeof(struct stat));
      st->st_dev = state.dev;
      st->st_ino = fh.fh_hk.object; // XXX

      st->st_uid = state.owner_uid;
      st->st_gid = state.owner_gid;

      st->st_mode = state.unix_mode;

      /* if an FSIO handle is active, get live size/mtime from shadow */
      auto* f = get_if<file>(&variant_type);
      if (f && f->fsio_hdl && !(flags & FLAG_STAT_HEAD)) {
	struct stat shadow_st;
	if (f->fsio_hdl->fstat(&shadow_st, 0) == 0) {
	  state.size = shadow_st.st_size;
#ifdef HAVE_STAT_ST_MTIMESPEC_TV_NSEC
	  state.mtime = shadow_st.st_mtimespec;
#else
	  state.mtime = shadow_st.st_mtim;
#endif
	}
      }

      switch (fh.fh_type) {
      case RGW_FS_TYPE_DIRECTORY:
	/* virtual directories are always invalid */
	advance_mtime(flags);
	st->st_nlink = state.nlink;
	break;
      case RGW_FS_TYPE_FILE:
	st->st_nlink = 1;
	st->st_blksize = 4096;
	st->st_size = state.size;
	st->st_blocks = (state.size) / 512;
        break;
      case RGW_FS_TYPE_SYMBOLIC_LINK:
	st->st_nlink = 1;
	st->st_blksize = 4096;
	st->st_size = state.size;
	st->st_blocks = (state.size) / 512;
        break;
      default:
	break;
      }

#ifdef HAVE_STAT_ST_MTIMESPEC_TV_NSEC
      st->st_atimespec = state.atime;
      st->st_mtimespec = state.mtime;
      st->st_ctimespec = state.ctime;
#else
      st->st_atim = state.atime;
      st->st_mtim = state.mtime;
      st->st_ctim = state.ctime;
#endif

      return 0;
    }

    const std::string& bucket_name() const {
      if (is_root())
	return root_name;
      if (is_bucket())
	return name;
      return bucket->object_name();
    }

    const std::string& object_name() const { return name; }

    std::string full_object_name(bool omit_bucket = false) const {
      std::string path;
      std::vector<const std::string*> segments;
      int reserve = 0;
      const RGWFileHandle* tfh = this;
      while (tfh && !tfh->is_root() && !(tfh->is_bucket() && omit_bucket)) {
	segments.push_back(&tfh->object_name());
	reserve += (1 + tfh->object_name().length());
	tfh = tfh->parent;
      }
      int pos = 1;
      path.reserve(reserve);
      for (auto& s : boost::adaptors::reverse(segments)) {
	if (pos > 1) {
	  path += "/";
	} else {
	  if (!omit_bucket &&
	      ((path.length() == 0) || (path.front() != '/')))
	    path += "/";
	}
	path += *s;
	++pos;
      }
      return path;
    }

    inline std::string relative_object_name() const {
      return full_object_name(true /* omit_bucket */);
    }

    inline std::string relative_object_name2() {
      std::string rname = full_object_name(true /* omit_bucket */);
      if (is_dir()) {
	rname += "/";
      }
      return rname;
    }

    inline std::string format_child_name(const std::string& cbasename,
                                         bool is_dir) const {
      std::string child_name{relative_object_name()};
      if ((child_name.size() > 0) &&
	  (child_name.back() != '/'))
	child_name += "/";
      child_name += cbasename;
      if (is_dir)
	child_name += "/";
      return child_name;
    }

    inline std::string make_key_name(const char *name) const {
      std::string key_name{full_object_name()};
      if (key_name.length() > 0)
	key_name += "/";
      key_name += name;
      return key_name;
    }

    fh_key make_fhk(const std::string& name);

    void add_marker(uint64_t off, const rgw_obj_key& marker,
		    uint8_t obj_type) {
      directory* d = std::get_if<directory>(&variant_type);
      if (d) {
	unique_lock guard(mtx);
	d->last_marker = marker;
      }
    }

    const rgw_obj_key* find_marker(uint64_t off) const {
      using std::get;
      if (off > 0) {
	const directory* d = std::get_if<directory>(&variant_type);
	if (d) {
	  return &d->last_marker;
	}
      }
      return nullptr;
    }

    int offset_of(const std::string& name, int64_t *offset, uint32_t flags) {
      if (unlikely(! is_dir())) {
	return -EINVAL;
      }
      *offset = XXH64(name.c_str(), name.length(), fh_key::seed);
      return 0;
    }

    bool is_open() const { return flags & FLAG_OPEN; }
    /* mtx held:  an open for writing (file::write_opens) */
    bool has_write_open() const {
      auto* f = std::get_if<file>(&variant_type);
      return f && f->write_opens > 0;
    }
    bool is_root() const { return flags & FLAG_ROOT; }
    bool is_mount() const { return flags & FLAG_MOUNT; }
    bool is_bucket() const { return flags & FLAG_BUCKET; }
    bool is_object() const { return !is_bucket(); }
    bool is_file() const { return (fh.fh_type == RGW_FS_TYPE_FILE); }
    bool is_dir() const { return (fh.fh_type == RGW_FS_TYPE_DIRECTORY); }
    bool is_link() const { return (fh.fh_type == RGW_FS_TYPE_SYMBOLIC_LINK); }
    bool creating() const { return flags & FLAG_CREATING; }
    bool deleted() const { return flags & FLAG_DELETED; }
    bool stateless_open() const { return flags & FLAG_STATELESS_OPEN; }
    bool has_children() const;

    int open(uint32_t rgw_openflags);

    typedef std::variant<uint64_t*, const char*> readdir_offset;

    int readdir(rgw_readdir_cb rcb, void *cb_arg, readdir_offset offset,
		bool *eof, uint32_t flags);

    int write(uint64_t off, size_t len, size_t *nbytes, void *buffer);

    /* NFS COMMIT:  make previously written data durable.  this is
     * fsync, not publish--the shadow is durable and visible to NFS
     * either way, and finalizing it into the S3 namespace is the
     * business of close (or the idle finalizer).  a client may send
     * an arbitrary number of COMMITs, which must all succeed */
    int commit(uint64_t offset, uint64_t length, uint32_t flags);

    int write_finish(uint32_t flags = FLAG_NONE);

    /* design §7:  what a first open's RGWOpenRequest loaded, for the FSIO
     * open that follows it */
    struct first_open {
      std::unique_ptr<rgw::sal::Bucket> sal_bucket;
      std::unique_ptr<rgw::sal::Object> sal_object;
    };

    /* design §7:  the path this file's opens take, and their permission
     * (§3.5):  runs an RGWOpenRequest for each access asked for, whether
     * or not the file is open, s3:GetObject to read, s3:PutObject to
     * write.  Without an open it records the bucket's have_fsio() and
     * versioned().  The request's bucket and object are kept in *fo.
     * `io`, of the file's global record:  none where its session has been
     * allowed that access.  mtx not held */
    int choose_path(uint32_t posix_flags, uint32_t rgw_openflags,
                    first_open* fo, bool* fsio, bool io = false);

    int open2(file::Open** /* out */, uint32_t posix_flags,
              uint32_t rgw_openflags,
              const struct rgw_open_args* args = nullptr,
              const rgw::sal::Object::FSIOReclaim* reclaim = nullptr);

    /* the global (stateless, NFSv3) record:  one per file, established
     * on demand and finalized by the idle event, rgw_close2(), the
     * drain or an unlink;  never freed until the file is.  open_global()
     * establishes it, or upgrades it to write -- never downgrades, since
     * every v3 client of the file shares it -- and returns it in *out.
     * mtx not held */
    int open_global(uint32_t posix_flags, uint32_t rgw_openflags,
                    first_open* fo = nullptr,
                    const struct rgw_open_args* args = nullptr,
                    file::Open** out = nullptr);
    /* finalize the established record;  gen nonzero:  only that write
     * session's.  Idempotent.  mtx not held */
    int close_global(uint32_t flags, uint64_t gen = 0);
    /* mtx must be held.  The finalize itself:  *drop_ref (the record's
     * reference) and *last_open (the drain's record) are the caller's to
     * return once mtx is released */
    int finalize_global(uint32_t flags, uint64_t gen, bool discard,
                        bool* last_open, bool* drop_ref);
    /* mtx must be held.  An unlink's finalize of the record:  discards
     * the session when the record is its last writer and the writer-tag
     * rules allow, else publishes */
    int finalize_global_for_unlink(uint64_t remover_tag, bool* last_open,
                                   bool* drop_ref);
    /* mtx must be held.  The writer-tag rules:  the established global
     * record is the file's last writer, one client wrote its session, and
     * client_tag is that client's or zero */
    bool global_sole_writer_is(uint64_t client_tag);

    /* change the access mode and the share deny of an existing open (NFSv4
     * reopen, downgrade), or neither */
    int reopen2(file::Open* open_hdl, uint32_t posix_flags, uint32_t rgw_deny);
    /* mtx must be held */
    int change_open_mode(file::Open* open_hdl, uint32_t posix_flags);

    /* the global record while established, else nullptr */
    file::Open* get_global_open() {
      lock_guard guard(mtx);
      auto f = std::get_if<file>(&variant_type);
      return (f && f->global_open && f->global_open->established)
	? f->global_open : nullptr;
    }

    /* tests only:  run once an i/o is admitted on a record, before it is
     * issued, outside mtx;  a test parks the i/o here to race a finalize
     * against it */
    static std::atomic<void (*)(file::Open*)> io_admitted_hook;

    /* mtx must be held.  reuse:  a global record to establish in place
     * of allocating an Open */
    /* §3.1 step 1, D4:  the name is gone at the head, removed by another
     * client while the handle stayed cached;  an FSIO-served file only */
    bool fsio_name_gone();
    /* §9 (R3, R6):  an open reclaim of `client`'s open-owner `owner`,
     * before it joins (FSIODriver::reclaim_open) */
    int fsio_reclaim_open(
      const rgw::sal::Object::FSIOObject::LockClient& client,
      const std::string& owner, bool writer,
      boost::container::flat_map<uint64_t, uint64_t>* from,
      boost::container::flat_set<uint64_t>* recorded, bool* delegated);
    /* §9 ((C1)):  one reclaimed by its client's delegation made:  the
     * delegation there still (FSIODriver::client_delegated) */
    int fsio_client_delegated(
      const rgw::sal::Object::FSIOObject::LockClient& client, bool writer);
    /* §9 (R6, (B′)):  a reclaimed open made:  its record retired
     * (FSIODriver::retire_client_open) */
    int fsio_retire_client_open(
      const rgw::sal::Object::FSIOObject::LockClient& client,
      const std::string& owner, const boost::container::flat_set<uint64_t>& incs);
    /* §9 (R6, (B′)):  `open`'s CLIENT_OPEN hint set or removed, not
     * waited;  an NFSv4 per-open open_fd with a client's reclaim key */
    void fsio_client_open(file::Open* open, bool add);
    /* §9 (R6, M2):  this file, or `name` under this directory, removed,
     * renamed or resized:  -EBUSY while it holds a dead incarnation's lock
     * state under an unended reclaim window.  §6.3:  `name`, which is to be
     * removed or renamed, -EAGAIN while another gateway's client holds a
     * delegation of it, which is recalled */
    int fsio_reclaim_hold(const char* name = nullptr);
    int do_open(file::Open** /* out */, uint32_t posix_flags,
                uint32_t rgw_openflags,
                const struct rgw_open_args* args = nullptr,
                first_open* fo = nullptr,
                file::Open* reuse = nullptr,
                const rgw::sal::Object::FSIOReclaim* reclaim = nullptr);
    /* mtx must be held.  close2()'s work on one open short of freeing it:
     * the counts, the publish (or with discard, the discard) when it
     * returns the last write open, the FSIO handle's close or the legacy
     * write's finish when it returns the last open, and its removal from
     * opens;  *last_open when the file has no open left */
    int finalize_open(file::Open* open, uint32_t flags, bool discard,
                      bool* last_open);
    /* an i/o admitted on the record has returned */
    void io_done(file::Open* open);
    void arm_stateless_timer();
    /* mtx must be held */
    void discard_shadow();
    /* mtx must be held */
    void write_unix_attrs();
    bool fsio_in_place(const DoutPrefixProvider* dpp);
    int readv(file::Open* open_hdl, const struct iovec* iov, int iov_cnt,
              uint64_t offset, uint64_t* bytes_read, uint32_t flags);

    int writev(file::Open* open_hdl, const struct iovec* iov, int iov_cnt,
               uint64_t offset, uint64_t* bytes_written, uint32_t flags,
               const struct rgw_call_ctx* ctx = nullptr);

    int close();
    int close2(file::Open* open_hdl, uint32_t flags);
    /* §7.4:  a delegation on this file for `client`, RGW_DELEG_READ or
     * _WRITE, held by the per-open `open_hdl`, or its return,
     * RGW_DELEG_NONE */
    int deleg(file::Open* open_hdl,
	      const rgw::sal::Object::FSIOObject::LockClient& client,
	      uint32_t type);
    /* the open's delegation returned, at its close;  mtx held */
    void return_deleg(file::Open* open_hdl);
    /* the open's owner, under mtx:  deleg() reads the other opens' */
    void set_owner(
      file::Open* open_hdl,
      std::optional<rgw::sal::Object::FSIOObject::LockClient> client,
      std::string owner) {
      lock_guard guard(mtx);
      open_hdl->owner_client = std::move(client);
      open_hdl->owner = std::move(owner);
    }
    /* §7.5:  the per-open `open_hdl`'s share deny, RGW_OPEN_FLAG_DENY_*,
     * replacing what it denied;  -ETXTBSY for another gateway's
     * conflicting open;  `reclaim`, of an open reclaimed */
    int share(file::Open* open_hdl, uint32_t rgw_deny,
	      const rgw::sal::Object::FSIOReclaim* reclaim = nullptr);
    static uint8_t deny_of(uint32_t rgw_deny);
    /* share()'s, `d` in lock_deny's bits;  mtx must be held */
    int set_deny(file::Open* open_hdl, uint8_t d,
		 const rgw::sal::Object::FSIOReclaim* reclaim);
    /* §7.2:  a byte-range lock op (RGW_LOCK_OP_LOCK, _TEST, _UNLOCK;
     * CANCEL is rgw_lock()'s) for `o` under `open_hdl`;  `cookie` with
     * RGW_LOCK_WAIT */
    int lock(file::Open* open_hdl,
	     const rgw::sal::Object::FSIOObject::LockOwner& o, uint32_t op,
	     uint8_t type, const rgw::fsio::lock_range& r, void* cookie,
	     bool wait, bool notify, rgw::fsio::lock_conflict* conflict);
    /* `cookie`'s queued request removed;  -ENOENT, not queued */
    int lock_cancel(file::Open* open_hdl, void* cookie);
    /* the open's id in the lock record (its deny's and locks' key),
     * assigned at first use;  mtx held */
    uint64_t open_id_of(file::Open* open_hdl);
    /* a per-open record's close, if it is not closed, and its free */
    int release2(file::Open* open_hdl, uint32_t flags);
    /* the drain's step 3 (FSIO_RADOS_DESIGN.md §4.3):  every open closed
     * as its CLOSE would be */
    void close_all();

    /* NFS SETATTR with a size:  a complete write operation, not a
     * cached attribute */
    int truncate(uint64_t size);
    /* §6.2:  I/O or a size change admitted past the mandatory locks, until
     * it is done */
    class Admitted {
      std::shared_ptr<rgw::sal::Object::FSIOObject> hdl;
      uint32_t slot{0};
    public:
      Admitted() = default;
      Admitted(std::shared_ptr<rgw::sal::Object::FSIOObject> hdl, uint32_t slot)
	: hdl(std::move(hdl)), slot(slot) {}
      Admitted(Admitted&& o) noexcept : hdl(std::move(o.hdl)), slot(o.slot) {}
      Admitted& operator=(Admitted&& o) noexcept {
	std::swap(hdl, o.hdl);
	std::swap(slot, o.slot);
	return *this;
      }
      ~Admitted() {
	if (hdl) {
	  hdl->io_release(slot);
	}
      }
    };
    static std::optional<Admitted> admit(
      const std::shared_ptr<rgw::sal::Object::FSIOObject>& hdl,
      uint64_t open_id, uint8_t access, uint64_t ofs, uint64_t length);
    /* the bytes that resizing to `size` under `open` (none:  by name) adds
     * or removes.  mtx must be held */
    std::optional<Admitted> admit_size(file* f, file::Open* open,
				       uint64_t size);

    void open_for_create() {
      lock_guard guard(mtx);
      flags |= FLAG_CREATING;
    }

    void clear_creating(uint32_t cflags = FLAG_NONE) {
      unique_lock guard{mtx, std::defer_lock};
      if (! (cflags & FLAG_LOCKED)) {
	guard.lock();
      }
      flags &= ~FLAG_CREATING;
    }

    void inc_nlink(const uint64_t n) {
      state.nlink += n;
    }

    void set_nlink(const uint64_t n) {
      state.nlink = n;
    }

    void set_size(const size_t size) {
      state.size = size;
    }

    void set_times(const struct timespec &ts) {
      state.ctime = ts;
      state.mtime = state.ctime;
      state.atime = state.ctime;
    }

    void set_times(real_time t) {
      set_times(real_clock::to_timespec(t));
    }

    /* the recovery core 2.4:  the change value of an FSIO-served file:
     * four times the sum of the head's RADOS mtime (the current instance
     * head's, versioned) and its shadow's record's, in ns, as the view
     * last read them;  with no shadow, the head's twice.  A change
     * to either moves it, and it is always a multiple of four.  This
     * handle's n writes not recorded yet add n, and 2, a form no recorded
     * state has;  a record update moves the record's time n + 1, past it.
     * mdcache's fabricated change + 1 never equals a real one.  0 with no
     * view, the caller deriving its own.  Its record is the newer of the
     * view's and this handle's last (FSIOWritten).  Under mtx, or with
     * FLAG_LOCKED */
    uint64_t fsio_change(uint32_t cflags = 0) {
      std::unique_lock guard(mtx, std::defer_lock);
      if (! (cflags & FLAG_LOCKED)) {
	guard.lock();
      }
      return fsio_change_of(fsio_written());
    }

    /* what this handle has written to the session its view is of, as of
     * now:  its size, times and change value are then of one moment.  Under
     * mtx */
    std::optional<rgw::sal::FSIOWritten> fsio_written() const {
      auto* f = std::get_if<file>(&variant_type);
      return f && f->fsio_hdl ? f->fsio_hdl->written(f->fsio_view.session) :
	std::nullopt;
    }

    uint64_t fsio_change_of(
      const std::optional<rgw::sal::FSIOWritten>& w) const {
      auto* f = std::get_if<file>(&variant_type);
      if (! f || ! f->fsio_view.valid) {
	return 0;
      }
      auto ns = [](ceph::real_time t) -> uint64_t {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	  t.time_since_epoch()).count();
      };
      const uint64_t head = ns(f->fsio_view.mtime);
      const auto record = std::max(f->fsio_view.record_mtime,
				   w ? w->record_mtime : ceph::real_time{});
      const uint64_t shadow = ceph::real_clock::is_zero(record) ? head :
	ns(record);
      const uint64_t n = w ? w->unrecorded : 0;
      return 4 * (head + shadow + n) + (n ? 2 : 0);
    }

    /* §4.6, A.5:  after a publish this handle made:  the alias, when its
     * publisher was the session's only writer and the head before it was
     * the one this handle last observed, so no other change is hidden.
     * Under mtx */
    void record_alias();
    /* §4.6, A.5:  getattr's report:  the change value, aliased while the
     * head's mtime is still its own publish's, with the times reported
     * with it;  any later change drops the alias;  what is reported kept.
     * Under mtx, the view just read */
    uint64_t fsio_report(struct stat* st);
    /* an open's attributes and change value (rgw_open_args), as GETATTR
     * reports them, the alias too (D-17).  Under mtx */
    void open_report(const struct rgw_open_args* args);
    /* the size and times of `st`, the view's, brought up to what this handle
     * has written since:  `w`.  Under mtx */
    void show_written(const std::optional<rgw::sal::FSIOWritten>& w,
		      struct stat* st);

    void local_change() {
      local_changes.fetch_add(1, std::memory_order_acq_rel);
    }

    /* §4.6:  an FSIO-served directory's identity, from its object, or the
     * defaults with none (`view` not valid);  its times stay the
     * namespace's (advance_mtime()), a change moving ctime.  Under mtx */
    void set_dir_stat(const struct stat& st,
		      const rgw::sal::FSIOView& view) {
      state.owner_uid = view.has_uid ? st.st_uid : 0;
      state.owner_gid = view.has_gid ? st.st_gid : 0;
      state.unix_mode = S_IFDIR |
	(view.has_mode ? (st.st_mode & ~(S_IFMT | S_ISUID)) :
	 RGW_FSIO_DEFAULT_DIR_MODE);
      if (view.valid) {
	state.atime = st.st_atim;
	if (real_clock::from_timespec(state.ctime) <
	    real_clock::from_timespec(st.st_ctim)) {
	  state.ctime = st.st_ctim;
	}
      }
      auto& d = std::get<directory>(variant_type);
      d.fsio_view = view;
      d.attrs_read = ceph::mono_clock::now();
    }

    /* §4.6:  what the driver shows of an FSIO-served file:  its size,
     * times, and identity, a default for each field the object does not
     * have (never the handle's last, which a replaced object's was);  the
     * setid bits, which S3 can write, are not shown.  The view is kept for
     * its changes.  Under mtx */
    void set_fsio_stat(const struct stat& st,
		       const rgw::sal::FSIOView& view) {
      state.size = st.st_size;
      state.mtime = st.st_mtim;
      state.ctime = st.st_ctim;
      state.atime = st.st_atim;
      state.owner_uid = view.has_uid ? st.st_uid : 0;
      state.owner_gid = view.has_gid ? st.st_gid : 0;
      state.unix_mode = view.has_mode ?
	(st.st_mode & ~(S_ISUID | S_ISGID)) :
	((st.st_mode & S_IFMT) | RGW_FSIO_DEFAULT_MODE);
      if (auto* f = std::get_if<file>(&variant_type)) {
	/* §4.7 rule 7:  the published content replaced, or a live session
	 * with data written appearing or growing:  the next READ revalidates
	 * first.  The first view seen sets the base */
	const bool replaced = f->content_base &&
	  view.content_tag != *f->content_base;
	const bool grew = f->fsio_view.valid && view.live &&
	  (! f->fsio_view.live || view.live_size != f->fsio_view.live_size);
	if (! f->removed && (replaced || grew)) {
	  f->view_changed = true;
	}
	/* §4.7 rule 8, D2:  the name re-created (published progress), or a
	 * session with data written the view:  the removed content's
	 * readers move at their next READ */
	if (f->removed && (! view.content_tag.empty() || view.live)) {
	  f->removed = false;
	  f->view_changed = true;
	}
	if (f->held && ! view.content_tag.empty()) {
	  f->held->moves = true;	// D2:  published again
	}
	f->content_base = view.content_tag;
	/* stage 4:  replaced only when it changed, so GETATTR allocates
	 * nothing in the common case */
	{
	  const auto cur = f->overwrite.load(std::memory_order_relaxed);
	  const bool same = view.overwrite ? (cur && *cur == *view.overwrite) : ! cur;
	  if (! same) {
	    f->overwrite.store(view.overwrite ?
			  std::make_shared<const rgw::sal::FSIOOverwrite>(*view.overwrite) :
			  nullptr, std::memory_order_release);
	    f->has_overwrite.store(view.overwrite.has_value(),
				   std::memory_order_release);
	  }
	}
	f->fsio_view = view;
	f->view_refused = false;
	f->attrs_read = ceph::mono_clock::now();
      }
    }

    /* stage 4 (§4.6):  the overwrite access check's identity:  the current
     * overwrite, unless this handle writes it;  1 with `id` filled, 0 for
     * none.  Lock-free:  loads only */
    int overwrite_identity(struct rgw_overwrite_identity* id) const;

    /* stage 4 (§4.6):  the current overwrite as this handle last saw it;
     * lock-free:  one load */
    std::shared_ptr<const rgw::sal::FSIOOverwrite> fsio_overwrite() const {
      if (auto* f = std::get_if<file>(&variant_type)) {
	return f->overwrite.load(std::memory_order_acquire);
      }
      return nullptr;
    }

    void set_ctime(const struct timespec &ts) {
      state.ctime = ts;
    }

    void set_mtime(const struct timespec &ts) {
      state.mtime = ts;
    }

    void set_atime(const struct timespec &ts) {
      state.atime = ts;
    }

    void set_etag(const ceph::buffer::list& _etag ) {
      etag = _etag;
    }

    void set_acls(const ceph::buffer::list& _acls ) {
      acls = _acls;
    }

    void encode_attrs(ceph::buffer::list& ux_key1,
		      ceph::buffer::list& ux_attrs1,
		      bool inc_ov = true);

    DecodeAttrsResult decode_attrs(const ceph::buffer::list* ux_key1,
                                   const ceph::buffer::list* ux_attrs1);

    void invalidate();

    /* A.6:  after a publish this handle made, once mtx is released:  its
     * attributes to the update callback, as rgw_getattr2() reports them
     * (the alias applied), else the invalidate callback */
    void publish_update();

    bool reclaim(const cohort::lru::ObjectFactory* newobj_fac) override;

    typedef cohort::lru::LRU<std::mutex> FhLRU;

    struct FhLT
    {
      // for internal ordering
      bool operator()(const RGWFileHandle& lhs, const RGWFileHandle& rhs) const
	{ return (lhs.get_key() < rhs.get_key()); }

      // for external search by fh_key
      bool operator()(const fh_key& k, const RGWFileHandle& fh) const
	{ return k < fh.get_key(); }

      bool operator()(const RGWFileHandle& fh, const fh_key& k) const
	{ return fh.get_key() < k; }
    };

    struct FhEQ
    {
      bool operator()(const RGWFileHandle& lhs, const RGWFileHandle& rhs) const
	{ return (lhs.get_key() == rhs.get_key()); }

      bool operator()(const fh_key& k, const RGWFileHandle& fh) const
	{ return k == fh.get_key(); }

      bool operator()(const RGWFileHandle& fh, const fh_key& k) const
	{ return fh.get_key() == k; }
    };

#if defined(FHCACHE_AVL)
    typedef bi::avl_set_member_hook<link_mode> tree_hook_type;
#else
    /* RBT */
    typedef bi::set_member_hook<link_mode> tree_hook_type;
#endif
    tree_hook_type fh_hook;

    typedef bi::member_hook<
      RGWFileHandle, tree_hook_type, &RGWFileHandle::fh_hook> FhHook;

#if defined(FHCACHE_AVL)
    typedef bi::avltree<RGWFileHandle, bi::compare<FhLT>, FhHook> FHTree;
#else
    typedef bi::rbtree<RGWFileHandle, bi::compare<FhLT>, FhHook> FhTree;
#endif
    typedef cohort::lru::TreeX<RGWFileHandle, FhTree, FhLT, FhEQ, fh_key,
			       std::mutex> FHCache;

    ~RGWFileHandle() override;

    class Factory : public cohort::lru::ObjectFactory
    {
    public:
      RGWLibFS* fs;
      RGWFileHandle* parent;
      const fh_key& fhk;
      std::string& name;
      uint32_t flags;

      Factory() = delete;

      Factory(RGWLibFS* _fs, RGWFileHandle* _parent,
	      const fh_key& _fhk, std::string& _name, uint32_t _flags)
	: fs(_fs), parent(_parent), fhk(_fhk), name(_name),
	  flags(_flags) {}

      void recycle (cohort::lru::Object* o) override {
	/* re-use an existing object */
	o->~Object(); // call lru::Object virtual dtor
	// placement new!
	new (o) RGWFileHandle(fs, parent, fhk, name, flags);
      }

      cohort::lru::Object* alloc() override {
	return new RGWFileHandle(fs, parent, fhk, name, flags);
      }
    }; /* Factory */

  }; /* RGWFileHandle */

} /* namespace rgw */

template <>
struct fmt::formatter<rgw::RGWFileHandle> {
  constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }
  auto format(const rgw::RGWFileHandle& rgw_fh, format_context& ctx) const {
    const auto& fhk = rgw_fh.get_key();
    const auto* fh = const_cast<rgw::RGWFileHandle&>(rgw_fh).get_fh();
    const char* type = "UNKNOWN";
    switch (fh->fh_type) {
    case RGW_FS_TYPE_DIRECTORY:
      type = "DIRECTORY";
      break;
    case RGW_FS_TYPE_FILE:
      type = "FILE";
      break;
    default:
      break;
    }
    return fmt::format_to(ctx.out(),
			  "<RGWFileHandle:addr={};type={};fid={}:{};name={};"
			  "refcnt={};>",
			  fmt::ptr(&rgw_fh), type, fhk.fh_hk.bucket,
			  fhk.fh_hk.object, rgw_fh.object_name(),
			  rgw_fh.get_refcnt());
  }
};

namespace rgw {

  WRITE_CLASS_ENCODER(RGWFileHandle);

  inline RGWFileHandle* get_rgwfh(struct rgw_file_handle* fh) {
    return fh ? static_cast<RGWFileHandle*>(fh->fh_private) : nullptr;
  }

  inline RGWFileHandle::file::Open* fd_to_open(rgw_open_fd fd) {
    return static_cast<RGWFileHandle::file::Open*>(fd);
  }

  inline rgw_open_fd open_to_fd(RGWFileHandle::file::Open* open) {
    return static_cast<rgw_open_fd>(open);
  }

  inline enum rgw_fh_type fh_type_of(uint32_t flags) {
    enum rgw_fh_type fh_type;
    switch(flags & RGW_LOOKUP_TYPE_FLAGS)
    {
    case RGW_LOOKUP_FLAG_DIR:
      fh_type = RGW_FS_TYPE_DIRECTORY;
      break;
    case RGW_LOOKUP_FLAG_FILE:
      fh_type = RGW_FS_TYPE_FILE;
      break;
    default:
      fh_type = RGW_FS_TYPE_NIL;
    };
    return fh_type;
  }

  typedef std::tuple<RGWFileHandle*, uint32_t> LookupFHResult;
  typedef std::tuple<RGWFileHandle*, int> MkObjResult;

  class RGWLibFS : public DoutPrefixProvider
  {
    CephContext* cct;
    struct rgw_fs fs{};
    RGWFileHandle root_fh;
    rgw_fh_callback_t invalidate_cb;
    void *invalidate_arg;
    rgw_fh_update_callback_t update_cb{nullptr};
    void *update_arg{nullptr};
    /* FSIO_LOCKING_DESIGN.md §7.6:  lock and delegation events */
    std::mutex lock_cb_mtx;
    rgw_lock_event_cb lock_cb{nullptr};
    void *lock_cb_arg{nullptr};
    /* §7.4:  the delegations this mount granted, counted by file and
     * client, so a RECALL reaches only the mount that holds it.  Under
     * lock_cb_mtx */
    /* (bucket hk, object hk, client):  the count and the type */
    std::map<std::tuple<uint64_t, uint64_t, uint64_t>,
	     std::pair<uint32_t, uint32_t>> delegs;
    /* §7.2:  this mount's queued lock requests, by cookie, until their
     * GRANT is delivered or they are cancelled;  a GRANT is delivered
     * only while its request is here, so none follows a CANCEL's or a
     * close's return */
    struct PendingLock {
      RGWFileHandle* fh;
      RGWFileHandle::file::Open* open;
      rgw::sal::Object::FSIOObject::LockOwner owner;
      rgw::fsio::lock_range range;
      bool notify = false;		// RGW_LOCK_NOTIFY:  told, not granted
      bool delivering = false;
    };
    std::mutex pending_mtx;
    std::condition_variable pending_cv;
    std::map<void*, PendingLock> pending_locks;
    bool shutdown;

    mutable std::atomic<uint64_t> refcnt;

    /* the orderly shutdown's drain (FSIO_RADOS_DESIGN.md §4.3):  the file
     * handles holding an open, each with a reference while it does */
    std::mutex open_mtx;
    std::condition_variable open_cv;
    std::unordered_set<RGWFileHandle*> open_fhs;
    std::atomic<bool> draining{false};
    /* per-open records not yet released:  none should be left at umount */
    std::atomic<uint64_t> live_opens{0};

    /* open_fhs, each with a reference the caller returns */
    std::vector<RGWFileHandle*> held_open_fhs();

    RGWFileHandle::FHCache fh_cache;
    RGWFileHandle::FhLRU fh_lru;

    std::string uid; // should match user.user_id, iiuc

    std::unique_ptr<rgw::sal::User> user;
    RGWAccessKey key; // XXXX acc_key

    static std::atomic<uint32_t> fs_inst_counter;

    static uint32_t write_completion_interval_s;

    using lock_guard = std::lock_guard<std::mutex>;
    using unique_lock = std::unique_lock<std::mutex>;

    struct event
    {
      enum class type : uint8_t { READDIR } ;
      type t;
      const fh_key fhk;
      struct timespec ts;
      event(type t, const fh_key& k, const struct timespec& ts)
	: t(t), fhk(k), ts(ts) {}
    };

    friend struct fmt::formatter<RGWLibFS::event>;

    using event_vector = /* boost::small_vector<event, 16> */
      std::vector<event>;

    struct WriteCompletion
    {
      RGWFileHandle& rgw_fh;

      explicit WriteCompletion(RGWFileHandle& _fh) : rgw_fh(_fh) {
	rgw_fh.get_fs()->ref(&rgw_fh);
      }

      void operator()() {
	rgw_fh.close(); /* will finish in-progress write */
	rgw_fh.get_fs()->unref(&rgw_fh);
      }
    };

    /* backstop for a stateless (NFSv3) writer which never closes:
     * publish the shadow so the object reaches S3.  the shadow's fds
     * are left open--releasing them is the ULP's business, and a
     * writer which resumes simply reclones */
    struct StatelessFinalize
    {
      RGWFileHandle& rgw_fh;
      /* the write session this event was armed for:  an event left
       * pending by a finalize must not end a session established
       * since */
      uint64_t gen;

      StatelessFinalize(RGWFileHandle& _fh, uint64_t _gen)
	: rgw_fh(_fh), gen(_gen) {
	/* the ledger entry and the reference are taken together, so an
	 * observer holding stateless_pin_mtx never sees one without the
	 * other.  only this constructor takes a reference--a copy of the
	 * event into the timer's storage does not--so the ledger counts
	 * arm events, which is what balances operator() */
	pin_stateless(&rgw_fh);
      }

      void operator()() {
	/* close, not merely publish:  a stateless open has no token held
	 * anywhere outside librgw, so nothing is invalidated by releasing
	 * it, and a later read or write simply reopens.  publishing is
	 * part of the close when a writer is the last one out */
	rgw_fh.close_global(RGWFileHandle::FLAG_NONE, gen);
	unpin_stateless(&rgw_fh);
      }
    };

    static ceph::timer<ceph::mono_clock> write_timer;

    struct State {
      std::mutex mtx;
      std::atomic<uint32_t> flags;
      std::deque<event> events;

      State() : flags(0) {}

      void push_event(const event& ev) {
	events.push_back(ev);
      }
    } state;

    uint32_t new_inst() {
      return ++fs_inst_counter;
    }

    friend class RGWFileHandle;
    friend class RGWLibProcess;

  public:

    static constexpr uint32_t FLAG_NONE =      0x0000;
    static constexpr uint32_t FLAG_CLOSED =    0x0001;

    struct BucketStats {
      size_t size;
      size_t size_rounded;
      real_time creation_time;
      uint64_t num_entries;
      bool versioned{false};
    };

    RGWLibFS(CephContext* _cct, const char *_uid, const char *_user_id,
	    const char* _key, const char *root)
      : cct(_cct), root_fh(this), invalidate_cb(nullptr),
	invalidate_arg(nullptr), shutdown(false), refcnt(1),
	fh_cache(cct->_conf->rgw_nfs_fhcache_partitions,
		 cct->_conf->rgw_nfs_fhcache_size),
	fh_lru(cct->_conf->rgw_nfs_lru_lanes,
	       cct->_conf->rgw_nfs_lru_lane_hiwat),
	uid(_uid), key(_user_id, _key) {

      if (!root || !strcmp(root, "/")) {
        root_fh.init_rootfs(uid, RGWFileHandle::root_name, false);
        root_is_slash = true;
      } else {
        root_fh.init_rootfs(uid, root, true);
      }

      /* pointer to self */
      fs.fs_private = this;

      /* expose public root fh */
      fs.root_fh = root_fh.get_fh();

      new_inst();
    }

    friend void intrusive_ptr_add_ref(const RGWLibFS* fs) {
      fs->refcnt.fetch_add(1, std::memory_order_relaxed);
    }

    friend void intrusive_ptr_release(const RGWLibFS* fs) {
      if (fs->refcnt.fetch_sub(1, std::memory_order_release) == 0) {
	std::atomic_thread_fence(std::memory_order_acquire);
	delete fs;
      }
    }

    RGWLibFS* ref() {
      intrusive_ptr_add_ref(this);
      return this;
    }

    inline void rele() {
      intrusive_ptr_release(this);
    }

    void stop() { shutdown = true; }

    /* the drain's record:  a file handle's first open recorded, its last
     * returned */
    void opened(RGWFileHandle* fh);
    void closed(RGWFileHandle* fh);
    bool is_draining() const { return draining.load(); }
    /* a per-open record made, and freed by its release */
    void open_made() { ++live_opens; }
    void open_freed() { --live_opens; }
    uint64_t unreleased_opens() const { return live_opens.load(); }

    /* the orderly shutdown's drain (FSIO_RADOS_DESIGN.md §4.3), from
     * close() for one export, from RGWLibProcess::stop() for all;  run
     * once the caller has stopped issuing calls on the export.  Step 1
     * and step 2's v3 opens:  new opens fail, and each stateless open's
     * idle close is brought forward to now */
    void begin_drain();
    /* steps 2 and 3:  clients have until deadline to close, then each
     * file still open is closed */
    void finish_drain(std::chrono::steady_clock::time_point deadline);
    void drain();
    static std::chrono::seconds shutdown_grace(CephContext* cct) {
      return cct->_conf.get_val<std::chrono::seconds>(
	"rgw_fsio_shutdown_grace");
    }

    void release_evict(RGWFileHandle* fh) {
      /* remove from cache, releases sentinel ref */
      fh_cache.remove(fh->fh.fh_hk.object, fh,
		      RGWFileHandle::FHCache::FLAG_LOCK);
      /* release call-path ref */
      (void) fh_lru.unref(fh, cohort::lru::FLAG_NONE);
    }

    /* Deterministic control of the stateless-finalize timer, for tests
     * which assert on handle reference counts.
     *
     * The timer's reference cannot be inferred from the handle.
     * close_global() clears file::stateless_timer_id while the pending
     * event still holds the reference its constructor took, and only the
     * event body returns it--so after an explicit close the pin is live
     * with nothing to read it from.  A test which needs an exact expected
     * refcount therefore has to be told, which is what the ledger below
     * is for:  it is maintained at the two points that take and return
     * the reference, so it is exact in every mode. */
    enum class StatelessTimerMode : uint8_t {
      NORMAL,   /* arm as configured */
      DISARMED, /* arm_stateless_timer() is a no-op;  no event, no ref */
      HELD,     /* armed at an interval which will not elapse in a test */
    };

    static std::atomic<StatelessTimerMode> stateless_timer_mode;

    /* interval used in HELD mode:  long enough that no test outlives it */
    static constexpr std::chrono::seconds stateless_held_interval{86400};

    /* Whether to maintain the ledger below.  Off by default:  a live
     * gateway has no use for it and should not pay a global mutex on
     * every stateless open.  Only a test which needs the finalize term
     * of an expected refcount turns it on, and must do so before the
     * first open--toggling it with references outstanding would leave
     * the count unbalanced.  A test running DISARMED needs none of this;
     * with no timer there is no finalize reference to account for. */
    static std::atomic<bool> stateless_ledger;

    /* outstanding StatelessFinalize references, by handle */
    static std::mutex stateless_pin_mtx;
    static std::condition_variable stateless_pin_cv;
    static std::unordered_map<const RGWFileHandle*, uint32_t> stateless_pins;
    static std::unordered_set<uint64_t> stateless_armed_ids;

    static void pin_stateless(RGWFileHandle* fh);
    static void unpin_stateless(RGWFileHandle* fh);

    /* how many finalize references this handle currently holds.  callers
     * which also read get_refcnt() should hold stateless_pin_mtx across
     * both, so the pair is consistent against a firing timer. */
    static uint32_t stateless_pins_for(const RGWFileHandle* fh);

    /* Fire every armed StatelessFinalize now and wait for the last one to
     * return its reference;  suppress re-arming first, so the count can
     * only fall.  Cancelling is not an alternative:  the constructor takes
     * the reference and only operator() gives it back, so a cancelled
     * event leaks it--which is why close_global() leaves it to fire. */
    /* Returns the number of events it advanced.  A caller which asserts
     * on the barrier wants to know it had something to do:  a quiesce
     * which advanced nothing proves nothing about the barrier. */
    static uint64_t quiesce_stateless_timers();

    /* Whole-cache leak sweep at drain;  see ObjUnref in RGWLibFS::close().
     * Off by default--a live gateway has no use for it, and the count is
     * only meaningful once the caller has released what it holds. */
    static bool sweep_on_drain;
    static std::atomic<uint64_t> sweep_leaks;

    int authorize(const DoutPrefixProvider *dpp, rgw::sal::Driver* driver) {
      int ret = driver->get_user_by_access_key(dpp, key.id, null_yield, &user);
      if (ret == 0) {
	RGWAccessKey* k = user->get_info().get_key(key.id);
	if (!k || (k->key != key.key))
	  return -EINVAL;
	if (user->get_info().suspended)
	  return -ERR_USER_SUSPENDED;
      } else {
	/* try external authenticators (ldap for now) */
	rgw::LDAPHelper* ldh = g_rgwlib->get_ldh(); /* !nullptr */
	RGWToken token;
	/* boost filters and/or string_ref may throw on invalid input */
	try {
	  token = rgw::from_base64(key.id);
	} catch(...) {
	  token = std::string("");
	}
	if (token.valid() && (ldh->auth(token.id, token.key) == 0)) {
	  /* try to driver user if it doesn't already exist */
	  if (user->load_user(dpp, null_yield) < 0) {
	    int ret = user->store_user(dpp, null_yield, true);
	    if (ret < 0) {
	      ldpp_dout_fmt(this, 10, "NOTICE: failed to driver new user's info: ret={}",
			    ret);
	    }
	  }
	} /* auth success */
      }
      return ret;
    } /* authorize */

    /* §4.4:  another gateway's change, from the receiver's thread:  the
     * handle the record's key names, if this mount holds it, invalidated
     * and its up-call made */
    void fsio_changed(const rgw_fsio_change& c);
    /* F12, §4.6:  cached attributes untrusted from a lost watch until this
     * gateway's *present* is acked;  trusted again, every handle is
     * invalidated, the changes sent meanwhile being lost */
    void fsio_trust(bool t);
    std::atomic<bool> fsio_trusted{true};
    /* §4.4, A.5:  an NFS create, remove or rename changed `dir`'s
     * entries:  the other gateways' cached listings of it dropped.
     * `name`, one removed or replaced:  in a versioned bucket, announced
     * as this mount's change, its OLH link's notification naming none */
    void fsio_entries_changed(RGWFileHandle* dir, const char* name = nullptr);
    /* §4.4:  the export's delivery mode (rgw_mount3);  a reliable mount's
     * changing call ends with the driver's barrier, so it returns once
     * every live FSIO gateway has applied what it changed */
    uint32_t fsio_delivery = RGW_FSIO_DELIVERY_RELAXED;
    void fsio_barrier();
    /* this mount's process-unique id:  its own changes' notifications
     * carry it, and the delivery to this process's mounts skips it
     * (DECISIONS 2026-12-07) */
    const uint64_t mount_id = next_mount_id++;
    static inline std::atomic<uint64_t> next_mount_id{1};
    /* a bucket's FSIO driver, its calls this mount's */
    rgw::sal::FSIODriver* fsio_driver(rgw::sal::Bucket* b) {
      auto* fd = b ? b->fsio() : nullptr;
      if (fd) {
	fd->set_origin(mount_id);
      }
      return fd;
    }
    rgw::sal::FSIODriver* fsio_in_place_driver(const DoutPrefixProvider* dpp,
					       rgw::sal::Bucket* b);
    /* what the conflicting-exports rule compares (§7):  the bucket a
     * mount serves, empty for "/" */
    std::string served_bucket() const {
      return root_fh.is_bucket() ? root_fh.bucket_name() : std::string{};
    }

    /* §3:  after authorize(), a bucket mount's root takes its v3 key */
    void key_root() {
      if (root_fh.is_bucket()) {
	root_fh.key_root_bucket(user->get_tenant());
      }
    }

    int register_invalidate(rgw_fh_callback_t cb, void *arg, uint32_t flags) {
      invalidate_cb = cb;
      invalidate_arg = arg;
      return 0;
    }

    int register_update(rgw_fh_update_callback_t cb, void *arg,
			uint32_t flags) {
      update_cb = cb;
      update_arg = arg;
      return 0;
    }

    int register_lock_events(rgw_lock_event_cb cb, void *arg,
			     uint32_t flags) {
      std::lock_guard l{lock_cb_mtx};
      lock_cb = cb;
      lock_cb_arg = arg;
      return 0;
    }

    /* §7.6:  an event to this mount's callback, called with no librgw
     * lock held;  -ENOENT with none registered, or for a RECALL of a
     * delegation this mount does not hold */
    int lock_event(const rgw_lock_event& ev) {
      if (ev.event == RGW_LOCK_EVENT_GRANT ||
	  ev.event == RGW_LOCK_EVENT_AVAILABLE) {
	return grant_event(ev);
      }
      rgw_lock_event_cb cb;
      void* arg;
      {
	std::lock_guard l{lock_cb_mtx};
	if (ev.event == RGW_LOCK_EVENT_RECALL &&
	    !delegs.count({ev.fh_hk.bucket, ev.fh_hk.object, ev.client_id})) {
	  return -ENOENT;
	}
	cb = lock_cb;
	arg = lock_cb_arg;
      }
      return cb ? cb(arg, &ev) : -ENOENT;
    }
    /* §7.2, §7.6:  a GRANT or AVAILABLE, delivered while its request is
     * pending;  a GRANT the callee does not take (-ENOENT, or none
     * registered) is released */
    int grant_event(const rgw_lock_event& ev);

    /* §7.2:  a queued request, recorded before it is queued (its GRANT
     * may come at once);  -EEXIST for a cookie already waiting */
    int pending_add(void* cookie, PendingLock p) {
      std::lock_guard l{pending_mtx};
      return pending_locks.emplace(cookie, std::move(p)).second ? 0 : -EEXIST;
    }
    void pending_remove(void* cookie) {
      std::lock_guard l{pending_mtx};
      pending_locks.erase(cookie);
    }
    /* `cookie` no longer pending, a delivery in progress waited for:
     * true when it was pending and not delivered */
    bool pending_cancel(void* cookie) {
      std::unique_lock l{pending_mtx};
      auto i = pending_locks.find(cookie);
      if (i == pending_locks.end()) {
	return false;
      }
      if (i->second.delivering) {
	pending_cv.wait(l, [&] { return !pending_locks.count(cookie); });
	return false;
      }
      pending_locks.erase(i);
      return true;
    }
    /* at `open`'s close:  its requests no longer pending, deliveries in
     * progress waited for */
    void pending_drain(RGWFileHandle::file::Open* open) {
      std::unique_lock l{pending_mtx};
      pending_cv.wait(l, [&] {
	return std::none_of(pending_locks.begin(), pending_locks.end(),
			    [open](const auto& p) {
			      return p.second.open == open &&
				p.second.delivering;
			    });
      });
      std::erase_if(pending_locks, [open](const auto& p) {
	return p.second.open == open;
      });
    }

    /* §7.4:  a delegation this mount granted (its type), or returned */
    void deleg_held(const rgw_fh_hk& hk, uint64_t client, bool held,
		    uint32_t type = 0) {
      std::lock_guard l{lock_cb_mtx};
      const auto k = std::make_tuple(hk.bucket, hk.object, client);
      if (held) {
	auto& [count, t] = delegs[k];
	++count;
	t = type;
      } else if (auto i = delegs.find(k);
		 i != delegs.end() && --i->second.first == 0) {
	delegs.erase(i);
      }
    }

    /* FSIO_LOCKING_DESIGN.md §6.3 (2026-12-09):  the clients holding a
     * read delegation on the file:  another's change to it, which lands
     * with no NFS writer, recalls them */
    std::vector<uint64_t> read_delegs_on(const rgw_fh_hk& hk) {
      std::vector<uint64_t> clients;
      std::lock_guard l{lock_cb_mtx};
      for (auto i = delegs.lower_bound({hk.bucket, hk.object, 0});
	   i != delegs.end() && std::get<0>(i->first) == hk.bucket &&
	     std::get<1>(i->first) == hk.object; ++i) {
	if (i->second.second ==
	    rgw::sal::Object::FSIOObject::DELEG_READ) {
	  clients.push_back(std::get<2>(i->first));
	}
      }
      return clients;
    }

    /* find RGWFileHandle by id  */
    LookupFHResult lookup_fh(const fh_key& fhk,
			     const uint32_t flags = RGWFileHandle::FLAG_NONE) {
      using std::get;

      // cast int32_t(RGWFileHandle::FLAG_NONE) due to strictness of Clang
      // the cast transfers a lvalue into a rvalue  in the ctor
      // check the commit message for the full details
      LookupFHResult fhr { nullptr, uint32_t(RGWFileHandle::FLAG_NONE) };

      RGWFileHandle::FHCache::Latch lat;
      bool fh_locked = flags & RGWFileHandle::FLAG_LOCKED;

    retry:
      RGWFileHandle* fh =
	fh_cache.find_latch(fhk.fh_hk.object /* partition selector*/,
			    fhk /* key */, lat /* serializer */,
			    RGWFileHandle::FHCache::FLAG_LOCK);
      /* LATCHED */
      if (fh) {
	if (likely(! fh_locked))
	    fh->mtx.lock(); // XXX !RAII because may-return-LOCKED
	/* need initial ref from LRU (fast path) */
        if (unlikely(! fh_lru.ref(fh, cohort::lru::FLAG_INITIAL))) {
          lat.lock->unlock();
	  if (likely(! fh_locked))
	    fh->mtx.unlock();
	  goto retry; /* !LATCHED */
	}
	/* LATCHED, LOCKED */
	if (! (flags & RGWFileHandle::FLAG_LOCK))
	  fh->mtx.unlock(); /* ! LOCKED */
      } /* fh */
      lat.lock->unlock(); /* !LATCHED */
      get<0>(fhr) = fh;
      if (fh) {
	    ldpp_dout_fmt(this, 17, "{} 1 {}", __func__, *fh);
      }
      return fhr;
    } /* lookup_fh(const fh_key&) */

    /* find or create an RGWFileHandle */
    LookupFHResult lookup_fh(RGWFileHandle* parent, const char *name,
			     const uint32_t flags = RGWFileHandle::FLAG_NONE) {
      using std::get;

      // cast int32_t(RGWFileHandle::FLAG_NONE) due to strictness of Clang
      // the cast transfers a lvalue into a rvalue  in the ctor
      // check the commit message for the full details
      LookupFHResult fhr { nullptr, uint32_t(RGWFileHandle::FLAG_NONE) };

      /* mount is stale? */
      if (state.flags & FLAG_CLOSED)
	return fhr;

      RGWFileHandle::FHCache::Latch lat;
      bool fh_locked = flags & RGWFileHandle::FLAG_LOCKED;

      std::string obj_name{name};
      std::string key_name{parent->make_key_name(name)};
      fh_key fhk = parent->make_fhk(obj_name);

      ldpp_dout_fmt(this, 10, "{} called on {} for {} ({}) -> {}", __func__,
		    parent->object_name(), key_name, obj_name,
		    fhk);

    retry:
      RGWFileHandle* fh =
	fh_cache.find_latch(fhk.fh_hk.object /* partition selector*/,
			    fhk /* key */, lat /* serializer */,
			    RGWFileHandle::FHCache::FLAG_LOCK);
      /* LATCHED */
      if (fh) {
	if (likely(! fh_locked))
	  fh->mtx.lock(); // XXX !RAII because may-return-LOCKED
	if (fh->flags & RGWFileHandle::FLAG_DELETED) {
	  /* for now, delay briefly and retry */
	  lat.lock->unlock();
	  if (likely(! fh_locked))
	    fh->mtx.unlock();
	  std::this_thread::sleep_for(std::chrono::milliseconds(20));
	  goto retry; /* !LATCHED */
	}
	/* need initial ref from LRU (fast path) */
	if (! fh_lru.ref(fh, cohort::lru::FLAG_INITIAL)) {
	  lat.lock->unlock();
	  if (likely(! fh_locked))
	    fh->mtx.unlock();
	  goto retry; /* !LATCHED */
	}
	/* LATCHED, LOCKED */
	if (! (flags & RGWFileHandle::FLAG_LOCK))
	  if (likely(! fh_locked))
	    fh->mtx.unlock(); /* ! LOCKED */
      } else {
	/* make or re-use handle */
	RGWFileHandle::Factory prototype(this, parent, fhk,
					 obj_name, CREATE_FLAGS(flags));
	uint32_t iflags{cohort::lru::FLAG_INITIAL};
	fh = static_cast<RGWFileHandle*>(
	  fh_lru.insert(&prototype,
			cohort::lru::Edge::MRU,
			iflags));
	if (fh) {
	  /* lock fh (LATCHED) */
	  if (flags & RGWFileHandle::FLAG_LOCK)
	    fh->mtx.lock();
	  if (likely(! (iflags & cohort::lru::FLAG_RECYCLE))) {
	    /* inserts at cached insert iterator, releasing latch */
	    fh_cache.insert_latched(
	      fh, lat, RGWFileHandle::FHCache::FLAG_UNLOCK);
	  } else {
	    /* recycle step invalidates Latch */
	    fh_cache.insert(
	      fhk.fh_hk.object, fh, RGWFileHandle::FHCache::FLAG_NONE);
	    lat.lock->unlock(); /* !LATCHED */
	  }
	  get<1>(fhr) |= RGWFileHandle::FLAG_CREATE;
	  /* ref parent (non-initial ref cannot fail on valid object) */
	  if (! parent->is_mount()) {
	    (void) fh_lru.ref(parent, cohort::lru::FLAG_NONE);
	  }
	  goto out; /* !LATCHED */
	} else {
	  lat.lock->unlock();
	  goto retry; /* !LATCHED */
	}
      }
      lat.lock->unlock(); /* !LATCHED */
    out:
      get<0>(fhr) = fh;
      if (fh) {
	    ldpp_dout_fmt(this, 17, "{} 2 {}", __func__, *fh);
      }
      return fhr;
    } /*  lookup_fh(RGWFileHandle*, const char *, const uint32_t) */

    inline void unref(RGWFileHandle* fh) {
      if (likely(! fh->is_mount())) {
	(void) fh_lru.unref(fh, cohort::lru::FLAG_NONE);
      }
    }

    inline RGWFileHandle* ref(RGWFileHandle* fh) {
      if (likely(! fh->is_mount())) {
	fh_lru.ref(fh, cohort::lru::FLAG_NONE);
      }
      return fh;
    }

    /* the stat, and the change value (RGWFileHandle::fsio_change()) */
    int getattr(RGWFileHandle* rgw_fh, struct stat* st,
		uint64_t* change = nullptr);
    int getattr_stat(RGWFileHandle* rgw_fh, struct stat* st);

    /* §4.3a Part 2, item 5 (D-14):  a file's attributes read from the driver
     * and installed in its handle, one read at a time:  a call that finds one
     * under way waits for it and has its result, a failure too.  A change made
     * here does not wait, and has a read under way read again.  Through the
     * handle's own write session if it has one, else, or with `by_name`
     * (LOOKUP's, which asks whether the name is there), by name;  a result
     * read the other way is not used.  Not under the handle's mtx */
    RGWFileHandle::file::AttrLookup lookup_attrs(const DoutPrefixProvider* dpp,
						 RGWFileHandle* rgw_fh,
						 bool by_name = false);
    /* what a stat by name returned, installed:  the view's attributes and the
     * object's etag, ACL and unix attributes.  Under the handle's mtx */
    /* §4.6:  a directory's attributes, read from its object;  0 and nothing
     * read where the driver takes no change in place */
    int lookup_dir_attrs(const DoutPrefixProvider* dpp,
			 RGWFileHandle* rgw_fh);
    /* a directory's change, in place, its object made first if it has none;
     * -ENOTSUP where the driver takes none.  `guard` holds rgw_fh->mtx */
    int fsio_dir_change(RGWFileHandle* rgw_fh,
			const rgw::sal::FSIOAttrSet& set,
			std::unique_lock<std::mutex>& guard);
    void install_leaf(RGWFileHandle* rgw_fh, const struct stat& st,
		      const rgw::sal::FSIOView& view, rgw::sal::Attrs& attrs);

    /* §3.9, §7:  an rgw_file attribute change, guarded on the handle's
     * view:  through the open file's FSIO handle when it has one, else the
     * bucket's FSIO subinterface;  a stale view expires, ganesha
     * up-called after `guard` (on the handle's mtx) is released, and
     * -EAGAIN returned, so the client resends and ganesha's check runs
     * again;  -ENOTSUP:  the caller's own path */
    int fsio_change(RGWFileHandle* rgw_fh,
		    const rgw::sal::FSIOAttrSet& set,
		    const std::set<std::string>& remove, uint32_t flags,
		    std::unique_lock<std::mutex>& guard);
    int setattr(RGWFileHandle* rgw_fh, struct stat* st, uint32_t mask,
		uint32_t flags);

    int getxattrs(RGWFileHandle* rgw_fh, rgw_xattrlist* attrs,
		  rgw_getxattr_cb cb, void *cb_arg, uint32_t flags);

    int lsxattrs(RGWFileHandle* rgw_fh, rgw_xattrstr *filter_prefix,
		 rgw_getxattr_cb cb, void *cb_arg, uint32_t flags);

    int setxattrs(RGWFileHandle* rgw_fh, rgw_xattrlist* attrs, uint32_t flags);

    int rmxattrs(RGWFileHandle* rgw_fh, rgw_xattrlist* attrs, uint32_t flags);

    void update_fh(RGWFileHandle *rgw_fh);

    LookupFHResult stat_bucket(RGWFileHandle* parent, const char *path,
			       RGWLibFS::BucketStats& bs,
			       uint32_t flags);

    LookupFHResult fake_leaf(RGWFileHandle* parent, const char *path,
			     enum rgw_fh_type type = RGW_FS_TYPE_NIL,
			     struct stat *st = nullptr, uint32_t mask = 0,
			     uint32_t flags = RGWFileHandle::FLAG_NONE);

    LookupFHResult stat_leaf(RGWFileHandle* parent, const char *path,
			     enum rgw_fh_type type = RGW_FS_TYPE_NIL,
			     uint32_t flags = RGWFileHandle::FLAG_NONE);

    int read(RGWFileHandle* rgw_fh, uint64_t offset, size_t length,
	     size_t* bytes_read, void* buffer, uint32_t flags);

    int readlink(RGWFileHandle* rgw_fh, uint64_t offset, size_t length,
	     size_t* bytes_read, void* buffer, uint32_t flags);

    /* ctx:  the renamer's writer tag, for the global record's publish
     * (rgw_rename2());  NULL is "unknown" */
    int rename(RGWFileHandle* old_fh, RGWFileHandle* new_fh,
	       const char *old_name, const char *new_name,
	       uint32_t flags, const struct rgw_call_ctx* ctx = nullptr);
    int fsio_rename(RGWFileHandle* rgw_fh, RGWFileHandle* src_fh,
		    RGWFileHandle* dst_fh, const std::string& src_name,
		    const std::string& dst_name, real_time t);
    /* for testing:  rgw_inject_delay_sec, at `pattern`'s point */
    void inject_delay(std::string_view pattern);

    MkObjResult create(RGWFileHandle* parent, const char *name, struct stat *st,
		      uint32_t mask, uint32_t flags);

    MkObjResult symlink(RGWFileHandle* parent, const char *name,
               const char *link_path, struct stat *st, uint32_t mask, uint32_t flags);

    MkObjResult mkdir(RGWFileHandle* parent, const char *name, struct stat *st,
		      uint32_t mask, uint32_t flags);

    /* ctx:  the remover's writer tag, for the global record's finalize
     * (rgw_unlink2());  NULL is "unknown" */
    int unlink(RGWFileHandle* rgw_fh, const char *name,
	       uint32_t flags = FLAG_NONE,
	       const struct rgw_call_ctx* ctx = nullptr,
	       const rgw::sal::FSIORenameUnlink* rename = nullptr);

    /* find existing RGWFileHandle */
    /* §4.4:  the FSIO receiver's lookup:  a reference taken under the
     * handle cache's latch alone, never the handle's mtx, which a thread
     * holding mtx may wait on the latch for (an unlink's
     * fh_cache.remove());  the caller locks the handle after.  nullptr
     * when this mount holds none */
    RGWFileHandle* lookup_handle_ref(struct rgw_fh_hk fh_hk) {
      if (state.flags & FLAG_CLOSED) {
	return nullptr;
      }
      fh_key fhk(fh_hk);
      RGWFileHandle::FHCache::Latch lat;
      RGWFileHandle* fh =
	fh_cache.find_latch(fhk.fh_hk.object, fhk, lat,
			    RGWFileHandle::FHCache::FLAG_LOCK);
      if (fh && ! fh_lru.ref(fh, cohort::lru::FLAG_INITIAL)) {
	fh = nullptr;
      }
      lat.lock->unlock();
      if (! fh && fhk == root_fh.fh.fh_hk) {
	fh = &root_fh;
      }
      return fh;
    }

    RGWFileHandle* lookup_handle(struct rgw_fh_hk fh_hk) {

      if (state.flags & FLAG_CLOSED)
	return nullptr;

      RGWFileHandle::FHCache::Latch lat;
      fh_key fhk(fh_hk);

    retry:
      RGWFileHandle* fh =
	fh_cache.find_latch(fhk.fh_hk.object /* partition selector*/,
			    fhk /* key */, lat /* serializer */,
			    RGWFileHandle::FHCache::FLAG_LOCK);
      /* LATCHED */
      if (! fh) {
	if (unlikely(fhk == root_fh.fh.fh_hk)) {
	  /* lookup for root of this fs */
	  fh = &root_fh;
	  goto out;
	}
	/* a v2 filehandle, from before the key's version 3 (§3), is not
	 * found:  ESTALE to the client */
	ldpp_dout_fmt(this, 10, "{} handle lookup failed {}", __func__,
		      fhk);
	goto out;
      }
      fh->mtx.lock();
      if (fh->flags & RGWFileHandle::FLAG_DELETED) {
	/* for now, delay briefly and retry */
	lat.lock->unlock();
	fh->mtx.unlock(); /* !LOCKED */
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	goto retry; /* !LATCHED */
      }
      if (! fh_lru.ref(fh, cohort::lru::FLAG_INITIAL)) {
	lat.lock->unlock();
	fh->mtx.unlock();
	goto retry; /* !LATCHED */
      }
      /* LATCHED */
      fh->mtx.unlock(); /* !LOCKED */
    out:
      lat.lock->unlock(); /* !LATCHED */

      /* special case:  lookup root_fh */
      if (! fh) {
	if (unlikely(fh_hk == root_fh.fh.fh_hk)) {
	  fh = &root_fh;
	}
      }

      return fh;
    }

    CephContext* get_cct() const override { return cct; }
    unsigned get_subsys() const override { return ceph_subsys_rgw; }
    std::ostream& gen_prefix(std::ostream& out) const override {
      return out << "librgw: ";
    }

    CephContext* get_context() {
      return cct;
    }

    struct rgw_fs* get_fs() { return &fs; }

    RGWFileHandle& get_fh() { return root_fh; }

    uint64_t get_fsid() { return root_fh.state.dev; }

    RGWUserInfo* get_user() { return &user->get_info(); }

    /* a write open's identity, for a driver whose published object is its
     * writer's (FSIO_RADOS_DESIGN.md §3.5):  the mount's user, as an
     * owner, its account if it has one, as an S3 PUT's object owner */
    rgw_owner fsio_writer() {
      const auto& i = user->get_info();
      if (!i.account_id.empty()) {
        return i.account_id;
      }
      return i.user_id;
    }

    void update_user(const DoutPrefixProvider *dpp) {
      (void) g_rgwlib->get_driver()->get_user_by_access_key(dpp, key.id, null_yield, &user);
    }

    void close();
    void gc();

    /* §9 (R3, provisional):  the heads this gateway's predecessors held
     * state on (their open hints), looked up at mount so a client's
     * reclaim by filehandle finds them, and held until grace ends:  a
     * handle's key is a deterministic hash of its bucket and name */
    bool root_is_slash = false;
    std::mutex fsio_warm_mtx;
    std::vector<RGWFileHandle*> fsio_warmed;
    void fsio_warm();
    void fsio_unwarm();
    /* §9 (R6, DECISIONS 2026-12-12):  a handle missed in the cache, among
     * the heads of the dead incarnations with an unended reclaim window,
     * or one still pending:
     * looked up and returned (a reference held), else nullptr */
    RGWFileHandle* fsio_resolve_handle(const struct rgw_fh_hk& want);
  }; /* RGWLibFS */

} /* namespace rgw */

template <>
struct fmt::formatter<rgw::RGWLibFS::event> {
  constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }
  auto format(const rgw::RGWLibFS::event& ev, format_context& ctx) const {
    const char* type =
      ev.t == rgw::RGWLibFS::event::type::READDIR ? "READDIR" : "UNKNOWN";
    return fmt::format_to(ctx.out(),
			  "<event:type={};fid={}:{};ts=<timespec: tv_sec={}; "
			  "tv_nsec={}>>",
			  type, ev.fhk.fh_hk.bucket, ev.fhk.fh_hk.object,
			  ev.ts.tv_sec, ev.ts.tv_nsec);
  }
};

namespace rgw {

static inline std::string make_uri(const std::string& bucket_name,
				   const std::string& object_name) {
  std::string uri("/");
  uri.reserve(bucket_name.length() + object_name.length() + 2);
  uri += bucket_name;
  uri += "/";
  uri += object_name;
  return uri;
}

/*
  read directory content (buckets)
*/

class RGWListBucketsRequest : public RGWLibRequest,
			      public RGWListBuckets /* RGWOp */
{
public:
  RGWFileHandle* rgw_fh;
  RGWFileHandle::readdir_offset offset;
  void* cb_arg;
  rgw_readdir_cb rcb;
  uint64_t* ioff;
  size_t ix;
  uint32_t d_count;
  bool rcb_eof; // caller forced early stop in readdir cycle

  RGWListBucketsRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
			RGWFileHandle* _rgw_fh, rgw_readdir_cb _rcb,
			void* _cb_arg, RGWFileHandle::readdir_offset& _offset)
    : RGWLibRequest(_cct, std::move(_user)), rgw_fh(_rgw_fh), offset(_offset),
      cb_arg(_cb_arg), rcb(_rcb), ioff(nullptr), ix(0), d_count(0),
      rcb_eof(false) {

    if (unlikely(!! std::get_if<uint64_t*>(&offset))) {
      ioff = get<uint64_t*>(offset);
      const auto& mk = rgw_fh->find_marker(*ioff);
      if (mk) {
	marker = mk->name;
      }
    } else {
      const char* mk = get<const char*>(offset);
      if (mk) {
	marker = mk;
      }
    }
    op = this;
  }

  bool only_bucket() override { return false; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {
    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    /* XXX derp derp derp */
    state->relative_uri = "/";
    state->info.request_uri = "/"; // XXX
    state->info.effective_uri = "/";
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override {
    limit = -1; /* no limit */
    return 0;
  }

  void send_response_begin(bool has_buckets) override {
    sent_data = true;
  }

  void send_response_data(std::span<const RGWBucketEnt> buckets) override {
    if (!sent_data)
      return;
    for (const auto& ent : buckets) {
      if (! this->operator()(ent.bucket.name, ent.bucket.name)) {
	/* caller cannot accept more */
	ldpp_dout_fmt(this, 5, "ListBuckets rcb failed dirent={} call count={}",
		      ent.bucket.name, ix);
	rcb_eof = true;
	return;
      }
      ++ix;
    }
  } /* send_response_data */

  void send_response_end() override {
    // do nothing
  }

  int operator()(const std::string_view& name,
		 const std::string_view& marker) {
    uint64_t off = XXH64(name.data(), name.length(), fh_key::seed);
    if (!! ioff) {
      *ioff = off;
    }
    /* update traversal cache */
    rgw_fh->add_marker(off, rgw_obj_key{marker.data(), ""},
		       RGW_FS_TYPE_DIRECTORY);
    ++d_count;
    return rcb(name.data(), cb_arg, off, nullptr, 0, RGW_LOOKUP_FLAG_DIR);
  }

  inline bool eof();
}; /* RGWListBucketsRequest */

/*
  read directory content (bucket objects)
*/

class RGWReaddirRequest : public RGWLibRequest,
			  public RGWListBucket /* RGWOp */
{
public:
  RGWFileHandle* rgw_fh;
  RGWFileHandle::readdir_offset offset;
  void* cb_arg;
  rgw_readdir_cb rcb;
  uint64_t* ioff;
  size_t ix;
  uint32_t d_count;
  bool rcb_eof; // caller forced early stop in readdir cycle

  RGWReaddirRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		    RGWFileHandle* _rgw_fh, rgw_readdir_cb _rcb,
		    void* _cb_arg, RGWFileHandle::readdir_offset& _offset)
    : RGWLibRequest(_cct, std::move(_user)), rgw_fh(_rgw_fh), offset(_offset),
      cb_arg(_cb_arg), rcb(_rcb), ioff(nullptr), ix(0), d_count(0),
      rcb_eof(false) {

    if (unlikely(!! std::get_if<uint64_t*>(&offset))) {
      ioff = get<uint64_t*>(offset);
      const auto& mk = rgw_fh->find_marker(*ioff);
      if (mk) {
	marker = *mk;
      }
    } else {
      const char* mk = get<const char*>(offset);
      if (mk) {
	std::string tmark{rgw_fh->relative_object_name()};
	if (tmark.length() > 0)
	  tmark += "/";
	tmark += mk;
	marker = rgw_obj_key{std::move(tmark), "", ""};
      }
    }

    default_max = 1000; // XXX was being omitted
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {
    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    /* XXX derp derp derp */
    std::string uri = "/" + rgw_fh->bucket_name() + "/";
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    prefix = rgw_fh->relative_object_name();
    if (prefix.length() > 0)
      prefix += "/";
    delimiter = '/';

    return 0;
  }

  int operator()(const std::string_view name, const rgw_obj_key& marker,
		 const ceph::real_time& t, const uint64_t fsz, uint8_t type) {

    assert(name.length() > 0); // all cases handled in callers

    /* hash offset of name in parent (short name) for NFS readdir cookie */
    uint64_t off = XXH64(name.data(), name.length(), fh_key::seed);
    if (unlikely(!! ioff)) {
      *ioff = off;
    }

    /* update traversal cache */
    rgw_fh->add_marker(off, marker, type);
    ++d_count;

    /* set c/mtime and size from bucket index entry */
    struct stat st = {};
#ifdef HAVE_STAT_ST_MTIMESPEC_TV_NSEC
    st.st_atimespec = ceph::real_clock::to_timespec(t);
    st.st_mtimespec = st.st_atimespec;
    st.st_ctimespec = st.st_atimespec;
#else
    st.st_atim = ceph::real_clock::to_timespec(t);
    st.st_mtim = st.st_atim;
    st.st_ctim = st.st_atim;
#endif
    st.st_size = fsz;

    return rcb(name.data(), cb_arg, off, &st, RGWFileHandle::RCB_MASK,
	       (type == RGW_FS_TYPE_DIRECTORY) ?
	       RGW_LOOKUP_FLAG_DIR :
	       RGW_LOOKUP_FLAG_FILE);
  }

  int get_params(optional_yield) override {
    max = default_max;
    return 0;
  }

  void send_response() override {
    req_state* state = get_state();
    auto cnow = real_clock::now();

    /* enumerate objs and common_prefixes in parallel,
     * avoiding increment on and end iterator, which is
     * undefined */

    class DirIterator
    {
      std::vector<rgw_bucket_dir_entry>& objs;
      std::vector<rgw_bucket_dir_entry>::iterator obj_iter;

      std::map<std::string, bool>& common_prefixes;
      std::map<string, bool>::iterator cp_iter;

      boost::optional<std::string_view> obj_sref;
      boost::optional<std::string_view> cp_sref;
      bool _skip_cp;

    public:

      DirIterator(std::vector<rgw_bucket_dir_entry>& objs,
		  std::map<string, bool>& common_prefixes)
	: objs(objs), common_prefixes(common_prefixes), _skip_cp(false)
	{
	  obj_iter = objs.begin();
	  parse_obj();
	  cp_iter = common_prefixes.begin();
	  parse_cp();
	}

      bool is_obj() {
	return (obj_iter != objs.end());
      }

      bool is_cp(){
	return (cp_iter != common_prefixes.end());
      }

      bool eof() {
	return ((!is_obj()) && (!is_cp()));
      }

      void parse_obj() {
	if (is_obj()) {
	  std::string_view sref{obj_iter->key.name};
	  size_t last_del = sref.find_last_of('/');
	  if (last_del != string::npos)
	    sref.remove_prefix(last_del+1);
	  obj_sref = sref;
	}
      } /* parse_obj */

      void next_obj() {
	++obj_iter;
	parse_obj();
      }

      void parse_cp() {
	if (is_cp()) {
	  /* leading-/ skip case */
          if (cp_iter->first == "/") {
	    cp_sref = std::string_view{cp_iter->first};
	    _skip_cp = true;
	    return;
	  } else
	    _skip_cp = false;

	  /* it's safest to modify the element in place--a suffix-modifying
	   * string_ref operation is problematic since ULP rgw_file callers
	   * will ultimately need a c-string */
	  if (cp_iter->first.back() == '/')
	    const_cast<std::string&>(cp_iter->first).pop_back();

	  std::string_view sref{cp_iter->first};
	  size_t last_del = sref.find_last_of('/');
	  if (last_del != string::npos)
	    sref.remove_prefix(last_del+1);
	  cp_sref = sref;
	} /* is_cp */
      } /* parse_cp */

      void next_cp() {
	++cp_iter;
	parse_cp();
      }

      bool skip_cp() {
	return _skip_cp;
      }

      bool entry_is_obj() {
	return (is_obj() &&
		((! is_cp()) ||
		 (obj_sref.get() < cp_sref.get())));
      }

      std::string_view get_obj_sref() {
	return obj_sref.get();
      }

      std::string_view get_cp_sref() {
	return cp_sref.get();
      }

      std::vector<rgw_bucket_dir_entry>::iterator& get_obj_iter() {
	return obj_iter;
      }

      std::map<string, bool>::iterator& get_cp_iter() {
	return cp_iter;
      }

    }; /* DirIterator */

    DirIterator di{objs, common_prefixes};

    for (;;) {

      if (di.eof()) {
	break; // done
      }

      /* assert: one of is_obj() || is_cp() holds */
      if (di.entry_is_obj()) {
	auto sref = di.get_obj_sref();
	if (sref.empty()) {
	  /* recursive list of a leaf dir (iirc), do nothing */
	} else {
	  /* send a file entry */
	  auto obj_entry = *(di.get_obj_iter());

	  ldpp_dout_fmt(this, 15, "RGWReaddirRequest {} list uri={}  prefix={}  obj path={} ({}) mtime={} size={}",
			__func__, state->relative_uri, prefix,
			obj_entry.key.name, sref,
			real_clock::to_time_t(obj_entry.meta.mtime),
			obj_entry.meta.accounted_size);

	  if (! this->operator()(sref, next_marker, obj_entry.meta.mtime,
				 obj_entry.meta.accounted_size,
				 RGW_FS_TYPE_FILE)) {
	    /* caller cannot accept more */
	    ldpp_dout_fmt(this, 5, "readdir rcb caller signalled stop dirent={} call count={}",
			  sref.data(), ix);
	    rcb_eof = true;
	    return;
	  }
	}
	di.next_obj(); // and advance object
      } else {
	/* send a dir entry */
	if (! di.skip_cp()) {
	  auto sref = di.get_cp_sref();

	  ldpp_dout_fmt(this, 15, "RGWReaddirRequest {} list uri={}  prefix={}  cpref={}",
			__func__, state->relative_uri, prefix, sref);

	  if (sref.empty()) {
	    /* null path segment--could be created in S3 but has no NFS
	     * interpretation */
	  } else {
	    if (! this->operator()(sref, next_marker, cnow, 0,
				   RGW_FS_TYPE_DIRECTORY)) {
	      /* caller cannot accept more */
	      ldpp_dout_fmt(this, 5, "readdir rcb caller signalled stop dirent={} call count={}",
			    sref.data(), ix);
	      rcb_eof = true;
	      return;
	    }
	  }
	}
	di.next_cp(); // and advance common_prefixes
      } /* ! di.entry_is_obj() */
    } /* for (;;) */
  }

  virtual void send_versioned_response() {
    send_response();
  }

  inline bool eof();
}; /* RGWReaddirRequest */

/*
  dir has-children predicate (bucket objects)
*/

class RGWRMdirCheck : public RGWLibRequest,
		      public RGWListBucket /* RGWOp */
{
public:
  const RGWFileHandle* rgw_fh;
  bool valid;
  bool has_children;

  RGWRMdirCheck (CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		 const RGWFileHandle* _rgw_fh)
    : RGWLibRequest(_cct, std::move(_user)), rgw_fh(_rgw_fh), valid(false),
      has_children(false) {
    default_max = 2;
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {
    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    std::string uri = "/" + rgw_fh->bucket_name() + "/";
    state->relative_uri = uri;
    state->info.request_uri = uri;
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    prefix = rgw_fh->relative_object_name();
    if (prefix.length() > 0)
      prefix += "/";
    delimiter = '/';

    return 0;
  }

  int get_params(optional_yield) override {
    max = default_max;
    return 0;
  }

  void send_response() override {
    valid = true;
    if ((objs.size() > 1) ||
	(! objs.empty() &&
	 (objs.front().key.name != prefix))) {
      has_children = true;
      return;
    }
    for (auto& iter : common_prefixes) {
      /* readdir never produces a name for this case */
      if (iter.first == "/")
	continue;
      has_children = true;
      break;
    }
  }

  virtual void send_versioned_response() {
    send_response();
  }

}; /* RGWRMdirCheck */

/*
  create bucket
*/

class RGWCreateBucketRequest : public RGWLibRequest,
			       public RGWCreateBucket /* RGWOp */
{
public:
  const std::string& bucket_name;

  RGWCreateBucketRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
			std::string& _bname)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname) {
    op = this;
  }

  bool only_bucket() override { return false; }

  int read_permissions(RGWOp* op_obj, optional_yield) override {
    /* we ARE a 'create bucket' request (cf. rgw_rest.cc, ll. 1305-6) */
    return 0;
  }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "PUT";
    state->op = OP_PUT;

    string uri = "/" + bucket_name;
    /* XXX derp derp derp */
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override {
    req_state* state = get_state();
    /* we don't have (any) headers, so just create default ACLs */
    policy.create_default(state->owner.id, state->owner.display_name);
    return 0;
  }

  void send_response() override {
    /* TODO: something (maybe) */
  }
}; /* RGWCreateBucketRequest */

/*
  delete bucket
*/

class RGWDeleteBucketRequest : public RGWLibRequest,
			       public RGWDeleteBucket /* RGWOp */
{
public:
  const std::string& bucket_name;

  RGWDeleteBucketRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
			std::string& _bname)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname) {
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "DELETE";
    state->op = OP_DELETE;

    string uri = "/" + bucket_name;
    /* XXX derp derp derp */
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  void send_response() override {}

}; /* RGWDeleteBucketRequest */

/*
  put object
*/
class RGWPutObjRequest : public RGWLibRequest,
			 public RGWPutObj /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;
  buffer::list& bl; /* XXX */
  size_t bytes_written;
  bool create_only = false;	/* If-None-Match: *, an NFS mkdir's */

  RGWPutObjRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		  const std::string& _bname, const std::string& _oname,
		  buffer::list& _bl)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname), obj_name(_oname),
      bl(_bl), bytes_written(0) {
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED

    int rc = valid_s3_object_name(obj_name);
    if (rc != 0)
      return rc;

    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "PUT";
    state->op = OP_PUT;

    /* XXX derp derp derp */
    std::string uri = make_uri(bucket_name, obj_name);
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    /* XXX required in RGWOp::execute() */
    state->content_length = bl.length();

    return 0;
  }

  int get_params(optional_yield) override {
    req_state* state = get_state();
    /* we don't have (any) headers, so just create default ACLs */
    policy.create_default(state->owner.id, state->owner.display_name);
    if (create_only) {
      if_nomatch = "*";
    }
    return 0;
  }

  int get_data(buffer::list& _bl) override {
    /* XXX for now, use sharing semantics */
    _bl = std::move(bl);
    uint32_t len = _bl.length();
    bytes_written += len;
    return len;
  }

  void send_response() override {}

  int verify_params() override {
    if (bl.length() > cct->_conf->rgw_max_put_size)
      return -ERR_TOO_LARGE;
    return 0;
  }

  buffer::list* get_attr(const std::string& k) {
    auto iter = attrs.find(k);
    return (iter != attrs.end()) ? &(iter->second) : nullptr;
  }

}; /* RGWPutObjRequest */

/*
  get object
*/

class RGWReadRequest : public RGWLibRequest,
		       public RGWGetObj /* RGWOp */
{
public:
  RGWFileHandle* rgw_fh;
  void *ulp_buffer;
  size_t nread;
  size_t read_resid; /* initialize to len, <= sizeof(ulp_buffer) */
  bool do_hexdump = false;

  RGWReadRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		 RGWFileHandle* _rgw_fh, uint64_t off, uint64_t len,
		 void *_ulp_buffer)
    : RGWLibRequest(_cct, std::move(_user)), rgw_fh(_rgw_fh), ulp_buffer(_ulp_buffer),
      nread(0), read_resid(len) {
    op = this;

    /* fixup RGWGetObj (already know range parameters) */
    RGWGetObj::range_parsed = true;
    RGWGetObj::get_data = true; // XXX
    RGWGetObj::partial_content = true;
    RGWGetObj::ofs = off;
    RGWGetObj::end = off + len;
  }

  bool only_bucket() override { return false; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    /* XXX derp derp derp */
    state->relative_uri = make_uri(rgw_fh->bucket_name(),
			       rgw_fh->relative_object_name());
    state->info.request_uri = state->relative_uri; // XXX
    state->info.effective_uri = state->relative_uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override {
    return 0;
  }

  int send_response_data(ceph::buffer::list& bl, off_t bl_off,
                         off_t bl_len) override {
    size_t bytes;
    for (auto& bp : bl.buffers()) {
      /* if for some reason bl_off indicates the start-of-data is not at
       * the current buffer::ptr, skip it and account */
      if (bl_off > bp.length()) {
	bl_off -= bp.length();
	continue;
      }
      /* read no more than read_resid */
      bytes = std::min(read_resid, size_t(bp.length()-bl_off));
      memcpy(static_cast<char*>(ulp_buffer)+nread, bp.c_str()+bl_off, bytes);
      read_resid -= bytes; /* reduce read_resid by bytes read */
      nread += bytes;
      bl_off = 0;
      /* stop if we have no residual ulp_buffer */
      if (! read_resid)
	break;
    }
    return 0;
  }

  int send_response_data_error(optional_yield) override {
    /* S3 implementation just sends nothing--there is no side effect
     * to simulate here */
    return 0;
  }

  bool prefetch_data() override { return false; }

}; /* RGWReadRequest */

/*
  delete object
*/

class RGWDeleteObjRequest : public RGWLibRequest,
			    public RGWDeleteObj /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;

  RGWDeleteObjRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		      const std::string& _bname, const std::string& _oname)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname), obj_name(_oname) {
    op = this;
  }

  bool only_bucket() override { return true; }

  /* FSIO:  an NFS unlink, not an S3 DELETE (design §3.6, D6 amended) */
  void set_fsio_unlink() { fsio_unlink = true; }
  /* FSIO:  an NFS rename's unlink of its source (inflight/fsio-rename.md
   * P-7) */
  void set_fsio_rename(const rgw::sal::FSIORenameUnlink* r) { fsio_rename = r; }
  /* FSIO:  the mount it serves, which skips its notification */
  void set_fsio_origin(uint64_t mount) { fsio_origin = mount; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "DELETE";
    state->op = OP_DELETE;

    /* XXX derp derp derp */
    std::string uri = make_uri(bucket_name, obj_name);
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  void send_response() override {}

}; /* RGWDeleteObjRequest */

/* S3's DELETE ?versionId=:  one version of an object */
class RGWDeleteVersionRequest : public RGWLibRequest,
				public RGWDeleteObj /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;
  const std::string& version_id;

  RGWDeleteVersionRequest(CephContext* _cct,
			  std::unique_ptr<rgw::sal::User> _user,
			  const std::string& _bname, const std::string& _oname,
			  const std::string& _version_id)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname),
      obj_name(_oname), version_id(_version_id) {
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {
    req_state* state = get_state();
    state->info.method = "DELETE";
    state->op = OP_DELETE;

    std::string uri = make_uri(bucket_name, obj_name);
    state->relative_uri = uri;
    state->info.request_uri = uri;
    state->info.effective_uri = uri;
    /* init_from_header sets the object's instance from versionId */
    state->info.request_params = "versionId=" + version_id;
    state->info.domain = "";

    return 0;
  }

  void send_response() override {}

}; /* RGWDeleteVersionRequest */

/* S3's PutBucketVersioning */
class RGWSetVersioningRequest : public RGWLibRequest,
				public RGWSetBucketVersioning /* RGWOp */
{
public:
  const std::string& bucket_name;
  const int status;

  RGWSetVersioningRequest(CephContext* _cct,
			  std::unique_ptr<rgw::sal::User> _user,
			  const std::string& _bname, int _status)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname),
      status(_status) {
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {
    req_state* state = get_state();
    state->info.method = "PUT";
    state->op = OP_PUT;

    std::string uri = "/" + bucket_name;
    state->relative_uri = uri;
    state->info.request_uri = uri;
    state->info.effective_uri = uri;
    state->info.request_params = "versioning";
    state->info.domain = "";

    return 0;
  }

  int get_params(optional_yield) override {
    versioning_status = status;
    return 0;
  }

  void send_response() override {}

}; /* RGWSetVersioningRequest */

/* S3's ListObjectVersions */
class RGWListVersionsRequest : public RGWLibRequest,
			       public RGWListBucket /* RGWOp */
{
public:
  const std::string& bucket_name;
  rgw_version_cb cb;
  rgw_prefix_cb prefix_cb;
  void* cb_arg;
  bool stopped{false};

  RGWListVersionsRequest(CephContext* _cct,
			 std::unique_ptr<rgw::sal::User> _user,
			 const std::string& _bname, std::string _prefix,
			 std::string _delimiter, rgw_obj_key _marker,
			 uint32_t _max, rgw_version_cb _cb,
			 rgw_prefix_cb _prefix_cb, void* _cb_arg)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname),
      cb(_cb), prefix_cb(_prefix_cb), cb_arg(_cb_arg) {
    op = this;
    prefix = std::move(_prefix);
    delimiter = std::move(_delimiter);
    marker = std::move(_marker);
    default_max = 1000;
    max = _max ? std::min<uint32_t>(_max, 1000) : default_max;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {
    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    std::string uri = "/" + bucket_name + "/";
    state->relative_uri = uri;
    state->info.request_uri = uri;
    state->info.effective_uri = uri;
    state->info.request_params = "versions";
    state->info.domain = "";

    return 0;
  }

  int get_params(optional_yield) override {
    list_versions = true;
    return 0;
  }

  void send_response() override {
    for (auto& e : objs) {
      if (stopped) {
	return;
      }
      const auto& v = e.key.instance;
      if (!cb(e.key.name.c_str(), v.empty() ? "null" : v.c_str(),
	      e.is_current(), e.is_delete_marker(), e.meta.accounted_size,
	      cb_arg)) {
	stopped = true;
      }
    }
    if (prefix_cb) {
      for (auto& [cp, b] : common_prefixes) {
	if (stopped) {
	  return;
	}
	if (!prefix_cb(cp.c_str(), cb_arg)) {
	  stopped = true;
	}
      }
    }
  }

  bool truncated() const { return is_truncated && !stopped; }

}; /* RGWListVersionsRequest */

class RGWOpenRequest : public RGWLibRequest,
		       public RGWOpen /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;
  std::unique_ptr<rgw::sal::Bucket> sal_bucket;
  std::unique_ptr<rgw::sal::Object> sal_object;
  uint64_t _size;
  uint32_t flags;

  static constexpr uint32_t FLAG_NONE =   0x000;
  static constexpr uint32_t FLAG_WRITE =  0x001;
  static constexpr uint32_t FLAG_CREATE = 0x002;
  /* a read open of a name with no S3 object:  bucket-only (RGWOpen) */
  static constexpr uint32_t FLAG_UNPUBLISHED = 0x004;

  /* TODO: check args */
  RGWOpenRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		 const std::string& _bname, const std::string& _oname,
		 uint32_t _flags)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname),
      obj_name(_oname), _size(0), flags(_flags) {
    if (flags & (FLAG_WRITE | FLAG_CREATE)) {
      write_open = true;
    }
    unpublished = flags & FLAG_UNPUBLISHED;
    op = this;
  }

  const char* name() const override { return "stat_obj"; }
  RGWOpType get_type() override { return RGW_OP_STAT_OBJ; }

  /* getters */

  bool only_bucket() override {
    return (flags & (FLAG_WRITE | FLAG_CREATE | FLAG_UNPUBLISHED));
  }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "NFS"; /* XXX is this ok? */
    state->op = OP_UNKNOWN; /* XXX is this ok?  OPEN not a http_op */

    /* XXX derp derp derp */
    state->relative_uri = make_uri(bucket_name, obj_name);
    state->info.request_uri = state->relative_uri; // XXX
    state->info.effective_uri = state->relative_uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  void send_response_data(ceph::buffer::list& _bl) override {
    /* NOP */
  }

  void execute(optional_yield y) override {
    RGWOpen::execute(y);
    /* save Bucket and Object handles, and link them */
    auto state = get_state();
    sal_bucket = state->bucket->clone();
    sal_object = state->object->clone();
    sal_object->set_bucket(sal_bucket.get());
    _size = state->obj_size;
  }

}; /* RGWOpenRequest */

class RGWStatObjRequest : public RGWLibRequest,
			  public RGWGetObj /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;
  uint64_t _size;
  uint32_t flags;

  static constexpr uint32_t FLAG_NONE = 0x000;

  RGWStatObjRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		    const std::string& _bname, const std::string& _oname,
		    uint32_t _flags)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname), obj_name(_oname),
      _size(0), flags(_flags) {
    op = this;

    /* fixup RGWGetObj (already know range parameters) */
    RGWGetObj::range_parsed = true;
    RGWGetObj::get_data = false; // XXX
    RGWGetObj::partial_content = true;
    RGWGetObj::ofs = 0;
    RGWGetObj::end = UINT64_MAX;
  }

  const char* name() const override { return "stat_obj"; }
  RGWOpType get_type() override { return RGW_OP_STAT_OBJ; }

  real_time get_mtime() const {
    return lastmod;
  }

  /* attributes */
  uint64_t get_size() { return _size; }
  real_time ctime() { return mod_time; } // XXX
  real_time mtime() { return mod_time; }
  std::map<string, bufferlist>& get_attrs() { return attrs; }

  buffer::list* get_attr(const std::string& k) {
    auto iter = attrs.find(k);
    return (iter != attrs.end()) ? &(iter->second) : nullptr;
  }

  bool only_bucket() override { return false; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    /* XXX derp derp derp */
    state->relative_uri = make_uri(bucket_name, obj_name);
    state->info.request_uri = state->relative_uri; // XXX
    state->info.effective_uri = state->relative_uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override {
    return 0;
  }

  int send_response_data(ceph::buffer::list& _bl, off_t s_off,
                         off_t e_off) override {
    /* NOP */
    /* XXX save attrs? */
    return 0;
  }

  int send_response_data_error(optional_yield) override {
    /* NOP */
    return 0;
  }

  void execute(optional_yield y) override {
    RGWGetObj::execute(y);
    _size = get_state()->obj_size;
  }

}; /* RGWStatObjRequest */

class RGWStatBucketRequest : public RGWLibRequest,
			     public RGWStatBucket /* RGWOp */
{
public:
  std::string uri;
  std::map<std::string, buffer::list> attrs;
  RGWLibFS::BucketStats& bs;
  real_time ctime;
  bool name_matched = false;

  RGWStatBucketRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		       const std::string& _path,
		       RGWLibFS::BucketStats& _stats)
    : RGWLibRequest(_cct, std::move(_user)), bs(_stats) {
    uri = "/" + _path;
    op = this;
  }

  buffer::list* get_attr(const std::string& k) {
    auto iter = attrs.find(k);
    return (iter != attrs.end()) ? &(iter->second) : nullptr;
  }

  real_time get_ctime() { return ctime; }

  bool only_bucket() override { return false; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    /* XXX derp derp derp */
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override { return 0; }

  void complete() override {
    // get_state() will no longer be there after execute_req()
    // so save what we need from get_state()->bucket
    ctime = get_state()->bucket->get_creation_time();
    name_matched = get_state()->bucket->get_name().length() > 0;

    RGWOp::complete();
  }

  void send_response() override {
    bs.size = stats.size;
    bs.size_rounded = stats.size_rounded;
    bs.creation_time = get_state()->bucket->get_info().creation_time;
    bs.versioned = get_state()->bucket->get_info().versioned();
    bs.num_entries = stats.num_objects;
    std::swap(attrs, get_state()->bucket_attrs);
  }

  bool matched() { return name_matched; }

}; /* RGWStatBucketRequest */

class RGWStatLeafRequest : public RGWLibRequest,
			   public RGWListBucket /* RGWOp */
{
public:
  RGWFileHandle* rgw_fh;
  std::string path;
  bool matched;
  bool is_dir;
  bool exact_matched;

  RGWStatLeafRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		     RGWFileHandle* _rgw_fh, const std::string& _path)
    : RGWLibRequest(_cct, std::move(_user)), rgw_fh(_rgw_fh), path(_path),
      matched(false), is_dir(false), exact_matched(false) {
    default_max = 1000; // logical max {"foo", "foo/"}
    op = this;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "GET";
    state->op = OP_GET;

    /* XXX derp derp derp */
    std::string uri = "/" + rgw_fh->bucket_name() + "/";
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    prefix = rgw_fh->relative_object_name();
    if (prefix.length() > 0)
      prefix += "/";
    prefix += path;
    delimiter = '/';

    return 0;
  }

  int get_params(optional_yield) override {
    max = default_max;
    return 0;
  }

  void send_response() override {
    req_state* state = get_state();
    // try objects
    for (const auto& iter : objs) {
      auto& name = iter.key.name;
      ldpp_dout_fmt(this, 15, "RGWStatLeafRequest {} list uri={}  prefix={}  obj path={} target = {}",
		    __func__, state->relative_uri, prefix, name, path);
      /* XXX is there a missing match-dir case (trailing '/')? */
      matched = true;
      if (name == path) {
	exact_matched = true;
        return;
      }
    }
    // try prefixes
    for (auto& iter : common_prefixes) {
      auto& name = iter.first;
      ldpp_dout_fmt(this, 15, "RGWStatLeafRequest {} list uri={}  prefix={}  pref path={} (not chomped) target = {}",
		    __func__, state->relative_uri, prefix, name, path);
      matched = true;
      /* match-dir case (trailing '/') */
      if (name == prefix + "/") {
	exact_matched = true;
        is_dir = true;
        return;
      }
    }
  }

  virtual void send_versioned_response() {
    send_response();
  }
}; /* RGWStatLeafRequest */

/*
  put object
*/

class RGWWriteRequest : public RGWLibContinuedReq,
			public RGWPutObj /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;
  RGWFileHandle* rgw_fh;
  std::optional<rgw::BlockingAioThrottle> aio;
  std::unique_ptr<rgw::sal::Writer> processor;
  rgw::sal::DataProcessor* filter;
  boost::optional<RGWPutObj_Compress> compressor;
  CompressorRef plugin;
  buffer::list data;
  uint64_t timer_id;
  MD5 hash;
  off_t real_ofs;
  size_t bytes_written;
  bool eio;
  rgw::op_counters::CountersContainer counters;

  RGWWriteRequest(rgw::sal::Driver* driver, const RGWProcessEnv& penv,
		  std::unique_ptr<rgw::sal::User> _user,
		  RGWFileHandle* _fh, const std::string& _bname,
		  const std::string& _oname)
    : RGWLibContinuedReq(driver->ctx(), penv, std::move(_user)),
      bucket_name(_bname), obj_name(_oname),
      rgw_fh(_fh), filter(nullptr), timer_id(0), real_ofs(0),
      bytes_written(0), eio(false) {

    // in ctr this is not a virtual call
    // invoking this classes's header_init()
    (void) RGWWriteRequest::header_init();
    op = this;
    // Allow use of MD5 digest in FIPS mode for non-cryptographic purposes
    hash.SetFlags(EVP_MD_CTX_FLAG_NON_FIPS_ALLOW);
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "PUT";
    state->op = OP_PUT;

    /* XXX derp derp derp */
    std::string uri = make_uri(bucket_name, obj_name);
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override {
    req_state* state = get_state();
    /* we don't have (any) headers, so just create default ACLs */
    policy.create_default(state->owner.id, state->owner.display_name);
    return 0;
  }

  int get_data(buffer::list& _bl) override {
    /* XXX for now, use sharing semantics */
    uint32_t len = data.length();
    _bl = std::move(data);
    bytes_written += len;
    return len;
  }

  void put_data(off_t off, buffer::list& _bl) {
    if (off != real_ofs) {
      eio = true;
    }
    data = std::move(_bl);
    real_ofs += data.length();
    ofs = off; /* consumed in exec_continue() */
  }

  int exec_start() override;
  int exec_continue() override;
  int exec_finish() override;

  void send_response() override {}

  int verify_params() override {
    return 0;
  }
}; /* RGWWriteRequest */

/*
  copy object
*/
class RGWCopyObjRequest : public RGWLibRequest,
			  public RGWCopyObj /* RGWOp */
{
public:
  /* FSIO:  the mount it serves, which skips its notification */
  void set_fsio_origin(uint64_t mount) { fsio_origin = mount; }
  /* FSIO:  an NFS rename's copy (inflight/fsio-rename.md P-3.4, P-4) */
  void set_fsio_rename(rgw::sal::FSIORenameCopy* r) {
    fsio_rename = r;
    attrs_mod = rgw::sal::ATTRSMOD_RENAME;
  }
  RGWFileHandle* src_parent;
  RGWFileHandle* dst_parent;
  const std::string& src_name;
  const std::string& dst_name;
  std::string src_obj_name;
  std::string dst_obj_name;

  RGWCopyObjRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		    RGWFileHandle* _src_parent, RGWFileHandle* _dst_parent,
		    const std::string& _src_name, const std::string& _dst_name)
    : RGWLibRequest(_cct, std::move(_user)), src_parent(_src_parent),
      dst_parent(_dst_parent), src_name(_src_name), dst_name(_dst_name) {
    /* all requests have this */
    op = this;

    /* allow this request to replace selected attrs */
    attrs_mod = rgw::sal::ATTRSMOD_MERGE;
  }

  bool only_bucket() override { return true; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED

    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "PUT"; // XXX check
    state->op = OP_PUT;

    state->src_bucket_name = src_parent->bucket_name();
    state->bucket_name = dst_parent->bucket_name();

    src_obj_name = src_parent->format_child_name(src_name, false /* is_dir */);
    dst_obj_name = dst_parent->format_child_name(dst_name, false);

    int rc = valid_s3_object_name(dst_obj_name);
    if (rc != 0)
      return rc;

    state->object_key = dst_obj_name;
    state->object = RGWHandler::driver->get_object(state->object_key);

    /* XXX and fixup key attr (could optimize w/string ref and
     * dest_obj_name) */
    buffer::list ux_key;
    fh_key fhk = dst_parent->make_fhk(dst_name);
    rgw::encode(fhk, ux_key);
    emplace_attr(RGW_ATTR_UNIX_KEY1, std::move(ux_key));

#if 0 /* XXX needed? */
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */
#endif

    return 0;
  }

  int get_params(optional_yield) override {
    req_state* s = get_state();
    /* we don't have (any) headers, so just create default ACLs */
    dest_policy.create_default(s->owner.id, s->owner.display_name);
    /* src_object required before RGWCopyObj::verify_permissions() */
    s->src_object_key = src_obj_name;
    s->src_object = s->bucket->get_object(s->src_object_key);
    return 0;
  }

  void send_response() override {}
  void send_partial_response(off_t ofs) override {}

}; /* RGWCopyObjRequest */

class RGWGetAttrsRequest : public RGWLibRequest,
			   public RGWGetAttrs /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;

  RGWGetAttrsRequest(CephContext* _cct,
		     std::unique_ptr<rgw::sal::User> _user,
		     const std::string& _bname, const std::string& _oname)
    : RGWLibRequest(_cct, std::move(_user)), RGWGetAttrs(),
      bucket_name(_bname), obj_name(_oname) {
    op = this;
  }

  const flat_map<std::string, std::optional<buffer::list>>& get_attrs() {
    return attrs;
  }

  virtual bool only_bucket() { return false; }

  virtual int op_init() {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  virtual int header_init() {

    req_state* s = get_state();
    s->info.method = "GET";
    s->op = OP_GET;

    std::string uri = make_uri(bucket_name, obj_name);
    s->relative_uri = uri;
    s->info.request_uri = uri;
    s->info.effective_uri = uri;
    s->info.request_params = "";
    s->info.domain = ""; /* XXX ? */

    return 0;
  }

  virtual int get_params() {
    return 0;
  }

  virtual void send_response() {}

}; /* RGWGetAttrsRequest */

class RGWSetAttrsRequest : public RGWLibRequest,
			   public RGWSetAttrs /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;

  RGWSetAttrsRequest(CephContext* _cct, std::unique_ptr<rgw::sal::User> _user,
		     const std::string& _bname, const std::string& _oname)
    : RGWLibRequest(_cct, std::move(_user)), bucket_name(_bname), obj_name(_oname) {
    op = this;
  }

  const std::map<std::string, buffer::list>& get_attrs() {
    return attrs;
  }

  bool only_bucket() override { return false; }

  int op_init() override {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  int header_init() override {

    req_state* state = get_state();
    state->info.method = "PUT";
    state->op = OP_PUT;

    /* XXX derp derp derp */
    std::string uri = make_uri(bucket_name, obj_name);
    state->relative_uri = uri;
    state->info.request_uri = uri; // XXX
    state->info.effective_uri = uri;
    state->info.request_params = "";
    state->info.domain = ""; /* XXX ? */

    return 0;
  }

  int get_params(optional_yield) override {
    return 0;
  }

  void send_response() override {}

}; /* RGWSetAttrsRequest */

/* a change the FSIO driver makes, under RGWSetAttrs' permission check */
class RGWFSIOSetAttrsRequest : public RGWSetAttrsRequest
{
  std::function<int(const DoutPrefixProvider*)> change;

public:
  RGWFSIOSetAttrsRequest(CephContext* _cct,
			 std::unique_ptr<rgw::sal::User> _user,
			 const std::string& _bname, const std::string& _oname,
			 std::function<int(const DoutPrefixProvider*)> _change)
    : RGWSetAttrsRequest(_cct, std::move(_user), _bname, _oname),
      change(std::move(_change)) {}

  void execute(optional_yield) override {
    op_ret = change(this);
  }
}; /* RGWFSIOSetAttrsRequest */

class RGWRMAttrsRequest : public RGWLibRequest,
			  public RGWRMAttrs /* RGWOp */
{
public:
  const std::string& bucket_name;
  const std::string& obj_name;

  RGWRMAttrsRequest(CephContext* _cct,
		     std::unique_ptr<rgw::sal::User> _user,
		     const std::string& _bname, const std::string& _oname)
    : RGWLibRequest(_cct, std::move(_user)), RGWRMAttrs(),
      bucket_name(_bname), obj_name(_oname) {
    op = this;
  }

  const rgw::sal::Attrs& get_attrs() {
    return attrs;
  }

  virtual bool only_bucket() { return false; }

  virtual int op_init() {
    // assign driver, s, and dialect_handler
    // framework promises to call op_init after parent init
    RGWOp::init(RGWHandler::driver, get_state(), this);
    op = this; // assign self as op: REQUIRED
    return 0;
  }

  virtual int header_init() {

    req_state* s = get_state();
    s->info.method = "DELETE";
    s->op = OP_PUT;

    std::string uri = make_uri(bucket_name, obj_name);
    s->relative_uri = uri;
    s->info.request_uri = uri;
    s->info.effective_uri = uri;
    s->info.request_params = "";
    s->info.domain = ""; /* XXX ? */

    return 0;
  }

  virtual int get_params() {
    return 0;
  }

  virtual void send_response() {}

}; /* RGWRMAttrsRequest */

/*
 * Send request to get the rados cluster stats
 */


} /* namespace rgw */
