// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "cls_rgw_fsio.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <sys/stat.h>
#include <utility>

#include <fmt/format.h>

#include "rgw/rgw_unix_fields.h"

/* Each transition follows FSIO_RADOS_DESIGN.md as written (§3, §4), so
 * that the model checker measures the design;  a fix lands in the design
 * and here together. */

cls_rgw_fsio_chunk_set* cls_rgw_fsio_hdr::find(const cls_rgw_fsio_id& id)
{
  for (auto& cs : chunk_sets) {
    if (cs.id == id) {
      return &cs;
    }
  }
  return nullptr;
}

const cls_rgw_fsio_chunk_set*
cls_rgw_fsio_hdr::find(const cls_rgw_fsio_id& id) const
{
  for (const auto& cs : chunk_sets) {
    if (cs.id == id) {
      return &cs;
    }
  }
  return nullptr;
}

cls_rgw_fsio_fenced_finalize*
cls_rgw_fsio_hdr::find_finalize(const cls_rgw_fsio_id& cs)
{
  for (auto& ff : fenced_finalizes) {
    if (ff.from == cs || ff.to == cs) {
      return &ff;
    }
  }
  return nullptr;
}

cls_rgw_fsio_counts cls_rgw_fsio_head::bound(const cls_rgw_fsio_id& cs) const
{
  cls_rgw_fsio_counts sum;
  for (const auto& [inc, o] : opens) {
    for (const auto& [hd, ho] : o.handles) {
      auto i = ho.chunk_sets.find(cs);
      if (i != ho.chunk_sets.end()) {
	sum.readers += i->second.readers;
	sum.writers += i->second.writers;
      }
    }
  }
  return sum;
}

cls_rgw_fsio_handle_opens*
cls_rgw_fsio_head::find(const cls_rgw_fsio_handle& c)
{
  auto o = opens.find(c.incarnation);
  if (o == opens.end()) {
    return nullptr;
  }
  auto ho = o->second.handles.find(c.handle);
  return ho == o->second.handles.end() ? nullptr : &ho->second;
}

bool cls_rgw_fsio_head::holds_opens() const
{
  for (const auto& [i, o] : opens) {
    if (!o.handles.empty()) {
      return true;
    }
  }
  return false;
}

cls_rgw_fsio_counts& cls_rgw_fsio_head::counts(const cls_rgw_fsio_handle& c,
					       const cls_rgw_fsio_id& cs)
{
  return opens[c.incarnation].handles[c.handle].chunk_sets[cs];
}

namespace cls_rgw_fsio {

#ifdef CLS_RGW_FSIO_SKIP_CHECKS
cls_rgw_fsio_check skipped_check = cls_rgw_fsio_check::NONE;
cls_rgw_fsio_check also_skipped_check = cls_rgw_fsio_check::NONE;
#endif

attr_state attr_view(const cls_rgw_fsio_head& h)
{
  attr_state s;
  s.head = h.attrs;
  s.head.tags = h.tags;			// the head's S3 tags, C1's
  s.object = h.exists && !h.tracking_only();
  s.lineage_tag = h.lineage_tag;
  s.replaced = h.replaced;
  if (!h.hdr) {
    return s;
  }
  /* §3.7:  a fenced finalize's `to` continues the session of `from`:
   * while the record links them they are one session, `to`'s, so a
   * zombie's unprivileged write to `from`, which the reclone publishes,
   * still masks the publish's mode */
  /* from -> to */
  boost::container::flat_map<cls_rgw_fsio_id, cls_rgw_fsio_id> continued;
  for (const auto& ff : h.hdr->fenced_finalizes) {
    if (const auto* t = h.hdr->find(ff.to); t && t->is_shadow()) {
      continued[ff.from] = ff.to;
    }
  }
  for (const auto& e : h.hdr->chunk_sets) {
    if (e.is_shadow()) {
      const auto c = continued.find(e.id);
      auto& sa = s.sessions[c == continued.end() ? e.id : c->second];
      if (c == continued.end()) {
	sa.parent_lineage_tag = e.shadow->parent_lineage_tag;
      }
      /* combined, `from` and `to` in either order */
      sa.data_written |= e.shadow->data_written;
      sa.unpriv_written |= e.shadow->unpriv_written;
    } else if (h.bound(e.id).writers) {
      /* a retired entry's content is its lineage_tag's;  the published
       * one's the head's, or versioned the version's its join recorded */
      const auto& tag = (e.state == cls_rgw_fsio_cs_state::RETIRED ||
			 (e.instance && e.lineage_tag)) ?
	e.lineage_tag : h.lineage_tag;
      if (tag) {
	s.bound.insert(*tag);
      }
    }
  }
  return s;
}

namespace {

/* `row`'s client left its gateway, alive, which holds its state for reclaim
 * (recovery core 1.4a):  that gateway's ganesha knows it no more, so it counts
 * against that gateway's other clients as against everyone (FSIO on RADOS
 * §1.1, "held for reclaim") */
bool client_held(const cls_rgw_fsio_head& h, const rgw::fsio::lock_row& row)
{
  const auto o = h.opens.find(row.incarnation);
  if (FSIO_SKIP_CHECK(HELD_COUNTS_AT_ITS_OWN) || !h.lockf ||
      o == h.opens.end() || (o->second.held_for_reclaim.empty() &&
			     o->second.held_delegs.empty())) {
    return false;
  }
  const auto c = h.lockf->table.clients.find(row);
  return c != h.lockf->table.clients.end() &&
    (o->second.held_delegs.contains(reclaim_key(c->second)) ||
     std::any_of(o->second.held_for_reclaim.begin(),
		o->second.held_for_reclaim.end(), [&c](const auto& e) {
      return e.first == reclaim_key(c->second);
    }));
}

/* a client of a gateway other than `inc`, or one `inc` holds state for, has a
 * delegation of the file;  one of a dead gateway's too, until its window's end
 * removes it */
bool others_delegation(const cls_rgw_fsio_head& h, uint64_t inc)
{
  return h.lockf &&
    std::any_of(h.lockf->table.delegs.begin(), h.lockf->table.delegs.end(),
		[&h, inc](const auto& d) {
      return d.row.incarnation != inc || client_held(h, d.row);
    });
}

} // anonymous namespace

std::optional<deleg_holder> write_deleg_holder(const cls_rgw_fsio_head& h)
{
  if (!h.lockf) {
    return std::nullopt;
  }
  const auto& t = h.lockf->table;
  for (const auto& d : t.delegs) {
    if (const auto c = t.clients.find(d.row);
	c != t.clients.end() && d.type == rgw::fsio::lock_deleg::WRITE) {
      return deleg_holder{c->second.incarnation, c->second.client_id,
			  client_held(h, d.row)};
    }
  }
  return std::nullopt;
}

void stat(const cls_rgw_fsio_head& h, const stat_in& in, stat_out& out)
{
  out = stat_out{};
  if (!h.exists || !h.hdr) {
    return;
  }
  const auto& hdr = *h.hdr;
  auto written = [&](const cls_rgw_fsio_id& id) {
    const auto* e = hdr.find(id);
    return e && e->is_shadow() && e->shadow->data_written;
  };
  /* the caller's own session:  the shadow its writer is bound to, which
   * a creation's has from its join, `data_written` coming with its first
   * data write */
  auto shadow = [&](const cls_rgw_fsio_id& id) {
    const auto* e = hdr.find(id);
    return e && e->is_shadow();
  };
  if (hdr.created) {
    out.view = stat_view_kind::CREATION;
    out.cs = hdr.cur_shadow;
  } else if (!in.versioned && !h.olh && hdr.cur_shadow &&
	     written(*hdr.cur_shadow)) {
    /* D6:  a session with data written is NFS's one mutable view, which
     * an S3 write does not end:  over an object, or a removed name (rule
     * 11) */
    out.view = stat_view_kind::SESSION;
    out.cs = hdr.cur_shadow;
  } else if (!in.versioned && !h.olh && in.session &&
	     shadow(*in.session)) {
    out.view = stat_view_kind::SESSION;		// rule 13, Z3
    out.cs = in.session;
  }
  /* the size and time are a shadow's record's (the recovery core 2.5):
   * the view's session's;  over the S3 object, the current shadow's,
   * ready or publishing (rule 15) */
  const auto* e = out.view != stat_view_kind::NONE ?
    (out.cs ? hdr.find(*out.cs) : nullptr) :
    (hdr.cur_shadow ? hdr.find(*hdr.cur_shadow) : nullptr);
  if (e && e->is_shadow() &&
      (out.view != stat_view_kind::NONE ||
       e->state == cls_rgw_fsio_cs_state::READY ||
       e->state == cls_rgw_fsio_cs_state::PUBLISHING)) {
    out.recorded = true;
    out.cs = e->id;
    out.data_written = e->shadow->data_written;
    out.live = e->shadow->data_written &&
      e->state == cls_rgw_fsio_cs_state::READY;
  }
  if (out.view == stat_view_kind::NONE) {
    return;
  }
  out.attrs = h.attrs;
  out.attrs.tags = h.tags;
  if (out.recorded) {
    const auto v = attr_view(h);
    /* a session a finalize moves is `to`'s there (attr_view()) */
    auto as = *out.cs;
    for (const auto& ff : hdr.fenced_finalizes) {
      if (ff.from == as && v.sessions.contains(ff.to) &&
	  !FSIO_SKIP_CHECK(FINALIZE_SESSION_IS_VIEW)) {
	as = ff.to;
      }
    }
    if (auto i = v.sessions.find(as); i != v.sessions.end()) {
      const auto l = attrs_live(v, as);
      out.attrs = l.attrs;
      out.replaced = l.replaced;
      const auto& key = i->second.parent_lineage_tag;
      auto r = key ? v.replaced.find(*key) : v.replaced.end();
      out.parent_record = r != v.replaced.end() && r->second.parent_attrs;
    }
  }
}

void attr_apply(cls_rgw_fsio_head& h, const attr_state& s)
{
  h.attrs = s.head;
  h.lineage_tag = s.lineage_tag;
  h.replaced = s.replaced;
  if (!h.hdr) {
    return;
  }
  auto put = [](cls_rgw_fsio_chunk_set* e,
		const cls_rgw_fsio_session_attrs& sa) {
    if (e && e->shadow) {
      e->shadow->parent_lineage_tag = sa.parent_lineage_tag;
      e->shadow->data_written = sa.data_written;
      e->shadow->unpriv_written = sa.unpriv_written;
    }
  };
  for (const auto& [id, sa] : s.sessions) {
    put(h.hdr->find(id), sa);
    /* §3.7:  the session continued from a fenced finalize's `from` is
     * one session:  both shadows hold it, so attr_view() combines them
     * back to what was applied */
    for (const auto& ff : h.hdr->fenced_finalizes) {
      if (ff.to == id) {
	put(h.hdr->find(ff.from), sa);
      }
    }
  }
}

namespace {

using state = cls_rgw_fsio_cs_state;
using at = cls_rgw_fsio_manifest_at;

/* §2.5a:  an empty instance and null are the same version, the head's own
 * content */
bool is_null(const std::string& instance)
{
  return instance.empty() ||
    (instance == "null" && !FSIO_SKIP_CHECK(NULL_IS_HEAD));
}

bool same_instance(const std::string& a, const std::string& b)
{
  return a == b || (is_null(a) && is_null(b));
}

/* the chunk set the head object's own content is:  the entry at HEAD */
cls_rgw_fsio_chunk_set* head_chunk_set(cls_rgw_fsio_hdr& hdr)
{
  for (auto& cs : hdr.chunk_sets) {
    if (cs.manifest_at == at::HEAD) {
      return &cs;
    }
  }
  return nullptr;
}

/* §3.6:  the chunk sets tail-keeping writes retired that still have
 * readers:  they share the head's tail */
boost::container::flat_set<cls_rgw_fsio_id> tail_sharers(const cls_rgw_fsio_head& h)
{
  boost::container::flat_set<cls_rgw_fsio_id> s;
  for (const auto& cs : h.hdr->chunk_sets) {
    if (cs.shares_tail && !cs.drained) {
      auto b = h.bound(cs.id);
      if (b.readers || b.writers) {
	s.insert(cs.id);
      }
    }
  }
  return s;
}

/* §3.6:  the head's replacement, not keeping the tail, ends the sharing */
void end_tail_sharing(cls_rgw_fsio_hdr& hdr)
{
  for (auto& cs : hdr.chunk_sets) {
    cs.shares_tail = false;
  }
}

/* the published chunk set:  the entry at HEAD, or at INSTANCE for a
 * bound non-null version in a versioned bucket (§2.2, §2.5a) */
cls_rgw_fsio_chunk_set* published_chunk_set(cls_rgw_fsio_hdr& hdr)
{
  for (auto& cs : hdr.chunk_sets) {
    if (is_null(hdr.cur_instance) ? cs.manifest_at == at::HEAD :
	(cs.manifest_at == at::INSTANCE && cs.state == state::PUBLISHED &&
	 cs.instance == hdr.cur_instance)) {
      return &cs;
    }
  }
  return nullptr;
}

/* the current generation's shadow (§2.2) */
cls_rgw_fsio_chunk_set* current_shadow(cls_rgw_fsio_hdr& hdr)
{
  return hdr.cur_shadow ? hdr.find(*hdr.cur_shadow) : nullptr;
}

/* D6 (§1.1):  the current session with data written, NFS's one mutable
 * view of the object, which an S3 write does not end;  unversioned (the
 * versioned rules are stage 3's) */
cls_rgw_fsio_chunk_set* live_session(const cls_rgw_fsio_head& h,
				     cls_rgw_fsio_hdr& hdr)
{
  auto* sh = current_shadow(hdr);
  return !h.olh && sh && sh->shadow && sh->shadow->data_written ? sh : nullptr;
}

/* std::erase_if() for a boost flat container */
template <typename C, typename Pred>
void erase_where(C& c, Pred pred)
{
  for (auto i = c.begin(); i != c.end(); ) {
    i = pred(*i) ? c.erase(i) : std::next(i);
  }
}

/* whether `expired` means this handle */
bool presumed_dead(const expired_t& expired, const cls_rgw_fsio_handle& c)
{
  return FSIO_SKIP_CHECK(EXPIRE_NAMES_HANDLES) ?
    expired.contains(c.incarnation) : expired.contains(c);
}

/* whether `inc` has an open on the head */
bool holds_opens(const cls_rgw_fsio_head& h, uint64_t inc)
{
  const auto o = h.opens.find(inc);
  return o != h.opens.end() && !FSIO_SKIP_CHECK(LOCKF_WAITING_FOLLOWS_OPENS) &&
    std::any_of(o->second.handles.begin(), o->second.handles.end(),
		[](const auto& k) {
      return std::any_of(k.second.chunk_sets.begin(), k.second.chunk_sets.end(),
			 [](const auto& c) {
			   return c.second.readers || c.second.writers;
			 });
    });
}

/* locking design §4.5 (N1):  whether `inc` has an NLM lock in the table:  it
 * belongs to no open, so no open's closing ends it, and its gateway's
 * record, whose sequence number answers a resend, stays while it does */
bool holds_nlm(const rgw::fsio::lock_table& t, uint64_t inc)
{
  using type = rgw::fsio::lock_owner_type;
  return !FSIO_SKIP_CHECK(NLM_OUTLIVES_OPEN) &&
    std::any_of(t.clients.begin(), t.clients.end(), [inc](const auto& c) {
      return c.first.incarnation == inc &&
	c.second.owner_type == static_cast<uint32_t>(type::NLM);
    });
}

/* whether a gateway's record holds nothing, and may go */
template <typename I>
bool idle_record(const cls_rgw_fsio_head& h, const I& i)
{
  return i->second.idle() &&
    !(h.lockf && holds_nlm(h.lockf->table, i->first));
}

/* removes or drains what empties (§2.2, §3.4);  the drained ids go to the
 * caller, which sends their GC entries and calls forget() */
void settle(cls_rgw_fsio_head& h, std::vector<cls_rgw_fsio_id>& drained,
	    cls_rgw_fsio_effects& fx, const cls_rgw_fsio_handle& caller = {})
{
  for (auto i = h.opens.begin(); i != h.opens.end(); ) {
    auto& hs = i->second.handles;
    for (auto k = hs.begin(); k != hs.end(); ) {
      /* a handle record emptied by another's call, so a presumed-dead
       * incarnation's (expiry, a fenced finalize, an abandon, a dead
       * publisher's completion), keeps its last_seq until grace:  its
       * resends may still land (Z22).  Never the caller's own:  its own
       * call emptied it, and a resend of that call finds no record (§3).
       * Records are per handle (Z4), so a sibling handle's call is
       * another's */
      const bool keep =
	!(i->first == caller.incarnation &&
	  (k->first == caller.handle ||
	   FSIO_SKIP_CHECK(SETTLE_KEEPS_SIBLING_SEQ))) &&
	!FSIO_SKIP_CHECK(Z22_EXPIRY_KEEPS_SEQ);
      auto& m = k->second.chunk_sets;
      for (auto j = m.begin(); j != m.end(); ) {
	if (j->second.readers == 0 && j->second.writers == 0) {
	  j = m.erase(j);
	} else {
	  ++j;
	}
      }
      if (m.empty()) {
	if (keep) {
	  auto& s = i->second.seqs[k->first];
	  s = std::max(s, k->second.last_seq);
	}
	k = hs.erase(k);
      } else {
	++k;
      }
    }
    if (idle_record(h, i)) {
      i = h.opens.erase(i);
    } else {
      ++i;
    }
  }
  /* FSIO_LOCKING_DESIGN.md §4 (L5):  an incarnation waits on a lock only
   * under an open here:  its place goes with its last */
  if (h.lockf && !FSIO_SKIP_CHECK(LOCKF_WAITING_FOLLOWS_OPENS)) {
    std::vector<uint64_t> gone;
    for (const auto e : h.lockf->waiting) {
      if (!holds_opens(h, e)) {
	gone.push_back(e);
      }
    }
    for (const auto e : gone) {
      h.lockf->waiting.erase(e);
    }
  }
  if (h.hdr) {
    auto& v = h.hdr->chunk_sets;
    for (auto i = v.begin(); i != v.end(); ) {
      auto b = h.bound(i->id);
      /* §4.1, F5:  a constructing shadow being cloned from it counts as
       * bound:  its writers may go back to it (§3.8) */
      const bool parent_of = std::any_of(
	v.begin(), v.end(), [&](const cls_rgw_fsio_chunk_set& s) {
	  return s.state == state::CONSTRUCTING && s.shadow &&
	    s.shadow->parent && *s.shadow->parent == i->id;
	});
      bool idle = b.readers == 0 && b.writers == 0 && !parent_of;
      if (idle && i->state == state::PUBLISHED) {
	i = v.erase(i);
	continue;
      }
      /* §3.6:  an entry holding a shared tail drains once its sharers
       * are gone, so the fsio_forget of the last reports it */
      const bool waits = std::any_of(i->after.begin(), i->after.end(),
				     [&](const cls_rgw_fsio_id& a) {
				       return h.hdr->find(a) != nullptr;
				     });
      if (idle && i->state == state::RETIRED && !i->drained && !waits) {
	i->drained = true;
	drained.push_back(i->id);
      }
      ++i;
    }
    if (!h.holds_opens() && h.hdr->empty()) {
      h.hdr.reset();
    }
  }
  /* §2.2:  the replaced-content records nothing needs any more */
  if (!h.replaced.empty()) {
    auto v = attr_view(h);
    attrs_prune(v);
    h.replaced = std::move(v.replaced);
  }
  /* Z22:  nor while an expired handle's last sequence number is kept:
   * its resend still in flight is answered already applied, never taken
   * as a first call on a head made since */
  /* FSIO_LOCKING_DESIGN.md §3:  nor while it holds a lock record:  locks
   * survive on a tracking-only head, which goes with the last of them */
  if (!h.hdr && !h.holds_opens() && h.tracking_only() &&
      (h.opens.empty() || FSIO_SKIP_CHECK(HEAD_KEEPS_EXPIRED_SEQS)) &&
      (!h.lockf || FSIO_SKIP_CHECK(LOCKF_KEEPS_HEAD))) {
    fx.remove_head = true;
  }
}

/* R6's grace, (g-a):  writer opens of a presumed-dead incarnation's, their
 * counts removed, held to its reclaim window's end;  not by a gateway's
 * own expiry, at its rearm.  Whatever removes the count holds it, so there
 * is no time between in which neither does */
void hold_writers(cls_rgw_fsio_opens& o, uint64_t inc, uint64_t caller,
		  uint32_t writers)
{
  if (inc != caller && !FSIO_SKIP_CHECK(R6_HELD_ACCESS)) {
    o.held_writers += writers;
  }
}

/* §3.1 step 2, §3.8:  a presumed-dead incarnation's reader opens, and its
 * writer opens on a chunk set that is not a shadow:  never constructed,
 * so nothing written (§4.1);  a writer open on a shadow goes only by a
 * fenced finalize (§3.7, Y3) */
/* recovery core 1.3 (step 3a):  a handle at or below its incarnation's
 * fence on this head;  never a pass's, handle 0, which names no open */
bool fenced(const cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& c)
{
  const auto i = h.opens.find(c.incarnation);
  return i != h.opens.end() && i->second.fenced && c.handle &&
    c.handle <= i->second.fenced && !FSIO_SKIP_CHECK(FENCED_HANDLE_REFUSED);
}

/* recovery core 1.6, P7:  only an open that has been fenced is cleared,
 * so a call of its handle still in flight cannot put it back.  Another
 * incarnation the caller read declared dead (`whole`):  every handle of it
 * here, one it opens later too, since it never serves again (DECISIONS
 * 2026-12-26).  One not so named:  its handles up to `last`, the highest
 * whose open a call cleared, below the first that still holds a writer
 * open (on a shadow), which may be live and still call.  The fence goes
 * at the window's end */
void fence_cleared(cls_rgw_fsio_opens& o, uint64_t last, bool whole)
{
  if (FSIO_SKIP_CHECK(EXPIRY_FENCES)) {
    return;
  }
  if (whole) {
    o.fenced = cls_rgw_fsio_expired::EVERY;
    return;
  }
  for (const auto& [hd, ho] : o.handles) {
    if (hd > last) {
      break;
    }
    if (std::any_of(ho.chunk_sets.begin(), ho.chunk_sets.end(),
		    [](const auto& c) { return c.second.writers > 0; })) {
      last = hd - 1;
      break;
    }
  }
  o.fenced = std::max(o.fenced, last);
}

/* `fence` (step 3a, DECISIONS 2026-12-24):  a writer's open reclaim from
 * them, past their op timeout (their reclaim windows open):  their writer
 * opens on a shadow go too, held as the rest, and those handles are
 * fenced here;  the shadow stays, unpublished, for the reclaiming writer
 * to join */
/* `fence` alone (C5, 2026-12-28), a reader's reclaim:  fenced as a writer's,
 * but a writer open on a shadow stays, for the window's end to publish */
void lazy_expire(cls_rgw_fsio_head& h, const expired_t& expired,
		 uint64_t caller, bool fence = false, bool writers = false)
{
  if (h.hdr) {
    erase_where(h.hdr->released, [&](const cls_rgw_fsio_handle& c) {
      return presumed_dead(expired, c);
    });
  }
  for (const auto& [inc, last] : expired.last) {
    auto i = h.opens.find(inc);
    if (i == h.opens.end()) {
      continue;
    }
    /* R6's grace, (g-a):  another's expiry holds the access it takes, to
     * the reclaim window's end.  A gateway's own, at its rearm, holds
     * none, and ends what another's held:  it is back, and may have no
     * window to end it */
    const bool hold = inc != caller && !FSIO_SKIP_CHECK(R6_HELD_ACCESS);
    if (inc == caller) {
      i->second.held_readers = 0;
      i->second.held_writers = 0;
    }
    uint64_t cleared = 0;		// the highest handle whose open goes
    for (auto& [hd, ho] : i->second.handles) {    // each one meant (Z4)
      if (!presumed_dead(expired, {inc, hd})) {
	continue;
      }
      bool on_shadow = false;
      for (auto& [cs, c] : ho.chunk_sets) {
	if (c.readers > 0) {
	  cleared = hd;
	}
	if (hold) {
	  /* a moved or closed writer's reader count is no open of its
	   * client's, and a move's is counted again below */
	  const uint32_t kept = (ho.moved_from == cs) + (ho.kept_reader == cs);
	  i->second.held_readers += c.readers - std::min(c.readers, kept);
	}
	c.readers = 0;
	const auto* e = h.hdr ? h.hdr->find(cs) : nullptr;
	if (!e || !e->is_shadow() || (writers && inc != caller)) {
	  if (c.writers > 0) {
	    cleared = hd;
	  }
	  hold_writers(i->second, inc, caller, c.writers);
	  c.writers = 0;
	}
	on_shadow |= c.writers > 0;
      }
      /* §4.1:  a move's reader count is its writer open's, which on a
       * shadow only a fenced finalize removes */
      if (ho.moved_from && on_shadow && h.hdr &&
	  h.hdr->find(*ho.moved_from)) {
	++ho.chunk_sets[*ho.moved_from].readers;
      } else {
	ho.moved_from.reset();
      }
      ho.kept_reader.reset();		// its reader count, zeroed above
    }
    if (fence && inc != caller) {
      i->second.fenced = std::max(i->second.fenced, last);
    } else if (inc != caller &&
	       (cleared || expired.declared.contains(inc))) {
      /* declared dead, fenced whole whatever this call took of it */
      fence_cleared(i->second, cleared, expired.declared.contains(inc));
    }
  }
}

/* E5:  RGW collects a tail under its tail tag when set, else the ID tag
 * (complete_atomic_modification()) */
const std::string& gc_tag_of(const std::string& tail_tag,
			     const std::string& id_tag)
{
  return tail_tag.empty() ? id_tag : tail_tag;
}

cls_rgw_fsio_gen record_of_head(const cls_rgw_fsio_head& h)
{
  cls_rgw_fsio_gen rec;
  rec.manifest = h.manifest;
  rec.gc_tag = gc_tag_of(h.tail_tag, h.id_tag);
  return rec;
}

} // anonymous namespace

std::optional<cls_rgw_fsio_view_token> view_token(const cls_rgw_fsio_head& h)
{
  using kind = cls_rgw_fsio_view_token::kind;
  if (h.olh || (h.hdr && !is_null(h.hdr->cur_instance))) {
    return std::nullopt;
  }
  stat_out s;
  stat(h, stat_in{}, s);
  cls_rgw_fsio_view_token t;
  if (s.view != stat_view_kind::NONE && s.cs) {
    t.k = kind::session;
    t.shadow = *s.cs;
  } else if (h.exists && !h.tracking_only()) {
    t.k = kind::published;
    t.tail_tag = h.tail_tag;
  }
  return t;
}


namespace {

/* H-2:  a lost reclaiming join's, or a call sent before it */
bool kept_back(const cls_rgw_fsio_opens& o, const cls_rgw_fsio_handle& c,
	       uint64_t seq)
{
  const auto k = o.kept_seqs.find(c.handle);
  return k != o.kept_seqs.end() && seq <= k->second;
}

/* §3, Z22:  a sequenced call not newer than the handle's last applied one
 * is a resend;  with no record for the handle there is nothing to compare
 * against, and the call itself decides */
bool already_applied(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& c,
		     uint64_t seq)
{
  if (FSIO_SKIP_CHECK(Z22_COUNTED_CALL_CHECKS_SEQ)) {
    return false;
  }
  if (auto* o = h.find(c)) {
    return seq <= o->last_seq ||
      kept_back(h.opens.at(c.incarnation), c, seq);
  }
  /* expired:  its kept last_seq answers a resend still in flight */
  auto i = h.opens.find(c.incarnation);
  if (i != h.opens.end()) {
    if (kept_back(i->second, c, seq)) {
      return true;
    }
    auto s = i->second.seqs.find(c.handle);
    if (s != i->second.seqs.end()) {
      return seq <= s->second;
    }
  }
  return false;
}

/* stored in the same op as the call's effect;  an fsio_leave that
 * removed the handle's record leaves nothing to store it in.  A last
 * sequence number another's call kept for the handle (§3, Z22) is
 * superseded by this newer call:  ended, so it is not left on the head
 * once the handle holds nothing (C8 (b):  a publish removing its kept
 * count, then the handle's own calls) */
void applied(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& c, uint64_t seq)
{
  if (auto* o = h.find(c)) {
    o->last_seq = std::max(o->last_seq, seq);
  }
  if (auto i = h.opens.find(c.incarnation); i != h.opens.end()) {
    if (auto s = i->second.seqs.find(c.handle);
	s != i->second.seqs.end() && s->second < seq) {
      i->second.seqs.erase(s);
      if (idle_record(h, i)) {
	h.opens.erase(i);
      }
    }
  }
}

int join_once(cls_rgw_fsio_head& h, const join_in& in, join_out& out,
	      cls_rgw_fsio_effects& fx);
int leave_once(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	       const cls_rgw_fsio_id& cs, bool writer, const expired_t& expired,
	       leave_out& out, cls_rgw_fsio_effects& fx,
	       const publish_intent* intent, bool handoff, bool discard,
	       bool kept);
int rebind_once(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		const cls_rgw_fsio_id& from, const cls_rgw_fsio_id& to,
		uint32_t readers, rebind_out& out);
int rejoin_once(cls_rgw_fsio_head& h, const rejoin_in& in, rejoin_out& out,
		cls_rgw_fsio_effects& fx);
int replace_once(cls_rgw_fsio_head& h, const replace_in& in, replace_out& out,
		 cls_rgw_fsio_effects& fx);

} // anonymous namespace

namespace {

/* the open move (locking design §9):  what a reclaiming join takes with its
 * open, found before anything is changed */
struct moves {
  std::vector<rgw::fsio::lock_row> owners;
  std::vector<rgw::fsio::lock_deny> denies;
  std::vector<uint64_t> held_at;	// incarnations that hold the open for reclaim
  std::optional<rgw::fsio::lock_row> own;	// its client's row at the caller
  bool elsewhere = false;		// some are at a live gateway, reclaimed there
					// from one the join names

