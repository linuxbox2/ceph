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
 * Scope:  RADOS, unversioned and versioned (stage 3, 2026-12-06:  the
 * versions at the key, a delete marker, a version removed, S3
 * `?versionId=` changes, the versioned publish's rule).  The nsfs events
 * are added to Event as that stage is built. */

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
  /* versioned (§3.9):  the change's second call, which reaches the
   * sessions, made apart (SessionsChange);  this event is then its
   * instance call alone */
  bool apart = false;
  bool operator==(const RgwFileChange&) const = default;
};

/* --- versioned (stage 3) ---
 *
 * A versioned key holds its versions in OLH epoch order, the newest
 * current (an S3 GET's), a delete marker among them;  "the head" below is
 * the current version's attributes, none while a marker is current.  An
 * S3 PUT or copy links a new version, an S3 DELETE a marker, a publish its
 * new version, each at the next epoch unless the event names one:  a
 * publish that lost its epoch to a later link (§4.2) names its own, and
 * links below the current version.  The link races of §4.2 are otherwise
 * the gateway's, decided before the oracle sees the Publish */
using VersionId = std::string;

/* the bucket's versioning enabled:  an object at the key becomes the null
 * version */
struct Versioning {};

/* §4.7 rule 6:  a write open before its first write follows the view, at
 * the GETATTR or READ by which its gateway learns of a change:  its
 * session, not yet built, moves to the current content (versioned, the
 * version the OLH names);  built, it stays */
struct Rejoin { SessionId session; };

/* §3.9:  a versioned change's OLH call, after its instance call on
 * `written`:  into each live session whose content that version's lineage
 * replaces, or whose `replaced` is set, which it sets.  The client is
 * answered after both;  a change whose OLH call fails never reaches the
 * sessions, and its resend is a change of its own */
struct SessionsChange { RgwFileChange change;  VersionId written; };

/* DELETE ?versionId=:  a version or a delete marker removed;  the newest
 * remaining is current.  A removed version's attributes stay readable as
 * they were (its §2.5 sibling) to a session whose parent it was, which it
 * makes replaced (sticky, §3.5 "set by a removal") */
struct RemoveVersion { VersionId version; };

/* an S3 PUT, multipart completion or append:  new content;  versioned,
 * at `epoch` if named */
struct S3Put {
  std::string owner;  Attrs request;  Time now = 0;
  std::optional<uint64_t> epoch;
};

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

/* S3 tagging, ACL, Swift POST:  in place on the current object;  tagging
 * and ACL with `?versionId=`, on that version */
struct S3Tagging { std::string tags;  std::optional<VersionId> version; };
struct S3PutAcl { Acl acl;  std::optional<VersionId> version; };
struct SwiftPost {
  std::map<std::string, std::string> user_meta;	// replaces the set
  std::map<std::string, std::string> sys_meta;
  std::optional<Time> delete_at;
};

/* an S3 DELETE:  the object removed (unversioned);  versioned, a delete
 * marker, at `epoch` if named */
struct S3Delete { Time now = 0;  std::optional<uint64_t> epoch; };

/* the head removed with nothing published:  an abandoned creation's
 * (§3.8, Z24), or a tracking-only head's last state gone;  its attributes
 * go with it, as an S3 DELETE's do */
struct Removed {};

/* a system rewriter:  lifecycle transition, rewrite, multisite refetch,
 * cloud restore;  the content and lineage kept, the attributes kept, a
 * temporary restore setting `delete_at` */
struct Rewrite { std::optional<Time> temporary_delete_at; };

/* a write session's publish, by `publisher` (the publishing identity);
 * versioned, linked at `epoch` if named */
struct Publish {
  SessionId session;  std::string publisher;  Time now = 0;
  std::optional<uint64_t> epoch;
  /* versioned:  whether the link made it current, as the OLH decided (its
   * epoch against the OLH's, which every OLH change moves);  unnamed, by
   * the versions' epochs */
  std::optional<bool> current;
};

/* versioned, §4.2 step 3a:  a publish's attributes computed, from the
 * version it displaces, before its link;  a retarget computes them again.
 * Its Publish links what was computed when it goes current over that
 * version, or non-current (a link that lost its epoch, what it was
 * published with);  going current over another, it computes again
 * against that one (the retarget, §4.2);  with none, at the link */
struct PublishAttrs {
  SessionId session;  std::string publisher;  Time now = 0;
  /* the version it displaces, which the gateway tagged and reads:  named,
   * that one ("" none:  a delete marker current, or removed since);  else
   * the current version */
  bool named = false;
  VersionId displaced;
};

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
			   Publish, Discard, Removed, Build, Abandon,
			   Versioning, RemoveVersion, PublishAttrs,
			   SessionsChange, Rejoin>;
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
  /* versioned (§3.5):  the version its content came from -- the one its
   * first writer joined (a build clones it, §4.1;  a rejoin is a new
   * join, §4.7 rule 6) -- none for a creation;  `replaced` the sticky flag alone (a removal of the parent,
   * a change finding the content replaced;  never another session's
   * publish, a supersede to this one, DECISIONS 2026-12-06), the
   * publish's test adding the current version's lineage;  `changes`, every rgw_file change since the
   * content was replaced and every one with no version to write it to
   * (`no_target`), in order.  `view` unused */
  struct Change {
    RgwFileChange change;
    bool no_target = false;
    bool operator==(const Change&) const = default;
  };
  std::optional<VersionId> parent;
  uint64_t parent_lineage = 0;
  std::vector<Change> changes;
  /* versioned:  what step 3a computed, and whether it counted replaced;
   * the version it was computed against ("" none), its publisher and
   * time:  a link that makes it current over another computes again
   * (the link's expectation, §4.2) */
  std::optional<Attrs> publishing;
  bool publishing_replaced = false;
  VersionId publishing_base;
  std::string publishing_by;
  Time publishing_now = 0;
  bool operator==(const Session&) const = default;
};

/* one version at a versioned key */
struct Version {
  VersionId id;
  bool marker = false;
  Attrs attrs;
  uint64_t lineage = 0;
  std::optional<Time> own;		// its head's own time
  uint64_t epoch = 0;			// its OLH epoch
  bool operator==(const Version&) const = default;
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
  /* versioned:  the versions, oldest first;  `head`, `exists`, `lineage`
   * and `own` mirror the current one (none while a marker is current);
   * the removed ones, as they were */
  bool versioned = false;
  std::vector<Version> versions;
  std::map<VersionId, Version> removed;
  uint64_t next_version = 1;
  uint64_t next_epoch = 1;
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
