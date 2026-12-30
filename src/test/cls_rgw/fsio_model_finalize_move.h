// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_FINALIZE_MOVE=1:  a fenced finalize that runs with a live writer (FSIO on
 * RADOS §3.7, §4.3a 1.6a;  DECISIONS 2026-12-29, "(R-13)").  On its own, on a
 * head of the class's, by the class's own calls.
 *
 * One file, one session, its shadow of two chunks of two slots each.  Gateways
 * A and C write it.  A is declared dead, with a write to chunk 0 and a truncate's
 * cut of chunk 1 that RADOS has yet to apply, which it may at any time.  A
 * finalizer fences each chunk and clones it to the new shadow, C writing
 * throughout, finishing A's truncate or closing;  the finalizer may crash and
 * another carry on (FSIO_MODEL_FINALIZE_MOVE_CRASHES, 1), and a chunk's op may
 * have no reply in time (FSIO_MODEL_FINALIZE_MOVE_TIMEOUT, 1).  A's client
 * reclaims at B, and writes the slot A's write is for.
 *
 * FSIO_MODEL_FINALIZE_MOVE_READER adds one that reads chunk 0, twice:  1, on
 * C's own gateway;  2, on another, D, that has the file open since before;  3,
 * on a third, which opens it at any time.  A read is refused by the fence;  the head
 * read then, the finalize under way, the old shadow is read, which nobody can
 * write, nor the new;  done, the gateway moves its opens to the new shadow and
 * reads there.  A shadow goes once nothing is counted on it, and a chunk not
 * there is read as zeros.
 *
 * Checked, at every read:  it returns what was told written before it began (the
 * one NFS view), never the published content while the session lasts.
 * Checked, while no finalize is under way:
 *  - what a client was told is written is there, unless a truncate then still
 *    to come has cut it;  A's client's, whatever of A's lands after;
 *  - a chunk has what it had, no slot of it lost;
 * and at every state:
 *  - what is published does not change, and no writer has it open;
 *  - a close that succeeded, the last writer's, has published.
 *
 * Limits:  C does not fail;  one write of C's to each chunk;  a file unversioned. */

namespace finalize_move {

using u8 = uint8_t;

struct Cfg {
  bool on = false;
  int crashes = 1, timeout = 1, reader = 0;
} conf;

constexpr cls_rgw_fsio_handle A{1, 1}, C{2, 1}, B{3, 1}, D{7, 1};

struct Obj {
  bool there = false, fenced = false;
  std::array<u8, 2> slot{};
  u8 cut = 0;			// the truncate that last cut it
};

struct State {
  cls_rgw_fsio_head head;
  std::array<cls_rgw_fsio_id, 2> cs;	// the session's shadow, the finalize's
  std::array<std::array<Obj, 2>, 2> obj;	// by shadow, chunk
  std::array<Obj, 2> rec;		// its record;  slot 0, a truncate's intent
  bool a_write = true, a_cut = true;	// A's, not applied yet
  /* the finalizer */
  u8 fin = 4;
  bool started = false, over = false;
  std::array<u8, 3> chunk{};	// each chunk's and the record's:  1 fenced, 2 cloned
  int crashes = 0, timeouts = 0;
  /* C */
  u8 c_cs = 0;			// the shadow it knows
  std::array<u8, 2> c_write{};	// to each chunk:  1 sent, 2 refused, 3 told
				// written, 4 told an error
  u8 c_trunc = 0;		// finishing the truncate:  1 its cut sent, 2 done sent
  u8 c_closed = 0;		// 2, with an error
  /* A's client, at B */
  u8 b = 0;			// 1 its open reclaimed, 2 its write sent, 3 told
				// written, 4 its file published before
  u8 b_cs = 0;
  uint64_t seq = 10;
  /* the reader:  the shadow it reads, and its read:  1 sent, 2 refused by the
   * fence */
  bool r_open = false;
  u8 r_cs = 0, r_read = 0;
  int reads = 0;
  std::array<u8, 2> r_floor{};	// ghost:  what was told written as it began
  /* ghosts */
  bool cut_ever = false;	// the truncate has cut chunk 1
  bool c1_stays = false;	// C's write to it came after
  bool c_last = false;		// C closed as the last writer
  std::optional<std::array<std::array<u8, 2>, 2>> published;

