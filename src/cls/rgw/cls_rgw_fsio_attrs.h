// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO on RADOS's attribute core:  the head's decoded attributes, the
 * write sessions' replaced-content records, and the transitions that
 * change them (design §3.5, §3.9, §4.6), as pure functions, as the head
 * protocol is in cls_rgw_fsio.h.  RADOS, unversioned.
 *
 * The attributes are decoded fields, one per class of §3.5's tables;
 * the CLS op layer decodes them from the head's xattrs and encodes them
 * back, and passes every other attribute through.  The model checker
 * compares what these functions publish with the attribute oracle
 * (src/test/fsio/fsio_attr_oracle.h), which states the same tables from
 * the history alone. */

#pragma once

#include <map>
#include <set>
#include <optional>
#include <string>

#include "common/ceph_time.h"
#include "include/buffer.h"
#include "include/encoding.h"
#include "cls_rgw_fsio_id.h"

/* an NFS identity:  on RADOS the S3 Files POSIX metadata (§4.6 Fields),
 * each key on its own:  an absent one is the export's default, which the
 * class cannot know;  mode the permission bits, setid and sticky included */
struct cls_rgw_fsio_identity {
  static constexpr uint8_t UID = 1, GID = 2, MODE = 4;
  uint8_t present = 0;		// which members are set
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint32_t mode = 0;

  cls_rgw_fsio_identity() = default;
  cls_rgw_fsio_identity(uint32_t u, uint32_t g, uint32_t m)
    : present(UID | GID | MODE), uid(u), gid(g), mode(m) {}
  bool has(uint8_t f) const { return present & f; }
  bool empty() const { return !present; }
  void set_uid(uint32_t v) { uid = v; present |= UID; }
  void set_gid(uint32_t v) { gid = v; present |= GID; }
  void set_mode(uint32_t v) { mode = v; present |= MODE; }
  bool operator==(const cls_rgw_fsio_identity&) const = default;

