// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "cls_rgw_fsio_attrs.h"
#include "cls_rgw_fsio.h"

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
  auto& id = a.identity;
  if (c.uid) id.set_uid(*c.uid);
  if (c.gid) id.set_gid(*c.gid);
  if (c.mode) id.set_mode(*c.mode);
  if (id.has(id.MODE) && (((c.uid || c.gid) && !creation) ||
			  (c.clear_setid && !c.mode))) {
    id.mode = clear_setid(id.mode);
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

/* stage 3:  whether key `a` was written after key `b`:  on one instance
 * by its op's mtime, else by the record's sequence */
bool key_later(const cls_rgw_fsio_change_key& a,
	       const cls_rgw_fsio_change_key& b)
{
  if (!a.no_target && !b.no_target && a.instance == b.instance) {
    return a.instance_mtime > b.instance_mtime;
  }
  return a.seq > b.seq;
}

bool needed(const attr_state& s, const std::string& key)
{
  return s.bound.count(key) ||
    std::any_of(s.sessions.begin(), s.sessions.end(),
		[&](const auto& p) {
		  return p.second.parent_lineage_tag == key;
		});
}

} // anonymous namespace

void attrs_first_write(attr_state& s, const cls_rgw_fsio_id& cs,
		       bool privileged, ceph::real_time now)
{
  auto& sa = s.sessions[cs];
  sa.data_written = true;
  sa.last_write = now;
  if (!privileged) {
    sa.unpriv_written = true;
  }
}

bool attrs_clear_setid(attr_state& s, const cls_rgw_fsio_id& cs)
{
  s.sessions[cs].unpriv_written = true;
  auto& id = s.head.identity;
  if (!id.has(cls_rgw_fsio_identity::MODE) ||
      clear_setid(id.mode) == id.mode) {
    return false;
  }
  id.mode = clear_setid(id.mode);
  return true;
}

void attrs_data_write(attr_state& s, const cls_rgw_fsio_id& cs,
		      bool privileged, ceph::real_time now)
{
  attrs_first_write(s, cs, privileged, now);
  if (!privileged) {
    attrs_clear_setid(s, cs);
  }
}

