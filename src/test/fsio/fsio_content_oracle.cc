// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "fsio_content_oracle.h"

#include <algorithm>

namespace fsio::oracle::content {

namespace {

template <class... Ts> struct overloaded : Ts... { using Ts::operator()...; };

void put(std::string& s, uint64_t off, std::string_view b)
{
  if (s.size() < off + b.size()) {
    s.resize(off + b.size(), '\0');
  }
  s.replace(off, b.size(), b);
}

void allow(std::vector<std::string>& extra, uint64_t i, char c)
{
  if (extra.size() <= i) {
    extra.resize(i + 1);
  }
  if (extra[i].find(c) == std::string::npos) {
    extra[i].push_back(c);
  }
}

/* a session with data written:  NFS's one mutable view, which an S3
 * write does not end (D6) */
bool live(const State& s)
{
  return s.cur && s.shadows.at(*s.cur).written;
}

/* a new generation's shadow:  the published content;  after a removal
 * with no session, the content the builder read (D6);  or a creation's
 * empty one */
ShadowId build(State& s, const std::optional<std::string>& read = {})
{
  const ShadowId id = s.next_shadow++;
  Shadow sh;
  if (s.object) {
    sh.data = *s.object;
  } else if (read) {
    sh.data = *read;
  } else {
    sh.created = true;
  }
  sh.reported = {sh.data.size(), sh.data.size()};
  s.shadows[id] = std::move(sh);
  s.cur = id;
  return id;
}

/* the handle's view of the shadow:  exact at its bind, up to the size
 * the head has from reports (b) */
Binding& bind(State& s, HandleId h, ShadowId id)
{
  const auto& sh = s.shadows.at(id);
  auto [it, fresh] = s.handles[h].bindings.try_emplace(id);
  auto& b = it->second;
  if (fresh) {
    b.must = sh.data;
    b.size = {std::min<uint64_t>(sh.reported.lo, sh.data.size()),
	      std::max<uint64_t>(sh.reported.hi, sh.data.size())};
  }
  return b;
}

/* the handle's write session, at its first write (§4.1:  its shadow is
 * built then):  its own, the current generation's, or a new one, from
 * the current content, which a writer that had not written moves to
 * (D1, D4);  every open of the handle follows it (fsio_rebind) */
ShadowId join(State& s, HandleId h,
	      const std::optional<std::string>& read = {}, bool keep = false)
{
  auto& hd = s.handles[h];
  if (hd.writing) {
    return *hd.writing;
  }
  const bool built = !s.cur;
  const ShadowId id = s.cur ? *s.cur : build(s, read);
  auto& sh = s.shadows.at(id);
  sh.writers.insert(h);
  hd.writing = id;
  hd.removed = false;		// its readers follow the session (rule 2)
  auto& b = bind(s, h, id);
  /* a rejoin learns the head's size hint */
  b.size.hi = std::max(b.size.hi, sh.reported.hi);
  /* every reader of the handle:  on published content, or on an
   * earlier shadow (a handle has one binding, follow_own_shadow()) */
  /* G9 (D3):  a creation's readers of removed content keep it, in their
   * own slot, until the name is published again */
  for (auto& [o, r] : hd.opens) {
    if (keep && !r.writer) {
      continue;
    }
    if (r.snapshot || (r.shadow && *r.shadow != id)) {
      r.snapshot.reset();
      r.shadow = id;
    }
  }
  /* S1 (a):  constructing a shadow binds every writer of the generation:
   * another handle's write open that has not written, on the published
   * content, moves to it (its readers with it, one binding), and the
   * publish waits for its close */
  if (built) {
    for (auto& [g, other] : s.handles) {
      if (g == h || other.writing || other.removed) {
	continue;
      }
      if (std::any_of(other.opens.begin(), other.opens.end(),
		      [&](const auto& kv) {
			return kv.second.writer && kv.second.snapshot &&
			  kv.second.generation == s.generation;
		      })) {
	join(s, g);
      }
    }
  }
  return id;
}

bool has_writer(const Handle& hd)
{
  return std::any_of(hd.opens.begin(), hd.opens.end(),
		     [](const auto& kv) { return kv.second.writer; });
}

/* §4.7 rules 6, 7 (2026-12-05):  a handle that does not write, or whose
 * writer has not written, follows the view:  a session with data written
 * (reported, at a GETATTR's head re-read), else the published content;
 * after a removal it keeps its content, until the name is re-created or
 * such a session is the view.  Every open of the handle moves, its one
 * binding */
void follow_view(State& s, HandleId h, bool reported)
{
  auto& hd = s.handles[h];
  if (hd.removed && !s.object && !live(s)) {
    return;
  }
  hd.removed = false;
  const bool session = s.cur && s.shadows.at(*s.cur).written &&
    (!reported || s.shadows.at(*s.cur).reported_any);
  for (auto& [o, r] : hd.opens) {
    if (session) {
      if (!r.shadow || *r.shadow != *s.cur) {
	r.snapshot.reset();
	r.shadow = *s.cur;
	bind(s, h, *s.cur);
      }
    } else if (s.object) {
      r.shadow.reset();
      r.snapshot = *s.object;
      r.generation = s.generation;
    }
  }
}

/* what a write open that has not written reads:  its handle's content,
 * after a removal what it opened (D6 builds from it) */
std::optional<std::string> what_read(const Handle& hd)
{
  for (const auto& [o, r] : hd.opens) {
    if (r.writer && r.snapshot) {
      return r.snapshot;
    }
  }
  return std::nullopt;
}

/* the handle's first write or truncate builds its session */
ShadowId construct(State& s, HandleId h)
{
  auto& hd = s.handles[h];
  return join(s, h, what_read(hd));
}

/* drop what a handle holding no opens no longer sees, but its kept
 * binding */
void tidy(State& s, HandleId h)
{
  auto it = s.handles.find(h);
  if (it == s.handles.end()) {
    return;
  }
  auto& hd = it->second;
  if (!hd.opens.empty() || hd.writing) {
    return;
  }
  std::erase_if(hd.bindings, [&](const auto& kv) {
    return !hd.kept || kv.first != *hd.kept;
  });
  if (!hd.kept) {
    s.handles.erase(it);
  }
}

/* the last writer left:  a publish of every write, or of a creation;
 * otherwise the session ends with nothing published */
void finish(State& s, ShadowId id)
{
  auto& sh = s.shadows.at(id);
  const bool current = s.cur && *s.cur == id;
  if (sh.written || (sh.created && current)) {
    s.object = sh.data;
    ++s.generation;
  }
  sh.ended = true;
  if (current) {
    s.cur.reset();
  }
  std::vector<HandleId> released;
  for (auto& [h, hd] : s.handles) {
    if (hd.kept && *hd.kept == id) {
      hd.kept.reset();
      released.push_back(h);
    }
  }
  for (HandleId h : released) {
    tidy(s, h);
  }
}

/* the handle's leave of its write session:  its size report, then the
 * publish if it was the last writer;  otherwise its handle stays bound
 * to the shadow (C8 (b)) */
void leave(State& s, HandleId h)
{
  auto& hd = s.handles.at(h);
  if (!hd.writing) {
    return;				// never written:  no session (§4.1)
  }
  const ShadowId id = *hd.writing;
  hd.writing.reset();
  auto& sh = s.shadows.at(id);
  sh.writers.erase(h);
  auto& b = hd.bindings.at(id);
  if (b.wrote) {
    sh.reported = {std::max(sh.reported.lo, b.size.lo),
		   std::max(sh.reported.hi, b.size.hi)};
    sh.reported_any = true;
    b.wrote = false;
  }
  if (sh.writers.empty()) {
    finish(s, id);
  } else {
    hd.kept = id;
  }
}

/* ftruncate():  the chunks, then fsio_truncate's exact size */
void truncate_in(State& s, HandleId h, ShadowId id, uint64_t n)
{
  auto& sh = s.shadows.at(id);
  sh.data.resize(n, '\0');
  sh.written = true;
  sh.reported = {n, n};
  sh.reported_any = true;
  for (auto& [g, hd] : s.handles) {
    auto it = hd.bindings.find(id);
    if (it == hd.bindings.end()) {
      continue;
    }
    auto& b = it->second;
    if (g == h) {
      b.must.resize(n, '\0');
      if (b.extra.size() > n) {
	b.extra.resize(n);
      }
      b.size = {n, n};
      b.wrote = true;
    } else {
      const uint64_t end = std::max<uint64_t>(b.size.hi, b.must.size());
      for (uint64_t i = n; i < end; ++i) {
	allow(b.extra, i, '\0');
      }
      b.size.lo = std::min(b.size.lo, n);
      b.size.hi = std::max(b.size.hi, n);
    }
  }
}

bool apply_open(State& s, const Open& e)
{
  if (auto it = s.handles.find(e.handle);
      it != s.handles.end() && it->second.opens.count(e.open)) {
    return false;
  }
  /* §3.1 step 1, R6:  a new open of a name that is gone fails, the
   * opens in progress notwithstanding */
  if (!e.create && !exists(s)) {
    return false;
  }
  /* a creation's shadow is built at its join (§3.1 step 0);  a write
   * open joins the current shadow as a writer, as `fsio_join` binds it
   * (§3.1);  any other write open reads what a read open would until its
   * first write */
  if (e.writer && (!exists(s) || e.trunc || s.cur ||
		   s.handles[e.handle].writing)) {
    const bool creation = !exists(s);
    const ShadowId id = join(s, e.handle, std::nullopt, creation);
    if (creation) {
      s.handles[e.handle].removed = false;	// they are held (G9)
    }
    s.handles[e.handle].opens[e.open] = OpenRec{true, std::nullopt, id};
    if (e.trunc) {
      truncate_in(s, e.handle, id, 0);
    }
    return true;
  }
  auto& hd = s.handles[e.handle];
  OpenRec r;
  r.writer = e.writer;
  if (hd.writing) {
    r.shadow = *hd.writing;
  } else if (hd.kept) {
    r.shadow = *hd.kept;
  } else if (const auto w =
	     std::find_if(hd.opens.begin(), hd.opens.end(),
			  [](const auto& kv) { return kv.second.writer; });
	     w != hd.opens.end()) {
    /* W12:  a handle with a writer keeps its one binding:  a new open
     * shares a write open's that has not written (§4.1);  a read open
     * first moves it to the view, as a new open would (rule 6,
     * 2026-12-05) */
    if (!e.writer) {
      follow_view(s, e.handle, false);
    }
    r.snapshot = w->second.snapshot;
    r.shadow = w->second.shadow;
    r.generation = w->second.generation;
  } else if (s.cur && (!s.object || live(s))) {
    /* a creation's shadow (§3.1 step 1), or the session with data
     * written, the one mutable view a new open joins (D4) */
    r.shadow = *s.cur;
    for (auto& [o, other] : hd.opens) {
      other.snapshot.reset();
      other.shadow = *s.cur;		// a handle has one binding
    }
  } else if (s.object) {
    hd.removed = false;			// re-created:  the readers move (D2)
    r.snapshot = *s.object;
    r.generation = s.generation;
    /* W12, R6:  a handle has one binding;  a read open with no writer on
     * it moves its readers to the published content */
    for (auto& [o, other] : hd.opens) {
      other.snapshot = *s.object;
      other.shadow.reset();
      other.generation = s.generation;
    }
  } else {
    tidy(s, e.handle);
    return false;
  }
  if (r.shadow) {
    bind(s, e.handle, *r.shadow);
  }
  hd.opens[e.open] = std::move(r);
  return true;
}

bool apply_write(State& s, const Write& e)
{
  auto it = s.handles.find(e.handle);
  if (it == s.handles.end() || !has_writer(it->second)) {
    return false;
  }
  const ShadowId id = construct(s, e.handle);
  auto& sh = s.shadows.at(id);
  put(sh.data, e.off, e.bytes);
  sh.written = true;
  const uint64_t end = e.off + e.bytes.size();
  for (auto& [g, hd] : s.handles) {
    auto bt = hd.bindings.find(id);
    if (bt == hd.bindings.end()) {
      continue;
    }
    auto& b = bt->second;
    if (g == e.handle) {
      put(b.must, e.off, e.bytes);
      for (uint64_t i = e.off; i < end && i < b.extra.size(); ++i) {
	b.extra[i].clear();
      }
      b.size.lo = std::max(b.size.lo, end);
      b.size.hi = std::max(b.size.hi, b.size.lo);
      b.wrote = true;
    } else {
      for (uint64_t i = e.off; i < end; ++i) {
	allow(b.extra, i, e.bytes[i - e.off]);
      }
    }
    b.size.hi = std::max<uint64_t>(b.size.hi, sh.data.size());
  }
  return true;
}

bool apply_truncate(State& s, const Truncate& e)
{
  const bool writing = s.handles.count(e.handle) &&
    has_writer(s.handles.at(e.handle));
  if (writing) {
    truncate_in(s, e.handle, construct(s, e.handle), e.size);
    return true;
  }
  if (!s.cur && !s.object) {
    return false;
  }
  const ShadowId id = join(s, e.handle);
  truncate_in(s, e.handle, id, e.size);
  leave(s, e.handle);
  tidy(s, e.handle);
  return true;
}

bool apply_getattr(State& s, const Getattr& e)
{
  auto it = s.handles.find(e.handle);
  /* rule 7:  on a gateway that does not write, or whose writer has not
   * written (rule 6, 2026-12-05);  a write open that has written never
   * moves.  After a removal the readers keep their content until the
   * name is re-created or a session with data written is the view, which
   * the gateway learns here (rule 8, D2) */
  if (it == s.handles.end() || it->second.writing) {
    return true;
  }
  follow_view(s, e.handle, !e.notified);
  return true;
}

bool apply_close(State& s, const Close& e)
{
  auto it = s.handles.find(e.handle);
  if (it == s.handles.end()) {
    return false;
  }
  auto& hd = it->second;
  auto ot = hd.opens.find(e.open);
  if (ot == hd.opens.end()) {
    return false;
  }
  const bool writer = ot->second.writer;
  hd.opens.erase(ot);
  if (writer && std::none_of(hd.opens.begin(), hd.opens.end(),
			     [](const auto& kv) { return kv.second.writer; })) {
    leave(s, e.handle);
  }
  tidy(s, e.handle);
  return true;
}

} // anonymous namespace

bool admits(const Expect& e, std::string_view got)
{
  if (!e.size.has(got.size())) {
    return false;
  }
  for (size_t i = 0; i < got.size(); ++i) {
    const char m = i < e.must.size() ? e.must[i] : '\0';
    if (got[i] != m && (i >= e.extra.size() ||
			e.extra[i].find(got[i]) == std::string::npos)) {
      return false;
    }
  }
  return true;
}

std::string explain(const Expect& e, std::string_view got)
{
  if (!e.size.has(got.size())) {
    return "length " + std::to_string(got.size()) + ", expected " +
      std::to_string(e.size.lo) + ".." + std::to_string(e.size.hi);
  }
  for (size_t i = 0; i < got.size(); ++i) {
    const char m = i < e.must.size() ? e.must[i] : '\0';
    if (got[i] != m && (i >= e.extra.size() ||
			e.extra[i].find(got[i]) == std::string::npos)) {
      return "byte " + std::to_string(i) + " is " +
	std::to_string(uint8_t(got[i])) + ", expected " +
	std::to_string(uint8_t(m)) +
	(i < e.extra.size() && !e.extra[i].empty() ?
	 " or one of " + std::to_string(e.extra[i].size()) + " others" : "");
    }
  }
  return "admitted";
}

bool exists(const State& s)
{
  return s.object ||
    (s.cur && (s.shadows.at(*s.cur).created || live(s)));
}

bool apply(State& s, const Event& e)
{
  return std::visit(overloaded{
    [&](const Open& o) { return apply_open(s, o); },
    [&](const Write& w) { return apply_write(s, w); },
    [&](const Truncate& t) { return apply_truncate(s, t); },
    [&](const Close& c) { return apply_close(s, c); },
    /* an S3 write ends the generation, but a session with data written
     * carries into the next, the name's view (D6) */
    [&](const S3Put& p) {
      s.object = p.bytes;
      ++s.generation;
      if (!live(s)) {
	s.cur.reset();
      }
      return true;
    },
    [&](const S3Delete&) {
      s.object.reset();
      ++s.generation;
      if (live(s)) {
	return true;			// the session is the name (D6)
      }
      s.cur.reset();
      for (auto& [h, hd] : s.handles) {
	if (!hd.opens.empty()) {
	  hd.removed = true;
	}
      }
      return true;
    },
    [&](const S3CopySelf&) {
      if (!s.object) {
	return false;
      }
      ++s.generation;
      if (!live(s)) {
	s.cur.reset();
      }
      return true;
    },
    [&](const Getattr& g) { return apply_getattr(s, g); },
  }, e);
}

std::optional<Expect> read(const State& s, HandleId h, OpenId o)
{
  auto it = s.handles.find(h);
  if (it == s.handles.end()) {
    return std::nullopt;
  }
  auto ot = it->second.opens.find(o);
  if (ot == it->second.opens.end()) {
    return std::nullopt;
  }
  const auto& r = ot->second;
  if (r.snapshot) {
    return Expect{{r.snapshot->size(), r.snapshot->size()}, *r.snapshot, {}};
  }
  const auto& b = it->second.bindings.at(*r.shadow);
  return Expect{b.size, b.must, b.extra};
}

std::optional<Range> getattr(const State& s, HandleId h)
{
  if (auto it = s.handles.find(h); it != s.handles.end()) {
    const auto& hd = it->second;
    if (hd.writing) {
      return hd.bindings.at(*hd.writing).size;
    }
    if (hd.kept) {
      return hd.bindings.at(*hd.kept).size;
    }
    /* a write open that has not written:  what it reads, until its first
     * write moves it (rule 13, D4) */
    for (const auto& [o, r] : hd.opens) {
      if (r.writer && r.snapshot) {
	return Range{r.snapshot->size(), r.snapshot->size()};
      }
      if (r.writer && r.shadow) {
	return hd.bindings.at(*r.shadow).size;
      }
    }
    /* the name gone with the handle's readers still bound:  what they
     * read, as after an unlink (R6, as clarified 2026-12-02;  round 25
     * client 3:  ESTALE would break the reader's open) */
    if (!exists(s)) {
      for (const auto& [o, r] : hd.opens) {
	if (r.snapshot) {
	  return Range{r.snapshot->size(), r.snapshot->size()};
	}
	if (r.shadow) {
	  return hd.bindings.at(*r.shadow).size;
	}
      }
    }
  }
  if (s.cur) {
    const auto& sh = s.shadows.at(*s.cur);
    if (sh.reported_any || !s.object) {
      return sh.reported;
    }
  }
  if (s.object) {
    return Range{s.object->size(), s.object->size()};
  }
  return std::nullopt;
}

std::optional<std::string> s3_get(const State& s)
{
  return s.object;
}

} // namespace fsio::oracle::content
