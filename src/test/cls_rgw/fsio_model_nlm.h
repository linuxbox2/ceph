// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_NLM_RECLAIM=1:  an NLM client's reclaims at two gateways (the
 * locking design §9 and §4.5;  DECISIONS 2026-12-29).  On its own, as
 * fsio_model_openmove.h, but on a head of the class's, by the class's own
 * fsio_lockf and fsio_hold_for_reclaim.
 *
 * One file.  Client k held a lock on range 0 through gateway A, dead.  It
 * reclaims it at B or C, both alive, and may give up on one and ask the other
 * (FSIO_MODEL_NLM_MOVES, 2), its first request still on its way.  It may hold a
 * lock on range 1 it took at B itself.  A gateway answers a reclaim by who has
 * the range locked for the client, from the record as read:
 *  (a) this gateway:  granted;
 *  (b) A, its window open:  taken, in one write;
 *  (c) A, its window not open:  try again;
 *  (d) the other gateway, holding it for reclaim:  taken;
 *  (e) the other gateway otherwise:  try again, and it is left a note;
 *  (f) nobody:  NO_GRACE.
 * A write the class refuses is planned again from a new read.  Left a note, and
 * the client timed out there, a gateway holds its locks for reclaim;  without
 * one it may release them, another client wanting one.  A write's reply may be
 * lost (FSIO_MODEL_NLM_LOSSES), the write applied or not:  the record says.
 *
 * Checked:
 *  - the client is refused only if its time was over, or its lock released to
 *    another as a timed-out client's;
 *  - it is not told to wait for a lock that is there to take;
 *  - told at a gateway that it has the lock, it has it there;
 *  - the lock is at one gateway.
 *
 * Limits:  B and C do not fail;  what is held for reclaim is held until the
 * client's next reclaim, wherever;  the client asks again, so a wait that never
 * ends is not seen. */

namespace nlmreclaim {

using u8 = uint8_t;

struct Cfg {
  bool on = false;
  int losses = 1, moves = 2;
} conf;

constexpr uint64_t A = 1, B = 2, C = 3, RUNNER = 9;	// the window's

enum Window : u8 { NONE, OPEN, ENDED };

struct Gw {
  u8 busy = 0;			// a reclaim's write is out
  uint64_t from = 0;		// from whom
  bool held = false;		// a live gateway, that holds it for reclaim
  bool note = false;		// left here, for this gateway's locks of k's
  uint64_t seq = 0;
  std::string write;		// its call, encoded
};

struct State {
  cls_rgw_fsio_head head;
  u8 window = NONE;
  std::map<uint64_t, Gw> gws{{B, {}}, {C, {}}};
  uint64_t at = B;		// where k asks
  u8 told = 0;			// it has the lock, by its gateway's word
  u8 refused = 0;
  u8 lost_ok = 0;		// its time over, or released to another
  u8 own = 0;			// its own lock at B, asked for
  int moves = 0, losses = 0;

