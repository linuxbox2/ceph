// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "fsio_attr_oracle.h"

#include <sys/stat.h>

#include <algorithm>
#include <stdexcept>

namespace fsio::oracle {

Acl put_default_acl(const std::string& owner)
{
  return Acl{owner, {{owner, "FULL_CONTROL"}}};
}

namespace {

/* the key as the history leaves it:  the head's attributes (an S3
 * object's, a created head's, or a tracking-only head's), whether an S3
 * object exists, and its content's lineage, a number that changes
 * whenever the content does */
struct Key {
  bool exists = false;
  Attrs head;
  uint64_t lineage = 0;
};

/* §4.6:  the setuid mask, and the conditional clear:  S_ISUID, and
 * S_ISGID when S_IXGRP is set */
uint32_t clear_setid(uint32_t mode)
{
  mode &= ~uint32_t(S_ISUID);
  if (mode & S_IXGRP) {
    mode &= ~uint32_t(S_ISGID);
  }
  return mode;
}

bool has_setid(uint32_t mode)
{
  return mode & (S_ISUID | S_ISGID);
}

Time later_than(const std::optional<Time>& prev, Time now)
{
  return prev ? std::max(now, *prev + 1) : now;
}

/* an rgw_file change applied to attributes:  §3.5's "During a write
 * session" column, §4.6's chown clear */
void apply_change(Attrs& a, const RgwFileChange& c)
{
  if (c.uid || c.gid || c.mode) {
    Identity id = a.identity.value_or(Identity{});
    if (c.uid) id.uid = *c.uid;
    if (c.gid) id.gid = *c.gid;
    if (c.mode) id.mode = *c.mode;
    /* the chown clear:  on the mode the request leaves, every caller,
     * creations exempt */
    if ((c.uid || c.gid) && !c.creation) {
      id.mode = clear_setid(id.mode);
    }
    a.identity = id;
  }
  if (c.mtime_set) {
    a.mtime = *c.mtime_set;
    a.mtime_set = c.now;
    a.mtime_server = c.server_time;
  }
  if (c.atime) {
    a.atime = *c.atime;
  }
  for (const auto& [k, v] : c.user_meta) {
    if (v) {
      a.user_meta[k] = *v;
    } else {
      a.user_meta.erase(k);
    }
  }
  a.ctime = later_than(a.ctime, c.now);
}

Attrs without_times(Attrs a)
{
  a.mtime.reset();
  a.mtime_set.reset();
  a.mtime_server = false;
  a.wtime.reset();
  a.publish_time.reset();
  a.ctime.reset();
  a.atime.reset();
  return a;
}

/* the first writer join of `session`, which begins it */
size_t session_start(const Log& log, SessionId session, size_t at)
{
  for (size_t i = 0; i < at; ++i) {
    if (const auto* j = std::get_if<Join>(&log[i]);
	j && j->session == session && j->writer) {
      return i;
    }
  }
  throw std::invalid_argument("a publish of a session no writer joined");
}

Key replay(const Log& log, size_t upto);

/* one event's effect on the key */
void step(Key& k, const Log& log, size_t i, uint64_t& next_lineage)
{
  const Event& e = log[i];
  if (const auto* w = std::get_if<DataWrite>(&e)) {
    /* §4.6:  an unprivileged data write's conditional clear */
    if (!w->privileged && k.head.identity) {
      k.head.identity->mode = clear_setid(k.head.identity->mode);
    }
  } else if (const auto* c = std::get_if<RgwFileChange>(&e)) {
    apply_change(k.head, *c);
  } else if (const auto* p = std::get_if<S3Put>(&e)) {
    /* "What the other writers do", S3 PUT:  the request's attributes,
     * no time fields, new content */
    k.head = without_times(p->request);
    if (k.head.acl.owner.empty()) {
      k.head.acl = put_default_acl(p->owner);
    }
    k.exists = true;
    k.lineage = next_lineage++;
  } else if (const auto* cp = std::get_if<S3Copy>(&e)) {
    const Attrs& from = cp->self ? k.head : cp->source;
    Attrs a = cp->self ? k.head : without_times(cp->source);
    /* identity:  per directive, a REPLACE naming none carrying it */
    a.identity = (cp->replace && cp->names_identity) ? cp->request.identity
						     : from.identity;
    /* user and system metadata, S3 tags:  per directive */
    if (cp->replace) {
      a.user_meta = cp->request.user_meta;
      a.sys_meta = cp->request.sys_meta;
      a.tags = cp->request.tags;
    }
    /* the ACL:  the request's */
    a.acl = cp->request.acl.owner.empty() ? put_default_acl(cp->owner)
					  : cp->request.acl;
    if (cp->self) {
      /* the content and lineage kept;  ctime advanced */
      a.ctime = later_than(a.ctime, cp->now);
    } else {
      k.lineage = next_lineage++;
    }
    k.head = a;
    k.exists = true;
  } else if (const auto* t = std::get_if<S3Tagging>(&e)) {
    k.head.tags = t->tags;
  } else if (const auto* acl = std::get_if<S3PutAcl>(&e)) {
    k.head.acl = acl->acl;
  } else if (const auto* sp = std::get_if<SwiftPost>(&e)) {
    /* the identity's keys are exempt:  Attrs keeps them apart */
    k.head.user_meta = sp->user_meta;
    k.head.sys_meta = sp->sys_meta;
    if (sp->delete_at) {
      k.head.delete_at = sp->delete_at;
      k.head.delete_at_temporary = false;
    }
  } else if (std::get_if<S3Delete>(&e)) {
    /* the object removed;  a tracking-only head may remain, with no
     * attributes until an rgw_file change writes some */
    k.exists = false;
    k.head = Attrs{};
    k.lineage = next_lineage++;
  } else if (const auto* r = std::get_if<Rewrite>(&e)) {
    if (r->temporary_delete_at) {
      k.head.delete_at = r->temporary_delete_at;
      k.head.delete_at_temporary = true;
    }
  } else if (std::get_if<Publish>(&e)) {
    k.head = publish(log, i).attrs;
    k.exists = true;
    k.lineage = next_lineage++;
  }
  /* Join, Discard:  no effect on the key */
}

Key replay(const Log& log, size_t upto)
{
  Key k;
  uint64_t next_lineage = 1;
  for (size_t i = 0; i < upto && i < log.size(); ++i) {
    step(k, log, i, next_lineage);
  }
  return k;
}

/* §3.5's unpriv_written, from the history:  an unprivileged data write of
 * the session, not since followed by an rgw_file mode set leaving a
 * setid bit */
bool unpriv_written(const Log& log, SessionId session, size_t from, size_t at)
{
  bool u = false;
  Key k = replay(log, from);
  uint64_t next_lineage = 1u << 30;	// lineage is not consulted here
  for (size_t i = from; i < at; ++i) {
    if (const auto* w = std::get_if<DataWrite>(&log[i]);
	w && w->session == session && !w->privileged) {
      u = true;
    } else if (const auto* c = std::get_if<RgwFileChange>(&log[i]);
	       c && c->mode) {
      Attrs after = k.head;
      apply_change(after, *c);
      if (after.identity && has_setid(after.identity->mode)) {
	u = false;
      }
    }
    step(k, log, i, next_lineage);
  }
  return u;
}

} // anonymous namespace

Published publish(const Log& log, size_t at)
{
  const auto* p = std::get_if<Publish>(&log.at(at));
  if (!p) {
    throw std::invalid_argument("log[at] is not a Publish");
  }
  const size_t start = session_start(log, p->session, at);
  const Key joined = replay(log, start + 1);

  /* §3.5:  replaced when some event since the join gave the key content
   * of another lineage;  sticky, so the first such event decides */
  std::optional<size_t> replacing;
  {
    Key k = joined;
    uint64_t next_lineage = 1u << 30;
    for (size_t i = start + 1; i < at; ++i) {
      const uint64_t before = k.lineage;
      step(k, log, i, next_lineage);
      if (k.lineage != before) {
	replacing = i;
	break;
      }
    }
  }

  Published out;
  out.replaced = replacing.has_value();
  const Key now = replay(log, at);

  /* the session's last data write, the publish's wtime */
  std::optional<Time> wtime;
  for (size_t i = start; i < at; ++i) {
    if (const auto* w = std::get_if<DataWrite>(&log[i]);
	w && w->session == p->session) {
      wtime = w->now;
    }
  }

  Attrs a;
  if (!out.replaced) {
    /* Unreplaced:  the current object's (the head's) attributes */
    a = now.head;
    /* the ACL:  the head's;  on an owner change the publisher's default
     * plus the head's grants but the previous owner's;  none, the
     * publisher's default */
    if (a.acl.owner.empty()) {
      a.acl = put_default_acl(p->publisher);
    } else if (a.acl.owner != p->publisher) {
      Acl acl = put_default_acl(p->publisher);
      for (const auto& [grantee, perm] : a.acl.grants) {
	if (grantee != a.acl.owner && grantee != p->publisher) {
	  acl.grants[grantee] = perm;
	}
      }
      a.acl = acl;
    }
  } else {
    /* Replaced:  the parent object's as of the replacement, plus every
     * rgw_file change at the key since;  the ACL the S3 PUT default */
    a = replay(log, *replacing).head;
    for (size_t i = *replacing; i < at; ++i) {
      if (const auto* c = std::get_if<RgwFileChange>(&log[i])) {
	apply_change(a, *c);
      }
    }
    a.acl = put_default_acl(p->publisher);
  }

  /* expiry:  kept, a temporary restore's dropped */
  if (a.delete_at_temporary) {
    a.delete_at.reset();
    a.delete_at_temporary = false;
  }
  /* times:  wtime the session's last data write;  publish_time the
   * publish's;  ctime max(now, head ctime + 1 ns) */
  a.wtime = wtime;
  a.publish_time = p->now;
  a.ctime = later_than(now.head.ctime, p->now);
  /* the setuid mask on the published mode whenever unpriv_written */
  if (a.identity && unpriv_written(log, p->session, start, at)) {
    a.identity->mode = clear_setid(a.identity->mode);
  }
  out.attrs = a;
  return out;
}

std::optional<Attrs> object(const Log& log, size_t upto)
{
  const Key k = replay(log, upto);
  if (!k.exists) {
    return std::nullopt;
  }
  return k.head;
}

} // namespace fsio::oracle
