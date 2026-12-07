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

/* the publish's rules on the attributes it starts from (§3.5 "At the
 * publish"):  the ACL, expiry, times and the setuid mask;  `head` the
 * current object's, none for a versioned key with no current version */
void publish_rules(Attrs& a, bool replaced, const Session& se,
		   const Attrs& head, const Publish& p)
{
  if (!replaced) {
    /* the ACL the head's, on an owner change the publisher's default plus
     * the head's grants but the previous owner's, none the publisher's
     * default */
    if (a.acl.owner.empty()) {
      a.acl = put_default_acl(p.publisher);
    } else if (a.acl.owner != p.publisher) {
      Acl acl = put_default_acl(p.publisher);
      for (const auto& [grantee, perm] : a.acl.grants) {
	if (grantee != a.acl.owner && grantee != p.publisher) {
	  acl.grants[grantee] = perm;
	}
      }
      a.acl = acl;
    }
  } else {
    /* the ACL the S3 PUT default */
    a.acl = put_default_acl(p.publisher);
  }
  /* expiry:  kept, a temporary restore's dropped */
  if (a.delete_at_temporary) {
    a.delete_at.reset();
    a.delete_at_temporary = false;
  }
  /* times:  wtime the session's last data write;  publish_time the
   * publish's;  ctime max(now, head ctime + 1 ns) */
  a.wtime = se.last_write;
  a.publish_time = p.now;
  a.ctime = later_than(head.ctime, p.now);
  /* the setuid mask on the published mode whenever unpriv_written */
  if (a.identity.has(Identity::MODE) && se.unpriv_written) {
    a.identity.mode = clear_setid(a.identity.mode);
  }
}

/* a copy's attributes ("What the other writers do", CopyObject) */
Attrs copy_attrs(const State& s, const S3Copy& cp)
{
  const Attrs& from = cp.self ? s.head : cp.source;
  Attrs a = cp.self ? s.head : without_times(cp.source);
  /* identity:  per directive, a REPLACE naming none carrying it */
  a.identity = (cp.replace && cp.names_identity) ? cp.request.identity
						 : from.identity;
  /* user and system metadata, S3 tags:  per directive */
  if (cp.replace) {
    a.user_meta = cp.request.user_meta;
    a.sys_meta = cp.request.sys_meta;
    a.tags = cp.request.tags;
  }
  /* the ACL:  the request's */
  a.acl = cp.request.acl.owner.empty() ? put_default_acl(cp.owner)
				       : cp.request.acl;
  if (cp.self) {
    /* the content and lineage kept;  ctime advanced */
    a.ctime = later_than(a.ctime, cp.now);
  }
  return a;
}

/* --- versioned --- */

/* the head and its mirrors from the current version */
void sync(State& s)
{
  if (!s.versions.empty() && !s.versions.back().marker) {
    const auto& v = s.versions.back();
    s.head = v.attrs;
    s.exists = true;
    s.lineage = v.lineage;
    s.own = v.own;
  } else {
    s.head = Attrs{};
    s.exists = false;
    s.lineage = 0;
    s.own.reset();
  }
}

/* an in-place change of the head, written to the current version */
void writeback(State& s)
{
  if (s.exists) {
    s.versions.back().attrs = s.head;
    s.versions.back().own = s.own;
  }
}

/* a version or marker linked at `epoch`, or the next:  below every
 * version of a later epoch */
void link(State& s, Version v, const std::optional<uint64_t>& epoch,
	  const std::optional<bool>& current = std::nullopt)
{
  v.id = "v" + std::to_string(s.next_version++);
  v.epoch = epoch ? *epoch : s.next_epoch;
  const uint64_t top = s.versions.empty() ? 0 : s.versions.back().epoch;
  if (current && *current) {
    v.epoch = std::max(v.epoch, top + 1);	// current, whatever its number
  } else if (current && !s.versions.empty()) {
    v.epoch = std::min(v.epoch, top);	// below the current one
  }
  s.next_epoch = std::max(s.next_epoch, v.epoch + 1);
  auto at = std::upper_bound(s.versions.begin(), s.versions.end(), v.epoch,
			     [](uint64_t e, const Version& x) {
			       return e < x.epoch;
			     });
  if (current && !*current && at == s.versions.end() && !s.versions.empty()) {
    --at;				// a tie with the current one:  below it
  }
  s.versions.insert(at, std::move(v));
  sync(s);
}

