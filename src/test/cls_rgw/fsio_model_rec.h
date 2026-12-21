// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_REC=1:  recording what a write changed (the recovery core's
 * design, part 2):  the shadow's size and time on its attribute clone, the
 * truncate's intent beside them, and the change value.  On its own, as
 * fsio_model_shut.h;  shutting a gateway out is there.
 *
 * One shadow of two data objects, each a cell holding one write or nothing.
 * Every gateway has a client with FSIO_MODEL_ROLES' digit of calls to make,
 * any of:  an unstable write of a cell, a truncate to 0 or 1 cells, a change
 * of the head's attributes, a look at the file.  A commit comes whenever
 * something is unrecorded, and at the close.  The last close publishes.
 *
 * Data goes first, then the record, then the answer.  An update of the
 * record names the truncate count as it was when its data was sent;  behind
 * it, the gateway looks at what is left of its data.  Who finds a truncate's
 * intent finishes it.
 *
 * Checked:
 *  - a truncate that has been finished removes nothing written since;
 *  - a commit answered, the recorded size covers what it wrote, if that is
 *    still there;  and never shows a truncate undone;
 *  - a client that finds the change value it knows has what was answered
 *    before it looked, and the same attributes;
 *  - the change value a client finds never goes back, over a publish too;
 *  - published, the size is the recorded one, nothing being unrecorded. */