  void key(ceph::buffer::list& bl) const;
  std::string show() const;
};

using Viol = std::optional<std::string>;
using rgw::fsio::lock_op;
using rgw::fsio::lock_range;
using rgw::fsio::lock_type;

void State::key(ceph::buffer::list& bl) const
{
  using ceph::encode;
  encode(head.hdr, bl);
  encode(head.opens, bl);
  encode(head.lockf, bl);
  encode(window, bl);
  for (const auto& [i, g] : gws) {
    encode(g.busy, bl); encode(g.from, bl); encode(g.held, bl);
    encode(g.note, bl); encode(g.seq, bl); encode(g.write, bl);
  }
  encode(at, bl); encode(told, bl); encode(refused, bl); encode(lost_ok, bl);
  encode(own, bl); encode(moves, bl); encode(losses, bl);
}

char gname(uint64_t g) { return "-ABC"[g]; }

lock_range range(int r) { return {uint64_t(r) * 10, 10, false}; }

const rgw::fsio::lock_table& table(const State& s)
{
  static const rgw::fsio::lock_table none;
  return s.head.lockf ? s.head.lockf->table : none;
}

/* k's owner at `inc` that has the range, its row */
std::optional<rgw::fsio::lock_row> has(const State& s, uint64_t inc, int r)
{
  const auto [a, l] = range(r).posix_interval();
  for (const auto& [row, o] : table(s).owners()) {
    if (row.incarnation == inc && o.write.contains(a, l)) {
      return row;
    }
  }
  return std::nullopt;
}

bool holds_for_reclaim(const State& s, uint64_t inc)
{
  const auto o = s.head.opens.find(inc);
  return o != s.head.opens.end() &&
    o->second.held_for_reclaim.contains({"k", ""});
}

std::string State::show() const
{
  std::string s = fmt::format("window {}, k at {}", window, gname(at));
  for (const uint64_t g : {A, B, C}) {
    for (int r : {0, 1}) {
      if (has(*this, g, r)) {
	s += fmt::format("  {} has {}", gname(g), r);
      }
    }
    if (holds_for_reclaim(*this, g)) {
      s += fmt::format(" ({} holds k's)", gname(g));
    }
  }
  return s;
}

rgw::fsio::lock_client client(uint64_t inc)
{
  rgw::fsio::lock_client c;
  c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NLM);
  c.incarnation = inc;
  c.client = "k";
  return c;
}

/* locks range r at `inc`, and unlocks it at `from`'s row */
cls_rgw_fsio_lockf_delta lock_delta(const State& s, uint64_t inc, int r,
				    std::optional<rgw::fsio::lock_row> from)
{
  const auto& t = table(s);
  cls_rgw_fsio_lockf_delta d;
  std::optional<rgw::fsio::lock_row> crow, orow;
  for (const auto& [row, c] : t.clients) {
    if (row.incarnation == inc) {
      crow = row;
    }
  }
  for (const auto& [row, o] : t.owners()) {
    if (row.incarnation == inc) {
      orow = row;
    }
  }
  auto next = t.next_row(inc);
  if (!crow) {
    crow = next;
    ++next.n;
    d.add_clients[*crow] = client(inc);
  }
  if (!orow) {
    orow = next;
    d.add_owners[*orow] = {*crow, 0, 7, "o", false};
  }
  if (from) {
    d.lock_ops.push_back({lock_op::UNLOCK, *from, lock_type::READ, range(r)});
  }
  d.lock_ops.push_back({lock_op::LOCK, *orow, lock_type::WRITE, range(r)});
  return d;
}

int apply(State& s, const cls_rgw_fsio_lockf_op& op)
{
  const auto was = s.head;
  fsio::lockf_in in{op.incarnation, op.delta, op.waiting, op.queue, op.seq,
		    op.expired, op.earlier, op.reclaims_from, op.handles,
		    op.held_from};
  fsio::lockf_out out;
  cls_rgw_fsio_effects fx;
  const int r = fsio::lockf_apply(s.head, in, out, fx);
  if (r < 0) {
    s.head = was;
  }
  return r;
}

Viol answer(State& s, uint64_t gi, bool granted)
{
  if (s.at != gi) {
    return std::nullopt;		// nobody there to hear it
  }
  if (granted) {
    s.told = 1;
    return std::nullopt;
  }
  if (!s.lost_ok) {
    return fmt::format("k refused at {}, its time not over", gname(gi));
  }
  s.refused = 1;
  return std::nullopt;
}

