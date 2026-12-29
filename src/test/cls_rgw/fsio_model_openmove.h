// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_OPENMOVE=1:  a client's locks move with its reclaimed open (the
 * locking design §9;  DECISIONS 2026-12-28, "The open move").  On its own, as
 * fsio_model_rec.h.
 *
 * One file.  Client c1 held an open and a lock on range 0 through gateway A,
 * which is presumed dead;  FSIO_MODEL_OPENMOVE_OWNERS=2, another open-owner's
 * open and a lock on range 1 too.  It reclaims the first open at B:  B reads
 * how many locks to move, and its join, one call on the head, fences A's
 * handles and moves the open and its locks.  A lock write of A's for the same
 * open, never answered, may land at any time.  FSIO_MODEL_OPENMOVE_OPEN=1, B
 * has the file open for a client of its own, c2, which locks and unlocks:  B's
 * lock writes, their numbers, and the outcome check of one whose reply is
 * lost (§4.2) run beside the reclaim, which does not wait for them.  =2, that
 * client is c1 itself, by another open-owner.
 *
 * Rows are numbered as the class has them (rgw_fsio_lockf.h):  a client's row
 * and its lock owners' from one counter of their gateway's, never reused, a new
 * one refused below the next the head has.  A gateway plans from its copy, so a
 * reclaim's join and a lock write planned beside it can cross.  Such a lock
 * write is refused, nothing applied, and planned again from a read (H-1).
 * FSIO_MODEL_OPENMOVE_LOCKS (2) is how many each such client asks for.
 * FSIO_MODEL_OPENMOVE_THIRD=1, a third gateway's client asks for range 0;  =2,
 * c1 gives up on B and reclaims there;  =3, and may go back.  The class knows a
 * dead gateway's open only by that gateway's record, there after a first reclaim
 * too, so a second gateway's join, planned before the first landed, is granted
 * the open;  where the first took its locks, it waits (MOVE_TAKEN_ELSEWHERE,
 * 2026-12-29).  The client's lease ends at a gateway it no longer asks, which
 * then holds its open for reclaim (1.4a), and its next reclaim takes it there.
 *
 * A call's reply may be lost (FSIO_MODEL_OPENMOVE_LOSSES), the call landing
 * later, at any time, or never.  A lost join:  B leaves its handle's sequence number on
 * the head, making its record there if it has none, and reads whether the open
 * is there.  It stays while the gateway's incarnation does (H-2).
 *
 * Checked, at every state:
 *  - no two clients have one range;
 *  - a lock its client goes by is on the head;
 *  - a reclaim answered, that open's lock is at the gateway that answered;
 *  - a row and its open are at one gateway, but the dead one's;
 *  - the reclaim answered, no lock of that open is at A, nor comes there;
 *  - nothing lands that its gateway has found not to have;
 *  - a reclaim is never told that there is nothing, its lock there;
 *  - a client has one row at a gateway:  its owners are found by it;
 *  - a valid lock call is not failed.
 * At the end, the reclaim is answered, unless its client went elsewhere, and
 * c2 has what it was told.
 *
 * Limits:  B and C do not fail;  what a gateway holds for reclaim is held for
 * good, and its client does not go back to it;  one kind of lock. */

