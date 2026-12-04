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
  Identity& id = a.identity;
  if (c.uid) id.set_uid(*c.uid);
  if (c.gid) id.set_gid(*c.gid);
  if (c.mode) id.set_mode(*c.mode);
  /* the chown clear:  on the mode the request leaves, every caller,
   * creations exempt */
  if ((c.uid || c.gid) && !c.creation && id.has(Identity::MODE)) {
    id.mode = clear_setid(id.mode);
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

/* the head's content replaced:  every open session not yet replaced
 * takes the head as it stands as its view */
void replace_content(State& s)
{
  for (auto& [id, se] : s.sessions) {
    if (!se.replaced) {
      se.replaced = true;
      se.view = s.head;
    }
  }
  s.lineage = s.next_lineage++;
}

/* §4.6, A.4:  the first change on a head in the third last-write state
 * (neither wtime nor mtime_set) writes the head's own time as wtime */
void first_change(Attrs& head, const std::optional<Time>& head_time)
{
  if (head_time && !head.wtime && !head.mtime_set) {
    head.wtime = *head_time;
  }
}

/* D1, D4:  a session's build:  with an object, an unbuilt session moves
 * to it and builds from it, no longer replaced;  removed, it builds from
 * what it holds */
void build(State& s, Session& se)
{
  if (!se.built && s.exists) {
    se.replaced = false;
    se.view = Attrs{};
  }
  se.built = true;
}

} // anonymous namespace

void apply(State& s, const Event& e, Published* published)
{
  if (const auto* j = std::get_if<Join>(&e)) {
    if (j->writer) {
      s.sessions.try_emplace(j->session);
    }
  } else if (const auto* w = std::get_if<DataWrite>(&e)) {
    auto& se = s.sessions[w->session];
    build(s, se);
    if (w->reported) {
      se.last_write = w->now;
    }
    if (!w->privileged) {
      se.unpriv_written = true;
      /* §4.6:  an unprivileged data write's conditional clear, a change
       * only when it clears a bit */
      if (s.head.identity.has(Identity::MODE) &&
	  clear_setid(s.head.identity.mode) != s.head.identity.mode) {
	first_change(s.head, w->head_time);
	s.head.identity.mode = clear_setid(s.head.identity.mode);
	if (!s.own) {
	  s.own = w->now;		// an fsio_setattrs:  + 1 ns (§2.2)
	}
      }
    }
  } else if (const auto* c = std::get_if<RgwFileChange>(&e)) {
    first_change(s.head, c->head_time);
    apply_change(s.head, *c);
    /* fsio_setattrs:  + 1 ns (§2.2), or now on a head with no mtime;  a
     * creating join moves none */
    if (!c->creation && !s.own) {
      s.own = c->now;
    }
    /* a mode set leaving a setid bit:  the publish's mask no longer
     * applies (§3.5 unpriv_written) */
    const bool setid = c->mode && s.head.identity.has(Identity::MODE) &&
      has_setid(s.head.identity.mode);
    for (auto& [id, se] : s.sessions) {
      if (se.replaced) {
	apply_change(se.view, *c);
      }
      if (setid) {
	se.unpriv_written = false;
      }
    }
  } else if (const auto* p = std::get_if<S3Put>(&e)) {
    /* "What the other writers do", S3 PUT:  the request's attributes,
     * no time fields, new content */
    replace_content(s);
    s.head = without_times(p->request);
    if (s.head.acl.owner.empty()) {
      s.head.acl = put_default_acl(p->owner);
    }
    s.exists = true;
    s.own = p->now;
  } else if (const auto* cp = std::get_if<S3Copy>(&e)) {
    const Attrs& from = cp->self ? s.head : cp->source;
    Attrs a = cp->self ? s.head : without_times(cp->source);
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
      replace_content(s);
    }
    s.head = a;
    s.exists = true;
    s.own = cp->now;
  } else if (const auto* t = std::get_if<S3Tagging>(&e)) {
    s.head.tags = t->tags;
  } else if (const auto* acl = std::get_if<S3PutAcl>(&e)) {
    s.head.acl = acl->acl;
  } else if (const auto* sp = std::get_if<SwiftPost>(&e)) {
    /* the identity's keys are exempt:  Attrs keeps them apart */
    s.head.user_meta = sp->user_meta;
    s.head.sys_meta = sp->sys_meta;
    if (sp->delete_at) {
      s.head.delete_at = sp->delete_at;
      s.head.delete_at_temporary = false;
    }
  } else if (std::get_if<S3Delete>(&e) || std::get_if<Removed>(&e)) {
    /* the object removed;  a tracking-only head may remain, with no
     * attributes until an rgw_file change writes some */
    replace_content(s);
    s.exists = false;
    s.head = Attrs{};
    s.own.reset();
  } else if (const auto* r = std::get_if<Rewrite>(&e)) {
    if (r->temporary_delete_at) {
      s.head.delete_at = r->temporary_delete_at;
      s.head.delete_at_temporary = true;
    }
  } else if (const auto* p = std::get_if<Publish>(&e)) {
    auto i = s.sessions.find(p->session);
    if (i == s.sessions.end()) {
      throw std::invalid_argument("a publish of a session no writer joined");
    }
    const Session se = i->second;
    s.sessions.erase(i);
    Published out;
    out.replaced = se.replaced;
    Attrs a;
    if (!se.replaced) {
      /* Unreplaced:  the current object's (the head's) attributes;  the
       * ACL the head's, on an owner change the publisher's default plus
       * the head's grants but the previous owner's, none the publisher's
       * default */
      a = s.head;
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
      /* Replaced:  the session's view;  the ACL the S3 PUT default */
      a = se.view;
      a.acl = put_default_acl(p->publisher);
    }
    /* expiry:  kept, a temporary restore's dropped */
    if (a.delete_at_temporary) {
      a.delete_at.reset();
      a.delete_at_temporary = false;
    }
    /* times:  wtime the session's last data write;  publish_time the
     * publish's;  ctime max(now, head ctime + 1 ns) */
    a.wtime = se.last_write;
    a.publish_time = p->now;
    a.ctime = later_than(s.head.ctime, p->now);
    /* the setuid mask on the published mode whenever unpriv_written */
    if (a.identity.has(Identity::MODE) && se.unpriv_written) {
      a.identity.mode = clear_setid(a.identity.mode);
    }
    out.attrs = a;
    /* new content for every other open session */
    replace_content(s);
    s.head = a;
    s.exists = true;
    s.own = p->now;
    if (published) {
      *published = out;
    }
  } else if (const auto* d = std::get_if<Discard>(&e)) {
    s.sessions.erase(d->session);
  } else if (const auto* b = std::get_if<Build>(&e)) {
    build(s, s.sessions[b->session]);
  } else if (const auto* a = std::get_if<Abandon>(&e)) {
    auto& se = s.sessions[a->session];
    se.built = false;
    if (a->to_current && s.exists) {
      se.replaced = false;
      se.view = Attrs{};
    }
  }
}

