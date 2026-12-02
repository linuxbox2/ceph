// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The stored formats of an object's NFS attributes (FSIO design §4.6):
 * the time fields, the S3 Files POSIX metadata's value grammar, and UNIX1
 * against the bytes RGWFileHandle wrote before its format moved */

#include <gtest/gtest.h>

#include "rgw/rgw_unix_fields.h"

using namespace rgw::unix_fields;

namespace {

/* UNIX1 as RGWFileHandle::encode() wrote it before the move, at a given
 * struct version:  version 1 without the format version or the on-disk
 * version, 2 without the on-disk version */
ceph::buffer::list old_unix1(uint8_t v, uint32_t fh_type, uint64_t dev,
			     uint64_t size, uint64_t nlink, uint32_t uid,
			     uint32_t gid, uint32_t mode, const timespec& ct,
			     const timespec& mt, const timespec& at,
			     int64_t fov)
{
  ceph::buffer::list bl;
  ENCODE_START(v, 1, bl);
  encode(fh_type, bl);
  encode(dev, bl);
  encode(size, bl);
  encode(nlink, bl);
  encode(uid, bl);
  encode(gid, bl);
  encode(mode, bl);
  for (const auto& t : {ct, mt, at}) {
    encode(ceph::real_clock::from_timespec(t), bl);
  }
  if (v >= 2) {
    encode(uint32_t(2), bl);
  }
  if (v >= 3) {
    encode(fov, bl);
  }
  ENCODE_FINISH(bl);
  return bl;
}

} // anonymous namespace

/* signed seconds:  before 1970 and past 2106, which real_time's 32-bit
 * encoding loses */
TEST(RGWUnixFields, TimeRoundTrips)
{
  for (const auto t : {utime{0, 0}, utime{-315619200, 5},
		       utime{4400000000, 999999999}, utime{1764000000, 1}}) {
    const auto bl = encode_time(t);
    const auto back = decode_time(bl);
    ASSERT_TRUE(back);
    EXPECT_EQ(t, *back);
  }
  ceph::buffer::list junk;
  junk.append("xy");
  EXPECT_FALSE(decode_time(junk)) << "undecodable reads as absent";
  EXPECT_LT((utime{-1, 0}), (utime{0, 0}));
  EXPECT_LT((utime{5, 1}), (utime{5, 2}));
}

TEST(RGWUnixFields, IdGrammar)
{
  EXPECT_EQ(std::optional<uint32_t>(0), parse_id("0"));
  EXPECT_EQ(std::optional<uint32_t>(1000), parse_id("1000"));
  EXPECT_EQ(std::optional<uint32_t>(1000), parse_id(std::string("1000\0", 5)))
    << "RADOS's trailing NUL";
  EXPECT_EQ(std::optional<uint32_t>(4294967294u), parse_id("4294967294"));
  for (std::string_view bad : {"4294967295", "", "-1", "+1", " 1", "1 ",
			       "1,2", "0x10", "1a", "99999999999999999999999"}) {
    EXPECT_FALSE(parse_id(bad)) << bad;
  }
  EXPECT_EQ("1000", format_id(1000));
}

TEST(RGWUnixFields, PermissionsGrammar)
{
  EXPECT_EQ(std::optional<uint32_t>(0644), parse_permissions("0644"));
  EXPECT_EQ(std::optional<uint32_t>(0644), parse_permissions("644"))
    << "the leading 0 optional";
  EXPECT_EQ(std::optional<uint32_t>(0100644), parse_permissions("0100644"));
  EXPECT_EQ(std::optional<uint32_t>(0120777), parse_permissions("0120777"));
  EXPECT_EQ(std::optional<uint32_t>(0600),
	    parse_permissions(std::string("0600\0", 5)));
  for (std::string_view bad : {"", "0o644", "8", "0200000", "-644", " 644",
			       "644,600", "0x1a4"}) {
    EXPECT_FALSE(parse_permissions(bad)) << bad;
  }
  EXPECT_EQ("0100644", format_permissions(0100644));
  EXPECT_EQ("040755", format_permissions(040755));
  EXPECT_EQ(std::optional<uint32_t>(040755),
	    parse_permissions(format_permissions(040755)));
}

TEST(RGWUnixFields, ReservedNames)
{
  for (std::string_view n : {"file-owner", "File-Group", "FILE-PERMISSIONS",
			     "file-mtime", "file-atime"}) {
    EXPECT_TRUE(reserved_meta_name(n)) << n;
  }
  for (std::string_view n : {"file-ownerx", "owner", "file-ctime", ""}) {
    EXPECT_FALSE(reserved_meta_name(n)) << n;
  }
}

/* UNIX1's bytes are what RGWFileHandle always wrote:  decoded as before
 * and re-encoded byte for byte;  an older version leaves the reader's
 * version fields unset */
TEST(RGWUnixFields, Unix1MatchesTheOldBytes)
{
  const timespec ct{1700000000, 1}, mt{1700000001, 2}, at{1700000002, 3};
  for (uint8_t v : {1, 2, 3}) {
    const auto bytes = old_unix1(v, 3, 7, 4096, 1, 1000, 100, 0100644,
				 ct, mt, at, 42);
    unix1 u;
    auto it = bytes.cbegin();
    u.decode(it);
    EXPECT_EQ(3u, u.fh_type);
    EXPECT_EQ(7u, u.dev);
    EXPECT_EQ(4096u, u.size);
    EXPECT_EQ(1u, u.nlink);
    EXPECT_EQ(1000u, u.uid);
    EXPECT_EQ(100u, u.gid);
    EXPECT_EQ(0100644u, u.mode);
    EXPECT_EQ(utime::from_timespec(ct), u.ctime);
    EXPECT_EQ(utime::from_timespec(mt), u.mtime);
    EXPECT_EQ(utime::from_timespec(at), u.atime);
    EXPECT_EQ(v >= 2, u.version.has_value()) << int(v);
    EXPECT_EQ(v >= 3, u.ondisk_version.has_value()) << int(v);
    if (v == 3) {
      EXPECT_EQ(42, *u.ondisk_version);
      ceph::buffer::list again;
      u.encode(again);
      EXPECT_TRUE(again.contents_equal(bytes)) << "not the old bytes";
    }
  }
}
