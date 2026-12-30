// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_VCHANGE=1:  on a versioned file, an NFS attribute change and an NFS
 * remove against a delegation (the locking design §6.3, (C3) and (C9);
 * DECISIONS 2026-12-29).  On its own, as fsio_model_nlm.h, by the class's own
 * calls:  the lock record is on the OLH head, a version's attributes on its own
 * object, so neither is one op.
 *
 * Gateways X and Y each make a change:  begun on the OLH head, written on the
 * instance, ended on the OLH head, by the OLH call a session's change makes anyway
 * or alone.  Y may remove the file (FSIO_MODEL_VCHANGE_REMOVES):  the OLH's change
 * made pending, the delegation looked at in that op, the marker linked in the
 * index, the OLH updated.  G has the file open;  its client is granted a
 * delegation, reads the attributes under it, and returns it, asked or not.  A
 * recall may be lost.  X or Y may crash anywhere (FSIO_MODEL_CRASHES), and is
 * declared dead, its state on the head expired.  FSIO_MODEL_LATE_LEFT:  or crash
 * with its change's start sent and not applied, which RADOS applies at any time
 * after, its window over and its hint gone (DECISIONS 2026-12-30).
 *
 * Checked:
 *  - no attribute is changed, and no marker linked, while G's client has a
 *    delegation;
 *  - once a change is answered, G's client is not answered the value before it;
 *  - no grant is refused by the start of a change of a gateway declared dead;
 *  - at the end, every change of a live gateway is answered, and the head lists
 *    none under way, but a start applied late that no grant has met.
 *
 * Limits:  a crashed gateway's write already sent does not land after it is
 * declared dead:  as an attribute change's anywhere, it is not fenced (FSIO
 * invariant 16a).  One version;  S3 changes and removes, which pass delegations,
 * not made. */

namespace vchange {

using u8 = uint8_t;

struct Cfg {
  bool on = false;
  int crashes = 1, grants = 2;
  bool removes = true, late_left = false;
} conf;

constexpr uint64_t X = 1, Y = 2, G = 3, EXP = 9;

enum Step : u8 { IDLE, BEGUN, WRITTEN,			// a change
		 PENDING, LINKED,				// a remove
		 ANSWERED, DEAD, EXPIRED };

struct Gw {
  u8 step = IDLE;
  u8 value = 0;			// what it writes
  bool removes = false;
  bool sent = false;		// its change's start, not applied as it crashed
  bool late = false;		// applied since it was declared dead
};

struct State {
  cls_rgw_fsio_head olh;
  cls_rgw_fsio_instance_head inst;
  std::map<uint64_t, Gw> gws{{X, {IDLE, 1}}, {Y, {IDLE, 2}}};
  u8 value = 0;			// the instance's, as its mode's low bits
  u8 marker = 0;		// linked in the index
  /* G's client:  granted, what it read under it;  a recall on its way */
  u8 has = 0, recall = 0;
  std::optional<u8> cache;
  std::set<u8> gone;		// ghost:  values an answered change replaced
  u8 tags = 0, crashes = 0, grants = 0;
  uint64_t seq = 1, row = 1;