/* the record read, and what is done about k's reclaim */
Viol decide(State& s, uint64_t gi)
{
  auto& g = s.gws.at(gi);
  const uint64_t other = gi == B ? C : B;
  g.busy = 0;
  if (has(s, gi, 0)) {					// (a)
    if (s.at == gi && holds_for_reclaim(s, gi)) {	// it is back
      cls_rgw_fsio_effects fx;
      (void)fsio::hold_for_reclaim(s.head, {gi, 1}, "k", "", false, fx);
    }
    return answer(s, gi, true);
  }
  const auto dead = s.window == ENDED ? std::nullopt : has(s, A, 0);
  if (FSIO_SKIP_CHECK(NLM_DEAD_FIRST) && (has(s, other, 0) || has(s, other, 1))) {
    if (dead && s.window == OPEN) {
      return fmt::format("k told to wait at {}, its lock there to take",
			 gname(gi));
    }
    return std::nullopt;
  }
  std::optional<rgw::fsio::lock_row> row;
  if (dead) {
    if (s.window != OPEN) {
      return std::nullopt;				// (c)
    }
    row = dead;						// (b)
    g.from = A;
    g.held = false;
  } else if (row = has(s, other, 0); row) {
    if (!holds_for_reclaim(s, other)) {			// (e)
      s.gws.at(other).note = true;
      return std::nullopt;
    }
    g.from = other;					// (d)
    g.held = true;
  } else {
    return answer(s, gi, false);			// (f)
  }
  cls_rgw_fsio_lockf_op op;
  op.incarnation = gi;
  op.delta = lock_delta(s, gi, 0, row);
  op.seq = ++g.seq;
  op.handles = {1};
  (g.held ? op.held_from : op.expired).insert(g.from);
  ceph::buffer::list bl;
  encode(op, bl);
  g.write = bl.to_str();
  g.busy = 1;
  return std::nullopt;
}

int land(State& s, uint64_t gi)
{
  cls_rgw_fsio_lockf_op op;
  ceph::buffer::list bl;
  bl.append(s.gws.at(gi).write);
  auto it = bl.cbegin();
  decode(op, it);
  s.gws.at(gi).write.clear();
  return apply(s, op);
}

void remove_client(State& s, uint64_t by, uint64_t inc)
{
  cls_rgw_fsio_lockf_op op;
  op.incarnation = by;
  if (inc == by) {
    op.seq = ++s.gws.at(by).seq;
    op.handles = {1};
  } else {
    op.expired.insert(inc);
  }
  for (const auto& [row, c] : table(s).clients) {
    if (row.incarnation == inc) {
      op.delta.remove_clients.push_back(row);
    }
  }
  if (!op.delta.remove_clients.empty()) {
    (void)apply(s, op);
  }
}

