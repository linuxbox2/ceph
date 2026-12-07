// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* Between the attribute core's types (cls/rgw/cls_rgw_fsio_attrs.h) and
 * the attribute oracle's (src/test/fsio/fsio_attr_oracle.h):  the core's
 * unit test and the model checker compare the two through these.  The
 * oracle's Time is ns since the epoch;  its tags token is the tag set's
 * bytes. */

#pragma once

#include <fmt/format.h>

#include "cls/rgw/cls_rgw_fsio_attrs.h"
#include "fsio_attr_oracle.h"

namespace fsio_attr {

namespace o = fsio::oracle;

inline ceph::real_time rt(o::Time t)
{
  return ceph::real_time(std::chrono::nanoseconds(t));
}

inline std::optional<ceph::real_time> rt(const std::optional<o::Time>& t)
{
  if (!t) {
    return std::nullopt;
  }
  return rt(*t);
}

inline std::optional<o::Time> ot(const std::optional<ceph::real_time>& t)
{
  if (!t) {
    return std::nullopt;
  }
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    t->time_since_epoch()).count();
}

inline cls_rgw_fsio_attrs to_core(const o::Attrs& a)
{
  cls_rgw_fsio_attrs c;
  c.identity.present = a.identity.present;
  c.identity.uid = a.identity.uid;
  c.identity.gid = a.identity.gid;
  c.identity.mode = a.identity.mode;
  c.mtime = rt(a.mtime);
  c.mtime_set = rt(a.mtime_set);
  c.mtime_server = a.mtime_server;
  c.wtime = rt(a.wtime);
  c.publish_time = rt(a.publish_time);
  c.ctime = rt(a.ctime);
  c.atime = rt(a.atime);
  c.user_meta = a.user_meta;
  c.sys_meta = a.sys_meta;
  c.acl = cls_rgw_fsio_acl{a.acl.owner, a.acl.grants};
  c.tags.append(a.tags);
  c.delete_at = rt(a.delete_at);
  c.delete_at_temporary = a.delete_at_temporary;
  return c;
}

inline o::Attrs to_oracle(const cls_rgw_fsio_attrs& c)
{
  o::Attrs a;
  a.identity.present = c.identity.present;
  a.identity.uid = c.identity.uid;
  a.identity.gid = c.identity.gid;
  a.identity.mode = c.identity.mode;
  a.mtime = ot(c.mtime);
  a.mtime_set = ot(c.mtime_set);
  a.mtime_server = c.mtime_server;
  a.wtime = ot(c.wtime);
  a.publish_time = ot(c.publish_time);
  a.ctime = ot(c.ctime);
  a.atime = ot(c.atime);
  a.user_meta = c.user_meta;
  a.sys_meta = c.sys_meta;
  a.acl = o::Acl{c.acl.owner, c.acl.grants};
  a.tags = c.tags.to_str();
  a.delete_at = ot(c.delete_at);
  a.delete_at_temporary = c.delete_at_temporary;
  return a;
}

inline cls_rgw_fsio_change to_core(const o::RgwFileChange& c)
{
  cls_rgw_fsio_change x;
  x.uid = c.uid;
  x.gid = c.gid;
  x.mode = c.mode;
  if (c.mtime_set) {
    x.mtime = rt(*c.mtime_set);
    x.mtime_set = rt(c.now);
    x.mtime_server = c.server_time;
  }
  x.atime = rt(c.atime);
  x.user_meta = c.user_meta;
  return x;
}

inline std::string show(const o::Attrs& a)
{
  std::string s;
  if (a.identity.has(o::Identity::UID)) {
    s += fmt::format("uid={} ", a.identity.uid);
  }
  if (a.identity.has(o::Identity::GID)) {
    s += fmt::format("gid={} ", a.identity.gid);
  }
  if (a.identity.has(o::Identity::MODE)) {
    s += fmt::format("mode={:o} ", a.identity.mode);
  }
  s += fmt::format("acl.owner={} acl.grants={} tags={} ctime={} wtime={} "
		   "delete_at={}", a.acl.owner, a.acl.grants.size(), a.tags,
		   a.ctime.value_or(-1), a.wtime.value_or(-1),
		   a.delete_at.value_or(-1));
  return s;
}

} // namespace fsio_attr