namespace rec {

using u8 = uint8_t;

struct Cfg {
  bool on = false;
  int crashes = 1;
} conf;

enum OpKind : u8 { HEAD_READ, SETATTR, PUBLISH,	// the head
		   CLONE_READ, RECORD, TBEGIN, TDONE,	// the attribute clone
		   WRITE, CUT, EXTEND, LOOK };			// a cell

const char* op_name(u8 k)
{
  static const char* n[] = {"head-read", "setattr", "publish", "clone-read",
    "record", "truncate-begin", "truncate-done", "write", "cut", "extend", "look"};
  return n[k];
}

struct Op {
  u8 kind = 0, gw = 0, cell = 0;
  u8 w = 0;			// a write
  u8 size = 0, tc = 0;		// a record's, or a truncate's and its number
  u8 object() const {
    return kind <= PUBLISH ? 0 : kind <= TDONE ? 1 : 2 + cell;
  }
};

enum Reply : u8 { OK, STALE, INTENT };

enum Step : u8 { IDLE, WRITING, SETTING, RECORDING, LOOKING_BACK, BEGINNING,
		 CUTTING, FINISHING, SEE_HEAD, SEE_CLONE, SEE_CELLS,
		 CLOSING, PUBLISHING, CLOSED };

struct Gw {
  bool up = true;
  u8 left = 0;			// the client's calls to make
  u8 step = IDLE, then = IDLE;	// and what a truncate's finish goes back to
  u8 cell = 0, w = 0;
  u8 tc = 0;			// the truncate count last read
  /* written and not recorded:  the size, and the count as its first was
   * sent */
  u8 unrec = 0, unrec_tc = 0;
  std::array<u8, 2> mine{};	// the writes themselves
  bool closing = false;
  /* a truncate, its own or one it finishes */
  u8 t_size = 0, t_n = 0, want = 0;
  bool truncating = false;
  /* the client's cache, and the look under way */
  u8 value = 0, c_head = 0, c_clone = 0;
  std::array<u8, 2> cached{};	// the versions
  u8 s_head = 0, s_clone = 0;
  bool s_none = false;
  std::array<u8, 2> acked_at_start{};
  bool operator==(const Gw&) const = default;
};

struct State {
  std::vector<Gw> gws;
  std::vector<Op> net;
  /* RADOS */
  u8 head = 1;			// the head's time
  bool shadow = true;
  u8 time = 1, size = 1, tc = 0;
  bool intent = false;
  u8 i_size = 0, i_n = 0;
  std::array<u8, 2> cell{1, 0};		// the write there, 0 none
  std::array<u8, 2> there{1, 0};	// the object exists and has a length
  std::array<u8, 2> cut_n{};		// the last truncate that touched it
  u8 pub_size = 0;
  /* ghosts */
  std::array<u8, 2> ver{1, 0};	// times each cell changed
  std::array<u8, 2> acked{};	// the version as of the last answered change
  std::map<u8, u8> landed;	// a write answered or not, its version
  u8 next_w = 2, last_t = 0xff;	// the last truncate's size, nothing recorded
				// past it since
  int crashes = 0;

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
  for (const auto& g : gws) {
    p(g.up); p(g.left); p(g.step); p(g.then); p(g.cell); p(g.w); p(g.tc);
    p(g.unrec); p(g.unrec_tc); p(g.mine); p(g.closing); p(g.t_size); p(g.t_n);
    p(g.want); p(g.truncating); p(g.value); p(g.c_head); p(g.c_clone);
    p(g.cached); p(g.s_head); p(g.s_clone); p(g.s_none); p(g.acked_at_start);
  }
  p(net.size());
  for (const auto& o : net) {
    p(o);
  }
  p(head); p(shadow); p(time); p(size); p(tc); p(intent); p(i_size); p(i_n);
  p(cell); p(there); p(cut_n); p(pub_size); p(ver); p(acked);
  for (const auto& [w, v] : landed) { p(w); p(v); }
  p(next_w); p(last_t); p(crashes);
  encode(s, bl);
}

std::string State::show() const
{
  return fmt::format("head t{}  clone t{} size {} count {}{}  cells w{} w{}",
		     head, time, size, tc, intent ?
		     fmt::format(" intent {} to {}", i_n, i_size) : "",
		     cell[0], cell[1]);
}

u8 extent(const State& s) { return s.there[1] ? 2 : s.there[0] ? 1 : 0; }

void send(State& s, u8 gi, Op o)
{
  o.gw = gi;
  s.net.push_back(o);
}

void begin_finish(State& s, u8 gi, u8 size, u8 n, u8 then)
{
  auto& g = s.gws[gi];
  g.t_size = size;
  g.t_n = n;
  g.then = then;
  g.step = CUTTING;
  send(s, gi, Op{.kind = CUT, .cell = size, .size = size, .tc = n});
}

void send_record(State& s, u8 gi)
{
  auto& g = s.gws[gi];
  g.step = RECORDING;
  send(s, gi, Op{.kind = RECORD, .size = g.unrec, .tc = g.unrec_tc});
}

/* recorded, or nothing left to record */
Viol recorded(State& s, u8 gi)
{
  auto& g = s.gws[gi];
  for (u8 i = 0; i < 2; ++i) {
    if (!g.mine[i]) {
      continue;
    }
    s.acked[i] = std::max(s.acked[i], s.landed[g.mine[i]]);
    if (s.cell[i] == g.mine[i] && s.shadow && s.size < i + 1) {
      return fmt::format("w{} committed, the recorded size {} without it",
			 g.mine[i], s.size);
    }
  }
  g.mine = {};
  g.unrec = g.unrec_tc = 0;
  g.step = IDLE;
  if (g.closing) {
    g.step = CLOSED;
    if (std::all_of(s.gws.begin(), s.gws.end(), [&](const Gw& x) {
	  return !x.up || x.step == CLOSED;
	})) {
      g.step = CLOSING;
      send(s, gi, Op{.kind = CLONE_READ});
    }
  }
  return std::nullopt;
}

Viol saw(State& s, u8 gi)
{
  auto& g = s.gws[gi];
  g.step = IDLE;
  const u8 value = g.s_head + (g.s_none ? g.s_head : g.s_clone);
  if (value < g.value) {
    return fmt::format("gw{}'s client finds the change value gone back",
		       gi + 1);
  }
  if (value == g.value) {
    if (g.s_head != g.c_head || (g.s_none ? g.s_head : g.s_clone) !=
	g.c_clone) {
      return fmt::format("one change value for two states, at gw{}", gi + 1);
    }
    for (u8 i = 0; i < 2; ++i) {
      if (g.cached[i] < g.acked_at_start[i]) {
	return fmt::format("gw{}'s client trusts old data in cell {}",
			   gi + 1, i);
      }
    }
    return std::nullopt;
  }
  g.value = value;
  g.c_head = g.s_head;
  g.c_clone = g.s_none ? g.s_head : g.s_clone;
  g.step = SEE_CELLS;
  g.cell = 0;
  send(s, gi, Op{.kind = LOOK, .cell = 0});
  return std::nullopt;
}

/* an op lands, and its gateway, if there, takes the reply and goes on */
Viol land(State& s, const Op o)
{
  auto& g = s.gws[o.gw];
  u8 r = OK;
  switch (o.kind) {
  case SETATTR:
    ++s.head;
    break;
  case PUBLISH:
    s.pub_size = extent(s);
    if (s.pub_size != s.size &&
	std::all_of(s.gws.begin(), s.gws.end(), [](const Gw& x) {
	  return x.up;
	})) {
      return fmt::format("published with size {}, recorded {}", s.pub_size,
			 s.size);
    }
    s.head = std::max(s.head, s.time) + 1;
    s.shadow = false;
    break;
  case RECORD:
    if (s.intent) {
      r = INTENT;
    } else if (o.tc != s.tc) {
      r = STALE;
    } else {
      if (o.size > s.size) {
	s.size = o.size;
      }
      ++s.time;
      if (s.last_t < s.size && extent(s) < s.size) {
	return fmt::format("a truncate to {} undone by a late record of {}",
			   s.last_t, o.size);
      }
      s.last_t = 0xff;
    }
    break;
  case TBEGIN:
    if (s.intent) {
      r = INTENT;
    } else {
      s.intent = true;
      s.i_size = o.size;
      s.i_n = s.tc + 1;
    }
    break;
  case TDONE:
    if (s.intent && s.i_n == o.tc) {
      s.intent = false;
      s.size = s.i_size;
      s.tc = s.i_n;
      ++s.time;
      s.last_t = s.size;
    }
    break;
  case WRITE:
    s.cell[o.cell] = o.w;
    s.there[o.cell] = 1;
    s.landed[o.w] = ++s.ver[o.cell];
    break;
  case CUT:
    /* each object keeps the number of the last truncate that cut it:  that
     * one again, or an older one, changes nothing */
    if (o.tc <= s.cut_n[o.cell]) {
      break;
    }
    s.cut_n[o.cell] = o.tc;
    s.there[o.cell] = 0;
    if (s.cell[o.cell]) {
      if (s.tc >= o.tc) {
	return fmt::format("truncate {}, finished already, removes w{}", o.tc,
			   s.cell[o.cell]);
      }
      s.cell[o.cell] = 0;
      ++s.ver[o.cell];
    }
    break;
  case EXTEND:			// the new end's object, made if it is not there
    if (o.tc > s.cut_n[o.cell]) {
      s.cut_n[o.cell] = o.tc;
      s.there[o.cell] = 1;
    }
    break;
  }
  if (!g.up) {
    return std::nullopt;
  }
  switch (g.step) {
  case WRITING:
    if (!g.unrec) {
      g.unrec_tc = g.tc;
    }
    g.unrec = std::max<u8>(g.unrec, o.cell + 1);
    g.mine[o.cell] = o.w;
    g.step = IDLE;
    break;
  case SETTING:
    g.step = IDLE;
    break;
  case RECORDING:
    if (r == INTENT) {
      begin_finish(s, o.gw, s.i_size, s.i_n, RECORDING);
    } else if (r == STALE) {
      g.tc = g.unrec_tc = s.tc;
      g.unrec = 0;
      g.step = LOOKING_BACK;
      g.cell = g.mine[0] ? 0 : 1;
      send(s, o.gw, Op{.kind = LOOK, .cell = g.cell});
    } else {
      return recorded(s, o.gw);
    }
    break;
  case LOOKING_BACK:
    if (s.there[o.cell]) {
      g.unrec = std::max<u8>(g.unrec, o.cell + 1);
    }
    if (o.cell == 0 && g.mine[1]) {
      g.cell = 1;
      send(s, o.gw, Op{.kind = LOOK, .cell = 1});
    } else {
      send_record(s, o.gw);
    }
    break;
  case BEGINNING:
    begin_finish(s, o.gw, s.i_size, s.i_n, r == INTENT ? BEGINNING : IDLE);
    break;
  case CUTTING:
    /* what is past the new end, then the object at the end */
    if (o.kind == CUT && o.cell == 0) {
      send(s, o.gw, Op{.kind = CUT, .cell = 1, .size = g.t_size, .tc = g.t_n});
    } else if (o.kind == CUT && g.t_size) {
      send(s, o.gw, Op{.kind = EXTEND, .cell = u8(g.t_size - 1),
		       .size = g.t_size, .tc = g.t_n});
    } else {
      g.step = FINISHING;
      send(s, o.gw, Op{.kind = TDONE, .size = g.t_size, .tc = g.t_n});
    }
    break;
  case FINISHING:
    if (g.then == RECORDING) {
      send_record(s, o.gw);
    } else if (g.then == BEGINNING) {
      g.step = BEGINNING;
      send(s, o.gw, Op{.kind = TBEGIN, .size = g.want});
    } else if (g.then == CLOSING) {
      g.step = CLOSING;
      send(s, o.gw, Op{.kind = CLONE_READ});
    } else {
      /* answered:  what it cut was cut */
      g.step = IDLE;
      for (u8 i = g.t_size; i < 2; ++i) {
	if (!s.cell[i]) {
	  s.acked[i] = s.ver[i];
	}
      }
    }
    break;
  case SEE_HEAD:
    g.s_head = s.head;
    g.s_none = !s.shadow;
    g.step = SEE_CLONE;
    if (g.s_none) {
      return saw(s, o.gw);
    }
    send(s, o.gw, Op{.kind = CLONE_READ});
    break;
  case SEE_CLONE:
    if (!s.shadow) {			// published since:  the head again
      g.step = SEE_HEAD;
      send(s, o.gw, Op{.kind = HEAD_READ});
      break;
    }
    g.s_clone = s.time;
    return saw(s, o.gw);
  case SEE_CELLS:
    g.cached[o.cell] = s.ver[o.cell];
    if (o.cell == 0) {
      send(s, o.gw, Op{.kind = LOOK, .cell = 1});
    } else {
      g.step = IDLE;
    }
    break;
  case CLOSING:
    if (s.intent) {
      begin_finish(s, o.gw, s.i_size, s.i_n, CLOSING);
    } else {
      g.step = PUBLISHING;
      send(s, o.gw, Op{.kind = PUBLISH});
    }
    break;
  case PUBLISHING:
    g.step = CLOSED;
    break;
  }
  return std::nullopt;
}

using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

void actions(const State& s0, const Add& add)
{
  for (size_t i = 0; i < s0.net.size(); ++i) {
    const auto& o = s0.net[i];
    if (std::any_of(s0.net.begin(), s0.net.begin() + i, [&](const Op& e) {
	  return e.gw == o.gw && e.object() == o.object();
	})) {
      continue;
    }
    add(fmt::format("gw{} {}{}{}", o.gw + 1, op_name(o.kind),
		    o.object() >= 2 ? fmt::format(" cell {}", o.cell) : "",
		    o.w ? fmt::format(" w{}", o.w) : ""),
	[i](State& s) -> Viol {
      const Op o = s.net[i];
      s.net.erase(s.net.begin() + i);
      return land(s, o);
    }, false);
  }
  for (u8 gi = 0; gi < s0.gws.size(); ++gi) {
    const auto& g = s0.gws[gi];
    const auto name = fmt::format("gw{}", gi + 1);
    if (!g.up) {
      continue;
    }
    if (s0.crashes < conf.crashes && g.step != CLOSED) {
      add(name + " crashes", [gi](State& s) -> Viol {
	++s.crashes;
	const auto left = s.gws[gi].left;
	s.gws[gi] = Gw{};
	s.gws[gi].up = false;
	s.gws[gi].left = left;
	return std::nullopt;
      }, true);
    }
    /* its last peer having died, a closed gateway publishes (the pass) */
    if (g.step == CLOSED && s0.shadow &&
	std::all_of(s0.gws.begin(), s0.gws.end(), [](const Gw& x) {
	  return !x.up || x.step == CLOSED;
	})) {
      add(name + " publishes for the dead", [gi](State& s) -> Viol {
	s.gws[gi].step = CLOSING;
	send(s, gi, Op{.kind = CLONE_READ});
	return std::nullopt;
      }, false);
    }
    if (g.step != IDLE) {
      continue;
    }
    if (g.unrec) {
      add(name + " commits", [gi](State& s) -> Viol {
	send_record(s, gi);
	return std::nullopt;
      }, false);
    }
    add(name + " closes", [gi](State& s) -> Viol {
      auto& g = s.gws[gi];
      g.closing = true;
      g.left = 0;
      if (g.unrec) {
	send_record(s, gi);
	return std::nullopt;
      }
      return recorded(s, gi);
    }, false);
    if (!g.left) {
      continue;
    }
    for (u8 c = 0; c < 2; ++c) {
      add(fmt::format("{} is asked to write cell {}", name, c),
	  [gi, c](State& s) -> Viol {
	auto& g = s.gws[gi];
	--g.left;
	g.step = WRITING;
	send(s, gi, Op{.kind = WRITE, .cell = c, .w = s.next_w++});
	return std::nullopt;
      }, false);
      add(fmt::format("{} is asked to truncate to {}", name, c),
	  [gi, c](State& s) -> Viol {
	auto& g = s.gws[gi];
	--g.left;
	g.step = BEGINNING;
	g.want = c;
	send(s, gi, Op{.kind = TBEGIN, .size = c});
	return std::nullopt;
      }, false);
    }
    add(name + " is asked to set attributes", [gi](State& s) -> Viol {
      auto& g = s.gws[gi];
      --g.left;
      g.step = SETTING;
      send(s, gi, Op{.kind = SETATTR});
      return std::nullopt;
    }, false);
    add(name + "'s client looks", [gi](State& s) -> Viol {
      auto& g = s.gws[gi];
      --g.left;
      g.step = SEE_HEAD;
      g.acked_at_start = s.acked;
      send(s, gi, Op{.kind = HEAD_READ});
      return std::nullopt;
    }, false);
  }
}

Viol check_end(const State& s)
{
  if (s.shadow && std::any_of(s.gws.begin(), s.gws.end(),
			      [](const Gw& g) { return g.up; })) {
    return std::string("the shadow left unpublished at the end");
  }
  return std::nullopt;
}

State initial(const std::string& roles)
{
  State s;
  for (char c : roles) {
    Gw g;
    g.left = c - '0';
    s.gws.push_back(g);
  }
  return s;
}

} // namespace rec