  bool empty() const {
    return owners.empty() && denies.empty();
  }
  uint32_t rows() const {
    return empty() ? 0 : owners.size() + !own;
  }
};

moves find_moves(const cls_rgw_fsio_head& h, const join_in& in)
{
  moves m;
  if (!in.move || in.reclaim_client.empty()) {
    return m;
  }
  const auto& mv = *in.move;
  const std::pair<std::string, std::string> open{in.reclaim_client,
						 mv.open_owner};
  for (const auto& [inc, o] : h.opens) {
    if (inc != in.caller.incarnation && o.held_for_reclaim.contains(open)) {
      m.held_at.push_back(inc);
    }
  }
  if (!h.lockf || FSIO_SKIP_CHECK(MOVE_WITH_OPEN)) {
    return m;
  }
  const auto& t = h.lockf->table;
  for (const auto& [row, c] : t.clients) {
    if (c.owner_type != mv.client.owner_type ||
	reclaim_key(c) != in.reclaim_client) {
      continue;
    }
    if (row.incarnation == in.caller.incarnation) {
      if (c == mv.client) {
	m.own = row;
      }
      continue;
    }
    if (!in.expired.contains(row.incarnation) &&
	std::find(m.held_at.begin(), m.held_at.end(), row.incarnation) ==
	m.held_at.end()) {
      m.elsewhere |= std::any_of(t.owners().begin(), t.owners().end(),
	[&](const auto& o) {
	  return o.second.key.row == row &&
	    o.second.key.open_owner == mv.open_owner &&
	    in.expired.contains(o.second.reclaimed_from);
	}) || std::any_of(t.denies.begin(), t.denies.end(), [&](const auto& n) {
	  return n.row == row && n.owner == mv.open_owner &&
	    in.expired.contains(n.reclaimed_from);
	});
      continue;
    }
    /* an NLM client's locks are under no open (§4.5):  its share's deny only */
    for (const auto& [orow, o] : t.owners()) {
      if (c.owner_type != static_cast<uint32_t>(rgw::fsio::lock_owner_type::NLM) &&
	  o.key.row == row && o.key.open_owner == mv.open_owner) {
	m.owners.push_back(orow);
      }
    }
    for (const auto& n : t.denies) {
      if (n.row == row && n.owner == mv.open_owner) {
	m.denies.push_back(n);
      }
    }
  }
  return m;
}

/* whether the reclaim may go ahead (DECISIONS 2026-12-28, "The reclaiming join
 * decides"):  decided here, not from what its caller read before.  From a
 * dead gateway while its record is here, which its window's end removes, else
 * ESRCH, the time to reclaim over;  not once it has a handle past the last
 * the caller names, back in contact, nor from one alive that has not given
 * the open up:  BUSY, tried again.  BUSY too where another gateway, alive,
 * has reclaimed the open's locks or deny from one the caller names:  granted
 * here without them, nothing would bring them (2026-12-29) */
int may_reclaim(const cls_rgw_fsio_head& h, const join_in& in, const moves& m)
{
  if (!in.move || in.reclaim_client.empty() ||
      FSIO_SKIP_CHECK(MOVE_JOIN_DECIDES)) {
    return 0;
  }
  if (m.elsewhere && !FSIO_SKIP_CHECK(MOVE_TAKEN_ELSEWHERE)) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  bool named = false, found = !m.held_at.empty();
  for (const auto& [inc, last] : in.expired.last) {
    if (inc == in.caller.incarnation) {
      continue;
    }
    named = true;
    const auto i = h.opens.find(inc);
    if (i == h.opens.end()) {
      continue;
    }
    if (!i->second.handles.empty() &&
	i->second.handles.rbegin()->first > last) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
    /* every open of its cleared before its window's end left held access,
     * which the end takes;  a record may outlive both, for its numbers */
    found |= !i->second.handles.empty() || i->second.held_readers ||
      i->second.held_writers || FSIO_SKIP_CHECK(MOVE_RECORD_HOLDS_ACCESS);
  }
  return found ? 0 : named ? -ESRCH : -CLS_RGW_ERR_FSIO_BUSY;
}

/* the join made:  they come under the new open */
void apply_moves(cls_rgw_fsio_head& h, const join_in& in, const moves& m,
		 join_out& out)
{
  for (const auto inc : m.held_at) {
    h.opens.at(inc).held_for_reclaim.erase({in.reclaim_client, in.move->open_owner});
    out.took_held = true;
  }
  if (m.empty()) {
    return;
  }
  auto& t = h.lockf->table;
  const auto& mv = *in.move;
  const uint64_t inc = in.caller.incarnation;
  uint64_t n = mv.first_row;
  auto crow = m.own;
  if (!crow) {
    crow = rgw::fsio::lock_row{inc, n++};
    (void)t.add_client(*crow, mv.client);
  }
  for (const auto& row : m.owners) {
    auto key = t.owners().at(row).key;
    key.row = *crow;
    key.open_id = mv.open_id;
    (void)t.move_owner(row, {inc, n++}, key);
    ++out.moved;
  }
  for (auto d : m.denies) {
    std::erase(t.denies, d);
    const auto from = d.row.incarnation;
    d.row = *crow;
    d.open_id = mv.open_id;
    d.reclaimed_from = from;
    t.denies.push_back(std::move(d));
    ++out.moved;
  }
  t.drop_unused();
}

} // anonymous namespace

int hold_for_reclaim(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	    const std::string& client, const std::string& owner, bool add,
	    cls_rgw_fsio_effects& fx)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  auto i = h.opens.find(caller.incarnation);
  if (i == h.opens.end()) {
    return add ? -ENOENT : 0;		// nothing of it here
  }
  if (add) {
    i->second.held_for_reclaim.insert({client, owner});
    /* its delegation, if it has one here, till its row goes */
    if (h.lockf) {
      const auto& t = h.lockf->table;
      for (const auto& d : t.delegs) {
	if (const auto c = t.clients.find(d.row);
	    c != t.clients.end() && d.row.incarnation == caller.incarnation &&
	    reclaim_key(c->second) == client) {
	  i->second.held_delegs.insert(client);
	}
      }
    }
    return 0;
  }
  i->second.held_for_reclaim.erase({client, owner});
  if (std::none_of(i->second.held_for_reclaim.begin(),
		   i->second.held_for_reclaim.end(),
		   [&client](const auto& e) { return e.first == client; })) {
    i->second.held_delegs.erase(client);	// its client's time over
  }
  std::vector<cls_rgw_fsio_id> drained;
  settle(h, drained, fx, caller);
  return 0;
}

int keep_seq(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     uint64_t seq, bool& was_applied)
{
  was_applied = false;
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;	// the join too, whenever it lands
  }
  if (already_applied(h, caller, seq)) {
    /* a second send of this call finds the number it kept */
    const auto i = h.opens.find(caller.incarnation);
    was_applied = i == h.opens.end() || !kept_back(i->second, caller, seq);
    return 0;
  }
  auto& o = h.opens[caller.incarnation];
  auto& k = (FSIO_SKIP_CHECK(MOVE_NUMBER_KEPT) ? o.seqs :
	     o.kept_seqs)[caller.handle];
  k = std::max(k, seq);
  return 0;
}

