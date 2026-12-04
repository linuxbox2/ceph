// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The attribute oracle:  FSIO on RADOS's attribute tables (design §3.5,
 * "At the publish", "What the other writers do", "By backend") as a fold
 * over what happens at one object key.
 *
 * It is the design's rule, stated apart from the code that implements
 * it.  The CLS core compacts what it keeps:  replaced-content records
 * keyed by lineage tag and shared by the sessions with that parent,
 * changes merged into per-attribute last values, parent_attrs refreshed
 * at each supersede.  The oracle keeps none of that:  per open session,
 * its own view of the replaced content, the head's attributes copied at
 * the replacement with each later rgw_file change applied in order.  The
 * model checkers compare the two:  the CLS checker (fsio_model.cc), which
 * holds a State as ghost state in its World, and the live open2 checker.
 * It is the only code they share.
 *
 * So it depends on nothing either checker lacks:  no RGW types (the CLS
 * checker links no RGW library), no CLS types (it must not mirror the
 * core's records), no RADOS-only headers.  Its values are its own;  each
 * checker converts its state into them.
 *
 * Scope:  RADOS, unversioned.  The versioned and nsfs events are added
 * to Event as those stages are built. */

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace fsio::oracle {

/* a time as the checker's clock assigns it, in ns;  the oracle only
 * orders and copies times, so any strictly increasing clock serves */
using Time = int64_t;

/* an NFS identity:  RADOS stores it as the S3 Files POSIX metadata
 * (design §4.6 Fields);  mode is the permission bits, S_ISUID, S_ISGID
 * and S_ISVTX included, the file type not modelled */
struct Identity {
  /* each key on its own:  absent is the export's default (§4.6 Fields) */
  static constexpr uint8_t UID = 1, GID = 2, MODE = 4;
  uint8_t present = 0;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint32_t mode = 0;

  Identity() = default;
  Identity(uint32_t u, uint32_t g, uint32_t m)
    : present(UID | GID | MODE), uid(u), gid(g), mode(m) {}
  bool has(uint8_t f) const { return present & f; }
  bool empty() const { return !present; }
  void set_uid(uint32_t v) { uid = v; present |= UID; }
  void set_gid(uint32_t v) { gid = v; present |= GID; }
  void set_mode(uint32_t v) { mode = v; present |= MODE; }
  bool operator==(const Identity&) const = default;
};

/* an ACL reduced to what the tables distinguish:  its owner and its
 * grants, grantee to permission */
struct Acl {
  std::string owner;
  std::map<std::string, std::string> grants;
  bool operator==(const Acl&) const = default;
};

/* the ACL an S3 PUT by `owner` without ACL headers gets */
Acl put_default_acl(const std::string& owner);

/* one object's attributes, by the tables' classes */
struct Attrs {
  Identity identity;
  /* the unix time fields */
  std::optional<Time> mtime;
  std::optional<Time> mtime_set;
  bool mtime_server = false;		// the last explicit set was server-time
  std::optional<Time> wtime;
  std::optional<Time> publish_time;
  std::optional<Time> ctime;
  std::optional<Time> atime;
  /* x-amz-meta-*, the NFS xattrs among them, the identity's keys
   * excepted */
  std::map<std::string, std::string> user_meta;
  /* Content-Type and the generic headers */
  std::map<std::string, std::string> sys_meta;
  Acl acl;
  std::string tags;			// a token:  the tag set as a whole
  std::optional<Time> delete_at;
  bool delete_at_temporary = false;	// set by a temporary restore
  bool operator==(const Attrs&) const = default;
};

using SessionId = uint32_t;
using HandleId = uint32_t;

/* --- what happened at the object key, in order --- */

/* a gateway's handle joins a write session, or reads */
struct Join { SessionId session;  HandleId handle;  bool writer; };

/* a data write in a session:  `privileged` as FSAL_RGW reports it */
struct DataWrite {
  SessionId session;  HandleId handle;  bool privileged;  Time now = 0;
  /* the head's own time, when stated:  the first change's wtime (§4.6,
   * A.4), here for an unprivileged write's clear when it clears a bit */
  std::optional<Time> head_time;
  /* its time reached the head:  the report of a writer a fenced finalize
   * removed is refused, and the session's last write stays as it was --
   * the hint may lag the last acknowledged write (§3.7 step 3, C7) */
  bool reported = true;
};

/* an rgw_file attribute change, through any gateway:  the fields it sets
 * (an absent optional leaves a field alone;  a user_meta value of
 * nullopt removes the name) */
struct RgwFileChange {
  bool privileged = false;
  bool creation = false;		// a create's attributes (§4.6)
  std::optional<uint32_t> uid, gid, mode;
  std::optional<Time> mtime_set;	// with `server_time`
  bool server_time = false;
  std::optional<Time> atime;
  std::map<std::string, std::optional<std::string>> user_meta;
  Time now = 0;
  /* the head's own time, when stated:  the first change on a head with
   * neither wtime nor mtime_set writes it as wtime (§4.6, A.4) */
  std::optional<Time> head_time;
};

/* an S3 PUT, multipart completion or append:  new content */
struct S3Put { std::string owner;  Attrs request;  Time now = 0; };

/* a copy onto this key from another key (new content), or a self-copy
 * (the content kept);  `replace` for the REPLACE directive, whose
 * request names `request`'s identity only if `names_identity` */
struct S3Copy {
  bool self = false;
  bool replace = false;
  bool names_identity = false;
  std::string owner;
  Attrs source;				// the copy source's, for another key
  Attrs request;
  Time now = 0;
};

/* S3 tagging, ACL, Swift POST:  in place on the current object */
struct S3Tagging { std::string tags; };
struct S3PutAcl { Acl acl; };
struct SwiftPost {
  std::map<std::string, std::string> user_meta;	// replaces the set
  std::map<std::string, std::string> sys_meta;
  std::optional<Time> delete_at;
};

/* an S3 DELETE:  the object removed (unversioned) */
struct S3Delete { Time now = 0; };

/* the head removed with nothing published:  an abandoned creation's
 * (§3.8, Z24), or a tracking-only head's last state gone;  its attributes
 * go with it, as an S3 DELETE's do */
struct Removed {};

/* a system rewriter:  lifecycle transition, rewrite, multisite refetch,
 * cloud restore;  the content and lineage kept, the attributes kept, a
 * temporary restore setting `delete_at` */
struct Rewrite { std::optional<Time> temporary_delete_at; };

/* a write session's publish, by `publisher` (the publishing identity) */
struct Publish { SessionId session;  std::string publisher;  Time now = 0; };

/* a write session ended with nothing published */
struct Discard { SessionId session; };

/* a session's shadow built:  the construct at its first data write (a
 * DataWrite implies it), or a creation's join */
struct Build { SessionId session; };

/* a session's shadow abandoned before any data write (§3.8):  its
 * writers never wrote, so it is no longer built;  with `to_current`,
 * its writers sent to the current content (the core's bind_published),
 * it moves to that content while an object exists, as at a build (D4) */
struct Abandon { SessionId session;  bool to_current = false; };

using Event = std::variant<Join, DataWrite, RgwFileChange, S3Put, S3Copy,
			   S3Tagging, S3PutAcl, SwiftPost, S3Delete, Rewrite,
			   Publish, Discard, Removed, Build, Abandon>;
using Log = std::vector<Event>;

/* --- the fold --- */

/* an open write session as the oracle follows it:  replaced once some
 * event gave the key content of another lineage, sticky;  then `view`,
 * the head's attributes just before that event with every rgw_file
 * change since applied in order.  Until its shadow is built (`built`:  the
 * construct at its first data write, or a creation's join) a session moves
 * to the current content at its build when there is an object then, and
 * is no longer replaced (D1, D4, 2026-12-03);  with none (removed) it
 * builds from what it holds, replaced.  An abandoned shadow's session is
 * no longer built, and moves to the current content then if its writers
 * are sent there while there is an object (Abandon, 2026-12-04) */
struct Session {
  bool replaced = false;
  Attrs view;
  bool unpriv_written = false;
  bool built = false;
  std::optional<Time> last_write;	// its last data write's
  bool operator==(const Session&) const = default;
};

/* the key:  the head's attributes (an S3 object's, a created head's, or
 * a tracking-only head's), whether an S3 object exists, its content's
 * lineage (a number that changes whenever the content does), the open
 * write sessions, and the head's own time */
struct State {
  bool exists = false;
  Attrs head;
  /* the head's own time, its RADOS mtime:  what S3 shows as
   * Last-Modified, and NFS in the third last-write state (§4.6 Times).
   * An S3 write, a copy and a publish set it;  an rgw_file change through
   * the head (fsio_setattrs) moves it by 1 ns, so it stays (§2.2), or sets
   * it on a head with none;  the data path and a creating join do not, so
   * a created head has none until its first such write */
  std::optional<Time> own;
  uint64_t lineage = 0;
  uint64_t next_lineage = 1;
  std::map<SessionId, Session> sessions;
  bool operator==(const State&) const = default;
};

/* what a publish produces, and whether the content counted as replaced */
struct Published { Attrs attrs;  bool replaced = false; };

/* one event applied;  a Publish's result through `published` */
void apply(State& s, const Event& e, Published* published = nullptr);

/* Z3 (2026-12-04):  an open session's attributes, what its publish would
 * keep now:  the head's on unreplaced content, else the session's view;
 * the setuid mask whenever unpriv_written.  Not what only the publish
 * sets:  the ACL it rewrites, its times */
Attrs live(const State& s, SessionId session);

/* the times GETATTR shows from the head (§4.6 Times, §4.7 rule 15), with
 * no live session's report over them:  the last-write states (present,
 * `wtime`;  a new file never written, `mtime_set` alone;  never touched by
 * NFS, neither, the head's own time);  `mtime` when its set is at or after
 * the last write, a tie to the explicit time, at least the publish time
 * when that set was server time;  else max(the last write, the publish
 * time);  ctime and atime their fields, else the head's own time.  None:
 * the head has no time to show (a created head's RADOS mtime, 0) */
struct Shown {
  std::optional<Time> mtime, ctime, atime;
  bool operator==(const Shown&) const = default;
};
Shown shown(const State& s);

/* --- over a history --- */

/* the publish at log[at], which must be a Publish */
Published publish(const Log& log, size_t at);

/* the S3 object at the key after log[0..upto):  its attributes, or none
 * when there is none (never created, or deleted) */
std::optional<Attrs> object(const Log& log, size_t upto);

} // namespace fsio::oracle