  void key(ceph::buffer::list& bl) const;
  std::string show() const;
};

using Viol = std::optional<std::string>;

void State::key(ceph::buffer::list& bl) const
{
  using ceph::encode;
  auto o = [&bl](const Obj& x) {
    encode(x.there, bl); encode(x.fenced, bl); encode(x.slot[0], bl);
    encode(x.slot[1], bl); encode(x.cut, bl);
  };
  encode(head.hdr, bl); encode(head.opens, bl);
  for (const auto& s : obj) { for (const auto& x : s) { o(x); } }
  for (const auto& x : rec) { o(x); }
  encode(a_write, bl); encode(a_cut, bl); encode(fin, bl); encode(started, bl);
  encode(over, bl);
  for (auto x : chunk) { encode(x, bl); }
  encode(crashes, bl); encode(timeouts, bl); encode(c_cs, bl);
  for (auto x : c_write) { encode(x, bl); }
  encode(c_trunc, bl); encode(c_closed, bl); encode(b, bl); encode(b_cs, bl);
  encode(cut_ever, bl); encode(c1_stays, bl); encode(c_last, bl);
  encode(r_open, bl); encode(r_cs, bl); encode(r_read, bl); encode(reads, bl);
  encode(r_floor[0], bl); encode(r_floor[1], bl); encode(published.has_value(), bl);
}

std::string State::show() const
{
  std::string s;
  for (int i : {0, 1}) {
    for (int c : {0, 1}) {
      const auto& x = obj[i][c];
      s += fmt::format(" S{}.{}:{}", i, c, !x.there ? std::string("-") :
		       fmt::format("{}{}{}", x.slot[0], x.slot[1],
				   x.fenced ? "f" : ""));
    }
  }
  return s;
}

cls_rgw_fsio_chunk_set* entry(State& s, int i)
{
  return s.head.hdr && s.cs[i].counter ? s.head.hdr->find(s.cs[i]) : nullptr;
}

bool finalizing(const State& s)
{
  return s.head.hdr && !s.head.hdr->fenced_finalizes.empty();
}

bool timed_out(const State& s)
{
  return finalizing(s) && s.head.hdr->fenced_finalizes.front().timed_out;
}

/* the shadow the session is, none while a finalize moves it */
std::optional<int> current(const State& s)
{
  if (finalizing(s)) {
    return std::nullopt;
  }
  return s.cs[1].counter ? 1 : 0;
}

uint32_t writers(const State& s)
{
  uint32_t n = 0;
  for (const auto& c : s.cs) {
    if (c.counter) {
      n += s.head.bound(c).writers;
    }
  }
  return n;
}

bool writes(const State& s, const cls_rgw_fsio_handle& g)
{
  const auto o = s.head.opens.find(g.incarnation);
  if (o == s.head.opens.end()) {
    return false;
  }
  const auto h = o->second.handles.find(g.handle);
  return h != o->second.handles.end() &&
    std::any_of(h->second.chunk_sets.begin(), h->second.chunk_sets.end(),
		[](const auto& c) { return c.second.writers > 0; });
}

bool a_writes(const State& s)
{
  return writes(s, A);
}

fsio::expired_t dead(const State& s)
{
  fsio::expired_t e;
  e.add_declared(A.incarnation);
  if (s.fin > 4) {
    e.add_declared(4);
  }
  return e;
}

Viol check_state(const State& s)
{
  if (const auto cur = current(s); cur && !s.published) {
    const auto& o = s.obj[*cur];
    if (!o[0].slot[0]) {
      return std::string("chunk 0 has lost what it had");
    }
    if (s.b == 3 && o[0].slot[0] != 3) {
      return std::string("A's client's write at B is overwritten by A's");
    }
    if (s.c_write[0] == 3 && o[0].slot[1] != 4) {
      return std::string("C's write to chunk 0 is lost");
    }
    if (s.c_write[1] == 3 && s.c1_stays && o[1].slot[1] != 6) {
      return std::string("C's write to chunk 1, made after the truncate cut it, "
			 "is lost");
    }
  }
  if (s.published) {
    const auto& o = s.obj[s.cs[1].counter ? 1 : 0];
    for (int c : {0, 1}) {
      if (o[c].slot != (*s.published)[c]) {
	return fmt::format("chunk {} of what is published has changed", c);
      }
    }
    if (writers(s)) {
      return std::string("published with a writer that has not closed");
    }
  }
  if (s.c_last && !s.published) {
    return std::string("the last writer's close succeeded, nothing published");
  }
  return std::nullopt;
}

/* a shadow nothing is counted on any more:  its chunks collected */
void collect(State& s, const std::optional<cls_rgw_fsio_id>& drained)
{
  if (drained && *drained == s.cs[0] && s.cs[1].counter) {
    s.obj[0] = {};
  }
}

/* a gateway moves its opens to the new shadow */
Viol move_to_new(State& s, const cls_rgw_fsio_handle& g, uint32_t readers)
{
  if (s.published && readers) {
    /* nothing left to rebind to, perhaps:  it opens the content published, and
     * leaves the shadow */
    fsio::join_in in{g, ++s.seq, false, 1, 10, dead(s)};
    fsio::join_out jo;
    fsio::leave_out lo;
    cls_rgw_fsio_effects fx;
    if (int r = fsio::join(s.head, in, jo, fx); r < 0) {
      return fmt::format("{}'s open of the published content returned {}",
			 g.incarnation, r);
    }
    if (int r = fsio::leave(s.head, g, ++s.seq, s.cs[0], false, dead(s), lo, fx);
	r < 0) {
      return fmt::format("{}'s leave of the old shadow returned {}",
			 g.incarnation, r);
    }
    collect(s, lo.drained);
    return std::nullopt;
  }
  fsio::rebind_out out;
  if (int r = fsio::rebind(s.head, g, ++s.seq, s.cs[0], s.cs[1], readers, &out);
      r < 0) {
    return fmt::format("{}'s fsio_rebind to the new shadow returned {}",
		       g.incarnation, r);
  }
  collect(s, out.drained);
  return std::nullopt;
}

/* C's, its writer's and its reader's together */
Viol c_moves(State& s)
{
  if (s.c_cs == 1) {
    return std::nullopt;
  }
  s.c_cs = 1;
  return FSIO_SKIP_CHECK(MOVED_WRITER_HOLDS_OLD_SHADOW) ? std::nullopt :
    move_to_new(s, C, 0);
}

Viol publish(State& s, const cls_rgw_fsio_handle& by)
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.r = cls_rgw_fsio_id{1000, 0};
  in.caller = by;
  const int i = s.cs[1].counter ? 1 : 0;
  in.shadow = s.cs[i];
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  if (int r = fsio::replace_head(s.head, in, out, fx); r < 0) {
    return fmt::format("{}'s publish returned {}", by.incarnation, r);
  }
  s.published = {{s.obj[i][0].slot, s.obj[i][1].slot}};
  collect(s, out.drained);
  return std::nullopt;
}