namespace openmove {

using u8 = uint8_t;

struct Cfg {
  bool on = false;
  int owners = 1, open = 0, third = 0, losses = 1, locks = 2;
} conf;

enum : u8 { A, B, C, GWS };

enum OpKind : u8 { READ, JOIN, MARK, LEAVE, LOCK, UNLOCK, EMPTY };

const char* op_name(u8 k)
{
  static const char* n[] = {"read", "join", "mark", "leave", "lock", "unlock",
    "empty-write"};
  return n[k];
}

enum Reply : u8 { OK, REFUSED, MORE, NOTHING, FENCED, STALE, INVALID, AWAY,
		  LOST };

struct Row {
  u8 gw = 0, h = 0, c = 0, oo = 0, r = 0;
  u8 cr = 0, n = 0;		// its client's row, its owner's
  bool from_a = false;		// reclaimed_from
  auto operator<=>(const Row&) const = default;
};

struct Op {
  u8 kind = 0, gw = 0;
  bool locks = false;		// a lock write's, or the reclaim's
  u8 h = 0, num = 0, id = 0;
  u8 r = 0, n = 0;		// a range;  JOIN:  the owners counted
  u8 cr = 0, row = 0;		// LOCK, UNLOCK:  the rows;  JOIN:  the first
				// reserved, its client's
  bool newc = false;		// LOCK:  the client's row is new
  bool late = false;
};

/* a gateway's opens record on the head */
struct Rec {
  bool there = false;
  u8 lockseq = 0, fenced = 0;
  u8 next_row = 1;
  std::map<u8, u8> crows;	// client rows:  their clients
  std::map<u8, std::pair<u8, u8>> opens;	// handle:  its client, open-owner
  std::set<u8> spent;			// handles whose number is left here
  bool access = false;			// A's:  held access, of opens cleared
  bool held = false;			// c1's first open, held for reclaim
};

enum Step : u8 { IDLE, R_READ, R_JOIN, R_MARK, R_FOUND, R_REREAD, R_LEAVE,
		 R_AGAIN, R_DONE, R_CLOSED,
		 L_WRITE, L_EMPTY, L_READ };

struct Gw {
  /* the reclaim */
  u8 step = IDLE, h = 0, n = 0;
  bool rwait = false;
  u8 asks = 2;			// more times its client asks again
  /* the lock writes */
  u8 lstep = IDLE, num = 0;
  bool lwait = false, adding = false;
  u8 range = 0, id = 0;
  std::set<Row> before;		// its own rows as the write was sent
  u8 next_h = 2;
  std::set<u8> brought;		// the handles of its reclaims
  u8 next_row = 1;		// its counter
  u8 crow = 0;			// its own client's row, in its copy
  Row mine{};			// its own client's lock, as planned
};

struct State {
  std::array<Gw, GWS> gws;
  std::vector<Op> net;
  /* the head */
  std::array<Rec, GWS> recs;
  std::set<Row> rows;
  /* the clients */
  bool c1_x = true, c1_y = false;	// what c1 goes by
  u8 c1_at = 0xff;		// where it reclaimed, answered
  u8 c1_asks = B;
  u8 c1_moves = 0;
  bool hint = true;		// its CLIENT_OPEN hint at A
  std::array<u8, GWS> holds{};	// B's and C's own client:  its range, from 1
  /* ghosts */
  bool a_sent = false;
  u8 next_id = 1;
  std::set<u8> not_applied;	// lock writes found so
  std::set<std::pair<u8, u8>> not_joined;	// joins:  gateway, handle
  std::array<u8, GWS> locks{};
  int losses = 0;