namespace {

std::optional<Time> later(const std::optional<Time>& a,
			  const std::optional<Time>& b)
{
  if (!a) {
    return b;
  }
  if (!b) {
    return a;
  }
  return std::max(*a, *b);
}

} // anonymous namespace

Shown shown(const State& s)
{
  const Attrs& a = s.head;
  std::optional<Time> wtime = a.wtime;
  if (!wtime && !a.mtime_set) {
    wtime = s.own;			// never touched by NFS
  }
  Shown out;
  if (a.mtime && a.mtime_set && (!wtime || *a.mtime_set >= *wtime)) {
    out.mtime = a.mtime;
    if (a.mtime_server) {
      out.mtime = later(out.mtime, a.publish_time);
    }
  } else {
    out.mtime = later(wtime ? wtime : s.own, a.publish_time);
  }
  out.ctime = a.ctime ? a.ctime : s.own;
  out.atime = a.atime ? a.atime : s.own;
  return out;
}

Attrs live(const State& s, SessionId session)
{
  const auto i = s.sessions.find(session);
  if (i == s.sessions.end()) {
    throw std::invalid_argument("the live view of a session no writer joined");
  }
  const Session& se = i->second;
  Attrs a = se.replaced ? se.view : s.head;
  if (a.identity.has(Identity::MODE) && se.unpriv_written) {
    a.identity.mode = clear_setid(a.identity.mode);
  }
  return a;
}

Published publish(const Log& log, size_t at)
{
  if (!std::get_if<Publish>(&log.at(at))) {
    throw std::invalid_argument("log[at] is not a Publish");
  }
  State s;
  for (size_t i = 0; i < at; ++i) {
    apply(s, log[i]);
  }
  Published out;
  apply(s, log[at], &out);
  return out;
}

std::optional<Attrs> object(const Log& log, size_t upto)
{
  State s;
  for (size_t i = 0; i < upto && i < log.size(); ++i) {
    apply(s, log[i]);
  }
  if (!s.exists) {
    return std::nullopt;
  }
  return s.head;
}

} // namespace fsio::oracle
