// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_TAKEOVER=1:  a gateway that failed while it was building or
 * publishing a file's shadow, taken over (the RADOS design §4.3a, 1.3, 1.6;
 * DECISIONS 2026-12-28, (43a-1), and 2026-12-29:  by whoever declares it dead,
 * its client's reclaim waiting for that).  On its own, as fsio_model_rec.h.
 *
 * Three actors, each a sequence of calls, one at a time:  A, the old gateway;
 * B, which takes over, and where its client then reclaims;  P, the pass at the
 * window's end, should B fail.  A
 * readies its shadow, writes, and publishes:  FSIO_MODEL_TAKEOVER_VERSIONED=0
 * on the head, =1 as a new version -- its hint, a placeholder carrying its
 * claim, the freeze on the head, the instance write, which only the claim
 * lets through, the link, which expects the version current, and the
 * completion.  Once A has crashed, or is cut off and goes on, more than one
 * declared dead does, B fences it in
 * a call of its own, then abandons a shadow being built, or takes a publish
 * over:  versioned, it aborts the claim first;  aborted, it publishes the data
 * as a version of its own;  not, it reads again.  Then it joins.
 *
 * A call's reply may be lost (FSIO_MODEL_TAKEOVER_LOSSES), the call landing
 * later, at any time, or never;  a gateway that crashed leaves its calls to
 * land too.  Its caller sends a call on the head again with its number, which
 * the head applies once.  FSIO_MODEL_TAKEOVER_ATTRS changes of the current
 * version's attributes, FSIO_MODEL_TAKEOVER_PUTS S3 PUTs, each a new version,
 * FSIO_MODEL_CRASHES (A's or B's), FSIO_MODEL_ZOMBIES A cut off.
 *
 * Checked:
 *  - the data is written as one version, never two;
 *  - no call of A's applies on the head once the reclaim is answered;
 *  - no attribute change is undone by a late rewrite;
 *  - at the end:  the shadow is not left being built or published, what a
 *    client was answered for is published or in the shadow the reclaim
 *    joined, the reclaim is answered, and every claim is gone, and every hint,
 *    but one of a live gateway's whose create may still land.
 *
 * The fence has no skip check:  here the takeover alone shuts A out of the
 * publish, and an open shuts it out of the shadow.  What the fence is for,
 * A's locks and its later calls, is FSIO_MODEL_MULTIGW's
 * (MULTIGW_BEFORE_RECLAIM).
 *
 * Limits:  one file, one writer of A's.  The window ends only once none of A's
 * calls is on its way:  what lands after is limit 2 of §4.3a.  B crashed, the
 * pass finishes both.  Not modelled:  readers, the displacement tag, a bucket
 * removed. */