  /* the presence mask, then the members present */
  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(present, bl);
    if (has(UID)) encode(uid, bl);
    if (has(GID)) encode(gid, bl);
    if (has(MODE)) encode(mode, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(present, bl);
    uid = gid = mode = 0;
    if (has(UID)) decode(uid, bl);
    if (has(GID)) decode(gid, bl);
    if (has(MODE)) decode(mode, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_identity)

/* an ACL as the publish's rules read it:  its owner and its grants,
 * grantee to permission;  the op layer converts RGW's policy */
struct cls_rgw_fsio_acl {
  std::string owner;
  std::map<std::string, std::string> grants;
  bool operator==(const cls_rgw_fsio_acl&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(owner, bl);
    encode(grants, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(owner, bl);
    decode(grants, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_acl)

/* the ACL an S3 PUT by `owner` without ACL headers gets */
cls_rgw_fsio_acl fsio_put_default_acl(const std::string& owner);

/* an object's attributes, by §3.5's classes */
struct cls_rgw_fsio_attrs {
  cls_rgw_fsio_identity identity;
  std::optional<ceph::real_time> mtime;
  std::optional<ceph::real_time> mtime_set;
  bool mtime_server = false;
  std::optional<ceph::real_time> wtime;
  std::optional<ceph::real_time> publish_time;
  std::optional<ceph::real_time> ctime;
  std::optional<ceph::real_time> atime;
  std::map<std::string, std::string> user_meta;
  std::map<std::string, std::string> sys_meta;
  cls_rgw_fsio_acl acl;
  ceph::buffer::list tags;
  std::optional<ceph::real_time> delete_at;
  bool delete_at_temporary = false;	// a temporary restore's

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(identity, bl);
    encode(mtime, bl);
    encode(mtime_set, bl);
    encode(mtime_server, bl);
    encode(wtime, bl);
    encode(publish_time, bl);
    encode(ctime, bl);
    encode(atime, bl);
    encode(user_meta, bl);
    encode(sys_meta, bl);
    encode(acl, bl);
    encode(tags, bl);
    encode(delete_at, bl);
    encode(delete_at_temporary, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(identity, bl);
    decode(mtime, bl);
    decode(mtime_set, bl);
    decode(mtime_server, bl);
    decode(wtime, bl);
    decode(publish_time, bl);
    decode(ctime, bl);
    decode(atime, bl);
    decode(user_meta, bl);
    decode(sys_meta, bl);
    decode(acl, bl);
    decode(tags, bl);
    decode(delete_at, bl);
    decode(delete_at_temporary, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_attrs)

/* an rgw_file attribute change, and the per-attribute last values a
 * session's `changes` keeps:  an absent optional leaves an attribute
 * alone;  a user_meta value of nullopt removes the name.  In `changes`,
 * `clear_setid` is a chown's clear with no mode set since, to apply to
 * the parent's mode at the publish */
struct cls_rgw_fsio_change {
  std::optional<uint32_t> uid, gid, mode;
  std::optional<ceph::real_time> mtime;	// an explicit set, with mtime_set
  std::optional<ceph::real_time> mtime_set;
  bool mtime_server = false;
  std::optional<ceph::real_time> atime;
  std::map<std::string, std::optional<std::string>> user_meta;
  bool clear_setid = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(uid, bl);
    encode(gid, bl);
    encode(mode, bl);
    encode(mtime, bl);
    encode(mtime_set, bl);
    encode(mtime_server, bl);
    encode(atime, bl);
    encode(user_meta, bl);
    encode(clear_setid, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(uid, bl);
    decode(gid, bl);
    decode(mode, bl);
    decode(mtime, bl);
    decode(mtime_set, bl);
    decode(mtime_server, bl);
    decode(atime, bl);
    decode(user_meta, bl);
    decode(clear_setid, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_change)

/* stage 3 (§3.9, A.1):  the order key of one attribute's entry in a
 * versioned session's `changes`:  the instance op it came from and that
 * op's resulting mtime, which order entries made on one instance;  the
 * record's sequence when it was written, which orders entries made on
 * different instances (a version made current again carries older
 * mtimes) and `no_target` ones (§3.9 step 5a), which have no instance */
struct cls_rgw_fsio_change_key {
  std::string instance;
  ceph::real_time instance_mtime;
  uint64_t seq = 0;
  bool no_target = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(instance, bl);
    encode(instance_mtime, bl);
    encode(seq, bl);
    encode(no_target, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(instance, bl);
    decode(instance_mtime, bl);
    decode(seq, bl);
    decode(no_target, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_change_key)

/* §2.2:  the replaced-content record of the sessions with one parent
 * lineage tag (`user.rgw.fsio.ra`).  Versioned (stage 3), each attribute
 * an OLH op wrote has its key, by attribute name (`uid`, `gid`, `mode`,
 * `setid_clear`, `mtime`, `atime`, `meta:<name>`), and `seq` is the
 * record's sequence;  an unversioned record has neither */
struct cls_rgw_fsio_replaced_attrs {
  std::optional<cls_rgw_fsio_attrs> parent_attrs;
  cls_rgw_fsio_change changes;
  bool replaced = false;		// sticky
  std::map<std::string, cls_rgw_fsio_change_key> keys;
  uint64_t seq = 0;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(parent_attrs, bl);
    encode(changes, bl);
    encode(replaced, bl);
    encode(keys, bl);
    encode(seq, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(parent_attrs, bl);
    decode(changes, bl);
    decode(replaced, bl);
    decode(keys, bl);
    decode(seq, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_replaced_attrs)

/* a write session's attribute flags:  its parent lineage tag (none when
 * it joined a head that carries none), `data_written`, `unpriv_written`
 * and its last data write's time;  kept in the shadow's chunk-set entry,
 * from which the op layer builds them (attr_view()) */
struct cls_rgw_fsio_session_attrs {
  std::optional<std::string> parent_lineage_tag;
  bool data_written = false;
  bool unpriv_written = false;
  std::optional<ceph::real_time> last_write;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(parent_lineage_tag, bl);
    encode(data_written, bl);
    encode(unpriv_written, bl);
    encode(last_write, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(parent_lineage_tag, bl);
    decode(data_written, bl);
    decode(unpriv_written, bl);
    decode(last_write, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_session_attrs)

/* §3.5:  whether a write session's content counts as replaced:  its parent
 * lineage tag is not the head's (no tag is the same content as nothing),
 * or its replaced-content record says so (sticky) */
inline bool fsio_content_replaced(
  const std::optional<std::string>& head_lineage_tag,
  const std::map<std::string, cls_rgw_fsio_replaced_attrs>& replaced,
  const std::optional<std::string>& parent_lineage_tag)
{
  if (!parent_lineage_tag || !head_lineage_tag ||
      *parent_lineage_tag != *head_lineage_tag) {
    return true;
  }
  const auto r = replaced.find(*parent_lineage_tag);
  return r != replaced.end() && r->second.replaced;
}

/* §3.5, C1, A.1:  the S3 tags an unversioned publish keeps:  the head's
 * when the session's content is unreplaced, else the parent object's as of
 * the replacement (`parent_attrs`;  after a DELETE the deleted object's),
 * none without one;  S3 tags never enter `changes`.  The core, the
 * attribute core and the gateway's replication status all call it */
inline ceph::buffer::list fsio_publish_tags(
  const std::optional<std::string>& head_lineage_tag,
  const ceph::buffer::list& head_tags,
  const std::map<std::string, cls_rgw_fsio_replaced_attrs>& replaced,
  const std::optional<std::string>& parent_lineage_tag)
{
  if (!fsio_content_replaced(head_lineage_tag, replaced, parent_lineage_tag)) {
    return head_tags;
  }
  if (parent_lineage_tag) {
    if (auto r = replaced.find(*parent_lineage_tag);
	r != replaced.end() && r->second.parent_attrs) {
      return r->second.parent_attrs->tags;
    }
  }
  return {};
}

namespace cls_rgw_fsio {

/* the attribute state at one head.  `head`, `object` and `lineage_tag`
 * are the head's as the op layer reads them;  a write that lands without
 * these functions (an S3 PUT, a copy, a Swift POST, tagging) changes
 * them directly, after attrs_replace when it replaces the content.
 * `lineage_tag` is L_h:  none on a tracking-only head, except a created
 * one, which has the tag its creating join gave it (§3.1 step 0);  no
 * tag is ever a session's parent, so content under none is replaced */
struct attr_state {
  cls_rgw_fsio_attrs head;		// the head's current attributes
  bool object = false;			// the head is an S3 object
  std::optional<std::string> lineage_tag;	// its content's
  /* by parent lineage tag */
  std::map<std::string, cls_rgw_fsio_replaced_attrs> replaced;
  std::map<cls_rgw_fsio_id, cls_rgw_fsio_session_attrs> sessions;
  /* the lineages writers not yet constructed are bound to (the published
   * entry's, a retired one's):  their records are needed too, so a
   * supersede before their first data write keeps the joined content's
   * attributes (derived from the bindings, op layer draft question 3) */
  std::set<std::string> bound;
};

/* a session's first data write (fsio_construct's, a zero-mtime call):
 * `data_written`, and an unprivileged one's `unpriv_written` */
void attrs_first_write(attr_state& s, const cls_rgw_fsio_id& cs,
		       bool privileged, ceph::real_time now);

/* §4.6, A.8:  the conditional setid clear, an fsio_setattrs of its own
 * against the stored mode:  the session's `unpriv_written`, and S_ISUID,
 * S_ISGID if S_IXGRP, cleared;  whether the mode changed */
bool attrs_clear_setid(attr_state& s, const cls_rgw_fsio_id& cs);

/* a data write of the session as the oracle states it:  the first write's
 * flags and, unprivileged, the conditional clear */
void attrs_data_write(attr_state& s, const cls_rgw_fsio_id& cs,
		      bool privileged, ceph::real_time now);

/* an rgw_file attribute change (§3.9 with rgw_file set):  to the head at
 * once, the chown clear on the mode it leaves (creations exempt), ctime
 * advanced;  a mode it leaves with a setid bit clears every session's
 * `unpriv_written`;  added to the `changes` of every replaced-content
 * record whose key is not the head's lineage tag or whose `replaced` is
 * set, which the tag test sets */
void attrs_setattrs(attr_state& s, const cls_rgw_fsio_change& c,
		    bool creation, ceph::real_time now);

/* before a write that replaces the head's content or removes it
 * (§3.6):  the record of the sessions whose parent is the head's
 * content (L_h) gets its attributes as `parent_attrs`, refreshed at each
 * such write while the content is still the parent's;  a removal sets
 * `replaced` and leaves no lineage tag, a supersede never sets it (it
 * cannot tell whether the incoming write keeps the lineage tag) */
void attrs_replace(attr_state& s, bool removal);

/* the attributes a session's publish produces (§3.5's "At the publish"
 * table), and whether its content counted as replaced;  the head then
 * holds them under `new_lineage_tag`, and the session and any record no
 * other session needs are gone */
struct attrs_published {
  cls_rgw_fsio_attrs attrs;
  bool replaced = false;
};

/* Z3:  a live session's attributes, what its publish would keep now:
 * the head's on unreplaced content, else the parent object's
 * (`parent_attrs`) with `changes` applied;  the publish's S3 tags and
 * setid mask.  Not what only the publish sets:  the ACL it rewrites, its
 * times */
attrs_published attrs_live(const attr_state& s, const cls_rgw_fsio_id& cs);
attrs_published attrs_publish(attr_state& s, const cls_rgw_fsio_id& cs,
			      const std::string& publisher,
			      ceph::real_time now,
			      const std::string& new_lineage_tag);

/* a fenced finalize (§3.7):  `to` continues the session of `from`, its
 * flags and its parent lineage tag;  again, nothing */
void attrs_finalize(attr_state& s, const cls_rgw_fsio_id& from,
		    const cls_rgw_fsio_id& to);

/* a session ended with nothing published */
void attrs_discard(attr_state& s, const cls_rgw_fsio_id& cs);

/* stage 3 (§3.9, A.1):  an rgw_file change into a versioned session's
 * record by the OLH head's op, per attribute by its order key:  written if
 * the attribute has no entry, or its entry came from another instance (the
 * op's is current, the op layer checked) or a `no_target` op, or from
 * the same instance at an older mtime.  A chown's setid clear is an
 * attribute of its own (`setid_clear`), relative, kept beside the raw
 * mode (DECISIONS 2026-12-06) */
void attrs_olh_change(cls_rgw_fsio_replaced_attrs& ra,
		      const cls_rgw_fsio_change& c, bool creation,
		      const std::string& instance,
		      ceph::real_time instance_mtime, bool no_target);

/* a record's `changes` as every reader applies them:  versioned, the
 * setid clear applied to the raw mode when it is later than the mode,
 * dropped when it is not, kept for the parent's mode when no mode was
 * set;  unversioned (no keys), as stored, merge() having folded it in */
cls_rgw_fsio_change effective_changes(const cls_rgw_fsio_replaced_attrs& ra);

/* stage 3 (§4.2 step 3a):  what an unreplaced publish applies to the
 * displaced version's attributes:  the effective changes kept with no
 * target, while no version was current */
cls_rgw_fsio_change no_target_changes(const cls_rgw_fsio_replaced_attrs& ra);

/* stage 3 (§4.2 step 3a):  before a versioned session's live view or
 * publish, an unreplaced session's no-target changes applied to the
 * displaced version's attributes (`head`);  unversioned, every change is
 * on the head already, and this is never called */
void attrs_versioned_no_target(attr_state& s, const cls_rgw_fsio_id& cs);

/* §2.2:  every replaced-content record no live session or bound writer
 * needs any more removed (a publish, a discard, an abandon, a finalize's
 * end, a writer's leave) */
void attrs_prune(attr_state& s);

} // namespace cls_rgw_fsio
