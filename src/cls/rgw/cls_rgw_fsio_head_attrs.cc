// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "cls_rgw_fsio_head_attrs.h"

#include <array>
#include <sys/stat.h>

namespace cls_rgw_fsio {

namespace uf = rgw::unix_fields;

namespace {

/* the attribute names, as RGW's macros spell them (rgw_common.h is not
 * CLS-safe) */
constexpr std::string_view ACL = "user.rgw.acl";			// RGW_ATTR_ACL
constexpr std::string_view TAGS = "user.rgw.x-amz-tagging";		// RGW_ATTR_TAGS
constexpr std::string_view DELETE_AT = "user.rgw.delete_at";		// RGW_ATTR_DELETE_AT
constexpr std::string_view RESTORE_TYPE = "user.rgw.restore-type";	// RGW_ATTR_RESTORE_TYPE
constexpr uint8_t RESTORE_TEMPORARY = 1;	// rgw::sal::RGWRestoreType::Temporary

const ceph::buffer::list* find(const xattrs_t& x, std::string_view name)
{
  auto i = x.find(std::string(name));
  return i == x.end() ? nullptr : &i->second;
}

std::optional<ceph::real_time> time_field(const xattrs_t& x,
					  std::string_view name)
{
  if (const auto* bl = find(x, name)) {
    if (auto t = uf::decode_time(*bl)) {
      return t->to_real_time();
    }
  }
  return std::nullopt;
}

std::string as_string(const ceph::buffer::list& bl)
{
  return bl.to_str();
}

ceph::buffer::list bl_of(std::string_view s)
{
  ceph::buffer::list bl;
  bl.append(s);
  return bl;
}

/* a grant's permission as the core names it, S3's names */
std::string perm_name(uint32_t p)
{
  switch (p) {
  case RGW_PERM_FULL_CONTROL: return "FULL_CONTROL";
  case RGW_PERM_READ: return "READ";
  case RGW_PERM_WRITE: return "WRITE";
  case RGW_PERM_READ_ACP: return "READ_ACP";
  case RGW_PERM_WRITE_ACP: return "WRITE_ACP";
  default: return std::to_string(p);
  }
}

uint32_t perm_flags(const std::string& n)
{
  if (n == "FULL_CONTROL") return RGW_PERM_FULL_CONTROL;
  if (n == "READ") return RGW_PERM_READ;
  if (n == "WRITE") return RGW_PERM_WRITE;
  if (n == "READ_ACP") return RGW_PERM_READ_ACP;
  if (n == "WRITE_ACP") return RGW_PERM_WRITE_ACP;
  try {
    return std::stoul(n);
  } catch (const std::exception&) {
    return 0;
  }
}

/* a time field written as changed, or removed */
void put_time(xattr_writes_t& w, std::string_view name,
	      const std::optional<ceph::real_time>& before,
	      const std::optional<ceph::real_time>& after)
{
  if (before == after) {
    return;
  }
  if (after) {
    w[std::string(name)] =
      uf::encode_time(uf::utime::from_real_time(*after));
  } else {
    w[std::string(name)] = std::nullopt;
  }
}

} // anonymous namespace

head_attrs load_head_attrs(const xattrs_t& x)
{
  head_attrs head;
  auto& a = head.fields;
  /* UNIX1, for an object that predates the fields (§4.6 Fields) */
  std::optional<uf::unix1> u1;
  if (const auto* bl = find(x, uf::ATTR_UNIX1)) {
    try {
      uf::unix1 u;
      auto it = bl->cbegin();
      u.decode(it);
      u1 = u;
    } catch (const ceph::buffer::error&) {
    }
  }
  /* the identity:  UNIX1's, then the S3 Files POSIX metadata per key */
  if (u1) {
    a.identity = cls_rgw_fsio_identity{u1->uid, u1->gid, u1->mode};
  } else {
    if (const auto* bl = find(x, uf::FILE_OWNER)) {
      if (auto v = uf::parse_id(as_string(*bl))) a.identity.set_uid(*v);
    }
    if (const auto* bl = find(x, uf::FILE_GROUP)) {
      if (auto v = uf::parse_id(as_string(*bl))) a.identity.set_gid(*v);
    }
    if (const auto* bl = find(x, uf::FILE_PERMISSIONS)) {
      if (auto v = uf::parse_permissions(as_string(*bl))) {
	a.identity.set_mode(*v);
      }
    }
  }
  /* the time fields;  an unconverted object's from UNIX1 */
  a.mtime = time_field(x, uf::ATTR_MTIME);
  a.atime = time_field(x, uf::ATTR_ATIME);
  a.ctime = time_field(x, uf::ATTR_CTIME);
  if (u1) {
    if (!a.mtime) a.mtime = u1->mtime.to_real_time();
    if (!a.atime) a.atime = u1->atime.to_real_time();
    if (!a.ctime) a.ctime = u1->ctime.to_real_time();
  }
  a.mtime_set = time_field(x, uf::ATTR_MTIME_SET);
  a.mtime_server = find(x, uf::ATTR_MTIME_SERVER) != nullptr;
  a.wtime = time_field(x, uf::ATTR_WTIME);
  a.publish_time = time_field(x, uf::ATTR_PUBLISH_TIME);
  for (const auto& [k, v] : x) {
    if (k.starts_with(uf::META_PREFIX) &&
	k != uf::FILE_OWNER && k != uf::FILE_GROUP &&
	k != uf::FILE_PERMISSIONS) {
      a.user_meta[k] = as_string(v);
    } else if (is_sys_meta(k)) {
      a.sys_meta[k] = as_string(v);
    }
  }
  if (const auto* bl = find(x, TAGS)) {
    a.tags = *bl;
  }
  if (const auto* bl = find(x, DELETE_AT)) {
    try {
      ceph::real_time t;
      auto it = bl->cbegin();
      decode(t, it);
      a.delete_at = t;
    } catch (const ceph::buffer::error&) {
    }
    if (const auto* rt = find(x, RESTORE_TYPE); rt && rt->length() == 1) {
      a.delete_at_temporary = uint8_t((*rt)[0]) == RESTORE_TEMPORARY;
    }
  }
  std::optional<RGWAccessControlPolicy> policy;
  if (const auto* bl = find(x, ACL)) {
    try {
      RGWAccessControlPolicy p;
      auto it = bl->cbegin();
      p.decode(it);
      a.acl.owner = to_string(p.get_owner().id);
      for (const auto& [grantee, g] : p.get_acl().get_grant_map()) {
	a.acl.grants[grantee] = perm_name(g.get_permission().get_permissions());
      }
      policy = std::move(p);
    } catch (const ceph::buffer::error&) {
    }
  }
  head.policy = std::move(policy);
  head.unix1 = u1;
  return head;
}

xattr_writes_t store_head_attrs(const head_attrs& head,
				const cls_rgw_fsio_attrs& after)
{
  const auto& before = head.fields;
  xattr_writes_t w;
  /* the identity:  only the keys that changed once any exists;  all three
   * when none does (§4.6 Fields, A.8) */
  const auto& b = before.identity;
  const auto& n = after.identity;
  const bool whole = b.empty() || head.unix1;
  auto key = [&](uint8_t f, std::string_view name, uint32_t bv, uint32_t nv,
		 std::string text) {
    if (!n.has(f)) {
      if (b.has(f) && !head.unix1) {
	w[std::string(name)] = std::nullopt;
      }
      return;
    }
    if (whole || !b.has(f) || bv != nv) {
      w[std::string(name)] = bl_of(text);
    }
  };
  key(cls_rgw_fsio_identity::UID, uf::FILE_OWNER, b.uid, n.uid,
      uf::format_id(n.uid));
  key(cls_rgw_fsio_identity::GID, uf::FILE_GROUP, b.gid, n.gid,
      uf::format_id(n.gid));
  key(cls_rgw_fsio_identity::MODE, uf::FILE_PERMISSIONS, b.mode, n.mode,
      uf::format_permissions(n.mode));
  /* the unix fields;  writing any converts an object that predates them,
   * UNIX1 removed (§4.6 Fields) */
  const bool convert = head.unix1.has_value();
  auto time = [&](std::string_view name, const auto& bt, const auto& nt) {
    put_time(w, name, convert ? std::nullopt : bt, nt);
  };
  time(uf::ATTR_MTIME, before.mtime, after.mtime);
  time(uf::ATTR_ATIME, before.atime, after.atime);
  time(uf::ATTR_CTIME, before.ctime, after.ctime);
  time(uf::ATTR_MTIME_SET, before.mtime_set, after.mtime_set);
  time(uf::ATTR_WTIME, before.wtime, after.wtime);
  time(uf::ATTR_PUBLISH_TIME, before.publish_time, after.publish_time);
  if (before.mtime_server != after.mtime_server) {
    if (after.mtime_server) {
      w[std::string(uf::ATTR_MTIME_SERVER)] = ceph::buffer::list{};
    } else {
      w[std::string(uf::ATTR_MTIME_SERVER)] = std::nullopt;
    }
  }
  if (convert) {
    w[std::string(uf::ATTR_UNIX1)] = std::nullopt;
  }
  /* user and system metadata, per name */
  auto names = [&](const std::map<std::string, std::string>& bm,
		   const std::map<std::string, std::string>& nm) {
    for (const auto& [k, v] : nm) {
      auto i = bm.find(k);
      if (i == bm.end() || i->second != v) {
	w[k] = bl_of(v);
      }
    }
    for (const auto& [k, v] : bm) {
      if (!nm.count(k)) {
	w[k] = std::nullopt;
      }
    }
  };
  names(before.user_meta, after.user_meta);
  names(before.sys_meta, after.sys_meta);
  if (!before.tags.contents_equal(after.tags)) {
    if (after.tags.length()) {
      w[std::string(TAGS)] = after.tags;
    } else {
      w[std::string(TAGS)] = std::nullopt;
    }
  }
  if (before.delete_at != after.delete_at) {
    if (after.delete_at) {
      ceph::buffer::list bl;
      encode(*after.delete_at, bl);
      w[std::string(DELETE_AT)] = bl;
    } else {
      w[std::string(DELETE_AT)] = std::nullopt;
    }
  }
  /* the ACL:  the stored policy with the core's owner and grants applied,
   * so display names and grant types it does not carry are kept */
  if (!(before.acl == after.acl)) {
    RGWAccessControlPolicy p = head.policy.value_or(RGWAccessControlPolicy{});
    ACLOwner owner = p.get_owner();
    const auto oid = rgw_owner(parse_owner(after.acl.owner));
    if (!(owner.id == oid)) {
      owner.id = oid;
      owner.display_name.clear();
    }
    RGWAccessControlList acl;
    std::set<std::string> carried;
    for (const auto& [grantee, g] : p.get_acl().get_grant_map()) {
      auto i = after.acl.grants.find(grantee);
      if (i == after.acl.grants.end()) {
	continue;
      }
      ACLGrant ng = g;
      const uint32_t want = perm_flags(i->second);
      if (want != g.get_permission().get_permissions()) {
	if (const auto* u = g.get_user()) {
	  ng.set_canon(u->id, u->name, want);	// a user's, rebuilt
	}
      }
      acl.add_grant(ng);
      carried.insert(grantee);
    }
    for (const auto& [grantee, perm] : after.acl.grants) {
      if (!carried.count(grantee)) {
	ACLGrant ng;
	ng.set_canon(parse_owner(grantee), "", perm_flags(perm));
	acl.add_grant(ng);
      }
    }
    RGWAccessControlPolicy np;
    np.set_owner(owner);
    np.get_acl() = std::move(acl);
    ceph::buffer::list bl;
    np.encode(bl);
    w[std::string(ACL)] = bl;
  }
  return w;
}

void nfs_stat(const head_attrs& head, bool symlink, ceph::real_time head_mtime,
	      struct stat* st, uint8_t* present)
{
  const auto& a = head.fields;
  *present = a.identity.present;
  if (a.identity.has(cls_rgw_fsio_identity::UID)) {
    st->st_uid = a.identity.uid;
  }
  if (a.identity.has(cls_rgw_fsio_identity::GID)) {
    st->st_gid = a.identity.gid;
  }
  /* the type is the key's shape and the symlink field, never the keys' */
  const mode_t type = symlink ? S_IFLNK : S_IFREG;
  if (a.identity.has(cls_rgw_fsio_identity::MODE)) {
    st->st_mode = type | (a.identity.mode & ~S_IFMT);
  } else {
    st->st_mode = type | (st->st_mode & ~S_IFMT);
  }
  /* the last-write states:  present (wtime), a new file never written
   * (mtime_set alone), never touched by NFS (neither:  the head's own
   * time);  an unconverted UNIX1 object as its conversion's mtime_set,
   * UNIX1's ctime, at least the last write */
  std::optional<ceph::real_time> wtime = a.wtime;
  std::optional<ceph::real_time> mtime_set = a.mtime_set;
  if (!wtime && !mtime_set) {
    wtime = head_mtime;
  }
  if (head.unix1 && !mtime_set) {
    mtime_set = std::max(head.unix1->ctime.to_real_time(),
			 wtime.value_or(ceph::real_time{}));
  }
  const auto pub = a.publish_time.value_or(ceph::real_time{});
  ceph::real_time mtime;
  if (a.mtime && mtime_set && (!wtime || *mtime_set >= *wtime)) {
    mtime = *a.mtime;			// a tie goes to the explicit time
    if (a.mtime_server) {
      mtime = std::max(mtime, pub);
    }
  } else {
    mtime = std::max(wtime.value_or(head_mtime), pub);
  }
  st->st_mtim = ceph::real_clock::to_timespec(mtime);
  st->st_ctim = ceph::real_clock::to_timespec(a.ctime.value_or(head_mtime));
  st->st_atim = ceph::real_clock::to_timespec(a.atime.value_or(head_mtime));
}

} // namespace cls_rgw_fsio