int join(cls_rgw_fsio_head& h, const join_in& in, join_out& out,
	 cls_rgw_fsio_effects& fx)
{
  if (fenced(h, in.caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (already_applied(h, in.caller, in.seq)) {
    out.already_applied = true;
    return 0;
  }
  /* §6.3 step 2:  no open starts while a rename holds the head, between
   * its check and its unlink */
  if (h.hdr && h.hdr->rename_hold && !FSIO_SKIP_CHECK(JOIN_REFUSED_BY_HOLD)) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  /* FSIO_LOCKING_DESIGN.md §6:  another gateway's client holding a
   * delegation this open conflicts with -- a write delegation against any
   * open, a read one against a writer -- refuses it, nothing changed;  the
   * gateway recalls it.  Its own clients' are its own to check.  A holder
   * presumed dead is not passed over:  its state ends only by its removal
   * from the record (§9, DECISIONS 2026-12-11);  but an open reclaim's
   * client's own, held by an incarnation the caller names dead, is its to
   * reclaim (R6, DECISIONS 2026-12-12) */
  const auto moved = find_moves(h, in);
  if (int r = may_reclaim(h, in, moved); r < 0) {
    return r;
  }
  /* H-1:  planned from a read that more has landed since, or beside a lock
   * write of the caller's:  read again */
  if (!moved.empty() && !FSIO_SKIP_CHECK(MOVE_COUNTS_ROWS) &&
      (moved.rows() > in.move->rows ||
       in.move->first_row <
       h.lockf->table.next_row(in.caller.incarnation).n)) {
    return -ESTALE;
  }
  if (h.lockf) {
    for (const auto& d : h.lockf->table.delegs) {
      const auto c = h.lockf->table.clients.find(d.row);
      if (c == h.lockf->table.clients.end() ||
	  (c->second.incarnation == in.caller.incarnation &&
	   (!client_held(h, d.row) ||
	    c->second.client_owner == in.reclaim_client))) {
	continue;
      }
      if (!in.reclaim_client.empty() &&
	  (in.expired.contains(c->second.incarnation) ||
	   std::find(moved.held_at.begin(), moved.held_at.end(),
		     c->second.incarnation) != moved.held_at.end()) &&
	  c->second.client_owner == in.reclaim_client) {
	continue;
      }
      if (d.type == rgw::fsio::lock_deleg::WRITE || in.writer) {
	return -CLS_RGW_ERR_FSIO_CONFLICT;
      }
    }
    /* §6, §7.5:  another gateway's share deny:  deny read refuses any
     * open, deny write a writer (DENY_WRITE not a write through the
     * global open);  as the record's re-check judges a deny against the
     * open counts.  Not recalled:  refused */
    using deny = rgw::fsio::lock_deny;
    for (const auto& n : h.lockf->table.denies) {
      if ((n.incarnation() == in.caller.incarnation &&
	   !client_held(h, n.row)) ||
	  /* its own, coming with it */
	  std::find(moved.denies.begin(), moved.denies.end(), n) !=
	  moved.denies.end()) {
	continue;
      }
      const bool denies_write = (n.deny & deny::WRITE_MAND) ||
	((n.deny & deny::WRITE) && !in.bypass_deny_write);
      if ((n.deny & deny::READ) || (in.writer && denies_write)) {
	return -CLS_RGW_ERR_FSIO_SHARE_DENIED;
      }
    }
  }
  int r = join_once(h, in, out, fx);
  if (r == 0) {
    if (in.move) {
      apply_moves(h, in, moved, out);
    }
    applied(h, in.caller, in.seq);
  }
  return r;
}

namespace {
int construct_once(cls_rgw_fsio_head& h, const construct_in& in,
		   construct_out& out, cls_rgw_fsio_effects& fx);
}

int construct(cls_rgw_fsio_head& h, const construct_in& in, construct_out& out,
	      cls_rgw_fsio_effects& fx)
{
  if (fenced(h, in.caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (already_applied(h, in.caller, in.seq)) {
    out.already_applied = true;
    return 0;
  }
  const auto before = view_token(h);
  int r = construct_once(h, in, out, fx);
  if (r == 0) {
    applied(h, in.caller, in.seq);
    const auto after = view_token(h);
    out.view_switched = after &&
      after->k == cls_rgw_fsio_view_token::kind::session && after != before;
  }
  return r;
}

namespace {

/* FSIO_LOCKING_DESIGN.md §4:  a gateway's lock, deny and delegation rows
 * left when its own leave gives up its last open here, however they were
 * left:  a release lost has nobody else to repeat it.  Never an expiry's:
 * its incarnation's clients may yet reclaim them.  An NLM lock belongs to
 * no open, and stays (§4.5, N1);  an NLM share's deny does not.  The leave names nobody
 * to wake;  the waiters' periodic re-checks find what this unblocks */
void end_locks(cls_rgw_fsio_head& h, uint64_t inc, cls_rgw_fsio_effects& fx)
{
  if (!h.lockf) {
    return;
  }
  auto& t = h.lockf->table;
  const auto o = h.opens.find(inc);
  std::vector<rgw::fsio::lock_row> rows;
  using type = rgw::fsio::lock_owner_type;
  for (const auto& [row, c] : t.clients) {
    if (row.incarnation == inc &&
	(c.owner_type != static_cast<uint32_t>(type::NLM) ||
	 FSIO_SKIP_CHECK(NLM_OUTLIVES_OPEN)) &&
	/* nor what its gateway holds for reclaim, no open of which is left */
	!(o != h.opens.end() && o->second.held_delegs.contains(c.client_owner))) {
      rows.push_back(row);
    }
  }
  /* an NLM share is under an open of its own (§4.5):  what a lost call left
   * of its deny goes with the last open, unless held for reclaim */
  const auto nlm_denies = std::erase_if(t.denies, [&](const auto& n) {
    const auto c = t.clients.find(n.row);
    return n.incarnation() == inc && c != t.clients.end() &&
      c->second.owner_type == static_cast<uint32_t>(type::NLM) &&
      !client_held(h, n.row);
  });
  if (rows.empty() && !nlm_denies) {
    return;
  }
  for (const auto& row : rows) {
    t.remove_client(row);
  }
  if (nlm_denies) {
    t.drop_unused();
  }
  if (!h.lockf->empty()) {
    return;
  }
  h.lockf.reset();
  /* settle()'s rule:  a tracking-only head with nothing else left goes */
  if (!h.hdr && !h.holds_opens() && h.tracking_only() && h.opens.empty()) {
    fx.remove_head = true;
  }
}

} // anonymous namespace

int leave(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	  uint64_t seq, const cls_rgw_fsio_id& cs, bool writer,
	  const expired_t& expired, leave_out& out, cls_rgw_fsio_effects& fx,
	  const publish_intent* intent, bool handoff, bool discard,
	  bool kept)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  auto report_held = [&] {
    const auto i = h.opens.find(caller.incarnation);
    out.held = i != h.opens.end() &&
      (i->second.holds_access() ||
       (h.lockf && holds_nlm(h.lockf->table, caller.incarnation)));
  };
  if (already_applied(h, caller, seq)) {
    out.already_applied = true;
    report_held();
    return 0;
  }
  const bool had = holds_opens(h, caller.incarnation);
  int r = leave_once(h, caller, cs, writer, expired, out, fx, intent, handoff,
		     discard, kept);
  if (r == 0 && had && !holds_opens(h, caller.incarnation) &&
      !FSIO_SKIP_CHECK(LOCKS_END_WITH_LAST_OPEN)) {
    end_locks(h, caller.incarnation, fx);
  }
  if (r == 0) {
    applied(h, caller, seq);
  }
  report_held();
  return r;
}

int rebind(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   uint64_t seq, const cls_rgw_fsio_id& from, const cls_rgw_fsio_id& to,
	   uint32_t readers, rebind_out* out)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  rebind_out o;
  if (already_applied(h, caller, seq)) {
    o.already_applied = true;
  } else if (int r = rebind_once(h, caller, from, to, readers, o); r < 0) {
    return r;
  } else {
    applied(h, caller, seq);
  }
  if (out) {
    *out = o;
  }
  return 0;
}

int rejoin(cls_rgw_fsio_head& h, const rejoin_in& in, rejoin_out& out,
	   cls_rgw_fsio_effects& fx)
{
  if (fenced(h, in.caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (already_applied(h, in.caller, in.seq)) {
    out.already_applied = true;
    return 0;
  }
  int r = rejoin_once(h, in, out, fx);
  if (r == 0) {
    applied(h, in.caller, in.seq);
  }
  return r;
}

namespace {

/* Z4:  another handle, a sibling in the same process included, with an
 * open bound to the chunk set or to the published chunk set */
bool others_bound(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		  const cls_rgw_fsio_id& cs)
{
  const auto* pub = published_chunk_set(*h.hdr);
  for (const auto& [inc, o] : h.opens) {
    for (const auto& [hdl, ho] : o.handles) {
      if (cls_rgw_fsio_handle{inc, hdl} == caller) {
	continue;
      }
      for (const auto& [id, c] : ho.chunk_sets) {
	if ((id == cs || (pub && id == pub->id)) && (c.readers || c.writers)) {
	  return true;
	}
      }
    }
  }
  return false;
}

/* §3.1 step 6:  the published chunk set, its entry created if absent */
cls_rgw_fsio_id bind_published(cls_rgw_fsio_hdr& hdr, bool versioned)
{
  if (auto* p = published_chunk_set(hdr)) {
    return p->id;
  }
  cls_rgw_fsio_chunk_set cs;
  cs.id = hdr.draw();
  cs.state = state::PUBLISHED;
  if (versioned) {
    cs.manifest_at = at::INSTANCE;
    cs.instance = hdr.cur_instance;
  } else {
    cs.manifest_at = at::HEAD;
  }
  hdr.chunk_sets.push_back(cs);
  return cs.id;
}

/* §3.1 step 7:  a shadow, constructing;  the current generation's is
 * named by cur_shadow and, unversioned and not created, has the head
 * cloned in this op;  versioned the OLH holds no content and the gateway
 * clones the instance head itself (§4.1), and a created head holds none
 * either:  the gateway writes the shadow's shadow head (Z24) */
cls_rgw_fsio_id new_shadow(cls_rgw_fsio_head& h,
			   const cls_rgw_fsio_handle& constructor,
			   bool versioned, bool head_data, bool current,
			   cls_rgw_fsio_effects& fx)
{
  auto& hdr = *h.hdr;
  cls_rgw_fsio_chunk_set cs;
  cs.id = hdr.draw();
  cs.state = state::CONSTRUCTING;
  cs.manifest_at = at::SHADOW;
  cs.shadow.emplace();
  cs.shadow->constructor = constructor;
  if (versioned) {
    cs.shadow->base = hdr.cur_instance;	// §2.2, 8h
  }
  if (current) {
    hdr.cur_shadow = cs.id;
    if (!versioned && !hdr.created) {
      fx.clones.push_back(cls_rgw_fsio_clone{
	  cs.id, head_data ? 'd' : 'a', {},
	  FSIO_SKIP_CHECK(W1_SHADOW_STORES_PSEUDO_MANIFEST) ? ceph::buffer::list{} : h.manifest});
    }
  }
  hdr.chunk_sets.push_back(cs);
  return cs.id;
}

/* §4.1:  of a handle's reader count on `cs`, the ones no read open of its
 * own can give up:  its move's (S1 (a)) and its closed writer's (C8 (b)) */
uint32_t held_count(const cls_rgw_fsio_handle_opens& ho,
		    const cls_rgw_fsio_id& cs)
{
  return (ho.moved_from == cs ? 1 : 0) + (ho.kept_reader == cs ? 1 : 0);
}

/* §4.1, C8 (b):  the reader count a closed writer kept on a shadow,
 * given up when that shadow is published or discarded */
void drop_kept_reader(cls_rgw_fsio_handle_opens& ho)
{
  if (!ho.kept_reader) {
    return;
  }
  if (auto i = ho.chunk_sets.find(*ho.kept_reader);
      i != ho.chunk_sets.end() && i->second.readers > 0) {
    --i->second.readers;
  }
  ho.kept_reader.reset();
}

/* P7 (2026-12-27):  a publish or a discard fences each incarnation in
 * `declared` whose kept reader it drops, as an expiry fences what it
 * clears */
void drop_kept_reader(cls_rgw_fsio_head& h, const cls_rgw_fsio_id& id,
	       const expired_t* declared = nullptr)
{
  if (FSIO_SKIP_CHECK(PUBLISH_DROPS_KEPT_READERS)) {
    return;
  }
  for (auto& [inc, o] : h.opens) {
    bool dropped = false;
    for (auto& [hd, ho] : o.handles) {
      if (ho.kept_reader == id) {
	drop_kept_reader(ho);
	dropped = true;
      }
    }
    if (dropped && declared && declared->declared.contains(inc) &&
	!FSIO_SKIP_CHECK(DROP_FENCES_KEPT_READERS)) {
      fence_cleared(o, 0, true);
    }
  }
}

/* §4.1, S1 (a):  the reader count a moved writer holds on the chunk set
 * it joined, given up at its next sequenced call */
void drop_moved(cls_rgw_fsio_handle_opens& ho)
{
  if (!ho.moved_from) {
    return;
  }
  if (auto i = ho.chunk_sets.find(*ho.moved_from);
      i != ho.chunk_sets.end() && i->second.readers > 0) {
    --i->second.readers;
  }
  ho.moved_from.reset();
}

/* §4.1, S1 (a):  every writer open bound to `from` moves to `to`, with
 * its identity and join order;  lazy expiry has removed the dead's.  Each
 * but the caller's is not told, and its gateway reads `from` until its
 * next sequenced call:  a reader count there holds it */
void move_writers(cls_rgw_fsio_head& h, const cls_rgw_fsio_id& from,
		  const cls_rgw_fsio_id& to, const cls_rgw_fsio_handle& caller)
{
  for (auto& [inc, o] : h.opens) {
    for (auto& [hd, ho] : o.handles) {
      auto i = ho.chunk_sets.find(from);
      if (i == ho.chunk_sets.end() || i->second.writers == 0) {
	continue;
      }
      const auto c = i->second;		// the insert below moves it
      i->second.writers = 0;
      auto& d = ho.chunk_sets[to];
      d.writers += c.writers;
      d.writer_identity = c.writer_identity;
      d.joined_seq = c.joined_seq;
      /* the gateway reads what it joined until its next sequenced call:
       * a writer moved again before then keeps its hold there, which a
       * move after an abandon to new content (D4) would otherwise drop */
      if (cls_rgw_fsio_handle{inc, hd} != caller && !ho.moved_from &&
	  !FSIO_SKIP_CHECK(MOVED_WRITER_READS_JOINED)) {
	++ho.chunk_sets[from].readers;
	ho.moved_from = from;
      }
    }
  }
}

/* §3.4, §4.1:  the chunk set holding the caller's writer open:  the one
 * it names, or, moved since by another writer's construction (S1 (a)) or
 * an abandon sending it back (§3.8), its one writer open's */
cls_rgw_fsio_id writer_binding(cls_rgw_fsio_head& h,
			       const cls_rgw_fsio_handle& caller,
			       const cls_rgw_fsio_id& named)
{
  auto* o = h.find(caller);
  if (!o) {
    return named;
  }
  /* never into a header made since the one it names:  an open from before
   * the head was removed has nothing on the head now */
  if (!h.hdr || (named.nonce != h.hdr->nonce &&
		 !FSIO_SKIP_CHECK(WRITER_BINDING_STAYS_IN_HEADER))) {
    return named;
  }
  if (auto i = o->chunk_sets.find(named);
      i != o->chunk_sets.end() && i->second.writers) {
    return named;
  }
  for (const auto& [id, c] : o->chunk_sets) {
    if (c.writers) {
      return id;
    }
  }
  return named;
}

/* §3.8, W15:  a constructing shadow abandoned:  its entry and its
 * constructor's open go;  the writers S1 (a) moved into it go back where
 * their generation stands, the published chunk set while it is still
 * cur_shadow, a deferred generation's parent;  otherwise their opens go,
 * nothing written (§4.1) */
void clear_constructing(cls_rgw_fsio_head& h, const cls_rgw_fsio_id& id,
			const expired_t& expired, uint64_t caller)
{
  auto& hdr = *h.hdr;
  const auto* e = hdr.find(id);
  if (!e || e->state != state::CONSTRUCTING || !e->shadow) {
    return;
  }
  const bool current = hdr.cur_shadow && *hdr.cur_shadow == id;
  const auto parent = e->shadow->parent;
  const auto constructor = e->shadow->constructor;
  auto& v = hdr.chunk_sets;
  v.erase(std::remove_if(v.begin(), v.end(),
			 [&](const auto& x) { return x.id == id; }),
	  v.end());
  if (current && !FSIO_SKIP_CHECK(CUR_SHADOW_ABANDON)) {
    hdr.cur_shadow.reset();
  }
  /* the writers moved into it, never written */
  bool others = false;
  for (const auto& [inc, o] : h.opens) {
    for (const auto& [hd, ho] : o.handles) {
      auto i = ho.chunk_sets.find(id);
      others |= i != ho.chunk_sets.end() && i->second.writers &&
	cls_rgw_fsio_handle{inc, hd} != constructor;
    }
  }
  std::optional<cls_rgw_fsio_id> back;
  if (others && parent) {
    if (hdr.find(*parent)) {
      back = *parent;
    }
  } else if (others && current && !hdr.created && !h.tracking_only()) {
    /* a removal leaves nothing published:  a session D6 carried past it
     * and abandoned sends its moved writers nowhere, their opens released */
    back = bind_published(hdr, !is_null(hdr.cur_instance));
  }
  for (auto& [inc, o] : h.opens) {
    for (auto& [hd, ho] : o.handles) {
      auto i = ho.chunk_sets.find(id);
      if (i == ho.chunk_sets.end()) {
	continue;
      }
      const auto c = i->second;
      const cls_rgw_fsio_handle who{inc, hd};
      if (presumed_dead(expired, who) && (who == constructor || !back)) {
	hold_writers(o, inc, caller, c.writers);
      }
      if (c.writers && who != constructor) {
	if (back) {
	  auto& d = ho.chunk_sets[*back];
	  d.writers += c.writers;
	  d.writer_identity = c.writer_identity;
	  d.joined_seq = c.joined_seq;
	  if (ho.moved_from == back) {
	    drop_moved(ho);		// its writer open holds what it reads
	  }
	} else {
	  hdr.released.insert(who);	// its close ends its kept number
	}
      }
      ho.chunk_sets.erase(id);
    }
  }
  if (presumed_dead(expired, constructor) && constructor.incarnation != caller) {
    if (auto o = h.opens.find(constructor.incarnation); o != h.opens.end()) {
      fence_cleared(o->second, constructor.handle,
		    expired.declared.contains(constructor.incarnation));
    }
  }
}

int join_once(cls_rgw_fsio_head& h, const join_in& in, join_out& out,
	      cls_rgw_fsio_effects& fx)
{
  /* 0. a writer's create:  an absent head is made, a tracking-only head
   * whose header (3.) is created;  an S3 object fails an exclusive one
   * (§3.1, Z24) */
  bool creating = false;
  bool recreating = false;		// over a removed name's tracking-only head
  if (in.absent && (!in.writer || in.create == create_mode::NONE)) {
    return -EINVAL;
  }
  if (!h.exists) {
    if (!in.writer || in.create == create_mode::NONE) {
      return -ENOENT;
    }
    h.exists = true;
    creating = true;
  } else if (h.tracking_only()) {
    /* 1. a tracking-only head:  the name is deleted, unless it is being
     * created, which exists from its create:  any open joins it but an
     * exclusive create */
    if (!h.hdr || (!h.hdr->created && !live_session(h, *h.hdr))) {
      /* D4:  with create, a removed name with no session begins a
       * creation, its readers keeping the removed content (rule 8);  a
       * session an NFS unlink left goes on beside it, never joinable
       * (§3.6, 2026-12-04) */
      if (!in.writer || in.create == create_mode::NONE || h.olh ||
	  FSIO_SKIP_CHECK(CREATE_OVER_REMOVED_NAME)) {
	return -ENOENT;
      }
      recreating = true;
    }
    /* a session with data written is the name's content (D6, G9) */
    if (!recreating && in.writer && in.create == create_mode::EXCLUSIVE) {
      return -EEXIST;
    }
  } else if (!in.writer && h.olh && in.instance.empty() &&
	     !h.manifest.length() && !(h.hdr && h.hdr->created)) {
    /* a reader naming no version of a head with an OLH and no content of
     * its own:  a delete marker, the name with no current version;  only
     * a name being created is joined (§3.1, 2026-11-25), which an
     * abandoned or completed creation no longer is.  A head holding the
     * null version's content under an OLH is joined at the head (§2.5a) */
    return -ENOENT;
  } else if (in.writer && in.create == create_mode::EXCLUSIVE &&
	     !h.id_tag.empty() && !in.absent) {
    /* the OLH's ID tag says nothing of a name whose current version is
     * a delete marker:  absent decides below */
    return -EEXIST;
  }
  /* 2. lazy expiry, readers only;  what it empties is removed or
   * drained (§2.2), a drain the next header read finds (§3.4 step 4).
   * A head being created holds nothing to expire, and before 3. gives
   * it its header settle() would take it for an empty tracking-only
   * head */
  if (!creating) {
    const bool reclaims = !in.reclaim_client.empty() &&
      !FSIO_SKIP_CHECK(RECLAIM_FENCES);
    lazy_expire(h, in.expired, in.caller.incarnation,
		reclaims && (in.writer || !FSIO_SKIP_CHECK(MOVE_FENCES_FOR_READER)),
		reclaims && in.writer);
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx, in.caller);
  }
  /* 3. */
  if (!h.hdr) {
    h.hdr.emplace();
    h.hdr->nonce = in.nonce;
    h.hdr->next_counter = in.counter_seed;
    h.hdr->cur_instance = in.instance;
    h.hdr->created = creating;
  }
  auto& hdr = *h.hdr;
  if (recreating) {
    hdr.cur_shadow.reset();
    hdr.created = true;
    h.lineage_tag.reset();	// a new generation:  a new tag below
  }
  if (in.absent) {
    /* §3.1 step 0, 8i:  a create over a delete marker:  a creation under
     * way is joined, or refused if exclusive;  otherwise a new generation
     * of a name being created */
    if (hdr.created && hdr.cur_instance.empty()) {
      if (in.create == create_mode::EXCLUSIVE) {
	return -EEXIST;
      }
    } else {
      hdr.cur_instance.clear();
      hdr.cur_shadow.reset();
      hdr.created = true;
      h.lineage_tag.reset();	// a new generation:  a new tag below
    }
  } else if (!is_null(in.instance)) {
    hdr.created = false;	// §3.4, 8i:  the name has a current version
  }
  /* §2.5a:  joining the null version is as in an unversioned bucket */
  const bool versioned = !is_null(in.instance);
  /* 4. versioned:  a reader joining with the instance a publish in
   * flight has linked binds to its shadow, the current generation's or a
   * deferred one's, counted by its own ocnt_add;  not a publish onto the
   * null version, which has no link before it lands;  otherwise the OLH
   * names another instance, a new current generation, the old version's
   * published entry staying at INSTANCE */
  const cls_rgw_fsio_chunk_set* linked = nullptr;
  if (!in.instance.empty() && !same_instance(in.instance, hdr.cur_instance)) {
    if (!in.writer && !FSIO_SKIP_CHECK(JOIN_BINDS_LINKED_PUBLISH)) {
      for (const auto& e : hdr.chunk_sets) {
	if (e.state == state::PUBLISHING && e.publishing &&
	    !is_null(e.publishing->instance) &&
	    same_instance(e.publishing->instance, in.instance)) {
	  linked = &e;
	  break;
	}
      }
    }
    if (!linked) {
      hdr.cur_instance = in.instance;
      hdr.cur_shadow.reset();
    }
  }
  /* 5. */
  if (!linked) {
    auto* sh = current_shadow(hdr);
    if (in.writer && sh && (sh->state == state::CONSTRUCTING ||
			    sh->state == state::PUBLISHING)) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
    if (!in.writer && versioned && sh && sh->state == state::PUBLISHING) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
  }
  /* 6., 7. */
  cls_rgw_fsio_id bind;
  if (linked) {
    bind = linked->id;
  } else if (!in.writer && hdr.created) {
    /* §3.1:  a name being created has only its shadow */
    auto* sh = current_shadow(hdr);
    if (!sh) {
      return -ENOENT;
    }
    if (sh->state != state::READY) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
    bind = sh->id;
  } else if (auto* ls = !in.writer && !versioned ? live_session(h, hdr)
						   : nullptr) {
    /* D4:  a new open joins the one mutable view, the session with data
     * written;  one not ready yet, after a removal, has nothing else */
    const auto* ff = hdr.find_finalize(ls->id);
    if (ls->state == state::READY) {
      bind = ls->id;
    } else if (ff && !FSIO_SKIP_CHECK(FINALIZE_SESSION_IS_VIEW)) {
      bind = ff->from;		// §3.7:  the view still, cloned from there
    } else if (h.tracking_only()) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    } else {
      bind = bind_published(hdr, versioned);
    }
  } else if (!in.writer) {
    bind = bind_published(hdr, versioned);
  } else if (auto* sh = current_shadow(hdr)) {
    bind = sh->id;
    sh->uncompleted_publish.reset();	// 8j:  its close publishes now
  } else if (hdr.created) {
    /* 0., 7.:  a create constructs at its join, the object key existing
     * from its create;  the created head given its lineage tag, the new
     * file's write session's parent lineage tag (§3.1, §4.1) */
    bind = new_shadow(h, in.caller, versioned, in.head_data, true, fx);
    if (!h.lineage_tag) {
      h.lineage_tag = fmt::format("fsio.{}", bind.to_str());
    }
    hdr.find(bind)->shadow->parent_lineage_tag = h.lineage_tag;
    out.construct = true;
    /* A.1, §7:  the creation's attributes with the name, so no view of it
     * is without them (versioned:  stage 3) */
    if (in.creation && !versioned) {
      auto v = attr_view(h);
      attrs_setattrs(v, *in.creation, true, in.now);
      attr_apply(h, v);
    }
  } else {
    /* §4.1 step 1:  bound as a reader is;  its first data write
     * constructs (fsio_construct) */
    bind = bind_published(hdr, versioned);
    /* stage 3:  versioned, the entry names the version's lineage, the
     * key of its writers' records before their first write */
    if (auto* e = hdr.find(bind); versioned && e && !e->lineage_tag &&
	in.lineage_tag && !FSIO_SKIP_CHECK(V_JOIN_KEYS_UNCONSTRUCTED)) {
      e->lineage_tag = in.lineage_tag;
    }
  }
  auto& c = h.counts(in.caller, bind);
  if (in.writer) {
    ++c.writers;
    /* §3.5, Y16, Z14:  the writer's identity, and the order it joined in
     * (a counter value drawn here, so no two writers tie) */
    c.writer_identity = in.identity;
    c.joined_seq = hdr.draw().counter;
  } else {
    ++c.readers;
  }
  out.bound = bind;
  /* §3.1:  the reply carries what the gateway needs from the join, as
   * the join saw it, so it need not read the head again */
  if (const auto* e = hdr.find(bind)) {
    out.state = e->state;
    if (e->shadow) {
      if (!e->shadow->extent.empty()) {
	out.last_run = e->shadow->extent.back();
      }
    }
  }
  out.others = others_bound(h, in.caller, bind);
  return 0;
}

int construct_once(cls_rgw_fsio_head& h, const construct_in& in,
		   construct_out& out, cls_rgw_fsio_effects& fx)
{
  if (!h.hdr) {
    return -EINVAL;
  }
  lazy_expire(h, in.expired, in.caller.incarnation);
  {
    std::vector<cls_rgw_fsio_id> drained;	// the FSIO expirer sends them
    settle(h, drained, fx, in.caller);
  }
  auto* o = h.find(in.caller);
  if (!h.hdr || !o) {
    return -EINVAL;
  }
  /* the chunk set it joined, or where it was moved since */
  const auto from = writer_binding(h, in.caller, in.cs);
  if (!o->chunk_sets.count(from) || o->chunk_sets[from].writers == 0) {
    return -EINVAL;
  }
  auto& hdr = *h.hdr;
  const auto* e = hdr.find(from);
  if (!e) {
    return -EINVAL;
  }
  /* round 28 RGW 6:  a tail-keeping supersede's retired entry is built
   * from the head, its replaced-content record re-keyed to the head's
   * lineage tag */
  const bool rekey = e->state == state::RETIRED && e->shares_tail;
  const auto from_tag = e->lineage_tag;
  const bool versioned = !is_null(hdr.cur_instance);
  cls_rgw_fsio_id to;
  if (e->is_shadow()) {
    /* moved here by another writer's construction (S1 (a)):  usable once
     * its constructor readies it */
    if (e->state == state::CONSTRUCTING) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
    /* or carried over by a finalize, once it is done (§3.7, 2026-12-29) */
    if (const auto* ff = hdr.find_finalize(e->id); ff && ff->to == e->id) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
    to = e->id;
  } else if (e->state == state::RETIRED && !e->shares_tail &&
	     (versioned || e->unlinked ||
	      /* FSIO_LOCKING_DESIGN.md §6.3:  a write delegation's writer,
	       * a forward proposal against what it joined */
	      (in.delegated &&
	       !FSIO_SKIP_CHECK(DELEGATED_WRITER_KEEPS_GENERATION)) ||
	      (!current_shadow(hdr) &&
	       (h.tracking_only() ||
		(h.olh && !h.olh_names_null() &&
		 !FSIO_SKIP_CHECK(NULL_REMOVAL_BUILDS_FROM_CLONE)))))) {
    /* a deferred generation's shadow, cloned from the leaf clone by the
     * gateway (F5);  not the current generation's.  Unversioned, only
     * after a removal with no session, an NFS unlink, or for a writer
     * holding a write delegation (§6.3 of the locking design):  otherwise
     * a writer that has not written is a reader, and moves to the current
     * generation (D1, D4, below).  The null version's removal from an OLH
     * head (§2.5a) is the unversioned removal:  the head no longer holds
     * the content once the OLH names another version or a delete marker
     * (DECISIONS 2026-12-08) */
    if (!e->clone) {
      return -EINVAL;
    }
    const bool unlinked = e->unlinked;
    const auto r = *e->clone;
    const auto tag = e->lineage_tag;
    to = new_shadow(h, in.caller, versioned, in.head_data, false, fx);
    auto& sh = *hdr.find(to)->shadow;
    sh.parent = from;
    sh.parent_lineage_tag = tag;
    /* after a removal with no session, its data written makes it NFS's one
     * mutable view, a creation under way (D6):  current, built from the
     * removed content it read */
    /* after an NFS unlink, a session of the unlinked file:  deferred,
     * never joinable, whatever made the name since (§3.6, 2026-12-04) */
    if (!versioned && !h.olh &&
	(!unlinked || FSIO_SKIP_CHECK(UNLINKED_BUILD_NOT_CURRENT))) {
      hdr.cur_shadow = to;
    }
    out.clone_from = r;
    out.construct = true;
    move_writers(h, from, to, in.caller);
  } else if (e->state == state::PUBLISHED && e != published_chunk_set(hdr)) {
    /* versioned:  a version the OLH no longer names, the generation it
     * joined;  the gateway clones that instance head (§4.1), but the null
     * version's content is the head's own (§2.5a), cloned here */
    const auto inst = e->instance;
    const bool on_head = e->manifest_at == at::HEAD;
    to = new_shadow(h, in.caller, versioned, in.head_data, false, fx);
    auto& sh = *hdr.find(to)->shadow;
    sh.parent = from;
    if (inst) {
      sh.base = *inst;
    }
    /* stage 3:  the version it joined is its parent (§3.5) */
    sh.parent_lineage_tag = in.parent_lineage_tag;
    if (on_head) {
      fx.clones.push_back(cls_rgw_fsio_clone{
	  to, in.head_data ? 'd' : 'a', {},
	  FSIO_SKIP_CHECK(W1_SHADOW_STORES_PSEUDO_MANIFEST) ? ceph::buffer::list{} : h.manifest});
    }
    out.construct = true;
    move_writers(h, from, to, in.caller);
  } else if (e->state == state::PUBLISHED || e->state == state::RETIRED) {
    /* the published chunk set, or one a tail-keeping supersede retired,
     * whose leaf clone has no content:  the current generation, built
     * from the head (§4.1, S2 (i)) */
    if (auto* sh = current_shadow(hdr)) {
      if (sh->state != state::READY) {
	return -CLS_RGW_ERR_FSIO_BUSY;
      }
      sh->uncompleted_publish.reset();	// 8j
      to = sh->id;
    } else {
      /* stage 4, versioned (increment 6):  the joined version's
       * identity, read under the header's identity_seq:  moved since, the
       * read is stale */
      if (versioned && in.identity_seq &&
	  *in.identity_seq != hdr.identity_seq &&
	  !FSIO_SKIP_CHECK(V_IDENTITY_SEQ_GUARD)) {
	return -ECANCELED;
      }
      to = new_shadow(h, in.caller, versioned, in.head_data, true, fx);
      /* versioned (stage 3), the joined instance's, which the gateway
       * read:  the OLH head carries none */
      hdr.find(to)->shadow->parent_lineage_tag =
	versioned ? in.parent_lineage_tag : h.lineage_tag;
      /* stage 4:  the size of the content it is built from, read under
       * the op's guard (versioned:  the instance its count holds) */
      hdr.find(to)->shadow->parent_size = in.parent_size;
      if (versioned && in.start_identity) {
	auto& sh = *hdr.find(to)->shadow;
	sh.tracked_identity = in.start_identity;
	for (const char* n : {"uid", "gid", "mode"}) {
	  sh.tracked_mtimes[n] = in.start_mtime;
	}
      }
      out.construct = true;
    }
    move_writers(h, from, to, in.caller);
  } else {
    return -EINVAL;
  }
  /* §4.6, stage 4:  the first data write's offset:  the session may
   * overwrite, its identity the head's before this write's
   * attribute flags */
  if (in.offset) {
    if (auto* t = hdr.find(to); t && t->shadow) {
      overwrote(h, *t->shadow, *in.offset);
    }
  }
  /* §3.5, §4.6:  the writer's first data write:  data_written, and an
   * unprivileged one's unpriv_written;  its setid clear is a call of its
   * own (A.8), sent when the reply's setid has a bit (versioned:
   * stage 3) */
  if (!versioned) {
    auto v = attr_view(h);
    if (rekey && from_tag && h.lineage_tag && *from_tag != *h.lineage_tag) {
      if (auto r = v.replaced.find(*from_tag);
	  r != v.replaced.end() && !v.replaced.count(*h.lineage_tag)) {
	v.replaced[*h.lineage_tag] = r->second;
	v.replaced.erase(r);
      }
    }
    attrs_first_write(v, to, in.privileged, ceph::real_time{});
    attr_apply(h, v);
    {
      auto w = attr_view(h);
      out.setid = attrs_clear_setid(w, to);	// a trial on a copy
    }
  }
  /* versioned:  data_written, which the attribute core sets above */
  if (auto* t = hdr.find(to); t && t->shadow) {
    t->shadow->data_written = true;
  }
  if (auto* c = h.find(in.caller)) {
    drop_moved(*c);			// it now reads its shadow
  }
  {
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx, in.caller);
    if (!drained.empty()) {
      out.drained = drained.front();
    }
  }
  out.bound = to;
  if (const auto* t = h.hdr ? h.hdr->find(to) : nullptr) {
    out.state = t->state;
    if (t->shadow) {
      if (!t->shadow->extent.empty()) {
	out.last_run = t->shadow->extent.back();
      }
      out.parent_size = t->shadow->parent_size;
      out.overwriting = t->shadow->overwrite_identity.has_value();
    }
  }
  out.others = others_bound(h, in.caller, to);
  return 0;
}

} // anonymous namespace

void add_run(std::vector<cls_rgw_fsio_run>& extent, cls_rgw_fsio_run run,
	     size_t max_runs)
{
  if (run.last < run.first) {
    std::swap(run.first, run.last);
  }
  extent.push_back(run);
  std::sort(extent.begin(), extent.end());
  std::vector<cls_rgw_fsio_run> merged;
  for (const auto& r : extent) {
    if (!merged.empty() && r.first <= merged.back().last + 1) {
      merged.back().last = std::max(merged.back().last, r.last);
    } else {
      merged.push_back(r);
    }
  }
  /* the cap:  the smallest gap's pair merges, its gap becoming fenced
   * holes at a finalize, never an unbounded header */
  while (merged.size() > std::max<size_t>(max_runs, 1) &&
	 !FSIO_SKIP_CHECK(Z11_EXTENT_CAPS_RUNS)) {
    size_t best = 0;
    for (size_t i = 1; i + 1 < merged.size(); ++i) {
      if (merged[i + 1].first - merged[i].last <
	  merged[best + 1].first - merged[best].last) {
	best = i;
      }
    }
    merged[best].last = merged[best + 1].last;
    merged.erase(merged.begin() + best + 1);
  }
  extent = std::move(merged);
}

int ready(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	  const cls_rgw_fsio_id& cs,
	  const std::vector<cls_rgw_fsio_run>& runs, size_t max_runs,
	  std::optional<cls_rgw_fsio_id>* drained)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (!h.hdr) {
    return -EINVAL;
  }
  auto* e = h.hdr->find(cs);
  if (!e) {
    return -EINVAL;
  }
  auto* o = h.find(caller);
  if (!o || !o->chunk_sets.count(cs) || o->chunk_sets[cs].writers == 0) {
    return -EINVAL;
  }
  /* §4.1, F5:  a deferred generation's parent, drained once its shadow
   * is ready:  reported to every application, a repeat's included, for
   * the constructor to send */
  auto report_parent = [&] {
    const auto* x = h.hdr ? h.hdr->find(cs) : nullptr;
    if (drained && x && x->shadow && x->shadow->parent) {
      if (const auto* p = h.hdr->find(*x->shadow->parent); p && p->drained) {
	*drained = p->id;
      }
    }
  };
  /* §2.2, A2:  idempotent by its effect:  a repeat finding the shadow
   * ready changes nothing (not even extent, which fsio_extend may have
   * grown since) and succeeds */
  if (e->state == state::READY) {
    report_parent();
    return 0;
  }
  if (e->state != state::CONSTRUCTING) {
    return -EINVAL;
  }
  e->state = state::READY;
  e->shadow->extent.clear();
  for (const auto& r : runs) {
    add_run(e->shadow->extent, r, max_runs);
  }
  /* §4.1, F5:  a deferred generation's parent counts as bound only until
   * fsio_ready:  it may drain now, for the constructor to send */
  std::vector<cls_rgw_fsio_id> d;
  cls_rgw_fsio_effects fx;
  settle(h, d, fx, caller);
  report_parent();
  return 0;
}

