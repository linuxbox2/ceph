// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_LATE_OPEN=1:  a lock call that meets the open of a dead gateway,
 * applied after that gateway's window ended (RADOS design §4.3a, 1.2;  the
 * locking design §9;  DECISIONS 2026-12-30).  On its own, as
 * fsio_model_vchange.h, by the class's own calls.
 *
 * Gateway D sends its client's open, a reader's or a writer's
 * (FSIO_MODEL_LATE_OPEN_WRITER), and loses contact:  RADOS applies it at any
 * time after.  FSIO_MODEL_LATE_OPEN_MOVES:  it is a reclaim from A, dead before,
 * and brings the client's lock and deny.  D is declared dead, its state here
 * expired;  its window ends, what is left of it goes, and its key.  A's window ends
 * too, before or after.
 *
 * G, alive, has the file open for a client of its own, and never opens it again.
 * That client asks for a share deny, a delegation or a lock, and gives it up.
 * Where it conflicts with what another gateway recorded there, G looks up that
 * gateway:  one declared dead, its window over, or without a key, is cleared as
 * an open that met it would, and G asks once more.  L, alive, has the file open now
 * and then, and a deny of reads with it.
 *
 * Checked:
 *  - no request conflicts with a gateway whose window is over, after G looked;
 *  - nothing of a gateway's goes before its window's end but its opens, held;
 *  - nothing of L's goes that L did not give up;
 *  - at the end, nothing conflicts with D's late open:  G's client is granted all it
 *    asks for, L gone.
 *
 * Limits:  one file, one late open;  G's look and its clearing are one step, as
 * each call that clears names only what is declared dead for good. */

namespace lateopen {

using u8 = uint8_t;
using deny_t = rgw::fsio::lock_deny;
using deleg_t = rgw::fsio::lock_deleg;

struct Cfg {
  bool on = false, writer = false, moves = false;
  int asks = 2, visits = 1;
} conf;

constexpr uint64_t A = 1, D = 2, G = 3, L = 4;

enum Life : u8 { ALIVE, DECLARED, OVER };
enum Ask : u8 { DENY_READ, DENY_WRITE, DELEG_READ, DELEG_WRITE, LOCK, ASKS };
constexpr const char* ask_names[] = {"a deny of reads", "a deny of writes",
				     "a read delegation", "a write delegation",
				     "a write lock"};

struct State {
  cls_rgw_fsio_head head;
  std::map<uint64_t, u8> life{{A, OVER}, {D, ALIVE}};
  bool flying = true;		// D's open, sent and not applied
  bool l_open = false;
  u8 asks = 0, visits = 0;
  std::map<uint64_t, uint64_t> seq;

