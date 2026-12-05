// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The content oracle:  what FSIO on RADOS owes each observer of one
 * object key's content -- a handle's reads and GETATTR size, a lookup
 * from the head, S3 GET -- as a fold over what happens there.
 *
 * It is the design's rule, stated apart from the code:  readers bind to
 * the published content at their open (close-to-open, §1.1), and a
 * handle has one binding, so a later read open with no writer on the
 * handle moves all its readers to the content then published (W12, R6);
 * a handle that is writing binds its reads to its shadow, and its earlier
 * readers follow it there, from published content or an earlier shadow
 * (fsio_rebind;  a handle has one binding);  a writer that closes while its
 * session continues keeps its handle bound to the shadow until the
 * publish (§4.1, C8 (b));  the last writer's leave publishes every
 * handle's writes in order, the size from the chunks (§2.7), or ends the
 * session with nothing published when nothing was written, except that a
 * creation publishes an empty object (§3.1 step 1);  an S3 write or
 * DELETE ends the generation, its writers keep their shadow, and its
 * publish still lands, last writer wins (§1).
 *
 * The generations rules (2026-12-03):  a writer's shadow is built at its
 * first write (§4.1);  until then it reads what a reader would, its handle
 * following the view with its readers at a GETATTR's re-read or a new
 * read open (rule 6, 2026-12-05), and at its build it joins the current
 * session or builds from the content then current, a writer that had not
 * written moving to it (D1, D4);  after a
 * removal with no session it builds from what it read, and its session
 * becomes the name's view (D6).  A session with data written is NFS's one
 * mutable view:  an S3 write or DELETE does not end it, the name exists
 * while it is live, and a new open joins it (D4, D6).  An NFS unlink, which
 * hides the name, is not an event here:  the live checker does not unlink.
 *
 * Between handles it states NFS's contract (decided 2026-12-02):  a
 * handle sees exactly its own writes and what its shadow held when it
 * bound;  another handle's writes since are allowed, not required, each
 * byte old or new, the size between what it must see and what it may.
 * So an answer is an Expect:  a size range and, per byte, what may be
 * read.  Opens on one handle share it and are exact among themselves.
 *
 * Sizes reach the head at a writer's leave and at a truncate:  the live
 * checker sets rgw_fsio_hint_interval out of reach, so no periodic
 * report runs.
 *
 * Like the attribute oracle (fsio_attr_oracle.h), it depends on no RGW or
 * CLS type.  Scope:  RADOS, unversioned, no crashes. */

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace fsio::oracle::content {

using HandleId = uint32_t;
using OpenId = uint32_t;
using ShadowId = uint32_t;

/* --- what happened at the object key, in order --- */

/* an open on a handle;  a write open with `create` makes a name for an
 * absent key, `trunc` truncates to 0 after it joins */
struct Open {
  HandleId handle;  OpenId open;
  bool writer = false;  bool create = false;  bool trunc = false;
};
/* a write through one of the handle's write opens */
struct Write { HandleId handle;  uint64_t off;  std::string bytes; };
/* a size set:  on a handle that is writing, its shadow;  otherwise the
 * handle joins, truncates and leaves, publishing if it was the last */
struct Truncate { HandleId handle;  uint64_t size; };
struct Close { HandleId handle;  OpenId open; };
struct S3Put { std::string bytes; };
struct S3Delete {};
/* a copy onto itself:  the content kept, the generation ended (§3.6) */
struct S3CopySelf {};
/* a GETATTR that re-read the head (§4.7 rule 7):  on a gateway that does
 * not write, or whose writer has not written (rule 6), its opens follow
 * another gateway's live session with data written, else move to the
 * published content;  after a removal they keep theirs.  (The gateway does this at its next READ;  the checker
 * reads after its GETATTRs.)  A head re-read shows a session once it
 * has reported a size;  `notified`:  the gateway learned of it from
 * another gateway's invalidation, which names it once it has data
 * written (the view switched, §4.4) */
struct Getattr { HandleId handle;  bool notified = false; };

using Event = std::variant<Open, Write, Truncate, Close, S3Put, S3Delete,
			   S3CopySelf, Getattr>;
using Log = std::vector<Event>;

/* --- answers --- */

struct Range {
  uint64_t lo = 0, hi = 0;
  bool exact() const { return lo == hi; }
  bool has(uint64_t v) const { return lo <= v && v <= hi; }
  bool operator==(const Range&) const = default;
};

/* what a read of the whole file may return:  a length in `size`;  byte i
 * is must[i] (0 past must's end) or one of extra[i] */
struct Expect {
  Range size;
  std::string must;
  std::vector<std::string> extra;
  bool operator==(const Expect&) const = default;
};
bool admits(const Expect& e, std::string_view got);
/* the first byte `got` disagrees at, or its length when that is out of
 * range;  for a violation's message */
std::string explain(const Expect& e, std::string_view got);

/* --- the fold --- */

/* a handle's view of a shadow it is bound to (b) */
struct Binding {
  std::string must;
  std::vector<std::string> extra;
  Range size;
  bool wrote = false;			// since its last leave:  it reports
  bool operator==(const Binding&) const = default;
};

struct Shadow {
  std::string data;			// every handle's writes, in order
  Range reported;			// the head's size hint
  bool reported_any = false;		// a report or truncate reached it
  bool written = false;			// a write or truncate:  it publishes
  bool created = false;			// built for a creation
  bool ended = false;			// published, or its session ended
  std::set<HandleId> writers;
  bool operator==(const Shadow&) const = default;
};

struct OpenRec {
  bool writer = false;
  std::optional<std::string> snapshot;	// bound to published content
  std::optional<ShadowId> shadow;	// or to a shadow
  uint64_t generation = 0;		// the snapshot's
  bool operator==(const OpenRec&) const = default;
};

struct Handle {
  std::map<OpenId, OpenRec> opens;
  std::optional<ShadowId> writing;
  std::optional<ShadowId> kept;		// C8 (b)
  /* §4.7 rule 8:  a removal while it held opens:  its readers keep their
   * content, and follow nothing, until its last open ends */
  bool removed = false;
  std::map<ShadowId, Binding> bindings;
  bool operator==(const Handle&) const = default;
};

struct State {
  std::optional<std::string> object;	// the S3 object, if any
  std::optional<ShadowId> cur;		// the current generation's shadow
  /* the published content's:  a publish or an S3 write ends it */
  uint64_t generation = 0;
  std::map<ShadowId, Shadow> shadows;
  ShadowId next_shadow = 1;
  std::map<HandleId, Handle> handles;
  bool operator==(const State&) const = default;
};

/* a lookup or an open without create finds the key:  an S3 object, or a
 * creation not yet published */
bool exists(const State& s);

/* one event applied;  false, the state unchanged, when it cannot happen:
 * an open of an absent key without create (ENOENT), an exclusive create
 * of an existing one is the checker's (exists()), a write or close with
 * no such open */
bool apply(State& s, const Event& e);

/* an open's read of the whole file */
std::optional<Expect> read(const State& s, HandleId h, OpenId o);
/* the handle's GETATTR size:  a writing or kept handle's own view, a
 * write open's that has not written being what it reads;  the head's;
 * or, the name gone, its readers' content;  none:  ENOENT */
std::optional<Range> getattr(const State& s, HandleId h);
/* S3 GET */
std::optional<std::string> s3_get(const State& s);

} // namespace fsio::oracle::content