Version* find_version(State& s, const VersionId& id)
{
  for (auto& v : s.versions) {
    if (v.id == id) {
      return &v;
    }
  }
  return nullptr;
}

const Version* find_version(const State& s, const VersionId& id)
{
  return find_version(const_cast<State&>(s), id);
}

/* the session's content now replaced (§3.5):  sticky, or no version
 * current (a delete marker counts as replaced, 2026-11-30), or the current
 * version's lineage not its parent's */
bool replaced_now(const State& s, const Session& se)
{
  return se.replaced || !s.exists || !se.parent ||
    s.lineage != se.parent_lineage;
}

/* a session moved to the current version, if any:  its writers sent
 * there (an abandon's), or a new open's join;  never its build, which
 * clones the version it joined (§4.1;  §4.7 rule 6:  only a rejoin, a
 * new join here, moves a writer that has not written) */
void rebase(State& s, Session& se)
{
  if (s.exists) {
    se.parent = s.versions.back().id;
    se.parent_lineage = s.lineage;
    se.replaced = false;
    se.changes.clear();
  }
}

/* the attributes a versioned session's publish starts from:  replaced,
 * the parent version's as they are now (the removed one's as it was,
 * its §2.5 sibling), every change applied in order;  unreplaced, the
 * current version's with only the no-target changes */
Attrs session_attrs(const State& s, const Session& se, bool* replaced,
		    const Version* base);

Attrs session_attrs(const State& s, const Session& se, bool* replaced)
{
  return session_attrs(s, se, replaced,
		       s.exists ? &s.versions.back() : nullptr);
}

/* the same against `base`, the version the publish displaces (none:  no
 * version) */
Attrs session_attrs(const State& s, const Session& se, bool* replaced,
		    const Version* base)
{
  *replaced = se.replaced || !base || !se.parent ||
    base->lineage != se.parent_lineage;
  Attrs a;
  if (*replaced) {
    if (se.parent) {
      if (const auto* v = find_version(s, *se.parent)) {
	a = v->attrs;
      } else if (auto r = s.removed.find(*se.parent); r != s.removed.end()) {
	a = r->second.attrs;
      }
    }
  } else {
    a = base->attrs;
  }
  /* in the order the changes were made (§3.9:  the record keys each by
   * its instance call's time, so two gateways' OLH calls landing in the
   * other order end as the instance did) */
  auto ordered = se.changes;
  std::stable_sort(ordered.begin(), ordered.end(),
		   [](const Session::Change& x, const Session::Change& y) {
		     return x.change.now < y.change.now;
		   });
  for (const auto& ch : ordered) {
    if (*replaced || ch.no_target) {
      apply_change(a, ch.change);
    }
  }
  return a;
}

