// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* librgw's handle key, version 3 (FSIO_RADOS_DESIGN.md §3, DECISIONS
 * 2026-12-04):  the hash of a bucket's full name and the hash of an object
 * key, with no mounting user and no export, so an object has one key on
 * every gateway.  Shared by librgw and by RGW's senders of FSIO
 * invalidations, which name objects by it (§4.4). */

#pragma once

#include <cstdint>
#include <string_view>

#include "xxhash.h"
#include "include/rados/rgw_file.h"

namespace rgw {

inline constexpr uint64_t fh_key_seed = 8675309;
inline constexpr uint32_t fh_key_version = 3;

inline uint64_t fh_key_hash(std::string_view s)
{
  return XXH64(s.data(), s.size(), fh_key_seed);
}

/* `bucket`:  the bucket's full name as rgw_bucket::get_namespaced_name()
 * renders it, `tenant/name`, or the name when the tenant is empty.  The
 * tenant only tells same-named buckets of a tenanted installation apart;
 * tenants are deprecated, not a part of the model this strengthens, and
 * an empty one adds nothing */
inline rgw_fh_hk fh_hk_bucket(std::string_view bucket)
{
  const auto b = fh_key_hash(bucket);
  return rgw_fh_hk{b, b};
}

/* `key`:  the object's full key within the bucket */
inline rgw_fh_hk fh_hk_object(std::string_view bucket, std::string_view key)
{
  return rgw_fh_hk{fh_key_hash(bucket), fh_key_hash(key)};
}

} // namespace rgw
