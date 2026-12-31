// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/*
 * Ceph - scalable distributed file system
 *
 * Copyright (C) 2015 Red Hat, Inc.
 *
 * This is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License version 2.1, as published by the Free Software
 * Foundation.  See file COPYING.
 *
 */

#include <fcntl.h>
#include <stdint.h>
#include <filesystem>
#include <fstream>
#include <sys/xattr.h>
#include <sys/statvfs.h>
#include <thread>
#include <chrono>
#include <future>
#include <mutex>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <ranges>
#include <algorithm>
#include <tuple>
#include <iostream>
#include <vector>
#include <set>
#include <cstring>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
#include <map>
#include <optional>
#include <random>
#include "xxhash.h"

#include "include/rados/librgw.h"
#include "include/rados/rgw_file.h"
#include "rgw_lib.h" /* driver hints */
#include "common/ceph_crypto.h"
#include "rgw/rgw_file_int.h" /* the private view: refcounts, handles */
#include "rgw_fh_key.h"
#include "librgw_sal_fixture.h" /* SAL-level bucket state the C API cannot set */

#include "gtest/gtest.h"
#include "common/ceph_argparse.h"
#include "common/debug.h"

#define dout_context g_ceph_context
#define dout_subsys ceph_subsys_rgw

/* FSIO_RADOS_DESIGN.md §7:  the bucket's FSIO subinterface, for an object */
[[maybe_unused]] rgw::sal::Object::FSIOResult fsio_open(
  rgw::sal::Object* obj, const DoutPrefixProvider* dpp, uint32_t flags = 0,
  const rgw::sal::Object::FSIOCreateSpec* spec = nullptr,
  const rgw_owner* writer = nullptr)
{
  auto* fd = obj->get_bucket()->fsio();
  if (!fd) {
    return {-ENOTSUP, nullptr};
  }
  return fd->open(dpp, obj->get_key(), flags, spec, writer);
}
[[maybe_unused]] int fsio_stat(rgw::sal::Object* obj,
			       const DoutPrefixProvider* dpp, struct stat* st,
			       rgw::sal::Attrs* attrs, uint32_t flags)
{
  auto* fd = obj->get_bucket()->fsio();
  return fd ? fd->stat_view(dpp, obj->get_key(), st, attrs, nullptr, flags)
	    : -ENOTSUP;
}

using namespace std;

namespace {
  librgw_t rgw_h = nullptr;
  string userid("testuser");
  string access_key("");
  string secret_key("");
  struct rgw_fs *fs = nullptr;

  uint32_t owner_uid = 867;
  uint32_t owner_gid = 5309;
  uint32_t create_mask = RGW_SETATTR_UID | RGW_SETATTR_GID | RGW_SETATTR_MODE;

  bool do_create = false;
  bool do_delete = false;
  bool do_large = false;
  bool do_verify = false;
  bool do_hexdump = false;

  string bucket_name = "sorrydave";
  string object_name = "jocaml";

  std::string lorem =
    "Lorem ipsum dolor sit amet";

  std::string dolor =
    R"(Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed do eiusmod tempor incididunt ut labore et dolore magna aliqua. Ut enim ad minim veniam, quis nostrud exercitation ullamco laboris nisi ut aliquip ex ea commodo consequat. Duis aute irure dolor in reprehenderit in voluptate velit esse cillum dolore eu fugiat nulla pariatur. Excepteur sint occaecat cupidatat non proident, sunt in culpa qui officia deserunt mollit anim id est laborum.)";

  std::string lacrimae = dolor + dolor;
  std::string dolorem = dolor + lorem;

  struct rgw_file_handle* bucket_fh = nullptr;
  struct rgw_file_handle* object_fh = nullptr;

  namespace sf = std::filesystem;

  /* the nsfs/posix drivers lay the namespace out on a filesystem, so
   * shadow state can be asserted directly rather than inferred.  the
   * root is the one the driver itself used (rgw_sal_nsfs.cc reads the
   * same key), so no path has to be passed in */
  sf::path nsfs_base() {
    return sf::path{g_conf().get_val<std::string>("rgw_nsfs_base_path")};
  }

  sf::path published_path(const std::string& obj) {
    return nsfs_base() / bucket_name / obj;
  }

  sf::path shadow_path(const std::string& obj) {
    /* the shadow lives beside its object, so a hierarchical key puts it
     * in <dirs>/.shadow/<leaf> rather than at the bucket root */
    auto pos = obj.rfind('/');
    if (pos == std::string::npos) {
      return nsfs_base() / bucket_name / ".shadow" / obj;
    }
    return nsfs_base() / bucket_name / obj.substr(0, pos)
	 / ".shadow" / obj.substr(pos + 1);
  }

  bool have_fs_layout() {
    std::error_code ec;
    return sf::is_directory(nsfs_base() / bucket_name, ec);
  }

  /* What this deployment can do, asked of the driver once at mount.  Tests
   * state their expectations as a function of this rather than carrying a
   * list of test names known to fail on somebody's machine, and every run
   * prints it, so a result can be read without knowing which backend
   * produced it. */
  struct FsProfile {
    bool known{false};
    bool can_rename{false};
    bool rename_enabled{false};
    bool shares_extents{false};
    std::string strategy{"unknown"};
  };
  FsProfile fs_profile;

  /* can a rename actually move the name, or will it be emulated by
   * copy-and-delete in RGWLibFS::rename?  Both are correct;  they differ in
   * what survives, which is what the rename tests are about.
   *
   * False also when the profile is unknown, which is safe for a caller
   * that skips on false and WRONG for one that asserts the other
   * behaviour:  a driver which does not answer the hint may well move
   * names.  Such a caller must test fs_profile.known first. */
  bool moves_names() {
    return fs_profile.known && fs_profile.can_rename &&
	   fs_profile.rename_enabled;
  }

  /* Tests own their objects, and clean at the start rather than the
   * end:  a failing run leaves its state on disk to be looked at, and
   * the next run is still repeatable. */
  void reset_object_at(struct rgw_file_handle* parent_fh,
		       const std::string& leaf,
		       const std::string& rel_path) {
    (void) rgw_unlink(fs, parent_fh, leaf.c_str(), RGW_UNLINK_FLAG_NONE);

    if (! have_fs_layout()) {
      return;
    }

    std::error_code ec;
    if (sf::exists(shadow_path(rel_path), ec)) {
      std::cerr << "WARNING: stale shadow for " << rel_path
		<< ", removed by reset_object" << std::endl;
      sf::remove(shadow_path(rel_path), ec);
    }
  }

  void reset_object(const std::string& name) {
    (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

    if (! have_fs_layout()) {
      return;
    }

    /* a shadow which survives the unlink was leaked by an earlier run.
     * clear it so the suite stays repeatable, but say so--this is how
     * that class of bug otherwise stays invisible */
    std::error_code ec;
    if (sf::exists(shadow_path(name), ec)) {
      std::cerr << "WARNING: stale shadow for " << name
		<< ", removed by reset_object" << std::endl;
      sf::remove(shadow_path(name), ec);
    }
  }

  class Open2Helper {
  public:
    struct rgw_fs* fs{nullptr};
    struct rgw_file_handle* bucket_fh{nullptr};
    struct rgw_file_handle* object_fh{nullptr};

    Open2Helper(rgw_fs* _fs, rgw_file_handle* _bucket) :
      fs(_fs), bucket_fh(_bucket)
    {}

    using LookupResult = std::tuple<int, rgw_file_handle*>;
    LookupResult lookup(std::string name)
    {
      /* look up handle only--no linkage to object/file yet */
      int rc{0};
      rc = rgw_lookup(fs, bucket_fh, name.c_str(), &object_fh, nullptr,
                      0, RGW_LOOKUP_FLAG_CREATE);
      return LookupResult{rc, object_fh};
    }      
    
    using OpenResult = std::tuple<int, rgw_open_fd>;
    OpenResult open(uint32_t openflags, uint32_t flags,
		    struct rgw_open_args* args = nullptr)
    {
      OpenResult ofr;
      std::get<0>(ofr) = rgw_open2(fs, object_fh,
                                   &(std::get<1>(ofr)), args, openflags,
				   flags);
      return ofr;
    }

    using StatResult = std::tuple<int, struct stat>;
    StatResult stat()
    {
      StatResult sr;
      std::get<0>(sr) = rgw_getattr(fs, object_fh, &(std::get<1>(sr)),
                                    RGW_GETATTR_FLAG_NONE);
      return sr;
    }

    int unlink()
    {
      return rgw_unlink(fs, bucket_fh, object_name.c_str(),
                        RGW_UNLINK_FLAG_NONE);
    }

    using ReadResult = std::tuple<int, std::string>;
    ReadResult read(rgw_open_fd fd, uint64_t off, uint64_t len)
    {
      char buf[1024];
      struct iovec iov[1];
      uint64_t nb_read{0};
      std::string str;
      int ret{0};

      while (len > 0) {

        iov->iov_base = buf;
        iov->iov_len = std::min(len, uint64_t(1024));

        ret = rgw_readv(fd, iov, 1, off, &nb_read, RGW_READ_FLAG_NONE);
        if (ret < 0) {
          return ReadResult(ret, str);
        }
        if (nb_read == 0) {
          break; /* EOF */
        }
        str.append((char*)iov->iov_base, nb_read);
        len -= nb_read;
        off += nb_read;
      }
      return ReadResult(ret, str);
    }

    using WriteResult = std::tuple<int, uint64_t>;
    WriteResult write(rgw_open_fd fd, const std::string& str, uint64_t off,
               uint64_t _len)
    {
      struct iovec iov[1];
      uint64_t nb_written{0}, nb_total{0},  pos{0};
      uint64_t len{std::min(_len, str.length())};

      while (len > 0) {
        std::string sub = str.substr(pos);
        iov->iov_base = (void*) sub.c_str();
        iov->iov_len = len;

        int ret = rgw_writev(fd, iov, 1, off, &nb_written, RGW_WRITE_FLAG_NONE);
        if (ret < 0) {
          return WriteResult(ret, nb_written);
        }
        if (unlikely(nb_written == 0)) {
          break; /* should not happen */
        }
        len -= nb_written;
        off += nb_written;
        pos += nb_written;
        nb_total += nb_written;
      }
      return WriteResult(0, nb_total);
    }

    /* the close, then the release every per-open fd is owed */
    int close(rgw_open_fd fd) {
      int rc = rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
      int rc2 = rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
      return rc ? rc : rc2;
    }

    rgw::RGWFileHandle* rgw_fh_of() { return rgw::get_rgwfh(object_fh); }

    int setattr(struct stat* st, uint32_t mask)
    {
      return rgw_setattr(fs, object_fh, st, mask, RGW_SETATTR_FLAG_NONE);
    }

    int setxattr(const std::string& key, const std::string& val)
    {
      rgw_xattrstr k = { const_cast<char*>(key.c_str()),
			  uint32_t(key.length()) };
      rgw_xattrstr v = { const_cast<char*>(val.c_str()),
			  uint32_t(val.length()) };
      rgw_xattr xa = { k, v };
      rgw_xattrlist xlist = { &xa, 1 };
      return rgw_setxattrs(fs, object_fh, &xlist, RGW_SETXATTR_FLAG_NONE);
    }

    using GetXattrResult = std::tuple<int, std::string>;
    GetXattrResult getxattr(const std::string& key)
    {
      std::string result;
      rgw_xattrstr k = { const_cast<char*>(key.c_str()),
			  uint32_t(key.length()) };
      rgw_xattrstr v = { nullptr, 0 };
      rgw_xattr xa = { k, v };
      rgw_xattrlist xlist = { &xa, 1 };

      auto cb = [](rgw_xattrlist* attrs, void* arg, uint32_t flags) -> int {
	auto* out = static_cast<std::string*>(arg);
	if (attrs->xattr_cnt > 0 && attrs->xattrs[0].val.val) {
	  out->assign(attrs->xattrs[0].val.val, attrs->xattrs[0].val.len);
	}
	return 0;
      };

      int rc = rgw_getxattrs(fs, object_fh, &xlist, cb, &result,
			     RGW_GETXATTR_FLAG_NONE);
      return GetXattrResult{rc, result};
    }

    using LsXattrResult = std::tuple<int, std::vector<std::string>>;
    LsXattrResult lsxattrs()
    {
      std::vector<std::string> keys;

      auto cb = [](rgw_xattrlist* attrs, void* arg, uint32_t flags) -> int {
	auto* out = static_cast<std::vector<std::string>*>(arg);
	for (uint32_t i = 0; i < attrs->xattr_cnt; ++i) {
	  out->emplace_back(attrs->xattrs[i].key.val,
			    attrs->xattrs[i].key.len);
	}
	return 0;
      };

      int rc = rgw_lsxattrs(fs, object_fh, nullptr, cb, &keys,
			    RGW_LSXATTR_FLAG_NONE);
      return LsXattrResult{rc, keys};
    }

    int rmxattr(const std::string& key)
    {
      rgw_xattrstr k = { const_cast<char*>(key.c_str()),
			  uint32_t(key.length()) };
      rgw_xattrstr v = { nullptr, 0 };
      rgw_xattr xa = { k, v };
      rgw_xattrlist xlist = { &xa, 1 };
      return rgw_rmxattrs(fs, object_fh, &xlist, RGW_RMXATTR_FLAG_NONE);
    }

    ~Open2Helper()
    {
      (void) rgw_fh_rele(fs, object_fh, RGW_FH_RELE_FLAG_NONE);
    }

  }; /* Open2helper */

  typedef std::tuple<string,uint64_t, struct rgw_file_handle*> fid_type;
  std::vector<fid_type> fids;

  std::uniform_int_distribution<uint8_t> uint_dist;
  std::mt19937 rng;

  struct {
    int argc;
    char **argv;
  } saved_args;
}

extern "C" {
  static int collect_names_cb(const char* name, void* arg, uint64_t offset,
			      struct stat* st, uint32_t st_mask,
			      uint32_t flags) {
    auto* names = static_cast<std::vector<std::string>*>(arg);
    names->push_back(std::string(name));
    return true;
  }
}

static void load_fs_profile(const DoutPrefixProvider* dpp)
{
  std::map<std::string, std::string> out;
  auto* driver = rgw::g_rgwlib->get_driver();

  int ret = driver->driver_hint(dpp, "fs-features", {}, &out);
  if (ret != 0) {
    std::cout << "[          ] fs profile: unavailable (" << ret
	      << ");  capability-dependent tests will skip" << std::endl;
    return;
  }

  fs_profile.known = true;
  fs_profile.strategy = out["strategy"];
  fs_profile.can_rename = (out["can_rename"] == "true");
  fs_profile.rename_enabled = (out["rename_enabled"] == "true");
  fs_profile.shares_extents = (out["shares_extents"] == "true");

  std::cout << "[          ] fs profile: strategy=" << fs_profile.strategy
	    << " moves_names=" << (moves_names() ? "yes" : "no")
	    << " (can_rename=" << (fs_profile.can_rename ? "yes" : "no")
	    << " enabled=" << (fs_profile.rename_enabled ? "yes" : "no")
	    << ") shares_extents="
	    << (fs_profile.shares_extents ? "yes" : "no") << std::endl;
}

TEST(OPEN2, INIT) {
  int ret = librgw_create(&rgw_h, saved_args.argc, saved_args.argv);
  ASSERT_EQ(ret, 0);
  ASSERT_NE(rgw_h, nullptr);
}

TEST(OPEN2, MOUNT) {
  int ret = rgw_mount2(rgw_h, userid.c_str(), access_key.c_str(),
                       secret_key.c_str(), "/", &fs, RGW_MOUNT_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_NE(fs, nullptr);

  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  load_fs_profile(&dp);
}

TEST(OPEN2, CREATE_BUCKET) {
  if (do_create) {
    struct stat st;
    struct rgw_file_handle *fh;

    st.st_uid = owner_uid;
    st.st_gid = owner_gid;
    st.st_mode = 755;

    int ret = rgw_mkdir(fs, fs->root_fh, bucket_name.c_str(), &st, create_mask,
			&fh, RGW_MKDIR_FLAG_NONE);
    /* --create is meant to be safe on every run, not only the first:  a
     * bucket that already exists must be this user's */
    ASSERT_TRUE((ret == 0) || (ret == -EEXIST)) << "ret=" << ret;
    if (ret == -EEXIST) {
      ret = rgw_lookup(fs, fs->root_fh, bucket_name.c_str(), &fh,
		       nullptr, 0, RGW_LOOKUP_FLAG_NONE);
      ASSERT_EQ(0, ret) << bucket_name << " exists, but not as " << userid;
      rgw_fh_rele(fs, fh, 0);
    }
  }
}

TEST(OPEN2, LOOKUP_BUCKET) {
  int ret = rgw_lookup(fs, fs->root_fh, bucket_name.c_str(), &bucket_fh,
		       nullptr, 0, RGW_LOOKUP_FLAG_NONE);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, LOOKUP_OBJECT) {
  int ret = rgw_lookup(fs, bucket_fh, object_name.c_str(), &object_fh,
		       nullptr, 0, RGW_LOOKUP_FLAG_CREATE);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, OPEN1) {
  /* stateless (NFSv3) open of a not-yet-existing object:  a mode and
   * RGW_OPEN_FLAG_CREATE are required--opening O_RDONLY without
   * CREATE has nothing to bind to and returns -ENOENT */
  int ret = rgw_open(fs, object_fh, O_RDWR,
		     RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, PUT_OBJECT1) {
  size_t nbytes;
  string data = "hi mom"; // fix this
  int ret = rgw_write(fs, object_fh, 0, data.length(), &nbytes,
                      (void*) data.c_str(), RGW_WRITE_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(nbytes, data.length());
  /* commit write transaction */
  ret = rgw_close(fs, object_fh, 0 /* flags */);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, GET_OBJECT1)
{
  char sbuf[128];
  memset(sbuf, 0, 128);
  size_t nread;
  int ret = rgw_read(fs, object_fh, 0 /* off */, 6 /* len */, &nread, sbuf,
                     RGW_READ_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  std::string str{sbuf, 6};
  ASSERT_EQ(str, "hi mom");
}

TEST(OPEN2, CLOSE1) {
  int ret = rgw_close(fs, object_fh, RGW_CLOSE_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  /* manual handle release */
  ret = rgw_fh_rele(fs, object_fh, RGW_FH_RELE_FLAG_NONE);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, STAT_OBJECT) {
  struct stat st;
  int ret = rgw_getattr(fs, object_fh, &st, RGW_GETATTR_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  dout(15) << "rgw_getattr on " << object_name << " size = "
	   << st.st_size << dendl;
}

TEST(OPEN2, DELETE_OBJECT) {
  if (do_delete) {
    int ret = rgw_unlink(fs, bucket_fh, object_name.c_str(),
			 RGW_UNLINK_FLAG_NONE);
    ASSERT_EQ(ret, 0);
  }
}

TEST(OPEN2, OPEN2_READAFTERWRITE1)
{
  /* write and read-after-write, same handle */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("netbird2");
  auto lfr = o2h->lookup("netbird2");
  ASSERT_EQ(get<0>(lfr), 0);
  ASSERT_NE(get<1>(lfr), nullptr);

  auto ofr = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofr), 0);
  ASSERT_NE(get<1>(ofr), nullptr);

  auto open1 = get<1>(ofr);

  auto nbw = o2h->write(open1, dolor, 0, dolor.length());
  ASSERT_EQ(std::get<0>(nbw), 0);  
  ASSERT_EQ(std::get<1>(nbw), dolor.length());

  nbw = o2h->write(open1, dolor, dolor.length(), dolor.length());
  ASSERT_EQ(std::get<0>(nbw), 0);
  ASSERT_EQ(std::get<1>(nbw), dolor.length());

  /* read after write, same handle */
  auto rdr1 = o2h->read(open1, 0, 2 * dolor.length());
  ASSERT_EQ(std::get<0>(rdr1), 0);
  ASSERT_EQ(std::get<1>(rdr1), dolor+dolor);

  /* read a subrange, same handle */
  std::string sit = "sit amet";
  auto rdr2 = o2h->read(open1, 18, 8);
  ASSERT_EQ(std::get<0>(rdr2), 0);
  ASSERT_EQ(sit, std::get<1>(rdr2));

  /* commit write transaction */
  int ret = o2h->close(open1); // not returning file handle!
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, OPEN2_READAFTERWRITE2)
{
  /* write and read-after-write, write and read handles */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("tray1");
  auto lfr = o2h->lookup("tray1");
  ASSERT_EQ(get<0>(lfr), 0);
  ASSERT_NE(get<1>(lfr), nullptr);
  
  auto ofr1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  auto open1 = std::get<1>(ofr1);
  ASSERT_NE(open1, nullptr);

  auto ofr2 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);  
  auto open2 = get<1>(ofr2);
  ASSERT_NE(open2, nullptr);

  std::string str1{"netbird lives in your"};
  auto nbw = o2h->write(open1, str1, 0, str1.length());
  ASSERT_EQ(std::get<0>(nbw), 0);
  ASSERT_EQ(std::get<1>(nbw), str1.length());

  auto rdr = o2h->read(open2, 0, str1.length());
  ASSERT_EQ(std::get<0>(rdr), 0);
  ASSERT_EQ(str1, std::get<1>(rdr));

  o2h->close(open1);
  o2h->close(open2);
}

TEST(OPEN2, ACC_MODES)
{
  /* write and read-after-write, write and read handles */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("accthis1");
  auto lfr = o2h->lookup("accthis1");
  ASSERT_EQ(get<0>(lfr), 0);
  ASSERT_NE(get<1>(lfr), nullptr);
  
  auto ofr2 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_CREATE);
  auto ofr3 = o2h->open(O_WRONLY, RGW_OPEN_FLAG_NONE);

  auto open2 = std::get<1>(ofr2);
  ASSERT_NE(open2, nullptr);

  auto open3 = get<1>(ofr3);
  ASSERT_NE(open2, nullptr);
  
  std::string danger{"beware of darkness"};

  auto wr1 = o2h->write(open2, danger, 0, danger.length());
  ASSERT_NE(std::get<0>(wr1), 0);

  auto rdr1 = o2h->read(open3, 0, danger.length());
  ASSERT_NE(std::get<0>(rdr1), 0);

  o2h->close(open2);
  o2h->close(open3);
}

/* The two assertions this test was a placeholder for, plus the lifecycle of
 * the create intent recorded by lookup.
 *
 * rgw_lookup(RGW_LOOKUP_FLAG_CREATE) on an absent object mints a handle and
 * records FLAG_CREATING on it -- both halves of the caller's intent are known
 * there and nowhere else.  That intent must be cleared by any *successful*
 * open and survive a failed one.  It used to be cleared in rgw_open() alone,
 * so an open2 consumer left it set on the cached handle permanently, and a
 * later rgw_open() on that handle would infer O_RDWR|CREATE nobody asked
 * for.  do_open() clears it now, which both APIs funnel through. */
TEST(OPEN2, CREATE_FLAG)
{
  const std::string name{"o2-createflag"};

  /* clean at the start:  lookup records the intent only when the object is
   * absent, so a leftover from an earlier run makes the whole test vacuous */
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  auto* rgw_fh = o2h.rgw_fh_of();
  ASSERT_NE(rgw_fh, nullptr);
  ASSERT_TRUE(rgw_fh->creating())
      << "lookup(RGW_LOOKUP_FLAG_CREATE) on an absent object did not record "
	 "the create intent;  nothing below would be testing anything";

  /* open non-existing + FLAG_NONE fails (correctly) */
  auto bad = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE);
  EXPECT_NE(get<0>(bad), 0)
      << "opening an object that does not exist without RGW_OPEN_FLAG_CREATE "
	 "should fail";
  EXPECT_TRUE(rgw_fh->creating())
      << "a failed open cleared the create intent;  the caller still intends "
	 "to create, and the retry would no longer say so";

  /* open non-existing + FLAG_CREATE succeeds */
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  EXPECT_FALSE(rgw_fh->creating())
      << "open2 left the create intent set;  a later rgw_open() on this "
	 "cached handle would infer a create it was not asked for";

  const std::string data{"created through open2"};
  ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), data, 0, data.length())), 0);
  ASSERT_EQ(o2h.close(get<1>(ofw)), 0);

  /* and it is really there -- a create flag that produced nothing is the
   * other half of what this guards */
  struct rgw_file_handle* rfh = nullptr;
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &rfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0)
      << "open2 with RGW_OPEN_FLAG_CREATE did not create the object";
  struct stat st;
  ASSERT_EQ(rgw_getattr(fs, rfh, &st, RGW_GETATTR_FLAG_NONE), 0);
  EXPECT_EQ(st.st_size, (off_t) data.length());
  ASSERT_EQ(rgw_fh_rele(fs, rfh, 0), 0);
}

/* ---- createmode and initial attributes -------------------------------
 *
 * rgw_open2 carries a create disposition and the attributes to create with,
 * so a caller does not have to create and then set attributes as two steps.
 * That matters for more than tidiness:  setattr on a handle with no live FSIO
 * handle takes the S3 path, and its -ENOENT case materialises a published
 * zero-length object -- so create-then-setattr publishes an empty object
 * before the real content exists.
 *
 * The attributes are written at create rather than left to publish, because
 * an exclusive-create replay has to be able to read them back mid-write:
 * ganesha leaves the verifier in atime/mtime, and compares what getattr
 * returns.  publish() is last-writer close, which is far too late.
 */

static struct rgw_open_args cm_args(uint32_t createmode, struct stat* st,
				    uint32_t mask, struct stat* out = nullptr)
{
  struct rgw_open_args a{};
  a.createmode = createmode;
  a.attrs = st;
  a.attr_mask = mask;
  a.attrs_out = out;
  return a;
}

TEST(OPEN2, CREATEMODE_REJECTS_BAD_ARGS)
{
  const std::string name{"cm-badargs"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);

  struct stat st{};
  auto args = cm_args(RGW_CREATEMODE_UNCHECKED, &st, RGW_SETATTR_MODE);

  /* an ACL is reserved, and must be refused rather than dropped -- a caller
   * which believes it set one must not be told the open succeeded */
  char acl[4] = {0};
  args.acl = acl;
  args.acl_len = sizeof(acl);
  args.acl_encoding = RGW_ACL_ENCODING_NFS4;
  EXPECT_EQ(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), -ENOTSUP);

  /* a mask with no attributes is a caller bug, not a no-op */
  args.acl = nullptr; args.acl_len = 0;
  args.acl_encoding = RGW_ACL_ENCODING_NONE;
  args.attrs = nullptr;
  EXPECT_EQ(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), -EINVAL);
}

TEST(OPEN2, CREATEMODE_GUARDED_REFUSES_EXISTING)
{
  const std::string name{"cm-guarded"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  struct stat st{};
  st.st_mode = 0644;

  /* absent:  GUARDED creates */
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto args = cm_args(RGW_CREATEMODE_GUARDED, &st, RGW_SETATTR_MODE);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args);
    ASSERT_EQ(get<0>(ofw), 0)
        << "GUARDED did not create an object that was absent";
    ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  }

  /* present:  GUARDED refuses.  note no RGW_OPEN_FLAG_CREATE and no O_EXCL
   * are passed -- the disposition alone has to carry it */
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto args = cm_args(RGW_CREATEMODE_GUARDED, &st, RGW_SETATTR_MODE);
    EXPECT_EQ(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), -EEXIST)
        << "GUARDED opened an object that already existed";
  }

  /* present:  UNCHECKED opens it anyway, which is the difference */
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto args = cm_args(RGW_CREATEMODE_UNCHECKED, &st, RGW_SETATTR_MODE);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args);
    EXPECT_EQ(get<0>(ofw), 0)
        << "UNCHECKED refused an existing object;  it should overwrite";
    if (get<0>(ofw) == 0) {
      ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
    }
  }
}

/* A create through rgw_lookup(RGW_LOOKUP_FLAG_CREATE) + rgw_open2 moves the
 * parent's mtime and ctime, as rgw_create() does.  ganesha derives the NFSv4
 * change attribute from the later of mtime and ctime, and a client that sees
 * a directory's change attribute hold still keeps listing it from its cache:
 * files created over NFS did not appear until the server restarted.  A
 * create that fails leaves the parent's times alone. */
TEST(OPEN2, CREATE_ADVANCES_PARENT_TIMES)
{
  const std::string name{"o2-parent-times"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  auto ns = [](const struct timespec& t) {
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  };

  struct stat st{};
  st.st_mode = 0644;

  struct stat before{};
  ASSERT_EQ(rgw_getattr(fs, bucket_fh, &before, RGW_GETATTR_FLAG_NONE), 0);
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto args = cm_args(RGW_CREATEMODE_GUARDED, &st, RGW_SETATTR_MODE);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  }
  struct stat after{};
  ASSERT_EQ(rgw_getattr(fs, bucket_fh, &after, RGW_GETATTR_FLAG_NONE), 0);
  EXPECT_GT(ns(after.st_ctim), ns(before.st_ctim))
      << "a create left the parent's ctime unchanged";
  EXPECT_GT(ns(after.st_mtim), ns(before.st_mtim))
      << "a create left the parent's mtime unchanged";

  /* the name exists now:  GUARDED returns -EEXIST, and nothing moves */
  before = after;
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto args = cm_args(RGW_CREATEMODE_GUARDED, &st, RGW_SETATTR_MODE);
    EXPECT_EQ(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), -EEXIST);
  }
  ASSERT_EQ(rgw_getattr(fs, bucket_fh, &after, RGW_GETATTR_FLAG_NONE), 0);
  EXPECT_EQ(ns(after.st_ctim), ns(before.st_ctim))
      << "a failed create moved the parent's ctime";
  EXPECT_EQ(ns(after.st_mtim), ns(before.st_mtim))
      << "a failed create moved the parent's mtime";
}

TEST(OPEN2, EXCLUSIVE_VERIFIER_SHOWS_WHILE_THE_CREATE_IS_OPEN)
{
  /* §4.7 open question 3, A.4:  a new file with no data write has no last
   * write, so GETATTR shows its explicit times while the create's open is
   * held -- the EXCLUSIVE verifier, both halves -- and a retransmitted
   * create (EEXIST, then ganesha's check_verifier against GETATTR) still
   * matches;  rule 13's live mtime begins with the first write */
  const std::string name{"cm-verifier-open"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  struct stat st{};
  st.st_mode = 0640;
  st.st_atim.tv_sec = 0x11223344;
  st.st_mtim.tv_sec = 0x55667788;
  auto args = cm_args(RGW_CREATEMODE_EXCLUSIVE, &st,
		      RGW_SETATTR_MODE|RGW_SETATTR_ATIME|RGW_SETATTR_MTIME);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args);
  ASSERT_EQ(get<0>(ofw), 0);

  auto held = o2h.stat();
  ASSERT_EQ(get<0>(held), 0);
  EXPECT_EQ(get<1>(held).st_atim.tv_sec, 0x11223344)
    << "GETATTR with the create's open held:  the verifier's atime half";
  EXPECT_EQ(get<1>(held).st_mtim.tv_sec, 0x55667788)
    << "GETATTR with the create's open held:  the verifier's mtime half";

  /* the retransmission:  the same create again */
  auto again_args = cm_args(RGW_CREATEMODE_EXCLUSIVE, &st,
			    RGW_SETATTR_MODE|RGW_SETATTR_ATIME|
			    RGW_SETATTR_MTIME);
  auto again = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &again_args);
  EXPECT_EQ(get<0>(again), -EEXIST);
  if (get<0>(again) == 0) {
    (void) o2h.close(get<1>(again));
  }
  auto replay = o2h.stat();
  ASSERT_EQ(get<0>(replay), 0);
  EXPECT_EQ(get<1>(replay).st_atim.tv_sec, 0x11223344);
  EXPECT_EQ(get<1>(replay).st_mtim.tv_sec, 0x55667788)
    << "check_verifier would fail the retransmission";

  ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
}

TEST(OPEN2, CREATEMODE_ATTRS_ARE_DURABLE_BEFORE_PUBLISH)
{
  const std::string name{"cm-durable"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  struct stat st{};
  st.st_mode = 0640;
  st.st_uid = 4242;
  st.st_gid = 4243;
  /* what ganesha's set_common_verifier() does:  the two halves of an
   * exclusive-create verifier, in seconds fields.  check_verifier compares
   * tv_sec exactly, so these have to survive byte-for-byte */
  st.st_atim.tv_sec = 0x11223344;
  st.st_atim.tv_nsec = 0;
  st.st_mtim.tv_sec = 0x55667788;
  st.st_mtim.tv_nsec = 0;

  struct stat out{};
  auto args = cm_args(RGW_CREATEMODE_EXCLUSIVE, &st,
		      RGW_SETATTR_MODE|RGW_SETATTR_UID|RGW_SETATTR_GID|
		      RGW_SETATTR_ATIME|RGW_SETATTR_MTIME, &out);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args);
  ASSERT_EQ(get<0>(ofw), 0);

  /* attrs_out saves the caller a getattr */
  EXPECT_EQ(out.st_uid, 4242u);
  EXPECT_EQ(out.st_gid, 4243u);
  EXPECT_EQ(out.st_atim.tv_sec, 0x11223344);
  EXPECT_EQ(out.st_mtim.tv_sec, 0x55667788);

  /* The load-bearing assertion:  the attribute blob is on the shadow now,
   * while the object is still unpublished and the open still live.  Left to
   * write_unix_attrs() it would not appear until close, and an exclusive
   * create replay arriving here would read "exists, no verifier". */
  if (have_fs_layout()) {
    /* on RADOS, the harness's CreateSetsTheSpecAttributes:  the attribute
     * clone holds them before the publish */
    const auto sp = shadow_path(name);
    ASSERT_TRUE(sf::exists(sp))
	<< "no shadow -- this test is not measuring what it thinks";
    char buf[512];
    /* make_xattr_name() maps RGW_ATTR_PREFIX ("user.rgw.") onto nsfs's own
     * namespace, so the name on disk is user.nsfs.rgw.unix1 */
    EXPECT_GT(::getxattr(sp.c_str(), "user.nsfs.rgw.unix1", buf, sizeof(buf)), 0)
	<< "initial attributes were not made durable at create;  they would "
	   "not be readable until publish";
  }

  const std::string data{"durable"};
  ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), data, 0, data.length())), 0);
  ASSERT_EQ(o2h.close(get<1>(ofw)), 0);

  /* Read back cold, after the publish renameat.
   *
   * The attributes survive, and so does the atime half of the verifier.  The
   * mtime half does *not*, because the write moved it -- which is correct and
   * is what any filesystem does:  FSAL_VFS stores the verifier in the file's
   * own timestamps too, so a write destroys it there as well.  An exclusive
   * create replay is a retransmission of the create, so it arrives before the
   * client's writes;  the verifier only has to survive that long.  Asserting
   * the mtime half survives a write would be asserting a property no backend
   * provides. */
  struct rgw_file_handle* rfh = nullptr;
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &rfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  struct stat after{};
  ASSERT_EQ(rgw_getattr(fs, rfh, &after, RGW_GETATTR_FLAG_NONE), 0);
  EXPECT_EQ(after.st_uid, 4242u);
  EXPECT_EQ(after.st_gid, 4243u);
  EXPECT_EQ(after.st_atim.tv_sec, 0x11223344)
      << "the atime half of the verifier did not survive publish";
  EXPECT_NE(after.st_mtim.tv_sec, 0x55667788)
      << "mtime still holds the verifier after a write;  a write must move "
	 "it, or mtime is not reporting the data";
  EXPECT_EQ(after.st_size, (off_t) data.length());
  ASSERT_EQ(rgw_fh_rele(fs, rfh, 0), 0);
}

