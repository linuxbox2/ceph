// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "cls_rgw_fsio_attrs.h"

#include <sys/stat.h>

#include <algorithm>

cls_rgw_fsio_acl fsio_put_default_acl(const std::string& owner)
{
  return cls_rgw_fsio_acl{owner, {{owner, "FULL_CONTROL"}}};
}

namespace cls_rgw_fsio {

namespace {

/* the setuid mask and the conditional clear:  S_ISUID, and S_ISGID when
 * S_IXGRP is set */
uint32_t clear_setid(uint32_t mode)
{
  mode &= ~uint32_t(S_ISUID);
  if (mode & S_IXGRP) {
    mode &= ~uint32_t(S_ISGID);
  }
  return mode;
}

ceph::real_time later_than(const std::optional<ceph::real_time>& prev,
			   ceph::real_time now)
{
  if (!prev) {
    return now;
  }
  return std::max(now, *prev + std::chrono::nanoseconds(1));
}

/* a change applied to attributes:  the fields it sets, the chown clear */
void apply(cls_rgw_fsio_attrs& a, const cls_rgw_fsio_change& c,
	   bool creation)
{
  if (c.uid || c.gid || c.mode) {
    auto id = a.identity.value_or(cls_rgw_fsio_identity{});
    if (c.uid) id.uid = *c.uid;
    if (c.gid) id.gid = *c.gid;
    if (c.mode) id.mode = *c.mode;
    if ((c.uid || c.gid) && !creation) {
      id.mode = clear_setid(id.mode);
    }
    if (c.clear_setid && !c.mode) {
      id.mode = clear_setid(id.mode);
    }
    a.identity = id;
  }
  if (c.mtime) {
    a.mtime = c.mtime;
    a.mtime_set = c.mtime_set;
    a.mtime_server = c.mtime_server;
  }
  if (c.atime) {
    a.atime = c.atime;
  }
  for (const auto& [k, v] : c.user_meta) {
    if (v) {
      a.user_meta[k] = *v;
    } else {
      a.user_meta.erase(k);
    }
  }
}

/* a change added to a record's `changes`:  per attribute its last value;
 * the head's identity is the replacing object's, so only the fields the
 * change sets are kept, and a chown's clear is kept to apply to the
 * parent's mode */
void merge(cls_rgw_fsio_change& into, const cls_rgw_fsio_change& c,
	   bool creation)
{
  if (c.uid) into.uid = c.uid;
  if (c.gid) into.gid = c.gid;
  if (c.mode) {
    into.mode = c.mode;
    into.clear_setid = false;
  }
  if ((c.uid || c.gid) && !creation) {
    if (into.mode) {
      into.mode = clear_setid(*into.mode);
    } else {
      into.clear_setid = true;
    }
  }
  if (c.mtime) {
    into.mtime = c.mtime;
    into.mtime_set = c.mtime_set;
    into.mtime_server = c.mtime_server;
  }
  if (c.atime) {
    into.atime = c.atime;
  }
  for (const auto& [k, v] : c.user_meta) {
    into.user_meta[k] = v;
  }
}

bool needed(const attr_state& s, const std::string& key)
{
  return std::any_of(s.sessions.begin(), s.sessions.end(),
		     [&](const auto& p) {
		       return p.second.parent_lineage_tag == key;
		     });
}

} // anonymous namespace

void attrs_create(attr_state& s, const std::string& lineage_tag)
{
  s.lineage_tag = lineage_tag;
}

void attrs_join(attr_state& s, const cls_rgw_fsio_id& cs)
{
  auto [i, added] = s.sessions.try_emplace(cs);
  if (added) {
    i->second.parent_lineage_tag = s.lineage_tag;
  }
}

void attrs_construct(attr_state& s, const cls_rgw_fsio_id& from,
		     const cls_rgw_fsio_id& to, attrs_built built)
{
  if (from == to) {
    return;
  }
  auto i = s.sessions.find(from);
  const bool had = i != s.sessions.end();
  cls_rgw_fsio_session_attrs sa;
  if (had) {
    sa = i->second;
    s.sessions.erase(i);
  }
  const auto old = sa.parent_lineage_tag;
  if (s.sessions.count(to)) {
    /* joined:  the session there is its */
    if (old && !needed(s, *old)) {
      s.replaced.erase(*old);
    }
    return;
  }
  if (built != attrs_built::deferred || !had) {
    sa.parent_lineage_tag = s.lineage_tag;
  }
  const auto& now = sa.parent_lineage_tag;
  if (built == attrs_built::head_rekey && old && now && *old != *now) {
    if (auto r = s.replaced.find(*old);
	r != s.replaced.end() && !s.replaced.count(*now)) {
      s.replaced[*now] = r->second;
    }
  }
  s.sessions[to] = sa;
  if (old && old != now && !needed(s, *old)) {
    s.replaced.erase(*old);
  }
}

void attrs_data_write(attr_state& s, const cls_rgw_fsio_id& cs,
		      bool privileged, ceph::real_time now)
{
  auto& sa = s.sessions[cs];
  sa.data_written = true;
  sa.last_write = now;
  if (!privileged) {
    sa.unpriv_written = true;
    if (s.head.identity) {
      s.head.identity->mode = clear_setid(s.head.identity->mode);
    }
  }
}

void attrs_setattrs(attr_state& s, const cls_rgw_fsio_change& c,
		    bool creation, ceph::real_time now)
{
  apply(s.head, c, creation);
  s.head.ctime = later_than(s.head.ctime, now);
  /* a deliberate setid set:  the publish's mask no longer applies */
  if (c.mode && s.head.identity &&
      (s.head.identity->mode & (S_ISUID | S_ISGID))) {
    for (auto& [cs, sa] : s.sessions) {
      sa.unpriv_written = false;
    }
  }
  for (auto& [key, ra] : s.replaced) {
    if (key != s.lineage_tag || ra.replaced) {
      merge(ra.changes, c, creation);
      ra.replaced = true;
    }
  }
}

void attrs_replace(attr_state& s, bool removal)
{
  if (s.lineage_tag && needed(s, *s.lineage_tag)) {
    auto& ra = s.replaced[*s.lineage_tag];
    if (!ra.replaced) {
      ra.parent_attrs = s.head;
    }
    if (removal) {
      ra.replaced = true;
    }
  }
  if (removal) {
    s.head = cls_rgw_fsio_attrs{};
    s.object = false;
    s.lineage_tag.reset();
  }
}

attrs_published attrs_publish(attr_state& s, const cls_rgw_fsio_id& cs,
			      const std::string& publisher,
			      ceph::real_time now,
			      const std::string& new_lineage_tag)
{
  const auto sa = s.sessions.at(cs);
  const auto& key = sa.parent_lineage_tag;
  auto ra = key ? s.replaced.find(*key) : s.replaced.end();
  attrs_published out;
  /* no tag is the same content as nothing:  a parent of none, or a head
   * of none, is replaced */
  out.replaced = !key || !s.lineage_tag || *key != *s.lineage_tag ||
    (ra != s.replaced.end() && ra->second.replaced);

  cls_rgw_fsio_attrs a;
  if (!out.replaced) {
    a = s.head;
    if (a.acl.owner.empty()) {
      a.acl = fsio_put_default_acl(publisher);
    } else if (a.acl.owner != publisher) {
      auto acl = fsio_put_default_acl(publisher);
      for (const auto& [grantee, perm] : a.acl.grants) {
	if (grantee != a.acl.owner && grantee != publisher) {
	  acl.grants[grantee] = perm;
	}
      }
      a.acl = acl;
    }
  } else {
    if (ra != s.replaced.end() && ra->second.parent_attrs) {
      a = *ra->second.parent_attrs;
      apply(a, ra->second.changes, true);
    }
    a.acl = fsio_put_default_acl(publisher);
  }
  if (a.delete_at_temporary) {
    a.delete_at.reset();
    a.delete_at_temporary = false;
  }
  a.wtime = sa.last_write;
  a.publish_time = now;
  a.ctime = later_than(s.head.ctime, now);
  if (a.identity && sa.unpriv_written) {
    a.identity->mode = clear_setid(a.identity->mode);
  }
  out.attrs = a;

  /* the publish replaces the head's content for every other session
   * whose parent it is */
  s.sessions.erase(cs);
  attrs_replace(s, false);
  s.head = a;
  s.object = true;
  s.lineage_tag = new_lineage_tag;
  if (key && !needed(s, *key)) {
    s.replaced.erase(*key);
  }
  return out;
}

void attrs_finalize(attr_state& s, const cls_rgw_fsio_id& from,
		    const cls_rgw_fsio_id& to)
{
  auto i = s.sessions.find(from);
  if (i == s.sessions.end() || from == to) {
    return;
  }
  s.sessions[to] = i->second;
  s.sessions.erase(i);
}

void attrs_discard(attr_state& s, const cls_rgw_fsio_id& cs)
{
  auto i = s.sessions.find(cs);
  if (i == s.sessions.end()) {
    return;
  }
  const auto key = i->second.parent_lineage_tag;
  s.sessions.erase(i);
  if (key && !needed(s, *key)) {
    s.replaced.erase(*key);
  }
}

} // namespace cls_rgw_fsio
