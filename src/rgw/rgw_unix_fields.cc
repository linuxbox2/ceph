// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_unix_fields.h"

#include <algorithm>
#include <cctype>
#include <fmt/format.h>

namespace rgw::unix_fields {

namespace {

std::string_view strip_nul(std::string_view v)
{
  if (!v.empty() && v.back() == '\0') {
    v.remove_suffix(1);
  }
  return v;
}

/* digits only, in the base;  nothing else */
std::optional<uint64_t> parse_digits(std::string_view v, unsigned base)
{
  if (v.empty() || v.size() > 20) {
    return std::nullopt;
  }
  uint64_t n = 0;
  for (char c : v) {
    if (c < '0' || c >= char('0' + base)) {
      return std::nullopt;
    }
    n = n * base + (c - '0');
  }
  return n;
}

bool iequal(std::string_view a, std::string_view b)
{
  return a.size() == b.size() &&
    std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
      return std::tolower(static_cast<unsigned char>(x)) ==
	std::tolower(static_cast<unsigned char>(y));
    });
}

} // anonymous namespace

std::optional<utime> decode_time(const ceph::buffer::list& bl)
{
  utime t;
  try {
    auto it = bl.cbegin();
    decode(t, it);
  } catch (const ceph::buffer::error&) {
    return std::nullopt;
  }
  return t;
}

ceph::buffer::list encode_time(const utime& t)
{
  ceph::buffer::list bl;
  encode(t, bl);
  return bl;
}

std::optional<uint32_t> parse_id(std::string_view v)
{
  auto n = parse_digits(strip_nul(v), 10);
  if (!n || *n > 4294967294ull) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(*n);
}

std::optional<uint32_t> parse_permissions(std::string_view v)
{
  auto n = parse_digits(strip_nul(v), 8);
  if (!n || *n > 0177777) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(*n);
}

std::string format_id(uint32_t id)
{
  return fmt::format("{}", id);
}

std::string format_permissions(uint32_t mode)
{
  return fmt::format("0{:o}", mode);
}

bool reserved_meta_name(std::string_view name)
{
  for (std::string_view r : {"file-owner", "file-group", "file-permissions",
			     "file-mtime", "file-atime"}) {
    if (iequal(name, r)) {
      return true;
    }
  }
  return false;
}

void unix1::encode(ceph::buffer::list& bl) const
{
  using ceph::encode;
  ENCODE_START(3, 1, bl);
  encode(fh_type, bl);
  encode(dev, bl);
  encode(size, bl);
  encode(nlink, bl);
  encode(uid, bl);
  encode(gid, bl);
  encode(mode, bl);
  for (const auto& t : {ctime, mtime, atime}) {
    encode(t.to_real_time(), bl);	// real_time's 32-bit seconds
  }
  encode(uint32_t(2), bl);
  encode(ondisk_version.value_or(0), bl);
  ENCODE_FINISH(bl);
}

void unix1::decode(ceph::buffer::list::const_iterator& bl)
{
  using ceph::decode;
  DECODE_START(3, bl);
  decode(fh_type, bl);
  decode(dev, bl);
  decode(size, bl);
  decode(nlink, bl);
  decode(uid, bl);
  decode(gid, bl);
  decode(mode, bl);
  for (auto* t : {&ctime, &mtime, &atime}) {
    ceph::real_time rt;
    decode(rt, bl);
    *t = utime::from_real_time(rt);
  }
  if (struct_v >= 2) {
    uint32_t v;
    decode(v, bl);
    version = v;
  }
  if (struct_v >= 3) {
    int64_t v;
    decode(v, bl);
    ondisk_version = v;
  }
  DECODE_FINISH(bl);
}

} // namespace rgw::unix_fields