void attrs_setattrs(attr_state& s, const cls_rgw_fsio_change& c,
		    bool creation, ceph::real_time now)
{
  apply(s.head, c, creation);
  s.head.ctime = later_than(s.head.ctime, now);
  /* a deliberate setid set:  the publish's mask no longer applies */
  if (c.mode && s.head.identity.has(cls_rgw_fsio_identity::MODE) &&
      (s.head.identity.mode & (S_ISUID | S_ISGID))) {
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

attrs_published attrs_live(const attr_state& s, const cls_rgw_fsio_id& cs)
{
  const auto& sa = s.sessions.at(cs);
  const auto& key = sa.parent_lineage_tag;
  auto ra = key ? s.replaced.find(*key) : s.replaced.end();
  attrs_published out;
  out.replaced = fsio_content_replaced(s.lineage_tag, s.replaced, key);
  auto& a = out.attrs;
  if (!out.replaced) {
    a = s.head;
  } else if (ra != s.replaced.end()) {
    /* §3.5:  the parent's attributes with every change applied;  with no
     * parent object (a versioned creation, none current), the changes
     * alone, its no-target ones among them */
    if (ra->second.parent_attrs) {
      a = *ra->second.parent_attrs;
    }
    apply(a, effective_changes(ra->second), true);
  }
  a.tags = fsio_publish_tags(s.lineage_tag, s.head.tags, s.replaced, key);
  if (a.identity.has(cls_rgw_fsio_identity::MODE) && sa.unpriv_written) {
    a.identity.mode = clear_setid(a.identity.mode);
  }
  return out;
}

attrs_published attrs_publish(attr_state& s, const cls_rgw_fsio_id& cs,
			      const std::string& publisher,
			      ceph::real_time now,
			      const std::string& new_lineage_tag)
{
  const auto sa = s.sessions.at(cs);
  const auto& key = sa.parent_lineage_tag;
  attrs_published out = attrs_live(s, cs);
  auto& a = out.attrs;
  if (!out.replaced) {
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
    a.acl = fsio_put_default_acl(publisher);
  }
  if (a.delete_at_temporary) {
    a.delete_at.reset();
    a.delete_at_temporary = false;
  }
  a.wtime = sa.last_write;
  a.publish_time = now;
  a.ctime = later_than(s.head.ctime, now);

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

void attrs_prune(attr_state& s)
{
  std::erase_if(s.replaced, [&](const auto& r) { return !needed(s, r.first); });
}

void attrs_olh_change(cls_rgw_fsio_replaced_attrs& ra,
		      const cls_rgw_fsio_change& c, bool creation,
		      const std::string& instance,
		      ceph::real_time instance_mtime, bool no_target)
{
  const cls_rgw_fsio_change_key k{instance, instance_mtime, ++ra.seq,
				  no_target};
  /* whether the attribute's entry is this op's to write */
  auto take = [&](const std::string& name) {
    auto i = ra.keys.find(name);
    if (i != ra.keys.end() && i->second.instance == instance &&
	i->second.no_target == no_target &&
	i->second.instance_mtime >= instance_mtime &&
	!FSIO_SKIP_CHECK(V_ORDER_KEY_ON_ONE_INSTANCE)) {
      return false;
    }
    ra.keys[name] = k;
    return true;
  };
  auto& into = ra.changes;
  if (c.uid && take("uid")) {
    into.uid = c.uid;
  }
  if (c.gid && take("gid")) {
    into.gid = c.gid;
  }
  /* the raw mode and the chown's clear apart, each keyed:
   * effective_changes() orders them */
  if (c.mode && take("mode")) {
    into.mode = c.mode;
  }
  if ((c.uid || c.gid) && !creation && take("setid_clear")) {
    into.clear_setid = true;
  }
  if (c.mtime && take("mtime")) {
    into.mtime = c.mtime;
    into.mtime_set = c.mtime_set;
    into.mtime_server = c.mtime_server;
  }
  if (c.atime && take("atime")) {
    into.atime = c.atime;
  }
  for (const auto& [name, v] : c.user_meta) {
    if (take("meta:" + name)) {
      into.user_meta[name] = v;
    }
  }
}

cls_rgw_fsio_change effective_changes(const cls_rgw_fsio_replaced_attrs& ra)
{
  auto c = ra.changes;
  if (ra.keys.empty() || !c.clear_setid || !c.mode) {
    return c;
  }
  const auto m = ra.keys.find("mode");
  const auto x = ra.keys.find("setid_clear");
  if (m != ra.keys.end() && x != ra.keys.end() &&
      key_later(x->second, m->second) &&
      !FSIO_SKIP_CHECK(V_SETID_CLEAR_BY_KEYS)) {
    c.mode = clear_setid(*c.mode);
  }
  c.clear_setid = false;
  return c;
}

cls_rgw_fsio_change no_target_changes(const cls_rgw_fsio_replaced_attrs& ra)
{
  cls_rgw_fsio_replaced_attrs nt;
  const auto& c = ra.changes;
  auto& d = nt.changes;
  for (const auto& [n, k] : ra.keys) {
    if (!k.no_target) {
      continue;
    }
    nt.keys[n] = k;
    if (n == "uid") {
      d.uid = c.uid;
    } else if (n == "gid") {
      d.gid = c.gid;
    } else if (n == "mode") {
      d.mode = c.mode;
    } else if (n == "setid_clear") {
      d.clear_setid = c.clear_setid;
    } else if (n == "mtime") {
      d.mtime = c.mtime;
      d.mtime_set = c.mtime_set;
      d.mtime_server = c.mtime_server;
    } else if (n == "atime") {
      d.atime = c.atime;
    } else if (n.starts_with("meta:")) {
      const auto name = n.substr(5);
      if (auto i = c.user_meta.find(name); i != c.user_meta.end()) {
	d.user_meta[name] = i->second;
      }
    }
  }
  return effective_changes(nt);
}

void attrs_versioned_no_target(attr_state& s, const cls_rgw_fsio_id& cs)
{
  const auto& sa = s.sessions.at(cs);
  if (!sa.parent_lineage_tag ||
      fsio_content_replaced(s.lineage_tag, s.replaced, sa.parent_lineage_tag)) {
    return;
  }
  if (auto ra = s.replaced.find(*sa.parent_lineage_tag);
      ra != s.replaced.end()) {
    apply(s.head, no_target_changes(ra->second), true);
  }
}

} // namespace cls_rgw_fsio