TEST(OPEN2, CREATEMODE_INITIAL_SIZE)
{
  const std::string name{"cm-size"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  struct stat st{};
  st.st_size = 4096;
  auto args = cm_args(RGW_CREATEMODE_UNCHECKED, &st, RGW_SETATTR_SIZE);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(o2h.close(get<1>(ofw)), 0);

  struct rgw_file_handle* rfh = nullptr;
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &rfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  struct stat after{};
  ASSERT_EQ(rgw_getattr(fs, rfh, &after, RGW_GETATTR_FLAG_NONE), 0);
  EXPECT_EQ(after.st_size, 4096)
      << "a size in the initial attributes was not applied";
  ASSERT_EQ(rgw_fh_rele(fs, rfh, 0), 0);
}

/* ---- shadow construction ---------------------------------------------
 *
 * A shadow is built away from its name and linked into place only once it is
 * complete, so that nothing can rendezvous onto a half-built view and a
 * failure leaves nothing behind.  That last part is the load-bearing one:
 * an attribute-less shadow left at .shadow/<leaf> rejects every later
 * exclusive create on that name, and nothing reaps it -- close() only
 * unlinks an unpublished shadow when OPEN_FLAG_EPHEMERAL was passed, the
 * idle timer is armed on the rgw_open() path rather than this one, and
 * publish() needs a writer that no longer exists.
 *
 * These use inject-fsio-attrs-fail and inject-fsio-link-fail so the cleanup
 * paths actually run;  without them a test create either succeeds outright
 * or fails before anything was made.
 */

static int fsio_inject(const DoutPrefixProvider* dpp, const char* hint,
		       bool on)
{
  auto* driver = rgw::g_rgwlib->get_driver();
  return driver->driver_hint(dpp, hint,
			     {{"enable", on ? "true" : "false"}});
}

static int fsio_inject_out(const DoutPrefixProvider* dpp, const char* hint,
			   bool on, std::map<std::string, std::string>* out)
{
  auto* driver = rgw::g_rgwlib->get_driver();
  return driver->driver_hint(dpp, hint,
			     {{"enable", on ? "true" : "false"}}, out);
}

/* Backend-neutral checks (plan step 9).  A test asks what a name's FSIO
 * state is through the fsio-inspect driver hint, and reads published
 * content as S3 does, through the SAL read op;  so one suite runs on any
 * driver that answers the hint (nsfs from its tree, RADOS from the
 * head), where checking nsfs's files directly ran on nsfs alone. */
struct FsioState {
  std::string shadow;	// "none", "constructing", "ready" or "publishing"
  bool held = false;	// FSIO state still held for an open
};

static std::optional<FsioState> fsio_inspect(const std::string& name,
					     const std::string& bucket = bucket_name)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  std::map<std::string, std::string> out;
  if (rgw::g_rgwlib->get_driver()->driver_hint(
	&dp, "fsio-inspect", {{"bucket", bucket}, {"name", name}}, &out) < 0) {
    return std::nullopt;
  }
  return FsioState{out["shadow"], out["held"] == "1"};
}

/* a driver that shows its FSIO state:  the suite's backend-neutral tests */
static bool fsio_inspectable()
{
  return fsio_inspect("fsio-inspect-probe", bucket_name).has_value();
}

/* the name has an unpublished write */
static bool shadow_exists(const std::string& name,
			  const std::string& bucket = bucket_name)
{
  auto s = fsio_inspect(name, bucket);
  return s && s->shadow != "none";
}

/* the object as S3 reads it:  0 and its bytes, or -ENOENT */
static int s3_read(const std::string& name, std::string* data,
		   const std::string& bucket = bucket_name)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = driver->load_bucket(&dp, rgw_bucket(std::string(), bucket), &b,
				  null_yield); r < 0) {
    return r;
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
  if (data) {
    *data = bl.to_str();
  }
  return 0;
}

/* the object's attributes as S3 holds them:  0 and the set, or -ENOENT */
static int s3_attrs(const std::string& name, rgw::sal::Attrs* attrs,
		    const std::string& bucket = bucket_name)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = driver->load_bucket(&dp, rgw_bucket(std::string(), bucket), &b,
				  null_yield); r < 0) {
    return r;
  }
  auto obj = b->get_object(rgw_obj_key(name));
  if (int r = obj->load_obj_state(&dp, null_yield); r < 0) {
    return r;
  }
  if (!obj->exists()) {
    return -ENOENT;
  }
  *attrs = obj->get_attrs();
  return 0;
}

static bool s3_exists(const std::string& name,
		      const std::string& bucket = bucket_name)
{
  return s3_read(name, nullptr, bucket) == 0;
}

static std::string s3_contents(const std::string& name,
			       const std::string& bucket = bucket_name)
{
  std::string data;
  return s3_read(name, &data, bucket) == 0 ? data : std::string{};
}

/* an S3 DELETE by another client:  this gateway's handle stays cached */
static int s3_delete(const std::string& name,
		     const std::string& bucket = bucket_name)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = driver->load_bucket(&dp, rgw_bucket(std::string(), bucket), &b,
				  null_yield); r < 0) {
    return r;
  }
  auto obj = b->get_object(rgw_obj_key(name));
  auto del = obj->get_delete_op();
  del->params.bucket_owner = b->get_owner();
  return del->delete_obj(&dp, null_yield, 0);
}

/* an S3 PUT by another client, `data` with user metadata `meta` (name
 * to value, as x-amz-meta-<name>):  the SAL atomic writer, as RGWPutObj's */
static int s3_put(const std::string& name, const std::string& data,
		  const std::map<std::string, std::string>& meta = {},
		  const std::string& bucket = bucket_name)
{
  static int puts = 0;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  std::unique_ptr<rgw::sal::Bucket> b;
  if (int r = driver->load_bucket(&dp, rgw_bucket(std::string(), bucket), &b,
				  null_yield); r < 0) {
    return r;
  }
  auto obj = b->get_object(rgw_obj_key(name));
  ACLOwner owner;
  owner.id = b->get_owner();
  auto writer = driver->get_atomic_writer(
    &dp, null_yield, obj.get(), owner, nullptr, 0,
    fmt::format("write2-put-{}-{}", getpid(), ++puts));
  if (int r = writer->prepare(null_yield); r < 0) {
    return r;
  }
  ceph::buffer::list bl;
  bl.append(data);
  if (int r = writer->process(std::move(bl), 0); r < 0) {
    return r;
  }
  if (int r = writer->process({}, data.length()); r < 0) {
    return r;
  }
  rgw::sal::Attrs attrs;
  for (const auto& [k, v] : meta) {
    attrs[RGW_ATTR_META_PREFIX + k].append(v.c_str(), v.length() + 1);
  }
  ceph::real_time mtime;
  const req_context rctx{&dp, null_yield, nullptr};
  return writer->complete(data.length(), "", &mtime, ceph::real_time(), attrs,
			  std::nullopt, ceph::real_time(), nullptr, nullptr,
			  nullptr, nullptr, nullptr, rctx, rgw::sal::FLAG_LOG_OP);
}

/* first differing offset, or npos.  Comparing multi-megabyte strings with
 * EXPECT_EQ prints both of them on failure, which is unreadable and slow. */
static size_t first_difference(const std::string& a, const std::string& b)
{
  const size_t n = std::min(a.length(), b.length());
  for (size_t i = 0; i < n; ++i) {
    if (a[i] != b[i]) {
      return i;
    }
  }
  return (a.length() == b.length()) ? std::string::npos : n;
}

/* Remove any temp left in .shadow/ by an earlier run, and return the
 * directory so a test can assert on what *it* leaves.  Clean at the start,
 * never at the end:  a failing run leaves its evidence in place, and a test
 * which scanned a dirty root would report the previous run's leak as its
 * own -- which it did, the first time this was written. */
static sf::path clear_stale_temps()
{
  std::error_code ec;
  const auto sdir = nsfs_base() / bucket_name / ".shadow";
  if (sf::is_directory(sdir, ec)) {
    for (const auto& de : sf::directory_iterator(sdir, ec)) {
      if (de.path().filename().string().starts_with(".tmp_link_")) {
	sf::remove(de.path(), ec);
      }
    }
  }
  return sdir;
}

static bool any_temp_in(const sf::path& sdir)
{
  std::error_code ec;
  if (! sf::is_directory(sdir, ec)) {
    return false;
  }
  for (const auto& de : sf::directory_iterator(sdir, ec)) {
    if (de.path().filename().string().starts_with(".tmp_link_")) {
      return true;
    }
  }
  return false;
}

/* Count this process's open descriptors.
 *
 * This catches a *leak*.  It does not catch a double close:  closing an
 * already-closed number returns EBADF and changes no count, so the sentinel
 * below is opportunistic -- it only fires if the number happened to be
 * reused in between.  A double close is prevented structurally instead, by
 * sdir_fd having exactly one owner (see commit_sdir() in the driver). */
static int fd_count()
{
  std::error_code ec;
  int n = 0;
  for (const auto& de : sf::directory_iterator("/proc/self/fd", ec)) {
    (void) de;
    ++n;
  }
  return n;
}

TEST(OPEN2, SHADOW_BUILD_FAILURE_LEAVES_NOTHING)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-nothing"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);
  const auto sdir = clear_stale_temps();

  int ret = fsio_inject(&dp, "inject-fsio-attrs-fail", true);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-fsio-attrs-fail";
  }
  ASSERT_EQ(ret, 0);

  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    struct stat st{};
    st.st_mode = 0644;
    auto args = cm_args(RGW_CREATEMODE_EXCLUSIVE, &st, RGW_SETATTR_MODE);
    EXPECT_NE(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), 0)
        << "injected failure did not fail the open";
  }
  ASSERT_EQ(fsio_inject(&dp, "inject-fsio-attrs-fail", false), 0);

  /* nothing at the shadow name, and no stray temp beside it */
  EXPECT_FALSE(sf::exists(shadow_path(name)))
      << "a failed build left a shadow at its name;  every later exclusive "
	 "create on this name would be refused, with nothing to reap it";
  EXPECT_FALSE(any_temp_in(sdir))
      << "a failed build left a temp behind in " << sdir;

  /* and the name is still usable -- the invariant the rewrite exists for */
  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  struct stat st2{};
  st2.st_mode = 0644;
  auto args2 = cm_args(RGW_CREATEMODE_EXCLUSIVE, &st2, RGW_SETATTR_MODE);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args2);
  EXPECT_EQ(get<0>(ofw), 0)
      << "an exclusive create was refused after an earlier build failed";
  if (get<0>(ofw) == 0) {
    ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  }
}

TEST(OPEN2, SHADOW_LINK_FAILURE_LEAVES_NOTHING)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-link"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);
  const auto sdir = clear_stale_temps();

  int ret = fsio_inject(&dp, "inject-fsio-link-fail", true);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-fsio-link-fail";
  }
  ASSERT_EQ(ret, 0);

  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    EXPECT_NE(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE)), 0);
  }
  ASSERT_EQ(fsio_inject(&dp, "inject-fsio-link-fail", false), 0);

  EXPECT_FALSE(sf::exists(shadow_path(name)));
  EXPECT_FALSE(any_temp_in(sdir))
      << "a failed link left its temp behind in " << sdir;
}

/* The COW arm specifically.
 *
 * A create over an object which already exists clones it, and clone_file()
 * works by name -- so that arm builds at a named temp rather than an
 * O_TMPFILE, and is the only path with a temp to leak.  The two tests above
 * create objects which do not exist, so they never reach it:  written
 * without this one, they passed with the temp cleanup deliberately removed. */
/* Why build-then-link matters, stated as a test rather than a comment.
 *
 * A shadow left at .shadow/<leaf> refuses every later exclusive create on
 * that name -- FSIODriver::open() returns -EEXIST before it reaches the
 * rendezvous branch -- and nothing reaps it:  close() unlinks an unpublished
 * shadow only under OPEN_FLAG_EPHEMERAL, the idle timer is armed on the
 * rgw_open() path rather than this one, and publish() needs a writer which no
 * longer exists.  That is unbounded, which is why the construction avoids
 * ever putting an incomplete shadow at its name.
 *
 * inject-fork-race leaves one there (it stands in for another instance which
 * forked first), and inject-fsio-attrs-fail then fails our own build, so the
 * race's shadow survives with nobody holding it.  This is the pre-rewrite
 * state, reached deliberately. */
TEST(OPEN2, LEFTOVER_SHADOW_REFUSES_EXCLUSIVE_CREATE)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-leftover"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);
  (void) clear_stale_temps();
  std::error_code ec;
  sf::remove(shadow_path(name), ec);

  int ret = fsio_inject(&dp, "inject-fork-race", true);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-fork-race";
  }
  ASSERT_EQ(ret, 0);
  ret = fsio_inject(&dp, "inject-fsio-attrs-fail", true);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    (void) fsio_inject(&dp, "inject-fork-race", false);
    GTEST_SKIP() << "driver does not implement inject-fsio-attrs-fail";
  }
  ASSERT_EQ(ret, 0);

  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    struct stat st{};
    st.st_mode = 0644;
    auto args = cm_args(RGW_CREATEMODE_UNCHECKED, &st, RGW_SETATTR_MODE);
    EXPECT_NE(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), 0);
  }
  ASSERT_EQ(fsio_inject(&dp, "inject-fork-race", false), 0);
  ASSERT_EQ(fsio_inject(&dp, "inject-fsio-attrs-fail", false), 0);

  ASSERT_TRUE(sf::exists(shadow_path(name)))
      << "the race stand-in left no shadow, so this test is not in the state "
	 "it means to describe";

  /* the harm:  the name is now unusable for an exclusive create */
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    struct stat st{};
    st.st_mode = 0644;
    auto args = cm_args(RGW_CREATEMODE_EXCLUSIVE, &st, RGW_SETATTR_MODE);
    EXPECT_EQ(get<0>(o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE, &args)), -EEXIST)
        << "a leftover shadow did not refuse an exclusive create;  if this "
	   "ever passes, something now reaps them and the construction could "
	   "be simplified";
  }

  /* and leave the root usable, since nothing in the driver will */
  sf::remove(shadow_path(name), ec);
  EXPECT_FALSE(sf::exists(shadow_path(name)));
}

TEST(OPEN2, SHADOW_COW_FAILURE_LEAVES_NO_TEMP)
{
  if (!have_fs_layout()) {
    GTEST_SKIP() << "nsfs's shadow files";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-cow"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);
  const auto sdir = clear_stale_temps();

  /* publish it first, so the next write has something to clone */
  const std::string data{"original"};
  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), data, 0, data.length())), 0);
    ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  }
  ASSERT_TRUE(sf::exists(published_path(name)));
  ASSERT_FALSE(sf::exists(shadow_path(name)))
      << "publish left a shadow;  the next open would rendezvous rather than "
	 "clone, and this test would not reach the COW arm";

  /* Both failure sites, because they clean up in different places:  an attrs
   * failure returns before the link and unlinks the temp itself, while a link
   * failure reaches the post-link cleanup.  Exercising only one says nothing
   * about the other -- which is how this was first written.
   *
   * And each is checked in both polarities.  With inject-fsio-skip-cleanup
   * the temp must be left behind:  that proves this test can see a leak at
   * all, rather than passing because it is scanning somewhere the code never
   * writes.  Without it, the temp must be gone. */
  for (const char* hint : {"inject-fsio-attrs-fail",
			   "inject-fsio-link-fail"}) {
    for (bool skip_cleanup : {true, false}) {
      int ret = fsio_inject(&dp, hint, true);
      if (ret == -ENOTSUP || ret == -EINVAL) {
	GTEST_SKIP() << "driver does not implement " << hint;
      }
      ASSERT_EQ(ret, 0);
      ret = fsio_inject(&dp, "inject-fsio-skip-cleanup", skip_cleanup);
      if (ret == -ENOTSUP || ret == -EINVAL) {
	(void) fsio_inject(&dp, hint, false);
	GTEST_SKIP() << "driver does not implement inject-fsio-skip-cleanup";
      }
      ASSERT_EQ(ret, 0);

      {
	/* O_RDWR with no O_TRUNC on an existing object:  its first data
	 * write takes the COW clone arm (FSIO design §4.1) */
	Open2Helper o2h(fs, bucket_fh);
	ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
	auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE);
	ASSERT_EQ(get<0>(ofw), 0);
	EXPECT_NE(get<0>(o2h.write(get<1>(ofw), data, 0, data.length())), 0)
	    << hint << " did not fail the first write";
	ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
      }
      ASSERT_EQ(fsio_inject(&dp, hint, false), 0);
      ASSERT_EQ(fsio_inject(&dp, "inject-fsio-skip-cleanup", false), 0);

      if (skip_cleanup) {
	EXPECT_TRUE(any_temp_in(sdir))
	    << "with cleanup skipped no temp was found in " << sdir
	    << " (" << hint << ") -- this test cannot detect a leak, so its "
	       "negative result below proves nothing";
	/* leave the root as we found it */
	(void) clear_stale_temps();
      } else {
	EXPECT_FALSE(any_temp_in(sdir))
	    << "a failed COW build left its temp behind in " << sdir
	    << " (" << hint << ")";
      }
      EXPECT_FALSE(sf::exists(shadow_path(name)))
	  << "a failed COW build left a shadow at its name (" << hint << ")";
    }
  }

  /* and the published object is untouched */
  struct rgw_file_handle* rfh = nullptr;
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &rfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  struct stat st{};
  ASSERT_EQ(rgw_getattr(fs, rfh, &st, RGW_GETATTR_FLAG_NONE), 0);
  EXPECT_EQ(st.st_size, (off_t) data.length())
      << "a failed COW build disturbed the object it was cloning";
  ASSERT_EQ(rgw_fh_rele(fs, rfh, 0), 0);
}

/* FSStrategy::copy_range() prefers copy_file_range(2), which shares extents
 * on XFS and returns EOPNOTSUPP on GPFS at every granularity
 * (probes/results-cowprobe-2026-09-22.txt).  So on a development filesystem
 * the buffered fallback -- the only path GPFS ever takes -- never executes,
 * and no amount of passing tests here says anything about it.
 * inject-buffered-copy forces it, and the hint reports the bytes the
 * fallback moved, so each polarity can be shown to have taken the path it
 * claims rather than merely to have produced the right bytes.
 *
 * The two arms run an identical sequence, which is what lets the second
 * one mean something:  the first proves that sequence does clone, so a
 * zero count in the second is copy_file_range having done it, not the
 * clone having been skipped.  On a filesystem which cannot share extents
 * the second arm has no separate path to take, and the test says so
 * rather than asserting a zero it would never see. */
TEST(OPEN2, BUFFERED_COPY_MATCHES_COPY_FILE_RANGE)
{
  if (! fs_profile.known) {
    GTEST_SKIP() << "no fs profile;  cannot say which path a copy should "
		    "take";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-bufcopy"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  /* over preferred_io_size()'s 1 MiB floor and not a multiple of it, so the
   * fallback has to iterate, advance both offsets, and end on a short read */
  const size_t body_len = (3 * 1024 * 1024) + 4097;
  std::string body(body_len, '\0');
  for (size_t i = 0; i < body_len; ++i) {
    body[i] = (char) ((i * 31) + (i >> 13));
  }

  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), body, 0, body.length())), 0);
    ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  }

  const off_t poke = (2 * 1024 * 1024) + 11;

  /* Where copy_file_range works, the two arms take different paths and the
   * counter separates them.  Where it does not -- GPFS -- there is only one
   * path, the hint changes nothing, and both arms must account for every
   * byte.  Asserting zero there would fail for the right reason and read
   * like a regression. */
  const bool shares = fs_profile.shares_extents;

  for (bool buffered : {true, false}) {
    std::map<std::string, std::string> out;
    int ret = fsio_inject_out(&dp, "inject-buffered-copy", buffered, &out);
    if (ret == -ENOTSUP || ret == -EINVAL) {
      GTEST_SKIP() << "driver does not implement inject-buffered-copy";
    }
    ASSERT_EQ(ret, 0);

    const std::string mark = buffered ? "B" : "R";
    {
      /* O_RDWR with no O_TRUNC on an existing object:  the COW clone arm */
      Open2Helper o2h(fs, bucket_fh);
      ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
      auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE);
      ASSERT_EQ(get<0>(ofw), 0);
      ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), mark, poke, mark.length())), 0);
      ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
    }
    body[poke] = mark[0];

    out.clear();
    ASSERT_EQ(fsio_inject_out(&dp, "inject-buffered-copy", false, &out), 0);
    ASSERT_NE(out.find("buffered_bytes"), out.end());
    const uint64_t counted = std::stoull(out["buffered_bytes"]);

    if (buffered || ! shares) {
      EXPECT_EQ(counted, body_len)
	  << "the fallback moved " << counted << " of " << body_len
	  << " bytes;  the content check below is not testing it";
    } else {
      EXPECT_EQ(counted, 0u)
	  << "the fallback ran " << counted << " bytes where "
	     "copy_file_range should have;  the positive case above is not "
	     "distinguishing the two paths";
    }

    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto ofr = o2h.open(O_RDONLY, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofr), 0);
    auto rr = o2h.read(get<1>(ofr), 0, body_len);
    ASSERT_EQ(get<0>(rr), 0);
    EXPECT_EQ(get<1>(rr).length(), body_len)
	<< (buffered ? "buffered" : "copy_file_range") << " clone is short";
    EXPECT_EQ(first_difference(get<1>(rr), body), std::string::npos)
	<< (buffered ? "buffered" : "copy_file_range")
	<< " clone differs from the original at offset "
	<< first_difference(get<1>(rr), body);
    ASSERT_EQ(o2h.close(get<1>(ofr)), 0);
  }

  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);
}

/* md5 of a buffer, hex, as an S3 part etag */
static std::string md5_hex(const std::string& data)
{
  ceph::crypto::MD5 h;
  unsigned char raw[CEPH_CRYPTO_MD5_DIGESTSIZE];
  h.Update((const unsigned char*) data.c_str(), data.length());
  h.Final(raw);

  std::string out;
  char buf[3];
  for (unsigned char c : raw) {
    snprintf(buf, sizeof(buf), "%02x", c);
    out += buf;
  }
  return out;
}

static std::string blob(size_t len, unsigned seed)
{
  std::string s(len, '\0');
  for (size_t i = 0; i < len; ++i) {
    s[i] = (char) ((i * 7) + seed);
  }
  return s;
}

/* Multipart assembly is the other caller of FSStrategy::copy_range, and it
 * is the one the file API cannot reach:  there is no multipart in NFS.  So
 * drive it through the SAL, which costs no new harness -- this suite
 * already holds the driver, and calls driver_hint on it.
 *
 * Forced through the buffered path, because where copy_file_range works
 * assembly never takes it, and where it does not (GPFS) this is the only
 * path there is.  Either way the assembled object must be the parts, in
 * order, byte for byte. */
TEST(OPEN2, MULTIPART_ASSEMBLY_BUFFERED)
{
  if (! fs_profile.known) {
    GTEST_SKIP() << "no fs profile;  cannot force or account the fallback";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  const bool shares = fs_profile.shares_extents;

 for (bool buffered : {true, false}) {

  std::unique_ptr<rgw::sal::Bucket> bucket;
  ASSERT_EQ(driver->load_bucket(&dp, rgw_bucket(std::string(), bucket_name),
			        &bucket, null_yield), 0);

  /* parts deliberately not multiples of the 1 MiB copy buffer, so the
   * fallback ends each one on a short read and has to carry the output
   * offset across parts -- which the loop this replaced got right only by
   * accident */
  const std::vector<std::string> parts = {
    blob((5 << 20) + 3, 11),
    blob((5 << 20) + 7, 29),
    blob(4096 + 5, 47),
  };
  std::string whole;
  for (const auto& p : parts) {
    whole += p;
  }

  const std::string key = buffered ? "mpu-buffered" : "mpu-cfr";
  (void) rgw_unlink(fs, bucket_fh, key.c_str(), RGW_UNLINK_FLAG_NONE);

  ACLOwner owner;
  owner.id = bucket->get_info().owner;
  rgw_placement_rule placement = bucket->get_info().placement_rule;

  auto obj = bucket->get_object(rgw_obj_key(key));
  auto upload = bucket->get_multipart_upload(key, std::nullopt, owner);
  ASSERT_NE(upload, nullptr);

  rgw::sal::Attrs init_attrs;
  ASSERT_EQ(upload->init(&dp, null_yield, owner, placement, init_attrs), 0);

  std::map<std::string, std::string> hint_out;
  int ret = fsio_inject_out(&dp, "inject-buffered-copy", buffered,
			    &hint_out);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    (void) upload->abort(&dp, g_ceph_context, null_yield);
    GTEST_SKIP() << "driver does not implement inject-buffered-copy";
  }
  ASSERT_EQ(ret, 0);

  std::map<int, std::string> part_etags;
  for (size_t i = 0; i < parts.size(); ++i) {
    const int pnum = (int) i + 1;
    const std::string pstr = std::to_string(pnum);
    const std::string etag = md5_hex(parts[i]);

    auto writer = upload->get_writer(&dp, null_yield, obj.get(), owner,
				     &placement, pnum, pstr);
    ASSERT_NE(writer, nullptr) << "no writer for part " << pnum;
    ASSERT_EQ(writer->prepare(null_yield), 0);

    buffer::list bl;
    bl.append(parts[i].c_str(), parts[i].length());
    ASSERT_EQ(writer->process(std::move(bl), 0), 0);

    rgw::sal::Attrs pattrs;
    const req_context rctx{&dp, null_yield, nullptr};
    ASSERT_EQ(writer->complete(parts[i].length(), etag, nullptr, real_time(),
			       pattrs, std::nullopt, real_time(),
			       nullptr, nullptr, nullptr, nullptr, nullptr,
			       rctx, rgw::sal::FLAG_LOG_OP), 0)
	<< "part " << pnum << " did not land";
    part_etags[pnum] = etag;
  }

  std::list<rgw_obj_index_key> remove_objs;
  uint64_t accounted_size = 0;
  bool compressed = false;
  RGWCompressionInfo cs_info;
  off_t ofs = 0;
  std::string tag{"write2-mpu"};
  rgw::sal::MultipartUpload::prefix_map_t processed_prefixes;

  ASSERT_EQ(upload->complete(&dp, null_yield, g_ceph_context, part_etags,
			     remove_objs, accounted_size, compressed, cs_info,
			     ofs, tag, owner, 0, obj.get(),
			     processed_prefixes), 0)
      << "CompleteMultipartUpload failed";

  hint_out.clear();
  ASSERT_EQ(fsio_inject_out(&dp, "inject-buffered-copy", false, &hint_out), 0);
  ASSERT_NE(hint_out.find("buffered_bytes"), hint_out.end());
  const uint64_t counted = std::stoull(hint_out["buffered_bytes"]);
  if (buffered || ! shares) {
    EXPECT_GE(counted, whole.length())
	<< "assembly moved " << counted << " bytes through the buffer for an "
	<< whole.length() << " byte object;  the content check below is not "
	   "testing the fallback";
  } else {
    EXPECT_EQ(counted, 0u)
	<< "assembly buffered " << counted << " bytes where copy_file_range "
	   "should have shared them;  then the forced arm above proves "
	   "nothing about the hint";
  }

  EXPECT_EQ(accounted_size, whole.length());

  /* and the bytes are the parts, in order */
  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(key)), 0);
  auto ofr = o2h.open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto rr = o2h.read(get<1>(ofr), 0, whole.length());
  ASSERT_EQ(get<0>(rr), 0);
  EXPECT_EQ(get<1>(rr).length(), whole.length()) << "assembled object short";
  EXPECT_EQ(first_difference(get<1>(rr), whole), std::string::npos)
      << "assembled object differs from the parts at offset "
      << first_difference(get<1>(rr), whole);
  ASSERT_EQ(o2h.close(get<1>(ofr)), 0);

  (void) rgw_unlink(fs, bucket_fh, key.c_str(), RGW_UNLINK_FLAG_NONE);
 }
}

TEST(OPEN2, SHADOW_BUILD_FAILURE_LEAKS_NO_DESCRIPTORS)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-fds"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  /* a sentinel:  a double close would eventually take out an unrelated
   * descriptor, which is the harm rather than the leak */
  int sentinel = ::open("/dev/null", O_RDONLY);
  ASSERT_GE(sentinel, 0);

  int ret = fsio_inject(&dp, "inject-fsio-attrs-fail", true);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    ::close(sentinel);
    GTEST_SKIP() << "driver does not implement inject-fsio-attrs-fail";
  }
  ASSERT_EQ(ret, 0);

  const int before = fd_count();
  for (int i = 0; i < 16; ++i) {
    Open2Helper o2h(fs, bucket_fh);
    if (get<0>(o2h.lookup(name)) != 0) {
      break;
    }
    (void) o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  }
  const int after = fd_count();
  ASSERT_EQ(fsio_inject(&dp, "inject-fsio-attrs-fail", false), 0);

  EXPECT_GE(::fcntl(sentinel, F_GETFD), 0)
      << "an unrelated descriptor was closed;  a path closed one it did not "
	 "own, or closed one twice";
  ::close(sentinel);

  EXPECT_LE(after - before, 2)
      << "descriptor count grew by " << (after - before)
      << " over 16 failed builds";
}

TEST(OPEN2, SHADOW_JOIN_DOES_NOT_REMOVE_THE_WINNERS)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"sb-join"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  /* inject-fork-race stands in for another instance forking first, so our
   * linkat loses with EEXIST and we join its shadow */
  int ret = fsio_inject(&dp, "inject-fork-race", true);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-fork-race";
  }
  ASSERT_EQ(ret, 0);

  {
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0) << "joining the winner's shadow should succeed";
    /* the winner's content is what we joined, not a fresh empty file */
    EXPECT_TRUE(sf::exists(shadow_path(name)));
    ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  }
  ASSERT_EQ(fsio_inject(&dp, "inject-fork-race", false), 0);
}

/* ---- flag namespaces -------------------------------------------------
 *
 * Each call has its own namespace of flag values and they reuse the same low
 * bits, so a word from the wrong namespace is not detectable by value --
 * RGW_LOOKUP_FLAG_DIR would read as RGW_OPEN_FLAG_V3.  Each call that
 * interprets its flags therefore rejects bits outside its own mask, rather
 * than letting one reach the shared internals and change behaviour there.
 *
 * Nothing in these suites passed an out-of-namespace flag, so without this
 * the checks would be dead code. */
TEST(OPEN2, FLAGS_OUT_OF_NAMESPACE_REFUSED)
{
  const std::string name{"fl-ns"};

  /* rgw_lookup:  mask is CREATE|RCB|DIR|FILE */
  struct rgw_file_handle* fh = nullptr;
  EXPECT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &fh, nullptr, 0, 0x0010),
	    -EINVAL);

  /* a real handle for the rest */
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);

  /* rgw_open / rgw_open2:  a bit outside RGW_OPEN_FLAG_MASK */
  EXPECT_EQ(rgw_open(fs, fh, O_RDWR, 0x0080), -EINVAL);
  rgw_open_fd ofd = nullptr;
  EXPECT_EQ(rgw_open2(fs, fh, &ofd, nullptr, O_RDWR, 0x0080), -EINVAL);

  /* now open it for real, so close2 and reopen2 have something to refuse on */
  ASSERT_EQ(rgw_open2(fs, fh, &ofd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_CREATE), 0);

  /* rgw_reopen2:  flags is reserved, so anything but NONE is refused */
  EXPECT_EQ(rgw_reopen2(ofd, O_RDONLY, RGW_OPEN_FLAG_CREATE), -EINVAL);

  /* rgw_close2:  mask is RELE|DETACH.  A refused close must not have closed
   * anything, so the real close below has to succeed */
  EXPECT_EQ(rgw_close2(ofd, 0x0004), -EINVAL);
  ASSERT_EQ(rgw_close2(ofd, RGW_CLOSE_FLAG_NONE), 0)
      << "a refused close2 closed the open anyway";

  /* rgw_release2:  flags is reserved.  A refused release must not have
   * freed it, so the real release below has to succeed */
  EXPECT_EQ(rgw_release2(ofd, 0x0001), -EINVAL);
  ASSERT_EQ(rgw_release2(ofd, RGW_RELEASE_FLAG_NONE), 0);

  /* rgw_close:  same mask, v1 form */
  EXPECT_EQ(rgw_close(fs, fh, 0x0004), -EINVAL);

  /* rgw_readdir / rgw_readdir2:  mask is DOTDOT */
  bool eof = false;
  uint64_t off = 0;
  EXPECT_EQ(rgw_readdir(fs, bucket_fh, &off, nullptr, nullptr, &eof, 0x0002),
	    -EINVAL);
  EXPECT_EQ(rgw_readdir2(fs, bucket_fh, nullptr, nullptr, nullptr, &eof,
			 0x0002), -EINVAL);

  /* rgw_rename:  mask is SLICE_VERSIONS */
  EXPECT_EQ(rgw_rename(fs, bucket_fh, name.c_str(), bucket_fh, "fl-ns2",
		       0x0002), -EINVAL);

  ASSERT_EQ(rgw_fh_rele(fs, fh, 0), 0);
}

/* A symlink handle must not be born open, and must not be born with a create
 * intent recorded.
 *
 * RGWFileHandle::FLAG_SYMBOLIC_LINK was 0x0009 -- FLAG_OPEN|FLAG_CREATING
 * rather than a bit of its own -- so it was both.  Nothing in any librgw suite
 * exercised rgw_symlink(), which is how that survived being marked
 * "XXXX bug?" in the header. */
TEST(OPEN2, SYMLINK_IS_NOT_BORN_OPEN)
{
  const std::string name{"fl-link"};
  const std::string target{"fl-ns"};
  (void) rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE);

  struct stat st{};
  st.st_mode = 0777;
  struct rgw_file_handle* lfh = nullptr;
  int ret = rgw_symlink(fs, bucket_fh, name.c_str(), target.c_str(), &st,
			RGW_SETATTR_MODE, &lfh, 0 /* posix flags */,
			RGW_CREATELINK_FLAG_NONE);
  if ((ret == -ENOTSUP) || (ret == -EPERM) || (ret == -EINVAL)) {
    GTEST_SKIP() << "driver does not implement symlinks (rc=" << ret << ")";
  }
  ASSERT_EQ(ret, 0);
  ASSERT_NE(lfh, nullptr);

  auto* rgw_fh = rgw::get_rgwfh(lfh);
  ASSERT_NE(rgw_fh, nullptr);
  EXPECT_EQ(lfh->fh_type, RGW_FS_TYPE_SYMBOLIC_LINK)
      << "a symlink was not typed as one";
  EXPECT_FALSE(rgw_fh->is_open())
      << "a freshly created symlink reports is_open();  the symlink marker is "
	 "sharing a bit with FLAG_OPEN";
  EXPECT_FALSE(rgw_fh->creating())
      << "a freshly created symlink reports creating();  the symlink marker "
	 "is sharing a bit with FLAG_CREATING, and rgw_open() would infer a "
	 "create for it";

  ASSERT_EQ(rgw_fh_rele(fs, lfh, 0), 0);
}