namespace takeover {

using u8 = uint8_t;

struct Cfg {
  bool on = false;
  bool versioned = false;
  int crashes = 1, cuts = 1, losses = 1, attrs = 0, puts = 0;
} conf;

enum : u8 { A, B, P, PROCS };

enum OpKind : u8 { READY, DATA, FREEZE, PUBLISH_HEAD, RELEASE, RETARGET,
		   COMPLETE, FENCE, LOOK, ABANDON, TAKE, JOIN,	// the head
		   HINT_ADD, HINT_DROP,				// the index
		   CREATE, WRITE, READ_INST, ABORT, REWRITE, DEL,	// a version
		   LINK };					// the bucket's index

const char* op_name(u8 k)
{
  static const char* n[] = {"ready", "data", "freeze", "publish-head",
    "release", "retarget", "complete", "fence", "look", "abandon", "take",
    "join", "hint-add", "hint-drop", "create", "write", "read-instance",
    "abort", "rewrite", "delete", "link"};
  return n[k];
}

bool on_head(u8 k) { return k <= JOIN && k != DATA; }

enum Phase : u8 { NONE, BUILDING, READY_NOW, PUBLISHING };
enum Claim : u8 { NO_CLAIM, TOKEN, ABORTED };
enum Reply : u8 { OK, REFUSED, BUSY, MISMATCH, ABSENT, LOST };

struct Op {
  u8 kind = 0, proc = 0;
  u8 v = 0;			// the version
  u8 arg = 0;			// LINK, RETARGET:  the version expected;  DEL:  the claim
  u8 tag = 0, changes = 0;	// REWRITE:  as its caller read them
  u8 owner = 0;			// HINT_DROP:  whose
  u8 num = 0;			// a head call's
  bool late = false;		// its caller has given it up
};

enum Step : u8 { IDLE,
  A_READY, A_DATA,
  P_HINT, P_CREATE, P_CREATED, P_FREEZE, P_UNPLACE, P_WRITE, P_WROTE,
  P_ABORT_OWN, P_RELEASE, P_DEL, P_DROP, P_LINK, P_RETARGET, P_READ,
  P_REWRITE, P_COMPLETE, P_HINT_DROP, P_HEAD,
  R_LOOK, R_ABANDON, R_TAKE, R_ABORT, R_REREAD, R_JOIN,
  S_READ, S_DEL, S_DROP,
  DONE };

struct Proc {
  bool up = true, cut = false, waiting = false;
  u8 step = IDLE;
  u8 v = 0;			// the version it publishes, or sweeps
  u8 expect = 0;		// what its link expects
  u8 tag = 0, changes = 0;
  u8 retries = 1;		// A's, after a release
  u8 num = 0;			// its last head call's number
  u8 sweeps = 0;		// whose hint it sweeps
  std::set<u8> unsure;		// versions whose create may still land
};

struct Instance {
  bool exists = false, written = false, data = false;
  u8 claim = NO_CLAIM;
  u8 tag = 0;			// the ID tag:  every change moves it
  u8 changes = 0;		// of attributes, answered
};

struct State {
  std::array<Proc, PROCS> procs;
  std::vector<Op> net;
  /* the head */
  u8 phase = BUILDING, owner = A;
  u8 named = 0, displaced = 0;	// the publishing record's version, and the one
				// it displaces
  bool fenced = false;
  std::array<u8, PROCS> applied{};	// each one's last number
  bool b_open = false;
  bool content = false;		// unversioned:  the data is the head's
  /* the versions, the one current, the hints */
  std::map<u8, Instance> inst{{0, Instance{true, true}}};
  u8 cur = 0;
  std::set<std::pair<u8, u8>> hints;	// {owner, version}
  /* ghosts */
  u8 next_v = 1;
  bool acked = false;		// a write answered
  bool answered = false;	// the reclaim
  bool over = false;		// A's window
  int crashes = 0, cuts = 0, losses = 0, attrs = 0, puts = 0;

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
  for (const auto& g : procs) {
    p(g.up); p(g.cut); p(g.waiting); p(g.step); p(g.v); p(g.expect); p(g.tag);
    p(g.changes); p(g.retries); p(g.num); p(g.sweeps); p(g.unsure.size());
    for (auto v : g.unsure) { p(v); }
  }
  p(net.size());
  for (const auto& o : net) {
    p(o.kind); p(o.proc); p(o.v); p(o.arg); p(o.tag); p(o.changes); p(o.owner);
    p(o.num); p(o.late);
  }
  p(phase); p(owner); p(named); p(displaced); p(fenced); p(applied); p(b_open);
  p(content); p(inst.size());
  for (const auto& [v, i] : inst) {
    p(v); p(i.exists); p(i.written); p(i.data); p(i.claim); p(i.tag);
    p(i.changes);
  }
  p(cur); p(hints.size());
  for (const auto& [o, v] : hints) { p(o); p(v); }
  p(next_v); p(acked); p(answered); p(over); p(crashes); p(cuts); p(losses);
  p(attrs); p(puts);
  encode(s, bl);
}

const char* pname(u8 p)
{
  static const char* n[] = {"A", "B", "the pass"};
  return n[p];
}

std::string State::show() const
{
  static const char* ph[] = {"none", "building", "ready", "publishing"};
  static const char* cl[] = {"", " claimed", " aborted"};
  std::string s = fmt::format("shadow {} by {}{}{}  current v{}", ph[phase],
			      pname(owner), named ? fmt::format(" as v{}", named) :
			      "", fenced ? ", A fenced" : "", cur);
  for (const auto& [v, i] : inst) {
    if (v && i.exists) {
      s += fmt::format("  v{}{}{}", v, i.written ? " written" : "", cl[i.claim]);
    }
  }
  for (const auto& [o, v] : hints) {
    s += fmt::format("  hint {}:v{}", pname(o), v);
  }
  return s;
}

/* `pi` sends the call of step `st`, `again` with its number */
void go(State& s, u8 pi, u8 st, bool again = false)
{
  auto& p = s.procs[pi];
  p.step = st;
  Op o{.proc = pi, .v = p.v};
  switch (st) {
  case A_READY: o.kind = READY; break;
  case A_DATA: o.kind = DATA; break;
  case P_HINT:
    if (!again) {
      p.v = o.v = s.next_v++;
      p.expect = s.cur;
    }
    o.kind = HINT_ADD;
    break;
  case P_CREATE: o.kind = CREATE; break;
  case P_CREATED: o.kind = READ_INST; break;
  case P_FREEZE: o.kind = FREEZE; o.arg = p.expect; break;
  case P_UNPLACE: o.kind = DEL; o.arg = TOKEN; break;
  case P_WRITE: o.kind = WRITE; break;
  case P_WROTE: o.kind = READ_INST; break;
  case P_ABORT_OWN: o.kind = ABORT; break;
  case P_RELEASE: o.kind = RELEASE; break;
  case P_DEL: o.kind = DEL; o.arg = ABORTED; break;
  case P_DROP: o.kind = HINT_DROP; o.owner = pi; break;
  case P_LINK: o.kind = LINK; o.arg = p.expect; break;
  case P_RETARGET: o.kind = RETARGET; o.arg = p.expect; break;
  case P_READ: o.kind = READ_INST; break;
  case P_REWRITE:
    o.kind = REWRITE;
    o.tag = p.tag;
    o.changes = p.changes;
    break;
  case P_COMPLETE: o.kind = COMPLETE; break;
  case P_HINT_DROP: o.kind = HINT_DROP; o.owner = pi; break;
  case P_HEAD: o.kind = PUBLISH_HEAD; break;
  case R_LOOK:
    o.kind = pi == B ? FENCE : LOOK;
    break;
  case R_ABANDON: o.kind = ABANDON; break;
  case R_TAKE: o.kind = TAKE; break;
  case R_ABORT: o.kind = ABORT; break;
  case R_REREAD: o.kind = READ_INST; break;
  case R_JOIN: o.kind = JOIN; break;
  case S_READ: o.kind = READ_INST; break;
  case S_DEL: o.kind = DEL; o.arg = p.tag; break;
  case S_DROP: o.kind = HINT_DROP; o.owner = p.sweeps; break;
  default:
    p.waiting = false;
    return;
  }
  if (on_head(o.kind)) {
    o.num = again ? p.num : ++p.num;
  }
  p.waiting = true;
  s.net.push_back(o);
}

/* the data as a version of its caller's own */
void publish(State& s, u8 pi)
{
  go(s, pi, conf.versioned ? P_HINT : P_FREEZE);
}

/* what the last publisher of the shadow left, done:  B joins, P is through */
void resolved(State& s, u8 pi)
{
  go(s, pi, pi == B ? R_JOIN : DONE);
}

/* its publish not made:  A's client is told;  who resolves looks again */
void stopped(State& s, u8 pi)
{
  go(s, pi, pi == A ? DONE : R_LOOK);
}

/* `pi` takes the reply to its step's call.  `v`:  the version as read */
void reply(State& s, u8 pi, u8 r, const Instance& i)
{
  auto& p = s.procs[pi];
  const bool wrote = i.exists && i.written;
  p.waiting = false;
  switch (p.step) {
  /* asked again until answered:  each changes nothing the second time */
  case A_READY: case A_DATA: case P_HINT: case P_FREEZE: case P_RELEASE:
  case P_DROP: case P_LINK: case P_RETARGET: case P_COMPLETE:
  case P_HINT_DROP: case P_HEAD: case R_LOOK: case R_ABANDON: case R_TAKE:
  case R_JOIN: case P_CREATED: case P_WROTE: case P_READ: case R_REREAD:
  case S_READ: case S_DROP:
    if (r == LOST) {
      return go(s, pi, p.step, true);
    }
    break;
  }
  switch (p.step) {
  case A_READY:
    return go(s, pi, r == OK ? A_DATA : DONE);
  case A_DATA:
    s.acked = true;
    return publish(s, pi);
  case P_HINT:
    return go(s, pi, P_CREATE);
  case P_CREATE:
    if (r == LOST) {
      p.unsure.insert(p.v);
      return go(s, pi, P_CREATED);
    }
    return go(s, pi, P_FREEZE);
  case P_CREATED:
    if (i.exists) {
      p.unsure.erase(p.v);
      return go(s, pi, P_FREEZE);
    }
    return go(s, pi, P_HINT);		// another;  this one's hint stays
  case P_FREEZE:
    if (r != OK) {
      return conf.versioned ? go(s, pi, P_UNPLACE) : stopped(s, pi);
    }
    return go(s, pi, conf.versioned ? P_WRITE : P_HEAD);
  case P_WRITE:
    return go(s, pi, r == OK ? P_LINK : P_WROTE);
  case P_WROTE:
    /* the version decides:  written;  not, its claim aborted, so that it
     * never is;  aborted already, by it or by who took over, which the head
     * tells */
    return go(s, pi, wrote ? P_LINK : i.claim == TOKEN ? P_ABORT_OWN :
	      P_RELEASE);
  case P_ABORT_OWN:
    return go(s, pi, r == OK ? P_RELEASE : P_WROTE);
  case P_RELEASE:
    return r == OK ? go(s, pi, P_DEL) : stopped(s, pi);
  case P_UNPLACE: case P_DEL:
    /* the hint goes only once the claim's end is known:  deleted, or none
     * there.  Refused, whoever took over has aborted it, and it is there
     * yet */
    return r == OK || r == ABSENT || FSIO_SKIP_CHECK(TAKEOVER_KEEPS_HINT) ?
      go(s, pi, P_DROP) : stopped(s, pi);
  case P_DROP:
    if (pi == A && p.retries && s.phase == READY_NOW && !s.fenced) {
      --p.retries;
      return publish(s, pi);
    }
    return stopped(s, pi);
  case P_LINK:
    if (r == MISMATCH) {
      p.expect = s.cur;
      return go(s, pi, P_RETARGET);
    }
    return go(s, pi, P_COMPLETE);
  case P_RETARGET:
    return r == OK ? go(s, pi, P_READ) : stopped(s, pi);
  case P_READ:
    p.tag = i.tag;
    p.changes = i.changes;
    return go(s, pi, P_REWRITE);
  case P_REWRITE:
    return go(s, pi, r == LOST ? P_READ : P_LINK);
  case P_COMPLETE:
    if (r != OK) {
      return stopped(s, pi);
    }
    if (s.hints.contains({pi, p.v})) {
      return go(s, pi, P_HINT_DROP);
    }
    return pi == A ? go(s, pi, DONE) : resolved(s, pi);
  case P_HINT_DROP:
    return pi == A ? go(s, pi, DONE) : resolved(s, pi);
  case P_HEAD:
    return pi == A || r != OK ? stopped(s, pi) : resolved(s, pi);
  case R_LOOK:
    /* as the head was when the call landed (`tag`, `changes`:  its phase and
     * version) */
    if (p.tag == BUILDING) {
      return go(s, pi, R_ABANDON);
    }
    if (p.tag == PUBLISHING) {
      return go(s, pi, R_TAKE);
    }
    if (p.tag == READY_NOW && pi == P) {
      return publish(s, pi);
    }
    return resolved(s, pi);
  case R_ABANDON:
    return r == OK ? resolved(s, pi) : go(s, pi, R_LOOK);
  case R_TAKE:
    if (r != OK) {
      return go(s, pi, R_LOOK);
    }
    if (!conf.versioned) {
      return go(s, pi, P_HEAD);
    }
    p.v = p.tag;
    p.expect = p.changes;
    if (FSIO_SKIP_CHECK(TAKEOVER_ABORTS_CLAIM)) {
      return publish(s, pi);
    }
    return go(s, pi, R_ABORT);
  case R_ABORT:
    if (r == OK || (r == REFUSED && FSIO_SKIP_CHECK(TAKEOVER_READS_AGAIN))) {
      return publish(s, pi);
    }
    return go(s, pi, R_REREAD);
  case R_REREAD:
    if (wrote) {
      return go(s, pi, P_LINK);
    }
    return i.claim == TOKEN ? go(s, pi, R_ABORT) : publish(s, pi);
  case R_JOIN:
    if (r == BUSY) {
      return go(s, pi, R_LOOK);
    }
    s.answered = true;
    return go(s, pi, DONE);
  case S_READ:
    if (!i.exists || wrote) {
      return go(s, pi, S_DROP);
    }
    p.tag = i.claim;
    return go(s, pi, S_DEL);
  case S_DEL:
    return go(s, pi, r == OK || r == ABSENT ? S_DROP : S_READ);
  default:
    return go(s, pi, DONE);
  }
}

/* a call lands, and its caller, if it still waits, takes the reply */
Viol land(State& s, const Op o)
{
  auto& p = s.procs[o.proc];
  auto& i = s.inst[o.v];
  u8 r = OK;
  u8 look = 0, look2 = 0;
  const bool head = on_head(o.kind);
  const bool resend = head && o.num <= s.applied[o.proc];
  const bool mine = s.owner == o.proc;
  auto apply = [&]() -> Viol {
    s.applied[o.proc] = o.num;
    if (o.proc == A && s.answered) {
      return fmt::format("A's {} applies on the head after the reclaim was "
			 "answered", op_name(o.kind));
    }
    return std::nullopt;
  };
  Viol bad;
  if (o.kind == LOOK || o.kind == FENCE) {
    s.fenced |= o.kind == FENCE;
    look = s.phase;
  } else if (head && o.proc == A && s.fenced) {
    r = REFUSED;
  } else if (resend) {
    if (o.kind == TAKE) {
      look = s.named;
      look2 = s.displaced;
    }
  } else {
    switch (o.kind) {
    case READY:
      if (s.phase == BUILDING && mine) {
	s.phase = READY_NOW;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case FREEZE:
      /* another's open keeps the shadow:  the pass runs once all are dead */
      if ((s.phase == READY_NOW && (!s.b_open || o.proc == P)) ||
	  (s.phase == PUBLISHING && mine && o.proc != A)) {
	s.phase = PUBLISHING;
	s.owner = o.proc;
	s.named = o.v;
	s.displaced = o.arg;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case PUBLISH_HEAD:
    case COMPLETE:
      if (s.phase == PUBLISHING && mine && (o.kind == PUBLISH_HEAD ||
					    s.named == o.v)) {
	s.phase = NONE;
	s.named = 0;
	s.content |= o.kind == PUBLISH_HEAD;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case RELEASE:
      if (s.phase == PUBLISHING && mine && s.named == o.v) {
	s.phase = READY_NOW;
	s.named = 0;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case RETARGET:
      if (s.phase == PUBLISHING && mine && s.named == o.v) {
	s.displaced = o.arg;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case ABANDON:
      if (s.phase == BUILDING) {
	s.phase = NONE;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case TAKE:
      if (s.phase == PUBLISHING) {
	s.owner = o.proc;
	look = s.named;
	look2 = s.displaced;
	bad = apply();
      } else {
	r = REFUSED;
      }
      break;
    case JOIN:
      if (s.phase == BUILDING || s.phase == PUBLISHING) {
	r = BUSY;
      } else {
	s.b_open = true;
	bad = apply();
      }
      break;
    case DATA:
      break;
    case HINT_ADD:
      s.hints.insert({o.proc, o.v});
      break;
    case HINT_DROP:
      s.hints.erase({o.owner, o.v});
      break;
    case CREATE:
      if (i.exists) {
	r = REFUSED;
      } else {
	i.exists = true;
	i.claim = TOKEN;
      }
      break;
    case WRITE:
      if (i.exists && i.claim == TOKEN) {
	i.claim = NO_CLAIM;
	i.written = i.data = true;
	++i.tag;
	for (const auto& [v, x] : s.inst) {
	  if (v != o.v && x.data) {
	    bad = fmt::format("the data written as v{} and v{}", v, o.v);
	  }
	}
      } else {
	r = REFUSED;
      }
      break;
    case ABORT:
      if (i.exists && i.claim == TOKEN) {
	i.claim = ABORTED;
      } else {
	r = REFUSED;
      }
      break;
    case REWRITE:
      if (!i.written || (i.tag != o.tag &&
			 !FSIO_SKIP_CHECK(TAKEOVER_REWRITE_ID_TAG))) {
	r = REFUSED;
      } else {
	if (i.changes > o.changes) {
	  bad = fmt::format("a late rewrite of v{} undoes a change of its "
			    "attributes", o.v);
	}
	++i.tag;
      }
      break;
    case DEL:
      if (!i.exists || i.written) {
	r = ABSENT;			// no claim there
      } else if (i.claim == o.arg) {
	i = Instance{};
      } else {
	r = REFUSED;			// another's:  its end is not known
      }
      break;
    case LINK:
      if (!i.written) {
	r = ABSENT;
      } else if (s.cur == o.v) {
	break;			// done already
      } else if (s.cur != o.arg) {
	r = MISMATCH;
      } else {
	s.cur = o.v;
      }
      break;
    }
  }
  if (bad || o.late || !p.up) {
    return bad;
  }
  if (o.kind == LOOK || o.kind == FENCE || o.kind == TAKE) {
    p.tag = look;
    p.changes = look2;
  }
  const Instance seen = i;
  reply(s, o.proc, r, seen);
  return std::nullopt;
}

using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

bool in_flight(const State& s, u8 pi)
{
  return std::any_of(s.net.begin(), s.net.end(),
		     [pi](const Op& o) { return o.proc == pi; });
}

/* a hint `pi` can take further:  its version there, but the head's own, or
 * never to be */
std::optional<std::pair<u8, u8>> sweepable(const State& s, u8 pi)
{
  for (const auto& [o, v] : s.hints) {
    const bool own = o == pi;
    if (!own && (pi != P || s.procs[o].up || in_flight(s, o))) {
      continue;
    }
    if (s.phase == PUBLISHING && s.named == v) {
      continue;
    }
    const auto i = s.inst.find(v);
    if (own && s.procs[pi].unsure.contains(v) &&
	(i == s.inst.end() || !i->second.exists)) {
      continue;			// its create may still land
    }
    return std::pair{o, v};
  }
  return std::nullopt;
}

void actions(const State& s0, const Add& add)
{
  for (size_t n = 0; n < s0.net.size(); ++n) {
    const auto& o = s0.net[n];
    const auto what = fmt::format("{}'s {}{}{}", pname(o.proc), op_name(o.kind),
				  o.v ? fmt::format(" v{}", o.v) : "",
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
	s.net[n].late = true;
	reply(s, s.net[n].proc, LOST, Instance{});
	return std::nullopt;
      }, true);
    }
  }
  const auto& a = s0.procs[A];
  const auto& b = s0.procs[B];
  if (a.up && a.step == IDLE) {
    add("A readies its shadow", [](State& s) -> Viol {
      go(s, A, A_READY);
      return std::nullopt;
    }, false);
  }
  for (u8 pi : {A, B}) {
    const auto& p = s0.procs[pi];
    if (p.up && p.step != DONE && (pi == A || p.step != IDLE) &&
	s0.crashes < conf.crashes) {
      add(fmt::format("{} crashes", pname(pi)), [pi](State& s) -> Viol {
	++s.crashes;
	s.procs[pi].up = s.procs[pi].waiting = false;
	for (auto& o : s.net) {
	  o.late |= o.proc == pi;
	}
	return std::nullopt;
      }, true);
    }
  }
  if (a.up && !a.cut && s0.cuts < conf.cuts) {
    add("A is cut off, and goes on", [](State& s) -> Viol {
      ++s.cuts;
      s.procs[A].cut = true;
      return std::nullopt;
    }, true);
  }
  if ((!a.up || a.cut) && !s0.over && b.up && b.step == IDLE) {
    add("B takes A over", [](State& s) -> Viol {
      go(s, B, R_LOOK);
      return std::nullopt;
    }, false);
  }
  const bool b_quiet = !b.up || b.step == IDLE || b.step == DONE;
  if ((!a.up || a.cut) && !s0.over && !in_flight(s0, A) && b_quiet) {
    add("A's window ends", [](State& s) -> Viol {
      s.over = true;
      s.procs[A].up = false;
      s.fenced = false;
      return std::nullopt;
    }, false);
  }
  const auto& pass = s0.procs[P];
  if (s0.over && b_quiet && !in_flight(s0, A) && !pass.waiting &&
      (b.up || !in_flight(s0, B)) && !(s0.b_open && b.up) &&
      s0.phase != NONE && !(b.up && b.step == DONE && s0.phase == READY_NOW)) {
    add("the pass finishes the shadow", [](State& s) -> Viol {
      go(s, P, R_LOOK);
      return std::nullopt;
    }, false);
  }
  for (u8 pi : {A, B, P}) {
    const auto& p = s0.procs[pi];
    if (!p.up || p.waiting || (pi == P ? !s0.over : p.step != DONE)) {
      continue;
    }
    if (const auto h = sweepable(s0, pi)) {
      add(fmt::format("{} sweeps {}'s v{}", pname(pi), pname(h->first),
		      h->second), [pi, h](State& s) -> Viol {
	auto& p = s.procs[pi];
	p.sweeps = h->first;
	p.v = h->second;
	go(s, pi, S_READ);
	return std::nullopt;
      }, false);
    }
  }
  if (conf.versioned && s0.attrs < conf.attrs && s0.cur) {
    add("an attribute change of the current version", [](State& s) -> Viol {
      ++s.attrs;
      auto& i = s.inst[s.cur];
      ++i.tag;
      ++i.changes;
      return std::nullopt;
    }, true);
  }
  if (conf.versioned && s0.puts < conf.puts) {
    add("an S3 PUT", [](State& s) -> Viol {
      ++s.puts;
      const u8 v = s.next_v++;
      s.inst[v] = Instance{.exists = true, .written = true, .tag = 1};
      s.cur = v;
      return std::nullopt;
    }, true);
  }
}

Viol check_end(const State& s)
{
  if (s.phase == BUILDING || s.phase == PUBLISHING) {
    return std::string("the shadow left being built or published");
  }
  if (s.procs[B].up && s.procs[B].step != IDLE && !s.answered) {
    return std::string("the reclaim never answered");
  }
  if (s.acked && s.phase == NONE) {
    const bool there = conf.versioned ?
      std::any_of(s.inst.begin(), s.inst.end(),
		  [](const auto& i) { return i.second.data; }) : s.content;
    if (!there) {
      return std::string("a write answered, and not published");
    }
  }
  for (const auto& [v, i] : s.inst) {
    if (i.claim != NO_CLAIM) {
      return fmt::format("v{}'s claim left at the end", v);
    }
  }
  for (const auto& [o, v] : s.hints) {
    if (!(s.procs[o].up && s.procs[o].unsure.contains(v))) {
      return fmt::format("{}'s hint of v{} left at the end", pname(o), v);
    }
  }
  return std::nullopt;
}

State initial()
{
  return State{};
}

} // namespace takeover
