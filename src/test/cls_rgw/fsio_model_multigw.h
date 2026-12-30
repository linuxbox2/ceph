// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_MODEL_MULTIGW=1:  the multi-gateway model:  gateways and their
 * NFS clients coordinating through the head over one file -- opens, locks,
 * delegations, reclaims, the record and the change value -- and fencing a
 * gateway that fails (the recovery core's design;  docs/FSIO_INVARIANTS.md).
 * It runs on its own abstract head, shadow and keys, not the core.
 *
 * One file.  Each client takes a lock on all of it, writes, commits,
 * unlocks and closes, at one gateway, and may move to another at any time,
 * reclaiming its lock there.  A gateway may crash, or be cut off:  it loses
 * its watches and goes on running and writing, as if it did not know.
 * Every RADOS op is sent, and lands at any later time, also after its
 * gateway has crashed;  only one gateway's ops on one object keep their
 * order.  Nothing here reads a clock.
 *
 * A shadow is built at the first write, and published by the last writer's
 * gateway, in steps:  on the head it is being built, ready, or being
 * published, by whom.  Who fences a gateway building one abandons it;  one
 * being published is published first.
 *
 * Checked:
 *  - no write lands over a newer one a client was answered for, nor while
 *    another client holds the lock, nor on published content;
 *  - a lock goes only by its client's unlock or reclaim, or with an
 *    identity declared dead;  so does an open;
 *  - a reclaim is granted only of a lock its client has had throughout,
 *    and is never told a lock is gone that has been on the head throughout;
 *  - nobody is granted a lock a client still goes by, at a gateway in
 *    contact;
 *  - (a lock granted to a client at one gateway, or a gateway fenced in its
 *    name, supersedes what it asked for before through another:  Open::past)
 *  - nothing is published while an identity not declared dead has a writer;
 *  - a commit or an unlock answered, what was written is in the shadow's
 *    record;
 *  - no gateway back in contact is declared dead;
 *  - one client, its gateway replaced, or moving once from one that has
 *    crashed, is never told to try its reclaim again;
 *  - a replaced gateway's locks stay until its clients' time to reclaim is
 *    over;
 *  - a lock request waiting at a gateway goes with its new handle (P12);
 *  - at the end:  nothing is left on the head or in the index, what was
 *    written is published, and no committed write is lost.
 *
 * A client that asks at another gateway has no state there it can use:  it
 * opens and reclaims what it holds.  So too when it comes back to one that
 * still knows it, whose ganesha has its old open and lock yet.  Back before
 * it has asked elsewhere, it carries on.
 *
 * Nothing is taken from a gateway that is listed:  it is left a note that
 * the client asks elsewhere, and the client told "try again".  Once the
 * client's lease there has ended, the gateway gives it up (Open::given):
 * its lock is held for its reclaim, and let go in time.  A gateway presumed
 * dead is fenced for the client.  Back, its ganesha drops the open, and
 * tells the client, if that is there and has not just recovered
 * (Proc::revoked;  RECLAIM_COMPLETE forgets it).
 *
 * An NFSv4 client's open is answered before it sends its lock, and a lock
 * in the way is an answer.  FSIO_MODEL_MULTIGW_V3=1:  an NFSv3 client's one
 * request opens and locks, and waits at its gateway for a lock in the way.
 * It has no lease:  its old gateway gives it up once it has timed out, and only
 * with a note.  Not modelled, and a limit:  the note of a request held up,
 * its client back, timed out and holding the lock.  It is never told.
 *
 * A gateway is replaced on its node once it has crashed, or elsewhere while
 * its process, cut off, still runs:  a gateway more, then, its clients free
 * to go there or to stay.
 *
 * FSIO_MODEL_MULTIGW_DENY=1:  c1 opens with a share deny, NFSv4 only.  Its
 * gateway writes it on the head after the join (Open::deny), where every
 * client's open is counted too (Open::cl), and another client's open meets
 * it.  A dead gateway's are held until its clients' time is over
 * (State::held, 12-17);  a gateway that gives a client up keeps them.
 * FSIO_MODEL_MULTIGW_DENY=2:  the same as a write delegation, which a
 * conflicting open recalls and waits for, in place of failing;  c1 returns
 * it when recalled, through the gateway it has its open at.
 *
 * FSIO_MODEL_MULTIGW_CHANGE=1:  clients send GETATTR, and the change value
 * (2.4) is checked:  four times the sum of the head's time and the attribute
 * clone's, the clone's being the head's with no shadow;  two more at a
 * gateway with writes of its own not recorded;  after its own publish, the
 * value it last gave, while nobody else changed the file.  A GETATTR reads the
 * head and then the clone, two objects.  One value never stands for two
 * contents (the attributes, and the data as recorded, or as written at the
 * writer's gateway), and a client never sees it go back.  A GETATTR shows every
 * write its gateway had answered before it began (RADOS design §4.3a Part 2,
 * item 5):  a gateway keeps the attributes it last read, till an open or a
 * grant drops them or they expire, and its last record update's result with
 * the count of its writes not recorded.  A record update lands and is answered
 * in two steps, one under way at a time, the handle's record lock.
 * FSIO_MODEL_MULTIGW_ATTRS (0) attribute changes, each moving the head's time;
 * FSIO_MODEL_MULTIGW_S3_ATTRS (0) S3 changes in place, which wait for nothing;
 * FSIO_MODEL_MULTIGW_TIMED (0) a writer's gateway recording on its own
 * cadence while another client has the file open (W4 row 1).
 *
 * FSIO_MODEL_MULTIGW_RENAME (0) renames, each a client's that has nothing
 * open (inflight/fsio-rename.md, design 6.3):  its gateway lists the file,
 * holds it -- refused while any open or shadow is there -- copies what is
 * published, unlinks it and lets the hold go.  The file goes on under its
 * new name, so nothing else here changes.  While held, no open joins;  a
 * dead renamer's hold is cleared with its identity, as anything of a dead
 * one's is.  The unlink requires the hold, and the head's ID tag as the
 * copy read it.  FSIO_MODEL_MULTIGW_RENAME_PUTS (0):  overwrites of a held
 * source, an S3 PUT or a crossing rename's copy, which wait for nothing;
 * only the ID tag is modelled.  Checked:  the unlink removes no content but
 * what the copy took, nor a name another identity has open;  no hold is
 * left at the end.  FSIO_MODEL_MULTIGW_RENAME_DST (0):  the destination, an
 * object of its own whose ID tag alone is modelled.  The renamer reads it
 * before the hold, and its copy's write of it requires it unchanged
 * (DECISIONS 2026-12-23);  a client told its rename is done then writes
 * the destination, once.  A rename's unlink leaves the source gone:  a
 * later rename's hold or copy finds nothing (ENOENT), until an overwrite
 * makes the name again.  Checked:  a rename's copy lands only on the
 * destination its renamer read, a one-shot op acting on the object it
 * found (inflight/fsio-client-order.md R-1).  Not modelled:  readers
 * (every open here writes), versioned buckets.
 *
 * FSIO_MODEL_MULTIGW_REMOVE (0) removes, each an NFS remove by a client
 * with nothing open (inflight/fsio-client-order.md R-3):  its gateway reads
 * the head's ID and tail tags, then sends the delete with both.  The head's
 * tail tag is modelled beside its ID tag:  a publish or an overwrite moves
 * both, an attribute change the ID tag alone.  The delete finding another
 * ID tag compares tail tags:  another, the object replaced, it succeeds and
 * leaves the name;  the same, only attributes changed, it removes.  Checked:
 * no remove deletes an object other than the one it found.  Not modelled:
 * the name hidden from new opens after the remove (D6 amended), which a
 * publish ends.
 *
 * FSIO_MODEL_ROLES gives the gateways, a digit each, its clients.
 * FSIO_MODEL_MULTIGW_WRITES (1) a client's writes, FSIO_MODEL_MULTIGW_MOVES (1)
 * the moves in all, FSIO_MODEL_MULTIGW_RESTARTS (0) the dead gateways replaced
 * on their nodes, FSIO_MODEL_CRASHES and FSIO_MODEL_ZOMBIES (a gateway
 * cut off) the failures. */

namespace multigw {

using u8 = uint8_t;
using mask = uint16_t;

struct Cfg {
  bool on = false;
  int writes = 1, moves = 1, crashes = 1, cuts = 1, restarts = 0;
  bool v3 = false;
  bool deny = false;
  bool deleg = false;
  bool change = false;
  int attrs = 0;
  int s3_attrs = 0;
  int expiries = 4;		// of attributes kept
  int timed = 0;
  int rename = 0;
  int rename_puts = 0;
  int rename_dst = 0;
  int remove = 0;
} conf;

enum OpKind : u8 {
  HINT_ADD, HINT_DROP, HINT_READ,		// the index
  KEY_READ, KEY_DECLARE, KEY_END_WINDOW, KEY_REMOVE,		// the identities' keys
  JOIN, MEET, LOCK, UNLOCK, LEAVE,		// the head
  FENCE_BEGIN, FENCE_DONE, READMIT, GIVE_UP, LET_GIVEN,
  CONSTRUCT, READY, PUBLISH, CLEAR,
  NAME_CLONE, RECORD, INIT_RECORD,		// the shadow head
  NAME_DATA, WRITE, CLONE, SCAN,		// the data
  NOTE,						// a gateway's inbox
  SHARE, UNSHARE, UNDENY,			// the head:  a client's open
  FSIO_SETATTRS, STATH, STATC,			// the head;  the shadow head
  HOLD, COPY, UNLINK_SRC, RELEASE_HOLD,		// the head:  a rename's
  STAT_TAGS, REMOVE_HEAD,			// the head:  a remove's
  DST_READ, COPY_DST				// the destination
};

const char* op_name(u8 k)
{
  static const char* n[] = {
    "hint-add", "hint-drop", "hint-read", "key-read", "key-declare",
    "key-end-window", "key-remove", "join", "meet", "lock", "unlock", "leave", "fence-begin",
    "fence-done", "readmit", "give-up", "let-given", "construct",
    "ready", "publish", "clear", "name-clone", "record", "init-record",
    "name-data", "write",
    "clone", "scan", "note", "share", "unshare", "undeny",
    "fsio_setattrs", "stat-head", "stat-clone", "hold", "copy", "unlink",
    "release-hold", "stat-tags", "remove", "dst-read", "copy-dst"};
  return n[k];
}

u8 object_of(u8 k)
{
  return k <= HINT_READ ? 0 : k <= KEY_REMOVE ? 1 : k <= CLEAR ? 2 :
    k <= INIT_RECORD ? 3 : k <= SCAN ? 4 : k == NOTE ? 5 : k == STATC ? 3 :
    k >= DST_READ ? 6 : 2;
}

struct Op {
  u8 kind = 0, proc = 0, thread = 0;
  u8 ident = 0, h = 0;		// the caller's
  u8 c = 0xff, w = 0;		// the client's, and its write
  u8 tgt = 0, th = 0;		// the identity acted on, its handle
  u8 shadow = 0, arg = 0;
  u8 n = 0;			// the client's open, its number;  0, all
};

enum Reply : u8 { OK, REFUSED, BUSY, GONE, AGAIN, DENIED };

/* what a request or a task does, as steps between its ops */
enum TaskKind : u8 { ACQUIRE, WRITE_REQ, COMMIT, RELEASE, EXPIRE, CLOSE,
		     TAKE_HANDLE, DECLARE, LET_GO, RETURN, GETATTR, SETATTR,
		     RECORD_TIMED, RENAME, REMOVE };

/* what an ACQUIRE does:  NFSv3's both, NFSv4's one or the other */
enum Part : u8 { BOTH, OPEN, LOCK_ONLY };
constexpr u8 WAITING = 9;		// an ACQUIRE's pc:  for a lock in the way

struct Task {
  u8 kind = 0, id = 0, pc = 0;
  u8 c = 0xff, serial = 0, w = 0;
  bool queued = true, reclaim = false;
  u8 n = 0;			// LET_GO:  the held open its timer is for
  u8 part = BOTH;
  bool waited = false;		// NFSv3:  granted by a call to the client
  u8 h = 0;			// the handle it started under
  /* the others it has met, and the one it is dealing with */
  mask others = 0;
  u8 tgt = 0, th = 0, sub = 0, back = 0, moving = 0xff;
  u8 returns = 0;
  bool tgt_dead = false;
  bool replaces = false;	// DECLARE:  its own predecessor
  bool keep = false;		// the target's locks, its window open
  bool found = false;		// the target had an open there
  bool joined = false;		// this request opened the file here
  bool failover = false;	// its client's old gateway was gone by then
  bool ends = false;		// DECLARE:  its clients' time is over
  bool nodeleg = false;		// its open granted, its delegation not
  bool aliased = false;		// GETATTR:  the alias's value (A.6)
  u8 lt = 0, lv = 0, ld = 0, lshadow = 0;	// GETATTR:  the head's time, attributes,
				// data and shadow, as read
  u8 lc = 0, lcell = 0;		// GETATTR:  the clone's time and data, as read
  /* GETATTR:  answered from the attributes kept;  the record it goes by, with
   * the writes not in it;  the update it waits for;  a change here, or a drop,
   * since it began;  ghost, the newest write answered here before */
  bool hit = false, dirty = false, dropped = false;
  u8 sct = 0, scell = 0, sn = 0, sw = 0, wait_rec = 0xff, must = 0;
  bool landed = false;		// its record update, the reply still to come
  bool recwait = false;		// waits for the one under way
  u8 tries = 0;			// GETATTR, a first write's ready:  retried
  u8 copied = 0;		// a first write:  the head's time the clone took
  u8 ctag = 0;			// RENAME:  the ID tag its copy read
  u8 dtag = 0;			// RENAME:  the destination's, read before the hold
  u8 rn = 0;			// RENAME:  which rename asked for, from 1
  u8 rtag = 0, rtail = 0;	// REMOVE:  the ID and tail tags it read
  /* its last op's reply */
  u8 r = OK, r_arg = 0, r_h = 0, r_shut = 0;
  mask r_others = 0, r_moved = 0, r_past = 0;
  u8 r_row = 0, r_row_c = 0xff;
  bool r_pub = false;		// a shadow is being published there
  bool r_given = false;		// the lock's client given up there
  mask r_dident = 0;		// identities holding the client's deny
};

/* clients, by the number of their open at a gateway:  a client that leaves it
 * twice has two opens held there, each with a timer of its own (D-6) */
constexpr u8 OPENS = 6;
mask bit(u8 i);
struct ByOpen {
  std::array<mask, OPENS> m{};
  mask any() const {
    mask a = 0;
    for (auto x : m) {
      a |= x;
    }
    return a;
  }
  explicit operator bool() const { return any() != 0; }
  bool has(u8 c, u8 n) const { return m[n] & bit(c); }
  void add(u8 c, u8 n) { m[n] |= bit(c); }
  void del(u8 c, u8 n) { m[n] &= ~bit(c); }
  void del(u8 c) {
    for (auto& x : m) {
      x &= ~bit(c);
    }
  }
  void merge(const ByOpen& o) {
    for (u8 i = 0; i < OPENS; ++i) {
      m[i] |= o.m[i];
    }
  }
  bool operator==(const ByOpen&) const = default;
};

struct Proc {
  bool up = true, cut = false;
  bool waits = false;		// declared dead, and not yet in contact
  u8 ident = 0;
  u8 h = 0, next_h = 1, shadow = 0;
  /* what ganesha has:  the clients with the file open here, and with a lock */
  mask open_c = 0, told = 0;
  mask ended = 0;		// whose open here is gone, ganesha yet to drop it
  mask seen = 0;		// the head's names of who moved, dealt with
  std::array<u8, 8> cur{};	// each client's open here, its number
  ByOpen kept;			// whose lock is let go unless reclaimed in time
  mask noted = 0;		// who asks elsewhere, as it has read
  ByOpen given;			// whom it has given up, their time not over
  mask revoked = 0;		// to be told that their open here is gone
  uint16_t last_v = 0;		// the change value it last gave
  u8 alias_t = 0;		// after its own publish:  the head's time it left
  bool changed = false;		// a local change since last_v (librgw's
				// local_changes, which the alias needs)
  u8 last_ht = 0, last_ct = 0;	// the times it gave last_v for
  u8 unrec = 0;			// its newest write not yet recorded
  u8 nun = 0;			// how many of its writes are not recorded
  /* the record update under way, its task;  the last one's result, and its
   * shadow */
  u8 rec_task = 0xff, rt = 0, rcl = 0, rsh = 0;
  u8 reading = 0xff;		// the GETATTR reading the attributes, if any
  /* the attributes kept:  the head's time, attributes and data, the shadow,
   * its record's time and data */
  bool cv = false;
  u8 cv_t = 0, cv_v = 0, cv_d = 0, cv_sh = 0, cv_ct = 0, cv_cell = 0;
  /* ghost:  the last write it has answered, and when that landed */
  u8 done_w = 0, done_at = 0;
  bool refused = false;
  bool building = false;	// a shadow, for a write
  u8 next_id = 0;
  std::vector<Task> tasks;
};

enum Phase : u8 { NONE, BUILDING, READY_NOW, PUBLISHING };

enum ClientState : u8 { IDLE, ASKING, LOST, DONE, AWAY };

struct Client {
  u8 gw = 0, st = IDLE, serial = 0;
  u8 sess = 0xff;		// the gateway whose state IDs it has
  bool holds = false;		// believes it holds the lock
  bool reclaim = false, wrote = false;
  bool opened = false;		// NFSv4:  told it has the file open
  bool unlocking = false;	// it has let go, its unlock not answered
  u8 left = 0;			// writes to make
  u8 cur = 0;			// a write not answered yet
  u8 unc = 0;			// its newest write not committed
  bool resend = false;
  bool returned = false;	// its delegation
  bool returning = false;	// its return sent, not answered
  uint16_t seen_v = 0;		// the change value it saw last
};

struct Open {
  u8 h = 0, fence = 0;		// fenced:  1 begun, 2 done
  mask moved = 0;
  mask past = 0;		// clients granted the lock, or opening to reclaim
				// it, elsewhere since:  what they asked under
				// this handle is superseded
  mask given = 0;		// clients given up, what they had held for them
  ByOpen cl, deny;		// clients with an open here, and a deny
  ByOpen hcl, hdeny;		// the same, held for a client given up or
				// dropped, with its lock
  bool operator==(const Open&) const = default;
};

struct Key {
  bool declared = false;
  bool window = false;		// replaced:  its clients may reclaim yet
  u8 returns = 0;
};

struct State {
  std::vector<Proc> procs;
  std::vector<Client> clients;
  std::vector<Op> net;
  /* RADOS */
  std::map<u8, Key> keys;
  std::set<u8> hints;
  std::map<u8, mask> notes;	// by identity:  its clients asking elsewhere
  std::map<u8, std::pair<ByOpen, ByOpen>> held;	// a dead identity's opens' access
  std::map<u8, Open> opens;
  u8 row = 0, row_c = 0xff;	// the lock:  its identity and client
  u8 row_open = 0;		// and the number of the open it is under
  bool row_reclaimed = false;	// a reclaim brought it, which its gateway
				// remembers
  u8 shadow = 0, next_shadow = 1;	// 0, none
  u8 phase = 0, builder = 0;	// the shadow's, and who builds or publishes
  u8 cell = 0, rec = 0;		// the shadow's content, and its record
  /* W4 row 3:  the record's recorder (identity, handle), and whether
   * another has recorded since */
  u8 rec_by = 0, rec_by_h = 0;
  bool rec_others = false;
  bool finalized = false;	// the shadow is a finalize's:  a dead writer's data
				// may be in nobody's record (D-13)
  u8 rcell = 0;			// the content as last recorded
  std::map<u8, u8> clone_names, data_names;
  u8 pub = 0, pub_shadow = 0;
  std::map<u8, u8> pub_names;
  /* ghosts */
  u8 next_ident = 1, next_w = 1;
  u8 answered = 0;		// the newest write answered
  u8 committed = 0;
  mask ever_dead = 0;
  mask broken = 0;		// clients whose lock went while they held it
  int crashes = 0, cuts = 0, moves = 0, restarts = 0;
  bool left_behind = false;	// a client moved with a request not answered
  bool recall = false;		// c1's delegation, wanted by another
  u8 ht = 1, ct = 0;		// the head's time, the shadow head's
  u8 attrv = 0, setattrs = 0;	// the attributes' version;  changes made
  u8 s3attrs = 0;		// S3 changes made in place
  u8 timed = 0;			// timed record updates taken
  u8 hold = 0, hold_h = 0;	// a rename's hold:  the renamer's identity and
				// handle (design 6.3)
  u8 renames = 0;		// renames asked for
  u8 idtag = 0;			// the head's ID tag:  a publish or an overwrite
				// changes it
  u8 puts = 0;			// overwrites of a held source
  u8 dtag = 0;			// the destination's ID tag:  0, absent
  u8 dwrites = 0;		// clients' writes to the destination
  mask renamed = 0;		// clients told a rename of theirs is done
  bool src_gone = false;	// a rename's unlink or a remove removed the name
  u8 ttag = 0;			// the head's tail tag:  a publish or an
				// overwrite changes it, an attribute change not
  u8 removes = 0;		// removes asked for
  /* ghost:  each value given, and of what;  a writer's own ("+2") by the
   * identity that gave it, since another writer's data not committed is not
   * owed to anybody elsewhere */
  std::map<uint32_t, uint16_t> values;
  /* and the order writes landed in, a client that moved sending an older one
   * again;  and what each client was given it for */
  u8 landings = 0, expiries = 0;
  std::map<u8, u8> landed_at;
  std::map<uint64_t, uint16_t> cvalues;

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
  auto b = [&p](const ByOpen& x) { p(x.m); };
  for (const auto& g : procs) {
    p(g.up); p(g.cut); p(g.waits); p(g.ident); p(g.h); p(g.next_h); p(g.shadow);
    p(g.open_c); p(g.told); p(g.ended); p(g.seen); b(g.kept); p(g.cur);
    p(g.noted); b(g.given); p(g.revoked); p(g.unrec); p(g.nun);
    p(g.last_v); p(g.alias_t); p(g.changed); p(g.last_ht); p(g.last_ct); p(g.refused); p(g.building); p(g.next_id);
    p(g.tasks.size());
    for (const auto& t : g.tasks) {
      p(t.kind); p(t.id); p(t.pc); p(t.c); p(t.serial); p(t.w); p(t.queued);
      p(t.reclaim); p(t.part); p(t.n); p(t.waited); p(t.h); p(t.others); p(t.tgt); p(t.th); p(t.sub);
      p(t.back); p(t.moving); p(t.returns); p(t.tgt_dead);
      p(t.r_row); p(t.r_row_c); p(t.r_given); p(t.r_dident); p(t.found); p(t.joined);
      p(t.failover); p(t.ends); p(t.nodeleg);
      p(t.lt); p(t.lv); p(t.ld); p(t.lshadow); p(t.aliased);
      p(t.lc); p(t.lcell); p(t.tries); p(t.copied); p(t.ctag);
      p(t.dtag); p(t.rn); p(t.rtag); p(t.rtail);
      p(t.replaces); p(t.keep);
      if (conf.change) {
	p(t.hit); p(t.dirty); p(t.dropped); p(t.sct); p(t.scell); p(t.sn);
	p(t.sw); p(t.wait_rec); p(t.must); p(t.landed); p(t.recwait);
      }
    }
    if (conf.change) {
      p(g.rec_task); p(g.rt); p(g.rcl); p(g.rsh); p(g.cv); p(g.cv_t); p(g.cv_v);
      p(g.cv_d); p(g.cv_sh); p(g.cv_ct); p(g.cv_cell); p(g.done_w); p(g.done_at); p(g.reading);
    }
  }
  for (const auto& c : clients) {
    p(c.gw); p(c.st); p(c.serial); p(c.holds); p(c.sess); p(c.reclaim); p(c.wrote);
    p(c.unlocking); p(c.opened);
    p(c.left); p(c.cur); p(c.unc); p(c.resend); p(c.returned); p(c.returning); p(c.seen_v);
  }
  p(net.size());
  for (const auto& o : net) {
    p(o);
  }
  auto m = [&](const std::map<u8, u8>& x) {
    p(x.size());
    for (const auto& [a, b] : x) { p(a); p(b); }
  };
  p(keys.size());
  for (const auto& [i, k] : keys) { p(i); p(k.declared); p(k.window); p(k.returns); }
  p(hints.size());
  for (auto i : hints) { p(i); }
  p(opens.size());
  for (const auto& [i, o] : opens) { p(i); p(o.h); p(o.fence); p(o.moved); p(o.past); p(o.given);
    b(o.cl); b(o.deny); b(o.hcl); b(o.hdeny); }
  p(held.size());
  for (const auto& [i, h] : held) { p(i); b(h.first); b(h.second); }
  p(notes.size());
  for (const auto& [i, n] : notes) { p(i); p(n); }
  p(row); p(row_c); p(row_open); p(row_c != 0xff && row_reclaimed); p(shadow); p(phase); p(builder); p(next_shadow); p(cell); p(rec); p(rcell); p(rec_by); p(rec_by_h); p(rec_others);
  m(clone_names); m(data_names); p(pub); p(pub_shadow); m(pub_names);
  p(next_ident); p(next_w); p(answered); p(committed); p(ever_dead);
  p(broken);
  p(crashes); p(cuts); p(moves); p(restarts); p(left_behind); p(recall);
  p(ht); p(ct); p(attrv); p(setattrs); p(s3attrs); p(timed);
  p(hold); p(hold_h); p(renames); p(idtag); p(puts);
  p(dtag); p(dwrites); p(renamed); p(src_gone); p(ttag); p(removes);
  p(values.size());
  for (const auto& [v, w] : values) { p(v); p(w); }
  p(landings); p(expiries); p(finalized); m(landed_at);
  p(cvalues.size());
  for (const auto& [v, w] : cvalues) { p(v); p(w); }
  encode(s, bl);
}

std::string State::show() const
{
  std::string s = fmt::format("times h{} c{} attrs v{}  ", ht, ct, attrv) +
    (hold ? fmt::format("held by id{}:h{}  ", hold, hold_h) : std::string()) +
    fmt::format("id tag {}  ", idtag) +
    (conf.remove ? fmt::format("tail tag {}{}  ", ttag,
			       src_gone ? "  removed" : "") : "") +
    (conf.rename_dst ? fmt::format("destination's id tag {}{}  ", dtag,
				   src_gone ? "  source gone" : "") :
     std::string()) +
    fmt::format("shadow {} cell w{} rec w{} pub w{}  lock {}/{}"
			      "\n  opens:", shadow, cell, rec, pub, row,
			      row_c == 0xff ? std::string("-") :
			      fmt::format("c{}", row_c));
  for (const auto& [i, o] : opens) {
    s += fmt::format(" id{}:h{}{}", i, o.h, o.fence ? fmt::format(
		       " fence{} moved {:b}", o.fence, o.moved) : "");
  }
  s += "\n  keys:";
  for (const auto& [i, k] : keys) {
    s += fmt::format(" id{}{}", i, k.declared ? " declared" : "");
  }
  s += fmt::format("  hints: {}", fmt::join(hints, ","));
  for (size_t i = 0; i < procs.size(); ++i) {
    const auto& g = procs[i];
    s += fmt::format("\n  gw{} unrec w{} n{} last_v {} alias {}", i + 1, g.unrec, g.nun, g.last_v, g.alias_t);
    s += fmt::format("\n  gw{} id{}{}{} h{} open {:b} told {:b} ended {:b} kept {:b} noted {:b} given {:b} revoked {:b} tasks", i + 1, g.ident,
		     g.up ? "" : " down", g.cut ? " cut" : "", g.h, g.open_c, g.told,
		     g.ended, g.kept.any(), g.noted, g.given.any(), g.revoked);
    for (const auto& t : g.tasks) {
      s += fmt::format(" {}/c{}/pc{}{}", t.kind, t.c + 1, t.pc, t.queued ? "q" : "");
    }
  }
  s += "\n  in flight:";
  for (const auto& o : net) {
    s += fmt::format(" gw{}:{}(id{} h{} w{})", o.proc + 1, op_name(o.kind),
		     o.ident, o.h, o.w);
  }
  return s;
}

mask bit(u8 i) { return mask(1) << i; }

/* at a gateway it has not asked yet, a client has nothing open, and what it
 * holds to reclaim */
bool reclaims(const Client& c)
{
  return c.sess == c.gw ? c.reclaim : c.holds;
}

bool has_open(const Client& c) { return c.sess == c.gw && c.opened; }

bool listed(const State& s, u8 ident)
{
  return std::any_of(s.procs.begin(), s.procs.end(), [&](const Proc& g) {
    return g.up && !g.cut && g.ident == ident;
  });
}

bool declared(const State& s, u8 ident)
{
  const auto k = s.keys.find(ident);
  return k == s.keys.end() || k->second.declared;
}

Task* task_of(State& s, u8 proc, u8 id)
{
  auto& g = s.procs[proc];
  for (auto& t : g.tasks) {
    if (t.id == id) {
      return &t;
    }
  }
  return nullptr;
}

/* ---------------------------------------------------- what RADOS does */

void no_shadow(State& s)
{
  s.shadow = s.phase = s.builder = 0;
  s.cell = s.rec = 0;
  s.rec_by = s.rec_by_h = 0;
  s.rec_others = s.finalized = false;
  s.clone_names.clear();
  s.data_names.clear();
}

/* one that identity was building:  nobody was told of anything in it */
void abandon(State& s, u8 ident)
{
  if (s.phase == BUILDING && s.builder == ident) {
    no_shadow(s);
  }
}

/* the head's check:  the call's handle is open there and not fenced */
bool admitted(const State& s, const Op& o)
{
  const auto i = s.opens.find(o.ident);
  return i != s.opens.end() && i->second.h == o.h && !i->second.fence;
}

void fill(const State& s, const Op& o, Task& t)
{
  t.r_others = 0;
  for (const auto& [i, x] : s.opens) {
    if (i != o.ident) {
      t.r_others |= bit(i);
    }
  }
  t.r_row = s.row;
  t.r_row_c = s.row_c;
  const auto holder = s.opens.find(s.row);
  t.r_given = s.row_c != 0xff && holder != s.opens.end() &&
    (holder->second.given & bit(s.row_c));
  t.r_dident = 0;
  if (o.c != 0xff) {
    for (const auto& [i, x] : s.opens) {
      if (x.deny.any() & bit(o.c)) {
	t.r_dident |= bit(i);
      }
    }
  }
  t.r_h = t.r_shut = 0;
  t.r_moved = t.r_past = 0;
  const auto i = s.opens.find(o.tgt ? o.tgt : o.ident);
  if (i != s.opens.end()) {
    t.r_h = i->second.h;
    t.r_shut = i->second.fence;
    t.r_moved = i->second.moved;
    t.r_past = i->second.past;
  }
}

/* the client asks here now:  what it asked elsewhere before is superseded */
void supersede(State& s, u8 ident, u8 c)
{
  for (auto& [i, x] : s.opens) {
    if (i != ident) {
      x.past |= bit(c);
    }
  }
}

Viol writers_left(const State& s)
{
  for (const auto& [i, o] : s.opens) {
    if (i != s.builder && !declared(s, i)) {
      return fmt::format("a shadow published while id{}, not declared dead, "
			 "writes", i);
    }
  }
  return std::nullopt;
}

/* what the client asks for, as it believes:  sent with the request */
bool wants_deny(const State& s, u8 c)
{
  return conf.deny && c == 0 && !s.clients[0].returned;
}

/* another client's deny is in the way of c's open, or c's deny of another's
 * open */
bool share_conflict(const State& s, u8 c, bool want)
{
  auto in_way = [&](mask cl, mask deny) {
    return (deny & ~bit(c)) || (want && (cl & ~bit(c)));
  };
  for (const auto& [i, x] : s.opens) {
    if (in_way(x.cl.any() | x.hcl.any(), x.deny.any() | x.hdeny.any())) {
      return true;
    }
  }
  for (const auto& [i, h] : s.held) {
    if (in_way(h.first.any(), h.second.any())) {
      return true;
    }
  }
  return false;
}

/* `n`, one of its opens there;  0, all */
void unshare(Open& x, u8 c, u8 n)
{
  for (auto* v : {&x.cl, &x.deny}) {
    n ? v->del(c, n) : v->del(c);
  }
}

/* its access kept with its lock, for its reclaim */
void hold(Open& x, u8 c, u8 n)
{
  if (x.cl.has(c, n)) {
    x.hcl.add(c, n);
  }
  if (x.deny.has(c, n)) {
    x.hdeny.add(c, n);
  }
  unshare(x, c, n);
}

void unhold(Open& x, u8 c, u8 n = 0)
{
  for (auto* v : {&x.hcl, &x.hdeny}) {
    n ? v->del(c, n) : v->del(c);
  }
}

/* what an identity holds for c after it has closed the file, with its lock */
void unhold_closed(State& s, u8 ident, u8 c, u8 n = 0)
{
  if (auto h = s.held.find(ident); h != s.held.end() && listed(s, ident)) {
    for (auto* v : {&h->second.first, &h->second.second}) {
      n ? v->del(c, n) : v->del(c);
    }
    if (!h->second.first && !h->second.second) {
      s.held.erase(h);
    }
  }
}

void no_row(State& s)
{
  s.row = s.row_open = 0;
  s.row_c = 0xff;
}

/* the op lands.  `t`, whoever waits for its reply, if anyone */
Viol land(State& s, const Op& o, Task* t)
{
  Task none;
  Task& a = t ? *t : none;
  a.r = OK;
  switch (o.kind) {
  case HINT_ADD:
    s.hints.insert(o.ident);
    break;
  case HINT_DROP:
    s.hints.erase(o.tgt);
    break;
  case HINT_READ:
    a.r = s.hints.contains(o.tgt) ? OK : GONE;
    break;
  case KEY_READ:
    if (const auto k = s.keys.find(o.tgt);
	k == s.keys.end() || k->second.declared) {
      a.r = GONE;
      a.r_arg = k != s.keys.end() && k->second.window;
    } else {
      a.r_arg = k->second.returns;
    }
    break;
  case KEY_DECLARE:
    if (const auto k = s.keys.find(o.tgt); k == s.keys.end()) {
      a.r = GONE;
    } else if (!k->second.declared) {
      if (k->second.returns != o.arg &&
	  !FSIO_SKIP_CHECK(MULTIGW_DECLARE_CHECKS_RETURN)) {
	a.r = REFUSED;
	break;
      }
      if (listed(s, o.tgt)) {
	return fmt::format("id{} declared dead, its gateway back in contact",
			   o.tgt);
      }
      k->second.declared = true;
      k->second.window = o.w;
      s.ever_dead |= bit(o.tgt);
    }
    if (const auto k = s.keys.find(o.tgt); k != s.keys.end()) {
      a.r_arg = k->second.window;	// whoever declared it
    }
    break;
  case KEY_END_WINDOW:
    s.held.erase(o.tgt);
    if (const auto k = s.keys.find(o.tgt); k != s.keys.end()) {
      k->second.window = false;
    }
    a.r_arg = 0;
    break;
  case KEY_REMOVE:
    s.keys.erase(o.tgt);
    s.notes.erase(o.tgt);
    s.held.erase(o.tgt);
    break;
  case JOIN: {
    const auto i = s.opens.find(o.ident);
    if (i != s.opens.end()) {
      a.r = REFUSED;			// its own, fenced
      break;
    }
    if (o.c != 0xff && share_conflict(s, o.c, false)) {
      a.r = DENIED;
      break;
    }
    /* design 6.3 step 2:  a rename holds it */
    if (s.hold && !FSIO_SKIP_CHECK(MULTIGW_JOIN_WAITS_FOR_HOLD)) {
      a.r = BUSY;
      a.r_arg = s.hold;
      a.r_h = 0;
      a.r_pub = false;
      a.r_shut = 1;			// a hold, not a shadow
      break;
    }
    if (s.phase == BUILDING || s.phase == PUBLISHING) {
      a.r = BUSY;
      a.r_arg = s.builder;
      a.r_h = s.shadow;
      a.r_pub = s.phase == PUBLISHING;
      a.r_shut = 0;
      break;
    }
    s.opens[o.ident] = Open{o.h};
    if (conf.v3 && s.row_c != 0xff && s.row != o.ident &&
	!(o.arg && o.c == s.row_c)) {
      /* granted elsewhere before this open came.  An NFSv4 open has no lock
       * request behind it:  that waits for its answer */
      s.opens[o.ident].past = bit(s.row_c);
    }
    fill(s, o, a);
    a.r_arg = s.phase == READY_NOW ? s.shadow : 0;
    break;
  }
  case MEET:
    if (o.c != 0xff && share_conflict(s, o.c, false)) {
      a.r = DENIED;
      break;
    }
    if (o.arg && admitted(s, o)) {
      s.opens[o.ident].moved &= ~bit(o.c);	// come back
    }
    fill(s, o, a);
    a.r_arg = s.phase == READY_NOW ? s.shadow : 0;
    if (o.tgt == 0 && !s.opens.contains(o.ident)) {
      a.r = GONE;
    }
    break;
  case LOCK:
    if (!admitted(s, o) && !FSIO_SKIP_CHECK(MULTIGW_LOCK_NAMES_HANDLE)) {
      a.r = REFUSED;
      break;
    }
    if (const auto i = s.opens.find(o.ident);
	i != s.opens.end() && (i->second.past & bit(o.c))) {
      a.r = REFUSED;			// superseded
      break;
    }
    fill(s, o, a);
    if (s.row_c == o.c && a.r_given && !o.arg) {
      a.r = BUSY;			// held for its reclaim
      break;
    }
    if (s.row_c == o.c && s.row == o.ident) {
      /* a repeat, or its client has come back to it.  A reclaim counts it
       * only if a reclaim brought it, this one being tried again, or if
       * nothing here says that the client left this gateway */
      const auto i = s.opens.find(o.ident);
      if (o.arg && !s.row_reclaimed && i != s.opens.end() &&
	  (i->second.moved & bit(o.c)) &&
	  !FSIO_SKIP_CHECK(MULTIGW_RECLAIM_ONLY_MOVES)) {
	a.r = GONE;
	break;
      }
      if (i != s.opens.end()) {
	i->second.moved &= ~bit(o.c);
	i->second.given &= ~bit(o.c);
	unhold(i->second, o.c);
      }
      s.row_open = o.n;
      supersede(s, o.ident, o.c);	// a grant, as the first was
      break;
    }
    if (s.row_c != 0xff && s.row_c != o.c) {
      a.r = o.arg ? GONE : BUSY;	// a reclaim finds it gone
      break;
    }
    if (s.row_c == o.c) {
      /* its client's, at another identity:  only from one that has given the
       * client up, or was fenced for it */
      const auto i = s.opens.find(s.row);
      if (!conf.v3 && !o.arg &&
	  (i == s.opens.end() || !(i->second.moved & bit(o.c)))) {
	a.r = BUSY;			// left over there:  as anybody's
	break;
      }
      if (i != s.opens.end() && !a.r_given &&
	  (i->second.fence == 1 || !(i->second.moved & bit(o.c))) &&
	  !FSIO_SKIP_CHECK(MULTIGW_BEFORE_RECLAIM)) {
	a.r = AGAIN;
	break;
      }
      if (i != s.opens.end()) {
	i->second.given &= ~bit(o.c);
	unhold(i->second, o.c);		// the lock moves, and its access
      }
      unhold_closed(s, s.row, o.c);
    } else if (o.arg) {
      a.r = GONE;
      break;
    }
    s.row = o.ident;
    s.row_c = o.c;
    s.row_open = o.n;
    s.row_reclaimed = o.arg;
    supersede(s, o.ident, o.c);
    if (const auto i = s.opens.find(o.ident); i != s.opens.end()) {
      i->second.moved &= ~bit(o.c);	// come back
    }
    break;
  case UNLOCK:				// and closes
    if (s.row == o.ident && s.row_c == o.c && (!o.n || s.row_open == o.n)) {
      no_row(s);
    }
    if (auto i = s.opens.find(o.ident); i != s.opens.end() && admitted(s, o)) {
      unshare(i->second, o.c, o.n);
      if (!o.n) {
	unhold(i->second, o.c);
      }
    }
    if (!o.n) {
      unhold_closed(s, o.ident, o.c);
    }
    break;
  case UNSHARE:				// ganesha's drop;  o.arg, with its lock
    if (auto i = s.opens.find(o.ident); i != s.opens.end()) {
      if (o.arg) {
	hold(i->second, o.c, o.n);
      } else {
	unshare(i->second, o.c, o.n);
      }
    }
    break;
  case SHARE: {
    if (!admitted(s, o)) {
      a.r = REFUSED;
      break;
    }
    a.r_arg = 0;
    if (share_conflict(s, o.c, o.w)) {
      /* a delegation, asked for or reclaimed, that another's open conflicts
       * with:  the open is granted, the delegation not (1.4a, 1.5a) */
      if (!(conf.deleg && o.w && !share_conflict(s, o.c, false) &&
	    (o.arg || !FSIO_SKIP_CHECK(MULTIGW_OPEN_WITHOUT_DELEG)))) {
	a.r = DENIED;
	break;
      }
      a.r_arg = 1;
    }
    /* what is held for it elsewhere stays held:  for a dead gateway till
     * its clients' time is over (12-17), for one that gave it up till the
     * lock's reclaim */
    auto& me = s.opens[o.ident];
    me.cl.add(o.c, o.n);
    if (o.w && !a.r_arg) {
      me.deny.add(o.c, o.n);
    }
    break;
  }
  case FSIO_SETATTRS:
    if (!admitted(s, o)) {
      a.r = REFUSED;
      break;
    }
    if (s.phase == BUILDING || s.phase == PUBLISHING) {
      a.r = BUSY;			// design §3.9 step 1
      break;
    }
    ++s.ht;
    ++s.attrv;
    if (conf.remove) {
      ++s.idtag;			// setattrs:  a new ID tag
    }
    break;
  case STATH:
    a.r_h = s.ht;
    a.r_arg = s.attrv;
    a.r_shut = s.pub;
    a.r_row = (s.phase == READY_NOW || s.phase == PUBLISHING) ? s.shadow : 0;
    break;
  case STATC:
    if (o.shadow != s.shadow) {
      a.r = GONE;			// published since:  read again
      break;
    }
    a.r_h = s.ct;
    a.r_arg = s.rcell;
    break;
  case UNDENY:				// the delegation's return
    if (auto i = s.opens.find(o.ident); i != s.opens.end() && admitted(s, o)) {
      i->second.deny.del(o.c);
    } else {
      a.r = REFUSED;
    }
    break;
  case LEAVE:
    if (!admitted(s, o)) {
      a.r = REFUSED;
      break;
    }
    a.r_arg = 0;
    if (const auto& me = s.opens[o.ident]; me.hcl || me.hdeny) {
      auto& h = s.held[o.ident];	// kept with the lock, past the close
      h.first.merge(me.hcl);
      h.second.merge(me.hdeny);
    }
    if (s.opens.size() == 1 && s.phase == READY_NOW) {
      s.phase = PUBLISHING;		// its open goes with the publish
      s.builder = o.ident;
      a.r_arg = s.shadow;
      break;
    }
    s.opens.erase(o.ident);
    break;
  case CONSTRUCT:
    if (!admitted(s, o)) {
      a.r = REFUSED;
      break;
    }
    a.r_shut = s.phase == READY_NOW;
    if (s.phase == PUBLISHING ||
	(s.phase == BUILDING && s.builder != o.ident)) {
      a.r = BUSY;
      break;
    }
    if (!s.shadow) {
      s.shadow = s.next_shadow++;
      s.phase = BUILDING;
      s.builder = o.ident;
      s.cell = s.rec = s.rcell = s.pub;
      s.ct = s.ht;			// so making one changes nothing
    }
    a.r_arg = s.shadow;
    a.r_h = s.ct;			// the head's time the clone took;  its
					// own builder's, resumed (N-7)
    break;
  case READY:
    if (!admitted(s, o) || s.shadow != o.shadow || s.phase != BUILDING) {
      a.r = REFUSED;
      break;
    }
    /* N-7:  the head moved since the clone took its time, by an S3
     * change in place, which waits for nothing:  else the value goes
     * back once the shadow is ready */
    if (o.arg != s.ht && !FSIO_SKIP_CHECK(READY_HEAD_UNMOVED)) {
      a.r = AGAIN;
      a.r_h = s.ht;
      break;
    }
    s.phase = READY_NOW;
    s.builder = 0;
    break;
  case PUBLISH:
    if (s.phase != PUBLISHING || s.shadow != o.shadow) {
      a.r = GONE;			// done already, by another
      break;
    }
    if (auto v = writers_left(s)) {
      return v;
    }
    if (o.w != s.cell) {
      return fmt::format("w{} published, w{} in the shadow", o.w, s.cell);
    }
    a.r_pub = s.cell != s.rcell;	// a writer that did not record
    /* W4 row 3:  the record named only the publisher, as its read of the
     * record tells it */
    a.r_given = s.rec_by == o.ident && s.rec_by_h == o.h && !s.rec_others &&
      (!s.finalized || FSIO_SKIP_CHECK(MULTIGW_FINALIZED_HAS_NO_ALIAS));
    s.opens.erase(s.builder);
    s.pub = o.w;
    ++s.idtag;
    if (conf.remove) {
      ++s.ttag;
    }
    s.src_gone = false;			// the name has its data (DECISIONS 2026-12-04)
    s.pub_shadow = s.shadow;
    s.pub_names = s.data_names;
    no_shadow(s);
    a.r_shut = s.ht;			// as it was:  for the alias's test
    a.r_row = s.ct;

    s.ht = std::max(s.ht, s.ct) + 1;	// past both
    s.ct = 0;
    a.r_h = s.ht;
    break;
  case FENCE_BEGIN:
    if (const auto me = s.opens.find(o.ident); o.c != 0xff &&
	me != s.opens.end() && (me->second.past & bit(o.c))) {
      a.r = REFUSED;			// its client has asked elsewhere since
      break;
    }
    a.r_pub = s.phase == PUBLISHING;
    if (a.r_pub) {
      a.r = s.opens.contains(o.tgt) ? OK : GONE;
      a.r_arg = s.shadow;		// to be published first
      break;
    }
    if (auto i = s.opens.find(o.tgt); i != s.opens.end()) {
      /* its client's moved once already, and its gateway has taken a new
       * handle since, under which it takes up nothing of that client's */
      if (o.c == 0xff || !(i->second.moved & bit(o.c)) ||
	  i->second.fence) {
	i->second.fence = std::max<u8>(i->second.fence, 1);
	abandon(s, o.tgt);
      }
      if (o.c != 0xff) {
	i->second.moved |= bit(o.c);
	supersede(s, o.ident, o.c);
      }
      a.r_h = i->second.h;
      a.r_shut = i->second.fence;
    } else {
      a.r = GONE;
    }
    /* one being built has been shown to nobody:  nothing to name in */
    a.r_arg = s.phase == READY_NOW ? s.shadow : 0;
    break;
  case FENCE_DONE:
    if (auto i = s.opens.find(o.tgt);
	i != s.opens.end() && i->second.h == o.th && i->second.fence == 1) {
      i->second.fence = 2;
    }
    break;
  case READMIT:
    if (auto i = s.opens.find(o.ident);
	i != s.opens.end() && i->second.h == o.th &&
	(i->second.fence == 2 || (!i->second.fence && i->second.past))) {
      if ((i->second.moved & ~mask(o.arg)) || (i->second.past & ~mask(o.w))) {
	a.r = AGAIN;			// another client moved since it looked
	break;
      }
      abandon(s, o.ident);		// under the handle that goes
      i->second.h = o.h;		// who moved stays
      i->second.fence = 0;
      i->second.past = 0;
    } else {
      a.r = REFUSED;
    }
    break;
  case GIVE_UP:
    if (!admitted(s, o)) {
      a.r = REFUSED;
      break;
    }
    s.opens[o.ident].given |= bit(o.c);
    hold(s.opens[o.ident], o.c, o.n);
    break;
  case LET_GIVEN:				// o.arg:  kept with a lock
    if (s.opens.contains(o.ident) && !admitted(s, o) &&
	!FSIO_SKIP_CHECK(MULTIGW_LET_GO_TRIED_AGAIN)) {
      a.r = REFUSED;			// hold_for_reclaim():  FENCED
      break;
    }
    /* the held open's own state:  one its client has made here since, or
     * another held open of its, keeps its access, deny and lock (1.4a, step 6) */
    if (FSIO_SKIP_CHECK(MULTIGW_LETS_GO_ITS_OWN)) {
      const auto& g = s.procs[o.proc];
      const auto i = s.opens.find(o.ident);
      for (u8 n = 1; n < OPENS; ++n) {
	if (n != o.n && (g.kept.has(o.c, n) || g.given.has(o.c, n)) &&
	    ((s.row == o.ident && s.row_c == o.c && s.row_open == n) ||
	     (i != s.opens.end() && (i->second.hcl.has(o.c, n) ||
				     i->second.hdeny.has(o.c, n))))) {
	  return fmt::format("what is held for c{}'s later open at gw{} is "
			     "released as an earlier one's time ends", o.c + 1,
			     o.proc + 1);
	}
      }
    }
    if (s.row == o.ident && s.row_c == o.c && s.row_open == o.n) {
      no_row(s);
    }
    if (auto i = s.opens.find(o.ident); i != s.opens.end() &&
	(!o.arg || admitted(s, o))) {
      unhold(i->second, o.c, o.n);
      if (!o.arg && o.w) {
	i->second.given &= ~bit(o.c);	// the last held open of its here
      }
    }
    unhold_closed(s, o.ident, o.c, o.n);
    break;
  case NOTE:
    s.notes[o.tgt] |= bit(o.c);
    break;
  case CLEAR:
    if (!declared(s, o.tgt)) {
      return fmt::format("id{}'s opens and locks cleared, not declared dead",
			 o.tgt);
    }
    if (s.hold == o.tgt) {
      s.hold = s.hold_h = 0;		// a dead renamer's (Z35)
    }
    /* only what is fenced:  an open that landed since is not */
    if (const auto i = s.opens.find(o.tgt); i != s.opens.end() &&
	i->second.fence != 2 && !FSIO_SKIP_CHECK(MULTIGW_CLEARS_FENCED_ONLY)) {
      a.r = AGAIN;
      break;
    }
    if (s.row == o.tgt && !o.arg) {
      if (const auto k = s.keys.find(o.tgt);
	  k != s.keys.end() && k->second.window) {
	return fmt::format("c{}'s lock at id{} cleared, its time to reclaim "
			   "not over", s.row_c + 1, o.tgt);
      }
      no_row(s);
    }
    a.r_pub = false;
    if (!o.arg) {
      s.held.erase(o.tgt);
    } else if (const auto i = s.opens.find(o.tgt);
	       i != s.opens.end() && (i->second.cl || i->second.hcl)) {
      auto& h = s.held[o.tgt];
      h.first.merge(i->second.cl);
      h.first.merge(i->second.hcl);
      h.second.merge(i->second.deny);
      h.second.merge(i->second.hdeny);
    }
    if (s.shadow && s.opens.contains(o.tgt)) {
      s.finalized = true;	// its finalize's new shadow, whose entry says so
    }
    if (s.opens.erase(o.tgt) && s.opens.empty() && s.phase == READY_NOW) {
      s.phase = PUBLISHING;
      s.builder = o.ident;
    }
    /* or being published since another's clear, which may never go on with
     * it:  whoever finds it does */
    if (s.phase == PUBLISHING) {
      a.r_pub = true;
      a.r_arg = s.shadow;
    }
    break;
  case NAME_CLONE:
    if (o.shadow && o.shadow == s.shadow) {
      auto& n = s.clone_names[o.tgt];
      n = std::max(n, o.th);
    }
    break;
  case NAME_DATA:
    if (o.shadow && o.shadow == s.shadow) {
      auto& n = s.data_names[o.tgt];
      n = std::max(n, o.th);
    }
    break;
  case RECORD: {
    if (o.shadow != s.shadow) {
      a.r = REFUSED;
      break;
    }
    const auto n = s.clone_names.find(o.ident);
    if (n != s.clone_names.end() && o.h <= n->second) {
      a.r = REFUSED;
      break;
    }
    s.rec = std::max(s.rec, o.w);
    s.rcell = s.cell;
    s.ct += o.arg + 1;			// past what its gateway showed (2.4)
    a.r_h = s.ct;
    a.r_arg = s.rcell;
    if (!s.rec_by) {			// W4 row 3:  the record names it
      s.rec_by = o.ident;
      s.rec_by_h = o.h;
    } else if (s.rec_by != o.ident || s.rec_by_h != o.h) {
      s.rec_others = true;
    }
    break;
  }
  case INIT_RECORD: {			// N-7:  a first write's, again
    if (o.shadow != s.shadow || s.phase != BUILDING) {
      a.r = REFUSED;
      break;
    }
    const auto n = s.clone_names.find(o.ident);
    if (n != s.clone_names.end() && o.h <= n->second) {
      a.r = REFUSED;
      break;
    }
    s.ct = o.arg;
    break;
  }
  case WRITE: {
    const bool published = o.shadow != s.shadow;
    if (published && o.shadow != s.pub_shadow) {
      a.r = REFUSED;			// an older shadow's, collected
      break;
    }
    const auto& names = published ? s.pub_names : s.data_names;
    const auto n = names.find(o.ident);
    if (n != names.end() && o.h <= n->second) {
      a.r = REFUSED;
      break;
    }
    if (published) {
      if (o.w != s.pub) {
	return fmt::format("write w{} of c{} lands on published content",
			   o.w, o.c);
      }
      break;
    }
    if (o.w < s.answered && s.cell != o.w) {
      return fmt::format("write w{} of c{} lands over w{}, newer and "
			 "answered", o.w, o.c, s.answered);
    }
    if (s.row_c != 0xff && s.row_c != o.c) {
      return fmt::format("write w{} of c{} lands while c{} holds the lock",
			 o.w, o.c, s.row_c);
    }
    if (s.phase != READY_NOW && s.cell != o.w) {
      return fmt::format("write w{} of c{} lands on a shadow being {}", o.w,
			 o.c, s.phase == BUILDING ? "built" : "published");
    }
    s.cell = o.w;
    s.landed_at[o.w] = ++s.landings;
    a.r_h = s.landings;
    break;
  }
  case CLONE:				// to its own shadow, or a dropped one
    break;
  case SCAN:
    a.r_arg = o.shadow == s.shadow ? s.cell : 0;
    break;
  case HOLD:				// design 6.3 step 1:  writers only
    if (s.src_gone) {
      a.r = GONE;			// unlinked by another's rename
      break;
    }
    if (s.hold || !s.opens.empty() || s.shadow) {
      a.r = BUSY;
      break;
    }
    s.hold = o.ident;
    s.hold_h = o.h;
    break;
  case COPY:
    if (s.src_gone) {
      a.r = GONE;
      break;
    }
    a.r_arg = s.pub;
    a.r_h = s.idtag;
    break;
  case UNLINK_SRC:
    if ((s.hold != o.ident || s.hold_h != o.h) &&
	!FSIO_SKIP_CHECK(MULTIGW_RENAME_UNLINK_GUARDED)) {
      a.r = REFUSED;			// its hold gone:  both names stay
      break;
    }
    /* what the copy took, still there (DECISIONS 2026-12-22) */
    if (s.idtag != o.arg && !FSIO_SKIP_CHECK(MULTIGW_RENAME_UNLINK_ID_TAG)) {
      a.r = REFUSED;			// replaced since:  both names stay
      break;
    }
    if (!s.opens.empty()) {
      return fmt::format("a rename unlinks the name id{} has open",
			 s.opens.begin()->first);
    }
    if (s.pub != o.w) {
      return fmt::format("a rename's unlink removes w{}, published after its "
			 "copy of w{}", s.pub, o.w);
    }
    if (s.idtag != o.arg) {
      return fmt::format("a rename's unlink removes what overwrote its source "
			 "after its copy");
    }
    if (conf.rename_dst) {
      s.src_gone = true;
    }
    break;
  case RELEASE_HOLD:
    if (s.hold == o.ident && s.hold_h == o.h) {
      s.hold = s.hold_h = 0;
    }
    break;
  case STAT_TAGS:
    if (s.src_gone) {
      a.r = GONE;
      break;
    }
    a.r_h = s.idtag;
    a.r_arg = s.ttag;
    break;
  case REMOVE_HEAD:
    if (s.src_gone) {
      a.r = GONE;			// ENOENT
      break;
    }
    /* ERR_FSIO_CONFLICT:  the object replaced since, the remove ordered
     * before the replacement, and the name left (DECISIONS 2026-12-23);
     * without it, W19's retry re-reads and removes what is there */
    if (s.idtag != o.arg && s.ttag != o.w &&
	!FSIO_SKIP_CHECK(MULTIGW_REMOVE_TAIL_TAG)) {
      break;
    }
    if (s.ttag != o.w) {
      return fmt::format("c{}'s remove deletes an object other than the one "
			 "it found", o.c + 1);
    }
    s.src_gone = true;
    break;
  case DST_READ:
    a.r_h = s.dtag;
    break;
  case COPY_DST:
    /* unchanged since the renamer read it (DECISIONS 2026-12-23) */
    if (s.dtag != o.arg && !FSIO_SKIP_CHECK(MULTIGW_RENAME_COPY_DST_ID_TAG)) {
      a.r = REFUSED;			// the rename fails, the source in place
      break;
    }
    if (s.dtag != o.arg) {
      return fmt::format("a rename's copy lands over a destination other "
			 "than the one its renamer read");
    }
    ++s.dtag;
    break;
  }
  return std::nullopt;
}

/* ------------------------------------------------- what a gateway does */

void send(State& s, u8 pi, Task& t, Op o)
{
  auto& g = s.procs[pi];
  o.proc = pi;
  o.thread = t.id;
  o.ident = g.ident;
  if (!o.h) {
    o.h = t.h;
  }
  if (!o.shadow) {
    o.shadow = g.shadow;
  }
  s.net.push_back(o);
}

void finish(State& s, u8 pi, u8 id)
{
  std::erase_if(s.procs[pi].tasks, [id](const Task& t) { return t.id == id; });
}

/* the file closed, its handle's number is drawn again if nothing has it, so
 * a client trying again comes back to a state seen before */
void forget_handle(State& s, u8 pi)
{
  auto& g = s.procs[pi];
  const u8 ident = g.ident, h = g.h;
  auto named = [&](const std::map<u8, u8>& n) {
    const auto i = n.find(ident);
    return i != n.end() && i->second >= h;
  };
  if (g.next_h != h + 1 || named(s.clone_names) || named(s.data_names) ||
      named(s.pub_names) ||
      std::any_of(s.net.begin(), s.net.end(), [&](const Op& o) {
	return (o.ident == ident && o.h == h) ||
	  (o.tgt == ident && o.th == h);
      }) ||
      std::any_of(s.procs.begin(), s.procs.end(), [&](const Proc& x) {
	return std::any_of(x.tasks.begin(), x.tasks.end(), [&](const Task& t) {
	  return t.tgt == ident && t.th == h;
	});
      })) {
    return;
  }
  g.next_h = h;
}

enum Answer : u8 { DID, ASK_AGAIN, NO_LOCK, NOT_OPEN };

/* the client gets its answer, if it still waits for this one here */
/* the lock's clients' time to reclaim is over, its row not yet cleared:
 * nobody else can have it, and its client may be told it is gone */
bool time_over(const State& s)
{
  const auto k = s.keys.find(s.row);
  return s.row_c != 0xff && declared(s, s.row) &&
    (k == s.keys.end() || !k->second.window);
}

Viol answer(State& s, u8 pi, const Task& t, u8 a)
{
  if (t.c == 0xff || t.kind == EXPIRE) {
    return std::nullopt;
  }
  auto& c = s.clients[t.c];
  if (c.st != ASKING || c.gw != pi || c.serial != t.serial) {
    return std::nullopt;
  }
  c.st = IDLE;
  c.serial = 0;
  if (a == ASK_AGAIN) {
    if (t.kind == ACQUIRE && t.failover && s.clients.size() == 1 &&
	s.moves <= 1 && !s.cuts && !s.left_behind) {
      return fmt::format("c{}'s reclaim told to try again, in an ordinary "
			 "failover", t.c + 1);
    }
    return std::nullopt;
  }
  if (a == NOT_OPEN) {
    c.opened = false;
    return std::nullopt;
  }
  if (a == NO_LOCK) {
    if (t.reclaim && !(s.broken & bit(t.c)) && !time_over(s)) {
      return fmt::format("c{} told its lock is gone, which nobody removed",
			 t.c + 1);
    }
    s.procs[pi].revoked &= ~bit(t.c);
    c.holds = c.reclaim = false;	// told
    c.st = LOST;
    return std::nullopt;
  }
  switch (t.kind) {
  case ACQUIRE:
    if (t.part == OPEN) {
      c.opened = true;
      if (t.nodeleg) {
	c.returned = true;		// told:  no delegation
	c.returning = false;
      }
      break;
    }
    if (t.reclaim && (s.broken & bit(t.c))) {
      return fmt::format("c{}'s reclaim granted, its lock gone in between",
			 t.c + 1);
    }
    if (t.reclaim) {
      s.procs[pi].revoked &= ~bit(t.c);	// RECLAIM_COMPLETE
    }
    c.holds = true;
    c.unlocking = false;
    c.reclaim = false;
    c.wrote = c.wrote && t.reclaim;
    if (c.unc) {
      c.resend = true;			// its verifier changed
    }
    break;
  case WRITE_REQ:
    c.wrote = true;
    c.resend = false;
    c.unc = std::max(c.unc, t.w);
    c.cur = 0;
    s.answered = std::max(s.answered, t.w);
    break;
  case COMMIT:
    if (s.shadow && s.rec < t.w) {
      return fmt::format("commit of w{} answered, the record at w{}", t.w,
			 s.rec);
    }
    s.committed = std::max(s.committed, t.w);
    c.unc = 0;
    break;
  case RETURN:
    c.returned = true;
    c.returning = false;
    s.recall = false;
    break;
  case GETATTR: {
    const uint16_t v = t.lt | (uint16_t(t.ld) << 8);
    const uint16_t what = uint16_t(t.lv) << 8 | t.w;
    const bool own = v % 4 == 2;
    /* a recorded value never goes back, but for the alias:  after its own
     * publish a gateway keeps the value it gave, others give the new one */
    if (!own && !t.aliased) {
      if (v < c.seen_v) {
	return fmt::format("c{} sees the change value go back, {} after {}",
			   t.c + 1, v, c.seen_v);
      }
      c.seen_v = v;
    }
    const uint32_t k = v | (own ? uint32_t(s.procs[pi].ident) << 16 : 0);
    auto two = [&](const auto& m, auto key) -> Viol {
      if (const auto i = m.find(key); i != m.end() && i->second != what) {
	return fmt::format("change value {} given for attributes v{} data w{}, "
			   "and for v{} w{}", v, i->second >> 8,
			   i->second & 0xff, what >> 8, what & 0xff);
      }
      return std::nullopt;
    };
    /* a pair kept, an attribute change elsewhere not heard of, may never have
     * been:  to one client its value stands for one content still */
    const uint64_t ck = k | (uint64_t(t.c) << 32);
    if (auto x = two(s.cvalues, ck)) {
      return x;
    }
    s.cvalues[ck] = what;
    if (!t.hit) {
      if (auto x = two(s.values, k)) {
	return x;
      }
      s.values[k] = what;
    }
    break;
  }
  case SETATTR:
    break;
  case RENAME:
    if (conf.rename_dst) {
      s.renamed |= bit(t.c);
    }
    break;
  case REMOVE:
    break;
  case RELEASE:
    if (s.shadow && s.rec < c.unc) {
      return fmt::format("an unlock after w{} answered, the record at w{}",
			 c.unc, s.rec);
    }
    s.committed = std::max(s.committed, c.unc);
    c.unc = 0;
    c.holds = c.opened = false;
    c.unlocking = false;
    break;
  }
  return std::nullopt;
}

/* the file's calls but writes and commits go one at a time (the handle's
 * mutex) */
bool exclusive(u8 k)
{
  return k != WRITE_REQ && k != COMMIT && k != GETATTR;
}

bool file_busy(const Proc& g, u8 but)
{
  return std::any_of(g.tasks.begin(), g.tasks.end(), [&](const Task& t) {
    return t.id != but && !t.queued && exclusive(t.kind) &&
      !(t.kind == ACQUIRE && t.pc == WAITING);
  });
}

/* a gateway that finds its identity declared dead:  its clients are told,
 * and it starts with nothing under a new one */
void start_again(State& s, u8 pi)
{
  auto& g = s.procs[pi];
  for (u8 ci = 0; ci < s.clients.size(); ++ci) {
    auto& c = s.clients[ci];
    if (c.gw != pi) {
      if (c.sess == pi) {
	c.sess = 0xff;
      }
      continue;
    }
    if (c.holds && !reclaims(c) && (g.told & bit(ci))) {
      c.holds = false;
      c.st = LOST;
    } else if (has_open(c) && c.st != LOST) {
      c.opened = false;			// told (1.7)
      c.st = c.st == ASKING ? IDLE : c.st;
    } else if (c.st == ASKING) {
      c.st = IDLE;			// asked again
    }
  }
  g.tasks.clear();
  g.h = g.shadow = g.unrec = g.nun = 0;
  g.rec_task = 0xff;
  g.reading = 0xff;
  g.rt = g.rcl = g.rsh = g.done_w = g.done_at = 0;
  g.cv = false;
  g.open_c = g.told = g.ended = g.seen = 0;
  g.noted = g.revoked = 0;
  g.kept = g.given = {};
  g.cur = {};
  g.refused = g.building = false;
  g.waits = g.cut;
  if (g.waits) {
    return;				// its watches first
  }
  if (!FSIO_SKIP_CHECK(MULTIGW_NEW_IDENTITY)) {
    g.ident = s.next_ident++;
  }
  s.keys[g.ident] = Key{};
}

constexpr u8 SUB_NONE = 0, SUB_KEY = 1, SUB_BEGIN = 2, SUB_CLONE = 3,
  SUB_DATA = 4, SUB_DONE = 5, SUB_CLEAR = 6, SUB_NOTE = 7,
  SUB_SCAN = 8, SUB_PUBLISH = 9;

/* a number for c's new open:  none of its held opens' there, nor one that an
 * operation of its on its way names */
u8 new_open(const State& s, u8 pi, u8 c)
{
  const auto& g = s.procs[pi];
  for (u8 n = 1; n < OPENS; ++n) {
    if (!g.kept.has(c, n) && !g.given.has(c, n) &&
	std::none_of(s.net.begin(), s.net.end(), [&](const Op& o) {
	  return o.proc == pi && o.c == c && o.n == n;
	})) {
      return n;
    }
  }
  ceph_abort_msg("more held opens than are modelled");
}

/* deals with the next identity met, or false, none left.  True:  an op is
 * on its way */
bool next_met(State& s, u8 pi, Task& t)
{
  if (!t.others) {
    t.sub = SUB_NONE;
    return false;
  }
  t.tgt = std::countr_zero(t.others);
  t.others &= ~bit(t.tgt);
  t.tgt_dead = false;
  t.moving = 0xff;
  t.sub = SUB_KEY;
  send(s, pi, t, Op{.kind = KEY_READ, .tgt = t.tgt});
  return true;
}

/* steps within it:  true, an op on its way;  false, done with them all */
bool met_step(State& s, u8 pi, Task& t)
{
  switch (t.sub) {
  case SUB_KEY: {
    const bool dead = t.r == GONE && !FSIO_SKIP_CHECK(MULTIGW_DEAD_MET);
    /* what it reclaims, held for it there already, is there to take */
    const bool reclaims = t.kind == ACQUIRE && t.reclaim &&
      ((t.r_row_c == t.c && t.r_row == t.tgt && (dead || !t.r_given)) ||
       (t.part != LOCK_ONLY && (t.r_dident & bit(t.tgt)))) &&
      !FSIO_SKIP_CHECK(MULTIGW_BEFORE_RECLAIM);
    const bool gone = t.kind == ACQUIRE && t.joined && !listed(s, t.tgt);
    t.tgt_dead = dead;
    t.keep = dead && t.r_arg;
    if (!dead && !reclaims && !gone) {
      return next_met(s, pi, t);
    }
    if (reclaims && !dead && listed(s, t.tgt)) {
      t.sub = SUB_NOTE;			// nothing is taken from it
      send(s, pi, t, Op{.kind = NOTE, .c = t.c, .tgt = t.tgt});
      return true;
    }
    if (reclaims) {
      t.moving = t.c;
    }
    t.sub = SUB_BEGIN;
    send(s, pi, t, Op{.kind = FENCE_BEGIN, .c = t.moving, .tgt = t.tgt});
    return true;
  }
  case SUB_BEGIN:
    if (t.r_pub) {
      t.sub = SUB_SCAN;
      send(s, pi, t, Op{.kind = SCAN, .shadow = t.back});
      return true;
    }
    if (t.r == GONE) {
      if (t.tgt_dead) {
	t.sub = SUB_CLEAR;
	send(s, pi, t, Op{.kind = CLEAR, .tgt = t.tgt, .arg = t.keep});
	return true;
      }
      return next_met(s, pi, t);
    }
    if (!t.r_shut) {
      return next_met(s, pi, t);	// moved from it before
    }
    t.th = t.r_h;
    t.found = true;
    t.sub = SUB_CLONE;
    send(s, pi, t, Op{.kind = NAME_CLONE, .tgt = t.tgt, .th = t.th,
		      .shadow = t.r_arg});
    return true;
  case SUB_CLONE:
    t.sub = SUB_DATA;
    if (!FSIO_SKIP_CHECK(MULTIGW_NAMES_DATA)) {
      send(s, pi, t, Op{.kind = NAME_DATA, .tgt = t.tgt, .th = t.th,
			.shadow = t.back});
      return true;
    }
    [[fallthrough]];
  case SUB_DATA:
    t.sub = SUB_DONE;
    send(s, pi, t, Op{.kind = FENCE_DONE, .tgt = t.tgt, .th = t.th});
    return true;
  case SUB_DONE:
    if (t.tgt_dead) {
      t.sub = SUB_CLEAR;
      send(s, pi, t, Op{.kind = CLEAR, .tgt = t.tgt, .arg = t.keep});
      return true;
    }
    return next_met(s, pi, t);
  case SUB_CLEAR:
    if (t.r == AGAIN) {
      t.sub = SUB_BEGIN;
      send(s, pi, t, Op{.kind = FENCE_BEGIN, .tgt = t.tgt});
      return true;
    }
    if (t.r_pub) {
      t.tgt_dead = false;		// cleared
      t.back = t.r_arg;
      t.sub = SUB_SCAN;
      send(s, pi, t, Op{.kind = SCAN, .shadow = t.back});
      return true;
    }
    return next_met(s, pi, t);
  case SUB_SCAN:
    t.sub = SUB_PUBLISH;
    send(s, pi, t, Op{.kind = PUBLISH, .w = t.r_arg, .shadow = t.back});
    return true;
  case SUB_PUBLISH:
    if (t.tgt_dead) {
      t.sub = SUB_BEGIN;		// what is left there
      send(s, pi, t, Op{.kind = FENCE_BEGIN, .tgt = t.tgt});
      return true;
    }
    return next_met(s, pi, t);
  }
  return false;
}

/* the task's next step, its last op answered:  every path sends one op or
 * ends it */
/* a change made here:  counted, and since a GETATTR began;  it drops the
 * publish's alias, as any change does (§4.6, A.6) */
void local_change(Proc& g)
{
  g.changed = true;
  if (!FSIO_SKIP_CHECK(MULTIGW_WRITE_DROPS_ALIAS)) {
    g.alias_t = 0;
  }
  for (auto& t : g.tasks) {
    t.dirty |= t.kind == GETATTR;
  }
}

/* an open, a grant, or a change of the binding:  what was read is read again
 * (DECISIONS 2026-12-29, "(L-4, revised)") */
void drop_attrs(Proc& g)
{
  g.cv = false;
  for (auto& t : g.tasks) {
    t.dropped |= t.kind == GETATTR;
  }
}

/* `n` writes recorded, the newest `w`;  by their count where one update goes
 * at a time, a client that moved sending an older write again */
void recorded(Proc& g, u8 n, u8 w)
{
  g.nun -= std::min(g.nun, n);
  if (conf.change ? !g.nun : g.unrec == w) {
    g.unrec = 0;
  }
}

/* the record lock:  false, another update is under way, and it waits */
bool may_record(Proc& g, Task& t)
{
  if (!conf.change) {
    return true;
  }
  if (g.rec_task != 0xff) {
    t.recwait = true;
    return false;
  }
  g.rec_task = t.id;
  return true;
}

/* the record a GETATTR goes by, and what is not in it, taken together
 * (state_lock) */
void snapshot(const Proc& g, Task& t)
{
  const bool own = g.shadow && (!t.lshadow || t.lshadow == g.shadow);
  t.sct = t.lshadow ? t.lc : t.lt;
  t.scell = t.lshadow ? t.lcell : t.ld;
  if (own && (t.lshadow || t.hit) && g.rsh == g.shadow && g.rt > t.sct &&
      !FSIO_SKIP_CHECK(MULTIGW_GETATTR_TAKES_NEWER)) {
    t.sct = g.rt;
    t.scell = g.rcl;
  }
  t.sn = own && (t.lshadow || t.hit) ? g.nun : 0;
  t.sw = own && (t.lshadow || t.hit) && g.unrec ? g.done_w : 0;
}

Viol advance(State& s, u8 pi, u8 id)
{
  auto& g = s.procs[pi];
  Task& t = *task_of(s, pi, id);
  auto done = [&](u8 a) -> Viol {
    const Task copy = t;
    finish(s, pi, id);
    return answer(s, pi, copy, a);
  };
  auto refused = [&]() -> Viol {
    g.refused = true;
    return done(ASK_AGAIN);
  };
  if (t.sub != SUB_NONE) {
    if (t.sub == SUB_BEGIN && t.r == REFUSED) {
      return refused();
    }
    if (t.sub == SUB_BEGIN) {
      t.back = t.r_arg;			// the shadow named in
    }
    if (t.sub == SUB_NOTE) {
      if (t.part != LOCK_ONLY && !(g.told & bit(t.c))) {
	g.open_c &= ~bit(t.c);		// the open fails
      }
      return done(ASK_AGAIN);
    }
    if (met_step(s, pi, t)) {
      return std::nullopt;
    }
  }
  switch (t.kind) {
  case ACQUIRE:
    switch (t.pc) {
    case 0:
      if (g.refused) {
	return done(ASK_AGAIN);
      }
      if (g.ended & bit(t.c)) {
	return done(ASK_AGAIN);		// its old open, yet to be dropped
      }
      if (t.part == LOCK_ONLY) {
	if (!g.h || !(g.open_c & bit(t.c))) {
	  return done(NOT_OPEN);
	}
	t.h = g.h;
	t.pc = 5;
	send(s, pi, t, Op{.kind = LOCK, .c = t.c, .arg = u8(t.reclaim),
			  .n = g.cur[t.c]});
	return std::nullopt;
      }
      if (!g.h) {
	t.pc = 1;
	send(s, pi, t, Op{.kind = HINT_ADD});
	return std::nullopt;
      }
      t.h = g.h;
      t.pc = 3;
      send(s, pi, t, Op{.kind = MEET, .c = t.c, .arg = u8(t.reclaim)});
      return std::nullopt;
    case 1:
      t.h = g.next_h++;
      t.pc = 2;
      send(s, pi, t, Op{.kind = JOIN, .c = t.c, .arg = u8(t.reclaim)});
      return std::nullopt;
    case 2:
      if (t.r == REFUSED) {
	return refused();
      }
      if (t.r == DENIED && conf.deleg && !t.reclaim) {
	s.recall = true;
      }
      if (t.r == DENIED) {
	g.next_h = t.h;			// not used
	if (!g.h && !g.kept && !g.given) {
	  t.pc = 16;
	  send(s, pi, t, Op{.kind = HINT_DROP, .tgt = g.ident});
	  return std::nullopt;
	}
	return done(t.reclaim ? NO_LOCK : ASK_AGAIN);
      }
      if (t.r == BUSY && t.r_shut && !listed(s, t.r_arg)) {
	/* a rename's hold, its renamer gone:  the join gives up after
	 * rgw_fsio_join_wait (EAGAIN), and whoever declares the renamer dead
	 * clears its hold (design 6.3, Z35) */
	g.next_h = t.h;			// not used
	if (!g.h && !g.kept && !g.given) {
	  t.pc = 18;
	  send(s, pi, t, Op{.kind = HINT_DROP, .tgt = g.ident});
	  return std::nullopt;
	}
	return done(ASK_AGAIN);
      }
      if (t.r == BUSY) {
	g.next_h = t.h;			// not used
	t.back = t.r_h;
	if (listed(s, t.r_arg)) {
	  /* librgw waits for it to finish (rgw_fsio_publish_wait) */
	  t.pc = 1;
	  return advance(s, pi, id);
	}
	if (t.r_pub) {
	  t.pc = 13;
	  send(s, pi, t, Op{.kind = SCAN, .shadow = t.back});
	  return std::nullopt;
	}
	t.pc = 1;			// and again
	t.joined = true;
	t.others = bit(t.r_arg);
	if (next_met(s, pi, t)) {
	  return std::nullopt;
	}
	return advance(s, pi, id);
      }
      g.h = t.h;
      t.joined = true;
      [[fallthrough]];
    case 3:
      if (t.r == DENIED) {
	s.recall = s.recall || (conf.deleg && !t.reclaim);
	return done(t.reclaim ? NO_LOCK : ASK_AGAIN);
      }
      if (t.r == GONE || t.r_shut) {
	return refused();
      }
      if (!g.shadow) {
	g.shadow = t.r_arg;
      }
      if (!(g.open_c & bit(t.c))) {
	g.cur[t.c] = new_open(s, pi, t.c);
      }
      g.open_c |= bit(t.c);
      if (t.reclaim) {
	g.seen &= ~bit(t.c);
      }
      t.pc = 4;
      t.others = t.r_others;
      if (next_met(s, pi, t)) {
	return std::nullopt;
      }
      [[fallthrough]];
    case 4:
      if (conf.deny && t.part == OPEN) {
	t.pc = 15;
	send(s, pi, t, Op{.kind = SHARE, .c = t.c,
			  .w = u8(wants_deny(s, t.c)), .arg = u8(t.reclaim),
			  .n = g.cur[t.c]});
	return std::nullopt;
      }
      [[fallthrough]];
    case 17:
      if (t.part == OPEN) {
	drop_attrs(g);
	return done(DID);
      }
      t.pc = 5;
      send(s, pi, t, Op{.kind = LOCK, .c = t.c, .arg = u8(t.reclaim),
			  .n = g.cur[t.c]});
      return std::nullopt;
    case 5:
      if (t.r == REFUSED && t.waited && t.h != g.h && g.h &&
	  !(s.opens.contains(g.ident) && s.opens.at(g.ident).fence)) {
	/* P12:  a waiting request goes with its gateway's new handle */
	return fmt::format("c{}'s waiting lock refused under its gateway's old "
			   "handle", t.c + 1);
      }
      if (t.r == REFUSED) {
	return refused();
      }
      if (t.r == AGAIN) {
	t.pc = 3;
	send(s, pi, t, Op{.kind = MEET});
	return std::nullopt;
      }
      if (t.r == GONE) {
	return done(NO_LOCK);
      }
      if (t.r == BUSY) {
	if (conf.v3) {
	  t.pc = WAITING;
	  t.waited = true;
	  return std::nullopt;
	}
	return done(ASK_AGAIN);
      }
      if (const auto& c = s.clients[t.c];
	  t.waited && (c.gw != pi || c.st != ASKING || c.serial != t.serial)) {
	if (g.told & bit(t.c)) {
	  return done(ASK_AGAIN);	// a later request of its has it here
	}
	/* the client, told of the grant, turns it down */
	t.pc = 11;
	send(s, pi, t, Op{.kind = UNLOCK, .c = t.c, .n = g.cur[t.c]});
	return std::nullopt;
      }
      g.told |= bit(t.c);
      g.seen &= ~bit(t.c);	// an open held here before keeps its timer
      drop_attrs(g);
      return done(DID);
    case 11:
      return done(ASK_AGAIN);
    case 15:
      if (t.r == REFUSED) {
	return refused();
      }
      if (t.r == DENIED) {
	s.recall = s.recall || (conf.deleg && !t.reclaim);
	if (!(g.told & bit(t.c))) {
	  g.open_c &= ~bit(t.c);	// the open fails:  it holds nothing here
	}
	return done(t.reclaim ? NO_LOCK : ASK_AGAIN);
      }
      t.nodeleg = t.r_arg;
      t.pc = 17;
      return advance(s, pi, id);
    case 16:
      return done(t.reclaim ? NO_LOCK : ASK_AGAIN);
    case 18:
      return done(ASK_AGAIN);
    case 13:
      t.pc = 14;
      send(s, pi, t, Op{.kind = PUBLISH, .w = t.r_arg, .shadow = t.back});
      return std::nullopt;
    case 14:
      t.pc = 1;
      return advance(s, pi, id);
    case WAITING:				// the lock in the way has gone
      t.pc = 5;
      send(s, pi, t, Op{.kind = LOCK, .c = t.c, .n = g.cur[t.c]});
      return std::nullopt;
    }
    break;
  case WRITE_REQ:
    if (t.pc == 0) {
      if (g.ended & bit(t.c)) {
	return done(ASK_AGAIN);
      }
      if (!(g.told & bit(t.c))) {
	return done(NO_LOCK);		// a state ID ganesha no longer has
      }
      if (!g.h || g.refused) {
	return done(ASK_AGAIN);
      }
      t.h = g.h;
      if (!g.shadow) {
	g.building = true;
	t.pc = 2;
	send(s, pi, t, Op{.kind = CONSTRUCT});
	return std::nullopt;
      }
      t.pc = 1;
      send(s, pi, t, Op{.kind = WRITE, .c = t.c, .w = t.w});
      return std::nullopt;
    }
    if (t.pc == 4 && t.r == AGAIN) {
      /* N-7:  an S3 change moved the head:  the record takes its time,
       * once;  moved again, the client is told to try again.  The driver
       * abandons the shadow then and builds another;  the model resumes
       * it, which reaches the same values */
      if (!t.tries) {
	t.tries = 1;
	t.copied = t.r_h;
	t.pc = 5;
	send(s, pi, t, Op{.kind = INIT_RECORD, .shadow = t.back,
			  .arg = t.copied});
	return std::nullopt;
      }
      g.building = false;
      return done(ASK_AGAIN);
    }
    if (t.pc >= 2 && t.r != OK) {
      g.building = false;
      return t.r == BUSY ? done(ASK_AGAIN) : refused();
    }
    if (t.r == REFUSED) {
      return refused();
    }
    if (t.pc == 2 && !t.r_shut) {
      t.back = t.r_arg;
      t.copied = t.r_h;
      t.pc = 3;
      send(s, pi, t, Op{.kind = CLONE, .shadow = t.back});
      return std::nullopt;
    }
    if (t.pc == 3 || t.pc == 5) {
      t.pc = 4;
      send(s, pi, t, Op{.kind = READY, .shadow = t.back, .arg = t.copied});
      return std::nullopt;
    }
    if (t.pc == 2 || t.pc == 4) {
      g.shadow = t.pc == 2 ? t.r_arg : t.back;
      g.building = false;
      t.pc = 1;
      send(s, pi, t, Op{.kind = WRITE, .c = t.c, .w = t.w});
      return std::nullopt;
    }
    g.unrec = std::max(g.unrec, t.w);
    local_change(g);			// librgw's
    ++g.nun;
    g.done_w = t.w;
    g.done_at = t.r_h;
    return done(DID);
  case COMMIT:
    if (t.pc == 0) {
      if (g.ended & bit(t.c)) {
	return done(ASK_AGAIN);
      }
      if (!(g.told & bit(t.c))) {
	return done(NO_LOCK);
      }
      if (!g.h || g.refused) {
	return done(ASK_AGAIN);
      }
      if (!may_record(g, t)) {
	return std::nullopt;
      }
      t.h = g.h;
      t.pc = 1;
      t.back = std::max(t.w, g.unrec);
      t.th = g.nun;			// the writes it records
      send(s, pi, t, Op{.kind = RECORD, .w = t.back, .arg = t.th});
      return std::nullopt;
    }
    if (t.r == REFUSED) {
      return refused();
    }
    recorded(g, t.th, t.back);
    return done(DID);
  case RECORD_TIMED:
    /* DECISIONS 2026-12-22, W4 row 1:  while another client has the file
     * open, the gateway records its writes on its own cadence, a barrier
     * no client asked for */
    if (t.pc == 0) {
      if (!g.h || g.refused || !g.unrec) {
	return done(DID);
      }
      if (!may_record(g, t)) {
	return std::nullopt;
      }
      t.h = g.h;
      t.pc = 1;
      t.back = g.unrec;
      t.th = g.nun;
      send(s, pi, t, Op{.kind = RECORD, .w = t.back, .arg = t.th});
      return std::nullopt;
    }
    if (t.r == REFUSED) {
      return refused();
    }
    recorded(g, t.th, t.back);
    return done(DID);
  case RELEASE:
  case EXPIRE:
    switch (t.pc) {
    case 0:
      if (g.refused || (g.ended & bit(t.c))) {
	return done(ASK_AGAIN);
      }
      if (t.kind == RELEASE && !(g.told & bit(t.c))) {
	return done(NO_LOCK);
      }
      t.pc = 10;
      if (t.kind == EXPIRE) {
	/* what it waits for here goes with its lease */
	const auto ci = t.c;
	std::erase_if(g.tasks, [ci](const Task& o) {
	  return o.c == ci && o.kind == ACQUIRE && o.pc == WAITING;
	});
      }
      return advance(s, pi, id);		// erased tasks move this one
    case 10:
      if (g.unrec && !FSIO_SKIP_CHECK(MULTIGW_UNLOCK_IS_A_BARRIER) &&
	  !may_record(g, t)) {
	return std::nullopt;
      }
      t.h = g.h;
      t.pc = 1;
      if (g.unrec && !FSIO_SKIP_CHECK(MULTIGW_UNLOCK_IS_A_BARRIER)) {
	t.w = g.unrec;
	t.th = g.nun;
	send(s, pi, t, Op{.kind = RECORD, .w = t.w, .arg = t.th});
	return std::nullopt;
      }
      t.r = OK;
      [[fallthrough]];
    case 1:
      if (t.r == REFUSED) {
	return refused();
      }
      recorded(g, t.th, t.w);
      t.pc = 2;
      if (t.kind == EXPIRE && (g.noted & g.told & bit(t.c))) {
	t.pc = 3;
	send(s, pi, t, Op{.kind = GIVE_UP, .c = t.c, .n = g.cur[t.c]});
	return std::nullopt;
      }
      send(s, pi, t, Op{.kind = UNLOCK, .c = t.c, .n = g.cur[t.c]});
      return std::nullopt;
    case 3:
      if (t.r == REFUSED) {
	return refused();
      }
      g.given.add(t.c, g.cur[t.c]);
      [[fallthrough]];
    case 2:
      g.told &= ~bit(t.c);
      g.open_c &= ~bit(t.c);
      g.noted &= ~bit(t.c);
      return done(DID);
    }
    break;
  case CLOSE:
    switch (t.pc) {
    case 0:
      t.h = g.h;
      t.pc = 1;
      send(s, pi, t, Op{.kind = MEET});
      return std::nullopt;
    case 1:
      if (t.r == GONE || t.r_shut) {
	return refused();
      }
      t.pc = 2;
      t.others = FSIO_SKIP_CHECK(MULTIGW_CLOSE_LOOKS) ? 0 : t.r_others;
      if (next_met(s, pi, t)) {
	return std::nullopt;
      }
      [[fallthrough]];
    case 2:
      t.pc = 3;
      send(s, pi, t, Op{.kind = LEAVE});
      return std::nullopt;
    case 3:
      if (t.r == REFUSED) {
	return refused();
      }
      if (t.r_arg) {
	t.back = t.r_arg;
	t.pc = 5;
	send(s, pi, t, Op{.kind = SCAN, .shadow = t.back});
	return std::nullopt;
      }
      [[fallthrough]];
    case 6:
      /* its own publish:  the value it gave stays, if the head was as it
       * last saw it and the record named only it (A.6;  DECISIONS
       * 2026-12-22, W4 row 3).  Only what the publisher knows:  the
       * GETATTR check finds a value that stands for content its client
       * lacks */
      g.alias_t = t.pc == 6 && t.r == OK && g.last_v && !g.changed &&
	t.r_given && g.last_ht == t.r_shut ? t.r_h : 0;
      forget_handle(s, pi);
      if (g.unrec) {
	g.done_at = 0;		// fenced, never recorded:  its client sends it again
      }
      g.h = g.shadow = g.unrec = g.nun = 0;
      g.rt = g.rcl = g.rsh = 0;
      drop_attrs(g);
      g.seen = 0;
      if (g.kept) {
	return done(DID);		// the listing stays for the lock
      }
      t.pc = 4;
      send(s, pi, t, Op{.kind = HINT_DROP, .tgt = g.ident});
      return std::nullopt;
    case 4:
      return done(DID);
    case 5:
      t.pc = 6;
      send(s, pi, t, Op{.kind = PUBLISH, .w = t.r_arg, .shadow = t.back});
      return std::nullopt;
    }
    break;
  case LET_GO:
    switch (t.pc) {
    case 0:
      t.h = g.h;
      t.pc = 1;
      if (g.given.has(t.c, t.n)) {
	t.pc = 3;
	auto left = g.given;
	left.del(t.c, t.n);
	send(s, pi, t, Op{.kind = LET_GIVEN, .c = t.c,
			  .w = u8(!(left.any() & bit(t.c))), .n = t.n});
	return std::nullopt;
      }
      if (FSIO_SKIP_CHECK(MULTIGW_LETS_GO_HELD_ONLY)) {
	send(s, pi, t, Op{.kind = UNLOCK, .c = t.c});
	return std::nullopt;
      }
      send(s, pi, t, Op{.kind = LET_GIVEN, .c = t.c, .arg = 1, .n = t.n});
      return std::nullopt;
    case 3:
      if (t.r == REFUSED) {
	return refused();		// its timer stays, for the new handle
      }
      g.given.del(t.c, t.n);
      return done(DID);			// the file is closed as any other
    case 1:
      if (t.r == REFUSED) {
	return refused();
      }
      g.kept.del(t.c, t.n);
      if (g.h || g.kept) {
	return done(DID);
      }
      t.pc = 2;
      send(s, pi, t, Op{.kind = HINT_DROP, .tgt = g.ident});
      return std::nullopt;
    case 2:
      return done(DID);
    }
    break;
  case SETATTR:
    if (t.pc == 0) {
      if (!g.h || g.refused) {
	return done(ASK_AGAIN);
      }
      t.h = g.h;
      t.pc = 1;
      send(s, pi, t, Op{.kind = FSIO_SETATTRS});
      return std::nullopt;
    }
    if (t.r == OK) {
      local_change(g);			// librgw's
      drop_attrs(g);
    }
    return t.r == REFUSED ? refused() :
      t.r == BUSY ? done(ASK_AGAIN) : done(DID);
  case GETATTR:
    switch (t.pc) {
    case 0:
      t.must = g.done_at;
      t.dirty = false;
      [[fallthrough]];
    case 7:				// or another's read is over
      t.dropped = false;
      if (g.cv && (!g.shadow || !g.cv_sh || g.cv_sh == g.shadow)) {
	/* the attributes kept:  no read, and no wait */
	t.hit = true;
	t.lt = g.cv_t;
	t.lv = g.cv_v;
	t.ld = g.cv_d;
	t.lshadow = g.cv_sh;
	t.lc = g.cv_ct;
	t.lcell = g.cv_cell;
	snapshot(g, t);
	t.pc = 4;
	return advance(s, pi, id);
      }
      /* one read of the attributes at a time:  another's under way is waited
       * for, and its result used (D-14) */
      if (g.reading != 0xff && g.reading != id &&
	  !FSIO_SKIP_CHECK(MULTIGW_ONE_ATTRS_READ)) {
	t.pc = 7;
	return std::nullopt;
      }
      g.reading = id;
      t.pc = 1;
      send(s, pi, t, Op{.kind = STATH});
      return std::nullopt;
    case 3:
      /* N-6:  the head held still across the clone's read:  the two
       * times are a pair that existed at once */
      if (t.r_h == t.lt && t.r_row == t.lshadow) {
	t.pc = 4;
	return advance(s, pi, id);
      }
      if (t.tries) {
	/* moved again:  EAGAIN, the client told to try again (O-a), and whoever
	 * waited for this read the same */
	g.reading = 0xff;
	std::vector<u8> waited;
	for (const auto& x : g.tasks) {
	  if (x.kind == GETATTR && x.pc == 7) {
	    waited.push_back(x.id);
	  }
	}
	for (auto w : waited) {
	  const Task copy = *task_of(s, pi, w);
	  finish(s, pi, w);
	  if (auto v = answer(s, pi, copy, ASK_AGAIN)) {
	    return v;
	  }
	}
	const Task copy = *task_of(s, pi, id);
	finish(s, pi, id);
	return answer(s, pi, copy, ASK_AGAIN);
      }
      t.tries = 1;
      [[fallthrough]];
    case 1:
      t.lt = t.r_h;
      t.lv = t.r_arg;
      t.ld = t.r_shut;
      t.lshadow = t.r_row;
      if (t.lshadow) {
	t.pc = 2;
	send(s, pi, t, Op{.kind = STATC, .shadow = t.lshadow});
	return std::nullopt;
      }
      snapshot(g, t);			// no shadow:  the head's twice
      t.pc = 4;
      return advance(s, pi, id);
    case 2:
      if (t.r == GONE) {
	t.pc = 7;
	return advance(s, pi, id);
      }
      t.lc = t.r_h;
      t.lcell = t.r_arg;
      /* its own update under way may be in what was read, or not:  that one's
       * end tells */
      if (g.rec_task != 0xff && g.shadow == t.lshadow &&
	  !FSIO_SKIP_CHECK(MULTIGW_GETATTR_WAITS_FOR_RECORD)) {
	t.wait_rec = g.rec_task;
	t.pc = 6;
	return std::nullopt;
      }
      [[fallthrough]];
    case 6:
      snapshot(g, t);
      if (!FSIO_SKIP_CHECK(MULTIGW_GETATTR_HEAD_HOLDS)) {
	t.pc = 3;
	send(s, pi, t, Op{.kind = STATH});
	return std::nullopt;
      }
      t.pc = 4;
      [[fallthrough]];
    case 4: {
      const u8 data = t.sw ? t.sw : t.scell;
      uint16_t v = 4 * (uint16_t(t.lt) + t.sct);
      if (t.sw) {
	v += 4 * t.sn + 2;		// its own writes, not recorded
      }
      if (const auto at = s.landed_at.find(data);
	  t.must && (at == s.landed_at.end() || at->second < t.must)) {
	return fmt::format("a GETATTR at gw{} shows w{}, not a write answered "
			   "there before it began", pi + 1, data);
      }
      if (!t.hit) {
	g.reading = 0xff;
	if (!t.dropped) {
	  g.cv = true;
	  g.cv_t = t.lt;
	  g.cv_v = t.lv;
	  g.cv_d = t.ld;
	  g.cv_sh = t.lshadow;
	  g.cv_ct = t.lshadow ? t.lc : 0;
	  g.cv_cell = t.lshadow ? t.lcell : 0;
	}
      }
      if (g.alias_t && (t.lshadow || t.lt != g.alias_t)) {
	g.alias_t = 0;			// somebody else changed it
      }
      t.aliased = g.alias_t != 0;
      if (g.alias_t) {
	v = g.last_v;
      } else {
	g.last_ht = t.lt;
	g.last_ct = t.lshadow ? t.sct : 0;
      }
      g.last_v = v;
      g.changed = t.dirty;		// counted as it began
      t.w = data;
      t.lt = v & 0xff;
      t.ld = v >> 8;
      return done(DID);
    }
    }
    break;
  case RETURN:
    if (t.pc == 0) {
      if (!(g.told & bit(t.c)) && !(g.open_c & bit(t.c))) {
	return done(NOT_OPEN);
      }
      t.h = g.h;
      t.pc = 1;
      send(s, pi, t, Op{.kind = UNDENY, .c = t.c});
      return std::nullopt;
    }
    if (t.r == REFUSED) {
      return refused();
    }
    return done(DID);
  case REMOVE:
    /* R-3:  the head's tags as found, then the delete with both */
    switch (t.pc) {
    case 0:
      t.pc = 1;
      send(s, pi, t, Op{.kind = STAT_TAGS});
      return std::nullopt;
    case 1:
      if (t.r == GONE) {
	return done(ASK_AGAIN);		// ENOENT
      }
      t.rtag = t.r_h;
      t.rtail = t.r_arg;
      t.pc = 2;
      send(s, pi, t, Op{.kind = REMOVE_HEAD, .c = t.c, .w = t.rtail,
			.arg = t.rtag});
      return std::nullopt;
    case 2:
      return done(t.r == OK ? DID : ASK_AGAIN);
    }
    break;
  case RENAME: {
    /* design 6.3:  a handle of its own (Z4), drawn again if nothing has it */
    auto over = [&](u8 a) -> Viol {
      if (g.next_h == t.h + 1 && s.hold_h != t.h &&
	  std::none_of(s.net.begin(), s.net.end(), [&](const Op& o) {
	    return o.ident == g.ident && o.h == t.h;
	  })) {
	g.next_h = t.h;
      }
      return done(a);
    };
    switch (t.pc) {
    case 0:
      /* librgw refuses to rename a file it has open (rgw_file.cc:726) */
      if (g.refused || g.h) {
	return done(ASK_AGAIN);
      }
      t.h = g.next_h++;
      t.pc = 1;
      /* listed by the rename itself before the hold, for whoever clears
       * a dead renamer's:  a listing found with nothing at the file stays
       * for a later sweep (design 6.3 step 4, Z35) */
      t.joined = !g.kept && !g.given;
      send(s, pi, t, Op{.kind = HINT_ADD});
      return std::nullopt;
    case 1:
      /* its own key first, as each pass reads it:  declared dead, it
       * takes no hold, which nothing would then clear */
      t.pc = 8;
      send(s, pi, t, Op{.kind = KEY_READ, .tgt = g.ident});
      return std::nullopt;
    case 8:
      if (t.r == GONE && !FSIO_SKIP_CHECK(MULTIGW_RENAME_READS_KEY)) {
	t.found = false;
	t.pc = 6;
	return advance(s, pi, id);
      }
      if (conf.rename_dst) {
	t.pc = 10;
	send(s, pi, t, Op{.kind = DST_READ});
	return std::nullopt;
      }
      t.pc = 2;
      send(s, pi, t, Op{.kind = HOLD});
      return std::nullopt;
    case 10:
      t.dtag = t.r_h;
      t.pc = 2;
      send(s, pi, t, Op{.kind = HOLD});
      return std::nullopt;
    case 2:
      if (t.r == BUSY || t.r == GONE) {
	t.found = false;		// EPERM, after rgw_fsio_join_wait;  ENOENT
	t.pc = 6;
	return advance(s, pi, id);
      }
      t.pc = 3;
      send(s, pi, t, Op{.kind = COPY});
      return std::nullopt;
    case 3:
      if (t.r == GONE) {
	t.found = false;		// ENOENT
	t.pc = 5;
	send(s, pi, t, Op{.kind = RELEASE_HOLD});
	return std::nullopt;
      }
      t.copied = t.r_arg;
      t.ctag = t.r_h;
      if (conf.rename_dst) {
	t.pc = 9;
	send(s, pi, t, Op{.kind = COPY_DST, .c = t.c, .w = t.rn,
				    .arg = t.dtag});
	return std::nullopt;
      }
      [[fallthrough]];
    case 9:
      if (t.pc == 9 && t.r == REFUSED) {
	t.found = false;
	t.pc = 5;
	send(s, pi, t, Op{.kind = RELEASE_HOLD});
	return std::nullopt;
      }
      t.pc = 4;
      send(s, pi, t, Op{.kind = UNLINK_SRC, .w = t.copied, .arg = t.ctag});
      return std::nullopt;
    case 4:
      t.found = t.r == OK;
      t.pc = 5;
      send(s, pi, t, Op{.kind = RELEASE_HOLD});
      return std::nullopt;
    case 5:
      t.pc = 6;
      [[fallthrough]];
    case 6:
      if (t.joined && !g.h && !g.kept && !g.given) {
	t.pc = 7;
	send(s, pi, t, Op{.kind = HINT_DROP, .tgt = g.ident});
	return std::nullopt;
      }
      [[fallthrough]];
    case 7:
      return over(t.found ? DID : ASK_AGAIN);
    }
    break;
  }
  case TAKE_HANDLE:
    switch (t.pc) {
    case 0:
      t.pc = 1;
      send(s, pi, t, Op{.kind = KEY_READ, .tgt = g.ident});
      return std::nullopt;
    case 1:
      if (t.r == GONE) {
	start_again(s, pi);
	return std::nullopt;
      }
      t.pc = 2;
      send(s, pi, t, Op{.kind = MEET});
      return std::nullopt;
    case 2:
      if (t.r == OK && !t.r_shut && t.r_past) {
	t.th = t.r_h;
	t.pc = 8;
	return advance(s, pi, id);
      }
      if (t.r == GONE || !t.r_shut) {
	/* not fenced, or nothing there:  its open never made, or its
	 * identity cleared since the key was read */
	if (t.r == GONE) {
	  if (g.h) {
	    t.pc = 1;
	    send(s, pi, t, Op{.kind = KEY_READ, .tgt = g.ident});
	    return std::nullopt;
	  }
	}
	g.refused = false;
	drop_attrs(g);
	return done(DID);
      }
      t.th = t.r_h;
      if (t.r_shut == 1) {
	t.pc = 3;
	send(s, pi, t, Op{.kind = NAME_CLONE, .tgt = g.ident, .th = t.th});
	return std::nullopt;
      }
      t.pc = 6;
      return advance(s, pi, id);
    case 3:
      t.pc = 4;
      send(s, pi, t, Op{.kind = NAME_DATA, .tgt = g.ident, .th = t.th});
      return std::nullopt;
    case 4:
      t.pc = 5;
      send(s, pi, t, Op{.kind = FENCE_DONE, .tgt = g.ident, .th = t.th});
      return std::nullopt;
    case 5:
      t.pc = 2;
      send(s, pi, t, Op{.kind = MEET});
      return std::nullopt;
    case 6:
      /* the clients that moved since it last looked:  the open each has
       * here is gone, and ganesha is to drop it */
      if (!FSIO_SKIP_CHECK(MULTIGW_MOVED_CLIENT_ENDS)) {
	g.ended |= t.r_moved & ~g.seen & g.open_c;
      }
      g.seen |= t.r_moved;
      [[fallthrough]];
    case 8: {
      /* those who have asked elsewhere since:  the same, and what librgw has
       * waiting from them fails.  It cannot see what ganesha has queued */
      g.ended |= t.r_past & g.open_c;
      std::vector<Task> old;
      for (const auto& o : g.tasks) {
	if (o.kind == ACQUIRE && o.pc == WAITING &&
	    ((t.r_past | t.r_moved) & bit(o.c))) {
	  old.push_back(o);
	}
      }
      for (const auto& o : old) {
	finish(s, pi, o.id);
	if (auto v = answer(s, pi, o, ASK_AGAIN)) {
	  return v;
	}
      }
      Task& me = *task_of(s, pi, id);
      me.h = g.next_h++;
      me.pc = 7;
      send(s, pi, me, Op{.kind = READMIT, .w = u8(me.r_past), .th = me.th,
			 .arg = u8(me.r_moved)});
      return std::nullopt;
    }
    case 7:
      if (t.r != OK) {
	t.pc = 1;
	send(s, pi, t, Op{.kind = KEY_READ, .tgt = g.ident});
	return std::nullopt;
      }
      g.h = t.h;
      g.refused = false;
      drop_attrs(g);
      for (auto& o : g.tasks) {
	if (o.kind == ACQUIRE && o.pc == WAITING) {
	  o.h = g.h;
	}
      }
      return done(DID);
    }
    break;
  case DECLARE:
    switch (t.pc) {
    case 0:
      t.pc = 1;
      send(s, pi, t, Op{.kind = KEY_READ, .tgt = t.th ? t.th : t.tgt});
      return std::nullopt;
    case 1:
      if (t.r == GONE) {
	if (t.r_arg && !t.replaces && !t.ends) {
	  return done(DID);		// replaced since:  for its time's end
	}
	if (t.r_arg && t.ends) {
	  t.pc = 2;			// its clients' time is over
	  send(s, pi, t, Op{.kind = KEY_END_WINDOW, .tgt = t.tgt});
	  return std::nullopt;
	}
	t.pc = 2;			// declared already:  gone on with
	t.r = OK;
	return advance(s, pi, id);
      }
      if (listed(s, t.tgt)) {
	return done(DID);
      }
      t.returns = t.r_arg;
      t.pc = 2;
      send(s, pi, t, Op{.kind = KEY_DECLARE, .w = t.replaces, .tgt = t.tgt,
			.arg = t.returns});
      return std::nullopt;
    case 2:
      if (t.r == REFUSED) {
	return done(DID);
      }
      /* as the key has it, whoever was first */
      t.keep = t.r != GONE && t.r_arg;
      t.pc = 3;
      send(s, pi, t, Op{.kind = HINT_READ, .tgt = t.tgt});
      return std::nullopt;
    case 3:
      if (t.keep) {
	if (t.r == GONE) {
	  return done(DID);		// its window's end removes the key
	}
      } else if (t.r == GONE) {
	t.pc = 5;
	send(s, pi, t, Op{.kind = KEY_REMOVE, .tgt = t.tgt});
	return std::nullopt;
      }
      /* it may end up publishing what the other left:  it lists the file
       * first, as a publisher does (design 4.2, step 1) */
      t.pc = 7;
      if (!g.h && !g.kept && !g.given) {
	send(s, pi, t, Op{.kind = HINT_ADD});
	return std::nullopt;
      }
      [[fallthrough]];
    case 7:
      t.pc = 4;
      t.found = false;
      t.tgt_dead = true;
      t.moving = 0xff;
      t.sub = SUB_BEGIN;
      send(s, pi, t, Op{.kind = FENCE_BEGIN, .tgt = t.tgt});
      return std::nullopt;
    case 4:
      if (t.keep) {
	t.pc = 5;			// the rest at its window's end
	return advance(s, pi, id);
      }
      t.returns = t.tgt;
      t.pc = 6;
      /* nothing there:  its open may be on its way, so the listing stays
       * for a later sweep;  so too while a call of its, a rename's hold,
       * may yet land:  the expirer waits rgw_fsio_op_timeout (design 3.8
       * step 6), which no op of the target in flight stands for here */
      if ((t.found && std::none_of(s.net.begin(), s.net.end(),
				   [&](const Op& o) {
				     return o.ident == t.tgt;
				   })) ||
	  FSIO_SKIP_CHECK(MULTIGW_KEEPS_LISTING)) {
	send(s, pi, t, Op{.kind = HINT_DROP, .tgt = t.tgt});
	return std::nullopt;
      }
      [[fallthrough]];
    case 6:
      t.pc = 5;
      send(s, pi, t, Op{.kind = KEY_REMOVE, .tgt = t.returns});
      return std::nullopt;
    case 5:
      if (!g.h && !g.kept && !g.given &&
	  std::none_of(s.net.begin(), s.net.end(), [&](const Op& o) {
	    return o.proc == pi && o.thread == t.id;
	  })) {
	t.pc = 8;			// its own listing, no longer needed
	send(s, pi, t, Op{.kind = HINT_DROP, .tgt = g.ident});
	return std::nullopt;
      }
      return done(DID);
    case 8:
      return done(DID);
    }
    break;
  }
  return fmt::format("the model:  task {} at step {} went nowhere", t.kind,
		     t.pc);
}

/* ------------------------------------------------------- the actions */

u8 add_task(State& s, u8 pi, Task t)
{
  auto& g = s.procs[pi];
  /* an id no task nor op under way of this gateway's has */
  for (t.id = 0;; ++t.id) {
    if (!task_of(s, pi, t.id) &&
	std::none_of(s.net.begin(), s.net.end(), [&](const Op& o) {
	  return o.proc == pi && o.thread == t.id;
	})) {
      break;
    }
  }
  g.tasks.push_back(t);
  return t.id;
}

/* starts a task of the gateway's own */
Viol run_task(State& s, u8 pi, Task t)
{
  t.queued = false;
  const u8 id = add_task(s, pi, t);
  return advance(s, pi, id);
}

using Run = std::function<Viol(State&)>;
using Add = std::function<void(std::string, Run, bool)>;

/* a number no request of the client's still about has, so a retry comes
 * back to a state seen before */
u8 new_serial(const State& s, u8 ci)
{
  for (u8 n = 1;; ++n) {
    if (n != s.clients[ci].serial &&
	std::none_of(s.procs.begin(), s.procs.end(), [&](const Proc& g) {
	  return std::any_of(g.tasks.begin(), g.tasks.end(),
			     [&](const Task& t) {
			       return t.c == ci && t.serial == n;
			     });
	})) {
      return n;
    }
  }
}

void ask(State& s, u8 ci, Task t)
{
  auto& c = s.clients[ci];
  if (c.sess != c.gw) {
    c.reclaim = reclaims(c);
    c.opened = false;
    c.sess = c.gw;
    if (!c.reclaim) {
      s.procs[c.gw].revoked &= ~bit(ci);	// RECLAIM_COMPLETE
    }
  }
  t.failover = t.reclaim && std::none_of(
    s.procs.begin(), s.procs.end(), [&](const Proc& g) {
      return g.up && &g != &s.procs[c.gw];
    });
  c.st = ASKING;
  t.c = ci;
  t.serial = c.serial = new_serial(s, ci);
  if (s.procs[c.gw].up) {
    /* what it asked here before and gave up on goes with its old state */
    std::erase_if(s.procs[c.gw].tasks, [ci](const Task& o) {
      return o.c == ci &&
	(o.queued || (o.kind == ACQUIRE && o.pc == WAITING));
    });
    add_task(s, c.gw, t);
  }
}

void actions(const State& s0, const Add& add)
{
  /* a client's next request */
  for (u8 ci = 0; ci < s0.clients.size(); ++ci) {
    const auto& c = s0.clients[ci];
    const auto name = fmt::format("c{}", ci + 1);
    if (c.st == IDLE) {
      if (c.holds && reclaims(c)) {
	const u8 part = conf.v3 ? BOTH : has_open(c) ? LOCK_ONLY : OPEN;
	add(name + (part == OPEN ? " opens to reclaim" : " reclaims"),
	    [ci, part](State& s) -> Viol {
	  ask(s, ci, Task{.kind = ACQUIRE, .reclaim = true, .part = part});
	  return std::nullopt;
	}, false);
      } else if (!c.holds && c.left) {
	const u8 part = conf.v3 ? BOTH : has_open(c) ? LOCK_ONLY : OPEN;
	add(name + (part == OPEN ? " opens" : " locks"),
	    [ci, part](State& s) -> Viol {
	  ask(s, ci, Task{.kind = ACQUIRE, .part = part});
	  return std::nullopt;
	}, false);
      } else if (!c.holds) {
	add(name + " is done", [ci](State& s) -> Viol {
	  s.clients[ci].st = DONE;
	  return std::nullopt;
	}, false);
      } else {
	if (c.cur || c.resend || (c.left && !c.unlocking)) {
	  add(name + " writes", [ci](State& s) -> Viol {
	    auto& x = s.clients[ci];
	    if (x.resend) {
	      ask(s, ci, Task{.kind = WRITE_REQ, .w = x.unc});
	      return std::nullopt;
	    }
	    if (!x.cur) {
	      x.cur = s.next_w++;
	      --x.left;
	    }
	    ask(s, ci, Task{.kind = WRITE_REQ, .w = x.cur});
	    return std::nullopt;
	  }, false);
	}
	if (!c.cur && !c.resend) {
	  if (c.unc && !c.unlocking) {
	    add(name + " commits", [ci](State& s) -> Viol {
	      ask(s, ci, Task{.kind = COMMIT, .w = s.clients[ci].unc});
	      return std::nullopt;
	    }, false);
	  }
	  if (c.wrote) {
	    add(name + " unlocks and closes", [ci](State& s) -> Viol {
	      s.clients[ci].unlocking = true;
	      ask(s, ci, Task{.kind = RELEASE});
	      return std::nullopt;
	    }, false);
	  }
	}
      }
    }
    if (conf.change && c.st == IDLE && has_open(c) && !reclaims(c)) {
      add(name + " sends GETATTR", [ci](State& s) -> Viol {
	ask(s, ci, Task{.kind = GETATTR});
	return std::nullopt;
      }, false);
      if (s0.setattrs < conf.attrs) {
	add(name + " sends SETATTR", [ci](State& s) -> Viol {
	  ++s.setattrs;
	  ask(s, ci, Task{.kind = SETATTR});
	  return std::nullopt;
	}, false);
      }
    }
    /* an NFS remove, by a client with nothing open (R-3) */
    if (s0.removes < conf.remove && c.st == IDLE && !c.holds &&
	!has_open(c) && s0.procs[c.gw].up) {
      add(name + " removes the file", [ci](State& s) -> Viol {
	++s.removes;
	ask(s, ci, Task{.kind = REMOVE});
	return std::nullopt;
      }, false);
    }
    /* design 6.3:  a rename, by a client with nothing open */
    if (s0.renames < conf.rename && c.st == IDLE && !c.holds &&
	!has_open(c) && s0.procs[c.gw].up) {
      add(name + " renames the file", [ci](State& s) -> Viol {
	++s.renames;
	ask(s, ci, Task{.kind = RENAME, .rn = s.renames});
	return std::nullopt;
      }, false);
    }
    /* recalled, or its return to be sent again after recovering */
    if (c.st == IDLE && ci == 0 && conf.deleg && (s0.recall || c.returning) &&
	has_open(c) && !c.returned) {
      add(name + " returns its delegation", [](State& s) -> Viol {
	s.clients[0].returning = true;
	ask(s, 0, Task{.kind = RETURN});
	return std::nullopt;
      }, false);
    }
    if (c.st == IDLE || c.st == ASKING) {
      if (s0.moves < conf.moves) {
	for (u8 g = 0; g < s0.procs.size(); ++g) {
	  if (g == c.gw || !s0.procs[g].up) {
	    continue;
	  }
	  add(fmt::format("{} moves to gw{}", name, g + 1),
	      [ci, g](State& s) -> Viol {
	    auto& x = s.clients[ci];
	    ++s.moves;
	    s.left_behind = s.left_behind || x.st == ASKING;
	    /* its unlock's data committed, it has let go locally and sent
	     * the unlock:  nothing to reclaim.  Linux commits a file's dirty
	     * data before it unlocks (do_unlk()), then lets go locally before
	     * sending the unlock (nlmclnt_unlock(), nfs4_proc_unlck()) */
	    if (x.unlocking &&
		std::any_of(s.procs[x.gw].tasks.begin(), s.procs[x.gw].tasks.end(),
			    [ci](const Task& t) {
			      return t.c == ci && t.kind == RELEASE && t.pc == 2;
			    })) {
	      s.committed = std::max(s.committed, x.unc);
	      x.unc = 0;
	      x.holds = x.opened = x.reclaim = false;
	      x.unlocking = false;
	    }
	    x.gw = g;
	    x.st = IDLE;
	    x.serial = new_serial(s, ci);
	    return std::nullopt;
	  }, true);
	}
      }
      if (!s0.procs[c.gw].up) {
	bool other = s0.moves < conf.moves &&
	  std::any_of(s0.procs.begin(), s0.procs.end(),
		      [](const Proc& g) { return g.up; });
	add(name + (other ? " gives up, its gateway gone" : " gives up"),
	    [ci](State& s) -> Viol {
	  auto& x = s.clients[ci];
	  x.st = AWAY;
	  x.holds = false;
	  return std::nullopt;
	}, false);
      }
    }
  }
  for (u8 pi = 0; pi < s0.procs.size(); ++pi) {
    const auto& g = s0.procs[pi];
    const auto name = fmt::format("gw{}", pi + 1);
    /* ops land, one gateway's on one object in order */
    for (size_t i = 0; i < s0.net.size(); ++i) {
      const auto& o = s0.net[i];
      if (o.proc != pi ||
	  std::any_of(s0.net.begin(), s0.net.begin() + i, [&](const Op& e) {
	    return e.proc == pi && e.ident == o.ident &&
	      object_of(e.kind) == object_of(o.kind);
	  })) {
	continue;
      }
      add(fmt::format("{} {}{}{}{}{}", name, op_name(o.kind),
		      o.c != 0xff ? fmt::format(" c{}", o.c + 1) : "",
		      o.w ? fmt::format(" w{}", o.w) : "",
		      o.tgt ? fmt::format(" of id{}", o.tgt) : "",
		      fmt::format(" by id{}", o.ident)),
	  [i](State& s) -> Viol {
	const Op o = s.net[i];
	s.net.erase(s.net.begin() + i);
	auto& g = s.procs[o.proc];
	Task* t = g.up && g.ident == o.ident ?
	  task_of(s, o.proc, o.thread) : nullptr;
	if (auto v = land(s, o, t)) {
	  return v;
	}
	for (u8 ci = 0; ci < s.clients.size(); ++ci) {
	  if (!s.clients[ci].holds) {
	    s.broken &= ~bit(ci);
	  } else if (s.row_c != ci) {
	    s.broken |= bit(ci);
	  }
	}
	if (t && conf.change && o.kind == RECORD) {
	  t->landed = true;		// its reply on its way
	  return std::nullopt;
	}
	return t ? advance(s, o.proc, o.thread) : std::nullopt;
      }, false);
    }
    if (!g.up) {
      if (s0.restarts < conf.restarts) {
	add(name + " is replaced", [pi](State& s) -> Viol {
	  ++s.restarts;
	  auto& x = s.procs[pi];
	  const auto old = x.ident;
	  x = Proc{};
	  x.ident = s.next_ident++;
	  s.keys[x.ident] = Key{};
	  for (auto& c : s.clients) {
	    if (c.sess == pi) {
	      c.sess = 0xff;
	    }
	    if (c.gw == pi && (c.st == IDLE || c.st == ASKING)) {
	      c.st = IDLE;
	      c.serial = 0;
	      c.opened = false;
	      c.reclaim = c.holds;
	    }
	  }
	  if (!s.keys.contains(old)) {
	    return std::nullopt;
	  }
	  return run_task(s, pi, Task{.kind = DECLARE, .tgt = old,
				      .replaces = true});
	}, false);
      }
      continue;
    }
    for (const auto& t : g.tasks) {
      if (t.landed) {
	add(name + " has its record's reply", [pi, id = t.id](State& s) -> Viol {
	  auto& g = s.procs[pi];
	  auto& t = *task_of(s, pi, id);
	  t.landed = false;
	  g.rec_task = 0xff;
	  if (t.r == OK) {
	    g.rt = t.r_h;
	    g.rcl = t.r_arg;
	    g.rsh = g.shadow;
	  }
	  if (auto v = advance(s, pi, id)) {
	    return v;
	  }
	  /* who waited for this one */
	  std::vector<u8> woken;
	  for (auto& x : s.procs[pi].tasks) {
	    if (x.wait_rec == id) {
	      x.wait_rec = 0xff;
	      woken.push_back(x.id);
	    }
	  }
	  for (auto w : woken) {
	    if (auto v = advance(s, pi, w)) {
	      return v;
	    }
	  }
	  return std::nullopt;
	}, false);
      } else if (t.kind == GETATTR && t.pc == 7 && g.reading == 0xff) {
	add(fmt::format("{} goes on with c{}'s GETATTR", name, t.c + 1),
	    [pi, id = t.id](State& s) { return advance(s, pi, id); }, false);
      } else if (t.recwait && g.rec_task == 0xff) {
	add(name + " goes on to record", [pi, id = t.id](State& s) -> Viol {
	  task_of(s, pi, id)->recwait = false;
	  return advance(s, pi, id);
	}, false);
      }
    }
    if (conf.change && g.cv && s0.expiries < conf.expiries) {
      add(name + "'s attributes expire", [pi](State& s) -> Viol {
	++s.expiries;
	s.procs[pi].cv = false;
	return std::nullopt;
      }, false);
    }
    for (const auto& t : g.tasks) {
      if (g.waits) {
	break;
      }
      if (!t.queued || (exclusive(t.kind) && file_busy(g, t.id)) ||
	  (t.kind == WRITE_REQ && g.building)) {
	continue;
      }
      static const char* what[] = {"lock", "write", "commit", "unlock",
				   "", "", "", "", "", "return", "GETATTR",
				   "SETATTR", "timed record", "rename",
				   "remove"};
      add(fmt::format("{} takes up c{}'s {}", name, t.c + 1,
		      t.part == OPEN ? "open" : what[t.kind]),
	  [pi, id = t.id](State& s) -> Viol {
	task_of(s, pi, id)->queued = false;
	return advance(s, pi, id);
      }, false);
    }
    const bool busy = file_busy(g, 0xff);
    /* woken:  the lock in the way has gone */
    for (const auto& t : g.tasks) {
      if (t.kind == ACQUIRE && t.pc == WAITING && !busy && !g.waits &&
	  !g.refused && (s0.row_c == 0xff || s0.row_c == t.c)) {
	add(fmt::format("{} tries c{}'s waiting lock", name, t.c + 1),
	    [pi, id = t.id](State& s) { return advance(s, pi, id); }, false);
      }
    }
    const bool idle = std::none_of(g.tasks.begin(), g.tasks.end(),
				   [](const Task& t) {
				     return t.kind != DECLARE;
				   });
    for (u8 ci = 0; !busy && !g.refused && ci < s0.clients.size(); ++ci) {
      const auto& c = s0.clients[ci];
      /* gone from here:  one that is here keeps its lease */
      if ((g.open_c & bit(ci)) && !(g.ended & bit(ci)) &&
	  (c.gw != pi || c.st == AWAY || c.st == LOST || c.st == DONE) &&
	  /* an NFSv3 client has no lease:  its timeout, if it asks
	   * elsewhere, or its reboot, some day, once it uses no lock */
	  (!conf.v3 || (g.noted & bit(ci)) || c.st == AWAY || c.st == LOST || c.st == DONE) &&
	  std::none_of(g.tasks.begin(), g.tasks.end(),
		       [ci](const Task& t) {
			 return t.c == ci &&
			   !(t.kind == ACQUIRE && t.pc == WAITING);
		       })) {
	add(fmt::format("{} ends c{}'s {}", name, ci + 1,
			conf.v3 ? "state" : "lease"),
	    [pi, ci](State& s) {
	  if (s.clients[ci].sess == pi && s.clients[ci].gw != pi) {
	    s.clients[ci].sess = 0xff;
	  }
	  return run_task(s, pi, Task{.kind = EXPIRE, .c = ci});
	}, false);
      }
      /* its inbox, where it matters */
      if (const auto n = s0.notes.find(g.ident); !g.cut &&
	  n != s0.notes.end() && (n->second & g.told & bit(ci))) {
	add(fmt::format("{} reads that c{} asks elsewhere", name, ci + 1),
	    [pi, ci](State& s) -> Viol {
	  auto& x = s.procs[pi];
	  x.noted |= bit(ci);
	  if (auto& m = s.notes[x.ident]; !(m &= ~bit(ci))) {
	    s.notes.erase(x.ident);
	  }
	  return std::nullopt;
	}, false);
      }
      /* ganesha removes an open that is gone as it closes one:  after what
       * is under way on it */
      if ((g.ended & bit(ci)) &&
	  std::none_of(g.tasks.begin(), g.tasks.end(), [ci](const Task& t) {
	    return t.c == ci && !t.queued;
	  })) {
	add(fmt::format("{} drops c{}'s old open", name, ci + 1),
	    [pi, ci](State& s) -> Viol {
	  auto& x = s.procs[pi];
	  const u8 n = x.cur[ci];
	  if (x.told & bit(ci)) {
	    x.kept.add(ci, n);
	  }
	  if (conf.deny) {
	    Task none{.id = 0xfe, .h = x.h};
	    send(s, pi, none, Op{.kind = UNSHARE, .c = ci,
				 .arg = u8(x.kept.has(ci, n)), .n = n});
	  }
	  if (!conf.v3) {
	    x.revoked |= x.open_c & bit(ci);
	  }
	  x.open_c &= ~bit(ci);
	  x.told &= ~bit(ci);
	  x.ended &= ~bit(ci);
	  return std::nullopt;
	}, false);
      }
      /* the time to reclaim is longer than a lease:  a client that is here
       * has been told by then */
      const bool waits = g.refused ||
	((g.revoked & bit(ci)) && c.gw == pi && c.sess == pi &&
	 (c.st == IDLE || c.st == ASKING));
      const auto holds = [&g, ci](u8 n) {
	return g.kept.has(ci, n) || g.given.has(ci, n);
      };
      for (u8 n = 1, many = 0; n < OPENS && !waits; ++n) {
	if (!holds(n)) {
	  continue;
	}
	add(fmt::format("{} lets c{}'s lock go, its time to reclaim over{}",
			name, ci + 1, many++ ? fmt::format(" ({})", many) : ""),
	    [pi, ci, n](State& s) {
	  return run_task(s, pi, Task{.kind = LET_GO, .c = ci, .n = n});
	}, false);
      }
    }
    /* SEQUENCE's flag, to a client that is here and not recovering */
    for (u8 ci = 0; ci < s0.clients.size(); ++ci) {
      const auto& c = s0.clients[ci];
      if ((g.revoked & bit(ci)) && c.gw == pi && c.sess == pi &&
	  (c.st == IDLE || c.st == ASKING) && !reclaims(c)) {
	add(fmt::format("c{} is told that its open at {} is gone", ci + 1, name),
	    [pi, ci](State& s) -> Viol {
	  auto& x = s.clients[ci];
	  s.procs[pi].revoked &= ~bit(ci);
	  x.opened = false;
	  x.serial = 0;
	  x.st = x.holds ? LOST : IDLE;
	  x.holds = false;
	  return std::nullopt;
	}, false);
      }
    }
    if (g.h && !g.open_c && !g.given && idle && !g.refused) {
      add(name + " closes the file", [pi](State& s) {
	return run_task(s, pi, Task{.kind = CLOSE});
      }, false);
    }
    /* refused, or told by its inbox;  and each pass reads its own key */
    const auto mine = s0.opens.find(g.ident);
    if (!busy && (g.refused || (g.h && mine != s0.opens.end() &&
				mine->second.fence) ||
		  (!g.waits && declared(s0, g.ident)))) {
      add(name + " takes a new handle", [pi](State& s) {
	s.procs[pi].refused = true;
	return run_task(s, pi, Task{.kind = TAKE_HANDLE});
      }, false);
    }
    if (g.cut && !declared(s0, g.ident) && s0.restarts < conf.restarts) {
      add(name + " is replaced, and still runs", [pi](State& s) -> Viol {
	++s.restarts;
	const auto old = s.procs[pi].ident;
	Proc x;
	x.ident = s.next_ident++;
	s.keys[x.ident] = Key{};
	s.procs.push_back(x);
	return run_task(s, s.procs.size() - 1,
			Task{.kind = DECLARE, .tgt = old, .replaces = true});
      }, true);
    }
    if (g.cut) {
      add(name + " is back in contact", [pi](State& s) -> Viol {
	auto& x = s.procs[pi];
	x.cut = false;
	if (x.waits || declared(s, x.ident)) {
	  start_again(s, pi);
	} else {
	  ++s.keys[x.ident].returns;
	}
	return std::nullopt;
      }, false);
    } else {
      for (const auto& [i, k] : s0.keys) {
	if (busy || i == g.ident || (listed(s0, i) && !k.declared)) {
	  continue;
	}
	if (std::any_of(s0.procs.begin(), s0.procs.end(), [i](const Proc& x) {
	      return x.up && std::any_of(
		x.tasks.begin(), x.tasks.end(), [i](const Task& t) {
		  return t.kind == DECLARE && (t.tgt == i || t.returns == i);
		});
	    })) {
	  continue;
	}
	add(k.window ? fmt::format("{} ends id{}'s window", name, i) :
	    fmt::format("{} declares id{} dead", name, i),
	    [pi, i = i, ends = k.window](State& s) {
	  return run_task(s, pi, Task{.kind = DECLARE, .tgt = i, .ends = ends});
	}, false);
      }
    }
    /* the sweep:  a listing whose identity has no key */
    for (auto i : s0.hints) {
      /* with nothing at the file it changes nothing:  not taken.  Its own
       * it does not sweep:  it finds its key gone, and starts again */
      if (busy || s0.keys.contains(i) || i == g.ident ||
	  (!s0.opens.contains(i) && s0.hold != i &&
	   !(s0.phase == PUBLISHING && s0.builder == i)) ||
	  std::any_of(s0.procs.begin(), s0.procs.end(), [i](const Proc& x) {
	    return x.up && std::any_of(
	      x.tasks.begin(), x.tasks.end(), [i](const Task& t) {
		return t.kind == DECLARE && (t.tgt == i || t.returns == i);
	      });
	  })) {
	continue;
      }
      add(fmt::format("{} sweeps id{}", name, i), [pi, i](State& s) {
	return run_task(s, pi, Task{.kind = DECLARE, .tgt = i});
      }, false);
    }
    /* W4 row 1:  the shared-file cadence */
    if (conf.change && s0.timed < conf.timed && g.up && !g.cut && g.h &&
	g.unrec &&
	std::count_if(s0.clients.begin(), s0.clients.end(),
		      [](const Client& c) { return has_open(c); }) > 1) {
      add(name + " records its writes (timed)", [pi](State& s) -> Viol {
	++s.timed;
	return run_task(s, pi, Task{.kind = RECORD_TIMED});
      }, false);
    }
    if (s0.crashes < conf.crashes) {
      add(name + " crashes", [pi](State& s) -> Viol {
	++s.crashes;
	auto& x = s.procs[pi];
	const auto ident = x.ident;
	x = Proc{};
	x.up = false;
	x.ident = ident;
	return std::nullopt;
      }, true);
    }
    if (!g.cut && s0.cuts < conf.cuts) {
      add(name + " is cut off", [pi](State& s) -> Viol {
	++s.cuts;
	s.procs[pi].cut = true;
	return std::nullopt;
      }, true);
    }
  }
  /* an S3 change in place (a copy onto itself with REPLACE, an ACL, tags):
   * the head's time and attributes move, and S3 waits for nothing
   * (invariant 14) */
  /* while a rename holds the file, its source overwritten:  an S3 PUT, or
   * a crossing rename's copy, neither of which waits for the hold
   * (invariant 14;  DECISIONS 2026-12-22, Q3).  What it writes is another
   * object's, outside the model:  only the ID tag moves */
  if (s0.hold && s0.puts < conf.rename_puts) {
    add("the held source is overwritten", [](State& s) -> Viol {
      ++s.puts;
      ++s.idtag;
      if (conf.remove) {
	++s.ttag;
      }
      s.src_gone = false;		// the name made again
      return std::nullopt;
    }, false);
  }
  /* a client told its rename is done writes the destination, which it
   * may:  the copy has made it (Q3) */
  for (u8 ci = 0; ci < s0.clients.size(); ++ci) {
    if (s0.dwrites < conf.rename_dst && (s0.renamed & bit(ci)) &&
	s0.clients[ci].st == IDLE) {
      add(fmt::format("c{} writes the destination", ci + 1),
	  [ci](State& s) -> Viol {
	++s.dwrites;
	++s.dtag;
	return std::nullopt;
      }, false);
    }
  }
  if (s0.s3attrs < conf.s3_attrs) {
    add("S3 changes the object in place", [](State& s) -> Viol {
      ++s.s3attrs;
      ++s.ht;
      ++s.attrv;
      if (conf.remove) {
	++s.idtag;			// s3_setattrs:  a new ID tag
      }
      return std::nullopt;
    }, false);
  }
}

/* its gateway is yet to find out that what it had for the client is gone,
 * and to tell it or drop it */
bool to_be_told(const State& s, u8 ci)
{
  const auto& g = s.procs[s.clients[ci].gw];
  const auto o = s.opens.find(g.ident);
  return ((g.ended | g.revoked) & bit(ci)) ||
    (o != s.opens.end() &&
     ((o->second.moved & ~g.seen) | o->second.past) & bit(ci));
}

Viol check_state(const State& s)
{
  /* a lock a client believes it has, not having asked to unlock it, at the
   * gateway that serves it:  there,
   * or gone with an identity declared dead, or being reclaimed */
  for (u8 ci = 0; ci < s.clients.size(); ++ci) {
    const auto& c = s.clients[ci];
    if (!c.holds || reclaims(c) || c.unlocking || s.row_c == ci ||
	c.st == LOST || c.st == AWAY) {
      continue;
    }
    const auto& g = s.procs[c.gw];
    /* fenced for it while presumed dead:  its gateway is about to find
     * out, to drop the open or to tell it */
    const auto o = s.opens.find(g.ident);
    if (((g.ended | g.revoked) & bit(ci)) ||
	(o != s.opens.end() &&
	 ((o->second.moved & ~g.seen) | o->second.past) & bit(ci))) {
      continue;
    }
    if (s.row_c != 0xff && listed(s, g.ident)) {
      return fmt::format("c{} has the lock, and c{}, at gw{} in contact, goes "
			 "by it still", s.row_c + 1, ci + 1, c.gw + 1);
    }
    /* its gateway fenced for it, and yet to drop its open, or to answer
     * its next call that it has none */
    if ((o != s.opens.end() && (o->second.moved & bit(ci))) ||
	!(g.told & bit(ci)) || (g.ended & bit(ci))) {
      continue;
    }
    if (!declared(s, g.ident) && g.up) {
      return fmt::format("c{}'s lock at gw{} is gone, its gateway not "
			 "declared dead", ci + 1, c.gw + 1);
    }
  }
  /* a deny, and another client's open, both gone by */
  if (conf.deny && !s.clients.empty()) {
    auto goes_by = [&](u8 ci) {
      const auto& c = s.clients[ci];
      return c.opened && c.sess == c.gw && !c.unlocking && c.st != LOST &&
	(ci != 0 || (!c.returned && !c.returning)) &&
	c.st != AWAY && !to_be_told(s, ci) &&
	listed(s, s.procs[c.gw].ident);
    };
    for (u8 cj = 1; goes_by(0) && cj < s.clients.size(); ++cj) {
      if (goes_by(cj)) {
	return fmt::format("c1's deny and c{}'s open both held", cj + 1);
      }
    }
  }
  return std::nullopt;
}

Viol check_end(const State& s)
{
  if (std::none_of(s.procs.begin(), s.procs.end(),
		   [](const Proc& g) { return g.up; })) {
    return std::nullopt;		// nobody to recover
  }
  if (s.row_c != 0xff) {
    return fmt::format("a lock left at the end:  c{}'s, of id{}", s.row_c + 1,
		       s.row);
  }
  if (!s.held.empty()) {
    return fmt::format("access left held at the end:  id{}'s",
		       s.held.begin()->first);
  }
  if (!s.opens.empty()) {
    return fmt::format("an open left at the end:  id{}'s",
		       s.opens.begin()->first);
  }
  if (s.shadow) {
    return std::string("a shadow left unpublished at the end");
  }
  if (s.hold) {
    return fmt::format("a rename hold left at the end:  id{}'s", s.hold);
  }
  /* a dead identity's that leads to nothing is waste, dropped in time */
  for (auto i : s.hints) {
    if (s.keys.contains(i)) {
      return fmt::format("a listing left at the end:  id{}'s", i);
    }
  }
  if (s.pub < s.committed) {
    return fmt::format("w{} committed, w{} published at the end", s.committed,
		       s.pub);
  }
  return std::nullopt;
}

State initial(const std::string& roles)
{
  State s;
  for (u8 i = 0; i < roles.size(); ++i) {
    Proc g;
    g.ident = s.next_ident++;
    s.keys[g.ident] = Key{};
    s.procs.push_back(g);
    for (int c = 0; c < roles[i] - '0'; ++c) {
      Client x;
      x.gw = i;
      x.left = conf.writes;
      s.clients.push_back(x);
    }
  }
  return s;
}

} // namespace multigw