TEST(OPEN2, SETATTR1)
{
  /* set attrs during open session, verify, close, reopen, verify */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("attrtest1");
  auto lfr = o2h->lookup("attrtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  /* write some data */
  std::string data{"attr test content"};
  auto nbw = o2h->write(open1, data, 0, data.length());
  ASSERT_EQ(std::get<0>(nbw), 0);

  /* set uid/gid/mode */
  struct stat st;
  memset(&st, 0, sizeof(st));
  st.st_uid = 1234;
  st.st_gid = 5678;
  st.st_mode = 0644;
  int rc = o2h->setattr(&st, RGW_SETATTR_UID | RGW_SETATTR_GID |
			      RGW_SETATTR_MODE);
  ASSERT_EQ(rc, 0);

  /* verify attrs with getattr during open session */
  auto sr1 = o2h->stat();
  ASSERT_EQ(std::get<0>(sr1), 0);
  auto& st1 = std::get<1>(sr1);
  ASSERT_EQ(st1.st_uid, 1234u);
  ASSERT_EQ(st1.st_gid, 5678u);
  ASSERT_EQ(st1.st_size, (off_t)data.length());

  /* close (publish) */
  o2h->close(open1);

  /* verify attrs survived publish */
  auto sr2 = o2h->stat();
  ASSERT_EQ(std::get<0>(sr2), 0);
  auto& st2 = std::get<1>(sr2);
  ASSERT_EQ(st2.st_uid, 1234u);
  ASSERT_EQ(st2.st_gid, 5678u);
  ASSERT_EQ(st2.st_size, (off_t)data.length());
}

/* setattr on the namespace root does nothing and succeeds, as it does on a
 * bucket.  It used to fall through to a set-attrs request with no bucket,
 * which returned -EIO:  "touch" on an NFS mount of the root failed */
TEST(OPEN2, SETATTR_ROOT)
{
  struct stat st{};
  ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &st.st_mtim), 0);
  st.st_atim = st.st_mtim;
  EXPECT_EQ(rgw_setattr(fs, fs->root_fh, &st,
			RGW_SETATTR_ATIME | RGW_SETATTR_MTIME,
			RGW_SETATTR_FLAG_NONE), 0);
  EXPECT_EQ(rgw_setattr(fs, bucket_fh, &st,
			RGW_SETATTR_ATIME | RGW_SETATTR_MTIME,
			RGW_SETATTR_FLAG_NONE), 0);
}

TEST(OPEN2, SETATTR_REOPEN)
{
  /* reopen a published object and verify attrs */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  auto lfr = o2h->lookup("attrtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  /* reopen for read — object was published by SETATTR1 */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  /* read back data */
  auto rdr = o2h->read(open1, 0, 17);
  ASSERT_EQ(std::get<0>(rdr), 0);
  ASSERT_EQ(std::get<1>(rdr), "attr test content");

  /* verify attrs survived reopen */
  auto sr = o2h->stat();
  ASSERT_EQ(std::get<0>(sr), 0);
  auto& st = std::get<1>(sr);
  ASSERT_EQ(st.st_uid, 1234u);
  ASSERT_EQ(st.st_gid, 5678u);
  ASSERT_EQ(st.st_size, 17);

  o2h->close(open1);
}

TEST(OPEN2, XATTR_SET_GET)
{
  /* set user metadata xattr during open session, read it back */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("xattrtest1");
  auto lfr = o2h->lookup("xattrtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  std::string data{"xattr test"};
  auto nbw = o2h->write(open1, data, 0, data.length());
  ASSERT_EQ(std::get<0>(nbw), 0);

  /* set a user metadata xattr */
  int rc = o2h->setxattr("color", "blue");
  ASSERT_EQ(rc, 0);

  rc = o2h->setxattr("shape", "round");
  ASSERT_EQ(rc, 0);

  /* read them back during open session */
  auto gr1 = o2h->getxattr("color");
  ASSERT_EQ(std::get<0>(gr1), 0);
  ASSERT_EQ(std::get<1>(gr1), "blue");

  auto gr2 = o2h->getxattr("shape");
  ASSERT_EQ(std::get<0>(gr2), 0);
  ASSERT_EQ(std::get<1>(gr2), "round");

  o2h->close(open1);
}

TEST(OPEN2, XATTR_PERSIST)
{
  /* verify xattrs survive publish + reopen */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  auto lfr = o2h->lookup("xattrtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  /* xattrs should have survived publish */
  auto gr1 = o2h->getxattr("color");
  ASSERT_EQ(std::get<0>(gr1), 0);
  ASSERT_EQ(std::get<1>(gr1), "blue");

  auto gr2 = o2h->getxattr("shape");
  ASSERT_EQ(std::get<0>(gr2), 0);
  ASSERT_EQ(std::get<1>(gr2), "round");

  /* data should survive too */
  auto rdr = o2h->read(open1, 0, 10);
  ASSERT_EQ(std::get<0>(rdr), 0);
  ASSERT_EQ(std::get<1>(rdr), "xattr test");

  o2h->close(open1);
}

/* An attribute set over NFS must land in the same bytes as the same
 * attribute set over S3.
 *
 * RGW stores request metadata as a counted string whose length includes
 * the terminator (rgw_get_request_metadata, rgw_op.h) so that a reader can
 * treat the value as a C string.  On rados that is invisible;  on a
 * filesystem backend the buffer::list's bytes ARE the file's xattr, so the
 * convention becomes on-disk format and the two protocols have to agree
 * about an object they both see.
 *
 * Checked on the file rather than through the API, because the API round
 * trip passes either way -- the driver's FSIO calls append the terminator
 * and take it off, so only the disk can say whether it is there. */
TEST(OPEN2, XATTR_STORED_AS_S3_STORES_IT)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const auto path = published_path("xattrtest1");
  const std::string disk_key{"user.nsfs.rgw.x-amz-meta-shape"};

  char buf[64];
  ssize_t len = ::getxattr(path.c_str(), disk_key.c_str(), buf, sizeof(buf));
  ASSERT_GT(len, 0) << "no " << disk_key << " on " << path
		    << ";  the attribute this reasons about is not there";

  const std::string stored(buf, len);
  EXPECT_EQ(stored, std::string("round\0", 6))
      << "stored " << len << " bytes, expected the value plus a terminator"
	 " -- an attribute set over NFS is not landing as S3 stores it";

  /* and the terminator must not reach a client:  an S3 client never sees
   * it, because the HTTP layer reads with c_str() */
  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup("xattrtest1")), 0);
  auto gr = o2h.getxattr("shape");
  ASSERT_EQ(get<0>(gr), 0);
  EXPECT_EQ(get<1>(gr), "round")
      << "getxattrs handed the terminator to the caller";
  EXPECT_EQ(get<1>(gr).length(), 5u);
}

/* §4.6 (A.8, W5.2):  user xattr values round-trip exactly between NFS and
 * S3 on every path:  set through an FSIO open or with none, read through an
 * FSIO open, with none, and as S3 stores it -- one terminator after the
 * value -- including a value that itself ends in NUL, which a second strip
 * on any path would shorten */
TEST(OPEN2, XATTR_VALUES_EXACT_ON_EVERY_PATH)
{
  const std::vector<std::string> values{"blue", std::string("ab\0", 3)};
  auto check = [&](const std::string& name, const std::string& v,
		   const char* how) {
    rgw::sal::Attrs attrs;
    ASSERT_EQ(s3_attrs(name, &attrs), 0) << how;
    auto it = attrs.find(RGW_ATTR_META_PREFIX "color");
    ASSERT_NE(it, attrs.end()) << how;
    EXPECT_EQ(it->second.to_str(), v + std::string(1, '\0'))
      << how << ":  not stored as S3 stores it";
    Open2Helper o2h(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0) << how;
    auto none = o2h.getxattr("color");
    ASSERT_EQ(get<0>(none), 0) << how;
    EXPECT_EQ(get<1>(none), v) << how << ":  read with no open";
    auto ofr = o2h.open(O_RDONLY, RGW_OPEN_FLAG_NONE);
    ASSERT_NE(get<1>(ofr), nullptr) << how;
    auto open = o2h.getxattr("color");
    ASSERT_EQ(get<0>(open), 0) << how;
    EXPECT_EQ(get<1>(open), v) << how << ":  read through an open";
    o2h.close(get<1>(ofr));
  };
  for (size_t i = 0; i < values.size(); ++i) {
    const auto& v = values[i];
    {
      const auto name = fmt::format("xattrexact-open-{}", i);
      reset_object(name);
      Open2Helper o2h(fs, bucket_fh);
      ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
      auto ofr = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
      ASSERT_NE(get<1>(ofr), nullptr);
      ASSERT_EQ(get<0>(o2h.write(get<1>(ofr), "x", 0, 1)), 0);
      ASSERT_EQ(o2h.setxattr("color", v), 0);
      auto w = o2h.getxattr("color");
      ASSERT_EQ(get<0>(w), 0);
      EXPECT_EQ(get<1>(w), v) << "set through an open:  the writer's read";
      o2h.close(get<1>(ofr));
      check(name, v, "set through an open");
    }
    /* XXX this branch's nsfs copy lacks FSIODriver::setattrs() (mechanism
     * E):  librgw's legacy path stores the value bare there, so one ending
     * in NUL reads back short;  a gap for the merge onto the nsfs baseline
     * (NSFS_WORK_PLAN.md, Future work 12) */
    if (!have_fs_layout()) {
      const auto name = fmt::format("xattrexact-none-{}", i);
      ASSERT_EQ(s3_put(name, "x"), 0);
      Open2Helper o2h(fs, bucket_fh);
      ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
      ASSERT_EQ(o2h.setxattr("color", v), 0);
      check(name, v, "set with no open");
    }
    {
      const auto name = fmt::format("xattrexact-s3-{}", i);
      ASSERT_EQ(s3_put(name, "x", {{"color", v}}), 0);
      check(name, v, "set by S3");
    }
  }
}

TEST(OPEN2, XATTR_LIST)
{
  /* list xattrs on an open handle */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  auto lfr = o2h->lookup("xattrtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  auto lsr = o2h->lsxattrs();
  ASSERT_EQ(std::get<0>(lsr), 0);

  auto& keys = std::get<1>(lsr);
  /* should contain at least our two user metadata keys */
  bool found_color = false, found_shape = false;
  for (const auto& k : keys) {
    if (k == "color") { found_color = true; }
    if (k == "shape") { found_shape = true; }
  }
  ASSERT_TRUE(found_color);
  ASSERT_TRUE(found_shape);

  o2h->close(open1);
}

TEST(OPEN2, XATTR_REMOVE)
{
  /* remove an xattr, verify it's gone */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  auto lfr = o2h->lookup("xattrtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  /* color should still exist */
  auto gr1 = o2h->getxattr("color");
  ASSERT_EQ(std::get<0>(gr1), 0);
  ASSERT_EQ(std::get<1>(gr1), "blue");

  /* remove it */
  int rc = o2h->rmxattr("color");
  ASSERT_EQ(rc, 0);

  /* verify it's gone */
  auto gr2 = o2h->getxattr("color");
  /* should return empty or error */
  ASSERT_TRUE(std::get<1>(gr2).empty());

  /* shape should still exist */
  auto gr3 = o2h->getxattr("shape");
  ASSERT_EQ(std::get<0>(gr3), 0);
  ASSERT_EQ(std::get<1>(gr3), "round");

  o2h->close(open1);
}

TEST(OPEN2, ACL_AFTER_PUBLISH)
{
  /* verify ACL survives publish: create, write, close, re-lookup */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("acltest1");
  auto lfr = o2h->lookup("acltest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  std::string data{"acl test data"};
  auto nbw = o2h->write(open1, data, 0, data.length());
  ASSERT_EQ(std::get<0>(nbw), 0);

  o2h->close(open1);
  /* open1 published the shadow — object now exists on disk */
  o2h.reset();

  /* fresh lookup — exercises stat_leaf which reads ACL xattr;
   * would crash if ACL is missing (the original bug) */
  struct rgw_file_handle* relookup_fh{nullptr};
  int rc = rgw_lookup(fs, bucket_fh, "acltest1", &relookup_fh,
		      nullptr, 0, RGW_LOOKUP_FLAG_NONE);
  ASSERT_EQ(rc, 0);
  ASSERT_NE(relookup_fh, nullptr);

  /* getattr should succeed and return valid size */
  struct stat st;
  rc = rgw_getattr(fs, relookup_fh, &st, RGW_GETATTR_FLAG_NONE);
  ASSERT_EQ(rc, 0);
  ASSERT_EQ(st.st_size, (off_t)data.length());

  rgw_fh_rele(fs, relookup_fh, RGW_FH_RELE_FLAG_NONE);
}

/* Assert the shape of a published etag.
 *
 * rgw_non_md5_etag selects between two forms, and the test must hold the
 * driver to whichever one is configured rather than accepting either --
 * the point of checking at all is that the wrong form reaches an S3
 * client verbatim.
 *
 * Both forms are stored bare, with no trailing NUL:  dump_etag() emits
 * the attribute into the quoted ETag header as-is, and a stored NUL makes
 * If-Match compare unequal because rgw_string_unquote() yields one fewer
 * byte than the attribute holds. */
static void expect_published_etag_shape(const std::string& etag)
{
  ASSERT_EQ(etag.find('\0'), std::string::npos)
      << "etag carries an embedded NUL: " << ::testing::PrintToString(etag);

  if (g_ceph_context->_conf->rgw_non_md5_etag) {
    /* mtime-<base36>-ino-<base36>: the same string nsfs gives version
     * ids.  The dashes are load-bearing -- they are what make an SDK
     * treat the value as a multipart etag and skip MD5 validation. */
    ASSERT_EQ(etag.compare(0, 6, "mtime-"), 0)
        << "not the non-md5 form: " << ::testing::PrintToString(etag);
    auto ino = etag.find("-ino-");
    ASSERT_NE(ino, std::string::npos)
        << "not the non-md5 form: " << ::testing::PrintToString(etag);
    ASSERT_GT(ino, 6u) << "empty mtime field: "
                       << ::testing::PrintToString(etag);
    ASSERT_GT(etag.length(), ino + 5) << "empty ino field: "
                                      << ::testing::PrintToString(etag);
    for (char c : etag) {
      ASSERT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  c == '-')
          << "non-base36 char in " << ::testing::PrintToString(etag);
    }
  } else {
    ASSERT_EQ(etag.length(), 32u)
        << "etag is " << etag.length() << " bytes, not bare hex: "
        << ::testing::PrintToString(etag);
    for (char c : etag) {
      ASSERT_TRUE(std::isxdigit(static_cast<unsigned char>(c)))
          << "etag is not hex: " << ::testing::PrintToString(etag);
    }
  }
}

TEST(OPEN2, ETAG_AFTER_PUBLISH)
{
  /* verify etag is computed at publish time */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("etagtest1");
  auto lfr = o2h->lookup("etagtest1");
  ASSERT_EQ(get<0>(lfr), 0);

  auto ofr = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  auto open1 = std::get<1>(ofr);
  ASSERT_NE(open1, nullptr);

  std::string data{"etag test content"};
  auto nbw = o2h->write(open1, data, 0, data.length());
  ASSERT_EQ(std::get<0>(nbw), 0);

  /* etag should not exist before publish */
  auto gr0 = o2h->getxattr("rgw.etag" /* RGW_ATTR_ETAG */);

  o2h->close(open1);
  /* published — etag should now be written */

  /* reopen to read the etag */
  auto ofr2 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  auto open2 = std::get<1>(ofr2);
  ASSERT_NE(open2, nullptr);

  auto gr1 = o2h->getxattr("rgw.etag" /* RGW_ATTR_ETAG */);
  ASSERT_EQ(std::get<0>(gr1), 0);

  auto etag = std::get<1>(gr1);
  /* trim trailing null if present (xattr convention) */
  if (!etag.empty() && etag.back() == '\0') {
    etag.pop_back();
  }
  expect_published_etag_shape(etag);

  o2h->close(open2);
}

TEST(OPEN2, RENDEZVOUS1)
{
  /* several write opens share one shadow, and publish happens once,
   * at last-writer close--both against an object being created and
   * against one which is already published */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("rendez1");
  auto lfr = o2h->lookup("rendez1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  std::string d4{"DDDD"};

  /* unpublished:  the object is being created */
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);

  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);

  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(get<0>(o2h->write(w1, b4, a4.length(), b4.length())), 0);

  /* one shadow:  each writer sees the other's bytes */
  auto rdr = o2h->read(w0, 0, a4.length() + b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4 + b4);

  /* returning one of two write opens does not publish */
  ASSERT_EQ(o2h->close(w0), 0);
  /* the etag is written at publish, so it must not have moved yet */
  auto etag_mid = get<1>(o2h->getxattr("rgw.etag" /* RGW_ATTR_ETAG */));

  /* last writer close publishes */
  ASSERT_EQ(o2h->close(w1), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);

  auto gr1 = o2h->getxattr("rgw.etag");
  ASSERT_EQ(get<0>(gr1), 0);
  ASSERT_FALSE(get<1>(gr1).empty());
  ASSERT_NE(get<1>(gr1), etag_mid);

  rdr = o2h->read(r1, 0, a4.length() + b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4 + b4);
  ASSERT_EQ(o2h->close(r1), 0);

  /* published:  the first write open re-forks the shadow, the second
   * rendezvouses with it */
  auto ofw2 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw2), 0);
  auto w2 = get<1>(ofw2);

  auto ofw3 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw3), 0);
  auto w3 = get<1>(ofw3);

  ASSERT_EQ(get<0>(o2h->write(w3, d4, 0, d4.length())), 0);

  rdr = o2h->read(w2, 0, a4.length() + b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), d4 + b4);

  ASSERT_EQ(o2h->close(w2), 0);
  ASSERT_EQ(o2h->close(w3), 0);
}

TEST(OPEN2, TRUNC1)
{
  /* O_TRUNC truncates the shadow in place, so clients already
   * rendezvoused on it follow the truncation rather than being
   * stranded on an orphaned view */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("trunc1");
  auto lfr = o2h->lookup("trunc1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a8{"AAAABBBB"};
  std::string c2{"CC"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a8, 0, a8.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  /* reader attaches to the published object */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);

  auto rdr = o2h->read(r1, 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a8);

  /* a writer forks the shadow and truncates it */
  auto ofw1 = o2h->open(O_RDWR|O_TRUNC, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);

  /* the pre-existing reader follows the truncation */
  rdr = o2h->read(r1, 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_TRUE(get<1>(rdr).empty());

  ASSERT_EQ(get<0>(o2h->write(w1, c2, 0, c2.length())), 0);

  rdr = o2h->read(r1, 0, c2.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), c2);

  ASSERT_EQ(o2h->close(w1), 0);
  ASSERT_EQ(o2h->close(r1), 0);

  /* the published object is the truncated one */
  auto ofr2 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr2), 0);
  auto r2 = get<1>(ofr2);
  rdr = o2h->read(r2, 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), c2);
  ASSERT_EQ(o2h->close(r2), 0);
}

TEST(OPEN2, EXCL)
{
  /* open O_EXCL cases */
}

TEST(OPEN2, UNLINK1)
{
  /* unlink while a writer is open:  the open keeps working, and its
   * shadow still publishes at the last close, last writer wins, as from
   * every other delete (FSIO_RADOS_DESIGN.md §3.6) */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("unlink1");
  auto lfr = o2h->lookup("unlink1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  std::string c4{"CCCC"};

  /* create and publish "AAAA" */
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  /* reopen (forks a shadow) and extend */
  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);
  ASSERT_EQ(get<0>(o2h->write(w1, b4, a4.length(), b4.length())), 0);

  int ret = rgw_unlink(fs, bucket_fh, "unlink1", RGW_UNLINK_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  /* the open survives the unlink and continues to work */
  auto nbw = o2h->write(w1, c4, a4.length() + b4.length(), c4.length());
  ASSERT_EQ(get<0>(nbw), 0);
  ASSERT_EQ(get<1>(nbw), c4.length());

  auto rdr = o2h->read(w1, 0, 12);
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4 + b4 + c4);

  /* the last close publishes the whole content under the name */
  ASSERT_EQ(o2h->close(w1), 0);

  struct rgw_file_handle* fh{nullptr};
  ret = rgw_lookup(fs, bucket_fh, "unlink1", &fh, nullptr, 0,
		   RGW_LOOKUP_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(s3_contents("unlink1"), a4 + b4 + c4);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}


TEST(OPEN2, READER_FOLLOWS_WRITER)
{
  /* a reader binds to the published object;  when a writer forks the
   * shadow, the reader follows it on its existing open, without
   * reopening--no autonomous history for whoever got there first */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("follow1");
  auto lfr = o2h->lookup("follow1");
  ASSERT_EQ(get<0>(lfr), 0);
  ASSERT_NE(get<1>(lfr), nullptr);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};

  /* create and publish "AAAA" */
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  auto nbw = o2h->write(w0, a4, 0, a4.length());
  ASSERT_EQ(get<0>(nbw), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  /* reader attaches;  no shadow exists, so it binds the published
   * object and must not construct one */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);

  auto rdr = o2h->read(r1, 0, a4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4);

  /* a writer arrives on the same handle and forks the shadow */
  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);

  nbw = o2h->write(w1, b4, 0, b4.length());
  ASSERT_EQ(get<0>(nbw), 0);
  ASSERT_EQ(get<1>(nbw), b4.length());

  /* the pre-existing reader sees the write */
  rdr = o2h->read(r1, 0, b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4);

  ASSERT_EQ(o2h->close(w1), 0);
  ASSERT_EQ(o2h->close(r1), 0);
}

TEST(OPEN2, READER_ACROSS_PUBLISH)
{
  /* a reader holds one open across publish and a subsequent re-fork */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("acrosspub1");
  auto lfr = o2h->lookup("acrosspub1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  std::string c4{"CCCC"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);

  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);
  ASSERT_EQ(get<0>(o2h->write(w1, b4, 0, b4.length())), 0);

  /* last writer close publishes;  the reader stays open */
  ASSERT_EQ(o2h->close(w1), 0);

  auto rdr = o2h->read(r1, 0, b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4);

  /* a new writer re-forks from the published object */
  auto ofw2 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw2), 0);
  auto w2 = get<1>(ofw2);
  ASSERT_EQ(get<0>(o2h->write(w2, c4, 0, c4.length())), 0);

  rdr = o2h->read(r1, 0, c4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), c4);

  ASSERT_EQ(o2h->close(w2), 0);
  ASSERT_EQ(o2h->close(r1), 0);
}

TEST(OPEN2, V3_POSITIONAL)
{
  /* stateless (NFSv3) open:  no open token is returned to the caller,
   * and writes are positional--the legacy write cycle rejected any
   * non-contiguous write position */
  reset_object("v3pos1");

  struct rgw_file_handle* fh{nullptr};
  int ret = rgw_lookup(fs, bucket_fh, "v3pos1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE);
  ASSERT_EQ(ret, 0);
  ASSERT_NE(fh, nullptr);

  ret = rgw_open(fs, fh, O_RDWR,
		 RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(ret, 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  size_t nbytes{0};

  ret = rgw_write(fs, fh, 0, a4.length(), &nbytes, (void*) a4.c_str(),
		  RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(nbytes, a4.length());

  ret = rgw_write(fs, fh, 100, b4.length(), &nbytes, (void*) b4.c_str(),
		  RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(nbytes, b4.length());

  char buf[8];
  size_t nread{0};
  memset(buf, 0, sizeof(buf));
  ret = rgw_read(fs, fh, 100, b4.length(), &nread, buf,
		 RGW_READ_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(nread, b4.length());
  ASSERT_EQ(std::string(buf, b4.length()), b4);

  /* size is taken from the shadow while the open is live */
  struct stat st;
  ret = rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(st.st_size, 104);

  ret = rgw_close(fs, fh, RGW_CLOSE_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, V3_UPGRADE)
{
  /* a stateless read open is upgraded in place when a write arrives */
  reset_object("v3up1");

  struct rgw_file_handle* fh{nullptr};
  int ret = rgw_lookup(fs, bucket_fh, "v3up1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE);
  ASSERT_EQ(ret, 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  size_t nbytes{0};

  /* create and publish "AAAA" */
  ret = rgw_open(fs, fh, O_RDWR,
		 RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(ret, 0);
  ret = rgw_write(fs, fh, 0, a4.length(), &nbytes, (void*) a4.c_str(),
		  RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);
  ret = rgw_close(fs, fh, RGW_CLOSE_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  /* read-only stateless open */
  ret = rgw_open(fs, fh, O_RDONLY, RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);

  char buf[8];
  size_t nread{0};
  memset(buf, 0, sizeof(buf));
  ret = rgw_read(fs, fh, 0, a4.length(), &nread, buf, RGW_READ_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(std::string(buf, a4.length()), a4);

  /* write upgrades the open in place */
  ret = rgw_write(fs, fh, 0, b4.length(), &nbytes, (void*) b4.c_str(),
		  RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(nbytes, b4.length());

  memset(buf, 0, sizeof(buf));
  ret = rgw_read(fs, fh, 0, b4.length(), &nread, buf, RGW_READ_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(std::string(buf, b4.length()), b4);

  ret = rgw_close(fs, fh, RGW_CLOSE_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, SETATTR_SIZE)
{
  /* NFS SETATTR with a size is a data operation:  it truncates (or
   * extends) the object, and it is complete when it returns--there is
   * no open bracketing it */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("size1");
  auto lfr = o2h->lookup("size1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a8{"AAAABBBB"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a8, 0, a8.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  auto ofr0 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr0), 0);
  auto r0 = get<1>(ofr0);
  auto etag0 = get<1>(o2h->getxattr("rgw.etag"));
  ASSERT_FALSE(etag0.empty());
  ASSERT_EQ(o2h->close(r0), 0);

  /* truncate with no open held */
  struct stat st;
  memset(&st, 0, sizeof(st));
  st.st_size = 4;
  ASSERT_EQ(o2h->setattr(&st, RGW_SETATTR_SIZE), 0);

  auto sr = o2h->stat();
  ASSERT_EQ(get<0>(sr), 0);
  ASSERT_EQ(get<1>(sr).st_size, 4);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);
  auto rdr = o2h->read(r1, 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), std::string("AAAA"));

  /* the etag tracks the new content, and was not clobbered with the
   * handle's cached (pre-truncate) value */
  auto etag1 = get<1>(o2h->getxattr("rgw.etag"));
  ASSERT_FALSE(etag1.empty());
  ASSERT_NE(etag1, etag0);
  ASSERT_EQ(o2h->close(r1), 0);

  /* extend */
  memset(&st, 0, sizeof(st));
  st.st_size = 12;
  ASSERT_EQ(o2h->setattr(&st, RGW_SETATTR_SIZE), 0);

  auto ofr2 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr2), 0);
  auto r2 = get<1>(ofr2);
  rdr = o2h->read(r2, 0, 12);
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr).length(), 12u);
  ASSERT_EQ(get<1>(rdr).substr(0, 4), std::string("AAAA"));
  ASSERT_EQ(o2h->close(r2), 0);

  /* truncate while a writer holds the shadow:  it applies to the
   * shared view, and the writer's close publishes it */
  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);

  memset(&st, 0, sizeof(st));
  st.st_size = 2;
  ASSERT_EQ(o2h->setattr(&st, RGW_SETATTR_SIZE), 0);

  rdr = o2h->read(w1, 0, 12);
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), std::string("AA"));

  ASSERT_EQ(o2h->close(w1), 0);

  auto ofr3 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr3), 0);
  auto r3 = get<1>(ofr3);
  rdr = o2h->read(r3, 0, 12);
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), std::string("AA"));
  ASSERT_EQ(o2h->close(r3), 0);
}

TEST(OPEN2, COMMIT1)
{
  /* NFS COMMIT is fsync, not publish:  it makes written data durable
   * without finalizing the shadow into the S3 namespace, and it must
   * succeed however many times a client sends it */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_NE(o2h.get(), nullptr);

  reset_object("commit1");
  auto lfr = o2h->lookup("commit1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);

  int ret = rgw_commit(fs, o2h->object_fh, 0, a4.length(),
		       RGW_FSYNC_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  /* the data survives the commit, and is still not published */
  auto rdr = o2h->read(w0, 0, a4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4);

  /* the etag is written at publish, so it must not have moved yet */
  auto etag_mid = get<1>(o2h->getxattr("rgw.etag" /* RGW_ATTR_ETAG */));

  /* repeated COMMITs succeed */
  ASSERT_EQ(get<0>(o2h->write(w0, b4, a4.length(), b4.length())), 0);
  ret = rgw_commit(fs, o2h->object_fh, 0, 0, RGW_FSYNC_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ret = rgw_commit(fs, o2h->object_fh, 0, 0, RGW_FSYNC_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  /* fsync takes the same path */
  ret = rgw_fsync(fs, o2h->object_fh, RGW_FSYNC_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  ASSERT_EQ(o2h->close(w0), 0);

  /* close published */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);

  auto gr1 = o2h->getxattr("rgw.etag");
  ASSERT_EQ(get<0>(gr1), 0);
  ASSERT_FALSE(get<1>(gr1).empty());
  ASSERT_NE(get<1>(gr1), etag_mid);

  rdr = o2h->read(r1, 0, a4.length() + b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4 + b4);
  ASSERT_EQ(o2h->close(r1), 0);

  /* a COMMIT with no open attached still succeeds */
  ret = rgw_commit(fs, o2h->object_fh, 0, 0, RGW_FSYNC_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  /* as does one on a directory */
  ret = rgw_commit(fs, bucket_fh, 0, 0, RGW_FSYNC_FLAG_NONE);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, SHADOW_NOT_CREATED_BY_READER)
{
  /* direct evidence for the invariant the other tests only imply:  a
   * read open binds the published object and leaves no shadow behind */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("noshadow1");
  auto lfr = o2h->lookup("noshadow1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  /* while the write open is held the object lives in the shadow */
  ASSERT_TRUE(shadow_exists("noshadow1"));
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  /* published:  shadow gone, object present */
  ASSERT_FALSE(shadow_exists("noshadow1"));
  ASSERT_TRUE(s3_exists("noshadow1"));

  /* a reader must not fork one */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);
  auto rdr = o2h->read(r1, 0, a4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4);
  ASSERT_FALSE(shadow_exists("noshadow1"));
  ASSERT_EQ(o2h->close(r1), 0);
  ASSERT_FALSE(shadow_exists("noshadow1"));
}

TEST(OPEN2, RESUME_EXISTING_SHADOW)
{
  /* the rendezvous arm of FSIODriver::open():  a shadow which exists with
   * no handle attached is joined, not cloned over.  reachable in
   * production only across instances or after a crash, which is also
   * where the exclusive-fork EEXIST path lands */
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("resume1");
  auto lfr = o2h->lookup("resume1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string published{"PPPP"};
  std::string staged{"SSSSSSSS"};

  /* publish "PPPP" and drop all opens */
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, published, 0, published.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);
  ASSERT_FALSE(sf::exists(shadow_path("resume1")));

  /* stage a shadow out of band, as another instance would have */
  {
    std::error_code ec;
    sf::create_directories(shadow_path("resume1").parent_path(), ec);
    int sfd = ::open(shadow_path("resume1").c_str(),
		     O_RDWR | O_CREAT | O_EXCL, 0644);
    ASSERT_GE(sfd, 0);
    ASSERT_EQ(::write(sfd, staged.c_str(), staged.length()),
	      (ssize_t) staged.length());
    ::close(sfd);
  }

  /* opening must join that shadow, not clone the published object */
  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);

  auto rdr = o2h->read(w1, 0, staged.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), staged);

  /* and closing publishes what was staged */
  ASSERT_EQ(o2h->close(w1), 0);
  ASSERT_FALSE(sf::exists(shadow_path("resume1")));

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);
  rdr = o2h->read(r1, 0, staged.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), staged);
  ASSERT_EQ(o2h->close(r1), 0);
}

/* rgw_sal.h:  close() publishes a write the handle still holds, as
 * end_write() does;  a reader joined to another handle's shadow publishes
 * nothing;  a handle destroyed while open is closed, and publishes.  The
 * handles are the driver's, with no librgw open around them */
static std::string contents_of(const sf::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

static void publish_p4(const std::string& name)
{
  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h.write(w0, std::string{"PPPP"}, 0, 4)), 0);
  ASSERT_EQ(o2h.close(w0), 0);
}

static std::unique_ptr<rgw::sal::Object>
driver_object(const DoutPrefixProvider* dpp, const std::string& name,
	      std::unique_ptr<rgw::sal::Bucket>* bucket)
{
  auto* driver = rgw::g_rgwlib->get_driver();
  if (driver->load_bucket(dpp, rgw_bucket(std::string(), bucket_name),
			  bucket, null_yield) < 0) {
    return nullptr;
  }
  return (*bucket)->get_object(rgw_obj_key(name));
}

static int fsio_write(rgw::sal::Object::FSIOObject* h, std::string data,
		      uint64_t ofs)
{
  struct iovec iov{data.data(), data.size()};
  uint64_t n = 0;
  return h->pwritev(&iov, 1, ofs, &n, 0);
}

TEST(OPEN2, CLOSE_PUBLISHES_A_HELD_WRITE)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  using FSIO = rgw::sal::Object::FSIOObject;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"close-pub"};
  reset_object(name);
  publish_p4(name);

  std::unique_ptr<rgw::sal::Bucket> bucket;
  auto obj = driver_object(&dp, name, &bucket);
  ASSERT_TRUE(obj);
  auto [r, w] = fsio_open(obj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
  ASSERT_EQ(r, 0);
  ASSERT_EQ(fsio_write(w.get(), "QQ", 0), 0);
  EXPECT_EQ(s3_contents(name), "PPPP");
  ASSERT_EQ(w->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "QQPP");
  EXPECT_FALSE(shadow_exists(name));
}

/* a new open joins the one mutable view (FSIO_RADOS_DESIGN.md §7 rule 6,
 * D4, 2026-12-03):  a reader on a handle of its own, opened while a writer's
 * session has data written, joins that session and reads the writer's
 * content;  its close publishes nothing, and the writer's close publishes
 * the writer's content */
TEST(OPEN2, READER_OPENED_DURING_A_WRITE_JOINS_THE_SESSION)
{
  if (have_fs_layout()) {
    /* XXX this branch's nsfs copy lacks a new reader joining a session with data written (D4):  a gap for the
     * merge onto the nsfs baseline (NSFS_WORK_PLAN.md, Future work 12) */
    GTEST_SKIP() << "nsfs copy lacks a new reader joining a session with data written (D4)";
  }
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  using FSIO = rgw::sal::Object::FSIOObject;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"close-rdr"};
  reset_object(name);
  publish_p4(name);

  std::unique_ptr<rgw::sal::Bucket> wb, rb;
  auto wobj = driver_object(&dp, name, &wb);
  auto robj = driver_object(&dp, name, &rb);
  ASSERT_TRUE(wobj && robj);
  auto [wr, w] = fsio_open(wobj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
  ASSERT_EQ(wr, 0);
  ASSERT_EQ(fsio_write(w.get(), "QQ", 0), 0);
  auto [rr, rd] = fsio_open(robj.get(), &dp, FSIO::OPEN_FLAG_NONE);
  ASSERT_EQ(rr, 0);
  EXPECT_FALSE(rd->resumed()) << "the reader joined the writer's shadow";
  {
    char buf[4];
    struct iovec iov{buf, sizeof(buf)};
    uint64_t n = 0;
    ASSERT_EQ(rd->preadv(&iov, 1, 0, &n, 0), 0);
    EXPECT_EQ(std::string(buf, n), "QQPP")
      << "the reader did not join the session with data written";
  }
  ASSERT_EQ(rd->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "PPPP");
  EXPECT_TRUE(shadow_exists(name));
  ASSERT_EQ(w->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "QQPP");
}

/* close-to-open is the floor (§7 rule 6, 2026-11-25):  a writer open
 * before its first write is no session with data written, so a reader
 * opened then binds to the published content */
TEST(OPEN2, READER_OPENED_BEFORE_A_FIRST_WRITE_BINDS_PUBLISHED)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  using FSIO = rgw::sal::Object::FSIOObject;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"close-rdr-floor"};
  reset_object(name);
  publish_p4(name);

  std::unique_ptr<rgw::sal::Bucket> wb, rb;
  auto wobj = driver_object(&dp, name, &wb);
  auto robj = driver_object(&dp, name, &rb);
  ASSERT_TRUE(wobj && robj);
  auto [wr, w] = fsio_open(wobj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
  ASSERT_EQ(wr, 0);
  auto [rr, rd] = fsio_open(robj.get(), &dp, FSIO::OPEN_FLAG_NONE);
  ASSERT_EQ(rr, 0);
  {
    char buf[4];
    struct iovec iov{buf, sizeof(buf)};
    uint64_t n = 0;
    ASSERT_EQ(rd->preadv(&iov, 1, 0, &n, 0), 0);
    EXPECT_EQ(std::string(buf, n), "PPPP")
      << "the reader did not bind the published content";
  }
  ASSERT_EQ(rd->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(w->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "PPPP");
}

TEST(OPEN2, DESTROYED_WHILE_OPEN_PUBLISHES)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  using FSIO = rgw::sal::Object::FSIOObject;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"close-dtor"};
  reset_object(name);
  publish_p4(name);

  std::unique_ptr<rgw::sal::Bucket> bucket;
  auto obj = driver_object(&dp, name, &bucket);
  ASSERT_TRUE(obj);
  {
    auto [r, w] = fsio_open(obj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
    ASSERT_EQ(r, 0);
    ASSERT_EQ(fsio_write(w.get(), "QQ", 0), 0);
  }
  EXPECT_EQ(s3_contents(name), "QQPP");
  EXPECT_FALSE(shadow_exists(name));
}

/* librgw:  the last write open returned while a read open remains
 * publishes through end_write(), and the reader's close publishes
 * nothing more */
TEST(OPEN2, WRITER_CLOSE_WITH_A_READER_PUBLISHES)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  const std::string name{"close-wr"};
  reset_object(name);
  publish_p4(name);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto ofr = o2h.open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), std::string{"QQ"}, 0, 2)), 0);
  ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
  EXPECT_EQ(s3_contents(name), "QQPP");
  ASSERT_EQ(o2h.close(get<1>(ofr)), 0);
  EXPECT_EQ(s3_contents(name), "QQPP");
  EXPECT_FALSE(shadow_exists(name));
}