int writer_identity(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		    const cls_rgw_fsio_id& cs, const std::string& identity)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  auto* o = h.find(caller);
  if (!h.hdr || !o) {
    return -EINVAL;
  }
  auto c = o->chunk_sets.find(cs);
  if (c == o->chunk_sets.end() || c->second.writers == 0) {
    return -EINVAL;
  }
  c->second.writer_identity = identity;
  return 0;
}

int extend(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   const cls_rgw_fsio_id& cs, const cls_rgw_fsio_run& run,
	   size_t max_runs)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (!h.hdr) {
    return -EINVAL;
  }
  auto* e = h.hdr->find(cs);
  if (!e || !e->shadow) {
    return -EINVAL;
  }
  if (e->state == state::PUBLISHING) {
    return -CLS_RGW_ERR_FSIO_BUSY;    // frozen, or a fenced finalize's (§3.7)
  }
  auto* o = h.find(caller);
  if (!o || !o->chunk_sets.count(cs) || o->chunk_sets[cs].writers == 0) {
    return -EINVAL;
  }
  add_run(e->shadow->extent, run, max_runs);
  return 0;
}

namespace {

/* the shadow a writer reports on:  it holds a writer open there, as
 * fsio_extend requires */
cls_rgw_fsio_chunk_set* writer_shadow(cls_rgw_fsio_head& h,
				      const cls_rgw_fsio_handle& caller,
				      const cls_rgw_fsio_id& cs)
{
  if (!h.hdr) {
    return nullptr;
  }
  auto* e = h.hdr->find(cs);
  if (!e || !e->shadow) {
    return nullptr;
  }
  auto* o = h.find(caller);
  if (!o || !o->chunk_sets.count(cs) || o->chunk_sets[cs].writers == 0) {
    return nullptr;
  }
  return e;
}

} // anonymous namespace

int truncate(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     uint64_t seq, const cls_rgw_fsio_id& cs, uint64_t size,
	     truncate_out& out)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  out = truncate_out{};
  auto is_view = [&] {
    const auto t = view_token(h);
    return t && t->k == cls_rgw_fsio_view_token::kind::session &&
      t->shadow == cs;
  };
  if (already_applied(h, caller, seq)) {
    out.already_applied = true;
    out.view = is_view();		// its reply lost:  the send with it
    return 0;
  }
  auto* e = writer_shadow(h, caller, cs);
  if (!e) {
    return -EINVAL;
  }
  if (e->state == state::PUBLISHING &&
      !FSIO_SKIP_CHECK(W14_PUBLISHING_FREEZES_SIZE)) {
    return -CLS_RGW_ERR_FSIO_BUSY;    // W14, as fsio_extend
  }
  auto& sh = *e->shadow;
  sh.data_written = true;		// §4.1:  a size change is a data write
  overwrote(h, sh, size);		// stage 4:  below the parent's size
  applied(h, caller, seq);
  out.view = is_view();
  return 0;
}

namespace {

/* the session overwrites the content the head shows:  unversioned, its
 * parent lineage tag is the head's;  versioned (increment 6), the version
 * it was built from is the one the OLH names;  a null version, whose
 * content is this head's (§2.5a), as unversioned */
bool on_current_content(const cls_rgw_fsio_head& h,
			const cls_rgw_fsio_shadow& sh)
{
  if (h.olh && !h.olh_names_null()) {
    return !h.olh_removed && !sh.base.empty() && sh.base == h.olh_instance;
  }
  if (!is_null(sh.base)) {
    return false;			// built from a version, the null now current
  }
  return sh.parent_lineage_tag && sh.parent_lineage_tag == h.lineage_tag;
}

} // anonymous namespace

void overwrote(const cls_rgw_fsio_head& h, cls_rgw_fsio_shadow& sh,
	       uint64_t offset)
{
  if (sh.overwrite_identity && !FSIO_SKIP_CHECK(OVERWRITE_WRITE_ONCE)) {
    return;				// the first overwriting call's identity stands
  }
  if (!on_current_content(h, sh)) {
    return;			// built from content the head no longer shows
  }
  if (offset >= sh.parent_size) {
    return;				// an append, or a new file's write
  }
  if (h.olh && !h.olh_names_null()) {
    /* versioned:  the joined version's identity, its changes applied */
    if (sh.tracked_identity) {
      sh.overwrite_identity = *sh.tracked_identity;
    }
    return;
  }
  sh.overwrite_identity = h.attrs.identity;
}

int overwrite(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	      const cls_rgw_fsio_id& cs, uint64_t offset, bool* overwriting,
	      uint64_t* parent_size)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  auto* e = writer_shadow(h, caller, cs);
  if (!e) {
    return -EINVAL;
  }
  overwrote(h, *e->shadow, offset);
  if (overwriting) {
    *overwriting = e->shadow->overwrite_identity.has_value();
  }
  if (parent_size) {
    *parent_size = e->shadow->parent_size;
  }
  return 0;
}

std::optional<cls_rgw_fsio_overwrite> current_overwrite(const cls_rgw_fsio_head& h)
{
  if (!h.hdr || !h.hdr->cur_shadow) {
    return std::nullopt;
  }
  const auto* e = h.hdr->find(*h.hdr->cur_shadow);
  if (!e || !e->is_shadow() || !e->shadow ||
      !e->shadow->overwrite_identity ||
      !on_current_content(h, *e->shadow)) {
    return std::nullopt;
  }
  return cls_rgw_fsio_overwrite{e->id, *e->shadow->overwrite_identity};
}

namespace {

int leave_once(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	       const cls_rgw_fsio_id& named, bool writer,
	       const expired_t& expired, leave_out& out,
	       cls_rgw_fsio_effects& fx, const publish_intent* intent,
	       bool handoff, bool discard, bool kept)
{
  /* §3.8:  a writer whose open an abandon removed, its generation gone
   * (`released`):  its close ends its last sequence number, which none of
   * its earlier calls can still need.  Any other writer with no open here
   * fails, keeping its hint (H1) */
  auto end_kept = [&] {
    if (!writer || !h.hdr || !h.hdr->released.erase(caller)) {
      return false;
    }
    if (auto* c = h.find(caller)) {
      drop_moved(*c);
    }
    if (auto i = h.opens.find(caller.incarnation);
	!h.find(caller) && i != h.opens.end()) {
      i->second.seqs.erase(caller.handle);
      if (idle_record(h, i)) {
	h.opens.erase(i);
      }
    }
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx, caller);
    if (!drained.empty()) {
      out.drained = drained.front();
    }
    out.left = named;
    return true;
  };
  /* §4.1, C8 (b):  a closed writer's kept binding ended by its gateway,
   * at its next use after the publish or at the handle's release:  the
   * count given up if the publish has not already removed it;  the
   * handle's last sequence number ended if that publish emptied its
   * record, as a released writer's close ends it (§3.8) */
  if (kept) {
    if (writer) {
      return -EINVAL;
    }
    lazy_expire(h, expired, caller.incarnation);
    auto* o = h.find(caller);
    if (!o) {
      auto i = h.opens.find(caller.incarnation);
      if (i == h.opens.end() || !i->second.seqs.erase(caller.handle)) {
	return -EINVAL;			// nothing of it here (§3)
      }
      if (idle_record(h, i)) {
	h.opens.erase(i);
      }
      out.left = named;
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
      return 0;
    }
    out.left = named;
    const bool its = o->kept_reader == named;
    if (its) {
      drop_kept_reader(*o);
    }
    /* what lazy_expire() emptied too, whether its count was there or not */
    if (its || !FSIO_SKIP_CHECK(KEPT_LEAVE_SETTLES)) {
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
    }
    return 0;
  }
  if (!h.hdr) {
    return -EINVAL;
  }
  cls_rgw_fsio_id cs = named;
  lazy_expire(h, expired, caller.incarnation);
  auto* o = h.find(caller);
  /* §3.4:  a writer that named the chunk set it joined, moved since
   * (S1 (a), §3.8):  its one writer open */
  if (writer) {
    cs = writer_binding(h, caller, cs);
  }
  /* a released writer's record may hold only its move's reader count */
  if (!o || !o->chunk_sets.count(cs) ||
      (writer && o->chunk_sets[cs].writers == 0 &&
       h.hdr->released.count(caller))) {
    return end_kept() ? 0 : -EINVAL;
  }
  out.left = cs;
  auto& c = o->chunk_sets[cs];
  auto* e = h.hdr->find(cs);
  /* versioned:  the version of the content the open read (§2.5, W7) */
  if (e && !FSIO_SKIP_CHECK(W7_LEAVE_RETURNS_VERSION_READ)) {
    if (e->manifest_at == at::INSTANCE && e->instance) {
      out.instance = *e->instance;
    } else if (e->publishing) {
      out.instance = e->publishing->instance;
    }
  }
  if (writer) {
    if (c.writers == 0 || !e) {
      return -EINVAL;
    }
    drop_moved(*o);
    if (!e->is_shadow()) {
      /* §4.1:  a writer that never constructed wrote nothing:  it leaves
       * as a reader does, nothing to publish or hand off */
      if (handoff) {
	return -EINVAL;
      }
      --c.writers;
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
      return 0;
    }
    /* carried over by a finalize under way (§3.7, 2026-12-29):  its close, a
     * hand-off too, waits until the shadow is ready, and publishes then if it is
     * the last;  timed out, its open goes, and the finalizer publishes */
    if (const auto* ff = h.hdr->find_finalize(cs); ff && ff->to == cs &&
	!FSIO_SKIP_CHECK(CARRIED_CLOSE_WAITS)) {
      if (!ff->timed_out) {
	return -CLS_RGW_ERR_FSIO_BUSY;
      }
      --c.writers;
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
      return 0;
    }
    if (handoff) {
      /* its hint is by the shadow it names (§2.7):  moved to another since, by a
       * finalize, it adds that one's first, and calls again */
      if (cs != named && !FSIO_SKIP_CHECK(HANDOFF_NAMES_ITS_SHADOW)) {
	return -CLS_RGW_ERR_FSIO_CONFLICT;
      }
      /* §3.4, 8j:  a hand-off:  the writer's open goes and the publish is
       * left uncompleted, nobody holding it:  a ready shadow unfrozen, a
       * written versioned one still publishing */
      if (e->state == state::READY) {
	if (h.bound(cs).writers == 1) {
	  e->uncompleted_publish = c.writer_identity;
	}
      } else if (e->state == state::PUBLISHING && e->publishing &&
		 e->publishing->publisher == caller) {
	e->uncompleted_publish = e->publishing->identity;
      } else {
	return -EINVAL;
      }
      --c.writers;
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
      return 0;
    }
    if (e->state == state::CONSTRUCTING) {
      /* §3.4:  a constructor that gives up abandons its shadow, its GC
       * entry already sent (W15), the writers moved into it sent back
       * (§3.8);  another writer, moved here and never written, leaves */
      if (e->shadow && e->shadow->constructor == caller) {
	if (FSIO_SKIP_CHECK(W15_CONSTRUCTOR_MAY_ABANDON)) {
	  return -EINVAL;
	}
	clear_constructing(h, cs, expired, caller.incarnation);
	out.abandoned = true;
      } else {
	--c.writers;
      }
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
      return 0;
    }
    if (h.bound(cs).writers == 1) {
      /* §3.4:  the last writer freezes its shadow;  only a ready shadow
       * can enter publishing (§4.2) */
      if (e->state != state::READY) {
	return -EINVAL;
      }
      if (discard) {
	/* §3.4, §3.5 item 4, 8h:  its publish refused:  retired as
	 * superseded content is, drained once nothing is bound to it */
	e->state = state::RETIRED;
	if (h.hdr->cur_shadow && *h.hdr->cur_shadow == cs) {
	  h.hdr->cur_shadow.reset();
	}
	drop_kept_reader(h, cs, &expired);	// C8 (b), P7
	--c.writers;
	std::vector<cls_rgw_fsio_id> drained;
	settle(h, drained, fx, caller);
	if (!drained.empty()) {
	  out.drained = drained.front();
	}
	return 0;
      }
      e->state = state::PUBLISHING;
      e->publishing.emplace();
      e->publishing->publisher = caller;
      e->publishing->identity = c.writer_identity;   // §3.5, Z14
      if (intent) {
	/* versioned:  the claim and the OSD's epoch (§4.2 step 2) */
	e->publishing->instance = intent->instance;
	e->publishing->displaced = intent->displaced;
	e->publishing->token = intent->token;
	e->publishing->olh_epoch = intent->now_epoch;
	out.olh_epoch = intent->now_epoch;
	if (!FSIO_SKIP_CHECK(W7_LEAVE_RETURNS_VERSION_READ)) {
	  out.instance = intent->instance;
	}
      }
      out.publishing = true;
      /* §4.1:  the reader count its move held, given up above */
      std::vector<cls_rgw_fsio_id> drained;
      settle(h, drained, fx, caller);
      if (!drained.empty()) {
	out.drained = drained.front();
      }
      return 0;
    }
    --c.writers;
    /* §4.1, C8 (b):  the session continues:  bound as a reader until the
     * publish, so its gateway serves its own writes after the close */
    if (e->is_shadow() && e->state == state::READY && !discard &&
	!handoff && o->kept_reader != cs &&
	!FSIO_SKIP_CHECK(LEAVE_KEEPS_CLOSING_WRITER)) {
      drop_kept_reader(*o);
      ++o->chunk_sets[cs].readers;
      o->kept_reader = cs;
      out.kept = true;
    }
  } else {
    if (c.readers <= held_count(*o, cs)) {
      return -EINVAL;			// §4.1:  not a count it holds otherwise
    }
    --c.readers;
  }
  std::vector<cls_rgw_fsio_id> drained;
  settle(h, drained, fx, caller);
  if (!drained.empty()) {
    out.drained = drained.front();
  }
  return 0;
}


int rebind_once(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		const cls_rgw_fsio_id& from, const cls_rgw_fsio_id& to,
		uint32_t readers, rebind_out& out)
{
  if (!h.hdr) {
    return -EINVAL;
  }
  auto* f = h.hdr->find(from);
  auto* t = h.hdr->find(to);
  /* what the caller's own writer is bound to, a deferred generation's
   * too:  a handle that writes binds its readers there (round 26;
   * 2026-12-02) -- its shadow, or the content a writer not yet
   * constructed joined (§4.1), which that writer's open holds */
  const auto* own = h.find(caller);
  const bool writes_to = own && t &&
    own->chunk_sets.count(to) && own->chunk_sets.at(to).writers > 0 &&
    !FSIO_SKIP_CHECK(REBIND_TO_OWN_BINDING);
  const bool readable = t && (!t->is_shadow() || t->state == state::READY ||
			      t->state == state::PUBLISHING);
  /* §3.3:  to the published chunk set (at INSTANCE when versioned, A18)
   * or the current shadow, ready or publishing, or the caller's own */
  if (!f || !t ||
      !(t == published_chunk_set(*h.hdr) ||
	(writes_to && readable) ||
	(h.hdr->cur_shadow && t->id == *h.hdr->cur_shadow &&
	 (t->state == state::READY || t->state == state::PUBLISHING)))) {
    return -EINVAL;
  }
  /* versioned:  no follower arrives between the publisher's read of the
   * readers and the publish (§3, W7).  A publish that claimed an
   * instance, a created name's included though its header names no
   * version;  or any over a header naming one, a null current version
   * counting, since the header cannot tell suspended from enabled */
  if (t->state == state::PUBLISHING && t->publishing &&
      (!t->publishing->instance.empty() || !h.hdr->cur_instance.empty()) &&
      !FSIO_SKIP_CHECK(W7_REBIND_WAITS_ON_PUBLISHING)) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  auto* o = h.find(caller);
  if (!o || !o->chunk_sets.count(from) ||
      o->chunk_sets[from].readers < readers + held_count(*o, from)) {
    return -EINVAL;
  }
  o->chunk_sets[from].readers -= readers;
  o->chunk_sets[to].readers += readers;
  /* its reads move off a shadow a finalize replaced, to where its writer is
   * (§3.7);  not off the content an unwritten writer joined (S1 (a)), which it
   * reads until its writer's next call */
  if (writes_to && f->shadow && o->moved_from == from) {
    drop_moved(*o);
  }
  /* §3.4, A19:  what empties is handled as fsio_leave handles it;  a
   * retired chunk set's drain goes to the caller */
  std::vector<cls_rgw_fsio_id> drained;
  cls_rgw_fsio_effects fx;
  settle(h, drained, fx, caller);
  if (!drained.empty()) {
    out.drained = drained.front();
  }
  return 0;
}

int rejoin_once(cls_rgw_fsio_head& h, const rejoin_in& in, rejoin_out& out,
		cls_rgw_fsio_effects& fx)
{
  if (!h.hdr) {
    return -EINVAL;
  }
  auto& hdr = *h.hdr;
  auto* o = h.find(in.caller);
  if (!o) {
    return -EINVAL;
  }
  const auto from = writer_binding(h, in.caller, in.cs);
  const auto fi = o->chunk_sets.find(from);
  const auto* e = hdr.find(from);
  if (fi == o->chunk_sets.end() || fi->second.writers == 0 || !e) {
    return -EINVAL;
  }
  /* §3.6:  a writer of the file an NFS unlink removed builds that file's
   * session, never the name's view, whatever made the name since */
  if (e->unlinked && !FSIO_SKIP_CHECK(REJOIN_KEEPS_UNLINKED)) {
    return -EINVAL;
  }
  /* rule 6:  a writer that has written never moves;  one moved into the
   * current shadow by another's construction (S1) is where a join binds */
  if (e->is_shadow() && !(hdr.cur_shadow && *hdr.cur_shadow == from)) {
    return -EINVAL;
  }
  if (in.readers && (!o->chunk_sets.count(in.rcs) ||
		     o->chunk_sets.at(in.rcs).readers <
		       in.readers + held_count(*o, in.rcs))) {
    return -EINVAL;
  }
  /* a name being created with no session:  a writer's join would build a
   * creation, which a write open made before it is not */
  if (hdr.created && !current_shadow(hdr)) {
    return -ENOENT;
  }
  const auto before = fi->second;
  /* the last writer of a session S1 (a) moved it into, its other writers
   * gone:  its leave would publish that session (§3.4), so a move away
   * would strand what they wrote */
  const bool strands = e->is_shadow() && e->state == state::READY &&
    h.bound(from).writers == 1 && !FSIO_SKIP_CHECK(REJOIN_PUBLISHES_FIRST);
  std::optional<std::pair<cls_rgw_fsio_head, cls_rgw_fsio_effects>> saved;
  if (strands) {
    saved.emplace(h, fx);		// the join below, undone if it moves
  }
  join_in jin{in.caller, 0, true, 0, 0, in.expired, in.instance,
	      before.writer_identity};
  jin.lineage_tag = in.lineage_tag;
  if (int r = join_once(h, jin, out, fx); r < 0) {
    return r;
  }
  const auto to = out.bound;
  if (to != from && saved) {
    h = std::move(saved->first);
    fx = std::move(saved->second);
    out = rejoin_out{};
    return -CLS_RGW_ERR_FSIO_PUBLISH_FIRST;	// nothing applied
  }
  o = h.find(in.caller);
  auto& fc = o->chunk_sets[from];
  --fc.writers;
  if (to == from) {
    /* no move:  the join it made is the one it had */
    fc.joined_seq = before.joined_seq;
  }
  if (in.readers && in.rcs != to) {
    o->chunk_sets[in.rcs].readers -= in.readers;
    o->chunk_sets[to].readers += in.readers;
  }
  drop_moved(*o);			// its gateway reads where it moved
  /* §3.4:  what empties is handled as fsio_leave handles it */
  std::vector<cls_rgw_fsio_id> drained;
  settle(h, drained, fx, in.caller);
  if (!drained.empty()) {
    out.drained = drained.front();
  }
  out.others = others_bound(h, in.caller, to);
  return 0;
}

} // anonymous namespace

