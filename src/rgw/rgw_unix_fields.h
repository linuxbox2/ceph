// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The stored formats of an object's NFS attributes (FSIO design §4.6
 * Fields and Times):  the unix fields `user.rgw.unix.*`, the S3 Files
 * POSIX metadata that is a FSIO-served RADOS object's identity, and
 * `UNIX1`, read for an object that predates the fields.  One definition
 * of each format, safe to include from CLS:  compiled into rgw_common and
 * cls_rgw, so librgw writes the bytes the class reads. */

#pragma once

#include <compare>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>

#include "common/ceph_time.h"
#include "include/buffer.h"
#include "include/encoding.h"

namespace rgw::unix_fields {

/* the unix fields' xattr names (§4.6 Fields) */
inline constexpr std::string_view ATTR_PREFIX = "user.rgw.unix.";
inline constexpr std::string_view ATTR_MODE = "user.rgw.unix.mode";
inline constexpr std::string_view ATTR_UID = "user.rgw.unix.uid";
inline constexpr std::string_view ATTR_GID = "user.rgw.unix.gid";
inline constexpr std::string_view ATTR_ATIME = "user.rgw.unix.atime";
inline constexpr std::string_view ATTR_MTIME = "user.rgw.unix.mtime";
inline constexpr std::string_view ATTR_CTIME = "user.rgw.unix.ctime";
inline constexpr std::string_view ATTR_MTIME_SET = "user.rgw.unix.mtime_set";
inline constexpr std::string_view ATTR_WTIME = "user.rgw.unix.wtime";
inline constexpr std::string_view ATTR_PUBLISH_TIME = "user.rgw.unix.publish_time";
inline constexpr std::string_view ATTR_MTIME_SERVER = "user.rgw.unix.mtime_server";
inline constexpr std::string_view ATTR_TYPE = "user.rgw.unix.type";
inline constexpr std::string_view ATTR_UNIX1 = "user.rgw.unix1";	// RGW_ATTR_UNIX1

/* a time field's value:  signed seconds and nanoseconds, so times before
 * 1970 and past 2106 survive (§4.6, A.9);  versioned */
struct utime {
  int64_t sec = 0;
  uint32_t nsec = 0;

  static utime from_timespec(const struct timespec& ts) {
    return utime{static_cast<int64_t>(ts.tv_sec),
		 static_cast<uint32_t>(ts.tv_nsec)};
  }
  struct timespec to_timespec() const {
    return {static_cast<time_t>(sec), static_cast<long>(nsec)};
  }
  static utime from_real_time(ceph::real_time t) {
    return from_timespec(ceph::real_clock::to_timespec(t));
  }
  ceph::real_time to_real_time() const {
    return ceph::real_clock::from_timespec(to_timespec());
  }
  auto operator<=>(const utime&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(sec, bl);
    encode(nsec, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(sec, bl);
    decode(nsec, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(utime)

/* a stored time field:  nullopt for an absent or undecodable value */
std::optional<utime> decode_time(const ceph::buffer::list& bl);
ceph::buffer::list encode_time(const utime& t);

/* the S3 Files POSIX metadata, user metadata under RGW_ATTR_META_PREFIX
 * (§4.6 Fields, A.8) */
inline constexpr std::string_view META_PREFIX = "user.rgw.x-amz-meta-";
inline constexpr std::string_view FILE_OWNER = "user.rgw.x-amz-meta-file-owner";
inline constexpr std::string_view FILE_GROUP = "user.rgw.x-amz-meta-file-group";
inline constexpr std::string_view FILE_PERMISSIONS =
  "user.rgw.x-amz-meta-file-permissions";

/* §4.6's one value grammar:  owner and group decimal, 0 to 4294967294;
 * permissions octal, the leading 0 optional, at most 07777 below the
 * type;  RADOS's trailing NUL stripped;  a sign, 0o, whitespace or a
 * comma malformed.  Malformed is nullopt:  the key is absent */
std::optional<uint32_t> parse_id(std::string_view v);
std::optional<uint32_t> parse_permissions(std::string_view v);
std::string format_id(uint32_t id);
std::string format_permissions(uint32_t mode);	// "0100644":  the type too

/* the names NFS xattr calls may not set or list, case-insensitively:  the
 * three identity keys and FSx for Lustre's file-mtime and file-atime,
 * given as the user-metadata name after its x-amz-meta- prefix */
bool reserved_meta_name(std::string_view name);

/* UNIX1, librgw's per-object blob before the fields (rgw_file_int.h):
 * read for an object that predates them, its bytes as RGWFileHandle has
 * always written them;  its times are real_time's, 32-bit unsigned
 * seconds, a wrap a converted value keeps (A.9) */
struct unix1 {
  uint32_t fh_type = 0;
  uint64_t dev = 0;
  uint64_t size = 0;
  uint64_t nlink = 1;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint32_t mode = 0;
  utime ctime;
  utime mtime;
  utime atime;
  /* absent in an older encoding, which leaves the reader's own value */
  std::optional<uint32_t> version;		// written as 2 always
  std::optional<int64_t> ondisk_version;

  void encode(ceph::buffer::list& bl) const;
  void decode(ceph::buffer::list::const_iterator& bl);
};
WRITE_CLASS_ENCODER(unix1)

} // namespace rgw::unix_fields