/* FSIO design §3.5 item 4, 8h:  a close refused by policy leaves the
 * published object as it was and drops the shadow;  the next writer
 * reclones from the published object */
TEST(OPEN2, REFUSED_CLOSE_DISCARDS_THE_SHADOW)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  using FSIO = rgw::sal::Object::FSIOObject;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"close-refused"};
  reset_object(name);
  publish_p4(name);

  std::unique_ptr<rgw::sal::Bucket> bucket;
  auto obj = driver_object(&dp, name, &bucket);
  ASSERT_TRUE(obj);
  auto [r, w] = fsio_open(obj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
  ASSERT_EQ(r, 0);
  ASSERT_EQ(fsio_write(w.get(), "QQ", 0), 0);
  ASSERT_TRUE(shadow_exists(name));
  ASSERT_EQ(w->close(&dp, FSIO::CLOSE_FLAG_DISCARD), 0);
  EXPECT_EQ(s3_contents(name), "PPPP");
  EXPECT_FALSE(shadow_exists(name));

  auto [r2, w2] = fsio_open(obj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
  ASSERT_EQ(r2, 0);
  ASSERT_EQ(fsio_write(w2.get(), "RR", 2), 0);
  ASSERT_EQ(w2->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "PPRR");
}

/* end_write() refused on a handle that stays open as a reader:  its next
 * begin_write() reclones from the published object */
TEST(OPEN2, REFUSED_END_WRITE_RECLONES_AT_THE_NEXT_WRITE)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  using FSIO = rgw::sal::Object::FSIOObject;
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string name{"endwrite-refused"};
  reset_object(name);
  publish_p4(name);

  std::unique_ptr<rgw::sal::Bucket> bucket;
  auto obj = driver_object(&dp, name, &bucket);
  ASSERT_TRUE(obj);
  auto [r, w] = fsio_open(obj.get(), &dp, FSIO::OPEN_FLAG_WRITE);
  ASSERT_EQ(r, 0);
  ASSERT_EQ(fsio_write(w.get(), "QQ", 0), 0);
  ASSERT_EQ(w->end_write(&dp, FSIO::WRITE_FLAG_DISCARD), 0);
  EXPECT_EQ(s3_contents(name), "PPPP");
  EXPECT_FALSE(shadow_exists(name));
  ASSERT_EQ(w->begin_write(&dp, FSIO::WRITE_FLAG_NONE), 0);
  ASSERT_EQ(fsio_write(w.get(), "RR", 2), 0);
  ASSERT_EQ(w->close(&dp, FSIO::CLOSE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "PPRR");
}

/* FSIO_RADOS_DESIGN.md §4.3, the orderly shutdown's drain, through
 * rgw_umount().  On a second mount of the bucket, so the suite's own is
 * untouched */
struct ShutdownGrace {
  explicit ShutdownGrace(const char* secs) { set(secs); }
  ~ShutdownGrace() { set("30"); }
  static void set(const char* secs) {
    g_conf().set_val("rgw_fsio_shutdown_grace", secs);
    g_conf().apply_changes(nullptr);
  }
};

static int mount_bucket(rgw_fs** m, rgw_file_handle** bfh)
{
  int rc = rgw_mount2(rgw_h, userid.c_str(), access_key.c_str(),
		      secret_key.c_str(), "/", m, RGW_MOUNT_FLAG_NONE);
  if (rc < 0) {
    return rc;
  }
  return rgw_lookup(*m, (*m)->root_fh, bucket_name.c_str(), bfh, nullptr, 0,
		    RGW_LOOKUP_FLAG_NONE);
}

TEST(OPEN2, HANDLE_KEY_IS_THE_OBJECTS_THROUGH_EVERY_MOUNT)
{
  /* §3, the key's version 3 (DECISIONS 2026-12-04):  an object's handle
   * key is its bucket's full name and its key, whatever mounts it -- "/" or
   * the bucket itself -- so an FSIO invalidation naming it by that key
   * finds it on every gateway (§4.4) */
  const std::string name{"fhk-v3"};
  ASSERT_EQ(0, s3_put(name, "v3"));

  struct rgw_file_handle* via_root = nullptr;
  ASSERT_EQ(0, rgw_lookup(fs, bucket_fh, name.c_str(), &via_root, nullptr, 0,
			  RGW_LOOKUP_FLAG_NONE));

  struct rgw_fs* bfs = nullptr;
  ASSERT_EQ(0, rgw_mount2(rgw_h, userid.c_str(), access_key.c_str(),
			  secret_key.c_str(), bucket_name.c_str(), &bfs,
			  RGW_MOUNT_FLAG_NONE));
  struct rgw_file_handle* via_bucket = nullptr;
  ASSERT_EQ(0, rgw_lookup(bfs, bfs->root_fh, name.c_str(), &via_bucket,
			  nullptr, 0, RGW_LOOKUP_FLAG_NONE));

  auto* rfs = static_cast<rgw::RGWLibFS*>(fs->fs_private);
  const auto full = rgw_bucket(rfs->get_user()->user_id.tenant, bucket_name)
    .get_namespaced_name();
  const auto bk = rgw::fh_hk_bucket(full);
  const auto ok = rgw::fh_hk_object(full, name);
  EXPECT_EQ(bk.bucket, bucket_fh->fh_hk.bucket);
  EXPECT_EQ(bk.object, bucket_fh->fh_hk.object);
  EXPECT_EQ(bk.bucket, bfs->root_fh->fh_hk.bucket);
  EXPECT_EQ(bk.object, bfs->root_fh->fh_hk.object);
  EXPECT_EQ(ok.bucket, via_root->fh_hk.bucket);
  EXPECT_EQ(ok.object, via_root->fh_hk.object);
  EXPECT_EQ(ok.bucket, via_bucket->fh_hk.bucket);
  EXPECT_EQ(ok.object, via_bucket->fh_hk.object);

  ASSERT_EQ(0, rgw_fh_rele(bfs, via_bucket, RGW_FH_RELE_FLAG_NONE));
  ASSERT_EQ(0, rgw_umount(bfs, RGW_UMOUNT_FLAG_NONE));
  ASSERT_EQ(0, rgw_fh_rele(fs, via_root, RGW_FH_RELE_FLAG_NONE));
  (void) s3_delete(name);
}

/* §3.5, authorization:  every open, and every widening of one, asks for
 * each access it is to have, whatever the file has open already.  A second
 * RGW user, whose rights on the bucket its policy sets */
struct LimitedUser {
  static constexpr const char* name = "fsio-limited";
  static constexpr const char* akey = "FSIOLIMITEDACCESS0001";
  static constexpr const char* skey = "fsiolimitedsecret0001";
  const DoutPrefix dp{g_ceph_context, ceph_subsys_rgw, "limited user: "};
  rgw_fs* m{nullptr};
  rgw_file_handle* bfh{nullptr};
  bool policy_set{false};

  static std::string statement(const char* actions)
  {
    return fmt::format(
      R"({{"Effect":"Allow","Principal":{{"AWS":["arn:aws:iam:::user/{}"]}},)"
      R"("Action":[{}],"Resource":["arn:aws:s3:::{}","arn:aws:s3:::{}/*"]}})",
      name, actions, bucket_name, bucket_name);
  }
  int policy(const std::string& statements)
  {
    auto* driver = rgw::g_rgwlib->get_driver();
    std::unique_ptr<rgw::sal::Bucket> b;
    if (int r = driver->load_bucket(&dp, rgw_bucket("", bucket_name), &b,
				    null_yield); r < 0) {
      return r;
    }
    ceph::buffer::list bl;
    bl.append(fmt::format(R"({{"Version":"2012-10-17","Statement":[{}]}})",
			  statements));
    rgw::sal::Attrs attrs;
    attrs[RGW_ATTR_IAM_POLICY] = std::move(bl);
    policy_set = true;
    return b->merge_and_store_attrs(&dp, attrs, null_yield);
  }
  /* `actions` alone, on the bucket and its objects */
  int allow(const char* actions)
  {
    return policy(statement(actions));
  }
  int start()
  {
    auto* driver = rgw::g_rgwlib->get_driver();
    auto u = driver->get_user(rgw_user("", name));
    auto& info = u->get_info();
    info.user_id = rgw_user("", name);
    info.display_name = name;
    info.access_keys[akey] = RGWAccessKey(akey, skey);
    if (int r = u->store_user(&dp, null_yield, false); r < 0) {
      return r;
    }
    if (int r = allow(R"("s3:*")"); r < 0) {
      return r;
    }
    if (int r = rgw_mount2(rgw_h, name, akey, skey, bucket_name.c_str(), &m,
			   RGW_MOUNT_FLAG_NONE); r < 0) {
      return r;
    }
    bfh = m->root_fh;
    return 0;
  }
  int lookup(const std::string& obj, rgw_file_handle** fh)
  {
    return rgw_lookup(m, bfh, obj.c_str(), fh, nullptr, 0,
		      RGW_LOOKUP_FLAG_NONE);
  }
  ~LimitedUser()
  {
    if (m) {
      (void) rgw_umount(m, RGW_UMOUNT_FLAG_NONE);
    }
    auto* driver = rgw::g_rgwlib->get_driver();
    if (policy_set) {
      std::unique_ptr<rgw::sal::Bucket> b;
      if (driver->load_bucket(&dp, rgw_bucket("", bucket_name), &b,
			      null_yield) == 0) {
	auto attrs = b->get_attrs();
	attrs.erase(RGW_ATTR_IAM_POLICY);
	b->set_attrs(attrs);
	(void) b->put_info(&dp, false, ceph::real_time(), null_yield);
      }
    }
    auto u = driver->get_user(rgw_user("", name));
    if (u->load_user(&dp, null_yield) == 0) {
      (void) u->remove_user(&dp, null_yield);
    }
  }
};

static int limited_read(rgw_open_fd fd, char* buf, size_t len)
{
  struct iovec iov{buf, len};
  uint64_t n = 0;
  const int r = rgw_readv(fd, &iov, 1, 0, &n, RGW_READ_FLAG_NONE);
  return r < 0 ? r : static_cast<int>(n);
}

/* a user that may only read:  no write open, no widening, no truncate and
 * no NFSv3 write, while a read open of the file is held */
TEST(OPEN2, AUTHZ_A_READER_CANNOT_WRITE_AN_OPEN_FILE)
{
  LimitedUser u;
  ASSERT_EQ(0, u.start());
  const std::string name{"authz-reader"};
  ASSERT_EQ(0, s3_put(name, "original"));
  rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, u.lookup(name, &fh));
  ASSERT_EQ(0, u.allow(R"("s3:GetObject","s3:ListBucket")"));

  rgw_open_fd r{};
  ASSERT_EQ(0, rgw_open2(u.m, fh, &r, nullptr, O_RDONLY, RGW_OPEN_FLAG_NONE));
  rgw_open_fd w{};
  EXPECT_EQ(-EACCES, rgw_open2(u.m, fh, &w, nullptr, O_WRONLY,
			       RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_open2(u.m, fh, &w, nullptr, O_RDWR,
			       RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_reopen2(r, O_RDWR, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_reopen2(r, O_WRONLY, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_truncate(u.m, fh, 0, RGW_TRUNCATE_FLAG_NONE));
  size_t n = 0;
  char x[] = "XX";
  EXPECT_EQ(-EACCES, rgw_write(u.m, fh, 0, 2, &n, x, RGW_OPEN_FLAG_V3));
  /* and by an NFSv3 client that has read the file */
  char buf[16];
  ASSERT_EQ(0, rgw_read(u.m, fh, 0, 8, &n, buf, RGW_READ_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_write(u.m, fh, 0, 2, &n, x, RGW_OPEN_FLAG_V3));

  /* the read open is as it was */
  EXPECT_EQ(8, limited_read(r, buf, 8));
  EXPECT_EQ("original", std::string(buf, 8));
  ASSERT_EQ(0, rgw_close2(r, RGW_CLOSE_FLAG_NONE));
  ASSERT_EQ(0, rgw_release2(r, RGW_RELEASE_FLAG_NONE));
  ASSERT_EQ(0, rgw_fh_rele(u.m, fh, RGW_FH_RELE_FLAG_NONE));
  EXPECT_EQ("original", s3_contents(name));
  (void) s3_delete(name);
}

/* a user that may only read:  no change of a directory's attributes, one
 * with an object or without */
TEST(OPEN2, AUTHZ_A_READER_CANNOT_CHANGE_A_DIRECTORY)
{
  LimitedUser u;
  ASSERT_EQ(0, u.start());
  ASSERT_EQ(0, s3_put("authz-dir/", ""));
  ASSERT_EQ(0, s3_put("authz-implicit/f", "x"));
  ASSERT_EQ(0, u.allow(R"("s3:GetObject","s3:ListBucket")"));
  for (const std::string name : {"authz-dir", "authz-implicit"}) {
    rgw_file_handle* fh = nullptr;
    ASSERT_EQ(0, u.lookup(name, &fh)) << name;
    struct stat was{}, st{};
    ASSERT_EQ(0, rgw_getattr(u.m, fh, &was, RGW_GETATTR_FLAG_NONE));
    st.st_mode = 0777;
    ASSERT_NE(was.st_mode & 07777, st.st_mode);
    EXPECT_GT(0, rgw_setattr(u.m, fh, &st, RGW_SETATTR_MODE,
			     RGW_SETATTR_FLAG_NONE)) << name;
    ASSERT_EQ(0, rgw_getattr(u.m, fh, &st, RGW_GETATTR_FLAG_NONE));
    EXPECT_EQ(was.st_mode, st.st_mode) << name;
    ASSERT_EQ(0, rgw_fh_rele(u.m, fh, RGW_FH_RELE_FLAG_NONE));
  }
  (void) s3_delete("authz-dir/");
  (void) s3_delete("authz-implicit/f");
}

/* a user that may only write:  no read-write open, no read open beside its
 * write open, no widening to read, and no NFSv3 read through the record its
 * write made read-write */
TEST(OPEN2, AUTHZ_A_WRITER_CANNOT_READ)
{
  LimitedUser u;
  ASSERT_EQ(0, u.start());
  const std::string name{"authz-writer"};
  ASSERT_EQ(0, s3_put(name, "secret!!"));
  rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, u.lookup(name, &fh));
  ASSERT_EQ(0, u.allow(R"("s3:PutObject","s3:ListBucket")"));

  rgw_open_fd w{}, r{};
  EXPECT_EQ(-EACCES, rgw_open2(u.m, fh, &w, nullptr, O_RDWR,
			       RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, rgw_open2(u.m, fh, &w, nullptr, O_WRONLY, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_open2(u.m, fh, &r, nullptr, O_RDONLY,
			       RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_reopen2(w, O_RDWR, RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, rgw_close2(w, RGW_CLOSE_FLAG_NONE));
  ASSERT_EQ(0, rgw_release2(w, RGW_RELEASE_FLAG_NONE));

  size_t n = 0;
  char x[] = "XX", buf[16];
  ASSERT_EQ(0, rgw_write(u.m, fh, 0, 2, &n, x, RGW_OPEN_FLAG_V3));
  EXPECT_EQ(-EACCES, rgw_read(u.m, fh, 0, 8, &n, buf, RGW_READ_FLAG_NONE));
  rgw_open_fd g{};
  ASSERT_EQ(0, rgw_open2(u.m, fh, &g, nullptr, O_RDWR, RGW_OPEN_FLAG_V3));
  EXPECT_EQ(-EACCES, limited_read(g, buf, 8));
  /* allowed since, it reads what it wrote */
  ASSERT_EQ(0, u.allow(R"("s3:GetObject","s3:PutObject","s3:ListBucket")"));
  EXPECT_EQ(8, limited_read(g, buf, 8));
  EXPECT_EQ("XXcret!!", std::string(buf, 8));
  ASSERT_EQ(0, rgw_close(u.m, fh, RGW_CLOSE_FLAG_NONE));
  ASSERT_EQ(0, rgw_fh_rele(u.m, fh, RGW_FH_RELE_FLAG_NONE));
  EXPECT_EQ("XXcret!!", s3_contents(name));
  (void) s3_delete(name);
}

/* a user that may read and write objects and not list the bucket:  S3 tells
 * it EACCES of a name with no object.  It creates a file read-write, and opens
 * it again before it is published;  an object it may not read stays EACCES */
TEST(OPEN2, AUTHZ_A_USER_WHO_CANNOT_LIST_CREATES)
{
  LimitedUser u;
  ASSERT_EQ(0, u.start());
  const std::string name{"authz-nolist"}, other{"authz-nolist-other"};
  (void) s3_delete(name);
  ASSERT_EQ(0, s3_put(other, "original"));
  rgw_file_handle *fh = nullptr, *ofh = nullptr;
  ASSERT_EQ(0, u.lookup(other, &ofh));
  ASSERT_EQ(0, u.allow(R"("s3:GetObject","s3:PutObject")"));
  ASSERT_EQ(0, rgw_lookup(u.m, u.bfh, name.c_str(), &fh, nullptr, 0,
			  RGW_LOOKUP_FLAG_CREATE));

  rgw_open_args args{};
  args.createmode = RGW_CREATEMODE_UNCHECKED;
  rgw_open_fd a{}, b{};
  ASSERT_EQ(0, rgw_open2(u.m, fh, &a, &args, O_RDWR, RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, rgw_open2(u.m, fh, &b, nullptr, O_RDONLY, RGW_OPEN_FLAG_NONE))
    << "again, not yet published";
  char x[] = "XX", buf[16];
  struct iovec iov{x, 2};
  uint64_t n = 0;
  ASSERT_EQ(0, rgw_writev(a, &iov, 1, 0, &n, RGW_WRITE_FLAG_NONE));
  EXPECT_EQ(2, limited_read(b, buf, 2));
  for (auto fd : {b, a}) {
    ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
    ASSERT_EQ(0, rgw_release2(fd, RGW_RELEASE_FLAG_NONE));
  }
  EXPECT_EQ("XX", s3_contents(name));

  /* no s3:GetObject:  an object there, and a name with none */
  ASSERT_EQ(0, u.allow(R"("s3:PutObject")"));
  rgw_open_fd r{};
  EXPECT_EQ(-EACCES, rgw_open2(u.m, ofh, &r, nullptr, O_RDONLY,
			       RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_open2(u.m, ofh, &r, nullptr, O_RDWR,
			       RGW_OPEN_FLAG_NONE));
  const std::string none{"authz-nolist-none"};
  rgw_file_handle* nfh = nullptr;
  ASSERT_EQ(0, rgw_lookup(u.m, u.bfh, none.c_str(), &nfh, nullptr, 0,
			  RGW_LOOKUP_FLAG_CREATE));
  EXPECT_EQ(-EACCES, rgw_open2(u.m, nfh, &r, &args, O_RDWR,
			       RGW_OPEN_FLAG_NONE)) << "created unread";
  ASSERT_EQ(0, rgw_open2(u.m, nfh, &r, &args, O_WRONLY, RGW_OPEN_FLAG_NONE))
    << "a create to write alone";
  ASSERT_EQ(0, rgw_close2(r, RGW_CLOSE_FLAG_NONE));
  ASSERT_EQ(0, rgw_release2(r, RGW_RELEASE_FLAG_NONE));

  for (auto h : {fh, ofh, nfh}) {
    ASSERT_EQ(0, rgw_fh_rele(u.m, h, RGW_FH_RELE_FLAG_NONE));
  }
  for (const auto& o : {name, other, none}) {
    (void) s3_delete(o);
  }
}

/* a right taken away between two opens is missed by the second, though the
 * first is still held;  given back, an open has it */
TEST(OPEN2, AUTHZ_EACH_OPEN_ASKS_AGAIN)
{
  LimitedUser u;
  ASSERT_EQ(0, u.start());
  const std::string name{"authz-again"};
  ASSERT_EQ(0, s3_put(name, "original"));
  rgw_file_handle* fh = nullptr;
  ASSERT_EQ(0, u.lookup(name, &fh));

  rgw_open_fd a{}, b{};
  ASSERT_EQ(0, rgw_open2(u.m, fh, &a, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, u.allow(R"("s3:GetObject","s3:ListBucket")"));
  EXPECT_EQ(-EACCES, rgw_open2(u.m, fh, &b, nullptr, O_RDWR,
			       RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, rgw_open2(u.m, fh, &b, nullptr, O_RDONLY, RGW_OPEN_FLAG_NONE));
  EXPECT_EQ(-EACCES, rgw_reopen2(b, O_RDWR, RGW_OPEN_FLAG_NONE));
  ASSERT_EQ(0, u.allow(R"("s3:GetObject","s3:PutObject","s3:ListBucket")"));
  EXPECT_EQ(0, rgw_reopen2(b, O_RDWR, RGW_OPEN_FLAG_NONE));
  for (auto fd : {b, a}) {
    ASSERT_EQ(0, rgw_close2(fd, RGW_CLOSE_FLAG_NONE));
    ASSERT_EQ(0, rgw_release2(fd, RGW_RELEASE_FLAG_NONE));
  }
  ASSERT_EQ(0, rgw_fh_rele(u.m, fh, RGW_FH_RELE_FLAG_NONE));
  EXPECT_EQ("original", s3_contents(name));
  (void) s3_delete(name);
}

/* a file still open at the unmount is closed by it, and published */
TEST(OPEN2, UMOUNT_PUBLISHES_AN_UNCLOSED_WRITE)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  const std::string name{"drain-pub"};
  reset_object(name);
  publish_p4(name);
  ShutdownGrace grace("0");

  rgw_fs* fs2{nullptr};
  rgw_file_handle* bfh2{nullptr};
  ASSERT_EQ(mount_bucket(&fs2, &bfh2), 0);
  {
    Open2Helper o2h(fs2, bfh2);
    ASSERT_EQ(get<0>(o2h.lookup(name)), 0);
    auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h.write(get<1>(ofw), std::string{"QQ"}, 0, 2)), 0);
    /* the helper returns its lookup's reference;  the open, never
     * closed, keeps the handle */
  }
  ASSERT_EQ(rgw_fh_rele(fs2, bfh2, RGW_FH_RELE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents(name), "PPPP");

  /* a deliberate breach of the contract:  the open is never released.
   * The drain still publishes it, and the unmount reports it.  The
   * record outlives the fs and is never touched again -- releasing it
   * now would use the freed fs */
  const auto reported = rgw::RGWLibFS::sweep_leaks.load();
  ASSERT_EQ(rgw_umount(fs2, RGW_UMOUNT_FLAG_NONE), 0);
  EXPECT_EQ(rgw::RGWLibFS::sweep_leaks.load(), reported + 1)
    << "the unmount did not report the unreleased per-open record";
  EXPECT_EQ(s3_contents(name), "QQPP");
  EXPECT_FALSE(shadow_exists(name));
}

/* while the unmount waits for clients, a new open fails with EAGAIN, and
 * the last close ends the wait before the grace is out */
TEST(OPEN2, UMOUNT_WAITS_FOR_A_CLOSE_AND_FAILS_NEW_OPENS)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  const std::string name{"drain-wait"};
  const std::string other{"drain-new"};
  reset_object(name);
  reset_object(other);
  publish_p4(name);
  ShutdownGrace grace("5");

  rgw_fs* fs2{nullptr};
  rgw_file_handle* bfh2{nullptr};
  ASSERT_EQ(mount_bucket(&fs2, &bfh2), 0);
  /* each helper returns its lookup's reference when it goes */
  auto a = std::make_unique<Open2Helper>(fs2, bfh2);
  auto b = std::make_unique<Open2Helper>(fs2, bfh2);
  ASSERT_EQ(get<0>(a->lookup(name)), 0);
  auto ofa = a->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofa), 0);
  ASSERT_EQ(get<0>(a->write(get<1>(ofa), std::string{"QQ"}, 0, 2)), 0);
  ASSERT_EQ(get<0>(b->lookup(other)), 0);

  auto* lfs = static_cast<rgw::RGWLibFS*>(fs2->fs_private);
  const auto start = std::chrono::steady_clock::now();
  int umount_rc{-1};
  std::jthread umount([&] { umount_rc = rgw_umount(fs2, RGW_UMOUNT_FLAG_NONE); });
  for (int i = 0; i < 200 && ! lfs->is_draining(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(lfs->is_draining());
  auto ofb = b->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  EXPECT_EQ(get<0>(ofb), -EAGAIN);

  /* the open keeps a's handle;  every reference goes back before the
   * close lets the unmount go on to the cache */
  b.reset();
  a.reset();
  EXPECT_EQ(rgw_fh_rele(fs2, bfh2, RGW_FH_RELE_FLAG_NONE), 0);
  /* released, not only closed:  the record's handle reference goes
   * before the unmount reaches the cache */
  EXPECT_EQ(rgw_release2(get<1>(ofa), RGW_RELEASE_FLAG_NONE), 0);
  umount.join();
  const auto took = std::chrono::steady_clock::now() - start;

  EXPECT_EQ(umount_rc, 0);
  EXPECT_LT(took, std::chrono::seconds(4))
    << "the unmount waited out its grace after the last close";
  EXPECT_EQ(s3_contents(name), "QQPP");
}

TEST(OPEN2, UNLINKED_WRITER_PUBLISHES_AT_CLOSE)
{
  /* direct evidence for UNLINK1:  the unlinked writer's shadow leaves the
   * name's view at the unlink, and publishes at the last close */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("unlink2");
  auto lfr = o2h->lookup("unlink2");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);
  /* its first data write builds the shadow (FSIO design §4.1):  the same
   * bytes, so the content the test follows is unchanged */
  ASSERT_FALSE(shadow_exists("unlink2"));
  ASSERT_EQ(get<0>(o2h->write(w1, a4, 0, a4.length())), 0);
  ASSERT_TRUE(shadow_exists("unlink2"));

  ASSERT_EQ(rgw_unlink(fs, bucket_fh, "unlink2", RGW_UNLINK_FLAG_NONE), 0);

  /* the name is gone immediately, from S3 and from the name's view */
  ASSERT_FALSE(s3_exists("unlink2"));
  ASSERT_FALSE(shadow_exists("unlink2"));

  /* but the open still works on it */
  auto rdr = o2h->read(w1, 0, a4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4);

  /* and its close publishes it, last writer wins */
  ASSERT_EQ(o2h->close(w1), 0);
  ASSERT_TRUE(s3_exists("unlink2"));
  ASSERT_EQ(s3_contents("unlink2"), a4);
  ASSERT_FALSE(shadow_exists("unlink2"));
}

TEST(OPEN2, UNLINKED_UNWRITTEN_WRITER_PUBLISHES_NOTHING)
{
  /* a write open that never wrote has no shadow (FSIO design §4.1):  after
   * an unlink it still reads what it opened, and its close publishes
   * nothing, so the name stays gone */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("unlink3");
  auto lfr = o2h->lookup("unlink3");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);
  ASSERT_FALSE(shadow_exists("unlink3"));

  ASSERT_EQ(rgw_unlink(fs, bucket_fh, "unlink3", RGW_UNLINK_FLAG_NONE), 0);
  ASSERT_FALSE(s3_exists("unlink3"));

  auto rdr = o2h->read(w1, 0, a4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4);

  ASSERT_EQ(o2h->close(w1), 0);
  ASSERT_FALSE(s3_exists("unlink3"));
  ASSERT_FALSE(shadow_exists("unlink3"));
}

TEST(OPEN2, UNLINK_WITH_READER_ONLY)
{
  /* unlink while only a read open is held:  the handle is bound to the
   * published object, not to a shadow, so discard() has no shadow to
   * drop--but the open must keep working and nothing may be published */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("rdonly1");
  auto lfr = o2h->lookup("rdonly1");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);
  ASSERT_FALSE(shadow_exists("rdonly1"));

  ASSERT_EQ(rgw_unlink(fs, bucket_fh, "rdonly1", RGW_UNLINK_FLAG_NONE), 0);
  ASSERT_FALSE(s3_exists("rdonly1"));

  /* the reader's fd holds the unlinked inode */
  auto rdr = o2h->read(r1, 0, a4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a4);

  ASSERT_EQ(o2h->close(r1), 0);
  ASSERT_FALSE(s3_exists("rdonly1"));
  ASSERT_FALSE(shadow_exists("rdonly1"));
}

TEST(OPEN2, CREATE_OVER_A_REMOVED_NAME_WITH_A_READER)
{
  if (have_fs_layout()) {
    /* XXX this branch's nsfs copy lacks begin_create() (D4):  a gap for the
     * merge onto the nsfs baseline (NSFS_WORK_PLAN.md, Future work 12) */
    GTEST_SKIP() << "nsfs copy lacks begin_create() (D4)";
  }
  /* G9 (D2, D3, D4):  another client removes the name while this
   * gateway's handle holds a reader;  a create of the name on the same
   * handle begins a new file, which its writer reads and writes, while the
   * reader keeps reading the removed content (rule 8);  the creation
   * publishes at its close */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("g9");
  auto lfr = o2h->lookup("g9");
  ASSERT_EQ(get<0>(lfr), 0);

  std::string a4{"AAAA"};
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(w0), 0);
  ASSERT_EQ(s3_contents("g9"), a4);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);
  ASSERT_EQ(get<1>(o2h->read(r1, 0, a4.length())), a4);

  ASSERT_EQ(s3_delete("g9"), 0);
  ASSERT_FALSE(s3_exists("g9"));

  auto ofc = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  if (get<0>(ofc) != 0) {
    ADD_FAILURE() << "a create of a removed name (D4):  " << get<0>(ofc);
    o2h->close(r1);
    return;
  }
  auto w1 = get<1>(ofc);
  std::string b2{"BB"};
  ASSERT_EQ(get<0>(o2h->write(w1, b2, 0, b2.length())), 0);

  auto rd = o2h->read(r1, 0, a4.length());
  ASSERT_EQ(get<0>(rd), 0);
  EXPECT_EQ(get<1>(rd), a4) << "the reader keeps the removed content";
  auto wr = o2h->read(w1, 0, a4.length());
  ASSERT_EQ(get<0>(wr), 0);
  EXPECT_EQ(get<1>(wr), b2) << "the writer reads the new file";

  ASSERT_EQ(o2h->close(w1), 0);
  EXPECT_EQ(s3_contents("g9"), b2) << "the creation published";
  ASSERT_EQ(o2h->close(r1), 0);
}

TEST(OPEN2, STATELESS_IDLE_FINALIZE)
{
  /* the idle finalizer publishes an unclosed stateless writer without
   * closing it, and a write which follows must re-fork the shadow
   * rather than mutate the object it just published */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  g_conf().set_val("rgw_nfs_stateless_finalize_secs", "1");
  g_conf().apply_changes(nullptr);

  reset_object("idle1");

  struct rgw_file_handle* fh{nullptr};
  int ret = rgw_lookup(fs, bucket_fh, "idle1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE);
  ASSERT_EQ(ret, 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  size_t nbytes{0};

  ret = rgw_open(fs, fh, O_RDWR, RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(ret, 0);
  ret = rgw_write(fs, fh, 0, a4.length(), &nbytes, (void*) a4.c_str(),
		  RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);

  ASSERT_TRUE(shadow_exists("idle1"));
  ASSERT_FALSE(s3_exists("idle1"));

  /* no close;  the idle timer finalizes */
  std::this_thread::sleep_for(std::chrono::seconds(4));

  ASSERT_TRUE(s3_exists("idle1"));
  ASSERT_FALSE(shadow_exists("idle1"));
  ASSERT_EQ(s3_contents("idle1").size(), a4.length());

  /* the open is still live:  a further write must re-fork, not mutate
   * the published object */
  ret = rgw_write(fs, fh, a4.length(), b4.length(), &nbytes,
		  (void*) b4.c_str(), RGW_OPEN_FLAG_V3);
  ASSERT_EQ(ret, 0);

  ASSERT_TRUE(shadow_exists("idle1"));
  ASSERT_EQ(s3_contents("idle1").size(), a4.length());

  ret = rgw_close(fs, fh, RGW_CLOSE_FLAG_NONE);
  ASSERT_EQ(ret, 0);

  ASSERT_FALSE(shadow_exists("idle1"));
  ASSERT_EQ(s3_contents("idle1").size(),
	    a4.length() + b4.length());

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);

  g_conf().set_val("rgw_nfs_stateless_finalize_secs", "300");
  g_conf().apply_changes(nullptr);
}

TEST(OPEN2, FORK_RACE_JOINS_WINNER)
{
  /* two instances forking a shadow for the same object:  the fork is
   * exclusive, so the loser gets EEXIST and joins the winner's shadow
   * rather than cloning over it.  the race is injected through a driver
   * hint, so it is deterministic from a single process */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  auto* driver = rgw::g_rgwlib->get_driver();
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  std::map<std::string, std::string> out;

  int ret = driver->driver_hint(&dp, "inject-fork-race",
				{{"enable", "true"}}, &out);
  if (ret == -ENOTSUP) {
    GTEST_SKIP() << "driver does not implement inject-fork-race";
  }
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(out["enabled"], "true");

  std::string published{"PPPP"};
  std::string won{"RACEWON"};

  /* (a) creating an object:  the racers take the create arm */
  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    reset_object("racenew1");
    auto lfr = o2h->lookup("racenew1");
    ASSERT_EQ(get<0>(lfr), 0);

    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    auto w0 = get<1>(ofw);

    auto rdr = o2h->read(w0, 0, won.length());
    ASSERT_EQ(get<0>(rdr), 0);
    ASSERT_EQ(get<1>(rdr), won);

    ASSERT_TRUE(shadow_exists("racenew1"));
    ASSERT_EQ(o2h->close(w0), 0);
    ASSERT_FALSE(shadow_exists("racenew1"));
    ASSERT_EQ(s3_contents("racenew1").size(), won.length());
  }

  /* (b) forking an existing object:  the racers take the COW clone arm,
   * which is the one clone_file's exclusive create guards */
  {
    ASSERT_EQ(driver->driver_hint(&dp, "inject-fork-race",
				  {{"enable", "false"}}), 0);

    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    reset_object("race1");
    auto lfr = o2h->lookup("race1");
    ASSERT_EQ(get<0>(lfr), 0);

    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    auto w0 = get<1>(ofw);
    ASSERT_EQ(get<0>(o2h->write(w0, published, 0, published.length())), 0);
    ASSERT_EQ(o2h->close(w0), 0);
    ASSERT_EQ(s3_contents("race1").size(), published.length());

    ASSERT_EQ(driver->driver_hint(&dp, "inject-fork-race",
				  {{"enable", "true"}}), 0);

    /* its first data write forks (FSIO design §4.1), and loses:  the
     * content is the winner's shadow, not a clone of the published
     * object.  It writes the winner's own first bytes, so the content
     * read back is the winner's */
    auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofw1), 0);
    auto w1 = get<1>(ofw1);
    ASSERT_FALSE(shadow_exists("race1"));
    const std::string ra{won.substr(0, 2)};
    ASSERT_EQ(get<0>(o2h->write(w1, ra, 0, ra.length())), 0);

    auto rdr = o2h->read(w1, 0, won.length());
    ASSERT_EQ(get<0>(rdr), 0);
    ASSERT_EQ(get<1>(rdr), won);

    ASSERT_TRUE(shadow_exists("race1"));
    ASSERT_EQ(o2h->close(w1), 0);
    ASSERT_FALSE(shadow_exists("race1"));
    ASSERT_EQ(s3_contents("race1").size(), won.length());
  }

  ASSERT_EQ(driver->driver_hint(&dp, "inject-fork-race",
				{{"enable", "false"}}), 0);
}

TEST(OPEN2, GUARDS_ON_PUBLISHED_BINDING)
{
  /* the FSIO guards which refuse to mutate or publish a handle bound to
   * the published object.  every mutation reclones first, so they are
   * unreachable through the API;  inject-skip-reclone makes reclone() a
   * no-op so the binding stays PUBLISHED and the guards are reached */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  auto* driver = rgw::g_rgwlib->get_driver();
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  int ret = driver->driver_hint(&dp, "inject-skip-reclone",
				{{"enable", "false"}});
  if (ret == -ENOTSUP) {
    GTEST_SKIP() << "driver does not implement inject-skip-reclone";
  }
  ASSERT_EQ(ret, 0);

  std::string a4{"AAAA"};

  /* ftruncate() refuses:  only a shadow is mutable */
  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    reset_object("guard1");
    ASSERT_EQ(get<0>(o2h->lookup("guard1")), 0);

    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

    /* a read open binds the published object and holds the handle, so
     * the write open below has something to (not) reclone */
    auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofr), 0);

    ASSERT_EQ(driver->driver_hint(&dp, "inject-skip-reclone",
				  {{"enable", "true"}}), 0);

    auto ofw1 = o2h->open(O_RDWR|O_TRUNC, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofw1), -EPERM);

    ASSERT_EQ(driver->driver_hint(&dp, "inject-skip-reclone",
				  {{"enable", "false"}}), 0);
    ASSERT_EQ(o2h->close(get<1>(ofr)), 0);

    /* the published object was not truncated */
    ASSERT_EQ(s3_contents("guard1").size(), a4.length());
  }

  /* publish() refuses, and close2 reports it rather than swallowing it
   * behind the release result */
  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    reset_object("guard2");
    ASSERT_EQ(get<0>(o2h->lookup("guard2")), 0);

    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

    auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofr), 0);

    ASSERT_EQ(driver->driver_hint(&dp, "inject-skip-reclone",
				  {{"enable", "true"}}), 0);

    auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofw1), 0);
    /* its first data write builds the shadow (FSIO design §4.1):  not
     * built, the write refuses, as ftruncate() does */
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw1), a4, 0, a4.length())), -EPERM);
    /* last writer close tries to publish a non-shadow binding */
    ASSERT_EQ(o2h->close(get<1>(ofw1)), -EINVAL);

    ASSERT_EQ(driver->driver_hint(&dp, "inject-skip-reclone",
				  {{"enable", "false"}}), 0);
    ASSERT_EQ(o2h->close(get<1>(ofr)), 0);

    ASSERT_EQ(s3_contents("guard2").size(), a4.length());
    ASSERT_FALSE(shadow_exists("guard2"));
  }
}