  void key(ceph::buffer::list& bl) const;
  std::string show() const;
};

using Viol = std::optional<std::string>;

void State::key(ceph::buffer::list& bl) const
{
  using ceph::encode;
  encode(olh, bl);
  encode(inst.id_tag, bl);
  for (const auto& [i, g] : gws) {
    encode(g.step, bl); encode(g.removes, bl);
    encode(g.sent, bl); encode(g.late, bl);
  }
  encode(value, bl); encode(marker, bl); encode(has, bl); encode(recall, bl);
  encode(cache.has_value(), bl); encode(cache.value_or(0), bl);
  encode(gone, bl); encode(crashes, bl); encode(grants, bl);
}

char gname(uint64_t g) { return "-XYG"[g]; }

std::string State::show() const
{
  return fmt::format("value {}{}, {} changes under way{}{}", value,
		     marker ? ", removed" : "",
		     olh.hdr ? olh.hdr->attr_changes.size() : 0,
		     olh.olh_pending ? ", pending" : "",
		     has ? ", G's client has a delegation" : "");
}

int change_call(State& s, uint64_t g, fsio::replace_mode mode)
{
  fsio::replace_in in;
  in.mode = mode;
  in.caller = {g, 1};
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  return fsio::replace_head(s.olh, in, out, fx);
}

/* refused by the delegation:  recalled, and the client told to try again */
void refused(State& s)
{
  s.recall = 1;
}

using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

int lockf(State& s, uint64_t by, const cls_rgw_fsio_lockf_delta& d)
{
  fsio::lockf_in in;
  in.incarnation = by;
  in.delta = d;
  in.seq = ++s.seq;
  in.handles = {1};
  fsio::lockf_out out;
  cls_rgw_fsio_effects fx;
  const auto was = s.olh;
  const int r = fsio::lockf_apply(s.olh, in, out, fx);
  if (r < 0) {
    s.olh = was;
  }
  return r;
}

int expire_gw(State& s, uint64_t g)
{
  fsio::expired_t e;
  e.add_declared(g);
  fsio::expire_out out;
  cls_rgw_fsio_effects fx;
  return fsio::expire(s.olh, {EXP, 1}, e, std::nullopt, out, fx);
}

/* the gateways declared dead whose changes the head lists as under way */
std::vector<uint64_t> dead_changers(const State& s)
{
  std::vector<uint64_t> dead;
  if (s.olh.hdr) {
    for (const auto& c : s.olh.hdr->attr_changes) {
      if (s.gws.at(c.incarnation).step == EXPIRED) {
	dead.push_back(c.incarnation);
      }
    }
  }
  return dead;
}

void actions(const State& s0, const Add& add)
{
  for (const auto& [gi, g0] : s0.gws) {
    const uint64_t g = gi;
    if (g0.step == IDLE && !s0.recall) {	// else told to wait, again
      add(fmt::format("{} begins its change", gname(g)), [g](State& s) -> Viol {
	const int r = change_call(s, g, fsio::replace_mode::ATTR_CHANGE_BEGIN);
	if (r == -CLS_RGW_ERR_FSIO_DELEGATED) {
	  refused(s);
	  return std::nullopt;
	}
	if (r < 0) {
	  return fmt::format("the change's beginning returned {}", r);
	}
	s.gws.at(g).step = BEGUN;
	return std::nullopt;
      }, false);
      if (g == Y && conf.removes) {
	add("Y's remove makes the OLH's change pending", [](State& s) -> Viol {
	  auto& y = s.gws.at(Y);
	  if (fsio::remove_check(s.olh, Y) < 0) {
	    refused(s);
	    return std::nullopt;
	  }
	  s.olh.olh_pending = true;
	  y.removes = true;
	  y.step = PENDING;
	  return std::nullopt;
	}, false);
      }
    }
    if (g0.step == BEGUN) {
      add(fmt::format("{} writes the instance", gname(g)), [g](State& s) -> Viol {
	auto& x = s.gws.at(g);
	fsio::setattrs_in in;
	in.expected_id_tag = s.inst.id_tag;
	in.id_tag = fmt::format("i{}", ++s.tags);
	in.change.mode = 0600 + x.value;
	in.now = in.head_mtime = ceph::real_clock::from_time_t(100);
	if (const int r = fsio::setattrs_instance(s.inst, in); r < 0) {
	  return fmt::format("the change of the instance returned {}", r);
	}
	if (s.has) {
	  return fmt::format("{} changes an attribute while G's client has a "
			     "delegation", gname(g));
	}
	s.gone.insert(s.value);
	s.gone.erase(x.value);
	s.value = x.value;
	x.step = WRITTEN;
	return std::nullopt;
      }, false);
    }
    if (g0.step == WRITTEN) {
      for (const bool alone : {false, true}) {
	if (!alone && s0.olh.olh_removed) {
	  continue;			// ECANCELED:  the end alone
	}
	add(fmt::format("{} ends its change{}", gname(g), alone ? "" :
			" in the session's call"), [g, alone](State& s) -> Viol {
	  int r = 0;
	  if (alone) {
	    r = change_call(s, g, fsio::replace_mode::ATTR_CHANGE_END);
	  } else {
	    fsio::setattrs_olh_in in;
	    in.change.mode = 0600 + s.gws.at(g).value;
	    in.instance = "v1";
	    in.gateway = g;
	    in.changer = cls_rgw_fsio_handle{g, 1};
	    fsio::setattrs_olh_out out;
	    r = fsio::setattrs_olh(s.olh, in, out);
	  }
	  if (r < 0) {
	    return fmt::format("the change's end returned {}", r);
	  }
	  s.gws.at(g).step = ANSWERED;
	  return std::nullopt;
	}, false);
      }
    }
    if (g0.step == PENDING) {
      add("Y's marker is linked", [](State& s) -> Viol {
	if (s.has) {
	  return std::string("Y removes the file while G's client has a "
			     "delegation");
	}
	s.marker = 1;
	s.gws.at(Y).step = LINKED;
	return std::nullopt;
      }, false);
    }
    if (g0.step == LINKED) {
      add("Y updates the OLH", [](State& s) -> Viol {
	s.olh.olh_removed = true;
	s.olh.olh_instance.clear();
	s.olh.olh_pending = false;
	s.gws.at(Y).step = ANSWERED;
	return std::nullopt;
      }, false);
    }
    if (g0.step < ANSWERED && g0.step != IDLE && s0.crashes < conf.crashes) {
      add(fmt::format("{} crashes", gname(g)), [g](State& s) -> Viol {
	++s.crashes;
	s.gws.at(g).step = DEAD;
	return std::nullopt;
      }, true);
    }
    if (g0.step == IDLE && conf.late_left && s0.crashes < conf.crashes) {
      add(fmt::format("{} sends its change's start and crashes", gname(g)),
	  [g](State& s) -> Viol {
	++s.crashes;
	s.gws.at(g).step = DEAD;
	s.gws.at(g).sent = true;
	return std::nullopt;
      }, true);
    }
    if (g0.sent) {
      add(fmt::format("RADOS applies the start {} sent", gname(g)),
	  [g](State& s) -> Viol {
	auto& x = s.gws.at(g);
	x.sent = false;
	const int r = change_call(s, g, fsio::replace_mode::ATTR_CHANGE_BEGIN);
	if (r < 0 && r != -CLS_RGW_ERR_FSIO_DELEGATED) {
	  return fmt::format("the late start returned {}", r);
	}
	x.late = r == 0 && x.step == EXPIRED;
	return std::nullopt;
      }, false);
    }
    if (g0.step == DEAD) {
      add(fmt::format("{} is declared dead, its state expired", gname(g)),
	  [g](State& s) -> Viol {
	if (const int r = expire_gw(s, g); r < 0) {
	  return fmt::format("fsio_expire returned {}", r);
	}
	/* RGW's own:  the next to read a pending change completes or drops it */
	if (s.gws.at(g).removes) {
	  s.olh.olh_pending = false;
	  if (s.marker) {
	    s.olh.olh_removed = true;
	    s.olh.olh_instance.clear();
	  }
	}
	s.gws.at(g).step = EXPIRED;
	return std::nullopt;
      }, false);
    }
  }
  if (!s0.has && s0.grants < conf.grants && !s0.olh.olh_removed) {
    add("G grants its client a delegation", [](State& s) -> Viol {
      ++s.grants;
      cls_rgw_fsio_lockf_delta d;
      rgw::fsio::lock_client c;
      c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
      c.incarnation = G;
      c.client_id = 1;
      c.client_owner = "k";
      const auto row = s.olh.lockf ? s.olh.lockf->table.next_row(G) :
	rgw::fsio::lock_row{G, 1};
      d.add_clients[row] = c;
      d.add_delegs.push_back({row, rgw::fsio::lock_deleg::READ});
      int r = lockf(s, G, d);
      if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	/* as for a rename's hold:  whose change it is, looked up */
	const auto dead = dead_changers(s);
	if (!dead.empty() && !FSIO_SKIP_CHECK(CHANGE_OWNER_LOOKED_UP)) {
	  for (const auto g : dead) {
	    if (const int e = expire_gw(s, g); e < 0) {
	      return fmt::format("fsio_expire at a refused grant returned {}", e);
	    }
	    s.gws.at(g).late = false;
	  }
	  r = lockf(s, G, d);
	}
      }
      if (r == -CLS_RGW_ERR_FSIO_BUSY) {
	if (const auto dead = dead_changers(s); !dead.empty()) {
	  return fmt::format("a grant is refused by the change of {}, declared "
			     "dead", gname(dead.front()));
	}
	return std::nullopt;		// answered as none
      }
      if (r < 0) {
	return fmt::format("the grant returned {}", r);
      }
      s.has = 1;
      s.cache.reset();			// (L-4):  what it had cached, dropped
      return std::nullopt;
    }, false);
  }
  if (s0.has) {
    if (!s0.cache) {
      add("G reads the attributes under it", [](State& s) -> Viol {
	s.cache = s.value;
	return std::nullopt;
      }, false);
    } else if (s0.gone.contains(*s0.cache)) {
      add("G answers its client from what it read", [](State& s) -> Viol {
	for (const auto& [i, g] : s.gws) {
	  if (g.step == ANSWERED && !g.removes && g.value == s.value) {
	    return fmt::format("G's client is answered {}, {}'s change to {} "
			       "answered before", *s.cache, gname(i), s.value);
	  }
	}
	return std::nullopt;
      }, false);
    }
    add(s0.recall ? "G's client returns it, recalled" : "G's client returns it",
	[](State& s) -> Viol {
      cls_rgw_fsio_lockf_delta d;
      d.remove_delegs = s.olh.lockf->table.delegs;
      if (const int r = lockf(s, G, d); r < 0) {
	return fmt::format("the return returned {}", r);
      }
      s.has = s.recall = 0;
      s.cache.reset();
      return std::nullopt;
    }, false);
  }
  if (s0.recall) {
    add("the recall is lost", [](State& s) -> Viol {
      s.recall = 0;
      return std::nullopt;
    }, true);
  }
}

Viol check_end(const State& s)
{
  for (const auto& [i, g] : s.gws) {
    if (g.step != ANSWERED && g.step != EXPIRED) {
      return fmt::format("{}'s call never answered", gname(i));
    }
  }
  if (s.olh.hdr) {
    for (const auto& c : s.olh.hdr->attr_changes) {
      if (!s.gws.at(c.incarnation).late) {
	return std::string("the head lists an attribute change under way at the end");
      }
    }
  }
  return std::nullopt;
}

State initial()
{
  State s;
  s.olh.exists = s.olh.olh = true;
  s.olh.id_tag = "o0";
  s.olh.olh_instance = "v1";
  s.inst.exists = true;
  s.inst.id_tag = "i0";
  fsio::join_in in{{G, 1}, 1, false, 1, 10, {}};
  in.instance = "v1";
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  if (const int r = fsio::join(s.olh, in, out, fx); r < 0) {
    ADD_FAILURE() << "the initial join:  " << r;
  }
  return s;
}

} // namespace vchange