/* a cut of chunk 1 by truncate 1 */
bool cut(State& s, int i)
{
  auto& o = s.obj[i][1];
  if (o.fenced || !o.there) {		// collected:  as above
    return false;
  }
  if (fsio::cut_applies(o.cut, 1)) {
    o.slot = {};
    o.cut = 1;
    if (!s.cut_ever) {
      s.cut_ever = true;
      s.c1_stays = false;		// it was still to come:  no loss
    }
  }
  return true;
}

using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

void actions(const State& s0, const Add& add0)
{
  auto add = [&](std::string what, Run f, bool failure = false) {
    add0(std::move(what), [f = std::move(f)](State& s) -> Viol {
      if (auto v = f(s)) {
	return v;
      }
      return check_state(s);
    }, failure);
  };
  /* A's, which RADOS applies when it does */
  if (s0.a_write) {
    add("an OSD applies A's write to chunk 0", [](State& s) -> Viol {
      s.a_write = false;
      if (!s.obj[0][0].fenced && s.obj[0][0].there) {
	s.obj[0][0].slot[0] = 2;	// collected:  an object nobody reads
      }
      return std::nullopt;
    });
  }
  if (s0.a_cut) {
    add("an OSD applies A's cut of chunk 1", [](State& s) -> Viol {
      s.a_cut = false;
      (void)cut(s, 0);
      return std::nullopt;
    });
  }
  /* the finalizer */
  if (!s0.over && !s0.started && (a_writes(s0) || finalizing(s0))) {
    add(fmt::format("finalizer {} fences A, moves C", s0.fin),
	[](State& s) -> Viol {
      cls_rgw_fsio_id to;
      if (int r = fsio::fenced_finalize(s.head, {s.fin, 0}, s.cs[0], dead(s),
					to); r < 0) {
	return fmt::format("fsio_fenced_finalize returned {}", r);
      }
      s.cs[1] = to;
      s.started = true;
      s.chunk = {};
      return std::nullopt;
    });
  }
  if (s0.started) {
    for (int c : {0, 1, 2}) {
      static const char* what[] = {"chunk 0", "chunk 1", "the record"};
      if (s0.chunk[c] == 0) {
	add(fmt::format("the finalizer fences {}", what[c]), [c](State& s) -> Viol {
	  (c < 2 ? s.obj[0][c] : s.rec[0]).fenced = true;
	  s.chunk[c] = 1;
	  return std::nullopt;
	});
      } else if (s0.chunk[c] == 1) {
	add(fmt::format("the finalizer clones {}", what[c]), [c](State& s) -> Viol {
	  auto& to = c < 2 ? s.obj[1][c] : s.rec[1];
	  if (!to.there) {		// EEXIST, cloned before
	    to = c < 2 ? s.obj[0][c] : s.rec[0];
	    to.fenced = false;
	    if (FSIO_SKIP_CHECK(RECLONE_KEEPS_CUT)) {
	      to.cut = 0;
	    }
	  }
	  s.chunk[c] = 2;
	  return std::nullopt;
	});
      }
    }
    if (std::all_of(s0.chunk.begin(), s0.chunk.end(),
		    [](u8 x) { return x == 2; })) {
      add("the finalizer is done", [](State& s) -> Viol {
	bool pub = false;
	std::optional<cls_rgw_fsio_id> drained;
	cls_rgw_fsio_effects fx;
	if (int r = fsio::finalize_done(s.head, {s.fin, 0}, s.cs[1], pub, drained,
					fx); r < 0) {
	  return fmt::format("fsio_finalize_done returned {}", r);
	}
	s.started = false;
	s.over = true;
	if (!pub) {
	  collect(s, drained);
	}
	if (pub || FSIO_SKIP_CHECK(MOVED_WRITER_NOT_PUBLISHED)) {
	  if (!pub) {			// published whoever has it open
	    auto* e = entry(s, 1);
	    e->state = cls_rgw_fsio_cs_state::PUBLISHING;
	    e->publishing.emplace();
	    e->publishing->publisher = {s.fin, 0};
	  }
	  return publish(s, {s.fin, 0});
	}
	return std::nullopt;
      });
    }
    if (s0.crashes < conf.crashes) {
      add("the finalizer dies, another takes over", [](State& s) -> Viol {
	++s.crashes;
	++s.fin;
	s.started = false;
	return std::nullopt;
      }, true);
    }
    if (s0.timeouts < conf.timeout) {
      add("a chunk does not answer the finalizer in time", [](State& s) -> Viol {
	++s.timeouts;
	if (int r = fsio::finalize_timed_out(s.head, {s.fin, 0}, s.cs[1]); r < 0) {
	  return fmt::format("fsio_finalize_done, timed out, returned {}", r);
	}
	return std::nullopt;
      }, true);
    }
  }
  /* C's writes, one to each chunk:  refused by the fence, it reads the head */
  const bool c_open = !s0.c_closed;
  auto c_may_write = [&s0] {
    if (s0.c_cs == 1 || !s0.cs[1].counter) {
      return true;
    }
    return !finalizing(s0);
  };
  for (int c : {0, 1}) {
    const auto w = s0.c_write[c];
    if (w == 0 && c_open) {
      add(fmt::format("C writes chunk {}", c), [c](State& s) -> Viol {
	s.c_write[c] = 1;
	return std::nullopt;
      });
    } else if (w == 1) {
      add(fmt::format("C's write to chunk {} is applied", c), [c](State& s) -> Viol {
	auto& o = s.obj[s.c_cs][c];
	if (o.fenced) {
	  s.c_write[c] = 2;
	  return std::nullopt;
	}
	o.there = true;
	o.slot[1] = c ? 6 : 4;
	s.c_write[c] = 3;
	if (c) {
	  s.c1_stays = s.cut_ever;
	}
	return std::nullopt;
      });
    } else if (w == 2) {
      if (c_may_write() || FSIO_SKIP_CHECK(MOVED_WRITER_WAITS_FOR_READY)) {
	add(fmt::format("C sends its write to chunk {} again", c),
	    [c](State& s) -> Viol {
	  s.c_write[c] = 1;
	  if (FSIO_SKIP_CHECK(MOVED_WRITER_WAITS_FOR_READY) && finalizing(s)) {
	    s.c_cs = 1;
	    return std::nullopt;
	  }
	  return c_moves(s);
	});
      } else if (timed_out(s0)) {
	add(fmt::format("C's write to chunk {} gets an error", c),
	    [c](State& s) -> Viol {
	  s.c_write[c] = 4;
	  return std::nullopt;
	});
      }
    }
  }
  /* and it finishes A's truncate, at a barrier of its own */
  if (c_open && s0.c_trunc == 0 && c_may_write() &&
      s0.rec[s0.cs[1].counter ? 1 : s0.c_cs].slot[0]) {
    add("C finishes A's truncate:  sends its cut", [](State& s) -> Viol {
      s.c_trunc = 1;
      return s.cs[1].counter ? c_moves(s) : std::nullopt;
    });
  } else if (s0.c_trunc == 1) {
    add("C's cut of chunk 1 is applied", [](State& s) -> Viol {
      s.c_trunc = cut(s, s.c_cs) ? 2 : 0;
      return std::nullopt;
    });
  } else if (s0.c_trunc == 2) {
    add("C records the truncate done", [](State& s) -> Viol {
      auto& r = s.rec[s.c_cs];
      if (!r.fenced) {
	r.slot[0] = 0;
      }
      s.c_trunc = 0;
      return std::nullopt;
    });
  }
  if (c_open && !s0.c_trunc && !(conf.reader == 1 && s0.r_read) &&
      s0.c_write[0] != 1 && s0.c_write[1] != 1 &&
      s0.c_write[0] != 2 && s0.c_write[1] != 2) {
    add("C closes", [](State& s) -> Viol {
      const bool out_of_time = timed_out(s);
      fsio::leave_out out;
      cls_rgw_fsio_effects fx;
      const auto was = s.head;
      const int r = fsio::leave(s.head, C, ++s.seq, s.cs[s.c_cs], true, dead(s),
				out, fx);
      if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	s.head = was;
	--s.seq;
	return std::nullopt;		// told to try again
      }
      if (r < 0) {
	return fmt::format("C's close returned {}", r);
      }
      s.c_closed = out_of_time ? 2 : 1;
      s.c_last = !out_of_time && (out.publishing || !writers(s));
      if (conf.reader == 1) {
	s.r_open = false;
      }
      collect(s, out.drained);
      return out.publishing ? publish(s, C) : std::nullopt;
    });
  }
  /* the reader */
  if (conf.reader == 3 && !s0.r_open && !s0.reads) {
    add("D opens the file to read", [](State& s) -> Viol {
      fsio::join_in in{D, ++s.seq, false, 1, 10, dead(s)};
      fsio::join_out out;
      cls_rgw_fsio_effects fx;
      const auto was = s.head;
      const int r = fsio::join(s.head, in, out, fx);
      if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	s.head = was;
	--s.seq;
	return std::nullopt;
      }
      if (r < 0) {
	return fmt::format("D's open returned {}", r);
      }
      if (!s.published && out.bound != s.cs[0] && out.bound != s.cs[1]) {
	return std::string("a new open finds the published content, not the "
			   "session");
      }
      s.r_open = true;
      s.r_cs = s.published ? s.cs[1].counter > 0 :
	s.cs[1].counter && out.bound == s.cs[1];
      return std::nullopt;
    });
  }
  const auto r_at = [](const State& s) { return conf.reader == 1 ? s.c_cs : s.r_cs; };
  if (s0.r_open && !s0.r_read && s0.reads < 2) {
    add("a read is sent", [](State& s) -> Viol {
      s.r_read = 1;
      ++s.reads;
      s.r_floor = {u8(s.b == 3 ? 3 : 1), u8(s.c_write[0] == 3 ? 4 : 0)};
      return std::nullopt;
    });
  }
  auto serve = [](State& s, int i) -> Viol {
    const auto& o = s.obj[i][0];
    s.r_read = 0;
    for (int k : {0, 1}) {
      if (o.slot[k] < s.r_floor[k]) {
	return fmt::format("a read of S{} returns {}{}, told written before it "
			   "{}{}", i, o.slot[0], o.slot[1], s.r_floor[0],
			   s.r_floor[1]);
      }
    }
    return std::nullopt;
  };
  if (s0.r_read == 1) {
    add("the OSD answers the read", [r_at, serve](State& s) -> Viol {
      const int i = r_at(s);
      if (s.obj[i][0].fenced && !FSIO_SKIP_CHECK(READ_CHECKS_FENCE)) {
	s.r_read = 2;
	return std::nullopt;
      }
      return serve(s, i);
    });
  } else if (s0.r_read == 2) {
    add("refused by the fence, its gateway reads the head",
	[serve](State& s) -> Viol {
      if (finalizing(s)) {
	return serve(s, 0);		// the current one still
      }
      s.r_read = 1;
      if (conf.reader == 1) {
	return c_moves(s);
      }
      s.r_cs = 1;
      return move_to_new(s, D, 1);
    });
  }
  /* A's client reclaims at B, A declared dead */
  if (s0.b == 0 && (FSIO_SKIP_CHECK(FINALIZE_BEFORE_RECLAIM) ||
		    (!a_writes(s0) && !finalizing(s0)))) {
    add("A's client reclaims at B", [](State& s) -> Viol {
      fsio::join_in in{B, ++s.seq, true, 1, 10, dead(s)};
      in.reclaim_client = "k";
      fsio::join_out out;
      cls_rgw_fsio_effects fx;
      const auto was = s.head;
      const int r = fsio::join(s.head, in, out, fx);
      if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	s.head = was;
	--s.seq;
	return std::nullopt;
      }
      if (r < 0) {
	return fmt::format("the reclaim returned {}", r);
      }
      const auto* e = s.head.hdr->find(out.bound);
      s.b = e && e->is_shadow() ? 1 : 4;
      s.b_cs = s.cs[1].counter && out.bound == s.cs[1] ? 1 : 0;
      if (s.b == 4) {			// published:  its next session another
	fsio::leave_out lo;
	(void)fsio::leave(s.head, B, ++s.seq, out.bound, true, dead(s), lo, fx);
      }
      return std::nullopt;
    });
  }
  if (s0.b == 1) {
    add("A's client writes chunk 0 at B", [](State& s) -> Viol {
      s.b = 2;
      return std::nullopt;
    });
  } else if (s0.b == 2) {
    add("its write at B is applied", [](State& s) -> Viol {
      auto& o = s.obj[s.b_cs][0];
      if (o.fenced) {
	return std::string("A's client's write at B is refused by a fence");
      }
      o.slot[0] = 3;
      s.b = 3;
      return std::nullopt;
    });
  } else if (s0.b == 3 && writes(s0, B)) {
    add("A's client closes at B", [](State& s) -> Viol {
      fsio::leave_out out;
      cls_rgw_fsio_effects fx;
      if (int r = fsio::leave(s.head, B, ++s.seq, s.cs[s.b_cs], true, dead(s),
			      out, fx); r < 0) {
	return fmt::format("B's close returned {}", r);
      }
      return out.publishing ? publish(s, B) : std::nullopt;
    });
  }
}