  void key(ceph::buffer::list& bl) const;
  std::string show() const;
};

using Viol = std::optional<std::string>;

void State::key(ceph::buffer::list& bl) const
{
  using ceph::encode;
  std::string s;
  auto p = [&s](auto v) {
    s.append(reinterpret_cast<const char*>(&v), sizeof(v));
  };
  auto row = [&](const Row& x) {
    p(x.gw); p(x.h); p(x.c); p(x.oo); p(x.r); p(x.cr); p(x.n);
    p(x.from_a);
  };
  for (const auto& g : gws) {
    p(g.step); p(g.h); p(g.n); p(g.rwait); p(g.asks); p(g.lstep); p(g.num);
    p(g.lwait); p(g.adding); p(g.range); p(g.id); p(g.before.size());
    for (const auto& x : g.before) { row(x); }
    p(g.next_h); p(g.brought.size());
    for (auto h : g.brought) { p(h); }
    p(g.next_row); p(g.crow); row(g.mine);
  }
  p(net.size());
  for (const auto& o : net) {
    p(o.kind); p(o.gw); p(o.locks); p(o.h); p(o.num); p(o.id); p(o.r); p(o.n);
    p(o.late); p(o.cr); p(o.row); p(o.newc);
  }
  for (const auto& r : recs) {
    p(r.there); p(r.lockseq); p(r.fenced); p(r.opens.size());
    for (const auto& [h, o] : r.opens) { p(h); p(o.first); p(o.second); }
    p(r.spent.size());
    for (auto h : r.spent) { p(h); }
    p(r.access); p(r.held);
    p(r.next_row); p(r.crows.size());
    for (const auto& [n, c] : r.crows) { p(n); p(c); }
  }
  p(rows.size());
  for (const auto& x : rows) { row(x); }
  p(c1_x); p(c1_y); p(c1_at); p(c1_asks); p(c1_moves); p(hint); p(holds); p(a_sent); p(next_id);
  p(not_applied.size());
  for (auto i : not_applied) { p(i); }
  p(not_joined.size());
  for (const auto& [g, h] : not_joined) { p(g); p(h); }
  p(locks); p(losses);
  encode(s, bl);
}

char gname(u8 g) { return "ABC"[g]; }

std::string State::show() const
{
  std::string s = "opens";
  for (u8 g = 0; g < GWS; ++g) {
    for (const auto& [h, o] : recs[g].opens) {
      s += fmt::format(" {}.{}:c{}/{}", gname(g), h, o.first, o.second);
    }
    if (recs[g].fenced) {
      s += fmt::format(" ({} fenced to {})", gname(g), recs[g].fenced);
    }
    if (recs[g].held) {
      s += fmt::format(" ({} holds c1's)", gname(g));
    }
  }
  s += "  locks";
  for (const auto& x : rows) {
    s += fmt::format(" {}.{}:c{}/{}@{}#{}.{}", gname(x.gw), x.h, x.c, x.oo,
		     x.r, x.cr, x.n);
  }
  return s;
}

/* the gateway's rows, as its lock writes' finding takes them:  not a
 * reclaim's */
std::set<Row> own_rows(const State& s, u8 gi)
{
  std::set<Row> own;
  for (const auto& x : s.rows) {
    if (x.gw == gi && (!s.gws[gi].brought.contains(x.h) ||
		       FSIO_SKIP_CHECK(OPENMOVE_IGNORES_BROUGHT))) {
      own.insert(x);
    }
  }
  return own;
}

void rgo(State& s, u8 gi, u8 st)
{
  auto& g = s.gws[gi];
  g.step = st;
  Op o{.gw = gi, .h = g.h};
  switch (st) {
  case R_READ: case R_FOUND: case R_REREAD: o.kind = READ; break;
  case R_JOIN:
    g.h = o.h = g.next_h++;
    g.brought.insert(g.h);
    o.row = g.next_row;			// reserved:  the client's, the owners'
    g.next_row += g.n + 1;
    o.kind = JOIN;
    o.n = g.n;
    break;
  case R_MARK: o.kind = MARK; break;
  case R_LEAVE: o.kind = LEAVE; break;
  default:
    g.rwait = false;
    return;
  }
  g.rwait = true;
  s.net.push_back(o);
}

/* the gateway's own client, and its open-owner */
std::pair<u8, u8> own_client(u8 gi)
{
  return gi == B && conf.open == 2 ? std::pair<u8, u8>{1, 3} :
    std::pair<u8, u8>{gi + 1, 0};
}

void lgo(State& s, u8 gi, u8 st)
{
  auto& g = s.gws[gi];
  g.lstep = st;
  Op o{.gw = gi, .locks = true, .h = 1, .r = g.range};
  switch (st) {
  case L_WRITE:
    g.before = own_rows(s, gi);
    o.kind = g.adding ? LOCK : UNLOCK;
    if (g.adding) {			// planned from its copy
      const auto [c, oo] = own_client(gi);
      o.newc = !g.crow;
      g.mine = Row{gi, 1, c, oo, g.range, g.crow ? g.crow : g.next_row++};
      g.mine.n = g.next_row++;
    }
    o.cr = g.mine.cr;
    o.row = g.mine.n;
    o.num = ++g.num;
    o.id = g.id = s.next_id++;
    break;
  case L_EMPTY: o.kind = EMPTY; o.num = ++g.num; break;
  case L_READ: o.kind = READ; break;
  default:
    g.lwait = false;
    return;
  }
  g.lwait = true;
  s.net.push_back(o);
}

/* the record read into the gateway's copy:  its own client's row */
void copy_read(State& s, u8 gi)
{
  auto& g = s.gws[gi];
  g.crow = 0;
  for (const auto& [n, c] : s.recs[gi].crows) {
    if (c == own_client(gi).first) {
      g.crow = n;
      break;
    }
  }
}

/* c1's reclaim answered, with success */
void reclaimed(State& s, u8 gi)
{
  rgo(s, gi, R_DONE);
  s.hint = false;			// retired, the join made
  if (s.c1_asks == gi) {
    s.c1_at = gi;
  }
}

Viol rreply(State& s, u8 gi, u8 r)
{
  auto& g = s.gws[gi];
  g.rwait = false;
  switch (g.step) {
  case R_READ: {
    if (r == LOST) {
      rgo(s, gi, R_READ);
      return std::nullopt;
    }
    /* what the client has open under this open-owner, and where:  here, by a
     * reclaim before;  at a gateway that holds it for reclaim;  or, by its
     * hint, at A */
    const auto mine = std::find_if(s.recs[gi].opens.begin(),
				   s.recs[gi].opens.end(), [](const auto& k) {
      return k.second == std::pair<u8, u8>{1, 1};
    });
    if (mine != s.recs[gi].opens.end()) {
      g.h = mine->first;
      reclaimed(s, gi);
      return std::nullopt;
    }
    for (u8 k : {B, C, A}) {
      if (k == A ? !s.hint : !s.recs[k].held) {
	continue;
      }
      std::set<u8> owners;
      for (const auto& x : s.rows) {
	if (x.gw == k && x.c == 1 &&
	    (x.oo == 1 || FSIO_SKIP_CHECK(OPENMOVE_MATCHES_OWNER))) {
	  owners.insert(x.n);
	}
      }
      g.n = owners.size();
      rgo(s, gi, R_JOIN);
      return std::nullopt;
    }
    for (u8 k : {B, C}) {
      for (const auto& [h, o] : s.recs[k].opens) {
	if (o == std::pair<u8, u8>{1, 1}) {
	  rgo(s, gi, R_AGAIN);		// a live gateway's
	  return std::nullopt;
	}
      }
    }
    if (s.c1_x) {
      return fmt::format("{} finds nothing of c1's to reclaim", gname(gi));
    }
    rgo(s, gi, R_DONE);
    return std::nullopt;
  }
  case R_JOIN:
    rgo(s, gi, r == OK ? R_REREAD : r == LOST ? R_MARK : r == AWAY ? R_AGAIN :
	R_READ);
    return std::nullopt;
  case R_MARK:
    rgo(s, gi, r == LOST ? R_MARK : R_FOUND);
    return std::nullopt;
  case R_FOUND:
    if (r == LOST) {
      rgo(s, gi, R_FOUND);
    } else if (s.recs[gi].opens.contains(g.h)) {
      reclaimed(s, gi);
    } else {
      s.not_joined.insert({gi, g.h});
      g.asks = std::max<u8>(g.asks, 1);	// as many as replies are lost
      rgo(s, gi, R_AGAIN);
    }
    return std::nullopt;
  case R_REREAD:
    if (r == LOST) {
      rgo(s, gi, R_REREAD);
    } else {
      copy_read(s, gi);
      reclaimed(s, gi);
    }
    return std::nullopt;
  case R_LEAVE:
    rgo(s, gi, r == LOST ? R_LEAVE : R_CLOSED);
    return std::nullopt;
  }
  return std::nullopt;
}

/* the lock write applied, or not */
void lfound(State& s, u8 gi, bool applied)
{
  auto& g = s.gws[gi];
  if (g.adding) {
    s.holds[gi] = applied ? g.range + 1 : 0;	// else told to try again
    if (applied) {
      g.crow = g.mine.cr;
    }
    lgo(s, gi, IDLE);
  } else {
    if (applied) {
      g.crow = 0;			// as its copy has it:  its last owner gone
    }
    lgo(s, gi, applied ? IDLE : L_WRITE);
  }
}

Viol lreply(State& s, u8 gi, u8 r)
{
  auto& g = s.gws[gi];
  g.lwait = false;
  switch (g.lstep) {
  case L_WRITE:
    if (r == LOST) {
      lgo(s, gi, L_EMPTY);
    } else if (r == INVALID) {
      return fmt::format("a valid lock call of c{}'s fails:  EINVAL",
			 g.mine.c);
    } else if (r == STALE) {		// read, and planned again
      copy_read(s, gi);
      lgo(s, gi, L_WRITE);
    } else {
      lfound(s, gi, r == OK);
    }
    break;
  case L_EMPTY:
    lgo(s, gi, r == LOST ? L_EMPTY : L_READ);
    break;
  case L_READ: {
    if (r == LOST) {
      lgo(s, gi, L_READ);
      break;
    }
    const auto own = own_rows(s, gi);
    auto after = g.before;
    const auto row = g.mine;
    if (g.adding) {
      after.insert(row);
    } else {
      after.erase(row);
    }
    /* as the write leaves them, as before it, or neither, rows gone or a
     * reclaim's come since:  then what it changed is looked up by itself */
    const bool applied = own == after ? true : own == g.before ? false :
      own.contains(row) == g.adding;
    if (!applied) {
      s.not_applied.insert(g.id);
    }
    lfound(s, gi, applied);
    if (g.lstep == IDLE) {
      copy_read(s, gi);
    }
    break;
  }
  }
  return std::nullopt;
}

Viol check_state(const State& s)
{
  for (const auto& x : s.rows) {
    for (const auto& y : s.rows) {
      if (x.r == y.r && (x.c != y.c || x.oo != y.oo)) {
	return fmt::format("c{}/{} and c{}/{} both have range {}", x.c, x.oo,
			   y.c, y.oo, x.r);
      }
    }
    if (x.gw != A && !s.recs[x.gw].opens.contains(x.h)) {
      return fmt::format("a lock of c{}'s at {} under no open there", x.c,
			 gname(x.gw));
    }
    if (x.gw == A && x.c == 1 && x.oo == 1 && s.c1_at != 0xff) {
      return fmt::format("c1's open reclaimed, a lock of its on range {} at A",
			 x.r);
    }
  }
  for (u8 g = 0; g < GWS; ++g) {
    std::set<u8> seen;
    for (const auto& [n, c] : s.recs[g].crows) {
      if (!seen.insert(c).second) {
	return fmt::format("c{} has two client rows at {}", c, gname(g));
      }
    }
  }
  if (s.c1_at != 0xff && s.c1_x &&
      std::none_of(s.rows.begin(), s.rows.end(), [&](const Row& x) {
	return x.gw == s.c1_at && x.c == 1 && x.oo == 1 && x.r == 0;
      })) {
    return fmt::format("c1's open reclaimed at {}, its lock not there",
		       gname(s.c1_at));
  }
  auto has = [&](u8 c, u8 oo, u8 r) {
    return std::any_of(s.rows.begin(), s.rows.end(), [&](const Row& x) {
      return x.c == c && x.oo == oo && x.r == r;
    });
  };
  if (s.c1_x && !has(1, 1, 0)) {
    return std::string("c1 goes by a lock that is not on the head");
  }
  if (s.c1_y && !has(1, 2, 1)) {
    return std::string("c1's other open-owner's lock is gone");
  }
  for (u8 g : {B, C}) {
    const auto [c, oo] = own_client(g);
    if (s.holds[g] && !has(c, oo, s.holds[g] - 1)) {
      return fmt::format("c{}/{} goes by a lock that is not on the head", c, oo);
    }
  }
  return std::nullopt;
}

/* a client's row goes with its last owner's */
void drop_unused(State& s)
{
  for (u8 g = 0; g < GWS; ++g) {
    std::erase_if(s.recs[g].crows, [&](const auto& k) {
      return std::none_of(s.rows.begin(), s.rows.end(), [&](const Row& x) {
	return x.gw == g && x.cr == k.first;
      });
    });
  }
}

Viol land(State& s, const Op o)
{
  auto& rec = s.recs[o.gw];
  u8 r = OK;
  switch (o.kind) {
  case READ:
    break;
  case JOIN: {
    if (rec.spent.contains(o.h) || rec.opens.contains(o.h)) {
      break;				// its number is spent
    }
    auto& a = s.recs[A];
    /* its locks at a gateway, alive, that took them from A and does not hold
     * them for reclaim */
    if (!FSIO_SKIP_CHECK(MOVE_TAKEN_ELSEWHERE) &&
	std::any_of(s.rows.begin(), s.rows.end(), [&](const Row& x) {
	  return x.gw != A && x.gw != o.gw && x.c == 1 && x.oo == 1 &&
	    x.from_a && !s.recs[x.gw].held;
	})) {
      r = AWAY;
      break;
    }
    u8 held = 0;			// from a gateway that holds it, else A
    for (u8 k : {B, C}) {
      if (k != o.gw && s.recs[k].held) {
	held = k;
      }
    }
    if (!held && a.opens.empty() && !a.access) {
      r = NOTHING;
      break;
    }
    std::vector<Row> moves;
    for (const auto& x : s.rows) {
      if ((x.gw == A || (held && x.gw == held)) && x.c == 1 &&
	  (x.oo == 1 || FSIO_SKIP_CHECK(OPENMOVE_MATCHES_OWNER))) {
	moves.push_back(x);
      }
    }
    std::map<u8, u8> owners;		// each one's row here
    for (const auto& x : moves) {
      owners.try_emplace(x.n, o.row + 1 + owners.size());
    }
    if (owners.size() > o.n) {
      if (!FSIO_SKIP_CHECK(OPENMOVE_COUNTS_LOCKS)) {
	r = MORE;
	break;
      }
      std::erase_if(moves, [&](const Row& x) {
	return owners[x.n] > o.row + o.n;
      });
    }
    if (o.row < rec.next_row) {
      r = MORE;				// a later write's rows came first:  read
      break;				// again
    }
    if (s.not_joined.contains({o.gw, o.h})) {
      return fmt::format("{}'s join by handle {} lands, found not to have",
			 gname(o.gw), o.h);
    }
    if (!FSIO_SKIP_CHECK(OPENMOVE_FENCES) && !a.opens.empty()) {
      a.fenced = std::max(a.fenced, a.opens.rbegin()->first);
    }
    if (std::erase_if(a.opens, [](const auto& k) {
	  return k.second == std::pair<u8, u8>{1, 1};
	})) {
      a.access = true;
    }
    if (held) {
      s.recs[held].held = false;
      std::erase_if(s.recs[held].opens, [](const auto& k) {
	return k.second == std::pair<u8, u8>{1, 1};
      });
    }
    u8 cr = 0;				// its client's row, if it has one here
    for (const auto& [n, c] : rec.crows) {
      if (c == 1 && !cr) {
	cr = n;
      }
    }
    if (!cr && !moves.empty()) {
      rec.crows[cr = o.row] = 1;
    }
    for (auto x : moves) {
      s.rows.erase(x);
      x.from_a |= x.gw == A;
      x.gw = o.gw;
      x.h = o.h;
      x.cr = cr;
      x.n = owners[x.n];
      s.rows.insert(x);
    }
    if (!moves.empty()) {
      rec.next_row = o.row + o.n + 1;
    }
    drop_unused(s);
    rec.there = true;
    rec.opens[o.h] = {1, 1};
    break;
  }
  case MARK:
    /* the record made, if there is none:  the number has to stay */
    if (!rec.there && FSIO_SKIP_CHECK(OPENMOVE_MARK_STAYS)) {
      break;
    }
    rec.there = true;
    if (!rec.opens.contains(o.h)) {
      rec.spent.insert(o.h);
    }
    break;
  case LEAVE:
    if (rec.opens.erase(o.h)) {
      std::erase_if(s.rows, [&](const Row& x) {
	return x.gw == o.gw && x.h == o.h;
      });
      drop_unused(s);
      rec.spent.insert(o.h);
    }
    break;
  case EMPTY:
    if (rec.there) {
      rec.lockseq = std::max(rec.lockseq, o.num);
    }
    break;
  case LOCK:
  case UNLOCK: {
    if (o.h <= rec.fenced) {
      r = FENCED;
      break;
    }
    if (o.num <= rec.lockseq) {
      break;				// applied, or ruled out
    }
    /* A's is another lock owner's under the same open */
    const auto [c, oo] = o.gw == A ? std::pair<u8, u8>{1, 1} :
      own_client(o.gw);
    const Row row{o.gw, o.h, c, oo, o.r, o.cr, o.row};
    if (o.kind == LOCK) {
      if (o.gw != A && !rec.opens.contains(o.h)) {
	r = REFUSED;
	break;
      }
      if (std::any_of(s.rows.begin(), s.rows.end(), [&](const Row& x) {
	    return x.r == o.r && (x.c != row.c || x.oo != row.oo);
	  })) {
	r = REFUSED;
	break;
      }
      if (o.newc && !FSIO_SKIP_CHECK(OPENMOVE_ONE_CLIENT_ROW) &&
	  std::any_of(rec.crows.begin(), rec.crows.end(), [&](const auto& k) {
	    return k.second == row.c;
	  })) {
	r = STALE;			// a reclaim brought its client's row
	break;
      }
      if (!o.newc && !rec.crows.contains(o.cr)) {
	r = STALE;			// gone since (LOCKF_ROWS_HELD)
	break;
      }
      if (std::min(o.newc ? o.cr : o.row, o.row) < rec.next_row) {
	r = FSIO_SKIP_CHECK(OPENMOVE_LOW_ROW_STALE) ? INVALID : STALE;
	break;
      }
    }
    if (s.not_applied.contains(o.id)) {
      return fmt::format("{}'s {} lands, found not to have", gname(o.gw),
			 op_name(o.kind));
    }
    if (o.kind == LOCK) {
      s.rows.insert(row);
      if (o.newc) {
	rec.crows[o.cr] = row.c;
      }
      rec.next_row = o.row + 1;
    } else {
      s.rows.erase(row);
      drop_unused(s);
    }
    rec.lockseq = o.num;
    break;
  }
  }
  if (!o.late && o.gw != A) {
    if (auto v = o.locks ? lreply(s, o.gw, r) : rreply(s, o.gw, r)) {
      return v;
    }
  }
  return check_state(s);
}

using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

void actions(const State& s0, const Add& add)
{
  for (size_t n = 0; n < s0.net.size(); ++n) {
    const auto& o = s0.net[n];
    const auto what = fmt::format("{}'s {}{}{}", gname(o.gw), op_name(o.kind),
				  o.kind == LOCK || o.kind == UNLOCK ?
				  fmt::format(" of range {}", o.r) :
				  fmt::format(" ({})", o.h),
				  o.late ? ", late," : "");
    add(what + " lands", [n](State& s) -> Viol {
      const Op o = s.net[n];
      s.net.erase(s.net.begin() + n);
      return land(s, o);
    }, false);
    if (o.late) {
      add(what + " never lands", [n](State& s) -> Viol {
	s.net.erase(s.net.begin() + n);
	return std::nullopt;
      }, false);
    } else if (s0.losses < conf.losses) {
      add(what + ":  no reply", [n](State& s) -> Viol {
	++s.losses;
	auto& o = s.net[n];
	o.late = true;
	const u8 gw = o.gw;
	return o.locks ? lreply(s, gw, LOST) : rreply(s, gw, LOST);
      }, true);
    }
  }
  if (!s0.a_sent) {
    add("A sends a lock of c1's never answered", [](State& s) -> Viol {
      s.a_sent = true;
      s.net.push_back(Op{.kind = LOCK, .gw = A, .locks = true, .h = 1,
			 .num = 9, .r = 2, .cr = 1, .row = 4, .late = true});
      return std::nullopt;
    }, true);
  }
  for (u8 gi : {B, C}) {
    const auto& g = s0.gws[gi];
    if (s0.c1_asks == gi && !g.rwait) {
      if (g.step == IDLE || (g.step == R_AGAIN && g.asks)) {
	add(fmt::format("c1 reclaims at {}", gname(gi)), [gi](State& s) -> Viol {
	  auto& g = s.gws[gi];
	  if (g.step == R_AGAIN) {
	    --g.asks;
	  }
	  rgo(s, gi, R_READ);
	  return std::nullopt;
	}, false);
      }
      if (g.step == R_DONE && s0.c1_at == gi) {
	add(fmt::format("c1 closes at {}", gname(gi)), [gi](State& s) -> Viol {
	  s.c1_x = false;
	  rgo(s, gi, R_LEAVE);
	  return std::nullopt;
	}, true);
      }
    }
    if (g.lwait || g.lstep != IDLE || !s0.recs[gi].opens.contains(1)) {
      continue;
    }
    if (s0.holds[gi]) {
      add(fmt::format("c{} unlocks", gi + 1), [gi](State& s) -> Viol {
	auto& g = s.gws[gi];
	g.adding = false;
	g.range = s.holds[gi] - 1;
	s.holds[gi] = 0;		// told at once
	lgo(s, gi, L_WRITE);
	return std::nullopt;
      }, true);
    } else if (s0.locks[gi] < conf.locks) {
      for (u8 r : {0, 2}) {
	add(fmt::format("c{} asks for range {}", gi + 1, r),
	    [gi, r](State& s) -> Viol {
	  auto& g = s.gws[gi];
	  ++s.locks[gi];
	  g.adding = true;
	  g.range = r;
	  lgo(s, gi, L_WRITE);
	  return std::nullopt;
	}, true);
      }
    }
  }
  /* H-2:  numbers dropped sooner, as by a pass over the gateway's own state */
  for (u8 gi : {B, C}) {
    if (FSIO_SKIP_CHECK(OPENMOVE_NUMBER_KEPT) && !s0.recs[gi].spent.empty()) {
      add(fmt::format("{}'s pass drops its handles' numbers", gname(gi)),
	  [gi](State& s) -> Viol {
	s.recs[gi].spent.clear();
	return std::nullopt;
      }, true);
    }
  }
  if (conf.third >= 2 && s0.c1_moves < conf.third - 1 && s0.c1_at == 0xff &&
      s0.gws[s0.c1_asks].step != IDLE) {
    const u8 to = s0.c1_asks == B ? C : B;
    if (!s0.recs[to].held) {
      add(fmt::format("c1 gives up on {}, and asks at {}", gname(s0.c1_asks),
		      gname(to)), [to](State& s) -> Viol {
	s.c1_asks = to;
	++s.c1_moves;
	auto& g = s.gws[to];
	if (g.step == R_DONE || g.step == R_AGAIN) {
	  g.step = R_AGAIN;		// asked again there
	  g.asks = 2;
	}
	return std::nullopt;
      }, true);
    }
  }
  /* 1.4a:  a client gone from a live gateway, its lease there ended */
  for (u8 gi : {B, C}) {
    if (conf.third >= 2 && s0.c1_asks != gi && !s0.gws[gi].rwait &&
	!s0.recs[gi].held &&
	std::any_of(s0.recs[gi].opens.begin(), s0.recs[gi].opens.end(),
		    [](const auto& k) {
		      return k.second == std::pair<u8, u8>{1, 1};
		    })) {
      add(fmt::format("c1's lease at {} ends:  its open held for reclaim",
		      gname(gi)), [gi](State& s) -> Viol {
	s.recs[gi].held = true;
	/* it has been asking all along */
	auto& n = s.gws[s.c1_asks].asks;
	n = std::max<u8>(n, 1);
	return std::nullopt;
      }, false);
    }
  }
}

Viol check_end(const State& s)
{
  const auto& g = s.gws[s.c1_asks];
  if (g.step != R_DONE && g.step != R_CLOSED && s.c1_asks == B &&
      s.losses < 2) {
    return std::string("the reclaim never made");
  }
  for (u8 k : {B, C}) {
    for (const auto& x : s.rows) {
      if (x.gw == k && std::pair{x.c, x.oo} == own_client(k) &&
	  s.holds[k] != x.r + 1) {
	return fmt::format("range {} left locked for c{}, told otherwise", x.r,
			   x.c);
      }
    }
  }
  return std::nullopt;
}

State initial()
{
  State s;
  auto& a = s.recs[A];
  a.there = true;
  a.opens[1] = {1, 1};
  s.rows.insert(Row{A, 1, 1, 1, 0, 1, 2});
  a.crows[1] = 1;
  a.next_row = 4;
  if (conf.owners > 1) {
    a.opens[2] = {1, 2};
    s.rows.insert(Row{A, 2, 1, 2, 1, 1, 3});
    s.c1_y = true;
  }
  if (conf.open) {
    s.recs[B].there = true;
    s.recs[B].opens[1] = own_client(B);
  }
  if (conf.third) {
    s.recs[C].there = true;
    if (conf.third == 1) {
      s.recs[C].opens[1] = {3, 0};
    }
  }
  return s;
}

} // namespace openmove