Viol check_state(const State& s)
{
  int n = 0;
  for (const uint64_t g : {A, B, C}) {
    n += has(s, g, 0).has_value();
  }
  if (n > 1) {
    return std::string("k's lock is at two gateways");
  }
  if (s.told && !has(s, s.at, 0)) {
    return fmt::format("k told at {} that it has the lock, and it is not there",
		       gname(s.at));
  }
  return std::nullopt;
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
  if (s0.window == NONE) {
    add("A's window opens", [](State& s) -> Viol {
      s.window = OPEN;
      return std::nullopt;
    });
  } else if (s0.window == OPEN) {
    add("A's window ends", [](State& s) -> Viol {
      s.lost_ok |= has(s, A, 0).has_value();
      s.window = ENDED;
      remove_client(s, RUNNER, A);
      return std::nullopt;
    }, true);
  }
  if (!s0.own && !has(s0, B, 0) && !s0.gws.at(B).busy) {
    add("k locks range 1 at B itself", [](State& s) -> Viol {
      s.own = 1;
      cls_rgw_fsio_lockf_op op;
      op.incarnation = B;
      op.delta = lock_delta(s, B, 1, std::nullopt);
      op.seq = ++s.gws.at(B).seq;
      op.handles = {1};
      if (int r = apply(s, op); r < 0) {
	return fmt::format("a lock of k's own returned {}", r);
      }
      return std::nullopt;
    }, true);
  }
  for (const uint64_t gi : {B, C}) {
    const auto& g = s0.gws.at(gi);
    if (g.busy) {
      add(fmt::format("{}'s write lands", gname(gi)), [gi](State& s) -> Viol {
	const int r = land(s, gi);
	if (r == -ESTALE) {
	  if (FSIO_SKIP_CHECK(NLM_LOOKS_AGAIN)) {
	    s.gws.at(gi).busy = 0;
	    return answer(s, gi, false);
	  }
	  return decide(s, gi);
	}
	s.gws.at(gi).busy = 0;
	if (r < 0) {
	  return fmt::format("{}'s reclaim returned {}", gname(gi), r);
	}
	return answer(s, gi, true);
      });
      if (s0.losses < conf.losses) {
	for (const bool applied : {false, true}) {
	  add(fmt::format("{}'s write:  no reply, {}applied", gname(gi),
			  applied ? "" : "not "), [gi, applied](State& s) -> Viol {
	    ++s.losses;
	    if (applied) {
	      (void)land(s, gi);
	    } else {
	      s.gws.at(gi).write.clear();
	    }
	    return decide(s, gi);
	  }, true);
	}
      }
    } else if (s0.at == gi && !s0.told && !s0.refused) {
      add(fmt::format("k asks at {}", gname(gi)), [gi](State& s) -> Viol {
	return decide(s, gi);
      });
    }
    /* timed out there:  no request of its since for the time set */
    if (s0.at != gi && !g.busy && !holds_for_reclaim(s0, gi) &&
	(has(s0, gi, 0) || has(s0, gi, 1))) {
      if (g.note) {
	add(fmt::format("k has timed out at {}, reclaiming elsewhere", gname(gi)),
	    [gi](State& s) -> Viol {
	  s.gws.at(gi).note = false;
	  if (FSIO_SKIP_CHECK(NLM_HELD_NOT_RELEASED)) {
	    remove_client(s, gi, gi);
	    return std::nullopt;
	  }
	  cls_rgw_fsio_effects fx;
	  if (int r = fsio::hold_for_reclaim(s.head, {gi, 1}, "k", "", true, fx);
	      r < 0) {
	    return fmt::format("fsio_hold_for_reclaim returned {}", r);
	  }
	  return std::nullopt;
	});
      } else {
	add(fmt::format("k has timed out at {}, another client wanting its lock",
			gname(gi)), [gi](State& s) -> Viol {
	  s.lost_ok |= has(s, gi, 0).has_value();
	  remove_client(s, gi, gi);
	  return std::nullopt;
	}, true);
      }
    }
  }
  if (s0.moves < conf.moves && !s0.refused) {
    add(fmt::format("k leaves {} for the other", gname(s0.at)),
	[](State& s) -> Viol {
      ++s.moves;
      s.at = s.at == B ? C : B;
      s.told = 0;
      return std::nullopt;
    }, true);
  }
}

Viol check_end(const State& s)
{
  if (!s.told && !s.refused) {
    return std::string("k's reclaim never answered");
  }
  return std::nullopt;
}

State initial()
{
  State s;
  s.head.exists = true;
  s.head.id_tag = "C0";
  cls_rgw_fsio_effects fx;
  for (const uint64_t g : {A, B, C}) {
    fsio::join_in in{{g, 1}, 1, false, 1, 10, {}};
    fsio::join_out out;
    if (int r = fsio::join(s.head, in, out, fx); r < 0) {
      ADD_FAILURE() << "the initial join of " << g << ":  " << r;
    }
  }
  fsio::lockf_in in;
  in.incarnation = A;
  in.delta = lock_delta(s, A, 0, std::nullopt);
  in.seq = 1;
  in.handles = {1};
  fsio::lockf_out out;
  if (int r = fsio::lockf_apply(s.head, in, out, fx); r < 0) {
    ADD_FAILURE() << "the initial lock:  " << r;
  }
  return s;
}

} // namespace nlmreclaim