Viol check_end(const State& s)
{
  if (finalizing(s)) {
    return std::string("a finalize never done");
  }
  if (!s.published) {
    return std::string("nothing published at the end");
  }
  return std::nullopt;
}

State initial()
{
  State s;
  auto& h = s.head;
  h.exists = true;
  h.id_tag = "t0";
  h.lineage_tag = "l0";
  h.manifest.append("C0");
  cls_rgw_fsio_effects fx;
  auto must = [](int r, const char* what) {
    if (r < 0) {
      ADD_FAILURE() << what << ":  " << r;
    }
  };
  fsio::join_out out;
  must(fsio::join(h, {A, 1, true, 1, 10, {}}, out, fx), "A's join");
  fsio::construct_out co;
  must(fsio::construct(h, {A, 2, out.bound, {}, false}, co, fx), "A's construct");
  must(fsio::ready(h, A, co.bound, {{0, 1}}), "A's ready");
  s.cs[0] = co.bound;
  must(fsio::join(h, {C, 1, true, 1, 10, {}}, out, fx), "C's join");
  for (auto& o : s.obj[0]) {
    o.there = true;
    o.slot = {1, 0};
  }
  s.rec[0].there = true;
  s.rec[0].slot[0] = 1;			// A's truncate, under way
  s.r_open = conf.reader == 1 || conf.reader == 2;
  if (conf.reader == 2) {
    must(fsio::join(h, {D, 1, false, 1, 10, {}}, out, fx), "D's join");
    if (out.bound != s.cs[0]) {
      ADD_FAILURE() << "D's open does not find the session";
    }
  }
  return s;
}

} // namespace finalize_move