/* §3.5, §4.2:  a versioned publish, the standalone call on the OLH once
 * the version is linked:  nothing is superseded, the previous version
 * keeps its tail;  the complete form finishes a dead publisher's */
int publish_versioned(cls_rgw_fsio_head& h, const replace_in& in,
		      replace_out& out, cls_rgw_fsio_effects& fx)
{
  if (!h.hdr) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  auto& hdr = *h.hdr;
  auto* sh = hdr.find(in.shadow);
  if (!sh || sh->state != state::PUBLISHING || !sh->publishing) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  const auto publisher = sh->publishing->publisher;
  if (const auto* ff = hdr.find_finalize(in.shadow); ff && !in.complete &&
      ff->to == in.shadow && h.bound(in.shadow).writers &&
      !FSIO_SKIP_CHECK(CARRIED_NOT_PUBLISHED)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  /* complete:  a dead publisher's, one this caller's expiry took over
   * (W6, 2026-12-27), or one handed off (8j) */
  if (in.complete ? (!presumed_dead(in.expired, publisher) &&
		     (publisher != in.caller ||
		      FSIO_SKIP_CHECK(COMPLETE_TAKES_OWN_TAKEOVER)) &&
		     !sh->uncompleted_publish) :
      publisher != in.caller) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  const auto sh_id = sh->id;
  hdr.created = false;               // the name is an S3 object (Z24, 8i)
  sh->state = state::PUBLISHED;
  sh->manifest_at = at::INSTANCE;
  sh->instance = sh->publishing->instance;
  sh->publishing.reset();
  drop_kept_reader(h, sh_id, &in.expired);	// C8 (b)
  sh->uncompleted_publish.reset();
  if (in.complete && !FSIO_SKIP_CHECK(V2_COMPLETE_REMOVES_DEAD_WRITERS)) {
    /* the writer opens of the dead:  the publisher's, whoever now holds
     * its publish (§4.2, V2);  a declared-dead incarnation whose writer
     * open it removes is fenced whole (P7, 2026-12-27) */
    for (auto& [inc, o] : h.opens) {
      bool removed = false;
      for (auto& [hd, ho] : o.handles) {
	auto c = ho.chunk_sets.find(sh_id);
	if (c != ho.chunk_sets.end() &&
	    presumed_dead(in.expired, {inc, hd})) {
	  removed |= c->second.writers > 0;
	  hold_writers(o, inc, in.caller.incarnation, c->second.writers);
	  c->second.writers = 0;
	}
      }
      if (removed && in.expired.declared.contains(inc) &&
	  !FSIO_SKIP_CHECK(COMPLETE_FENCES_WRITERS)) {
	fence_cleared(o, 0, true);
      }
    }
  } else if (auto* o = h.find(publisher)) {
    auto c = o->chunk_sets.find(sh_id);
    if (c != o->chunk_sets.end() && c->second.writers) {
      --c->second.writers;
    }
  }
  if (auto* ff = hdr.find_finalize(sh_id);
      ff && ff->to == sh_id && !FSIO_SKIP_CHECK(W3_PUBLISHING_TO_RETIRES_FROM)) {
    auto* f = hdr.find(ff->from);
    f->state = state::RETIRED;     // manifest_at stays SHADOW
    f->publishing.reset();
  }
  auto& ffs = hdr.fenced_finalizes;
  ffs.erase(std::remove_if(ffs.begin(), ffs.end(),
			   [&](const auto& ff) { return ff.to == sh_id; }),
	    ffs.end());
  if (!FSIO_SKIP_CHECK(CUR_SHADOW_PUBLISH)) {
    hdr.cur_shadow.reset();
  }
  out.keep_tail = true;
  std::vector<cls_rgw_fsio_id> drained;
  settle(h, drained, fx, in.caller);
  if (!drained.empty()) {
    out.drained = drained.front();
  }
  return 0;
}

namespace {

/* §6.3 step 1:  a rename's hold on the renamed object, naming the renamer:
 * no writer, no shadow, nothing finalizing;  readers and retired chunk
 * sets do not count (Z27).  A head with no S3 object has nothing to
 * rename.  The header it makes for the hold has no nonce:  no chunk set
 * is drawn while the hold refuses joins, and the release removes it */
int rename_hold(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& renamer)
{
  if (h.hdr) {
    if (h.hdr->rename_hold) {
      return *h.hdr->rename_hold == renamer ? 0 :	// a resend's
	-CLS_RGW_ERR_FSIO_BUSY;
    }
    const bool writing = !h.hdr->fenced_finalizes.empty() ||
      std::any_of(h.hdr->chunk_sets.begin(), h.hdr->chunk_sets.end(),
		  [&](const cls_rgw_fsio_chunk_set& e) {
		    return e.is_shadow() || h.bound(e.id).writers;
		  });
    if (writing && !FSIO_SKIP_CHECK(RENAME_HOLD_REFUSES_WRITERS)) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
  }
  if (h.tracking_only()) {
    return -ENOENT;
  }
  if (others_delegation(h, renamer.incarnation) &&
      !FSIO_SKIP_CHECK(REMOVE_DELEGATED)) {
    return -CLS_RGW_ERR_FSIO_DELEGATED;
  }
  /* V-1:  an OLH naming a delete marker:  the name has no current version
   * to rename */
  if (h.olh && h.olh_removed && !FSIO_SKIP_CHECK(V_RENAME_HOLD_NEEDS_A_VERSION)) {
    return -ENOENT;
  }
  if (!h.hdr) {
    h.hdr.emplace();
  }
  h.hdr->rename_hold = renamer;
  return 0;
}

} // anonymous namespace

int remove_check(const cls_rgw_fsio_head& h, uint64_t gateway)
{
  return others_delegation(h, gateway) && !FSIO_SKIP_CHECK(V_REMOVE_DELEGATED) ?
    -CLS_RGW_ERR_FSIO_DELEGATED : 0;
}

int rename_check(const cls_rgw_fsio_head& h,
		 const cls_rgw_fsio_handle& renamer)
{
  if (!(h.hdr && h.hdr->rename_hold == renamer) &&
      !FSIO_SKIP_CHECK(V_RENAME_CHECK_REQUIRES_HOLD)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  return 0;
}

int replace_head(cls_rgw_fsio_head& h, const replace_in& in, replace_out& out,
		 cls_rgw_fsio_effects& fx)
{
  const bool had = holds_opens(h, in.caller.incarnation);
  int r = replace_once(h, in, out, fx);
  /* a writer's last close here is its leave, then this publish, which gives
   * up its open:  its gateway's lock rows go now (end_locks()) */
  if (r == 0 && in.mode == replace_mode::PUBLISH && had &&
      !holds_opens(h, in.caller.incarnation) &&
      !FSIO_SKIP_CHECK(LOCKS_END_WITH_LAST_OPEN) &&
      !FSIO_SKIP_CHECK(LOCKS_END_WITH_PUBLISH)) {
    end_locks(h, in.caller.incarnation, fx);
  }
  return r;
}

namespace {

int replace_once(cls_rgw_fsio_head& h, const replace_in& in, replace_out& out,
		 cls_rgw_fsio_effects& fx)
{
  if (in.mode == replace_mode::RENAME_HOLD) {
    return rename_hold(h, in.caller);
  }
  /* locking design §6.3 (C3), versioned:  the attributes are on the version's
   * object, the delegations here, so the change is recorded here first, and no
   * delegation is granted until it ends (DECISIONS 2026-12-29).  It holds off
   * nothing else, another attribute change neither */
  if (in.mode == replace_mode::ATTR_CHANGE_BEGIN) {
    if (!h.exists) {
      return -ENOENT;
    }
    if (others_delegation(h, in.caller.incarnation) &&
	!FSIO_SKIP_CHECK(ATTR_CHANGE_DELEGATED)) {
      return -CLS_RGW_ERR_FSIO_DELEGATED;
    }
    if (!h.hdr) {
      h.hdr.emplace();
    }
    h.hdr->attr_changes.insert(in.caller);
    return 0;
  }
  if (in.mode == replace_mode::ATTR_CHANGE_END) {
    if (h.hdr) {
      h.hdr->attr_changes.erase(in.caller);
    }
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx, in.caller);
    if (!drained.empty()) {
      out.drained = drained.front();
    }
    return 0;
  }
  /* §6.3:  only the renamer's own release removes its hold;  a resend's,
   * or one after the expirer's, finds none and succeeds */
  if (in.mode == replace_mode::RELEASE_HOLD) {
    if (h.hdr && h.hdr->rename_hold == in.caller) {
      h.hdr->rename_hold.reset();
    }
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx, in.caller);
    if (!drained.empty()) {
      out.drained = drained.front();
    }
    return 0;
  }
  /* an NFS unlink is an S3 DELETE that also hides the name (below) */
  const bool removal = in.mode == replace_mode::DELETE ||
    in.mode == replace_mode::UNLINK;
  /* §3.6 (2026-12-04):  an NFS unlink of a name with no S3 object
   * removes only a name FSIO holds:  a creation under way, or a session
   * D6 carried past a removal */
  if (in.mode == replace_mode::UNLINK &&
      (!h.exists || (h.tracking_only() &&
		     (FSIO_SKIP_CHECK(UNLINK_REMOVES_HELD_NAME) ||
		      !(h.hdr && (h.hdr->created ||
				  live_session(h, *h.hdr))))))) {
    return -ENOENT;
  }
  /* inflight/fsio-rename.md P-7 (DECISIONS 2026-12-22):  a rename's
   * unlink requires its hold, still its own:  released, a writer may have
   * the name open */
  if (in.mode == replace_mode::UNLINK && in.renamer &&
      !(h.hdr && h.hdr->rename_hold == in.renamer) &&
      !FSIO_SKIP_CHECK(RENAME_UNLINK_REQUIRES_HOLD)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  if (removal && in.expected_id_tag != h.id_tag) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;   // §3.6, finding Z7
  }
  /* FSIO_LOCKING_DESIGN.md §6.3 (C9):  an NFS remove, or a rename over the
   * name, while another gateway's client has a delegation.  Not a rename's own
   * remove:  its hold was the check, and has let none be added since;  its copy
   * is made, so it must be able to finish */
  if (((in.mode == replace_mode::UNLINK && !in.renamer) ||
       (in.mode == replace_mode::SUPERSEDE && in.nfs)) &&
      others_delegation(h, in.caller.incarnation) &&
      !FSIO_SKIP_CHECK(REMOVE_DELEGATED)) {
    return -CLS_RGW_ERR_FSIO_DELEGATED;
  }
  /* FSIO_LOCKING_DESIGN.md §6.3:  an S3 PUT's head write passes locks and
   * delegations, and leaves them (2026-12-19) */
  if (in.mode == replace_mode::PUBLISH && in.versioned) {
    return publish_versioned(h, in, out, fx);
  }
  if (in.mode == replace_mode::PUBLISH) {
    if (!h.hdr) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
    auto& hdr = *h.hdr;
    auto* sh = hdr.find(in.shadow);
    if (!sh || sh->state != state::PUBLISHING || !sh->publishing ||
	sh->publishing->publisher != in.caller) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
    const auto sh_id = sh->id;
    /* its last writer has not closed (§3.7, 2026-12-29) */
    if (const auto* ff = hdr.find_finalize(sh_id); ff && ff->to == sh_id &&
	h.bound(sh_id).writers && !FSIO_SKIP_CHECK(CARRIED_NOT_PUBLISHED)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
    /* §3.5, C1:  the tags kept must be the tags the publisher evaluated;
     * a tag write since its read fails the publish, which reads again */
    auto keep = fsio_publish_tags(h.lineage_tag, h.tags, h.replaced,
				  sh->shadow ? sh->shadow->parent_lineage_tag :
				  std::nullopt);
    if (in.expected_tags && !FSIO_SKIP_CHECK(C1_PUBLISH_COMPARES_TAGS) &&
	!in.expected_tags->contents_equal(keep)) {
      return -ECANCELED;
    }
    h.tags = std::move(keep);
    /* §3.5, §4.6:  the published attributes, from the head's or the
     * replaced content's;  its tags C1's, as kept above */
    {
      auto v = attr_view(h);
      if (in.last_write) {
	v.sessions[sh_id].last_write = *in.last_write;	// the record's
      }
      h.attrs = attrs_publish(v, sh_id, in.owner, in.now, "").attrs;
      h.replaced = std::move(v.replaced);
    }
    hdr.created = false;               // the name is an S3 object (Z24)
    /* the previous published chunk set:  the head's content, which the
     * publish replaces (§3.5;  the null version when suspended, §2.5a) */
    auto* prev = head_chunk_set(hdr);
    fx.clones.push_back(
      cls_rgw_fsio_clone{in.r, 'G', record_of_head(h)});
    /* §3.6:  the record holding the head's tail waits on its sharers */
    const auto sharers = FSIO_SKIP_CHECK(SHARED_TAIL_AFTER_LAST_READER) ?
      boost::container::flat_set<cls_rgw_fsio_id>{} : tail_sharers(h);
    if (prev && prev->id != sh_id &&
	(h.bound(prev->id).readers || h.bound(prev->id).writers)) {
      prev->state = state::RETIRED;
      prev->manifest_at = at::CLONE;
      prev->clone = in.r;
      prev->after = sharers;
      prev->lineage_tag = h.lineage_tag;	// §4.1:  a deferred shadow's parent's
    } else if (!sharers.empty()) {
      cls_rgw_fsio_chunk_set t;
      t.id = hdr.draw();
      t.state = state::RETIRED;
      t.manifest_at = at::CLONE;
      t.clone = in.r;
      t.after = sharers;
      t.lineage_tag = h.lineage_tag;
      hdr.chunk_sets.push_back(t);
    } else {
      out.born_drained = true;
    }
    end_tail_sharing(hdr);
    h.lineage_tag.reset();		// the head recreated:  RGW's write sets it
    sh = hdr.find(sh_id);
    sh->state = state::PUBLISHED;
    sh->manifest_at = at::HEAD;
    sh->publishing.reset();
    sh->uncompleted_publish.reset();
    drop_kept_reader(h, sh_id, &in.expired);	// C8 (b)
    if (auto* o = h.find(in.caller)) {
      auto c = o->chunk_sets.find(sh_id);
      if (c != o->chunk_sets.end() && c->second.writers) {
	--c->second.writers;
      }
    }
    if (auto* ff = hdr.find_finalize(sh_id);
	ff && ff->to == sh_id && !FSIO_SKIP_CHECK(W3_PUBLISHING_TO_RETIRES_FROM)) {
      auto* f = hdr.find(ff->from);
      f->state = state::RETIRED;     // manifest_at stays SHADOW
      f->publishing.reset();
    }
    auto& ffs = hdr.fenced_finalizes;
    ffs.erase(std::remove_if(ffs.begin(), ffs.end(),
			     [&](const auto& ff) { return ff.to == sh_id; }),
	      ffs.end());
    /* the current shadow published, or a deferred one superseding the
     * current generation:  either way a new generation, no shadow yet */
    if (!FSIO_SKIP_CHECK(CUR_SHADOW_PUBLISH)) {
      hdr.cur_shadow.reset();
    }
    out.keep_tail = true;
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx, in.caller);
    if (!drained.empty()) {
      out.drained = drained.front();
    }
    return 0;
  }

  /* REMOVE_NULL (§2.5a):  the null version removed from the head object;
   * its readers are the HEAD entry's, so the header's mechanism retires
   * it, and no open count is involved */
  if (in.mode == replace_mode::REMOVE_NULL) {
    out.keep_tail = false;
    if (!h.hdr || FSIO_SKIP_CHECK(NULL_REMOVAL_RETIRES)) {
      return 0;
    }
    auto& hdr = *h.hdr;
    if (auto* p = head_chunk_set(hdr)) {
      auto b = h.bound(p->id);
      if (b.readers || b.writers) {
	fx.clones.push_back(
	  cls_rgw_fsio_clone{in.r, 'G', record_of_head(h)});
	p->state = state::RETIRED;
	p->manifest_at = at::CLONE;
	p->clone = in.r;
	p->lineage_tag = h.lineage_tag;
	out.keep_tail = true;
      }
    }
    if (is_null(hdr.cur_instance)) {
      hdr.cur_shadow.reset();        // the current version gone
    }
    h.lineage_tag.reset();
    return 0;
  }

  /* SUPERSEDE, DELETE, UNLINK:  the head object's content replaced;  its tags
   * go with it (the recreated head keeps the OLH attributes only), its
   * lineage tag too, the content's (§3.5;  a retired entry records it
   * below, before the head is recreated);  an S3 PUT makes a created
   * name an S3 object (Z24) */
  /* §3.6, §3.5:  before the content goes, the records of the write
   * sessions whose parent it is keep its attributes (parent_attrs);  a
   * removal also clears the head's (versioned:  stage 3) */
  if (!h.olh) {
    auto v = attr_view(h);
    attrs_replace(v, removal);
    h.replaced = std::move(v.replaced);
    if (removal) {
      h.attrs = std::move(v.head);
    }
  }
  const auto lineage = std::exchange(h.lineage_tag, std::nullopt);
  h.tags.clear();
  if (h.hdr && (in.mode == replace_mode::SUPERSEDE ||
		in.mode == replace_mode::UNLINK)) {
    h.hdr->created = false;	// an unlink:  the creation's name gone too
  }
  if (!h.hdr) {
    out.keep_tail = false;
    return 0;
  }
  auto& hdr = *h.hdr;
  auto* p = head_chunk_set(hdr);
  bool kept = false;
  const bool keeps = in.mode == replace_mode::SUPERSEDE && in.keep_tail;
  /* §3.6:  a replacement that does not keep the tail ends the sharing;
   * the record holding the tail waits on the sharers */
  const auto sharers = keeps || FSIO_SKIP_CHECK(SHARED_TAIL_AFTER_LAST_READER) ?
    boost::container::flat_set<cls_rgw_fsio_id>{} : tail_sharers(h);
  if (p && (h.bound(p->id).readers || h.bound(p->id).writers)) {
    /* §3.6, Y2:  an append or a copy onto itself reuses the tail;  the
     * record names none, so the drain collects the clone only */
    auto rec = record_of_head(h);
    if (keeps && !FSIO_SKIP_CHECK(A26_KEEP_TAIL_RECORDS_NO_MANIFEST)) {
      rec.manifest.clear();
    }
    fx.clones.push_back(cls_rgw_fsio_clone{in.r, 'G', rec});
    p->state = state::RETIRED;
    p->manifest_at = at::CLONE;
    p->clone = in.r;
    p->shares_tail = keeps;
    p->after = sharers;
    p->lineage_tag = lineage;	// §4.1:  a deferred shadow's parent's
    kept = true;
  } else if (!sharers.empty()) {
    fx.clones.push_back(cls_rgw_fsio_clone{in.r, 'G', record_of_head(h)});
    cls_rgw_fsio_chunk_set t;
    t.id = hdr.draw();
    t.state = state::RETIRED;
    t.manifest_at = at::CLONE;
    t.clone = in.r;
    t.after = sharers;
    t.lineage_tag = lineage;
    hdr.chunk_sets.push_back(t);
    kept = true;
  }
  if (!keeps) {
    end_tail_sharing(hdr);
  }
  /* a new generation;  a session with data written carries into it, NFS's
   * one mutable view, and publishes over this write (D6, §3.6) */
  if (!FSIO_SKIP_CHECK(CUR_SHADOW_SUPERSEDE) && !live_session(h, hdr)) {
    hdr.cur_shadow.reset();
  }
  /* D6 amended:  an NFS unlink is the client's own removal, gone for new
   * opens and lookups (rule 11) as after rm;  a session with data written
   * goes on, deferred, and publishes at its close, last writer wins */
  if (in.mode == replace_mode::UNLINK && !FSIO_SKIP_CHECK(UNLINK_HIDES_NAME)) {
    hdr.cur_shadow.reset();
  }
  /* §3.6 (2026-12-04):  every earlier generation of the file the unlink
   * removed:  a writer bound to one builds the unlinked file's session,
   * deferred, never joinable, whatever makes the name again */
  if (in.mode == replace_mode::UNLINK &&
      !FSIO_SKIP_CHECK(UNLINK_MARKS_GENERATIONS)) {
    for (auto& e : hdr.chunk_sets) {
      if (!e.is_shadow() && e.state == state::RETIRED) {
	e.unlinked = true;
      }
    }
  }
  out.keep_tail = kept;
  if (removal && !h.holds_opens() && hdr.empty()) {
    h.hdr.reset();
  }
  return 0;
}

} // anonymous namespace

int take_uncompleted(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		     const cls_rgw_fsio_id& cs, const publish_intent* intent)
{
  if (!h.hdr) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  auto* e = h.hdr->find(cs);
  /* a writer bound since the hand-off:  its close publishes */
  if (!e || e->state != state::READY || !e->uncompleted_publish ||
      h.bound(cs).writers) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  e->state = state::PUBLISHING;
  e->publishing.emplace();
  e->publishing->publisher = caller;
  e->publishing->identity = *e->uncompleted_publish;
  if (intent) {
    e->publishing->instance = intent->instance;
    e->publishing->displaced = intent->displaced;
    e->publishing->token = intent->token;
    e->publishing->olh_epoch = intent->now_epoch;
  }
  return 0;
}

namespace {

/* a publishing shadow's recorded publisher alone acts on its publish:  a
 * release, a retarget (§3, W20) */
/* every publisher call's one answer for a publish no longer the caller's
 * (taken over, completed, released or finalized):  CONFLICT (2026-12-27) */
int check_publisher(cls_rgw_fsio_chunk_set* e,
		    const cls_rgw_fsio_handle& caller)
{
  if (!e || e->state != state::PUBLISHING) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  if ((!e->publishing || e->publishing->publisher != caller) &&
      !FSIO_SKIP_CHECK(W20_RELEASE_CHECKS_PUBLISHER)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  return 0;
}

} // anonymous namespace

int publish_release(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		    const cls_rgw_fsio_id& cs)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (!h.hdr) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  auto* e = h.hdr->find(cs);
  /* §2.2, A3:  idempotent by its effect:  a repeat finding the shadow
   * ready, no publish recorded, changes nothing and succeeds */
  if (e && e->state == state::READY && !e->publishing) {
    return 0;
  }
  if (int r = check_publisher(e, caller); r < 0) {
    return r;
  }
  e->state = state::READY;
  e->publishing.reset();
  return 0;
}