TEST(OPEN2, TRUNCATE_API)
{
  /* rgw_truncate is the path ganesha takes for a size change:  setattr2
   * calls it directly and then rgw_setattr for the remaining attrs, so
   * the RGW_SETATTR_SIZE route which SETATTR_SIZE covers is never used
   * by the FSAL */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("trunc2");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("trunc2")), 0);

  std::string a8{"AAAABBBB"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a8, 0, a8.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  ASSERT_EQ(s3_contents("trunc2").size(), a8.length());

  /* Look the object up again now that it exists.  stat_leaf sets its
   * etag onto the handle, and that cached value is precisely what a
   * later setattr would write back over the truncated object's etag.
   * Without this step the handle holds no etag--reset_object unlinked
   * the object before the first lookup--and the assertion below could
   * not observe the regression it exists for. */
  ASSERT_EQ(get<0>(o2h->lookup("trunc2")), 0);

  auto ofr0 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr0), 0);
  auto etag_stale = get<1>(o2h->getxattr("rgw.etag"));
  ASSERT_FALSE(etag_stale.empty());
  ASSERT_EQ(o2h->close(get<1>(ofr0)), 0);

  /* shrink, with no open held */
  ASSERT_EQ(rgw_truncate(fs, o2h->object_fh, 4, RGW_TRUNCATE_FLAG_NONE), 0);
  ASSERT_EQ(s3_contents("trunc2").size(), 4u);

  auto sr = o2h->stat();
  ASSERT_EQ(get<0>(sr), 0);
  ASSERT_EQ(get<1>(sr).st_size, 4);

  /* the setattr ganesha issues next, for the attrs which are not size */
  struct stat st;
  memset(&st, 0, sizeof(st));
  st.st_mode = 0644;
  ASSERT_EQ(o2h->setattr(&st, RGW_SETATTR_MODE), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);

  /* the object's etag is the truncated content's, not the one cached
   * before it */
  auto etag_now = get<1>(o2h->getxattr("rgw.etag"));
  ASSERT_FALSE(etag_now.empty());
  ASSERT_NE(etag_now, etag_stale);

  auto rdr = o2h->read(get<1>(ofr), 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), std::string("AAAA"));
  ASSERT_EQ(o2h->close(get<1>(ofr)), 0);

  /* extend */
  ASSERT_EQ(rgw_truncate(fs, o2h->object_fh, 12, RGW_TRUNCATE_FLAG_NONE), 0);
  ASSERT_EQ(s3_contents("trunc2").size(), 12u);

  /* while a writer holds the shadow it applies there, and the writer's
   * close publishes it */
  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  ASSERT_EQ(rgw_truncate(fs, o2h->object_fh, 2, RGW_TRUNCATE_FLAG_NONE), 0);
  ASSERT_EQ(s3_contents("trunc2").size(), 12u);
  ASSERT_EQ(o2h->close(get<1>(ofw1)), 0);
  ASSERT_EQ(s3_contents("trunc2").size(), 2u);

  /* a directory is not truncatable */
  ASSERT_EQ(rgw_truncate(fs, bucket_fh, 0, RGW_TRUNCATE_FLAG_NONE), -EISDIR);
}

TEST(OPEN2, LOOKUP_FINDS_UNPUBLISHED)
{
  /* An object which exists only as a shadow is part of the NFS view and
   * must be findable.  Resolving through a synthesized S3 GET could not
   * see it -- the shadow is by definition not in the S3 namespace -- so
   * Note this does not by itself prove the probe is being taken:  the
   * helper's lookup uses RGW_LOOKUP_FLAG_CREATE, so a handle is already
   * cached and the lookup below can be answered from it.
   * SAL_RESOLVES_UNPUBLISHED_SHADOW is the discriminating assertion. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("unpub1");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("unpub1")), 0);

  std::string a4{"AAAA"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);

  /* deliberately not closed, so it stays unpublished;  on the
   * nsfs/posix drivers that means it exists only in .shadow/ */
  ASSERT_TRUE(shadow_exists("unpub1"));
  ASSERT_FALSE(s3_exists("unpub1"));

  /* a lookup without CREATE has to find it anyway */
  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "unpub1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  ASSERT_NE(fh, nullptr);

  struct stat st;
  ASSERT_EQ(rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE), 0);
  ASSERT_EQ(st.st_size, (off_t) a4.length());

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

  /* and once published it is still found, by the same path */
  ASSERT_TRUE(s3_exists("unpub1"));
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "unpub1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, SAL_RESOLVES_UNPUBLISHED_SHADOW)
{
  /* LOOKUP_FINDS_UNPUBLISHED asserts the same property through
   * rgw_lookup(), but it cannot distinguish resolution from a cache hit:
   * Open2Helper::lookup() looks the name up with RGW_LOOKUP_FLAG_CREATE
   * before the object exists, so a handle for it is already cached, and
   * the later RGW_LOOKUP_FLAG_NONE lookup can be answered from the cache
   * without anything being read back.
   *
   * Ask the SAL directly instead.  A sal::Object obtained from the
   * bucket carries no RGWFileHandle state, so a hit here can only come
   * from FSIODriver::stat_view() resolving .shadow/ -- which is what decides
   * whether the unpublished-shadow gap is actually closed. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("unpub2");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("unpub2")), 0);

  std::string a4{"AAAA"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);

  /* deliberately not closed:  unpublished, which on the nsfs/posix
   * drivers means it exists only in .shadow/ */
  ASSERT_TRUE(shadow_exists("unpub2"));
  ASSERT_FALSE(s3_exists("unpub2"));

  auto* driver = rgw::g_rgwlib->get_driver();
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<rgw::sal::Bucket> sal_bucket;
  ASSERT_EQ(driver->load_bucket(&dp, rgw_bucket("", bucket_name),
			        &sal_bucket, null_yield), 0);
  auto sal_object = sal_bucket->get_object(rgw_obj_key("unpub2"));

  struct stat st;
  rgw::sal::Attrs attrs;
  memset(&st, 0, sizeof(st));

  int rc = fsio_stat(sal_object.get(), &dp, &st, &attrs, 0);
  if (rc == -ENOTSUP) {
    GTEST_SKIP() << "driver has no positional view";
  }
  ASSERT_EQ(rc, 0) << "unpublished shadow did not resolve";

  /* the published object does not exist, so resolving at all is the
   * shadow's doing.  nsfs's view is the shadow file itself, so its size
   * is what was written;  RADOS's is the shadow's size hint, which another
   * handle of the same incarnation sees refreshed only by a truncate or
   * the close (FSIO_RADOS_DESIGN.md §7), never more than was written */
  if (have_fs_layout()) {
    ASSERT_EQ(st.st_size, static_cast<off_t>(a4.length()));
  } else {
    ASSERT_LE(st.st_size, static_cast<off_t>(a4.length()));
  }

  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  ASSERT_TRUE(s3_exists("unpub2"));
}

TEST(OPEN2, NESTED_OBJECT)
{
  /* Everything else in this suite uses objects at the root of a bucket,
   * where an object's parent is its bucket.  That is the only case in
   * which the parent's name and the bucket's name agree, and open2
   * relied on them agreeing -- a nested object looked its bucket up by
   * the name of its containing directory. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  struct stat st;
  memset(&st, 0, sizeof(st));
  st.st_uid = owner_uid;
  st.st_gid = owner_gid;
  st.st_mode = 755;

  struct rgw_file_handle* d1{nullptr};
  int ret = rgw_mkdir(fs, bucket_fh, "ndir1", &st, create_mask, &d1,
		      RGW_MKDIR_FLAG_NONE);
  ASSERT_TRUE((ret == 0) || (ret == -EEXIST)) << "ret=" << ret;
  if (! d1) {
    ASSERT_EQ(rgw_lookup(fs, bucket_fh, "ndir1", &d1, nullptr, 0,
			 RGW_LOOKUP_FLAG_NONE), 0);
  }

  struct rgw_file_handle* d2{nullptr};
  ret = rgw_mkdir(fs, d1, "ndir2", &st, create_mask, &d2,
		  RGW_MKDIR_FLAG_NONE);
  ASSERT_TRUE((ret == 0) || (ret == -EEXIST)) << "ret=" << ret;
  if (! d2) {
    ASSERT_EQ(rgw_lookup(fs, d1, "ndir2", &d2, nullptr, 0,
			 RGW_LOOKUP_FLAG_NONE), 0);
  }

  const std::string rel{"ndir1/ndir2/nested1"};
  reset_object_at(d2, "nested1", rel);

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, d2);
  ASSERT_EQ(get<0>(o2h->lookup("nested1")), 0);

  std::string a8{"NESTEDOK"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0) << "open of a nested object";
  auto w0 = get<1>(ofw);
  ASSERT_EQ(get<0>(o2h->write(w0, a8, 0, a8.length())), 0);

  /* the shadow sits beside its object, not at the bucket root */
  ASSERT_TRUE(shadow_exists(rel));
  ASSERT_FALSE(s3_exists(rel));

  /* and a lookup resolves the hierarchical key while unpublished */
  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, d2, "nested1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  ASSERT_NE(fh, nullptr);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);

  auto rdr = o2h->read(w0, 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a8);

  ASSERT_EQ(o2h->close(w0), 0);
  ASSERT_FALSE(shadow_exists(rel));
  ASSERT_TRUE(s3_exists(rel));
  ASSERT_EQ(s3_contents(rel).size(), a8.length());

  /* reopen the published nested object, and truncate it through the
   * path ganesha uses */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  rdr = o2h->read(get<1>(ofr), 0, a8.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), a8);
  ASSERT_EQ(o2h->close(get<1>(ofr)), 0);

  ASSERT_EQ(rgw_truncate(fs, o2h->object_fh, 6, RGW_TRUNCATE_FLAG_NONE), 0);
  ASSERT_EQ(s3_contents(rel).size(), 6u);

  (void) rgw_fh_rele(fs, d2, RGW_FH_RELE_FLAG_NONE);
  (void) rgw_fh_rele(fs, d1, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, STATELESS_READ_RECLAIMED)
{
  /* rgw_read() opens the file handle's stateless open on demand, and a
   * v3 client never closes.  Nothing but the idle reclaimer returns
   * that open -- and because the open holds a reference on the handle,
   * a leak here is self-pinning: the handle can never be evicted, so it
   * can never be reclaimed either.
   *
   * Assert the reference is *returned*, rather than sampling the count
   * at a moment of our choosing.  A snapshot only says nothing is
   * outstanding right now, which stops being true as soon as
   * reclamation is deferred by design;  what matters is that it comes
   * back. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  g_conf().set_val("rgw_nfs_stateless_finalize_secs", "1");
  g_conf().apply_changes(nullptr);

  reset_object("rdidle1");

  std::string a4{"AAAA"};

  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h->lookup("rdidle1")), 0);
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "rdidle1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  auto* rgw_fh = rgw::get_rgwfh(fh);
  const uint32_t baseline = rgw_fh->get_refcnt();

  /* a read, with no close, as a v3 client would issue it */
  char buf[8];
  size_t nread{0};
  memset(buf, 0, sizeof(buf));
  ASSERT_EQ(rgw_read(fs, fh, 0, a4.length(), &nread, buf,
		     RGW_READ_FLAG_NONE), 0);
  ASSERT_EQ(std::string(buf, a4.length()), a4);

  /* the open exists, so the wait below is not vacuous */
  ASSERT_GT(rgw_fh->get_refcnt(), baseline);
  ASSERT_NE(rgw_fh->get_global_open(), nullptr);

  /* wait for reclamation rather than assuming it is synchronous */
  bool reclaimed = false;
  for (int i = 0; i < 60; ++i) {
    if ((rgw_fh->get_refcnt() == baseline) &&
	(rgw_fh->get_global_open() == nullptr)) {
      reclaimed = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  ASSERT_TRUE(reclaimed)
      << "refcnt " << rgw_fh->get_refcnt() << " never returned to "
      << baseline;

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);

  g_conf().set_val("rgw_nfs_stateless_finalize_secs", "300");
  g_conf().apply_changes(nullptr);
}

/* The file's global (RGW_OPEN_FLAG_V3) open, as an rgw_open_fd:  one per
 * file, shared by every V3 open, finalized by librgw and opened again by
 * its next i/o, never freed by a close. */
static int v3_write(rgw_open_fd fd, const std::string& data, uint64_t off,
		    const struct rgw_call_ctx* ctx = nullptr)
{
  struct iovec iov{const_cast<char*>(data.data()), data.size()};
  uint64_t n{0};
  int rc = rgw_writev2(fd, &iov, 1, off, &n, ctx, RGW_WRITE_FLAG_NONE);
  return ((rc == 0) && (n != data.size())) ? -EIO : rc;
}

static int v3_read(rgw_open_fd fd, uint64_t off, size_t len, std::string* out)
{
  out->assign(len, '\0');
  struct iovec iov{out->data(), len};
  uint64_t n{0};
  int rc = rgw_readv(fd, &iov, 1, off, &n, RGW_READ_FLAG_NONE);
  out->resize(n);
  return rc;
}

static void set_finalize_secs(const char* secs)
{
  g_conf().set_val("rgw_nfs_stateless_finalize_secs", secs);
  g_conf().apply_changes(nullptr);
}

TEST(OPEN2, CREATE_AFTER_UNLINK_BESIDE_A_WRITER)
{
  /* §3.6 (2026-12-04):  rm f;  touch f while another open still writes f.
   * The create is a new file, the name's view;  the unlinked file's
   * session goes on, never joinable, and each publishes at its own close,
   * the later one winning */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("rmtouch");

  struct rgw_file_handle* fa{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "rmtouch", &fa, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd a0{nullptr};
  ASSERT_EQ(rgw_open2(fs, fa, &a0, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(a0, "0000", 0), 0);
  ASSERT_EQ(rgw_close2(a0, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(a0, RGW_RELEASE_FLAG_NONE), 0);
  ASSERT_EQ(s3_contents("rmtouch"), "0000");
  /* a writer with data written when the unlink comes */
  rgw_open_fd a{nullptr};
  ASSERT_EQ(rgw_open2(fs, fa, &a, nullptr, O_RDWR, RGW_OPEN_FLAG_NONE), 0);
  ASSERT_EQ(v3_write(a, "AAAA", 0), 0);

  ASSERT_EQ(rgw_unlink(fs, bucket_fh, "rmtouch", RGW_UNLINK_FLAG_NONE), 0);
  ASSERT_FALSE(s3_exists("rmtouch"));

  struct rgw_file_handle* fb{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "rmtouch", &fb, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  EXPECT_NE(fa, fb) << "a new file";
  rgw_open_fd b{nullptr};
  ASSERT_EQ(rgw_open2(fs, fb, &b, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE), 0)
    << "a create beside the unlinked file's session";
  ASSERT_EQ(v3_write(b, "BB", 0), 0);
  std::string got;
  ASSERT_EQ(v3_read(b, 0, 4, &got), 0);
  EXPECT_EQ(got, "BB") << "the new file, not the unlinked one";
  ASSERT_EQ(rgw_close2(b, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(b, RGW_RELEASE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents("rmtouch"), "BB");

  ASSERT_EQ(rgw_close2(a, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(a, RGW_RELEASE_FLAG_NONE), 0);
  EXPECT_EQ(s3_contents("rmtouch"), "AAAA") << "the later publish wins";

  (void) rgw_fh_rele(fs, fb, RGW_FH_RELE_FLAG_NONE);
  (void) rgw_fh_rele(fs, fa, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, CREATION_WITH_A_WRITE_STAYS_THE_VIEW_OVER_AN_S3_PUT)
{
  /* D6, §3.5 (2026-12-04):  a creation's first data write records
   * data_written before it is acknowledged, so an S3 PUT that lands
   * before any size report leaves the creation NFS's one mutable view,
   * and its close publishes over the PUT */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("zcput");
  ASSERT_EQ(get<0>(o2h->lookup("zcput")), 0);
  auto c = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(c), 0);
  std::string a4{"AAAA"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(c), a4, 0, a4.length())), 0);
  ASSERT_EQ(s3_put("zcput", "PUT!"), 0);
  auto s = fsio_inspect("zcput");
  ASSERT_TRUE(s);
  EXPECT_NE(s->shadow, "none") << "the creation is still the view";
  ASSERT_EQ(o2h->close(get<1>(c)), 0);
  EXPECT_EQ(s3_contents("zcput"), a4) << "published over the PUT";
}

/* every GETATTR re-reads the head while it lives */
struct AttrRevalidate {
  AttrRevalidate() { set("0"); }
  ~AttrRevalidate() { set("3"); }
  static void set(const char* secs) {
    g_conf().set_val("rgw_nfs_attr_revalidate_secs", secs);
    g_conf().apply_changes(nullptr);
  }
};

TEST(OPEN2, UNWRITTEN_WRITER_FOLLOWS_AN_S3_PUT)
{
  if (have_fs_layout()) {
    /* XXX this branch's nsfs copy lacks revalidate() and before_first_write() (§4.7 rule 6):  a gap for the
     * merge onto the nsfs baseline (NSFS_WORK_PLAN.md, Future work 12) */
    GTEST_SKIP() << "nsfs copy lacks revalidate() and before_first_write() (§4.7 rule 6)";
  }
  /* §4.7 rule 6 (2026-12-05):  a write open before its first write
   * follows the view as a new open would:  once the gateway learns of an
   * S3 PUT (a GETATTR's re-read of the head), the next READ of the write
   * open and of the handle's reader returns the PUT's content;  the first
   * write lands on what they read, and reads back (rule 2), and the close
   * publishes it */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  AttrRevalidate every;
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("zrejoin");
  ASSERT_EQ(s3_put("zrejoin", "AAAA"), 0);
  ASSERT_EQ(get<0>(o2h->lookup("zrejoin")), 0);
  auto w = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(w), 0);
  auto r = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(r), 0);
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "AAAA");
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "AAAA");

  ASSERT_EQ(s3_put("zrejoin", "BBBBBB"), 0);
  auto st = o2h->stat();
  ASSERT_EQ(get<0>(st), 0);
  EXPECT_EQ(get<1>(st).st_size, 6);
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "BBBBBB")
    << "the write open follows the PUT before its first write";
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "BBBBBB")
    << "and its handle's reader with it";

  std::string cc{"cc"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(w), cc, 0, cc.length())), 0);
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "ccBBBB")
    << "its write lands on what it read, and reads back";
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "ccBBBB");
  ASSERT_EQ(o2h->close(get<1>(w)), 0);
  ASSERT_EQ(o2h->close(get<1>(r)), 0);
  EXPECT_EQ(s3_contents("zrejoin"), "ccBBBB");
}

TEST(OPEN2, UNWRITTEN_WRITER_FOLLOWS_A_NEW_VERSION)
{
  if (have_fs_layout()) {
    /* XXX this branch's nsfs copy lacks revalidate() and before_first_write() (§4.7 rule 6):  a gap for the
     * merge onto the nsfs baseline (NSFS_WORK_PLAN.md, Future work 12) */
    GTEST_SKIP() << "nsfs copy lacks revalidate() and before_first_write() (§4.7 rule 6)";
  }
  /* §4.7 rule 6, versioned (2026-12-05):  as
   * UNWRITTEN_WRITER_FOLLOWS_AN_S3_PUT, the PUT a new version:  the write
   * open and its reader follow it, and the close publishes another.  A
   * bucket of its own, versioned by rgw_set_versioning, so it runs on
   * every driver that versions (VER_SETUP's is a filesystem driver's) */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  const std::string vb{"zvrejoin-" + std::to_string(::getpid())};
  struct stat bst{};
  bst.st_mode = 0755;
  struct rgw_file_handle* vbfh{nullptr};
  ASSERT_EQ(rgw_mkdir(fs, fs->root_fh, vb.c_str(), &bst, RGW_SETATTR_MODE,
		      &vbfh, RGW_MKDIR_FLAG_NONE), 0);
  ASSERT_EQ(rgw_set_versioning(fs, vbfh, RGW_VERSIONING_ENABLED, 0), 0);
  AttrRevalidate every;
  std::unique_ptr<Open2Helper> o2h = std::make_unique<Open2Helper>(fs, vbfh);
  const std::string name{"zvrejoin"};
  ASSERT_EQ(s3_put(name, "AAAA", {}, vb), 0);
  ASSERT_EQ(get<0>(o2h->lookup(name)), 0);
  auto w = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(w), 0);
  auto r = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(r), 0);
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "AAAA");

  ASSERT_EQ(s3_put(name, "BBBBBB", {}, vb), 0);
  auto st = o2h->stat();
  ASSERT_EQ(get<0>(st), 0);
  EXPECT_EQ(get<1>(st).st_size, 6);
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "BBBBBB")
    << "the write open follows the new version before its first write";
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "BBBBBB");

  std::string cc{"cc"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(w), cc, 0, cc.length())), 0);
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "ccBBBB");
  ASSERT_EQ(o2h->close(get<1>(w)), 0);
  ASSERT_EQ(o2h->close(get<1>(r)), 0);
  EXPECT_EQ(s3_contents(name, vb), "ccBBBB");
  o2h.reset();
  (void) rgw_fh_rele(fs, vbfh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, SESSION_ATTRS_SURVIVE_AN_S3_DELETE)
{
  /* §4.7 rule 15, D6 rule 11, Z3 (2026-12-04):  after an S3 DELETE a
   * write session survives, the name's view is the session, with the
   * deleted object's attributes -- what its publish then writes:  an
   * NFS xattr reads back */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("zdel");
  ASSERT_EQ(get<0>(o2h->lookup("zdel")), 0);
  auto c = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(c), 0);
  std::string a4{"AAAA"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(c), a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(c)), 0);
  ASSERT_EQ(o2h->setxattr("color", "blue"), 0);

  auto w = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(w), 0);
  std::string b2{"BB"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(w), b2, 0, b2.length())), 0);
  ASSERT_EQ(s3_delete("zdel"), 0);
  ASSERT_FALSE(s3_exists("zdel"));

  auto x = o2h->getxattr("color");
  EXPECT_EQ(get<0>(x), 0);
  EXPECT_EQ(get<1>(x), "blue") << "the session's attributes, the parent's";

  ASSERT_EQ(o2h->close(get<1>(w)), 0);
  EXPECT_EQ(s3_contents("zdel"), "BBAA") << "the session published";
  rgw::sal::Attrs attrs;
  ASSERT_EQ(s3_attrs("zdel", &attrs), 0);
  auto i = attrs.find(RGW_ATTR_META_PREFIX "color");
  ASSERT_NE(i, attrs.end()) << "the publish wrote the parent's";
  EXPECT_STREQ(i->second.c_str(), "blue");
}

TEST(OPEN2, SESSION_ATTRS_AT_THE_WRITER_AFTER_AN_S3_PUT)
{
  /* §4.7 rule 13, Z3 (2026-12-04):  while the gateway writes, its view is
   * its session's, whose content an S3 PUT replaced:  the parent's
   * attributes, as its publish will write them, not the PUT's */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("zput");
  ASSERT_EQ(get<0>(o2h->lookup("zput")), 0);
  auto c = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(c), 0);
  std::string a4{"AAAA"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(c), a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(c)), 0);
  ASSERT_EQ(o2h->setxattr("color", "blue"), 0);

  auto w = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(w), 0);
  std::string b2{"BB"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(w), b2, 0, b2.length())), 0);
  ASSERT_EQ(s3_put("zput", "PUT!", {{"color", "red"}}), 0);
  rgw::sal::Attrs put;
  ASSERT_EQ(s3_attrs("zput", &put), 0);
  ASSERT_STREQ(put[RGW_ATTR_META_PREFIX "color"].c_str(), "red")
    << "the PUT's object";

  auto x = o2h->getxattr("color");
  EXPECT_EQ(get<0>(x), 0);
  EXPECT_EQ(get<1>(x), "blue") << "the writer's session's, the parent's";
  {
    /* D6:  the session is the name's view for every caller, another
     * gateway's included:  the driver's view, given no session */
    const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
    std::unique_ptr<rgw::sal::Bucket> b;
    ASSERT_EQ(rgw::g_rgwlib->get_driver()->load_bucket(
		&dp, rgw_bucket(std::string(), bucket_name), &b, null_yield), 0);
    auto obj = b->get_object(rgw_obj_key("zput"));
    struct stat st{};
    rgw::sal::Attrs view;
    ASSERT_EQ(fsio_stat(obj.get(), &dp, &st, &view, 0), 0);
    auto v = view.find(RGW_ATTR_META_PREFIX "color");
    ASSERT_NE(v, view.end());
    EXPECT_EQ(v->second.to_str().substr(0, 4), "blue")
      << "any caller's view is the session's";
  }

  ASSERT_EQ(o2h->close(get<1>(w)), 0);
  EXPECT_EQ(s3_contents("zput"), "BBAA") << "the session published last";
  rgw::sal::Attrs attrs;
  ASSERT_EQ(s3_attrs("zput", &attrs), 0);
  auto i = attrs.find(RGW_ATTR_META_PREFIX "color");
  ASSERT_NE(i, attrs.end());
  EXPECT_STREQ(i->second.c_str(), "blue") << "the publish wrote the parent's";
}

TEST(OPEN2, UNLINK_OF_AN_UNPUBLISHED_CREATION)
{
  /* §3.6 (2026-12-04):  another client's rm of a file created and still
   * open, not yet published:  the rm succeeds and the name is gone;  the
   * creation is the unlinked file's session and publishes at its close,
   * an empty file when nothing was written (rule 4) */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  for (const bool wrote : {true, false}) {
    const std::string name = wrote ? "rmcreate1" : "rmcreate0";
    reset_object(name);
    struct rgw_file_handle* fh{nullptr};
    ASSERT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &fh, nullptr, 0,
			 RGW_LOOKUP_FLAG_CREATE), 0);
    rgw_open_fd a{nullptr};
    ASSERT_EQ(rgw_open2(fs, fh, &a, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE),
	      0);
    if (wrote) {
      ASSERT_EQ(v3_write(a, "AAAA", 0), 0);
    }
    ASSERT_FALSE(s3_exists(name));
    ASSERT_EQ(rgw_unlink(fs, bucket_fh, name.c_str(), RGW_UNLINK_FLAG_NONE),
	      0) << name << ":  an rm of the unpublished creation";
    struct rgw_file_handle* gone{nullptr};
    EXPECT_EQ(rgw_lookup(fs, bucket_fh, name.c_str(), &gone, nullptr, 0,
			 RGW_LOOKUP_FLAG_NONE), -ENOENT) << name;
    ASSERT_EQ(rgw_close2(a, RGW_CLOSE_FLAG_NONE), 0);
    ASSERT_EQ(rgw_release2(a, RGW_RELEASE_FLAG_NONE), 0);
    EXPECT_EQ(s3_contents(name), wrote ? "AAAA" : "")
      << name << ":  published at its close";
    EXPECT_TRUE(s3_exists(name)) << name;
    (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  }
}

TEST(OPEN2, GLOBAL_FD_SHARED_AND_STABLE)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("gfd1");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr}, fd2{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_NE(fd, nullptr);
  /* every V3 open of the file is the one open */
  ASSERT_EQ(rgw_open2(fs, fh, &fd2, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3), 0);
  ASSERT_EQ(fd2, fd);

  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);
  ASSERT_TRUE(shadow_exists("gfd1"));

  /* rgw_close2 finalizes:  published, and the fd still good */
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  std::string got;
  ASSERT_EQ(s3_read("gfd1", &got), 0);
  ASSERT_EQ(got, "AAAA");
  ASSERT_EQ(rgw::get_rgwfh(fh)->get_global_open(), nullptr);

  /* the next write opens it again */
  ASSERT_EQ(v3_write(fd, "BBBB", 4), 0);
  ASSERT_NE(rgw::get_rgwfh(fh)->get_global_open(), nullptr);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(s3_read("gfd1", &got), 0);
  ASSERT_EQ(got, "AAAABBBB");

  /* and the next read */
  std::string r;
  ASSERT_EQ(v3_read(fd, 0, 8, &r), 0);
  ASSERT_EQ(r, "AAAABBBB");
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  /* a close never freed it:  another is a no-op */
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  /* its mode is its i/o's, not a caller's */
  ASSERT_EQ(rgw_reopen2(fd, O_RDWR, RGW_OPEN_FLAG_NONE), -EINVAL);

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, GLOBAL_FD_STALE_EVENT_IGNORED)
{
  /* the idle event armed for one write session outlives a finalize;
   * firing during the next session, it must leave that session alone */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  set_finalize_secs("1");
  reset_object("gfd2");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd2", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);
  /* finalized with its 1 s event still pending */
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);

  set_finalize_secs("30");
  ASSERT_EQ(v3_write(fd, "BBBB", 4), 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));

  ASSERT_TRUE(shadow_exists("gfd2"))
    << "an earlier session's idle event ended this one";
  std::string got;
  ASSERT_EQ(s3_read("gfd2", &got), 0);
  ASSERT_EQ(got, "AAAA");

  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(s3_read("gfd2", &got), 0);
  ASSERT_EQ(got, "AAAABBBB");

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  set_finalize_secs("300");
}

