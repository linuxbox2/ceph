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
#include <optional>
#include <string>

#include "common/ceph_time.h"
#include "include/buffer.h"
#include "include/encoding.h"
#include "cls_rgw_fsio_id.h"

/* an NFS identity:  on RADOS the S3 Files POSIX metadata (§4.6 Fields);
 * mode the permission bits, setid and sticky included */
struct cls_rgw_fsio_identity {
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint32_t mode = 0;
  bool operator==(const cls_rgw_fsio_identity&) const = default;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(uid, bl);
    encode(gid, bl);
    encode(mode, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(uid, bl);
    decode(gid, bl);
    decode(mode, bl);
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
  std::optional<cls_rgw_fsio_identity> identity;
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

/* §2.2:  the replaced-content record of the sessions with one parent
 * lineage tag (`user.rgw.fsio.ra`) */
struct cls_rgw_fsio_replaced_attrs {
  std::optional<cls_rgw_fsio_attrs> parent_attrs;
  cls_rgw_fsio_change changes;
  bool replaced = false;		// sticky

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(parent_attrs, bl);
    encode(changes, bl);
    encode(replaced, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(parent_attrs, bl);
    decode(changes, bl);
    decode(replaced, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_replaced_attrs)

/* a write session's attribute flags:  its parent lineage tag (none when
 * it joined a head that carries none), `data_written`, `unpriv_written`
 * and its last data write's time.  The
 * design keeps them in the chunk-set entry;  they are kept apart here
 * until the op layer joins the two */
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
};

/* §3.1 step 0:  the creating join gives the created head its lineage
 * tag */
void attrs_create(attr_state& s, const std::string& lineage_tag);

/* a write session begins:  its parent lineage tag the head's.  At the
 * join, so a supersede before the first data write keeps the joined
 * content's attributes for a deferred construct (attrs_replace) */
void attrs_join(attr_state& s, const cls_rgw_fsio_id& cs);

/* what a construct builds its shadow from (§4.1) */
enum class attrs_built {
  deferred,	// a retired entry's leaf clone:  the joined content
  head,		// the head:  the current generation
  head_rekey,	// the head, after a tail-keeping supersede (round 28 RGW 6)
};

/* §4.1:  fsio_construct moves the session of the chunk set the writer is
 * bound to, `from`, to its shadow `to`, and sets the parent lineage tag
 * from what the shadow is built from:  a deferred shadow keeps the
 * joined content's;  one built from the head takes the head's, a
 * tail-keeping supersede's replaced-content record re-keyed to it.  With
 * no session at `from` (a binding moved since its join) one begins;  a
 * session already at `to` is joined */
void attrs_construct(attr_state& s, const cls_rgw_fsio_id& from,
		     const cls_rgw_fsio_id& to, attrs_built built);

/* a data write of the session:  `data_written`;  unprivileged,
 * `unpriv_written` and the conditional setid clear of the head's mode
 * (§4.6) */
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

} // namespace cls_rgw_fsio