int retarget(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     const cls_rgw_fsio_id& cs, const std::string& displaced)
{
  if (fenced(h, caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  if (!h.hdr) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  auto* e = h.hdr->find(cs);
  if (int r = check_publisher(e, caller); r < 0) {
    return r;
  }
  e->publishing->displaced = displaced;
  return 0;
}

int forget(cls_rgw_fsio_head& h, const cls_rgw_fsio_id& cs,
	   cls_rgw_fsio_effects& fx, std::optional<cls_rgw_fsio_id>* out)
{
  if (!h.hdr) {
    return 0;
  }
  auto& v = h.hdr->chunk_sets;
  v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& e) {
	    return e.id == cs && e.drained;
	  }),
	  v.end());
  std::vector<cls_rgw_fsio_id> drained;
  settle(h, drained, fx);
  if (!out) {
    return 0;
  }
  if (FSIO_SKIP_CHECK(FORGET_REPORTS_DRAIN_BY_STATE)) {
    if (!drained.empty()) {
      *out = drained.front();
    }
    return 0;
  }
  /* §3.4:  the drained chunk set that waited on this one, whichever
   * application drained it, so a resend returns what the first did */
  if (h.hdr) {
    for (const auto& e : h.hdr->chunk_sets) {
      if (e.drained &&
	  std::find(e.after.begin(), e.after.end(), cs) != e.after.end()) {
	*out = e.id;
	break;
      }
    }
  }
  return 0;
}