void apply_versioned(State& s, const Event& e, Published* published)
{
  if (std::get_if<Versioning>(&e)) {
    return;				// already
  } else if (const auto* j = std::get_if<Join>(&e)) {
    if (j->writer) {
      auto [i, made] = s.sessions.try_emplace(j->session);
      if (made && s.exists) {
	i->second.parent = s.versions.back().id;
	i->second.parent_lineage = s.lineage;
      }
    }
  } else if (const auto* w = std::get_if<DataWrite>(&e)) {
    auto& se = s.sessions[w->session];
    se.built = true;
    if (w->reported) {
      se.last_write = w->now;
    }
    if (!w->privileged) {
      se.unpriv_written = true;
      if (s.exists && s.head.identity.has(Identity::MODE) &&
	  clear_setid(s.head.identity.mode) != s.head.identity.mode) {
	first_change(s.head, w->head_time);
	s.head.identity.mode = clear_setid(s.head.identity.mode);
	if (!s.own) {
	  s.own = w->now;
	}
	writeback(s);
      }
    }
  } else if (const auto* c = std::get_if<RgwFileChange>(&e)) {
    /* §3.9:  the current version at once, and each live session's
     * changes while its content is replaced, which sets it sticky;  a
     * marker current, no target:  every live session's (step 5a) */
    const bool target = s.exists;
    for (auto& [id, se] : s.sessions) {
      if (!target) {
	se.changes.push_back({*c, true});
      } else if (!c->apart && replaced_now(s, se)) {
	se.changes.push_back({*c, false});
	se.replaced = true;
      }
    }
    if (target) {
      first_change(s.head, c->head_time);
      apply_change(s.head, *c);
      if (!c->creation && !s.own) {
	s.own = c->now;
      }
      writeback(s);
      if (c->mode && s.head.identity.has(Identity::MODE) &&
	  has_setid(s.head.identity.mode)) {
	for (auto& [id, se] : s.sessions) {
	  se.unpriv_written = false;
	}
      }
    }
  } else if (const auto* p = std::get_if<S3Put>(&e)) {
    Version v;
    v.attrs = without_times(p->request);
    if (v.attrs.acl.owner.empty()) {
      v.attrs.acl = put_default_acl(p->owner);
    }
    v.lineage = s.next_lineage++;
    v.own = p->now;
    link(s, std::move(v), p->epoch);
  } else if (const auto* cp = std::get_if<S3Copy>(&e)) {
    /* a self-copy links a new version carrying the lineage (§3.5's
     * lineage-tag carry:  same key, source current) */
    Version v;
    v.attrs = copy_attrs(s, *cp);
    v.lineage = (cp->self && s.exists) ? s.lineage : s.next_lineage++;
    v.own = cp->now;
    link(s, std::move(v), std::nullopt);
  } else if (const auto* t = std::get_if<S3Tagging>(&e)) {
    if (t->version) {
      if (auto* v = find_version(s, *t->version); v && !v->marker) {
	v->attrs.tags = t->tags;
      }
      sync(s);
    } else if (s.exists) {
      s.head.tags = t->tags;
      writeback(s);
    }
  } else if (const auto* acl = std::get_if<S3PutAcl>(&e)) {
    if (acl->version) {
      if (auto* v = find_version(s, *acl->version); v && !v->marker) {
	v->attrs.acl = acl->acl;
      }
      sync(s);
    } else if (s.exists) {
      s.head.acl = acl->acl;
      writeback(s);
    }
  } else if (const auto* sp = std::get_if<SwiftPost>(&e)) {
    if (s.exists) {
      s.head.user_meta = sp->user_meta;
      s.head.sys_meta = sp->sys_meta;
      if (sp->delete_at) {
	s.head.delete_at = sp->delete_at;
	s.head.delete_at_temporary = false;
      }
      writeback(s);
    }
  } else if (const auto* d = std::get_if<S3Delete>(&e)) {
    Version v;
    v.marker = true;
    link(s, std::move(v), d->epoch);
  } else if (const auto* rv = std::get_if<RemoveVersion>(&e)) {
    auto i = std::find_if(s.versions.begin(), s.versions.end(),
			  [&](const Version& v) { return v.id == rv->version; });
    if (i == s.versions.end()) {
      throw std::invalid_argument("a removal of a version not at the key");
    }
    if (!i->marker) {
      s.removed[i->id] = *i;
      for (auto& [id, se] : s.sessions) {
	if (se.parent == i->id) {
	  se.replaced = true;		// §3.5:  "set by a removal"
	}
      }
    }
    s.versions.erase(i);
    sync(s);
  } else if (std::get_if<Removed>(&e)) {
    /* an abandoned creation's head:  no version was linked */
  } else if (const auto* r = std::get_if<Rewrite>(&e)) {
    if (s.exists && r->temporary_delete_at) {
      s.head.delete_at = r->temporary_delete_at;
      s.head.delete_at_temporary = true;
      writeback(s);
    }
  } else if (const auto* p = std::get_if<Publish>(&e)) {
    auto i = s.sessions.find(p->session);
    if (i == s.sessions.end()) {
      throw std::invalid_argument("a publish of a session no writer joined");
    }
    const Session se = i->second;
    s.sessions.erase(i);
    Published out;
    Attrs a;
    /* the version current before the link, and whether the link makes
     * the publish current */
    const Version* cur = s.exists ? &s.versions.back() : nullptr;
    const uint64_t top = s.versions.empty() ? 0 : s.versions.back().epoch;
    const bool goes_current = p->current ? *p->current :
      (!p->epoch || *p->epoch >= top);
    if (se.publishing && goes_current &&
	se.publishing_base != (cur ? cur->id : VersionId{})) {
      /* §4.2:  current over another than it read:  computed against it */
      a = session_attrs(s, se, &out.replaced, cur);
      Publish q{p->session, se.publishing_by, se.publishing_now};
      publish_rules(a, out.replaced, se, cur ? cur->attrs : Attrs{}, q);
    } else if (se.publishing) {
      a = *se.publishing;
      out.replaced = se.publishing_replaced;
    } else {
      a = session_attrs(s, se, &out.replaced);
      publish_rules(a, out.replaced, se, s.head, *p);
    }
    out.attrs = a;
    Version v;
    v.attrs = a;
    v.lineage = s.next_lineage++;
    v.own = p->now;
    link(s, std::move(v), p->epoch, p->current);
    if (published) {
      *published = out;
    }
  } else if (const auto* sc = std::get_if<SessionsChange>(&e)) {
    const Version* v = find_version(s, sc->written);
    if (!v) {
      if (auto r = s.removed.find(sc->written); r != s.removed.end()) {
	v = &r->second;
      }
    }
    if (!v) {
      throw std::invalid_argument("a change's OLH call for a version never "
				  "at the key");
    }
    for (auto& [id, se] : s.sessions) {
      if (se.replaced || !se.parent || se.parent_lineage != v->lineage) {
	se.changes.push_back({sc->change, false});
	se.replaced = true;
      }
    }
  } else if (const auto* pa = std::get_if<PublishAttrs>(&e)) {
    auto i = s.sessions.find(pa->session);
    if (i == s.sessions.end()) {
      throw std::invalid_argument("a publish of a session no writer joined");
    }
    auto& se = i->second;
    const Version* base = s.exists ? &s.versions.back() : nullptr;
    if (pa->named) {
      base = pa->displaced.empty() ? nullptr : find_version(s, pa->displaced);
      if (base && base->marker) {
	base = nullptr;
      }
    }
    bool replaced;
    Attrs a = session_attrs(s, se, &replaced, base);
    Publish p{pa->session, pa->publisher, pa->now};
    publish_rules(a, replaced, se, base ? base->attrs : Attrs{}, p);
    se.publishing = a;
    se.publishing_replaced = replaced;
    se.publishing_base = base ? base->id : VersionId{};
    se.publishing_by = pa->publisher;
    se.publishing_now = pa->now;
  } else if (const auto* d = std::get_if<Discard>(&e)) {
    s.sessions.erase(d->session);
  } else if (const auto* rj = std::get_if<Rejoin>(&e)) {
    if (auto i = s.sessions.find(rj->session);
	i != s.sessions.end() && !i->second.built) {
      rebase(s, i->second);
    }
  } else if (const auto* b = std::get_if<Build>(&e)) {
    s.sessions[b->session].built = true;
  } else if (const auto* a = std::get_if<Abandon>(&e)) {
    auto& se = s.sessions[a->session];
    se.built = false;
    if (a->to_current) {
      rebase(s, se);
    }
  }
}

} // anonymous namespace