  void key(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(head, bl); encode(life, bl); encode(flying, bl); encode(l_open, bl);
    encode(asks, bl); encode(visits, bl);
  }
  std::string show() const {
    return fmt::format("D's open {}, D {}, L {}", flying ? "in flight" : "landed",
		       life.at(D), l_open ? "has the file open" : "away");
  }
};

using Viol = std::optional<std::string>;
using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

const char* gname(uint64_t g)
{
  static constexpr const char* names[] = {"-", "A", "D", "G", "L"};
  return names[g];
}

/* the class's call, all or nothing */
template <typename F>
int call(State& s, F f)
{
  const auto was = s.head;
  cls_rgw_fsio_effects fx;
  const int r = f(fx);
  if (r < 0) {
    s.head = was;
  }
  return r;
}

int lockf(State& s, uint64_t by, const cls_rgw_fsio_lockf_delta& d,
	  boost::container::flat_set<uint64_t> expired = {})
{
  fsio::lockf_in in;
  in.incarnation = by;
  in.delta = d;
  in.seq = ++s.seq[by] + 100;
  in.handles = {1};
  in.expired = std::move(expired);
  fsio::lockf_out out;
  const int r = call(s, [&](auto& fx) {
    return fsio::lockf_apply(s.head, in, out, fx);
  });
  return r == 0 && out.refused ? -EAGAIN : r;
}

rgw::fsio::lock_client client_of(uint64_t gw, uint64_t id, const char* owner)
{
  rgw::fsio::lock_client c;
  c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
  c.incarnation = gw;
  c.client_id = id;
  c.client_owner = owner;
  return c;
}

rgw::fsio::lock_row next_row(const State& s, uint64_t gw)
{
  return s.head.lockf ? s.head.lockf->table.next_row(gw) :
    rgw::fsio::lock_row{gw, 1};
}

/* a client's rows:  a lock of the whole file, or a deny */
cls_rgw_fsio_lockf_delta lock_delta(const State& s, uint64_t gw,
				    const rgw::fsio::lock_client& c,
				    rgw::fsio::lock_type type)
{
  cls_rgw_fsio_lockf_delta d;
  const auto row = next_row(s, gw);
  const rgw::fsio::lock_row orow{gw, row.n + 1};
  d.add_clients[row] = c;
  rgw::fsio::lock_owner o;
  o.row = row;
  o.open_id = 1;
  o.owner = "lo";
  o.open_owner = "oo";
  d.add_owners[orow] = o;
  d.lock_ops.push_back({rgw::fsio::lock_op::LOCK, orow, type, {0, 0, true}});
  return d;
}

bool holds_any(const State& s, uint64_t gw)
{
  if (const auto o = s.head.opens.find(gw); o != s.head.opens.end() &&
      (!o->second.handles.empty() || o->second.holds_access())) {
    return true;
  }
  return s.head.lockf &&
    std::any_of(s.head.lockf->table.clients.begin(),
		s.head.lockf->table.clients.end(),
		[gw](const auto& c) { return c.first.incarnation == gw; });
}

/* what G's client asks for conflicts with what `gw` recorded */
bool conflicts(const State& s, uint64_t gw, u8 what)
{
  bool access = false, writer = false;
  if (const auto i = s.head.opens.find(gw); i != s.head.opens.end()) {
    access = i->second.holds_access();
    writer = i->second.held_writers > 0;
    for (const auto& [n, h] : i->second.handles) {
      for (const auto& [cs, b] : h.chunk_sets) {
	access = access || b.readers || b.writers;
	writer = writer || b.writers;
      }
    }
  }
  bool locks = false;
  if (s.head.lockf) {
    for (const auto& [row, o] : s.head.lockf->table.owners()) {
      locks = locks || row.incarnation == gw;
    }
  }
  switch (what) {
  case LOCK:
    return locks;
  case DENY_READ:
    return access;
  case DELEG_WRITE:
    return access || locks;
  default:
    return writer;
  }
}

/* the pass over the head for `gw`, declared dead:  its opens go, held till its
 * window's end;  `over`, that too, and its rows */
int clear(State& s, uint64_t gw, bool over)
{
  fsio::expired_t e;
  e.add_declared(gw);
  auto expire = [&](bool end) {
    return call(s, [&](auto& fx) {
      fsio::expire_out out;
      return fsio::expire(s.head, {99, 0}, e, std::nullopt, out, fx, end);
    });
  };
  if (int r = expire(false); r < 0 && r != -ENOENT) {
    return r;
  }
  if (!over) {
    return 0;
  }
  if (s.head.lockf) {
    cls_rgw_fsio_lockf_delta d;
    for (const auto& dg : s.head.lockf->table.delegs) {
      if (dg.row.incarnation == gw) {
	d.remove_delegs.push_back(dg);
      }
    }
    for (const auto& [row, c] : s.head.lockf->table.clients) {
      if (row.incarnation == gw) {
	d.remove_clients.push_back(row);
      }
    }
    if (!d.remove_clients.empty()) {
      if (int r = lockf(s, 99, d, {gw}); r < 0) {
	return r;
      }
    }
  }
  if (int r = expire(true); r < 0 && r != -ENOENT) {
    return r;
  }
  return call(s, [&](auto& fx) { return fsio::drop_seqs(s.head, gw, fx); });
}

/* G's client asks;  granted, given up at once */
int ask_once(State& s, u8 what)
{
  const auto c = client_of(G, 3, "g");
  cls_rgw_fsio_lockf_delta d;
  if (what == LOCK) {
    d = lock_delta(s, G, c, rgw::fsio::lock_type::WRITE);
  } else {
    const auto row = next_row(s, G);
    d.add_clients[row] = c;
    if (what == DELEG_READ || what == DELEG_WRITE) {
      d.add_delegs.push_back({row, what == DELEG_READ ? deleg_t::READ :
			      deleg_t::WRITE});
    } else {
      d.add_denies.push_back({row, 1, what == DENY_READ ? deny_t::READ :
			      deny_t::WRITE, "go"});
    }
  }
  return lockf(s, G, d);
}

Viol ask(State& s, u8 what)
{
  int r = ask_once(s, what);
  if (r < 0 && !FSIO_SKIP_CHECK(LOCK_CALL_LOOKS_UP)) {
    bool cleared = false;
    for (const auto gw : {A, D}) {
      if (s.life.at(gw) == OVER && conflicts(s, gw, what)) {
	if (const int e = clear(s, gw, true); e < 0) {
	  return fmt::format("clearing {} returned {}", gname(gw), e);
	}
	cleared = true;
      }
    }
    if (cleared) {
      r = ask_once(s, what);
    }
  }
  if (r == 0) {
    cls_rgw_fsio_lockf_delta d;
    for (const auto& dg : s.head.lockf->table.delegs) {
      if (dg.row.incarnation == G) {
	d.remove_delegs.push_back(dg);
      }
    }
    for (const auto& [row, c] : s.head.lockf->table.clients) {
      if (row.incarnation == G) {
	d.remove_clients.push_back(row);
      }
    }
    const int e = lockf(s, G, d);
    return e < 0 ? Viol(fmt::format("giving it up returned {}", e)) : Viol{};
  }
  if (r != -EAGAIN && r != -CLS_RGW_ERR_FSIO_CONFLICT) {
    return fmt::format("{} returned {}", ask_names[what], r);
  }
  for (const auto gw : {A, D}) {
    if (s.life.at(gw) == OVER && conflicts(s, gw, what)) {
      return fmt::format("{} conflicts with {}, its window over",
			 ask_names[what], gname(gw));
    }
  }
  if (!s.l_open && !conflicts(s, A, what) && !conflicts(s, D, what)) {
    return fmt::format("{} is not granted, and conflicts with nobody", ask_names[what]);
  }
  return std::nullopt;
}

int join(State& s, uint64_t gw, bool writer, bool moves)
{
  fsio::join_in in{{gw, 1}, 1, writer, gw, 10, {}};
  if (moves) {
    in.reclaim_client = "k";
    in.expired.add_declared(A);
    in.expired.last[A] = 1;
    auto& m = in.move.emplace();
    m.client = client_of(gw, 2, "k");
    m.open_owner = "oo";
    m.open_id = 1;
    m.first_row = 1;
    m.rows = 2;
  }
  fsio::join_out out;
  return call(s, [&](auto& fx) { return fsio::join(s.head, in, out, fx); });
}

void actions(const State& s0, const Add& add)
{
  if (s0.flying) {
    add("RADOS applies the open D sent", [](State& s) -> Viol {
      s.flying = false;
      const int r = join(s, D, conf.writer, conf.moves);
      /* fails:  fenced, L's deny, or A's window over */
      return r < 0 && r != -CLS_RGW_ERR_FSIO_FENCED && r != -ESRCH &&
	r != -CLS_RGW_ERR_FSIO_SHARE_DENIED && r != -CLS_RGW_ERR_FSIO_CONFLICT &&
	r != -CLS_RGW_ERR_FSIO_BUSY ?
	Viol(fmt::format("the late open returned {}", r)) : Viol{};
    }, false);
  }
  for (const auto gw : {A, D}) {
    if (s0.life.at(gw) == OVER) {
      continue;
    }
    const bool declares = s0.life.at(gw) == ALIVE;
    add(fmt::format("{}{}", gname(gw), declares ? " is declared dead" :
		    "'s window ends"),
	[gw, declares](State& s) -> Viol {
      const bool had = s.head.lockf && gw == A && !s.head.lockf->empty();
      const int r = clear(s, gw, !declares);
      if (r < 0) {
	return fmt::format("the pass over {} returned {}", gname(gw), r);
      }
      if (declares && had && !s.head.lockf) {
	return std::string("a lock went before its window's end");
      }
      s.life[gw] = declares ? DECLARED : OVER;
      return std::nullopt;
    }, false);
  }
  if (s0.asks < conf.asks) {
    for (u8 w = 0; w < ASKS; ++w) {
      add(fmt::format("G's client asks for {}", ask_names[w]),
	  [w](State& s) -> Viol {
	++s.asks;
	const bool l = s.l_open;
	if (auto v = ask(s, w)) {
	  return v;
	}
	if (l && !holds_any(s, L)) {
	  return std::string("L's open went");
	}
	return std::nullopt;
      }, false);
    }
  }
  if (!s0.l_open && s0.visits < conf.visits) {
    add("L's client opens the file, denying reads", [](State& s) -> Viol {
      ++s.visits;
      if (join(s, L, false, false) < 0) {
	return std::nullopt;
      }
      s.l_open = true;
      cls_rgw_fsio_lockf_delta d;
      const auto row = next_row(s, L);
      d.add_clients[row] = client_of(L, 4, "l");
      d.add_denies.push_back({row, 1, deny_t::READ, "lo"});
      (void)lockf(s, L, d);		// conflicts with G's open:  without it
      return std::nullopt;
    }, false);
  }
  if (s0.l_open) {
    add("L's client closes it", [](State& s) -> Viol {
      s.l_open = false;
      const auto& hs = s.head.opens.at(L).handles.at(1).chunk_sets;
      const auto cs = hs.begin()->first;
      fsio::leave_out out;
      const int r = call(s, [&](auto& fx) {
	return fsio::leave(s.head, {L, 1}, 2, cs, false, {}, out, fx, nullptr,
			   false, false, false);
      });
      return r < 0 ? Viol(fmt::format("L's close returned {}", r)) : Viol{};
    }, false);
  }
}

Viol check_end(const State& s0)
{
  auto s = s0;
  for (u8 w = 0; w < ASKS; ++w) {
    if (auto v = ask(s, w)) {
      return "at the end, " + *v;
    }
  }
  return std::nullopt;
}

State initial()
{
  State s;
  s.head.exists = true;
  s.head.id_tag = "t0";
  s.head.manifest.append("m");
  auto ok = [](int r, const char* what) {
    if (r < 0) {
      ADD_FAILURE() << what << ":  " << r;
    }
  };
  if (conf.moves) {
    ok(join(s, A, false, false), "A's open");
    ok(lockf(s, A, lock_delta(s, A, client_of(A, 1, "k"),
			      rgw::fsio::lock_type::READ)), "A's lock");
    s.life[A] = ALIVE;
  }
  ok(join(s, G, false, false), "G's open");
  return s;
}

} // namespace lateopen