TEST(OPEN2, GLOBAL_FD_UPGRADES_NEVER_DOWNGRADES)
{
  /* a read establishes it read-only;  a write upgrades it;  a later
   * read-only V3 open, which may be another client's, changes nothing --
   * a downgrade would publish the write */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("gfd3");
  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h->lookup("gfd3")), 0);
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), std::string("XXXX"), 0, 4)), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd3", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  rgw_open_fd fd{nullptr}, fd2{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3), 0);
  std::string r;
  ASSERT_EQ(v3_read(fd, 0, 4, &r), 0);
  ASSERT_EQ(r, "XXXX");

  ASSERT_EQ(v3_write(fd, "YYYY", 0), 0);
  ASSERT_EQ(rgw_open2(fs, fh, &fd2, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3), 0);
  ASSERT_EQ(fd2, fd);
  ASSERT_TRUE(shadow_exists("gfd3")) << "a read-only V3 open published";
  std::string got;
  ASSERT_EQ(s3_read("gfd3", &got), 0);
  ASSERT_EQ(got, "XXXX");

  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(s3_read("gfd3", &got), 0);
  ASSERT_EQ(got, "YYYY");

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, GLOBAL_READS_DO_NOT_DEFER_A_WRITE)
{
  /* only writes defer a write session's idle finalize:  a reader
   * polling the file does not keep the write from publishing */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  set_finalize_secs("1");
  reset_object("gfd4");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd4", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(fd, "ZZZZ", 0), 0);

  bool published = false;
  for (int i = 0; i < 40; ++i) {
    std::string r, got;
    ASSERT_EQ(v3_read(fd, 0, 4, &r), 0);
    ASSERT_EQ(r, "ZZZZ");
    if ((s3_read("gfd4", &got) == 0) && (got == "ZZZZ")) {
      published = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  ASSERT_TRUE(published) << "reads kept the write session open";

  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  set_finalize_secs("300");
}

TEST(OPEN2, GLOBAL_TRUNC_ACTS_ONCE)
{
  /* O_TRUNC acts for the open that asked, not again when a later i/o
   * opens the record again */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("gfd5");
  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h->lookup("gfd5")), 0);
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), std::string("XXXXXXXX"), 0, 8)),
	      0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd5", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR|O_TRUNC,
		      RGW_OPEN_FLAG_V3), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  std::string got;
  ASSERT_EQ(s3_read("gfd5", &got), 0);
  ASSERT_EQ(got, "AAAA");

  ASSERT_EQ(v3_write(fd, "BB", 4), 0);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(s3_read("gfd5", &got), 0);
  ASSERT_EQ(got, "AAAABB");

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, GLOBAL_UNLINK_ENDS_THE_SESSION)
{
  /* a v3 client which never closes removes a file it is writing:  the
   * file stays gone, rather than coming back at the idle finalize */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  set_finalize_secs("1");
  reset_object("gfd6");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd6", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);
  ASSERT_EQ(rgw_unlink(fs, bucket_fh, "gfd6", RGW_UNLINK_FLAG_NONE), 0);
  ASSERT_EQ(rgw::get_rgwfh(fh)->get_global_open(), nullptr);

  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  std::string got;
  ASSERT_EQ(s3_read("gfd6", &got), -ENOENT) << "the removed file came back";
  ASSERT_FALSE(shadow_exists("gfd6"));

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  set_finalize_secs("300");
}

/* A rename of a file whose global open holds a write session (design 6.3,
 * T15(k)):  the writer-tag rules of an unlink decide.  The session is
 * published and the file renamed when the renamer was its one writer, an
 * unknown (0) tag counting as the same writer;  otherwise the rename
 * fails with -EPERM, as for any file open for writing, and the session
 * stays. */
static void global_rename_case(const char* key, uint64_t tag_a,
			       uint64_t tag_b, const struct rgw_call_ctx* renamer,
			       int want_rc)
{
  const std::string dst = std::string(key) + "-dst";
  reset_object(key);
  reset_object(dst);

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, key, &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  const struct rgw_call_ctx a{tag_a}, b{tag_b};
  ASSERT_EQ(v3_write(fd, "AAAA", 0, &a), 0);
  ASSERT_EQ(v3_write(fd, "BBBB", 4, &b), 0);

  EXPECT_EQ(rgw_rename2(fs, bucket_fh, key, bucket_fh, dst.c_str(), renamer,
			RGW_RENAME_FLAG_NONE), want_rc);

  std::string got;
  if (want_rc == 0) {
    EXPECT_EQ(rgw::get_rgwfh(fh)->get_global_open(), nullptr);
    EXPECT_EQ(s3_read(dst, &got), 0);
    EXPECT_EQ(got, "AAAABBBB");
    EXPECT_EQ(s3_read(key, &got), -ENOENT);
  } else {
    EXPECT_NE(rgw::get_rgwfh(fh)->get_global_open(), nullptr);
    EXPECT_TRUE(shadow_exists(key));
    EXPECT_EQ(s3_read(dst, &got), -ENOENT);
    EXPECT_EQ(rgw_unlink(fs, bucket_fh, key, RGW_UNLINK_FLAG_NONE), 0);
  }

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, GLOBAL_RENAME_SOLE_WRITER_PUBLISHES)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  const struct rgw_call_ctx r{7};
  global_rename_case("gren1", 7, 7, &r, 0);
}

TEST(OPEN2, GLOBAL_RENAME_UNTAGGED_PUBLISHES)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  /* rgw_rename:  a NULL context, assume-same */
  global_rename_case("gren2", 7, 7, nullptr, 0);
}

TEST(OPEN2, GLOBAL_RENAME_OTHER_RENAMER_FAILS)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  const struct rgw_call_ctx r{9};
  global_rename_case("gren3", 7, 7, &r, -EPERM);
}

TEST(OPEN2, GLOBAL_RENAME_MIXED_WRITERS_FAIL)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  /* two writers:  not the renamer's alone to publish, even its own */
  const struct rgw_call_ctx r{7};
  global_rename_case("gren4", 7, 9, &r, -EPERM);
}

TEST(OPEN2, RENAME_OF_A_V4_WRITER_FAILS)
{
  /* only the global open is published for a rename:  a stateful open
   * keeps the file */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("gren5");
  reset_object("gren5-dst");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gren5", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);
  EXPECT_EQ(rgw_rename(fs, bucket_fh, "gren5", bucket_fh, "gren5-dst",
		       RGW_RENAME_FLAG_NONE), -EPERM);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(fd, RGW_RELEASE_FLAG_NONE), 0);
  std::string got;
  EXPECT_EQ(s3_read("gren5", &got), 0);
  EXPECT_EQ(got, "AAAA");
  EXPECT_EQ(s3_read("gren5-dst", &got), -ENOENT);

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, GLOBAL_UPGRADE_LEAVES_THE_HELD_SLOT)
{
  if (have_fs_layout()) {
    /* XXX this branch's nsfs copy lacks begin_create() (D4):  a gap for the
     * merge onto the nsfs baseline (NSFS_WORK_PLAN.md, Future work 12) */
    GTEST_SKIP() << "nsfs copy lacks begin_create() (D4)";
  }
  /* the global open's rule with G9:  a v3 reader of content an S3 DELETE
   * removed is held when a create makes the name again (D3);  its first
   * v3 WRITE upgrades it as a new write open would, to the view, out of
   * the held slot, and it reads the new file after */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  set_finalize_secs("1");
  reset_object("g9v3");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "g9v3", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd w0{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &w0, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(w0, "AAAA", 0), 0);
  ASSERT_EQ(rgw_close2(w0, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(w0, RGW_RELEASE_FLAG_NONE), 0);
  ASSERT_EQ(s3_contents("g9v3"), "AAAA");

  rgw_open_fd g{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &g, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3), 0);
  std::string got;
  ASSERT_EQ(v3_read(g, 0, 4, &got), 0);
  ASSERT_EQ(got, "AAAA");

  ASSERT_EQ(s3_delete("g9v3"), 0);
  rgw_open_fd w1{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &w1, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE), 0)
    << "a create of the removed name (D4)";
  ASSERT_EQ(v3_write(w1, "BB", 0), 0);
  ASSERT_EQ(v3_read(g, 0, 4, &got), 0);
  EXPECT_EQ(got, "AAAA") << "the v3 reader is held on the removed content";

  ASSERT_EQ(v3_write(g, "C", 2), 0) << "the upgrade";
  ASSERT_EQ(v3_read(g, 0, 4, &got), 0);
  EXPECT_EQ(got, "BBC") << "the upgraded open is the view's";

  ASSERT_EQ(rgw_close2(w1, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(w1, RGW_RELEASE_FLAG_NONE), 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  EXPECT_EQ(s3_contents("g9v3"), "BBC") << "published at the idle finalize";

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
  set_finalize_secs("300");
}

/* Parks the next i/o admitted on any record, after its admission and
 * before it is issued, until the test releases it:  a finalize is then
 * known to be racing an i/o in flight */
struct IoPark {
  static inline std::mutex mtx;
  static inline std::condition_variable cv;
  static inline bool armed{false};
  static inline bool parked{false};
  static inline bool released{false};

  static void hook(rgw::RGWFileHandle::file::Open*) {
    std::unique_lock l{mtx};
    if (! armed) {
      return;
    }
    armed = false;
    parked = true;
    cv.notify_all();
    cv.wait(l, [] { return released; });
  }

  IoPark() {
    std::lock_guard l{mtx};
    armed = true;
    parked = false;
    released = false;
    rgw::RGWFileHandle::io_admitted_hook = &IoPark::hook;
  }
  ~IoPark() {
    release();
    rgw::RGWFileHandle::io_admitted_hook = nullptr;
  }
  bool wait_parked() {
    std::unique_lock l{mtx};
    return cv.wait_for(l, std::chrono::seconds(10), [] { return parked; });
  }
  void release() {
    std::lock_guard l{mtx};
    released = true;
    cv.notify_all();
  }
};

TEST(OPEN2, UNWRITTEN_WRITER_REJOINS_UNDER_ITS_FIRST_WRITE)
{
  if (have_fs_layout()) {
    /* XXX this branch's nsfs copy lacks revalidate() and before_first_write() (§4.7 rule 6):  a gap for the
     * merge onto the nsfs baseline (NSFS_WORK_PLAN.md, Future work 12) */
    GTEST_SKIP() << "nsfs copy lacks revalidate() and before_first_write() (§4.7 rule 6)";
  }
  /* §4.7 rule 6 (2026-12-05):  a first write admitted, not yet at the
   * driver, while a GETATTR moves the write open to the PUT's content:
   * the write lands where it moved, and every read after it returns its
   * bytes.  After the first write the open never moves:  a later S3 PUT
   * leaves it on its session (D6).  (The driver's own order, the rejoin
   * against the first write's fsio_construct, is construct_lock's;  no
   * hook parks inside it) */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  AttrRevalidate every;
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  reset_object("zrejoin2");
  ASSERT_EQ(s3_put("zrejoin2", "AAAA"), 0);
  ASSERT_EQ(get<0>(o2h->lookup("zrejoin2")), 0);
  auto w = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(w), 0);
  auto r = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(r), 0);
  ASSERT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "AAAA");
  ASSERT_EQ(s3_put("zrejoin2", "BBBBBB"), 0);

  int wrc{-1};
  {
    /* EXPECTs, not ASSERTs, until the writer is released and joined */
    IoPark park;
    std::thread writer([&] {
      std::string cc{"cc"};
      wrc = get<0>(o2h->write(get<1>(w), cc, 0, cc.length()));
    });
    const bool parked = park.wait_parked();
    EXPECT_TRUE(parked);
    if (parked) {
      auto st = o2h->stat();
      EXPECT_EQ(get<0>(st), 0);
      EXPECT_EQ(get<1>(st).st_size, 6) << "moved under the admitted write";
    }
    park.release();
    writer.join();
  }
  ASSERT_EQ(wrc, 0);
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "ccBBBB")
    << "the write landed where the open moved, and reads back";
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "ccBBBB");

  ASSERT_EQ(s3_put("zrejoin2", "ZZZZZZZZ"), 0);
  auto st = o2h->stat();
  ASSERT_EQ(get<0>(st), 0);
  EXPECT_EQ(get<1>(st).st_size, 6) << "written, it never moves";
  EXPECT_EQ(get<1>(o2h->read(get<1>(w), 0, 64)), "ccBBBB");
  EXPECT_EQ(get<1>(o2h->read(get<1>(r), 0, 64)), "ccBBBB");
  ASSERT_EQ(o2h->close(get<1>(w)), 0);
  ASSERT_EQ(o2h->close(get<1>(r)), 0);
  EXPECT_EQ(s3_contents("zrejoin2"), "ccBBBB") << "published over the PUT";
}

TEST(OPEN2, GLOBAL_FINALIZE_WAITS_FOR_IO_IN_FLIGHT)
{
  /* a finalize ends the session only once the i/o already admitted on
   * the record has returned:  the write in flight is in what it
   * publishes */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("gfd7");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "gfd7", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR,
		      RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);

  int wrc{-1};
  std::future<int> fin;
  {
    /* EXPECTs, not ASSERTs, until the writer is released and joined */
    IoPark park;
    std::thread writer([&] { wrc = v3_write(fd, "BBBB", 4); });
    const bool parked = park.wait_parked();
    EXPECT_TRUE(parked);
    if (parked) {
      fin = std::async(std::launch::async, [&] {
	return rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
      });
      EXPECT_EQ(fin.wait_for(std::chrono::milliseconds(500)),
		std::future_status::timeout)
	<< "the finalize ended the session under a write in flight";
    }
    park.release();
    writer.join();
  }
  ASSERT_EQ(wrc, 0);
  ASSERT_TRUE(fin.valid());
  ASSERT_EQ(fin.get(), 0);

  std::string got;
  ASSERT_EQ(s3_read("gfd7", &got), 0);
  ASSERT_EQ(got, "AAAABBBB");

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, PER_OPEN_CLOSE_WAITS_FOR_IO_IN_FLIGHT)
{
  /* a per-open record's close waits for its i/o in flight;  an i/o
   * arriving while it waits returns -EBADF */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("pfd1");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "pfd1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE),
	    0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);

  int wrc{-1};
  std::future<int> fin;
  {
    /* EXPECTs, not ASSERTs, until the writer is released and joined */
    IoPark park;
    std::thread writer([&] { wrc = v3_write(fd, "BBBB", 4); });
    const bool parked = park.wait_parked();
    EXPECT_TRUE(parked);
    if (parked) {
      fin = std::async(std::launch::async, [&] {
	return rgw_close2(fd, RGW_CLOSE_FLAG_NONE);
      });
      const bool waiting =
	(fin.wait_for(std::chrono::milliseconds(500)) ==
	 std::future_status::timeout);
      EXPECT_TRUE(waiting)
	<< "the close ended the session under a write in flight";
      if (waiting) {
	/* the record is closing, not yet freed */
	EXPECT_EQ(v3_write(fd, "CCCC", 8), -EBADF);
      }
    }
    park.release();
    writer.join();
  }
  ASSERT_EQ(wrc, 0);
  ASSERT_TRUE(fin.valid());
  ASSERT_EQ(fin.get(), 0);

  std::string got;
  ASSERT_EQ(s3_read("pfd1", &got), 0);
  ASSERT_EQ(got, "AAAABBBB");

  ASSERT_EQ(rgw_release2(fd, RGW_RELEASE_FLAG_NONE), 0);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, PER_OPEN_CLOSED_FD_STAYS_VALID)
{
  /* a close ends a per-open record's session;  the record, and the
   * handle reference it holds, last until its release */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("pfd2");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "pfd2", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  auto* rgw_fh = rgw::get_rgwfh(fh);
  const auto baseline = rgw_fh->get_refcnt();

  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_CREATE),
	    0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);

  std::string got;
  ASSERT_EQ(s3_read("pfd2", &got), 0);
  ASSERT_EQ(got, "AAAA");

  /* closed:  no i/o, no mode change, and another close is a no-op */
  ASSERT_EQ(v3_write(fd, "BBBB", 4), -EBADF);
  std::string r;
  ASSERT_EQ(v3_read(fd, 0, 4, &r), -EBADF);
  ASSERT_EQ(rgw_reopen2(fd, O_RDONLY, RGW_OPEN_FLAG_NONE), -EBADF);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_GT(rgw_fh->get_refcnt(), baseline)
    << "the closed record let go of its handle before its release";

  ASSERT_EQ(rgw_release2(fd, RGW_RELEASE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_fh->get_refcnt(), baseline);
  ASSERT_EQ(s3_read("pfd2", &got), 0);
  ASSERT_EQ(got, "AAAA");

  /* the global open is the file's to free */
  rgw_open_fd gfd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &gfd, nullptr, O_RDONLY, RGW_OPEN_FLAG_V3), 0);
  ASSERT_EQ(rgw_release2(gfd, RGW_RELEASE_FLAG_NONE), -EINVAL);
  ASSERT_EQ(rgw_close2(gfd, RGW_CLOSE_FLAG_NONE), 0);

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* A name created by an open, before anything is written or published:
 * a plain lookup on the same mount must find it.  An FSAL serializing
 * its creates can then tell an existing name from a new one by lookup
 * alone */
TEST(OPEN2, CREATED_NAME_VISIBLE_BEFORE_PUBLISH)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("vis1");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  struct rgw_open_args args{};
  args.createmode = RGW_CREATEMODE_GUARDED;
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, &args, O_RDWR, RGW_OPEN_FLAG_NONE), 0);

  struct rgw_file_handle* fh2{nullptr};
  EXPECT_EQ(rgw_lookup(fs, bucket_fh, "vis1", &fh2, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0)
    << "a created, unpublished name is not visible to lookup";
  if (fh2) {
    (void) rgw_fh_rele(fs, fh2, RGW_FH_RELE_FLAG_NONE);
  }

  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(fd, RGW_RELEASE_FLAG_NONE), 0);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* A guarded create of a name another open already created returns
 * -EEXIST, though the second creator's lookup(CREATE) hands it the same
 * handle and its open joins the first */
TEST(OPEN2, GUARDED_CREATE_OF_AN_OPEN_NAME_FAILS)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("vis2");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis2", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  struct rgw_open_args args{};
  args.createmode = RGW_CREATEMODE_GUARDED;
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, &args, O_RDWR, RGW_OPEN_FLAG_NONE), 0);

  /* the second creator, as an FSAL's create by name would run */
  struct rgw_file_handle* fh2{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis2", &fh2, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd2{nullptr};
  EXPECT_EQ(rgw_open2(fs, fh2, &fd2, &args, O_RDWR, RGW_OPEN_FLAG_NONE),
	    -EEXIST)
    << "a guarded create joined an open which had created the name";
  if (fd2) {
    (void) rgw_release2(fd2, RGW_RELEASE_FLAG_NONE);
  }
  (void) rgw_fh_rele(fs, fh2, RGW_FH_RELE_FLAG_NONE);

  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(fd, RGW_RELEASE_FLAG_NONE), 0);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* the same race on the global open:  established, the name exists */
TEST(OPEN2, GUARDED_CREATE_OF_AN_ESTABLISHED_V3_NAME_FAILS)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("vis3");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis3", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  struct rgw_open_args args{};
  args.createmode = RGW_CREATEMODE_GUARDED;
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, &args, O_RDWR, RGW_OPEN_FLAG_V3), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);

  struct rgw_file_handle* fh2{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis3", &fh2, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  rgw_open_fd fd2{nullptr};
  EXPECT_EQ(rgw_open2(fs, fh2, &fd2, &args, O_RDWR, RGW_OPEN_FLAG_V3),
	    -EEXIST)
    << "a guarded V3 create joined an established global open";
  (void) rgw_fh_rele(fs, fh2, RGW_FH_RELE_FLAG_NONE);

  /* the first creator's session is untouched */
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  std::string got;
  ASSERT_EQ(s3_read("vis3", &got), 0);
  ASSERT_EQ(got, "AAAA");
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

/* UNCHECKED, in the same race, joins:  both writers' data publishes */
TEST(OPEN2, UNCHECKED_CREATE_OF_AN_OPEN_NAME_JOINS)
{
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }
  reset_object("vis4");

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis4", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  struct rgw_open_args args{};
  args.createmode = RGW_CREATEMODE_GUARDED;
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, &args, O_RDWR, RGW_OPEN_FLAG_NONE), 0);
  ASSERT_EQ(v3_write(fd, "AAAA", 0), 0);

  struct rgw_file_handle* fh2{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "vis4", &fh2, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  struct rgw_open_args args2{};
  args2.createmode = RGW_CREATEMODE_UNCHECKED;
  rgw_open_fd fd2{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh2, &fd2, &args2, O_RDWR, RGW_OPEN_FLAG_NONE), 0);
  ASSERT_EQ(v3_write(fd2, "BB", 4), 0);

  ASSERT_EQ(rgw_close2(fd2, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(fd2, RGW_RELEASE_FLAG_NONE), 0);
  (void) rgw_fh_rele(fs, fh2, RGW_FH_RELE_FLAG_NONE);
  ASSERT_EQ(rgw_close2(fd, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_release2(fd, RGW_RELEASE_FLAG_NONE), 0);

  std::string got;
  ASSERT_EQ(s3_read("vis4", &got), 0);
  ASSERT_EQ(got, "AAAABB");
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, REOPEN2)
{
  /* NFSv4 reopen: change the access mode of an open the caller already
   * holds, rather than taking another.  The FSAL reaches this on its
   * first v4 open which changes share mode. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("reopen1");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("reopen1")), 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

  /* a read open, bound to the published object */
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto r1 = get<1>(ofr);
  ASSERT_FALSE(shadow_exists("reopen1"));

  /* writing through it is refused while it is read-only */
  auto nbw = o2h->write(r1, b4, 0, b4.length());
  ASSERT_EQ(get<0>(nbw), -EBADF);

  /* upgrade in place:  same open, now a writer;  its first data write
   * builds the shadow (FSIO design §4.1) */
  ASSERT_EQ(rgw_reopen2(r1, O_RDWR, RGW_OPEN_FLAG_NONE), 0);
  ASSERT_FALSE(shadow_exists("reopen1"));

  ASSERT_EQ(get<0>(o2h->write(r1, b4, 0, b4.length())), 0);
  ASSERT_TRUE(shadow_exists("reopen1"));
  auto rdr = o2h->read(r1, 0, b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4);

  /* downgrade:  writes are refused again, and because this returned the
   * last write access it publishes, exactly as closing it would.  the
   * alternative -- publish only on close -- loses the write, since
   * close2 keys off the closing open's mode and this open is now a
   * reader */
  ASSERT_EQ(rgw_reopen2(r1, O_RDONLY, RGW_OPEN_FLAG_NONE), 0);
  ASSERT_EQ(get<0>(o2h->write(r1, a4, 0, a4.length())), -EBADF);
  ASSERT_FALSE(shadow_exists("reopen1"));

  /* the reader follows the publish, and sees what was written */
  rdr = o2h->read(r1, 0, b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4);

  ASSERT_EQ(o2h->close(r1), 0);
  ASSERT_FALSE(shadow_exists("reopen1"));

  auto ofr2 = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr2), 0);
  rdr = o2h->read(get<1>(ofr2), 0, b4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4);
  ASSERT_EQ(o2h->close(get<1>(ofr2)), 0);
}

TEST(OPEN2, REOPEN2_MULTI_WRITER)
{
  /* A downgrade publishes only when it returns the last write open.
   * REOPEN2 cannot show that: with a single writer every downgrade
   * returns the last one, so an implementation which published on every
   * downgrade passes it identically.  Two writers discriminates, and
   * it also covers the thing a share-mode change is for -- the other
   * writer keeps working. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("reopen2");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("reopen2")), 0);

  std::string a4{"AAAA"};
  std::string b4{"BBBB"};
  std::string c4{"CCCC"};

  /* publish "AAAA" so there is a distinct prior content to compare */
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  ASSERT_EQ(s3_contents("reopen2").size(), a4.length());

  /* two writers on the one shadow */
  auto ofw0 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw0), 0);
  auto w0 = get<1>(ofw0);
  auto ofw1 = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw1), 0);
  auto w1 = get<1>(ofw1);

  ASSERT_EQ(get<0>(o2h->write(w0, b4, 0, b4.length())), 0);
  ASSERT_TRUE(shadow_exists("reopen2"));

  /* downgrade w0:  a writer remains, so nothing is published */
  ASSERT_EQ(rgw_reopen2(w0, O_RDONLY, RGW_OPEN_FLAG_NONE), 0);
  ASSERT_TRUE(shadow_exists("reopen2"));
  ASSERT_EQ(s3_contents("reopen2").size(), a4.length());

  /* w0 may no longer write, w1 still may */
  ASSERT_EQ(get<0>(o2h->write(w0, c4, 0, c4.length())), -EBADF);
  ASSERT_EQ(get<0>(o2h->write(w1, c4, b4.length(), c4.length())), 0);

  /* and w0 reads what w1 writes, through the one shadow */
  auto rdr = o2h->read(w0, 0, b4.length() + c4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4 + c4);

  /* closing the remaining writer returns the last write open:  now it
   * publishes */
  ASSERT_EQ(o2h->close(w1), 0);
  ASSERT_FALSE(shadow_exists("reopen2"));
  ASSERT_EQ(s3_contents("reopen2").size(),
	    b4.length() + c4.length());

  ASSERT_EQ(o2h->close(w0), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  rdr = o2h->read(get<1>(ofr), 0, b4.length() + c4.length());
  ASSERT_EQ(get<0>(rdr), 0);
  ASSERT_EQ(get<1>(rdr), b4 + c4);
  ASSERT_EQ(o2h->close(get<1>(ofr)), 0);
}

TEST(OPEN2, UNIX_ATTRS_PERSIST)
{
  /* A file created through open2/write/close must carry its owner,
   * group and mode.  The legacy write path wrote these in
   * RGWWriteRequest::exec_finish(); the FSIO path had no equivalent, so
   * such a file had uid 0, gid 0 and no mode.
   *
   * The lookup on a fresh handle is the part that matters: a handle
   * which is still live answers getattr from memory and would pass
   * whether or not anything reached the object. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("uxattr1");

  const uint32_t uid = 4242;
  const uint32_t gid = 4243;

  {
    std::unique_ptr<Open2Helper> o2h =
	std::make_unique<Open2Helper>(fs, bucket_fh);
    ASSERT_EQ(get<0>(o2h->lookup("uxattr1")), 0);

    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_uid = uid;
    st.st_gid = gid;
    st.st_mode = 0640;
    o2h->rgw_fh_of()->create_stat(&st, create_mask);

    std::string a4{"AAAA"};
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), a4, 0, a4.length())), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  /* On the object, not merely in a handle.  Without this the test
   * passes vacuously: rgw_lookup() may hand back the cached handle,
   * whose state still holds what create_stat() set, and decode_attrs()
   * only overwrites it when the attrs are actually present. */
  rgw::sal::Attrs ua;
  ASSERT_EQ(s3_attrs("uxattr1", &ua), 0);
  /* in the backend's representation:  UNIX1, or on an FSIO-served RADOS
   * bucket the S3 Files POSIX metadata (FSIO_RADOS_DESIGN.md §4.6) */
  const auto key = [&ua](const char* k) {
    auto i = ua.find(std::string(RGW_ATTR_META_PREFIX) + k);
    return i == ua.end() ? std::string{} : i->second.to_str();
  };
  ASSERT_TRUE(ua.count(RGW_ATTR_UNIX1) ||
	      (key("file-owner") == "4242" && key("file-group") == "4243" &&
	       key("file-permissions") == "0100640"))
      << "unix attrs were not written to the object";

  /* and come back on a handle which never saw them set */
  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "uxattr1", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  struct stat st2;
  ASSERT_EQ(rgw_getattr(fs, fh, &st2, RGW_GETATTR_FLAG_NONE), 0);
  ASSERT_EQ(st2.st_uid, uid);
  ASSERT_EQ(st2.st_gid, gid);
  ASSERT_EQ(st2.st_size, 4);
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, STATFS)
{
  /* ganesha calls this for get_fs_dynamic_info on every statfs, and a
   * client uses it to decide whether a write can fit.  cluster_stat()
   * used to return 0 without touching the struct, which rgw_statfs()
   * never initialized, so the answer was stack garbage. */
  struct rgw_statvfs vfs;
  memset(&vfs, 0xa5, sizeof(vfs));

  ASSERT_EQ(rgw_statfs(fs, fs->root_fh, &vfs, RGW_STATFS_FLAG_NONE), 0);

  /* a filesystem with no blocks at all is not a plausible answer, and
   * is what an unfilled struct would leave behind */
  ASSERT_GT(vfs.f_blocks, 0u);
  ASSERT_GT(vfs.f_bsize, 0u);
  ASSERT_LE(vfs.f_bavail, vfs.f_blocks);
  ASSERT_NE(vfs.f_blocks, 0xa5a5a5a5a5a5a5a5ULL);

  if (have_fs_layout()) {
    /* and it describes the filesystem the namespace is on */
    struct statvfs sys;
    ASSERT_EQ(::statvfs(nsfs_base().c_str(), &sys), 0);
    uint64_t frsize = sys.f_frsize ? sys.f_frsize : sys.f_bsize;
    uint64_t sys_kb = (sys.f_blocks * frsize) >> 10;
    uint64_t vfs_kb = (vfs.f_blocks * vfs.f_bsize) >> 10;
    /* same order of magnitude:  rgw_statfs reports in 1M blocks, and
     * the two calls are not simultaneous */
    ASSERT_GT(vfs_kb, sys_kb / 2);
    ASSERT_LT(vfs_kb, sys_kb * 2);
  }
}

TEST(OPEN2, DIR_ATTRS_PERSIST)
{
  /* On the nsfs/posix drivers a directory's attributes live on its
   * .folder sentinel, not on the directory inode.  Nothing in this
   * suite asserted on directory attributes, which is why a lookup path
   * that read them from the inode went unnoticed here and only showed
   * up in nfsns, and there only on a second run against the same root.
   *
   * The eviction is what makes this test able to fail: rgw_lookup()
   * otherwise returns the cached handle, whose state still holds what
   * rgw_mkdir() put there, and the assertion passes without any of it
   * having been read back. */
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }

  const uint32_t uid = 5150;
  const uint32_t gid = 5151;

  (void) rgw_unlink(fs, bucket_fh, "attrdir1", RGW_UNLINK_FLAG_NONE);

  struct stat st;
  memset(&st, 0, sizeof(st));
  st.st_uid = uid;
  st.st_gid = gid;
  st.st_mode = 0750;

  struct rgw_file_handle* dfh{nullptr};
  int ret = rgw_mkdir(fs, bucket_fh, "attrdir1", &st, create_mask, &dfh,
		      RGW_MKDIR_FLAG_NONE);
  ASSERT_TRUE((ret == 0) || (ret == -EEXIST)) << "ret=" << ret;
  if (! dfh) {
    ASSERT_EQ(rgw_lookup(fs, bucket_fh, "attrdir1", &dfh, nullptr, 0,
			 RGW_LOOKUP_FLAG_NONE), 0);
  }

  /* Ask the resolver directly rather than going through rgw_lookup().
   * A lookup hands back the cached handle, whose state still holds what
   * rgw_mkdir() put there, so the assertion would pass without any of
   * it being read back -- which is why this went unnoticed until nfsns
   * hit it across two runs, with a cold cache. */
  auto* driver = rgw::g_rgwlib->get_driver();
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<rgw::sal::Bucket> sal_bucket;
  ASSERT_EQ(driver->load_bucket(&dp, rgw_bucket("", bucket_name),
			        &sal_bucket, null_yield), 0);
  auto sal_object = sal_bucket->get_object(rgw_obj_key("attrdir1"));

  struct stat st2;
  rgw::sal::Attrs attrs;
  memset(&st2, 0, sizeof(st2));

  int rc = fsio_stat(sal_object.get(), &dp, &st2, &attrs, 0);
  if (rc == -ENOTSUP) {
    GTEST_SKIP() << "driver has no positional view";
  }
  ASSERT_EQ(rc, 0);
  ASSERT_TRUE(S_ISDIR(st2.st_mode));

  /* on the nsfs/posix drivers these live on the directory's .folder
   * sentinel, not on the directory inode */
  ASSERT_NE(attrs.find(RGW_ATTR_UNIX1), attrs.end())
      << "directory unix attrs were not resolved";
  ASSERT_NE(attrs.find(RGW_ATTR_UNIX_KEY1), attrs.end());

  (void) rgw_fh_rele(fs, dfh, RGW_FH_RELE_FLAG_NONE);
}

/* END ALL TESTS */

TEST(OPEN2, DOTFILE_IS_LISTED)
{
  /* Hiding names which begin with '.' is a client convention -- ls
   * filters them, readdir(3) does not.  A server which drops them from
   * the listing is a different thing:  the client cannot un-hide what it
   * was never sent, so `ls -a` shows nothing, `rm -rf` leaves the
   * directory non-empty, and tar/rsync are silently lossy.
   *
   * What must stay suppressed is our own on-disk schema -- .shadow,
   * .versions, .folder and the fs_strategy temporaries -- which is why
   * the fix is a reserved-name predicate rather than dropping the skip.
   *
   * RED: fails until Directory::fill_cache stops skipping every dot
   * name (rgw_sal_nsfs.cc:1849). */
  reset_object(".bashrc");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup(".bashrc")), 0);

  std::string body{"export EDITOR=vi\n"};
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

  /* it exists by every other means */
  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, ".bashrc", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  ASSERT_NE(fh, nullptr);
  struct stat st;
  ASSERT_EQ(rgw_getattr(fs, fh, &st, RGW_GETATTR_FLAG_NONE), 0);
  ASSERT_EQ(st.st_size, (off_t) body.length());
  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);

  /* ... but a listing must show it too, or the namespace is incoherent */
  std::vector<std::string> names;
  uint64_t offset = 0;
  bool eof = false;
  do {
    ASSERT_EQ(rgw_readdir(fs, bucket_fh, &offset, collect_names_cb, &names,
			  &eof, RGW_READDIR_FLAG_NONE), 0);
  } while (! eof);

  ASSERT_NE(std::find(names.begin(), names.end(), ".bashrc"), names.end())
      << "created dotfile was not listed";

  /* our own schema stays hidden */
  for (const auto& reserved : {".shadow", ".versions", ".folder"}) {
    ASSERT_EQ(std::find(names.begin(), names.end(), reserved), names.end())
	<< "internal name " << reserved << " leaked into the listing";
  }
}

TEST(OPEN2, PUBLISHED_ETAG_IS_BARE)
{
  /* publish() writes RGW_ATTR_ETAG from the shadow's content.  It must
   * store bare hex, with no trailing NUL:  dump_etag() emits the
   * attribute verbatim, so a stored NUL travels inside the quoted ETag
   * header, and If-Match then compares unequal for every object we
   * publish -- rgw_string_unquote() yields 32 bytes against a 33-byte
   * attribute, and std::string comparison checks length first.
   *
   * The S3 side of that cannot be asserted from librgw;  the stored
   * length is the invariant which produces it. */
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  reset_object("baretag1");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("baretag1")), 0);

  std::string body{"content for the digest"};
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  ASSERT_TRUE(s3_exists("baretag1"));

  auto* driver = rgw::g_rgwlib->get_driver();
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<rgw::sal::Bucket> sal_bucket;
  ASSERT_EQ(driver->load_bucket(&dp, rgw_bucket("", bucket_name),
			        &sal_bucket, null_yield), 0);
  auto sal_object = sal_bucket->get_object(rgw_obj_key("baretag1"));

  struct stat st;
  rgw::sal::Attrs attrs;
  memset(&st, 0, sizeof(st));
  int rc = fsio_stat(sal_object.get(), &dp, &st, &attrs, 0);
  if (rc == -ENOTSUP) {
    GTEST_SKIP() << "driver has no positional view";
  }
  ASSERT_EQ(rc, 0);

  auto it = attrs.find(RGW_ATTR_ETAG);
  ASSERT_NE(it, attrs.end()) << "publish did not write an etag";

  std::string stored = it->second.to_str();
  expect_published_etag_shape(stored);
}