void apply(State& s, const Event& e, Published* published)
{
  if (s.versioned) {
    apply_versioned(s, e, published);
    return;
  }
  if (std::get_if<Versioning>(&e)) {
    /* the object at the key, if any, becomes the null version, the
     * parent of the sessions on it */
    s.versioned = true;
    if (s.exists) {
      Version v;
      v.id = "null";
      v.attrs = s.head;
      v.lineage = s.lineage;
      v.own = s.own;
      v.epoch = 0;			// the null version:  before any link
      s.versions.push_back(std::move(v));
      for (auto& [id, se] : s.sessions) {
	if (!se.replaced) {
	  se.parent = "null";
	  se.parent_lineage = s.lineage;
	}
      }
    }
    sync(s);
    return;
  }
  if (const auto* rj = std::get_if<Rejoin>(&e)) {
    /* unversioned, the build moves it to the current content anyway */
    if (auto i = s.sessions.find(rj->session);
	i != s.sessions.end() && !i->second.built && s.exists) {
      i->second.replaced = false;
      i->second.view = Attrs{};
    }
    return;
  }
  if (std::get_if<RemoveVersion>(&e) || std::get_if<PublishAttrs>(&e) ||
      std::get_if<SessionsChange>(&e)) {
    throw std::invalid_argument("a versioned event at an unversioned key");
  }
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
    Attrs a = copy_attrs(s, *cp);
    if (!cp->self) {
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
    /* Unreplaced:  the current object's (the head's) attributes;
     * replaced:  the session's view */
    Attrs a = se.replaced ? se.view : s.head;
    publish_rules(a, out.replaced, se, s.head, *p);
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
  Attrs a;
  if (s.versioned) {
    bool replaced;
    a = session_attrs(s, se, &replaced);
  } else {
    a = se.replaced ? se.view : s.head;
  }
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