int fenced_finalize(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& finalizer,
		    const cls_rgw_fsio_id& from, const expired_t& expired,
		    cls_rgw_fsio_id& to, const publish_intent* intent,
		    const std::string& aborted, bool* carried)
{
  if (!h.hdr) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;   // no entry (§3.7 step 1)
  }
  auto& hdr = *h.hdr;
  if (auto* ff = hdr.find_finalize(from)) {
    if (carried) {
      *carried = h.bound(ff->to).writers;
    }
    if (FSIO_SKIP_CHECK(W3_RESUMED_FINALIZE_TAKES_OVER) || FSIO_SKIP_CHECK(W3_FINALIZE_CREATES_TO_PUBLISHING)) {
      to = ff->to;            // resumed without taking over
      return 0;
    }
    auto* t = hdr.find(ff->to);
    /* §3.7:  an intent equal to `to`'s recorded claim is a resend of the
     * call that recorded it */
    if (intent && t->publishing->instance == intent->instance &&
	t->publishing->token == intent->token &&
	!FSIO_SKIP_CHECK(FINALIZE_RESEND_RETURNS_TO)) {
      to = ff->to;
      return 0;
    }
    const auto prev = t->publishing->publisher;
    if (prev != finalizer && !presumed_dead(expired, prev)) {
      return -CLS_RGW_ERR_FSIO_BUSY;    // a live finalizer
    }
    /* versioned, resumed under a fresh claim:  the caller aborted `to`'s
     * recorded one (§3.7 step 4) */
    if (intent && t->publishing->instance.empty() && h.bound(ff->to).writers) {
      /* a live writer carried over:  its close publishes, under its own claim,
       * and the caller gives this one back (`carried`) */
    } else if (intent && !FSIO_SKIP_CHECK(RESUME_REPLACES_CLAIM)) {
      /* none recorded:  the writers carried over have gone since, their wait
       * timed out, and the finalizer publishes */
      if (!t->publishing->instance.empty() &&
	  aborted != t->publishing->instance) {
	return -CLS_RGW_ERR_FSIO_CONFLICT;
      }
      t->publishing->instance = intent->instance;
      t->publishing->displaced = intent->displaced;
      t->publishing->token = intent->token;
      t->publishing->olh_epoch = intent->now_epoch;
    }
    t->publishing->publisher = finalizer;    // taken over (§3.7)
    hdr.find(ff->from)->publishing->publisher = finalizer;
    to = ff->to;
    return 0;
  }
  /* §3.7 step 1:  every condition that justifies a finalize, checked in
   * this op, since the expirer decided from an earlier read (W5) */
  auto* f = hdr.find(from);
  if (!f) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  if (f->state == state::READY) {
    if (h.bound(from).writers == 0) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  } else if (f->state == state::PUBLISHING) {
    if (!f->publishing ||
	(!presumed_dead(expired, f->publishing->publisher) &&
	 f->publishing->publisher != finalizer)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
    /* versioned, a publish that claimed an instance:  its claim aborted
     * first (§3.7, V1);  a created name's header names no version */
    if (!f->publishing->instance.empty() &&
	aborted != f->publishing->instance &&
	!FSIO_SKIP_CHECK(V1_FINALIZE_REQUIRES_ABORTED_CLAIM)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  } else if (!FSIO_SKIP_CHECK(W5_FINALIZE_RECHECKS_STATE)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;   // constructing (§3.8), published, retired
  }
  /* a dead writer's outstanding writes are to be shut out, whoever else writes
   * the session (2026-12-29):  the live ones are carried over to `to` */
  std::vector<cls_rgw_fsio_handle> live;
  bool dead_writer = false;
  for (const auto& [inc, o] : h.opens) {
    for (const auto& [hd, ho] : o.handles) {
      auto c = ho.chunk_sets.find(from);
      if (c == ho.chunk_sets.end() || !c->second.writers) {
	continue;
      }
      if (presumed_dead(expired, {inc, hd})) {
	dead_writer = true;
      } else {
	live.push_back({inc, hd});
      }
    }
  }
  if (!live.empty() && (!dead_writer || f->state != state::READY)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  if (carried) {
    *carried = !live.empty();
  }
  auto is_live = [&live](uint64_t inc, uint64_t hd) {
    return std::find(live.begin(), live.end(), cls_rgw_fsio_handle{inc, hd}) !=
      live.end();
  };
  /* §3.5, Z14:  the publishing identity, the dead writer's that joined
   * last, chosen here, in the op that removes the records it is chosen
   * from, and kept in the publishing records for any finalizer */
  std::string identity = f->publishing ? f->publishing->identity : "";
  uint64_t last = 0;
  for (const auto& [inc, o] : h.opens) {
    for (const auto& [hd, ho] : o.handles) {
      auto c = ho.chunk_sets.find(from);
      if (c != ho.chunk_sets.end() && c->second.writers &&
	  c->second.joined_seq >= last) {
	last = c->second.joined_seq;
	identity = c->second.writer_identity;
      }
    }
  }
  boost::container::flat_map<uint64_t, uint64_t> cleared;
  for (auto& [inc, o] : h.opens) {
    for (auto& [hd, ho] : o.handles) {
      if (is_live(inc, hd) && !FSIO_SKIP_CHECK(FINALIZE_CARRIES_WRITERS)) {
	if (ho.kept_reader == from) {
	  drop_kept_reader(ho);
	}
	continue;			// moved below
      }
      auto c = ho.chunk_sets.find(from);
      if (c != ho.chunk_sets.end()) {
	if (c->second.writers) {
	  drop_moved(ho);		// §4.1:  with its writer open
	}
	/* every one presumed dead, checked above */
	hold_writers(o, inc, finalizer.incarnation, c->second.writers);
	if (c->second.writers && inc != finalizer.incarnation) {
	  auto& l = cleared[inc];
	  l = std::max(l, hd);
	}
	c->second.writers = 0;
      }
      if (ho.kept_reader == from &&
	  !FSIO_SKIP_CHECK(PUBLISH_DROPS_KEPT_READERS)) {
	drop_kept_reader(ho);			// C8 (b):  its session ends here
      }
    }
  }
  for (const auto& [inc, last] : cleared) {
    fence_cleared(h.opens.at(inc), last, expired.declared.contains(inc));
  }
  /* a declared-dead incarnation is fenced whole, its writer open or only
   * its kept reader count taken (C8 (b)) */
  for (const auto inc : expired.declared) {
    if (auto o = h.opens.find(inc);
	o != h.opens.end() && inc != finalizer.incarnation) {
      fence_cleared(o->second, 0, true);
    }
  }
  {
    /* what the move's count held drains:  marked, for the pass's
     * fsio_expire to send */
    std::vector<cls_rgw_fsio_id> drained;
    cls_rgw_fsio_effects none;
    settle(h, drained, none, finalizer);
  }
  /* the settle may have removed entries before `from`:  find it again */
  f = hdr.find(from);
  const auto f_extent = f->shadow ? f->shadow->extent :
    std::vector<cls_rgw_fsio_run>{};
  cls_rgw_fsio_chunk_set t;
  t.id = hdr.draw();
  t.state = state::PUBLISHING;
  t.manifest_at = at::SHADOW;
  t.shadow.emplace();
  t.shadow->extent = f_extent;
  /* §3.7:  `to` continues the session of `from`:  its parent lineage
   * tag and flags (C7);  its record the gateway's copy;  while the
   * finalize record links them, attr_view() combines what `from` gains
   * after */
  if (f->shadow) {
    t.shadow->parent_lineage_tag = f->shadow->parent_lineage_tag;
    t.shadow->data_written = f->shadow->data_written;
    t.shadow->unpriv_written = f->shadow->unpriv_written;
  }
  if (FSIO_SKIP_CHECK(W3_FINALIZE_CREATES_TO_PUBLISHING)) {
    t.state = state::CONSTRUCTING;
  } else {
    t.publishing.emplace();
    t.publishing->publisher = finalizer;
    t.publishing->identity = identity;
    if (intent && live.empty()) {
      /* versioned:  the claim, created first (§3.7 step 1) */
      t.publishing->instance = intent->instance;
      t.publishing->displaced = intent->displaced;
      t.publishing->token = intent->token;
      t.publishing->olh_epoch = intent->now_epoch;
    }
  }
  to = t.id;
  hdr.chunk_sets.push_back(t);
  hdr.fenced_finalizes.push_back(cls_rgw_fsio_fenced_finalize{from, to});
  f = hdr.find(from);
  f->state = state::PUBLISHING;
  f->publishing.emplace();
  f->publishing->publisher = finalizer;
  f->publishing->identity = identity;
  /* the session goes on in `to`, for its live writers.  Readers stay on `from`,
   * retired once `to` is ready or published, until they leave or follow;  one
   * kept at a writer's close (C8 (b)) is dropped, as at a publish */
  for (const auto& w : live) {
    auto* ho = h.find(w);
    if (!ho || !ho->chunk_sets.contains(from)) {
      continue;				// FINALIZE_CARRIES_WRITERS skipped
    }
    auto& f_open = ho->chunk_sets[from];
    auto t_open = f_open;
    t_open.readers = 0;
    f_open.writers = 0;
    /* its gateway reads `from` until it learns of the move, by the fence:  as a
     * moved writer's does (S1 (a)), to its fsio_rebind there */
    if (!ho->moved_from && !FSIO_SKIP_CHECK(CARRIED_HOLDS_OLD)) {
      ++f_open.readers;
      ho->moved_from = from;
    }
    if (!f_open.readers) {
      ho->chunk_sets.erase(from);
    }
    ho->chunk_sets[to] = t_open;
  }
  return 0;
}

namespace {

/* a finalize's record, if `finalizer` is the one that runs it */
cls_rgw_fsio_fenced_finalize* running(cls_rgw_fsio_head& h,
				      const cls_rgw_fsio_handle& finalizer,
				      const cls_rgw_fsio_id& to)
{
  if (!h.hdr) {
    return nullptr;
  }
  auto* ff = h.hdr->find_finalize(to);
  const auto* t = h.hdr->find(to);
  return ff && ff->to == to && t && t->publishing &&
    t->publishing->publisher == finalizer ? ff : nullptr;
}

} // anonymous namespace

int finalize_done(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& finalizer,
		  const cls_rgw_fsio_id& to, bool& publish,
		  std::optional<cls_rgw_fsio_id>& drained,
		  cls_rgw_fsio_effects& fx)
{
  publish = false;
  auto* ff = running(h, finalizer, to);
  if (!ff) {
    /* done already, a resend, or another's now */
    const auto* t = h.hdr ? h.hdr->find(to) : nullptr;
    return t && t->state == state::READY ? 0 : -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  if (!h.bound(to).writers) {
    publish = true;			// each has closed, the wait timed out
    return 0;
  }
  attr_apply(h, attr_view(h));		// what `from` gained since, `to`'s
  auto& hdr = *h.hdr;
  auto* f = hdr.find(ff->from);
  f->state = state::RETIRED;
  f->publishing.reset();
  auto* t = hdr.find(to);
  t->state = state::READY;
  t->publishing.reset();
  if (hdr.cur_shadow == ff->from) {
    hdr.cur_shadow = to;
  }
  std::erase_if(hdr.fenced_finalizes, [&to](const auto& e) {
    return e.to == to;
  });
  std::vector<cls_rgw_fsio_id> d;
  settle(h, d, fx, finalizer);
  if (!d.empty()) {
    drained = d.front();
  }
  return 0;
}

int finalize_timed_out(cls_rgw_fsio_head& h,
		       const cls_rgw_fsio_handle& finalizer,
		       const cls_rgw_fsio_id& to)
{
  auto* ff = running(h, finalizer, to);
  if (!ff) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  ff->timed_out = true;
  return 0;
}

/* stage 3 (DECISIONS 2026-12-06):  a displacement tag the caller found
 * dead:  its token no live publish's */
bool stale(const std::optional<std::string>& tag,
	   const std::optional<std::string>& stale_tag)
{
  return tag && stale_tag && *tag == *stale_tag &&
    !FSIO_SKIP_CHECK(V_STALE_TAG_CLEARED);
}

int setattrs_check(const cls_rgw_fsio_head& h,
		   const std::optional<std::string>& stale_tag)
{
  /* step 4:  no head */
  if (!h.exists) {
    return -ENOENT;
  }
  /* versioned:  a real version current, or a delete marker, is the
   * instance form's or the OLH form's (stage 3) */
  if (h.olh && !h.olh_names_null()) {
    return -EINVAL;
  }
  return 0;
}

int s3_setattrs(cls_rgw_fsio_head& h,
		const std::map<std::string, ceph::buffer::list>& xattrs,
		const s3_setattrs_in& in, s3_setattrs_out& out)
{
  namespace uf = rgw::unix_fields;
  if (int r = setattrs_check(h, in.stale_tag); r < 0) {
    return r;
  }
  if (stale(h.displaced_by, in.stale_tag)) {
    h.displaced_by.reset();		// a dead publish's:  removed
  }
  /* step 5, a routed writer (A.1):  a tracking-only head is an object S3
   * deleted, or one not yet published;  nothing is written */
  if (h.tracking_only()) {
    out.tracking_only = true;
    return 0;
  }
  if (in.id_tag.empty()) {
    return -EINVAL;
  }
  /* FSIO's records, the unix fields and the ID tag are not an S3
   * writer's;  under the prefix-replace the S3 Files POSIX metadata is
   * not Swift POST's either (A.8) */
  auto posix_key = [](std::string_view n) {
    return n == uf::FILE_OWNER || n == uf::FILE_GROUP ||
      n == uf::FILE_PERMISSIONS;
  };
  auto reserved = [&](std::string_view n) {
    return n.starts_with("user.rgw.fsio.") || n.starts_with(uf::ATTR_PREFIX) ||
      n == uf::ATTR_UNIX1 || n == "user.rgw.idtag" ||
      (in.prefix_replace && posix_key(n));
  };
  for (const auto& [n, v] : in.set) {
    if (reserved(n) || in.remove.count(n)) {
      return -EINVAL;
    }
  }
  for (const auto& n : in.remove) {
    if (reserved(n)) {
      return -EINVAL;
    }
  }
  /* the guard set (A.2):  an input changed since the op read it */
  for (const auto& [n, v] : in.expected) {
    auto i = xattrs.find(n);
    const auto& cur = i == xattrs.end() ? ceph::buffer::list{} : i->second;
    if (!cur.contents_equal(v)) {
      return -ECANCELED;
    }
  }
  out.set = in.set;
  out.remove.clear();
  for (const auto& n : in.remove) {
    if (xattrs.count(n)) {
      out.remove.insert(n);
    }
  }
  /* Swift POST's prefix-replace (A.2):  every other user-metadata name
   * goes */
  if (in.prefix_replace) {
    for (const auto& [n, v] : xattrs) {
      if (n.starts_with(uf::META_PREFIX) && !posix_key(n) &&
	  !in.set.count(n)) {
	out.remove.insert(n);
      }
    }
  }
  /* A.8:  a locked version's user metadata stays, as for an NFS change;
   * a value equal to the stored one is no change.  Of the routed
   * writers only Swift POST writes user metadata */
  if (in.locked) {
    for (const auto& [n, v] : out.set) {
      const auto i = xattrs.find(n);
      if (n.starts_with(uf::META_PREFIX) &&
	  (i == xattrs.end() || !i->second.contents_equal(v))) {
	return -EACCES;
      }
    }
    for (const auto& n : out.remove) {
      if (n.starts_with(uf::META_PREFIX)) {
	return -EACCES;
      }
    }
  }
  /* step 6:  a new ID tag, the index prepare's */
  h.id_tag = in.id_tag;
  return 0;
}

namespace {

/* §4.6, A.4:  the first-setattr wtime, in the third of the last-write
 * states only (neither wtime nor mtime_set):  the head's RADOS mtime;
 * and converting an object that predates the fields:  mtime_set
 * UNIX1's ctime, at least wtime, so its displayed mtime stays */
void first_fields(cls_rgw_fsio_attrs& a, const setattrs_in& in)
{
  if (!a.wtime && !a.mtime_set) {
    a.wtime = in.head_mtime;
  }
  if (in.unix1_ctime) {
    a.mtime_set = std::max(*in.unix1_ctime,
			   a.wtime.value_or(ceph::real_time{}));
  }
}

/* §3.9 step 6, an rgw_file change to the fields, on a head or an
 * instance head:  RFC 8276's flags first, every name or none (§7), a
 * removal of a name the object lacks ENODATA;  then the change as the
 * attribute core applies it */
int apply_change(attr_state& v, const setattrs_in& in)
{
  auto& a = v.head;
  /* A.8:  a locked version's user metadata and identity stay;  a value
   * equal to the stored one is no change.  Stricter than S3:  a lapsed
   * retention or a hold that is off locks too */
  if (in.locked) {
    const auto& id = a.identity;
    const auto& c = in.change;
    auto moves = [&](const std::optional<uint32_t>& to, uint8_t f,
		     uint32_t was) {
      return to && (!id.has(f) || *to != was);
    };
    bool changes = moves(c.uid, cls_rgw_fsio_identity::UID, id.uid) ||
      moves(c.gid, cls_rgw_fsio_identity::GID, id.gid) ||
      (c.mode && (!id.has(cls_rgw_fsio_identity::MODE) ||
		  (*c.mode & 07777) != (id.mode & 07777)));
    for (const auto& [name, val] : c.user_meta) {
      const auto i = a.user_meta.find(name);
      changes |= val ? (i == a.user_meta.end() || i->second != *val)
		     : i != a.user_meta.end();
    }
    if (changes) {
      return -EPERM;
    }
  }
  for (const auto& [name, val] : in.change.user_meta) {
    const bool has = a.user_meta.count(name);
    if (!val && !has) {
      return -ENODATA;
    }
    if (val && has && (in.xattr_flags & setattrs_in::XATTR_CREATE)) {
      return -EEXIST;
    }
    if (val && !has && (in.xattr_flags & setattrs_in::XATTR_REPLACE)) {
      return -ENODATA;
    }
  }
  first_fields(a, in);
  /* §4.6:  a mode without a type keeps the stored one */
  auto c = in.change;
  if (c.mode && !(*c.mode & S_IFMT) &&
      a.identity.has(cls_rgw_fsio_identity::MODE)) {
    *c.mode |= a.identity.mode & S_IFMT;
  }
  attrs_setattrs(v, c, in.creation, in.now);
  return 0;
}

} // anonymous namespace

int setattrs(cls_rgw_fsio_head& h, const setattrs_in& in)
{
  if (in.caller && fenced(h, *in.caller)) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  /* step 1:  a rename holds the name (§6.3);  NFS's change only, an S3
   * one waiting for no NFS state (invariant 14, inflight/fsio-rename.md
   * P-5) */
  if (h.hdr && h.hdr->rename_hold) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  if (int r = setattrs_check(h, in.stale_tag); r < 0) {
    return r;
  }
  /* FSIO_LOCKING_DESIGN.md §6.3 (C3):  NFS's change only, as this call is.
   * The conditional setid clear is a write session's, which no other gateway's
   * delegation stands beside */
  if (!in.clear_setid && others_delegation(h, in.gateway) &&
      !FSIO_SKIP_CHECK(SETATTRS_DELEGATED)) {
    return -CLS_RGW_ERR_FSIO_DELEGATED;
  }
  /* the recovery core 2.4 (DECISIONS 2026-12-20):  an NFS attribute change
   * waits while the current shadow is constructing:  else the head's time
   * moves past its record's before it is ready, and the change value goes
   * back.  Never an S3 one, which NFS's rules do not reach */
  if (h.hdr && h.hdr->cur_shadow) {
    if (const auto* e = h.hdr->find(*h.hdr->cur_shadow);
	e && e->state == state::CONSTRUCTING) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
  }
  /* step 1, stage 3:  a versioned publish displacing the null version,
   * this head, from its step 3a to its link (§4.2):  NFS waits;  an S3
   * change lands on the displaced version, as one racing a PUT does
   * (invariant 9;  DECISIONS 2026-12-22) */
  if (h.displaced_by && !FSIO_SKIP_CHECK(V_NULL_DISPLACED_BUSY) &&
      !stale(h.displaced_by, in.stale_tag)) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  if (stale(h.displaced_by, in.stale_tag)) {
    h.displaced_by.reset();		// a dead publish's:  removed
  }
  /* step 2:  the guard;  the handle saw a tracking-only head exactly when
   * its tag is none, so no index op was prepared for one */
  if (in.expected_id_tag != h.id_tag) {
    return -ECANCELED;
  }
  if (h.id_tag.empty() != in.id_tag.empty()) {
    return -EINVAL;
  }
  auto v = attr_view(h);
  /* §4.6, A.8:  the conditional clear:  against the stored mode, nothing
   * else changed;  the session's flag set either way, the fields only
   * when it clears a bit */
  if (in.clear_setid) {
    if (!h.hdr || !h.hdr->find(*in.clear_setid) ||
	!h.hdr->find(*in.clear_setid)->is_shadow()) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
    /* §3.7:  a session a fenced finalize continued is `to`'s */
    auto cs = *in.clear_setid;
    for (const auto& ff : h.hdr->fenced_finalizes) {
      if (ff.from == cs && v.sessions.count(ff.to)) {
	cs = ff.to;
      }
    }
    if (attrs_clear_setid(v, cs)) {
      first_fields(v.head, in);
    }
    attr_apply(h, v);
    if (!h.id_tag.empty()) {
      h.id_tag = in.id_tag;
    }
    return 0;
  }
  if (int r = apply_change(v, in); r < 0) {
    return r;
  }
  attr_apply(h, v);
  /* step 6:  a new ID tag, the index prepare's;  step 5:  none on a
   * tracking-only head */
  if (!h.id_tag.empty()) {
    h.id_tag = in.id_tag;
  }
  return 0;
}

int setattrs_instance(cls_rgw_fsio_instance_head& ih, const setattrs_in& in)
{
  /* step 4:  no head, a removed version's tracking-only one, or a
   * publish's placeholder (§4.2 step 1):  never created or revealed */
  if (!ih.exists || ih.id_tag.empty()) {
    return -ENOENT;
  }
  /* step 1:  a versioned publish is displacing this version, from its
   * step 3a to its link (§4.2) */
  if (ih.displaced_by) {
    if (!stale(ih.displaced_by, in.stale_tag)) {
      return -CLS_RGW_ERR_FSIO_BUSY;
    }
    ih.displaced_by.reset();		// a dead publish's:  removed
  }
  /* step 2:  the guard, the instance's ID tag as the handle read it */
  if (in.expected_id_tag != ih.id_tag) {
    return -ECANCELED;
  }
  if (in.id_tag.empty()) {
    return -EINVAL;
  }
  /* the conditional setid clear is a session's, and a versioned
   * session's flags are on the OLH head */
  if (in.clear_setid) {
    return -EINVAL;
  }
  attr_state v;
  v.head = ih.attrs;
  v.object = true;
  if (int r = apply_change(v, in); r < 0) {
    return r;
  }
  ih.attrs = v.head;
  /* step 6:  a new ID tag, the index prepare's */
  ih.id_tag = in.id_tag;
  return 0;
}

namespace {

int setattrs_olh_once(cls_rgw_fsio_head& h, const setattrs_olh_in& in,
		      setattrs_olh_out& out);

} // anonymous namespace

int setattrs_olh(cls_rgw_fsio_head& h, const setattrs_olh_in& in,
		 setattrs_olh_out& out)
{
  const int r = setattrs_olh_once(h, in, out);
  /* the instance written:  the change ends here, where this call is made (C3) */
  if (r == 0 && in.changer && h.hdr) {
    h.hdr->attr_changes.erase(*in.changer);
    if (h.hdr->empty() && !h.holds_opens()) {
      h.hdr.reset();
    }
  }
  return r;
}

namespace {

int setattrs_olh_once(cls_rgw_fsio_head& h, const setattrs_olh_in& in,
		      setattrs_olh_out& out)
{
  if (!h.exists) {
    return -ENOENT;
  }
  /* not an OLH head, or one naming the null version, whose change is the
   * head form's (§2.5a) */
  if (!h.olh || h.olh_names_null()) {
    return -EINVAL;
  }
  /* step 5a rule 2:  from a publish's step 3a to its step 6 -- its
   * publishing fields recording the version it displaces -- the change
   * would land between the publish's read of `changes` and their removal */
  if (h.hdr && !FSIO_SKIP_CHECK(V_BUSY_WHILE_DISPLACING)) {
    for (const auto& e : h.hdr->chunk_sets) {
      if (e.state == state::PUBLISHING && e.publishing &&
	  e.publishing->displaced) {
	return -CLS_RGW_ERR_FSIO_BUSY;
      }
    }
  }
  /* step 5a:  a delete marker current, no version to write the change to
   * (A.1);  the gateway names no instance, and the key is the OLH op's
   * own mtime */
  if (in.instance.empty()) {
    if (!h.olh_removed) {
      return -EINVAL;			// a version is current:  the instance form's
    }
    /* the one write of such a change:  the delegations are looked at in it */
    if (others_delegation(h, in.gateway) &&
	!FSIO_SKIP_CHECK(ATTR_CHANGE_DELEGATED)) {
      return -CLS_RGW_ERR_FSIO_DELEGATED;
    }
    const auto v = attr_view(h);
    std::set<std::string> keys;
    for (const auto& [cs, sa] : v.sessions) {
      if (sa.parent_lineage_tag) {
	keys.insert(*sa.parent_lineage_tag);
      }
    }
    keys.insert(v.bound.begin(), v.bound.end());
    /* rule 1:  into each live write session's record, `no_target` set,
     * no ID tag, no index ops;  rule 3:  gone with the session
     * (attrs_prune()) */
    for (const auto& key : keys) {
      if (FSIO_SKIP_CHECK(V_NO_TARGET_TO_SESSIONS)) {
	break;
      }
      attrs_olh_change(h.replaced[key], in.change, in.creation, {},
		       in.instance_mtime, true);
      out.found = true;
    }
    /* rule 1:  a reader bound and no write session:  success, applied
     * nowhere;  otherwise ENOENT (ESTALE by handle) */
    if (out.found || h.holds_opens()) {
      return 0;
    }
    return -ENOENT;
  }
  /* A.1:  the OLH names another version than the one the gateway wrote:
   * it reads again (DECISIONS 2026-12-06, in place of the OLH_INFO bytes
   * guard) */
  if (h.olh_removed || h.olh_instance != in.instance) {
    return -ECANCELED;
  }
  /* stage 4 (increment 6):  an identity change to the current version
   * reaches every live session built from it, and moves identity_seq, which
   * a construct's read of the identity is guarded on */
  if (h.hdr && (in.change.uid || in.change.gid || in.change.mode)) {
    ++h.hdr->identity_seq;
    for (auto& e : h.hdr->chunk_sets) {
      if (!e.is_shadow() || !e.shadow || !e.shadow->tracked_identity ||
	  e.shadow->base != in.instance ||
	  FSIO_SKIP_CHECK(V_IDENTITY_TRACKED)) {
	continue;
      }
      auto& t = *e.shadow->tracked_identity;
      /* a change older than the last applied to the attribute is in it */
      auto take = [&](const char* n) {
	auto& m = e.shadow->tracked_mtimes[n];
	if (in.instance_mtime <= m &&
	    !FSIO_SKIP_CHECK(V_IDENTITY_TRACKED_IN_ORDER)) {
	  return false;
	}
	m = in.instance_mtime;
	return true;
      };
      if (in.change.uid && take("uid")) {
	t.set_uid(*in.change.uid);
      }
      if (in.change.gid && take("gid")) {
	t.set_gid(*in.change.gid);
      }
      if (in.change.mode && take("mode")) {
	t.set_mode(*in.change.mode);
      }
    }
  }
  const auto v = attr_view(h);
  std::set<std::string> took;
  /* the sessions' parents, and the versions writers not yet constructed
   * joined (stage 3:  their records are needed too) */
  std::set<std::string> keys;
  for (const auto& [cs, sa] : v.sessions) {
    /* a session with no parent lineage tag has no record to keep */
    if (sa.parent_lineage_tag) {
      keys.insert(*sa.parent_lineage_tag);
    }
  }
  if (!FSIO_SKIP_CHECK(V_JOIN_KEYS_UNCONSTRUCTED)) {
    keys.insert(v.bound.begin(), v.bound.end());
  }
  for (const auto& k : keys) {
    const std::optional<std::string> parent{k};
    const auto& key = k;
    if (!fsio_content_replaced(in.current_lineage_tag, h.replaced, parent) ||
	took.count(key)) {
      continue;
    }
    auto& ra = h.replaced[key];
    attrs_olh_change(ra, in.change, in.creation, in.instance,
		     in.instance_mtime, false);
    ra.replaced = true;			// sticky, as the head form sets it
    took.insert(key);
    out.found = true;
  }
  return 0;
}

} // anonymous namespace

int expire(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   const expired_t& expired,
	   const std::optional<cls_rgw_fsio_id>& clear, expire_out& out,
	   cls_rgw_fsio_effects& fx, bool end)
{
  /* R6's grace, (g-a):  their reclaim windows ended:  the access held for
   * their clients' reclaims goes, and nothing else.  The passes expired
   * their opens;  one here now is a gateway's that has rearmed since */
  if (end) {
    for (const auto& [inc, last] : expired.last) {
      if (auto i = h.opens.find(inc); i != h.opens.end()) {
	i->second.held_readers = 0;
	i->second.held_writers = 0;
	i->second.fenced = 0;
	/* and what it held for reclaim, alive, its client's time over too
	 * (1.4a, step 6) */
	if (!FSIO_SKIP_CHECK(WINDOW_END_CLEARS_HELD)) {
	  i->second.held_for_reclaim.clear();
	  i->second.held_delegs.clear();
	}
      }
    }
    settle(h, out.drained, fx, caller);
    return 0;
  }
  /* §3.8, A29:  a clear is justified only by a dead constructor;  checked
   * in this op, before any change, as a fenced finalize checks (W5) */
  if (clear && h.hdr && !FSIO_SKIP_CHECK(A29_CLEAR_RECHECKS_CONSTRUCTOR)) {
    if (const auto* e = h.hdr->find(*clear); e && e->shadow &&
	!presumed_dead(expired, e->shadow->constructor)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  }
  lazy_expire(h, expired, caller.incarnation);
  /* §6.3, inflight/fsio-rename.md P-3.7:  a declared-dead renamer's hold,
   * which no release of its comes for */
  if (h.hdr && h.hdr->rename_hold &&
      presumed_dead(expired, *h.hdr->rename_hold) &&
      !FSIO_SKIP_CHECK(EXPIRE_RELEASES_RENAME_HOLD)) {
    h.hdr->rename_hold.reset();
  }
  /* nor any end of a dead gateway's attribute change */
  if (h.hdr && !FSIO_SKIP_CHECK(ATTR_CHANGE_EXPIRED)) {
    erase_where(h.hdr->attr_changes, [&](const cls_rgw_fsio_handle& c) {
      return presumed_dead(expired, c);
    });
  }
  /* §3.8:  take over the dead incarnations' publishes in flight (W6) */
  if (h.hdr && !FSIO_SKIP_CHECK(W6_EXPIRE_TAKES_OVER_PUBLISH)) {
    for (auto& e : h.hdr->chunk_sets) {
      if (e.state == state::PUBLISHING && e.publishing &&
	  presumed_dead(expired, e.publishing->publisher)) {
	e.publishing->publisher = caller;
      }
    }
  }
  if (clear && h.hdr) {
    clear_constructing(h, *clear, expired, caller.incarnation);
    /* the writers it released that are presumed dead:  no close comes */
    erase_where(h.hdr->released, [&](const cls_rgw_fsio_handle& c) {
      return presumed_dead(expired, c);
    });
  }
  settle(h, out.drained, fx, caller);
  /* §3.8, A28:  a ready shadow whose writers are all presumed dead, or a
   * publishing one whose publisher is, this call's takeover included */
  if (h.hdr) {
    for (const auto& e : h.hdr->chunk_sets) {
      if (e.state == state::PUBLISHING && e.publishing &&
	  (presumed_dead(expired, e.publishing->publisher) ||
	   e.publishing->publisher == caller)) {
	out.finalize = true;
      }
      if (e.state == state::READY && h.bound(e.id).writers) {
	bool live = false;
	for (const auto& [inc, o] : h.opens) {
	  for (const auto& [k, ho] : o.handles) {
	    auto c = ho.chunk_sets.find(e.id);
	    if (c != ho.chunk_sets.end() && c->second.writers &&
		!presumed_dead(expired, {inc, k})) {
	      live = true;
	    }
	  }
	}
	out.finalize |= !live;
      }
    }
  }
  return 0;
}

namespace {

/* an incarnation other than `inc` holds opens on the head:  any count, or
 * with `writers` a writer count */
bool others_open(const cls_rgw_fsio_head& h, uint64_t inc, bool writers)
{
  for (const auto& [i, o] : h.opens) {
    if (i == inc) {
      continue;
    }
    for (const auto& [hd, ho] : o.handles) {
      for (const auto& [cs, c] : ho.chunk_sets) {
	if (c.writers > 0 || (!writers && c.readers > 0)) {
	  return true;
	}
      }
    }
  }
  return false;
}

/* R6's grace, (g-a) (DECISIONS 2026-12-17):  a share deny or delegation
 * this write adds conflicts with a presumed-dead incarnation's held open
 * access, as with its opens:  nothing is granted against an open its
 * clients may reclaim until its reclaim window ends.  Only what the write
 * adds:  what the record holds already was granted before.  Not against
 * an incarnation the write reclaims from (`reclaims_from`):  what its
 * client held there it held beside that incarnation's opens */
int lockf_held_conflict(const cls_rgw_fsio_head& h,
			const cls_rgw_fsio_lockf_delta& d, uint64_t caller,
			const boost::container::flat_set<uint64_t>& from)
{
  using deleg = rgw::fsio::lock_deleg;
  using deny = rgw::fsio::lock_deny;
  auto held = [&](bool writers) {
    return std::any_of(h.opens.begin(), h.opens.end(), [&](const auto& o) {
      return o.first != caller && !from.contains(o.first) &&
	(writers ? o.second.held_writers > 0 : o.second.holds_access());
    });
  };
  for (const auto& n : d.add_denies) {
    const bool deny_write = n.deny & (deny::WRITE | deny::WRITE_MAND);
    if (((n.deny & deny::READ) || deny_write) &&
	held(!(n.deny & deny::READ))) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  }
  for (const auto& g : d.add_delegs) {
    if (held(g.type == deleg::READ)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  }
  return 0;
}

/* FSIO_LOCKING_DESIGN.md §4, §6:  the always-on re-check of the
 * whole-file table against itself and the open counts;  a conflict
 * returns ERR_FSIO_CONFLICT, apart from a coordinator's EBUSY, which the
 * coordinator returns as §7.3's EAGAIN.  Never EAGAIN from the class:
 * the Objecter resends an op the OSD answers with EAGAIN.  Of the
 * delegations and denies the write adds, `d`'s (2026-12-28):  one there
 * already was judged as it was granted, and may stand beside an open it
 * conflicts with, a deny moved by its client's reclaim from a gateway whose
 * other clients' opens it was granted beside;  a removal is never refused
 * for it */
int lockf_recheck(const cls_rgw_fsio_head& h, const cls_rgw_fsio_lockf& l,
		  const cls_rgw_fsio_lockf_delta& delta)
{
  auto added = [](const auto& v, const auto& e) {
    return std::find(v.begin(), v.end(), e) != v.end();
  };
  using deleg = rgw::fsio::lock_deleg;
  using deny = rgw::fsio::lock_deny;
  const auto& t = l.table;
  for (size_t a = 0; a < t.delegs.size(); ++a) {
    const auto& d = t.delegs[a];
    const auto c = t.clients.find(d.row);
    if (c == t.clients.end() || (d.type != deleg::READ &&
				 d.type != deleg::WRITE)) {
      return -EINVAL;
    }
    const bool adds = added(delta.add_delegs, d);
    for (size_t b = a + 1; b < t.delegs.size(); ++b) {
      const auto& e = t.delegs[b];
      if (e.row != d.row && (adds || added(delta.add_delegs, e)) &&
	  (d.type == deleg::WRITE || e.type == deleg::WRITE)) {
	return -CLS_RGW_ERR_FSIO_CONFLICT;
      }
    }
    /* another incarnation's opens:  any against a write delegation, a
     * writer against a read one;  the holder's own gateway checks its
     * own clients */
    if (adds && others_open(h, c->second.incarnation, d.type == deleg::READ)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  }
  for (const auto& n : t.denies) {
    if (n.deny == 0 ||
	(n.deny & ~(deny::READ | deny::WRITE | deny::WRITE_MAND))) {
      return -EINVAL;
    }
    const bool deny_write = n.deny & (deny::WRITE | deny::WRITE_MAND);
    /* deny read conflicts with any access, deny write with a writer */
    if (added(delta.add_denies, n) &&
	others_open(h, n.incarnation(),
		    !(n.deny & deny::READ) && deny_write)) {
      return -CLS_RGW_ERR_FSIO_CONFLICT;
    }
  }
  return 0;
}

} // anonymous namespace

namespace {

/* §4 (L5):  every row the delta adds or changes is `inc`'s:  its
 * clients, their owners and delegations, its denies -- a row's id names
 * its incarnation (DECISIONS 2026-12-10, rows numbered per incarnation).
 * §9 (R1, DECISIONS 2026-12-11):  a removal may also name a row of an
 * incarnation the caller presumes dead;  (R6, DECISIONS 2026-12-12) so
 * may an UNLOCK, a reclaim rebinding one range from a dead owner:
 * undoing a dead incarnation's state, never adding to it */
bool own_rows(const cls_rgw_fsio_lockf_delta& d, uint64_t inc,
	      const boost::container::flat_set<uint64_t>& expired)
{
  auto mine = [inc](const rgw::fsio::lock_row& r) {
    return r.incarnation == inc;
  };
  auto removable = [&](uint64_t i) {
    return i == inc || expired.contains(i);
  };
  for (const auto& [row, c] : d.add_clients) {
    if (!mine(row) || c.incarnation != inc) {
      return false;
    }
  }
  for (const auto& [row, key] : d.add_owners) {
    if (!mine(row) || !mine(key.row)) {
      return false;
    }
  }
  for (const auto& op : d.lock_ops) {
    if (!mine(op.owner) &&
	!(op.op == rgw::fsio::lock_op::UNLOCK &&
	  expired.contains(op.owner.incarnation))) {
      return false;
    }
  }
  for (const auto* v : {&d.remove_owners, &d.remove_clients}) {
    for (const auto& r : *v) {
      if (!removable(r.incarnation)) {
	return false;
      }
    }
  }
  for (const auto& e : d.add_delegs) {
    if (!mine(e.row)) {
      return false;
    }
  }
  for (const auto& e : d.remove_delegs) {
    if (!removable(e.row.incarnation)) {
      return false;
    }
  }
  for (const auto& e : d.add_denies) {
    if (!mine(e.row)) {
      return false;
    }
  }
  for (const auto& e : d.remove_denies) {
    if (!removable(e.incarnation())) {
      return false;
    }
  }
  return true;
}

/* §9 (R1):  whether the table holds a row of `inc`'s:  every owner,
 * delegation and deny is under a client row */
bool holds_rows(const rgw::fsio::lock_table& t, uint64_t inc)
{
  return std::any_of(t.clients.begin(), t.clients.end(),
		     [inc](const auto& c) { return c.first.incarnation == inc; });
}

/* whether every row `d` adds under, or locks for, is in the table or its
 * own to add.  Its removals need none */
bool rows_held(const rgw::fsio::lock_table& t,
	       const cls_rgw_fsio_lockf_delta& d)
{
  auto client = [&](const rgw::fsio::lock_row& row) {
    return t.clients.contains(row) || d.add_clients.contains(row);
  };
  return std::all_of(d.add_owners.begin(), d.add_owners.end(),
		     [&](const auto& o) { return client(o.second.row); }) &&
    std::all_of(d.add_delegs.begin(), d.add_delegs.end(),
		[&](const auto& e) { return client(e.row); }) &&
    std::all_of(d.add_denies.begin(), d.add_denies.end(),
		[&](const auto& e) { return client(e.row); }) &&
    std::all_of(d.lock_ops.begin(), d.lock_ops.end(), [&](const auto& op) {
      return op.op != rgw::fsio::lock_op::LOCK ||
	t.owners().contains(op.owner) || d.add_owners.contains(op.owner);
    });
}

/* a refused grant's conflict:  one lock the first of its LOCKs conflicts
 * with, in the record as the write found it */
std::optional<rgw::fsio::lock_conflict> grant_conflict(
  const rgw::fsio::lock_table& t, const cls_rgw_fsio_lockf_delta& d)
{
  for (const auto& op : d.lock_ops) {
    if (op.op != rgw::fsio::lock_op::LOCK) {
      continue;
    }
    std::optional<rgw::fsio::lock_owner> key;
    if (auto o = d.add_owners.find(op.owner); o != d.add_owners.end()) {
      key = o->second;
    } else if (auto o = t.owners().find(op.owner); o != t.owners().end()) {
      key = o->second.key;
    }
    rgw::fsio::lock_check c;
    if (key && t.check(*key, op.type, op.range, &c) == 0 && c.first) {
      return c.first;
    }
  }
  return std::nullopt;
}

} // anonymous namespace

namespace {
/* a row, a lock, a delegation, a deny or a place in the waiting set */
bool adds_lock_state(const lockf_in& in)
{
  const auto& d = in.delta;
  return in.waiting > 0 || !d.add_clients.empty() || !d.add_owners.empty() ||
    !d.add_delegs.empty() || !d.add_denies.empty() ||
    std::any_of(d.lock_ops.begin(), d.lock_ops.end(), [](const auto& op) {
      return op.op == rgw::fsio::lock_op::LOCK;
    });
}
} // anonymous namespace

int lockf_apply(cls_rgw_fsio_head& h, const lockf_in& in, lockf_out& out,
		cls_rgw_fsio_effects& fx)
{
  out = lockf_out{};
  auto report = [&] {
    if (h.lockf) {
      out.present = true;
      out.version = h.lockf->version;
    }
  };
  /* recovery core 1.3 (B6):  a call that adds lock state, made with a fenced
   * handle.  One that only removes takes nothing but its own rows, or a dead
   * incarnation's, and is not prevented:  a close's would leave its locks
   * with nothing to end them (DECISIONS 2026-12-28) */
  const bool adds = adds_lock_state(in);
  if ((adds || FSIO_SKIP_CHECK(LOCKF_FENCE_SPARES_REMOVALS)) &&
      std::any_of(in.handles.begin(), in.handles.end(), [&](uint64_t hd) {
	return fenced(h, {in.incarnation, hd});
      })) {
    return -CLS_RGW_ERR_FSIO_FENCED;
  }
  /* §4:  a sequenced call:  one not newer than the last its incarnation
   * applied is a resend, whatever became of the record since;  a caller
   * with no open here, the record's own last write */
  const auto o = h.opens.find(in.incarnation);
  if (!FSIO_SKIP_CHECK(LOCKF_SEQ) &&
      ((o != h.opens.end() && in.seq <= o->second.lockf_seq) ||
       (h.lockf && h.lockf->version.incarnation == in.incarnation &&
	in.seq <= h.lockf->version.seq))) {
    out.already_applied = true;
    report();
    return 0;
  }
  if (in.expired.contains(in.incarnation)) {
    return -EINVAL;			// it cannot presume itself dead
  }
  /* (C9):  between a rename's hold and its unlink, a delegation of the file it
   * removes;  its client may ask again */
  if (!in.delta.add_delegs.empty() && h.hdr && h.hdr->rename_hold &&
      !FSIO_SKIP_CHECK(LOCKF_NO_DELEG_WHILE_HELD)) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  /* versioned:  nor while an NFS attribute change of the current version is under
   * way (C3), or the OLH's change is pending, a remove's among them (C9) */
  if (!in.delta.add_delegs.empty() &&
      ((h.hdr && !h.hdr->attr_changes.empty() &&
	!FSIO_SKIP_CHECK(ATTR_CHANGE_NO_DELEG)) ||
       (h.olh_pending && !FSIO_SKIP_CHECK(V_PENDING_NO_DELEG)))) {
    return -CLS_RGW_ERR_FSIO_BUSY;
  }
  /* nor beside an open the caller holds for reclaim, which its counts have and
   * do not tell apart (as 2026-12-28's (C6), stricter than needed);  its client's
   * own reclaim of one is not a new one */
  if (!in.delta.add_delegs.empty() && !in.delta.rebind &&
      o != h.opens.end() && (!o->second.held_for_reclaim.empty() ||
			     !o->second.held_delegs.empty()) &&
      !FSIO_SKIP_CHECK(HELD_COUNTS_AT_ITS_OWN)) {
    return -CLS_RGW_ERR_FSIO_CONFLICT;
  }
  /* locking design §4.2, (g3) (proposal 2026-12-27):  a write that adds
   * lock state applies only under a handle it names that is open here, so
   * a late one after that handle's close adds nothing, and every lock
   * comes under an open (2026-12-17) */
  if (adds && !FSIO_SKIP_CHECK(R4_GRANT_UNDER_OPEN) &&
      std::none_of(in.handles.begin(), in.handles.end(), [&](uint64_t hd) {
	const auto* oh = h.find({in.incarnation, hd});
	return oh && std::any_of(oh->chunk_sets.begin(), oh->chunk_sets.end(),
				 [](const auto& b) {
				   return b.second.readers || b.second.writers;
				 });
      })) {
    return -EBADF;
  }
  auto takes_from = in.expired;
  takes_from.insert(in.held_from.begin(), in.held_from.end());
  if (!FSIO_SKIP_CHECK(LOCKF_OWN_ROWS) &&
      (!own_rows(in.delta, in.incarnation, takes_from) ||
       std::any_of(in.earlier.begin(), in.earlier.end(), [&](const auto& d) {
	 return !own_rows(d, in.incarnation, in.expired);
       }))) {
    return -EPERM;
  }
  cls_rgw_fsio_lockf l = h.lockf.value_or(cls_rgw_fsio_lockf{});
  out.waiting = l.waiting;		// as the write found it:  whom to wake
  /* (k1), R4:  the caller's unapplied releases first, in order, each
   * against the table the ones before it left;  every check below judges
   * the call's own delta against the table they leave */
  for (const auto& d : in.earlier) {
    if (int r = d.apply_to(l.table); r < 0) {
      return r;
    }
  }
  const auto before_call = l;
  /* §4.3 (semantic writes):  a waiting write lists its caller only while
   * another incarnation's lock still blocks each request it carries;  else
   * ESTALE, and the caller plans again (2026-12-20:  every one, so a
   * release that freed any is seen) */
  if (!FSIO_SKIP_CHECK(LOCKF_QUEUE_BLOCKED)) {
    for (const auto& q : in.queue) {
      rgw::fsio::lock_check c;
      if (l.table.check(q.key, q.type, q.range, &c) < 0) {
	return -EINVAL;
      }
      if (std::none_of(c.blockers.begin(), c.blockers.end(),
		       [&](const auto& r) {
			 return r.incarnation != in.incarnation;
		       })) {
	return -ESTALE;
      }
    }
  }
  /* §9 (R6, DECISIONS 2026-12-12):  a rebind -- an UNLOCK of a dead
   * incarnation's owner, a removal of its deny beside an added one, or
   * any removal of its deny or delegation in a delta marked `rebind` --
   * moves what that incarnation still holds;  gone, its reclaim window
   * ended and its rows were dropped:  the write is stale, so the caller
   * plans again and finds nothing to reclaim, never a fresh grant.  A
   * removal alone stays idempotent (the window's end, the takeover) */
  if (!FSIO_SKIP_CHECK(LOCKF_REBIND_FINDS_DEAD)) {
    auto dead = [&](uint64_t i) {
      return i != in.incarnation && takes_from.contains(i);
    };
    for (const auto& op : in.delta.lock_ops) {
      if (op.op == rgw::fsio::lock_op::UNLOCK &&
	  dead(op.owner.incarnation) && !l.table.owners().contains(op.owner)) {
	return -ESTALE;
      }
    }
    if (in.delta.rebind || !in.delta.add_denies.empty()) {
      for (const auto& n : in.delta.remove_denies) {
	if (dead(n.incarnation()) &&
	    std::find(l.table.denies.begin(), l.table.denies.end(), n) ==
	    l.table.denies.end()) {
	  return -ESTALE;
	}
      }
    }
    if (in.delta.rebind) {
      for (const auto& d : in.delta.remove_delegs) {
	if (dead(d.row.incarnation) &&
	    std::find(l.table.delegs.begin(), l.table.delegs.end(), d) ==
	    l.table.delegs.end()) {
	  return -ESTALE;
	}
      }
    }
  }
  /* a live gateway's, while it holds them for reclaim:  not once its client is
   * back there */
  for (const auto& op : in.delta.lock_ops) {
    if (op.op != rgw::fsio::lock_op::UNLOCK ||
	!in.held_from.contains(op.owner.incarnation) ||
	FSIO_SKIP_CHECK(LOCKF_TAKES_HELD_ONLY)) {
      continue;
    }
    const auto own = l.table.owners().find(op.owner);
    if (own == l.table.owners().end() || !client_held(h, own->second.key.row)) {
      return -ESTALE;
    }
  }
  /* planned from a copy whose rows have gone since, its incarnation having
   * been presumed dead:  the caller reads, and plans again.  ESTALE here is
   * the class's word to the gateway, never its client's;  ENOENT is the
   * head's, on which a release is not kept */
  if (!FSIO_SKIP_CHECK(LOCKF_ROWS_HELD) && !rows_held(l.table, in.delta)) {
    return -ESTALE;
  }
  /* H-1 (DECISIONS 2026-12-28, "The open move"):  or a reclaiming join of the
   * caller's landed since, its rows numbered above these, or its client's row
   * made:  as stale */
  if (!FSIO_SKIP_CHECK(MOVE_LOW_ROW_STALE)) {
    const auto next = l.table.next_row(in.incarnation).n;
    for (const auto& [row, c] : in.delta.add_clients) {
      if (l.table.clients.contains(row)) {
	continue;
      }
      if (row.n < next ||
	  std::any_of(l.table.clients.begin(), l.table.clients.end(),
		      [&c](const auto& o) { return o.second == c; })) {
	return -ESTALE;
      }
    }
    for (const auto& [row, o] : in.delta.add_owners) {
      if (!l.table.owners().contains(row) && row.n < next) {
	return -ESTALE;
      }
    }
  }
  l.version = {in.incarnation, in.seq};
  if (in.waiting > 0) {
    l.waiting.insert(in.incarnation);
  } else if (in.waiting < 0) {
    l.waiting.erase(in.incarnation);
  }
  /* the delta:  idempotent;  an add over a different value is EEXIST */
  auto& t = l.table;
  if (int r = in.delta.apply_to(t); r < 0) {
    return r;
  }
  /* §9 (R1):  an incarnation presumed dead waits on nothing, and once it
   * holds no row its counter goes with it:  it numbers no more rows.  One
   * with an open here has rearmed since, or goes with its last open
   * (settle()) */
  for (auto e : in.expired) {
    if (!holds_opens(h, e)) {
      l.waiting.erase(e);
    }
    if (!holds_rows(t, e)) {
      t.next_rows.erase(e);
    }
  }
  if (!FSIO_SKIP_CHECK(LOCKF_RECHECK)) {
    if (int r = lockf_recheck(h, l, in.delta); r < 0) {
      return r;
    }
  }
  if (int r = lockf_held_conflict(h, in.delta, in.incarnation,
				  in.reclaims_from); r < 0) {
    return r;
  }
  /* §5, §6:  no two owners' locks conflict;  no lock beside another
   * client's write delegation, which is recalled first.  Semantic writes:
   * a grant from a stale copy is refused here, a success with nothing
   * applied and the call not counted, its conflict in the reply */
  if (!FSIO_SKIP_CHECK(LOCKF_RANGE_RECHECK)) {
    bool ok = t.consistent();
    /* only what this write adds:  a client's locks come with its open, before
     * the delegation it left (locking design §9), and stand beside it */
    const bool whole = FSIO_SKIP_CHECK(LOCKF_DELEG_JUDGES_ADDED);
    auto same_client = [&t](const auto& x, const auto& y) {
      if (x == y) {
	return true;
      }
      const auto a = t.clients.find(x), b = t.clients.find(y);
      return a != t.clients.end() && b != t.clients.end() &&
	!a->second.client_owner.empty() &&
	a->second.client_owner == b->second.client_owner;
    };
    for (const auto& dg : t.delegs) {
      if (dg.type != rgw::fsio::lock_deleg::WRITE) {
	continue;
      }
      const auto& ad = in.delta.add_delegs;
      const bool adds = std::find(ad.begin(), ad.end(), dg) != ad.end();
      for (const auto& [row, o] : t.owners()) {
	const auto& ops = in.delta.lock_ops;
	const bool locks = std::any_of(ops.begin(), ops.end(),
				       [&row](const auto& op) {
	  return op.op == rgw::fsio::lock_op::LOCK && op.owner == row;
	});
	if (whole) {
	  ok = ok && o.key.row == dg.row;
	} else if (adds || locks) {
	  ok = ok && same_client(o.key.row, dg.row);
	}
      }
    }
    if (!ok) {
      /* nothing applied, earlier deltas included, and the call not
       * counted:  a resend is judged again, whole ((f1), R4) */
      out.refused = true;
      out.conflict = grant_conflict(before_call.table, in.delta);
      report();
      return 0;
    }
  }
  /* §3:  the cap, on a write that grows the record */
  if (!FSIO_SKIP_CHECK(LOCKF_CAP) && !l.empty()) {
    ceph::buffer::list after;
    encode(l, after);
    if (after.length() > CLS_RGW_FSIO_LOCKF_MAX_BYTES) {
      size_t before = 0;
      if (h.lockf) {
	ceph::buffer::list b;
	encode(*h.lockf, b);
	before = b.length();
      }
      if (after.length() > before) {
	return -ENOLCK;
      }
    }
  }
  if (o != h.opens.end()) {
    o->second.lockf_seq = in.seq;
  }
  /* §4.5 (N1):  the last NLM lock of a gateway with nothing open gone, its
   * record goes, as at a last close */
  auto drop_idle = [&](uint64_t inc) {
    if (const auto i = h.opens.find(inc); i != h.opens.end() &&
	i->second.idle() && !holds_nlm(t, inc)) {
      h.opens.erase(i);
    }
  };
  /* a delegation held for reclaim whose row has gone, reclaimed or its client's
   * time over:  held no more */
  if (!in.delta.remove_delegs.empty() || !in.delta.remove_clients.empty() ||
      !in.earlier.empty()) {
    std::vector<uint64_t> ended;
    for (auto& [inc, op] : h.opens) {
      if (op.held_delegs.empty()) {
	continue;
      }
      boost::container::flat_set<std::string> left;
      for (const auto& d : t.delegs) {
	if (const auto c = t.clients.find(d.row);
	    c != t.clients.end() && d.row.incarnation == inc &&
	    op.held_delegs.contains(c->second.client_owner)) {
	  left.insert(c->second.client_owner);
	}
      }
      op.held_delegs = std::move(left);
      ended.push_back(inc);
    }
    for (const auto inc : ended) {
      drop_idle(inc);
    }
  }
  /* and an NLM client's, its last lock there reclaimed */
  for (const auto inc : in.held_from) {
    if (const auto i = h.opens.find(inc); i != h.opens.end()) {
      auto& held = i->second.held_for_reclaim;
      for (auto e = held.begin(); e != held.end(); ) {
	const bool left = !e->second.empty() ||
	  std::any_of(t.clients.begin(), t.clients.end(), [&](const auto& c) {
	    return c.first.incarnation == inc && reclaim_key(c.second) == e->first;
	  });
	e = left ? std::next(e) : held.erase(e);
      }
      drop_idle(inc);
    }
  }
  drop_idle(in.incarnation);
  for (const auto e : in.expired) {
    drop_idle(e);
  }
  /* §4.2:  emptied, the record goes:  no lock is left to wait on */
  if (l.empty()) {
    h.lockf.reset();
    out.present = false;
    /* settle()'s rule:  a tracking-only head with nothing else left goes */
    if (!h.hdr && !h.holds_opens() && h.tracking_only() && h.opens.empty()) {
      fx.remove_head = true;
    }
    return 0;
  }
  /* §6.2:  a mandatory lock granted:  whom it is confirmed by, as the write
   * applies -- an open after it finds the record */
  const bool mandatory = std::any_of(
    in.delta.lock_ops.begin(), in.delta.lock_ops.end(), [&](const auto& op) {
      if (op.op != rgw::fsio::lock_op::LOCK) {
	return false;
      }
      auto o = l.table.owners().find(op.owner);
      return o != l.table.owners().end() && o->second.key.mandatory;
    });
  if (mandatory) {
    out.finalizing = h.hdr && !h.hdr->fenced_finalizes.empty() &&
      !FSIO_SKIP_CHECK(MANDATORY_WAITS_FOR_FENCE);
    for (const auto& [inc, op] : h.opens) {
      if (inc == in.incarnation) {
	continue;
      }
      uint8_t bits = 0;
      for (const auto& [hdl, ho] : op.handles) {
	for (const auto& [id, c] : ho.chunk_sets) {
	  bits |= (c.readers ? CLS_RGW_FSIO_OPEN_READER : 0) |
	    (c.writers ? CLS_RGW_FSIO_OPEN_WRITER : 0);
	}
      }
      if (bits) {
	out.opens[inc] = bits;
      }
    }
  }
  h.lockf = std::move(l);
  report();
  return 0;
}

int drop_seqs(cls_rgw_fsio_head& h, uint64_t incarnation,
	      cls_rgw_fsio_effects& fx, uint64_t last_handle)
{
  expired_t meant;
  meant.add(incarnation, last_handle);
  if (h.hdr) {
    /* §3.8:  and any of its writers an abandon released, whose record
     * may already be gone */
    erase_where(h.hdr->released, [&](const cls_rgw_fsio_handle& c) {
      return presumed_dead(meant, c);
    });
  }
  auto i = h.opens.find(incarnation);
  if (i == h.opens.end()) {
    std::vector<cls_rgw_fsio_id> drained;
    settle(h, drained, fx);              // the header goes if now empty
    return 0;
  }
  erase_where(i->second.seqs, [&](const auto& s) {
    return presumed_dead(meant, {incarnation, s.first});
  });
  if (last_handle == cls_rgw_fsio_expired::EVERY) {
    i->second.kept_seqs.clear();	// H-2:  not its own pass's
  }
  std::vector<cls_rgw_fsio_id> drained;
  settle(h, drained, fx);              // the record goes if nothing else is in it
  return 0;
}

/* §2.5:  before joining on the OLH head, a gateway adds its incarnation;  a version
 * that is gone gains no opens */
int ocnt_add(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_handle& holder,
	     ocnt_add_out* out)
{
  ocnt_add_out o;
  if (!ih.exists || (ih.ocnt && ih.ocnt->removed)) {
    o.gone = true;
    o.held = ih.ocnt && ih.ocnt->holders.count(holder);
    if (out) {
      *out = o;
    }
    return 0;
  }
  if (out) {
    *out = o;
  }
  if (ih.id_tag.empty()) {
    return -ENOENT;                  // a placeholder:  the OLH never names one
  }
  if (!ih.ocnt) {
    ih.ocnt.emplace();
  }
  ih.ocnt->holders.insert(holder);
  return 0;
}

namespace {

/* the count emptied:  with content deferred or the version removed, the
 * record stays until the caller has sent its GC entries (§3.4);  with
 * nothing deferred it goes (§2.2) */
void ocnt_settle(cls_rgw_fsio_instance_head& ih, ocnt_drain& out)
{
  if (!ih.ocnt || !ih.ocnt->holders.empty()) {
    return;
  }
  if (ih.ocnt->deferred.empty() && !ih.ocnt->removed) {
    ih.ocnt.reset();
    return;
  }
  out.drained = true;
  out.deferred = ih.ocnt->deferred;
  out.removed = ih.ocnt->removed;
}

} // anonymous namespace

/* §2.5:  when a gateway holds no FSIO open bound to this version */
int ocnt_remove(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_handle& holder,
		ocnt_drain& out)
{
  if (!ih.ocnt) {
    return 0;
  }
  ih.ocnt->holders.erase(holder);
  ocnt_settle(ih, out);
  return 0;
}

/* §2.5:  the FSIO expirer removes an incarnation only if presumed dead */
int ocnt_expire(cls_rgw_fsio_instance_head& ih, const expired_t& expired,
		ocnt_drain& out)
{
  if (!ih.ocnt) {
    return 0;
  }
  /* each handle meant of an expired incarnation's (Z4) */
  erase_where(ih.ocnt->holders, [&](const cls_rgw_fsio_handle& c) {
    return presumed_dead(expired, c);
  });
  ocnt_settle(ih, out);
  return 0;
}

/* after the drain's GC entries are sent;  a removed version's head, left
 * with no FSIO xattr and no ID tag, goes whole (§2.2) */
int ocnt_forget(cls_rgw_fsio_instance_head& ih,
		const std::vector<cls_rgw_fsio_id>& sent,
		cls_rgw_fsio_effects& fx)
{
  if (!ih.ocnt) {
    return -EINVAL;
  }
  if (FSIO_SKIP_CHECK(OCNT_FORGET_NAMES_SENT)) {
    if (!ih.ocnt->holders.empty()) {
      return -EINVAL;
    }
    ih.ocnt->deferred.clear();
  }
  std::erase_if(ih.ocnt->deferred, [&](const cls_rgw_fsio_replaced& d) {
    return std::find(sent.begin(), sent.end(), d.clone) != sent.end();
  });
  if (!ih.ocnt->holders.empty() || !ih.ocnt->deferred.empty()) {
    return 0;			// a reader joined, or more was deferred, since
  }
  ih.ocnt.reset();
  if (ih.exists && ih.id_tag.empty()) {
    fx.remove_head = true;
  }
  return 0;
}

/* §2.5:  DELETE ?versionId= (and noncurrent expiration, apply_olh_log()):
 * with incarnations in the open count, the instance head is cloned to
 * its sibling, the content deferred and the version removed in one op;
 * without, the caller collects as today */
int rewrite_version(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_id& r,
		    bool keep_tail, remove_out& out, cls_rgw_fsio_effects& fx)
{
  if (!ih.exists) {
    return -ENOENT;
  }
  out.keep_tail = false;
  if (!ih.ocnt || ih.ocnt->holders.empty() || ih.id_tag.empty() ||
      FSIO_SKIP_CHECK(A13_REWRITE_DEFERS)) {
    return 0;
  }
  cls_rgw_fsio_gen rec;
  if (!keep_tail) {
    rec.manifest = ih.manifest;
  }
  rec.gc_tag = gc_tag_of(ih.tail_tag, ih.id_tag);
  fx.clones.push_back(cls_rgw_fsio_clone{r, 'G', rec});
  ih.ocnt->deferred.push_back(cls_rgw_fsio_replaced{rec.manifest, rec.gc_tag, r});
  out.keep_tail = true;
  return 0;
}

int remove_version(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_id& r,
		   remove_out& out, cls_rgw_fsio_effects& fx)
{
  if (!ih.exists || ih.id_tag.empty()) {
    return -ENOENT;
  }
  if (!ih.ocnt || (ih.ocnt->holders.empty() && ih.ocnt->deferred.empty())) {
    out.keep_tail = false;
    ih = cls_rgw_fsio_instance_head{};
    return 0;
  }
  if (ih.ocnt->holders.empty()) {
    /* drained, its drainer's GC entries not yet sent:  the version goes
     * and the caller collects its content, nobody holding it;  the count
     * stays, its deferred entries with it, until ocnt_forget */
    ih.ocnt->removed = true;
    ih.id_tag.clear();
    ih.tail_tag.clear();
    ih.manifest.clear();
    out.keep_tail = false;
    return 0;
  }
  cls_rgw_fsio_gen rec;
  rec.manifest = ih.manifest;
  rec.gc_tag = gc_tag_of(ih.tail_tag, ih.id_tag);
  fx.clones.push_back(cls_rgw_fsio_clone{r, 'G', rec});
  ih.ocnt->deferred.push_back(cls_rgw_fsio_replaced{ih.manifest, rec.gc_tag, r});
  ih.ocnt->removed = true;
  ih.id_tag.clear();
  ih.tail_tag.clear();
  ih.manifest.clear();
  out.keep_tail = true;
  return 0;
}


bool holds_state(const cls_rgw_fsio_head& h)
{
  return h.hdr || h.holds_opens() || !h.opens.empty() || h.lockf;
}

bool olh_clear_strips(const cls_rgw_fsio_head& h)
{
  return holds_state(h) && !FSIO_SKIP_CHECK(OLH_CLEAR_STRIPS);
}

namespace {

using win_state = cls_rgw_fsio_window_state;

void set_window(cls_rgw_fsio_incarnation& k,
		std::optional<cls_rgw_fsio_window> w)
{
  k.window = std::move(w);
  ++k.window_ver;
}

/* the change a first send of this call made:  its version is the next */
bool made_before(const cls_rgw_fsio_incarnation& k, const inc_in& in,
		 win_state state)
{
  return k.window && k.window->state == state &&
    k.window->runner == in.actor && k.window_ver == in.window_ver + 1;
}

} // anonymous namespace

int inc_open(inc_key& k, const inc_in& in)
{
  if (!k) {
    return -ENOENT;
  }
  if (k->rearms != in.rearms) {
    return -ECANCELED;
  }
  if (k->window) {
    return k->window->state == win_state::OPEN &&
      k->window->runner == in.actor ? 0 : -EEXIST;
  }
  /* declared dead first by whoever takes over (2026-12-29) */
  if (!k->declared_by && !FSIO_SKIP_CHECK(R6_WINDOW_DECLARES)) {
    k->declared_by = {in.actor, in.max_gen};
  }
  set_window(*k, cls_rgw_fsio_window{win_state::OPEN, in.actor, in.max_gen});
  return 0;
}

int inc_succeed(inc_key& k, const inc_in& in)
{
  if (!k) {
    return -ENOENT;
  }
  if (k->window && k->window->state == win_state::ENDED) {
    return -ESTALE;
  }
  k->declared_by = {in.actor, cls_rgw_fsio_declared_by::EVERY};
  /* the first successor runs the window from here, its clients coming only now;
   * a later one leaves it to its runner (2026-12-29) */
  if (!k->successor || !k->window) {
    k->successor = in.actor;
    set_window(*k, cls_rgw_fsio_window{win_state::OPEN, in.actor,
				       cls_rgw_fsio_declared_by::EVERY});
  }
  return 0;
}

int inc_adopt(inc_key& k, const inc_in& in)
{
  if (!k) {
    return -ENOENT;
  }
  if (made_before(*k, in, win_state::OPEN) ||
      made_before(*k, in, win_state::ENDED)) {
    return 0;
  }
  if (!k->window || k->window_ver != in.window_ver) {
    return -ECANCELED;
  }
  auto w = *k->window;
  w.runner = in.actor;
  if (w.state != win_state::ENDED) {
    w.state = win_state::OPEN;
  }
  set_window(*k, w);
  return 0;
}

int inc_end(inc_key& k, const inc_in& in)
{
  if (!k) {
    return -ENOENT;
  }
  if (made_before(*k, in, win_state::ENDED)) {
    return 0;
  }
  if (!k->window || k->window_ver != in.window_ver ||
      k->window->runner != in.actor || k->rearms != in.rearms) {
    return -ECANCELED;
  }
  if (k->window->state == win_state::ENDED) {
    return 0;				// adopted so:  nothing to record
  }
  auto w = *k->window;
  w.state = win_state::ENDED;
  k->declared_by = {in.actor, w.max_gen};
  set_window(*k, w);
  return 0;
}

int inc_remove(inc_key& k, const inc_in& in)
{
  if (!k) {
    return 0;
  }
  if (!k->window && k->window_ver == in.window_ver + 1) {
    return 0;				// the window alone, by a first send
  }
  if (!k->window || k->window_ver != in.window_ver ||
      k->window->runner != in.actor) {
    return -ECANCELED;
  }
  if (k->window->state != win_state::ENDED) {
    return -EINVAL;			// nothing is dropped before its end
  }
  if (k->rearms == in.rearms) {
    k.reset();
  } else {
    set_window(*k, std::nullopt);
  }
  return 0;
}

int inc_rearm(inc_key& k)
{
  if (!k) {
    return -ENOENT;
  }
  ++k->rearms;
  if (!k->declared_by && k->window) {
    set_window(*k, std::nullopt);
  }
  return 0;
}

namespace {

/* forward by at least `steps` nanoseconds, so a change value made from it
 * never repeats (the recovery core 2.4) */
ceph::real_time forward(ceph::real_time was, ceph::real_time to,
			uint64_t steps)
{
  return std::max(to, was + std::chrono::nanoseconds(std::max<uint64_t>(steps, 1)));
}

} // anonymous namespace

uint8_t record_update(cls_rgw_fsio_record& r, uint64_t tc, uint64_t size,
		      ceph::real_time mtime, uint64_t steps)
{
  if (r.intent) {
    return cls_rgw_fsio_record::INTENT;	// [P9]:  finished first
  }
  if (tc != r.tc) {
    return cls_rgw_fsio_record::STALE;	// the caller looks again
  }
  r.size = std::max(r.size, size);
  r.mtime = forward(r.mtime, mtime, steps);
  return cls_rgw_fsio_record::DONE;
}

uint8_t trunc_begin(cls_rgw_fsio_record& r, uint64_t size)
{
  if (r.intent) {
    return cls_rgw_fsio_record::INTENT;
  }
  r.intent = cls_rgw_fsio_trunc_intent{size, r.tc + 1};
  return cls_rgw_fsio_record::DONE;
}

int trunc_done(cls_rgw_fsio_record& r, uint64_t n, ceph::real_time mtime)
{
  if (r.intent && r.intent->n == n) {
    r.size = r.intent->size;
    r.tc = n;
    r.intent.reset();
    r.mtime = forward(r.mtime, mtime, 1);
    return 0;
  }
  return r.tc >= n ? 0 : -ESTALE;	// finished already, by whoever found it
}

} // namespace cls_rgw_fsio