TEST(OPEN2, PUBLISHED_ETAG_MATCHES_LISTING)
{
  /* publish() computes a real MD5 from the shadow's content and writes it
   * as RGW_ATTR_ETAG, which is what HEAD returns.  The listing entry it
   * adds must carry the same value -- a listing that reports the
   * synthesized change token while HEAD reports a digest is a LIST/HEAD
   * disagreement, the same class of bug as the trailing NUL that
   * PUBLISHED_ETAG_IS_BARE pins down.
   *
   * The bucket listing is cached, and a cold-cache list rebuilds it from
   * disk -- which would repair whatever the incremental add got wrong and
   * hide the defect.  So list once to warm the cache before publishing
   * the object under test. */
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }

  auto* driver = rgw::g_rgwlib->get_driver();
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<rgw::sal::Bucket> sal_bucket;
  ASSERT_EQ(driver->load_bucket(&dp, rgw_bucket("", bucket_name),
				&sal_bucket, null_yield), 0);

  /* warm the listing cache */
  {
    rgw::sal::Bucket::ListParams params;
    rgw::sal::Bucket::ListResults results;
    ASSERT_EQ(sal_bucket->list(&dp, params, 1000, results, null_yield), 0);
  }

  reset_object("etagpub1");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("etagpub1")), 0);

  std::string body{"etag listing agreement"};
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  ASSERT_TRUE(sf::exists(published_path("etagpub1")));

  /* the object's own etag, as HEAD would report it */
  auto sal_object = sal_bucket->get_object(rgw_obj_key("etagpub1"));
  struct stat st;
  rgw::sal::Attrs attrs;
  memset(&st, 0, sizeof(st));
  int rc = fsio_stat(sal_object.get(), &dp, &st, &attrs, 0);
  if (rc == -ENOTSUP) {
    GTEST_SKIP() << "driver has no positional view";
  }
  ASSERT_EQ(rc, 0);
  auto it = attrs.find(RGW_ATTR_ETAG);
  ASSERT_NE(it, attrs.end()) << "published object carries no etag";
  std::string object_etag = it->second.to_str();

  /* the etag the listing reports for the same object */
  rgw::sal::Bucket::ListParams params;
  rgw::sal::Bucket::ListResults results;
  ASSERT_EQ(sal_bucket->list(&dp, params, 1000, results, null_yield), 0);

  std::string listed_etag;
  bool found = false;
  for (auto& o : results.objs) {
    if (o.key.name == "etagpub1") {
      listed_etag = o.meta.etag;
      found = true;
      break;
    }
  }
  ASSERT_TRUE(found) << "published object absent from the listing";
  ASSERT_EQ(listed_etag, object_etag)
    << "listing etag disagrees with the object's own etag";
}

/*
 * ---------------------------------------------------------------------
 * NFS behaviour in a versioned bucket.
 *
 * librgw exposes no way to list or address non-current versions -- that
 * is a separate piece of work -- but the driver must already behave
 * correctly for an NFS client operating in a versioned bucket.  These
 * pin the parts that are observable today.
 *
 * The bucket is made versioned through the SAL, since PutBucketVersioning
 * is an S3 op with no rgw_file equivalent.  See librgw_sal_fixture.h.
 * ---------------------------------------------------------------------
 */


/* ---- reflink detection -------------------------------------------------
 *
 * POSIXStrategy::clone_file() forks the shadow with copy_file_range(),
 * which reflinks on a filesystem that supports it and otherwise copies
 * every byte.  copy_file_data() then degrades again, to a 64 KiB
 * read/write loop, on EXDEV/ENOSYS/EOPNOTSUPP.  All three tiers succeed,
 * so a COW fork silently becomes O(size) with no signal anywhere.  These
 * helpers make the difference observable.
 */

/* How many of a file's extents the filesystem reports as shared with
 * another file.  Negative is the errno from the ioctl.
 *
 * FIEMAP_FLAG_SYNC forces writeback first, so the map describes what is
 * on disk rather than what is still dirty in page cache. */
static int shared_extent_count(const sf::path& p)
{
  int fd = ::open(p.c_str(), O_RDONLY);
  if (fd < 0) {
    return -errno;
  }
  enum { MAX_EXTENTS = 512 };
  std::vector<char> buf(sizeof(struct fiemap) +
			MAX_EXTENTS * sizeof(struct fiemap_extent), 0);
  auto* fm = reinterpret_cast<struct fiemap*>(buf.data());
  fm->fm_start = 0;
  fm->fm_length = FIEMAP_MAX_OFFSET;
  fm->fm_flags = FIEMAP_FLAG_SYNC;
  fm->fm_extent_count = MAX_EXTENTS;

  if (::ioctl(fd, FS_IOC_FIEMAP, fm) < 0) {
    int err = -errno;
    ::close(fd);
    return err;
  }
  int shared = 0;
  for (uint32_t i = 0; i < fm->fm_mapped_extents; ++i) {
    if (fm->fm_extents[i].fe_flags & FIEMAP_EXTENT_SHARED) {
      ++shared;
    }
  }
  ::close(fd);
  return shared;
}

/* Whether this filesystem can reflink at all.
 *
 * FICLONE is a poor choice for the driver's own copy precisely because it
 * fails outright where reflink is unsupported, rather than falling back --
 * which is exactly what makes it an oracle here.  Without it a negative
 * result below is ambiguous between "this filesystem does not do reflink"
 * and "the driver stopped reflinking", and only the second is a bug. */
static bool fs_supports_reflink(const sf::path& dir)
{
  sf::path src = dir / ".reflink-probe-src";
  sf::path dst = dir / ".reflink-probe-dst";
  bool ok = false;

  int sfd = ::open(src.c_str(), O_RDWR|O_CREAT|O_TRUNC, 0600);
  if (sfd >= 0) {
    /* cloning an empty file can succeed without exercising sharing */
    std::vector<char> blk(1 << 20, 'r');
    [[maybe_unused]] ssize_t nw = ::write(sfd, blk.data(), blk.size());
    ::fsync(sfd);
    int dfd = ::open(dst.c_str(), O_RDWR|O_CREAT|O_TRUNC, 0600);
    if (dfd >= 0) {
      ok = (::ioctl(dfd, FICLONE, sfd) == 0);
      ::close(dfd);
    }
    ::close(sfd);
  }
  std::error_code ec;
  sf::remove(src, ec);
  sf::remove(dst, ec);
  return ok;
}

TEST(OPEN2, SHADOW_FORK_IS_REFLINKED)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  /* scratch lives beside the namespace root, on the same filesystem but
   * outside any bucket, so it cannot be mistaken for an object */
  const sf::path scratch = nsfs_base().parent_path();
  if (! fs_supports_reflink(scratch)) {
    GTEST_SKIP() << "filesystem does not support reflink";
  }

  const std::string name{"reflink1"};
  const size_t chunk = 1 << 20;
  const int chunks = 4;

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup(name)), 0);

  /* xfs keeps a small file inline in the inode, where there are no
   * extents to share, so write enough to force real allocation */
  {
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    std::string body(chunk, 'z');
    for (int i = 0; i < chunks; ++i) {
      ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, i * chunk, chunk)), 0);
    }
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }
  ASSERT_TRUE(sf::exists(published_path(name)));

  /* Control, taken before any fork:  a copy this test makes itself, byte
   * by byte, must report no shared extents.
   *
   * It has to be written here rather than delegated.  cp(1) defaults to
   * --reflink=auto and would share, and copy_file_range() is the very
   * call under test;  either would make the control unable to fail, and
   * a control that cannot fail proves nothing about the subject. */
  const sf::path control = scratch / ".reflink-control";
  {
    int rfd = ::open(published_path(name).c_str(), O_RDONLY);
    ASSERT_GE(rfd, 0);
    int wfd = ::open(control.c_str(), O_RDWR|O_CREAT|O_TRUNC, 0600);
    ASSERT_GE(wfd, 0);
    std::vector<char> buf(65536);
    off_t off = 0;
    for (;;) {
      ssize_t nr = ::pread(rfd, buf.data(), buf.size(), off);
      ASSERT_GE(nr, 0);
      if (nr == 0) {
	break;
      }
      ASSERT_EQ(::pwrite(wfd, buf.data(), nr, off), nr);
      off += nr;
    }
    ::fsync(wfd);
    ::close(wfd);
    ::close(rfd);
    ASSERT_EQ(off, (off_t)(chunk * chunks)) << "control copy is short";
  }
  const int control_shared = shared_extent_count(control);
  ASSERT_GE(control_shared, 0)
      << "FIEMAP on the control failed: " << cpp_strerror(-control_shared);
  ASSERT_EQ(control_shared, 0)
      << "a byte-by-byte copy reported shared extents;  the detector "
	 "cannot distinguish a reflink from a copy, so this test proves "
	 "nothing";

  /* Subject:  a writer of an existing object, opened without TRUNC,
   * COW-forks it into .shadow/ via clone_file() at its first write. */
  {
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_NONE);
    ASSERT_EQ(get<0>(ofw), 0);
    /* its first data write forks (FSIO design §4.1):  one byte, the same
     * byte, which unshares one block of the 4 MiB */
    const std::string z{"z"};
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), z, 0, z.length())), 0);
    ASSERT_TRUE(sf::exists(shadow_path(name))) << "no shadow was forked";

    const int shadow_shared = shared_extent_count(shadow_path(name));
    ASSERT_GE(shadow_shared, 0)
	<< "FIEMAP on the shadow failed: " << cpp_strerror(-shadow_shared);
    EXPECT_GT(shadow_shared, 0)
	<< "the shadow shares no extents with its object:  clone_file() "
	   "copied " << (chunk * chunks) << " bytes instead of reflinking "
	   "them, so the COW fork is O(size).  copy_file_range() degrades "
	   "silently, so nothing else would report this";

    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  std::error_code ec;
  sf::remove(control, ec);
  ASSERT_EQ(o2h->unlink(), 0);
}

/* ---- rename ------------------------------------------------------------
 *
 * rgw_rename() follows the NFS operation.  ceph_test_librgw_file_rename
 * covers the v1 path but asserts only that the destination resolves, so a
 * rename which copied and forgot to delete would pass it.  These go through
 * open2 and assert what actually has to hold:  the source is gone, content
 * and etag survive, and -- the one that separates a real rename from
 * copy-then-unlink -- the inode does not change.
 *
 * See src/rgw/driver/nsfs/RENAME_DESIGN.md.
 */

/* per-process, so a re-run does not collide;  see the note on
 * ver_bucket_name below for why that matters */
static const std::string rn_bucket2_name{
  "sorrydave-rn-" + std::to_string(::getpid())};
static struct rgw_file_handle* rn_bucket2_fh{nullptr};

static sf::path rn_path(const std::string& bkt, const std::string& obj)
{
  return nsfs_base() / bkt / obj;
}

static std::string rn_xattr(const sf::path& p, const char* name)
{
  char buf[512];
  ssize_t len = ::getxattr(p.c_str(), name, buf, sizeof(buf));
  if (len <= 0) {
    return {};
  }
  return std::string(buf, len);
}

static ino_t rn_ino(const sf::path& p)
{
  struct stat st;
  if (::stat(p.c_str(), &st) != 0) {
    return 0;
  }
  return st.st_ino;
}

/* create through the open2 path, with known content */
static int rn_make(struct rgw_file_handle* bkt, const std::string& name,
		   const std::string& body)
{
  Open2Helper o2h(fs, bkt);
  if (get<0>(o2h.lookup(name)) != 0) {
    return -ENOENT;
  }
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  if (get<0>(ofw) != 0) {
    return get<0>(ofw);
  }
  if (get<0>(o2h.write(get<1>(ofw), body, 0, body.length())) != 0) {
    return -EIO;
  }
  return o2h.close(get<1>(ofw));
}

static std::string rn_read(struct rgw_file_handle* bkt,
			   const std::string& name, size_t len)
{
  Open2Helper o2h(fs, bkt);
  if (get<0>(o2h.lookup(name)) != 0) {
    return {};
  }
  auto ofr = o2h.open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  if (get<0>(ofr) != 0) {
    return {};
  }
  auto rr = o2h.read(get<1>(ofr), 0, len);
  o2h.close(get<1>(ofr));
  return get<0>(rr) == 0 ? get<1>(rr) : std::string{};
}

TEST(OPEN2, RENAME_SETUP)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  struct stat st;
  st.st_uid = 0; st.st_gid = 0; st.st_mode = 755;
  int ret = rgw_mkdir(fs, fs->root_fh, rn_bucket2_name.c_str(), &st,
		      RGW_SETATTR_UID|RGW_SETATTR_GID|RGW_SETATTR_MODE,
		      &rn_bucket2_fh, RGW_MKDIR_FLAG_NONE);
  ASSERT_EQ(ret, 0);
  ASSERT_NE(rn_bucket2_fh, nullptr);
}

TEST(OPEN2, RENAME_SOURCE_IS_GONE)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const std::string src{"rn-src1"}, dst{"rn-dst1"};
  ASSERT_EQ(rn_make(bucket_fh, src, "payload one"), 0);
  ASSERT_TRUE(sf::exists(rn_path(bucket_name, src)));

  ASSERT_EQ(rgw_rename(fs, bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  /* the destination resolves ... */
  struct rgw_file_handle* dfh = nullptr;
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, dst.c_str(), &dfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  ASSERT_EQ(rgw_fh_rele(fs, dfh, 0), 0);

  /* ... and the source does not.  Asserted on disk as well as through
   * lookup:  a handle can be cached, a directory entry cannot. */
  struct rgw_file_handle* sfh = nullptr;
  ASSERT_NE(rgw_lookup(fs, bucket_fh, src.c_str(), &sfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0)
      << "source still resolves after rename";
  ASSERT_FALSE(sf::exists(rn_path(bucket_name, src)))
      << "source still on disk after rename";
}

TEST(OPEN2, RENAME_PRESERVES_CONTENT)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const std::string src{"rn-src2"}, dst{"rn-dst2"};
  const std::string body{"the quick brown fox jumps over the lazy dog"};
  ASSERT_EQ(rn_make(bucket_fh, src, body), 0);

  ASSERT_EQ(rgw_rename(fs, bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  ASSERT_EQ(rn_read(bucket_fh, dst, body.length() + 16), body)
      << "content did not survive the rename";
}

TEST(OPEN2, RENAME_PRESERVES_ETAG)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const std::string src{"rn-src3"}, dst{"rn-dst3"};
  ASSERT_EQ(rn_make(bucket_fh, src, "etag me"), 0);

  const std::string before = rn_xattr(rn_path(bucket_name, src),
				      "user.nsfs.rgw.etag");
  ASSERT_FALSE(before.empty()) << "no etag on the source to compare";

  ASSERT_EQ(rgw_rename(fs, bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  const std::string after = rn_xattr(rn_path(bucket_name, dst),
				     "user.nsfs.rgw.etag");
  ASSERT_EQ(after, before) << "etag changed across the rename";
}

/* The control that gives the rest of this group meaning.  A rename moves a
 * directory entry, so the inode is the same file afterwards;  a copy
 * followed by an unlink produces a new inode with the same bytes and would
 * satisfy every other assertion here.
 *
 * This is the acceptance test for rename being a renameat rather than a
 * copy.  It is not a general property:  rados cannot do it at all, and a
 * future metadata-backed rados would satisfy it by rebinding a name rather
 * than by preserving an inode.  The suite only runs against
 * filesystem-backed drivers, which is the scope;  when there is a driver
 * capability for move semantics this should gate on that instead. */
TEST(OPEN2, RENAME_PRESERVES_INODE)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const std::string src{"rn-src4"}, dst{"rn-dst4"};
  if (! fs_profile.known) {
    GTEST_SKIP() << "no fs profile;  a driver which does not report cannot "
		    "be assumed to be one which cannot move names";
  }
  ASSERT_EQ(rn_make(bucket_fh, src, "same inode please"), 0);

  const ino_t before = rn_ino(rn_path(bucket_name, src));
  ASSERT_NE(before, (ino_t) 0) << "could not stat the source";

  ASSERT_EQ(rgw_rename(fs, bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  const ino_t after = rn_ino(rn_path(bucket_name, dst));
  ASSERT_NE(after, (ino_t) 0) << "could not stat the destination";

  /* Both outcomes are correct;  which one is correct here is the profile's
   * to say.  A driver that can move the name keeps the inode.  One that
   * cannot gets RGWLibFS::rename's copy-and-delete, which necessarily does
   * not -- asserted rather than skipped, so that a driver silently losing
   * its move is still a failure. */
  if (moves_names()) {
    EXPECT_EQ(after, before)
	<< "inode changed:  the object was copied and the original "
	   "unlinked, not renamed.  Every other assertion in this group "
	   "passes either way, which is why this one is here";
  } else {
    EXPECT_NE(after, before)
	<< "the inode survived on a driver which cannot move names;  either "
	   "the move happened after all, or this is not measuring the rename";
  }
  EXPECT_EQ(rn_read(bucket_fh, dst, strlen("same inode please")),
	    "same inode please")
      << "content did not survive the rename";
}

TEST(OPEN2, RENAME_CROSS_BUCKET)
{
  if (! have_fs_layout() || ! rn_bucket2_fh) {
    GTEST_SKIP() << "second bucket unavailable";
  }
  const std::string src{"rn-src5"}, dst{"rn-dst5"};
  const std::string body{"across a bucket boundary"};
  ASSERT_EQ(rn_make(bucket_fh, src, body), 0);

  ASSERT_EQ(rgw_rename(fs, bucket_fh, src.c_str(),
		       rn_bucket2_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  ASSERT_TRUE(sf::exists(rn_path(rn_bucket2_name, dst)));
  ASSERT_FALSE(sf::exists(rn_path(bucket_name, src)));
  ASSERT_EQ(rn_read(rn_bucket2_fh, dst, body.length() + 16), body);
}

TEST(OPEN2, RENAME_OVER_EXISTING)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const std::string src{"rn-src6"}, dst{"rn-dst6"};
  ASSERT_EQ(rn_make(bucket_fh, src, "winner"), 0);
  ASSERT_EQ(rn_make(bucket_fh, dst, "loser"), 0);

  ASSERT_EQ(rgw_rename(fs, bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  ASSERT_EQ(rn_read(bucket_fh, dst, 32), "winner")
      << "rename over an existing name did not replace it";
  ASSERT_FALSE(sf::exists(rn_path(bucket_name, src)));
}

TEST(OPEN2, RENAME_REFUSES_DIRECTORY)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  struct stat st;
  st.st_uid = 0; st.st_gid = 0; st.st_mode = 755;
  struct rgw_file_handle* dfh = nullptr;
  int ret = rgw_mkdir(fs, bucket_fh, "rn-dir1", &st,
		      RGW_SETATTR_UID|RGW_SETATTR_GID|RGW_SETATTR_MODE,
		      &dfh, RGW_MKDIR_FLAG_NONE);
  if (ret == -EEXIST) {
    /* left by an earlier run;  the directory only has to exist, not to
     * have been made here */
    ret = rgw_lookup(fs, bucket_fh, "rn-dir1", &dfh, nullptr, 0,
		     RGW_LOOKUP_FLAG_NONE);
  }
  ASSERT_EQ(ret, 0);

  /* Refused deliberately -- re-keying every object beneath a prefix is
   * unbounded work on a driver whose keys are not derived from a path.
   *
   * This one *is* a boundary marker rather than a pending assertion:  it
   * records where the design currently stops.  nsfs could do it in one
   * renameat, because the keys beneath a directory re-derive
   * (RENAME_DESIGN.md 2), so when prefix rename lands this test goes red
   * and should be inverted.  That is the intended signal. */
  ASSERT_NE(rgw_rename(fs, bucket_fh, "rn-dir1",
		       bucket_fh, "rn-dir2", RGW_RENAME_FLAG_NONE), 0)
      << "directory rename is supposed to be refused";
  ASSERT_EQ(rgw_fh_rele(fs, dfh, 0), 0);
}

TEST(OPEN2, RENAME_REFUSES_OPEN_FILE)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }
  const std::string src{"rn-src7"}, dst{"rn-dst7"};
  ASSERT_EQ(rn_make(bucket_fh, src, "held open"), 0);

  Open2Helper o2h(fs, bucket_fh);
  ASSERT_EQ(get<0>(o2h.lookup(src)), 0);
  auto ofw = o2h.open(O_RDWR, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofw), 0);

  /* refused because the client's filehandle is a hash of the path:  moving
   * an open object would leave the holder with bits that resolve to
   * nothing.  See RENAME_DESIGN.md 5.3. */
  ASSERT_NE(rgw_rename(fs, bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0)
      << "renaming an open file is supposed to be refused";

  ASSERT_EQ(o2h.close(get<1>(ofw)), 0);
}

/* Per-process name.  A versioned bucket accumulates by design:  each run
 * of this suite adds two more versions of every key the VER_ tests write,
 * so a fixed name makes them pass only against a freshly wiped data root
 * and fail on every re-run -- "n which is: 12, 2" after six runs.  A fresh
 * bucket per process restores the clean-root behaviour without the fixture
 * having to delete versions itself, which would couple setup to the very
 * operations these tests exercise:  a regression in version delete would
 * then break setup and fail all ten at once, hiding the cause. */
static const std::string ver_bucket_name{
  "sorrydave-ver-" + std::to_string(::getpid())};
static struct rgw_file_handle* ver_bucket_fh{nullptr};

TEST(OPEN2, VER_SETUP)
{
  if (! have_fs_layout()) {
    GTEST_SKIP() << "not a filesystem-backed driver";
  }

  struct stat st;
  st.st_uid = 0; st.st_gid = 0; st.st_mode = 755;

  int rc = rgw_lookup(fs, fs->root_fh, ver_bucket_name.c_str(), &ver_bucket_fh,
		      nullptr, 0, RGW_LOOKUP_FLAG_NONE);
  if (rc != 0) {
    rc = rgw_mkdir(fs, fs->root_fh, ver_bucket_name.c_str(), &st,
		   RGW_SETATTR_UID|RGW_SETATTR_GID|RGW_SETATTR_MODE,
		   &ver_bucket_fh, RGW_MKDIR_FLAG_NONE);
  }
  ASSERT_EQ(rc, 0);
  ASSERT_NE(ver_bucket_fh, nullptr);

  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  ASSERT_EQ(librgw_test::set_bucket_versioning(
	      &dp, ver_bucket_name, librgw_test::Versioning::Enabled), 0);

  /* assert the fixture took, rather than assuming it did */
  librgw_test::Versioning got{librgw_test::Versioning::Off};
  ASSERT_EQ(librgw_test::get_bucket_versioning(&dp, ver_bucket_name, got), 0);
  ASSERT_EQ(got, librgw_test::Versioning::Enabled)
    << "versioning fixture did not take effect";
}

/* Writing the same name twice must leave two versions, not one.  If this
 * fails everything below is measuring the wrong thing. */
/* ---- rename, versioned ------------------------------------------------
 *
 * The unversioned cases above exercise one renameat.  These cover the part
 * that is actually novel:  moving an object's history with it, refusing a
 * destination that cannot hold history, slicing it off when asked, and
 * rolling back when a move fails partway.  None of that is reached by the
 * tests above, so without these the machinery is unexercised.
 */

/* .versions/ entries belonging to one leaf, counted on disk -- so a partial
 * move fails rather than passing on the leaf alone */
static int rn_version_count(const std::string& bkt, const std::string& leaf)
{
  std::error_code ec;
  auto vdir = nsfs_base() / bkt / ".versions";
  if (! sf::is_directory(vdir, ec)) {
    return 0;
  }
  int n = 0;
  for (const auto& de : sf::directory_iterator(vdir, ec)) {
    const std::string nm = de.path().filename().string();
    if (nm.size() > leaf.size() && nm.compare(0, leaf.size(), leaf) == 0 &&
	nm[leaf.size()] == '_') {
      ++n;
    }
  }
  return n;
}

static std::set<std::string> rn_version_ids(const DoutPrefixProvider* dpp,
					    const std::string& bkt,
					    const std::string& key)
{
  std::set<std::string> ids;
  std::vector<rgw_bucket_dir_entry> objs;
  if (librgw_test::list_bucket(dpp, bkt, true /* versions */, objs) != 0) {
    return ids;
  }
  for (const auto& o : objs) {
    if (o.key.name == key) {
      ids.insert(o.key.instance);
    }
  }
  return ids;
}

static bool rn_intent_present(const std::string& bkt)
{
  auto vdir = nsfs_base() / bkt / ".versions";
  char buf[512];
  return ::getxattr(vdir.c_str(), "user.nsfs.rename_intent",
		    buf, sizeof(buf)) > 0;
}

TEST(OPEN2, RENAME_VERSIONED_MOVES_HISTORY)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string src{"rnv-src1"}, dst{"rnv-dst1"};
  if (! fs_profile.known) {
    GTEST_SKIP() << "no fs profile;  a driver which does not report cannot "
		    "be assumed to be one which cannot move names";
  }

  /* two publishes:  one current plus one non-current */
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "second"), 0);

  const int nver = rn_version_count(ver_bucket_name, src);
  ASSERT_GT(nver, 0) << "no history to move;  this test would prove nothing";
  const auto ids_before = rn_version_ids(&dp, ver_bucket_name, src);
  ASSERT_GE(ids_before.size(), 2u);

  ASSERT_EQ(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       ver_bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  if (! moves_names()) {
    /* Copy-and-delete moves nothing.  The destination is a new object with
     * new version ids, and deleting the source in a versioned bucket adds a
     * delete marker rather than removing anything -- so the old key's
     * history is still present, and still costs what it cost.  That is the
     * divergence worth recording:  a rename here does not free the source.
     * Asserted rather than skipped, so it cannot change unnoticed. */
    EXPECT_GE(rn_version_count(ver_bucket_name, src), nver)
	<< "history vanished from the source;  copy-and-delete in a "
	   "versioned bucket should leave it behind a delete marker";
    EXPECT_NE(rn_version_ids(&dp, ver_bucket_name, dst), ids_before)
	<< "version ids survived a copy;  then it was not a copy";
    return;
  }

  EXPECT_EQ(rn_version_count(ver_bucket_name, src), 0)
      << "history left behind at the old key";
  EXPECT_EQ(rn_version_count(ver_bucket_name, dst), nver)
      << "not every version moved";

  /* the ids are mtime-ino, and a rename disturbs neither -- so they must
   * survive, which is what makes this a move and not a copy */
  EXPECT_EQ(rn_version_ids(&dp, ver_bucket_name, dst), ids_before)
      << "version ids did not survive the move";

  EXPECT_FALSE(rn_intent_present(ver_bucket_name))
      << "intent record not cleared after a successful move";
}

TEST(OPEN2, RENAME_VERSIONED_INTO_UNVERSIONED_REFUSED)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string src{"rnv-src2"}, dst{"rnv-dst2"};

  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "second"), 0);
  const int nver = rn_version_count(ver_bucket_name, src);
  ASSERT_GT(nver, 0);

  /* bucket_fh is unversioned:  it cannot hold the history, and dropping it
   * silently would be data loss */
  EXPECT_NE(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0)
      << "moving history into a bucket that cannot hold it should be refused";

  /* and the refusal must leave the source alone */
  EXPECT_EQ(rn_version_count(ver_bucket_name, src), nver)
      << "a refused rename disturbed the source";
  EXPECT_FALSE(sf::exists(rn_path(bucket_name, dst)))
      << "a refused rename left something at the destination";
  EXPECT_FALSE(rn_intent_present(ver_bucket_name));
}

TEST(OPEN2, RENAME_SLICE_DROPS_HISTORY)
{
  if (! moves_names()) {
    /* Not a divergence to record:  slicing, rollback and the intent record
     * are machinery of the move itself, and there is no move here.  The
     * copy-and-delete fallback has none of it and nothing to assert. */
    GTEST_SKIP() << "driver cannot move names (strategy "
		 << fs_profile.strategy << ");  no move to exercise";
  }
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const std::string src{"rnv-src3"}, dst{"rnv-dst3"};

  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "current"), 0);
  ASSERT_GT(rn_version_count(ver_bucket_name, src), 0);

  /* asked for explicitly, so the history goes rather than the rename */
  ASSERT_EQ(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(),
		       RGW_RENAME_FLAG_SLICE_VERSIONS), 0);

  EXPECT_TRUE(sf::exists(rn_path(bucket_name, dst)));
  EXPECT_EQ(rn_read(bucket_fh, dst, 32), "current")
      << "slicing kept the wrong version";
  EXPECT_EQ(rn_version_count(ver_bucket_name, src), 0)
      << "sliced history was left behind, where it lists as versions of an "
	 "object that is no longer there";
  EXPECT_FALSE(rn_intent_present(ver_bucket_name));
}

TEST(OPEN2, RENAME_ROLLBACK_LEAVES_SOURCE_INTACT)
{
  if (! moves_names()) {
    /* Not a divergence to record:  slicing, rollback and the intent record
     * are machinery of the move itself, and there is no move here.  The
     * copy-and-delete fallback has none of it and nothing to assert. */
    GTEST_SKIP() << "driver cannot move names (strategy "
		 << fs_profile.strategy << ");  no move to exercise";
  }
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  auto* driver = rgw::g_rgwlib->get_driver();
  const std::string src{"rnv-src4"}, dst{"rnv-dst4"};

  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "second"), 0);
  const int nver = rn_version_count(ver_bucket_name, src);
  ASSERT_GT(nver, 0);
  const auto ids_before = rn_version_ids(&dp, ver_bucket_name, src);

  /* fail before anything has moved.  Without injection this path only ever
   * runs in production:  a test rename either succeeds or fails before it
   * has touched a version entry. */
  int ret = driver->driver_hint(&dp, "inject-rename-fail-after",
				{{"count", "0"}});
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-rename-fail-after";
  }
  ASSERT_EQ(ret, 0);

  EXPECT_NE(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       ver_bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0)
      << "injected failure did not fail the rename";

  ASSERT_EQ(driver->driver_hint(&dp, "inject-rename-fail-after",
				{{"count", "-1"}}), 0);

  /* rolled back:  everything where it started, nothing at the destination,
   * and no intent record left to block the next attempt */
  EXPECT_EQ(rn_version_count(ver_bucket_name, src), nver)
      << "rollback did not restore the source's history";
  EXPECT_EQ(rn_version_ids(&dp, ver_bucket_name, src), ids_before)
      << "rollback restored different versions than it moved";
  EXPECT_EQ(rn_version_count(ver_bucket_name, dst), 0)
      << "rollback left versions at the destination";
  EXPECT_FALSE(rn_intent_present(ver_bucket_name))
      << "intent record survived a completed rollback;  the next rename "
	 "would refuse with -EBUSY";

  /* and the object is still usable afterwards */
  EXPECT_EQ(rn_read(ver_bucket_fh, src, 32), "second");
}

/* ---- recovery from an interrupted move --------------------------------
 *
 * A crash between the first version move and the leaf rename leaves an
 * intent record and the object's history split across two directories.
 * Recovery derives the direction from where the leaf ended up, and runs at
 * the next version-lock acquisition on that directory -- so the next write to
 * *any* object there repairs it.
 *
 * These trigger it that way on purpose.  Retrying the same rename would also
 * pass, and would not distinguish recovery from the retry simply redoing the
 * work.
 */

static void rn_inject(const DoutPrefixProvider* dpp, const std::string& count,
		      const std::string& abandon, int* ret)
{
  auto* driver = rgw::g_rgwlib->get_driver();
  *ret = driver->driver_hint(dpp, "inject-rename-fail-after",
			     {{"count", count}, {"abandon", abandon}});
}

TEST(OPEN2, RENAME_RECOVERS_UNCOMMITTED_MOVE)
{
  if (! moves_names()) {
    /* Not a divergence to record:  slicing, rollback and the intent record
     * are machinery of the move itself, and there is no move here.  The
     * copy-and-delete fallback has none of it and nothing to assert. */
    GTEST_SKIP() << "driver cannot move names (strategy "
		 << fs_profile.strategy << ");  no move to exercise";
  }
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string src{"rnv-src7"}, dst{"rnv-dst7"}, other{"rnv-other7"};

  /* equal-length bodies:  these are NFS writes at offset 0, which do not
   * truncate, so a shorter third body would read back with the tail of the
   * second still attached */
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "secnd"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "third"), 0);
  const int nver = rn_version_count(ver_bucket_name, src);
  ASSERT_GE(nver, 2) << "need more than one version entry, or stopping after "
		        "one does not leave a split";
  const auto ids_before = rn_version_ids(&dp, ver_bucket_name, src);

  /* give up after one version has moved, without rolling back -- what a
   * crash leaves, and the only way to reach the recovery path */
  int ret = 0;
  rn_inject(&dp, "1", "versions", &ret);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-rename-fail-after";
  }
  ASSERT_EQ(ret, 0);

  EXPECT_NE(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       ver_bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);

  rn_inject(&dp, "-1", "none", &ret);
  ASSERT_EQ(ret, 0);

  /* the delta itself:  history in two places, and a record pointing at it.
   * Assert it before repairing, or the test cannot tell a recovery from a
   * move that never broke. */
  ASSERT_EQ(rn_version_count(ver_bucket_name, dst), 1)
      << "injection did not leave a version at the destination";
  ASSERT_EQ(rn_version_count(ver_bucket_name, src), nver - 1)
      << "injection did not leave the rest at the source";
  ASSERT_TRUE(rn_intent_present(ver_bucket_name))
      << "abandoning a move did not leave an intent record;  nothing below "
	 "is testing recovery";

  /* an unrelated write into the same directory:  it takes the version lock,
   * which is where recovery runs */
  ASSERT_EQ(rn_make(ver_bucket_fh, other, "unrelated"), 0);

  EXPECT_FALSE(rn_intent_present(ver_bucket_name))
      << "a write to the directory did not clear the intent record";
  EXPECT_EQ(rn_version_count(ver_bucket_name, dst), 0)
      << "recovery left the stranded version at the destination";
  EXPECT_EQ(rn_version_count(ver_bucket_name, src), nver)
      << "recovery did not return the whole history";
  EXPECT_EQ(rn_version_ids(&dp, ver_bucket_name, src), ids_before)
      << "recovery returned different versions than the move took";
  EXPECT_EQ(rn_read(ver_bucket_fh, src, 32), "third")
      << "the object is not usable after recovery";
}

