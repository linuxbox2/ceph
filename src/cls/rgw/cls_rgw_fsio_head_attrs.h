// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* A head's attributes as the attribute core reads them (FSIO design §3.5,
 * §4.6 Fields):  loaded from its xattrs into `cls_rgw_fsio_attrs`, and
 * stored back as the writes that change only what changed;  every other
 * xattr is the caller's, untouched.  RADOS, unversioned, a FSIO-served
 * bucket:  the identity is the S3 Files POSIX metadata. */

#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <string>

#include "include/buffer.h"
#include "rgw/rgw_acl.h"
#include "rgw/rgw_unix_fields.h"
#include "cls_rgw_fsio_attrs.h"

namespace cls_rgw_fsio {

using xattrs_t = std::map<std::string, ceph::buffer::list>;

/* a head's attributes:  the core's fields, and what they do not carry --
 * the ACL as stored, with the display names and grant types the core's
 * owner-and-grants view drops, and UNIX1 for an object that predates the
 * fields */
struct head_attrs {
  cls_rgw_fsio_attrs fields;
  std::optional<RGWAccessControlPolicy> policy;
  std::optional<rgw::unix_fields::unix1> unix1;
};

/* the system metadata (§3.5):  the attributes that describe the bytes */
inline constexpr std::array<std::string_view, 7> SYS_META = {
  "user.rgw.content_type", "user.rgw.content_encoding",
  "user.rgw.cache_control", "user.rgw.content_disposition",
  "user.rgw.content_language", "user.rgw.expires",
  "user.rgw.x-amz-website-redirect-location"};
inline bool is_sys_meta(std::string_view name)
{
  return std::find(SYS_META.begin(), SYS_META.end(), name) != SYS_META.end();
}

/* the xattrs a head's attributes are loaded from, which the unversioned
 * publish's CLS head write writes, not RGW's (§3.5, §4.6) */
inline bool is_head_attr(std::string_view name)
{
  namespace uf = rgw::unix_fields;
  return name == "user.rgw.acl" || name == "user.rgw.x-amz-tagging" ||
    name == "user.rgw.delete_at" || name == uf::ATTR_UNIX1 ||
    name.starts_with(uf::ATTR_PREFIX) || name.starts_with(uf::META_PREFIX) ||
    is_sys_meta(name);
}

/* the head's xattrs to the core's view:  the unix fields, the identity
 * (UNIX1's for an object that predates the fields, else the S3 Files POSIX
 * metadata, per key), user metadata but the identity keys, the system
 * metadata, S3 tags, the expiry and a temporary restore's, the ACL */
head_attrs load_head_attrs(const xattrs_t& x);

/* the writes that turn `before` into `after`:  a value to set, or
 * nullopt to remove;  an identity key or a unix field written only when it
 * changed, and the ACL rebuilt from the stored policy */
using xattr_writes_t =
  std::map<std::string, std::optional<ceph::buffer::list>>;
xattr_writes_t store_head_attrs(const head_attrs& before,
				const cls_rgw_fsio_attrs& after);

/* §4.6:  what NFS shows of a head, into `st`:  the identity fields present
 * (`present`, cls_rgw_fsio_identity's mask;  the export's defaults are
 * the caller's for the rest), a symlink's type, and the times --
 * the mtime by the last-write states (§4.6, A.4), ctime and atime by
 * field, then the head's own time.  `head_mtime` is the head's RADOS
 * mtime;  an object that predates the fields shows as its conversion
 * will */
void nfs_stat(const head_attrs& head, bool symlink, ceph::real_time head_mtime,
	      struct stat* st, uint8_t* present);

} // namespace cls_rgw_fsio