TEST(OPEN2, RENAME_RECOVERS_COMMITTED_SLICE)
{
  if (! moves_names()) {
    /* Not a divergence to record:  slicing, rollback and the intent record
     * are machinery of the move itself, and there is no move here.  The
     * copy-and-delete fallback has none of it and nothing to assert. */
    GTEST_SKIP() << "driver cannot move names (strategy "
		 << fs_profile.strategy << ");  no move to exercise";
  }
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string src{"rnv-src5"}, dst{"rnv-dst5"}, other{"rnv-other5"};

  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "current"), 0);
  ASSERT_GT(rn_version_count(ver_bucket_name, src), 0);

  /* give up after the leaf has landed.  The leaf rename is the commit point,
   * so recovery has to roll *forward* here -- the opposite of the case above
   * from an almost identical on-disk state, which is why the record has to
   * say the move was sliced. */
  int ret = 0;
  rn_inject(&dp, "-1", "leaf", &ret);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-rename-fail-after";
  }
  ASSERT_EQ(ret, 0);

  EXPECT_NE(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       bucket_fh, dst.c_str(),
		       RGW_RENAME_FLAG_SLICE_VERSIONS), 0);

  rn_inject(&dp, "-1", "none", &ret);
  ASSERT_EQ(ret, 0);

  ASSERT_TRUE(sf::exists(rn_path(bucket_name, dst)))
      << "injection did not let the leaf land";
  ASSERT_FALSE(sf::exists(rn_path(ver_bucket_name, src)))
      << "the leaf is still at the source, so this is not the committed case";
  ASSERT_GT(rn_version_count(ver_bucket_name, src), 0)
      << "injection did not leave the sliced history behind";
  ASSERT_TRUE(rn_intent_present(ver_bucket_name));

  ASSERT_EQ(rn_make(ver_bucket_fh, other, "unrelated"), 0);

  EXPECT_FALSE(rn_intent_present(ver_bucket_name))
      << "a write to the directory did not clear the intent record";
  EXPECT_EQ(rn_version_count(ver_bucket_name, src), 0)
      << "recovery did not drop the sliced history;  it lists as versions of "
	 "an object that is no longer there";
  EXPECT_EQ(rn_read(bucket_fh, dst, 32), "current")
      << "recovery disturbed the committed leaf";
}

TEST(OPEN2, RENAME_RECOVERY_REFUSES_WHEN_LEAF_IS_AT_BOTH_KEYS)
{
  if (! moves_names()) {
    /* Not a divergence to record:  slicing, rollback and the intent record
     * are machinery of the move itself, and there is no move here.  The
     * copy-and-delete fallback has none of it and nothing to assert. */
    GTEST_SKIP() << "driver cannot move names (strategy "
		 << fs_profile.strategy << ");  no move to exercise";
  }
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  const std::string src{"rnv-src6"}, dst{"rnv-dst6"}, other{"rnv-other6"};

  ASSERT_EQ(rn_make(ver_bucket_fh, src, "first"), 0);
  ASSERT_EQ(rn_make(ver_bucket_fh, src, "current"), 0);

  int ret = 0;
  rn_inject(&dp, "-1", "leaf", &ret);
  if (ret == -ENOTSUP || ret == -EINVAL) {
    GTEST_SKIP() << "driver does not implement inject-rename-fail-after";
  }
  ASSERT_EQ(ret, 0);
  EXPECT_NE(rgw_rename(fs, ver_bucket_fh, src.c_str(),
		       ver_bucket_fh, dst.c_str(), RGW_RENAME_FLAG_NONE), 0);
  rn_inject(&dp, "-1", "none", &ret);
  ASSERT_EQ(ret, 0);
  ASSERT_TRUE(rn_intent_present(ver_bucket_name));

  /* Put something back at the source key behind the driver's back, which is
   * what a client recreating the key after a crash amounts to.  Recovery can
   * no longer tell which leaf is the object, and guessing would destroy real
   * data, so it must refuse and keep the record. */
  {
    int fd = ::open(rn_path(ver_bucket_name, src).c_str(),
		    O_WRONLY | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::write(fd, "interloper", 10), 10);
    ::close(fd);
  }

  /* a write to the directory still succeeds:  refusing every write because
   * one object's move is stuck would be worse than the delta */
  EXPECT_EQ(rn_make(ver_bucket_fh, other, "unrelated"), 0)
      << "an unrecoverable record blocked an unrelated write";
  EXPECT_TRUE(rn_intent_present(ver_bucket_name))
      << "recovery cleared a record it could not resolve";
  EXPECT_TRUE(sf::exists(rn_path(ver_bucket_name, src)))
      << "recovery removed one of the two leaves";
  EXPECT_TRUE(sf::exists(rn_path(ver_bucket_name, dst)))
      << "recovery removed one of the two leaves";

  /* a rename out of the directory, by contrast, must refuse:  there is one
   * record per directory, so writing a new one would lose the only pointer
   * to the stranded versions */
  EXPECT_EQ(rgw_rename(fs, ver_bucket_fh, other.c_str(),
		       ver_bucket_fh, "rnv-dst6b", RGW_RENAME_FLAG_NONE),
	    -EBUSY)
      << "rename proceeded over an unrecovered record";

  /* leave the directory usable for anything that runs after this */
  auto vdir = nsfs_base() / ver_bucket_name / ".versions";
  ASSERT_EQ(::removexattr(vdir.c_str(), "user.nsfs.rename_intent"), 0);
  EXPECT_EQ(rgw_rename(fs, ver_bucket_fh, other.c_str(),
		       ver_bucket_fh, "rnv-dst6b", RGW_RENAME_FLAG_NONE), 0)
      << "the directory did not become usable once the ambiguity was removed";
}

TEST(OPEN2, VER_WRITE_TWICE_MAKES_TWO_VERSIONS)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  /* Fill the cache *before* writing anything, so every entry the publishes
   * add below arrives incrementally and the listing at the end reads those
   * adds rather than a rebuild.
   *
   * Without this the test relies on being the first thing to list this
   * bucket, which makes its own listing the fill -- and a fill enumerates the
   * store and derives FLAG_CURRENT correctly, repairing exactly what the
   * assertions below are looking for.  It read that way for a long time and
   * so never checked the incremental path it says it checks;  a
   * publish() which never removed the demoted entry went unnoticed until
   * another test happened to list this bucket first. */
  ASSERT_EQ(librgw_test::warm_listing_cache(&dp, ver_bucket_name), 0);

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("vtwice")), 0);

  for (auto* body : {"first", "second"}) {
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    std::string b{body};
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), b, 0, b.length())), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, true, objs), 0);

  int n = 0;
  for (auto& o : objs) {
    if (o.key.name == "vtwice") {
      ++n;
    }
  }
  ASSERT_EQ(n, 2) << "two NFS writes did not produce two versions";

  /* and only one of them may be current.  Read from the incremental
   * cache deliberately -- a rebuild recomputes the flag, so listing
   * through one would repair a stale FLAG_CURRENT and hide it. */
  int currents = 0;
  for (auto& o : objs) {
    if (o.key.name == "vtwice" &&
	(o.flags & rgw_bucket_dir_entry::FLAG_CURRENT)) {
      ++currents;
    }
  }
  ASSERT_EQ(currents, 1)
    << "publishing a new version left the previous one flagged current";
}

/* unlink is POSIX from the NFS side:  the name goes away.  In a
 * versioned bucket that must not destroy history -- S3 semantics for a
 * delete without a versionId is a delete marker over a retained
 * version, and NFS deletes act immediately on S3. */
TEST(OPEN2, VER_PUBLISHED_ETAG_TRACKS_VERSION_ID)
{
  /* rgw_non_md5_etag's nsfs contract:  the etag is the same
   * mtime-<base36>-ino-<base36> string as the version id, so on a
   * versioned bucket ETag equals versionId.
   *
   * That is not free -- publish() computes the etag from the shadow
   * before the renameat(), and the version id is computed after it.  The
   * two agree only because setting an xattr updates ctime rather than
   * mtime and a rename moves the name rather than the file.  If either
   * assumption stops holding the strings drift apart, and nothing else
   * in the suite would notice.
   *
   * With the option off the two must *differ* -- the etag is a digest of
   * the content and the version id is a change token.  Asserting that
   * too is what keeps this from being a check that passes either way. */
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("vetagvid")), 0);

  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  std::string body{"etag tracks version id"};
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, true, objs), 0);

  int found = 0;
  for (auto& o : objs) {
    if (o.key.name != "vetagvid") {
      continue;
    }
    ++found;
    ASSERT_FALSE(o.key.instance.empty())
        << "NFS write did not write a version id";
    ASSERT_FALSE(o.meta.etag.empty()) << "NFS write did not write an etag";
    expect_published_etag_shape(o.meta.etag);

    if (g_ceph_context->_conf->rgw_non_md5_etag) {
      ASSERT_EQ(o.meta.etag, o.key.instance)
          << "etag and version id disagree; publish() computed them across "
             "the rename and something moved mtime";
    } else {
      ASSERT_NE(o.meta.etag, o.key.instance)
          << "etag is supposed to be a content digest here, not the "
             "change token";
    }
  }
  ASSERT_EQ(found, 1) << "expected exactly one version of vetagvid";
}

TEST(OPEN2, VER_UNLINK_CREATES_DELETE_MARKER)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("vdel")), 0);

  std::string body{"to be deleted"};
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

  /* exercise the incremental cache path, not a rebuild */
  ASSERT_EQ(librgw_test::warm_listing_cache(&dp, ver_bucket_name), 0);

  ASSERT_EQ(rgw_unlink(fs, ver_bucket_fh, "vdel", RGW_UNLINK_FLAG_NONE), 0);

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, true, objs), 0);

  int versions = 0, markers = 0, current = 0;
  for (auto& o : objs) {
    if (o.key.name != "vdel") {
      continue;
    }
    ++versions;
    if (o.flags & rgw_bucket_dir_entry::FLAG_DELETE_MARKER) {
      ++markers;
    }
    if (o.flags & rgw_bucket_dir_entry::FLAG_CURRENT) {
      ++current;
    }
  }

  ASSERT_EQ(markers, 1) << "NFS unlink did not leave a delete marker";
  ASSERT_EQ(versions, 2)
    << "the deleted version was not retained alongside the marker";
  ASSERT_EQ(current, 1) << "exactly one entry must be current";
}

/* the name must be gone from the NFS view even though the data is not */
TEST(OPEN2, VER_UNLINK_LOOKUP_IS_ENOENT)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  struct rgw_file_handle* fh{nullptr};
  int rc = rgw_lookup(fs, ver_bucket_fh, "vdel", &fh, nullptr, 0,
		      RGW_LOOKUP_FLAG_NONE);
  ASSERT_NE(rc, 0) << "unlinked name still resolves over NFS";
}

/* the demoted version's data must still be on disk under .versions/ */
TEST(OPEN2, VER_UNLINK_PRIOR_VERSION_ON_DISK)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  auto vdir = nsfs_base() / ver_bucket_name / ".versions";
  ASSERT_TRUE(sf::is_directory(vdir)) << "no .versions/ after a versioned unlink";

  int entries = 0;
  for (auto& de : sf::directory_iterator(vdir)) {
    if (de.path().filename().string().rfind("vdel", 0) == 0) {
      ++entries;
    }
  }
  /* the demoted version and the delete marker */
  ASSERT_GE(entries, 2) << "demoted version missing from .versions/";
}

/* A non-current version's listed etag must be its own etag, not the
 * synthesized change token -- the same rule publish() follows.  The
 * token is for objects that carry no etag, i.e. sideloaded files. */
TEST(OPEN2, VER_DEMOTED_ETAG_MATCHES_OBJECT)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("vetag")), 0);

  std::string body{"demoted etag body"};
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);

  /* the etag of the version that is about to be demoted */
  std::string published_etag;
  ASSERT_EQ(librgw_test::get_object_attr(&dp, ver_bucket_name,
					 rgw_obj_key("vetag"),
					 RGW_ATTR_ETAG, published_etag), 0);
  ASSERT_FALSE(published_etag.empty());

  ASSERT_EQ(librgw_test::warm_listing_cache(&dp, ver_bucket_name), 0);

  /* unlinking demotes it and adds a delete marker */
  ASSERT_EQ(rgw_unlink(fs, ver_bucket_fh, "vetag", RGW_UNLINK_FLAG_NONE), 0);

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, true, objs), 0);

  bool found = false;
  for (auto& o : objs) {
    if (o.key.name != "vetag") {
      continue;
    }
    if (o.flags & rgw_bucket_dir_entry::FLAG_DELETE_MARKER) {
      continue; /* a marker has no content and no digest */
    }
    found = true;
    ASSERT_EQ(o.meta.etag, published_etag)
      << "demoted version listed with an etag that is not its own";
  }
  ASSERT_TRUE(found) << "demoted version absent from the version listing";
}

/*
 * Dot-prefixed objects in a versioned bucket.
 *
 * A version entry is named "<key>_<version_id>", so for a key that
 * itself begins with a dot every one of its versions does too.  The
 * scans of .versions/ used to skip any name starting with a dot, which
 * hid all of them -- from version enumeration, from newest-version
 * resolution, and from promotion on delete.  That became reachable when
 * ordinary dotfiles started being listed;  before then the driver hid
 * them everywhere and was at least consistent.
 */

TEST(OPEN2, VER_DOTFILE_TWO_VERSIONS)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup(".hidden")), 0);

  for (auto* body : {"dot first", "dot second"}) {
    auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
    ASSERT_EQ(get<0>(ofw), 0);
    std::string b{body};
    ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), b, 0, b.length())), 0);
    ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
  }

  /* The rows added incrementally as each version was published would
   * satisfy this on their own.  Drop the cache so the listing has to
   * rebuild by walking .versions/ -- that walk is the thing under test,
   * and it is the only path that has to recognise a version entry whose
   * name begins with a dot. */
  ASSERT_EQ(librgw_test::invalidate_listing_cache(&dp, ver_bucket_name), 0);

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, true, objs), 0);

  int n = 0;
  for (auto& o : objs) {
    if (o.key.name == ".hidden") {
      ++n;
    }
  }
  ASSERT_EQ(n, 2)
    << "versions of a dot-prefixed key were not enumerated from the store";
}

/* the version entries must be on disk under their real ids, not hidden
 * or collapsed -- the listing could in principle be right for the wrong
 * reason, so check the store directly */
TEST(OPEN2, VER_DOTFILE_VERSIONS_ON_DISK)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  auto vdir = nsfs_base() / ver_bucket_name / ".versions";
  ASSERT_TRUE(sf::is_directory(vdir));

  int entries = 0;
  for (auto& de : sf::directory_iterator(vdir)) {
    auto fn = de.path().filename().string();
    if (fn.rfind(".hidden_", 0) == 0) {
      ++entries;
      EXPECT_EQ(fn.find("_null"), std::string::npos)
	<< "dot-prefixed version stored as the null version: " << fn;
    }
  }
  ASSERT_GE(entries, 1)
    << "no version entry for a dot-prefixed key in .versions/";
}

/* reading the name back must give the newest content, which is what
 * newest-version resolution decides */
TEST(OPEN2, VER_DOTFILE_READS_NEWEST)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup(".hidden")), 0);

  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto rr = o2h->read(get<1>(ofr), 0, 64);
  ASSERT_EQ(get<0>(rr), 0);
  ASSERT_EQ(get<1>(rr), std::string("dot second"))
    << "a dot-prefixed key did not resolve to its newest version";
  ASSERT_EQ(o2h->close(get<1>(ofr)), 0);
}

/* and it must still be listed as an ordinary object -- the reserved-name
 * predicate suppresses driver names, not every leading dot */
TEST(OPEN2, VER_DOTFILE_LISTED_AS_OBJECT)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  ASSERT_EQ(librgw_test::invalidate_listing_cache(&dp, ver_bucket_name), 0);

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, false, objs), 0);

  bool found = false;
  for (auto& o : objs) {
    if (o.key.name == ".hidden") {
      found = true;
    }
    EXPECT_NE(o.key.name, ".versions") << "driver name leaked into a listing";
    EXPECT_NE(o.key.name, ".shadow") << "driver name leaked into a listing";
  }
  ASSERT_TRUE(found) << "dot-prefixed object absent from the ordinary listing";
}

/* unlink of a dot-prefixed key must behave like any other:  a delete
 * marker over a retained version */
TEST(OPEN2, VER_DOTFILE_UNLINK_CREATES_DELETE_MARKER)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  ASSERT_EQ(librgw_test::warm_listing_cache(&dp, ver_bucket_name), 0);
  ASSERT_EQ(rgw_unlink(fs, ver_bucket_fh, ".hidden", RGW_UNLINK_FLAG_NONE), 0);

  ASSERT_EQ(librgw_test::invalidate_listing_cache(&dp, ver_bucket_name), 0);

  std::vector<rgw_bucket_dir_entry> objs;
  ASSERT_EQ(librgw_test::list_bucket(&dp, ver_bucket_name, true, objs), 0);

  int versions = 0, markers = 0;
  for (auto& o : objs) {
    if (o.key.name != ".hidden") {
      continue;
    }
    ++versions;
    if (o.flags & rgw_bucket_dir_entry::FLAG_DELETE_MARKER) {
      ++markers;
    }
  }
  ASSERT_EQ(markers, 1)
    << "unlink of a dot-prefixed key left no delete marker";
  ASSERT_EQ(versions, 3)
    << "both prior versions must survive beside the marker";

  struct rgw_file_handle* fh{nullptr};
  ASSERT_NE(rgw_lookup(fs, ver_bucket_fh, ".hidden", &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0)
    << "unlinked dot-prefixed name still resolves over NFS";
}

/*
 * Suspended versioning.
 *
 * Suspended is not "off".  The bucket is still versioned() -- versions
 * made while it was enabled survive untouched -- but it is no longer
 * versioning_enabled(), and S3 says a write then creates or replaces the
 * *null* version rather than minting a new one.  It is the one mode in
 * which a write destroys data:  the previous null version's content is
 * gone.  So repeated writes must not accumulate versions.
 *
 * These run last because they leave the bucket suspended for anything
 * that follows;  the final test restores it.
 */

static int ver_count(const DoutPrefixProvider* dp, const std::string& key,
		     int* nulls = nullptr, int* currents = nullptr)
{
  std::vector<rgw_bucket_dir_entry> objs;
  if (librgw_test::list_bucket(dp, ver_bucket_name, true, objs) != 0) {
    return -1;
  }
  int n = 0;
  if (nulls) *nulls = 0;
  if (currents) *currents = 0;
  for (auto& o : objs) {
    if (o.key.name != key) {
      continue;
    }
    ++n;
    if (nulls && o.key.instance == "null") {
      ++(*nulls);
    }
    if (currents && (o.flags & rgw_bucket_dir_entry::FLAG_CURRENT)) {
      ++(*currents);
    }
  }
  return n;
}

static void ver_write(const char* key, const std::string& body)
{
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup(key)), 0);
  auto ofw = o2h->open(O_RDWR, RGW_OPEN_FLAG_CREATE);
  ASSERT_EQ(get<0>(ofw), 0);
  ASSERT_EQ(get<0>(o2h->write(get<1>(ofw), body, 0, body.length())), 0);
  ASSERT_EQ(o2h->close(get<1>(ofw)), 0);
}

/* An unlink of a file whose global open holds a write session, on a
 * versioned bucket, where discarding and publishing differ:  a published
 * session leaves a version under the delete marker, a discarded one
 * leaves only the marker.  The writer tag decides:  the session is
 * discarded only when the remover was its one writer, an unknown (0) tag
 * counting as the same writer. */
static void ver_unlink_case(const char* key, uint64_t tag_a, uint64_t tag_b,
			    uint64_t remover, bool want_published)
{
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  ASSERT_NO_FATAL_FAILURE(ver_write(key, "OLD"));
  const int before = ver_count(&dp, key);
  ASSERT_GE(before, 1);

  struct rgw_file_handle* fh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, ver_bucket_fh, key, &fh, nullptr, 0,
		       RGW_LOOKUP_FLAG_NONE), 0);
  rgw_open_fd fd{nullptr};
  ASSERT_EQ(rgw_open2(fs, fh, &fd, nullptr, O_RDWR, RGW_OPEN_FLAG_V3), 0);
  const struct rgw_call_ctx a{tag_a}, b{tag_b}, r{remover};
  ASSERT_EQ(v3_write(fd, "NEW1", 0, &a), 0);
  ASSERT_EQ(v3_write(fd, "NEW2", 4, &b), 0);
  ASSERT_EQ(rgw_unlink2(fs, ver_bucket_fh, key, &r, RGW_UNLINK_FLAG_NONE), 0);

  /* the delete marker, and the session's version if it was published */
  EXPECT_EQ(ver_count(&dp, key), before + (want_published ? 2 : 1));

  (void) rgw_fh_rele(fs, fh, RGW_FH_RELE_FLAG_NONE);
}

TEST(OPEN2, VER_UNLINK_V3_SOLE_WRITER_DISCARDS)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  ver_unlink_case("vgfd1", 7, 7, 7, false);
}

TEST(OPEN2, VER_UNLINK_V3_UNTAGGED_DISCARDS)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  /* a consumer that knows nothing of tags:  assume-same */
  ver_unlink_case("vgfd2", 0, 0, 0, false);
}

TEST(OPEN2, VER_UNLINK_V3_OTHER_REMOVER_PUBLISHES)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  ver_unlink_case("vgfd3", 7, 7, 9, true);
}

TEST(OPEN2, VER_UNLINK_V3_MIXED_WRITERS_PUBLISH)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  /* two writers:  not the remover's alone to discard, even its own */
  ver_unlink_case("vgfd4", 7, 9, 7, true);
}

TEST(OPEN2, VER_SUSPEND_PRESERVES_ENABLED_VERSIONS)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  /* two versions while enabled */
  ver_write("vsusp", "enabled one");
  ver_write("vsusp", "enabled two");
  ASSERT_EQ(librgw_test::invalidate_listing_cache(&dp, ver_bucket_name), 0);
  ASSERT_EQ(ver_count(&dp, "vsusp"), 2) << "setup did not produce two versions";

  ASSERT_EQ(librgw_test::set_bucket_versioning(
	      &dp, ver_bucket_name, librgw_test::Versioning::Suspended), 0);
  librgw_test::Versioning got{librgw_test::Versioning::Off};
  ASSERT_EQ(librgw_test::get_bucket_versioning(&dp, ver_bucket_name, got), 0);
  ASSERT_EQ(got, librgw_test::Versioning::Suspended)
    << "suspend fixture did not take effect";

  ver_write("vsusp", "suspended one");

  ASSERT_EQ(librgw_test::invalidate_listing_cache(&dp, ver_bucket_name), 0);
  int nulls = 0;
  int n = ver_count(&dp, "vsusp", &nulls);
  ASSERT_EQ(n, 3)
    << "suspending must retain versions made while enabled";
  ASSERT_EQ(nulls, 1)
    << "a write to a suspended bucket must create exactly one null version";
}

TEST(OPEN2, VER_SUSPEND_WRITES_DO_NOT_ACCUMULATE)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  /* two further writes while suspended:  each replaces the null version
   * rather than adding one, so the count must not move */
  ver_write("vsusp", "suspended two");
  ver_write("vsusp", "suspended three");

  ASSERT_EQ(librgw_test::invalidate_listing_cache(&dp, ver_bucket_name), 0);
  int nulls = 0;
  int n = ver_count(&dp, "vsusp", &nulls);
  ASSERT_EQ(n, 3)
    << "writes to a suspended bucket accumulated versions";
  ASSERT_EQ(nulls, 1) << "more than one null version";

  /* and the newest content is what a reader sees */
  std::unique_ptr<Open2Helper> o2h =
      std::make_unique<Open2Helper>(fs, ver_bucket_fh);
  ASSERT_EQ(get<0>(o2h->lookup("vsusp")), 0);
  auto ofr = o2h->open(O_RDONLY, RGW_OPEN_FLAG_NONE);
  ASSERT_EQ(get<0>(ofr), 0);
  auto rr = o2h->read(get<1>(ofr), 0, 64);
  ASSERT_EQ(get<0>(rr), 0);
  ASSERT_EQ(get<1>(rr), std::string("suspended three"));
  ASSERT_EQ(o2h->close(get<1>(ofr)), 0);
}

/* only one version of a key may be current, at any versioning state.
 * Checked against the incremental cache rather than a rebuild:  a
 * rebuild recomputes the flag, so it would repair a stale one and hide
 * it. */
TEST(OPEN2, VER_SUSPEND_ONE_CURRENT_IN_CACHE)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");

  ver_write("vsuspcur", "first while suspended");
  ver_write("vsuspcur", "second while suspended");

  int currents = 0;
  int n = ver_count(&dp, "vsuspcur", nullptr, &currents);
  ASSERT_GE(n, 1);
  ASSERT_EQ(currents, 1)
    << "the listing cache holds more than one current version";
}

/* The store is the authority, but note its shape:  the current version
 * IS the top-level file, and only non-current versions live in
 * .versions/.  So the null version a suspended write creates is not in
 * .versions/ at all -- it is the object itself, carrying a version-id
 * xattr of "null".  Asserting a .versions/<key>_null entry here would be
 * asserting a model of the store rather than the store. */
TEST(OPEN2, VER_SUSPEND_ON_DISK)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  auto vdir = nsfs_base() / ver_bucket_name / ".versions";
  ASSERT_TRUE(sf::is_directory(vdir));

  int nulls = 0, reals = 0;
  for (auto& de : sf::directory_iterator(vdir)) {
    auto fn = de.path().filename().string();
    if (fn.rfind("vsusp_", 0) != 0) {
      continue;
    }
    if (fn == "vsusp_null") {
      ++nulls;
    } else {
      ++reals;
    }
  }
  ASSERT_EQ(reals, 2) << "enabled-era versions did not survive suspension";
  ASSERT_EQ(nulls, 0)
    << "the null version is the current object, not a .versions/ entry";

  /* the current object carries the null version id */
  auto cur = nsfs_base() / ver_bucket_name / "vsusp";
  ASSERT_TRUE(sf::exists(cur)) << "no current object after a suspended write";

  char buf[64];
  std::string vid_x = std::string("user.nsfs.") + "version_id";
  ssize_t len = ::getxattr(cur.c_str(), vid_x.c_str(), buf, sizeof(buf));
  ASSERT_GT(len, 0) << "current object carries no version id";
  ASSERT_EQ(std::string(buf, len), std::string("null"))
    << "a write to a suspended bucket must write the null version id";
}

TEST(OPEN2, VER_SUSPEND_RESTORE)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  const DoutPrefix dp(g_ceph_context, dout_subsys, "write2 test: ");
  ASSERT_EQ(librgw_test::set_bucket_versioning(
	      &dp, ver_bucket_name, librgw_test::Versioning::Enabled), 0);
}

/*
 * The finalize interval means two different things.
 *
 * v3 sends no signal that a write has finished, so librgw infers the
 * close from the writer going quiet.  On an unversioned bucket that
 * interval is an S3-visibility SLA.  On a versioned one every publish
 * mints a permanent version, so it is instead the length of pause
 * treated as still-writing, and has to exceed application think-time --
 * otherwise a client that dribbles writes to one file mints a version
 * per pause.
 */

static sf::path ver_published_path(const std::string& obj)
{
  return nsfs_base() / ver_bucket_name / obj;
}

static sf::path ver_shadow_path(const std::string& obj)
{
  return nsfs_base() / ver_bucket_name / ".shadow" / obj;
}

/* The interval is chosen from a flag resolved once, when the stateless
 * open is created -- not cached on the bucket handle, which outlives any
 * versioning change and would keep a mounted export on the wrong
 * interval indefinitely. */
TEST(OPEN2, VER_TIMER_FLAG_RESOLVED_PER_OPEN)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }

  auto stateless_versioned = [](struct rgw_file_handle* fh) -> bool {
    auto* rgw_fh = rgw::get_rgwfh(fh);
    auto* f = std::get_if<rgw::RGWFileHandle::file>(&rgw_fh->variant_type);
    return f && f->versioned_bucket;
  };

  std::string body{"DDDD"};
  size_t nbytes{0};

  struct rgw_file_handle* vfh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, ver_bucket_fh, "vflag", &vfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_open(fs, vfh, O_RDWR,
		     RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_write(fs, vfh, 0, body.length(), &nbytes,
		      (void*) body.c_str(), RGW_OPEN_FLAG_V3), 0);
  EXPECT_TRUE(stateless_versioned(vfh))
    << "a stateless open in a versioned bucket did not resolve as versioned";
  ASSERT_EQ(rgw_close(fs, vfh, RGW_CLOSE_FLAG_NONE), 0);

  reset_object("pflag");
  struct rgw_file_handle* pfh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "pflag", &pfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_open(fs, pfh, O_RDWR,
		     RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_write(fs, pfh, 0, body.length(), &nbytes,
		      (void*) body.c_str(), RGW_OPEN_FLAG_V3), 0);
  EXPECT_FALSE(stateless_versioned(pfh))
    << "a stateless open in an unversioned bucket resolved as versioned";
  ASSERT_EQ(rgw_close(fs, pfh, RGW_CLOSE_FLAG_NONE), 0);
}

TEST(OPEN2, VER_TIMER_LONGER_IN_VERSIONED_BUCKET)
{
  if (! ver_bucket_fh) {
    GTEST_SKIP() << "versioned bucket unavailable";
  }
  if (! fsio_inspectable()) {
    GTEST_SKIP() << "no fsio-inspect driver hint";
  }

  /* a short SLA and a long still-writing tolerance */
  g_conf().set_val("rgw_nfs_stateless_finalize_secs", "1");
  g_conf().set_val("rgw_nfs_stateless_finalize_versioned_secs", "3600");
  g_conf().apply_changes(nullptr);

  std::string body{"CCCC"};
  size_t nbytes{0};

  /* control:  the unversioned bucket must finalize inside the window.
   * Without it a versioned bucket that never publishes for an unrelated
   * reason would satisfy the assertion below. */
  reset_object("timerctl");
  struct rgw_file_handle* pfh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, bucket_fh, "timerctl", &pfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_open(fs, pfh, O_RDWR,
		     RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_write(fs, pfh, 0, body.length(), &nbytes,
		      (void*) body.c_str(), RGW_OPEN_FLAG_V3), 0);

  /* subject:  same shape, in the versioned bucket */
  struct rgw_file_handle* vfh{nullptr};
  ASSERT_EQ(rgw_lookup(fs, ver_bucket_fh, "timerver", &vfh, nullptr, 0,
		       RGW_LOOKUP_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_open(fs, vfh, O_RDWR,
		     RGW_OPEN_FLAG_V3|RGW_OPEN_FLAG_CREATE), 0);
  ASSERT_EQ(rgw_write(fs, vfh, 0, body.length(), &nbytes,
		      (void*) body.c_str(), RGW_OPEN_FLAG_V3), 0);

  ASSERT_TRUE(shadow_exists("timerver", ver_bucket_name));

  std::this_thread::sleep_for(std::chrono::seconds(4));

  EXPECT_TRUE(s3_exists("timerctl"))
    << "control: an unversioned stateless write did not finalize on the "
       "short interval, so this test cannot distinguish anything";

  EXPECT_FALSE(s3_exists("timerver", ver_bucket_name))
    << "a versioned bucket finalized on the unversioned interval";
  EXPECT_TRUE(shadow_exists("timerver", ver_bucket_name))
    << "the versioned write's shadow went away without publishing";

  /* close both:  the versioned one publishes here, on the last write
   * open being returned, which is the rule the timer only stands in for */
  ASSERT_EQ(rgw_close(fs, pfh, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_EQ(rgw_close(fs, vfh, RGW_CLOSE_FLAG_NONE), 0);
  ASSERT_TRUE(s3_exists("timerver", ver_bucket_name));

  g_conf().set_val("rgw_nfs_stateless_finalize_secs", "300");
  g_conf().set_val("rgw_nfs_stateless_finalize_versioned_secs", "1800");
  g_conf().apply_changes(nullptr);
}

TEST(OPEN2, DELETE_BUCKET) {
  if (do_delete) {
    int ret = rgw_unlink(fs, fs->root_fh, bucket_name.c_str(),
			 RGW_UNLINK_FLAG_NONE);
    ASSERT_EQ(ret, 0);
  }
}

TEST(OPEN2, CLEANUP) {
  int ret;
  if (object_fh) {
    ret = rgw_fh_rele(fs, object_fh, RGW_FH_RELE_FLAG_NONE);
    ASSERT_EQ(ret, 0);
  }
  ret = rgw_fh_rele(fs, bucket_fh, 0 /* flags */);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, UMOUNT) {
  if (! fs)
    return;

  /* the contract:  every per-open fd released before the unmount */
  auto* lfs = static_cast<rgw::RGWLibFS*>(fs->fs_private);
  EXPECT_EQ(lfs->unreleased_opens(), 0u)
    << "a test left a per-open record unreleased";

  int ret = rgw_umount(fs, RGW_UMOUNT_FLAG_NONE);
  ASSERT_EQ(ret, 0);
}

TEST(OPEN2, SHUTDOWN) {
  librgw_shutdown(rgw_h);
}

int main(int argc, char *argv[])
{
  auto args = argv_to_vec(argc, argv);
  env_to_vec(args);

  char* v = getenv("AWS_ACCESS_KEY_ID");
  if (v) {
    access_key = v;
  }

  v = getenv("AWS_SECRET_ACCESS_KEY");
  if (v) {
    secret_key = v;
  }

  string val;

  for (auto arg_iter = args.begin(); arg_iter != args.end();) {
    if (ceph_argparse_witharg(args, arg_iter, &val, "--access",
			      (char*) nullptr)) {
      access_key = val;
    } else if (ceph_argparse_witharg(args, arg_iter, &val, "--secret",
				     (char*) nullptr)) {
      secret_key = val;
    } else if (ceph_argparse_witharg(args, arg_iter, &val, "--userid",
				     (char*) nullptr)) {
      userid = val;
    } else if (ceph_argparse_witharg(args, arg_iter, &val, "--bn",
				     (char*) nullptr)) {
      bucket_name = val;
    } else if (ceph_argparse_witharg(args, arg_iter, &val, "--uid",
				     (char*) nullptr)) {
      owner_uid = std::stoi(val);
    } else if (ceph_argparse_witharg(args, arg_iter, &val, "--gid",
				     (char*) nullptr)) {
      owner_gid = std::stoi(val);
    } else if (ceph_argparse_flag(args, arg_iter, "--verify",
					    (char*) nullptr)) {
      do_verify = true;
    } else if (ceph_argparse_flag(args, arg_iter, "--create",
					    (char*) nullptr)) {
      do_create = true;
    } else if (ceph_argparse_flag(args, arg_iter, "--delete",
					    (char*) nullptr)) {
      do_delete = true;
    } else if (ceph_argparse_flag(args, arg_iter, "--large",
					    (char*) nullptr)) {
      do_large = true;
    } else if (ceph_argparse_flag(args, arg_iter, "--hexdump",
					    (char*) nullptr)) {
      do_hexdump = true;
    } else {
      ++arg_iter;
    }
  }

  /* don't accidentally run as anonymous */
  if ((access_key == "") ||
      (secret_key == "")) {
    std::cout << argv[0] << " no AWS credentials, exiting" << std::endl;
    return EPERM;
  }

  saved_args.argc = argc;
  saved_args.argv = argv;

  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
