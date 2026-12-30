// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The fsio_* methods on a real object (FSIO_RADOS_DESIGN.md §2.2, §2.5,
 * §2.7, §8):  each reads the object's FSIO records once, runs the pure
 * transition in cls_rgw_fsio.cc, writes the records that changed and
 * removes those that went, applies the effects, and encodes its reply.
 * A method never reads back what it wrote (Z32). */

#include <limits>
#include <set>
#include <type_traits>
#include <utility>

#include <fmt/format.h>

#include "objclass/objclass.h"
#include "osd/osd_types.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw/cls_rgw_fsio_head_attrs.h"

namespace fsio = cls_rgw_fsio;

namespace {

static constexpr std::string_view ID_TAG = "user.rgw.idtag";          // RGW_ATTR_ID_TAG
static constexpr std::string_view TAIL_TAG = "user.rgw.tail_tag";     // RGW_ATTR_TAIL_TAG
static constexpr std::string_view LINEAGE_TAG = "user.rgw.lineage_tag"; // §3.5
static constexpr std::string_view MANIFEST = "user.rgw.manifest";     // RGW_ATTR_MANIFEST
static constexpr std::string_view OLH_INFO = "user.rgw.olh.info";     // RGW_ATTR_OLH_INFO
static constexpr std::string_view OLH_PREFIX = "user.rgw.olh.";       // RGW_ATTR_OLH_PREFIX
static constexpr std::string_view OLH_ID_TAG = "user.rgw.olh.idtag";  // RGW_ATTR_OLH_ID_TAG
static constexpr std::string_view OLH_VER = "user.rgw.olh.ver";       // RGW_ATTR_OLH_VER
static constexpr std::string_view OLH_PENDING = "user.rgw.olh.pending."; // RGW_ATTR_OLH_PENDING_PREFIX
static constexpr std::string_view TAGS = "user.rgw.x-amz-tagging";   // RGW_ATTR_TAGS
static constexpr std::string_view FSIO_PREFIX = "user.rgw.fsio.";
static constexpr std::string_view HDR = "user.rgw.fsio.hdr";
static constexpr std::string_view OPENS = "user.rgw.fsio.m.";         // + the incarnation
static constexpr std::string_view REPLACED = "user.rgw.fsio.ra";      // §2.2
static constexpr std::string_view OCNT = "user.rgw.fsio.ocnt";
static constexpr std::string_view GEN = "user.rgw.fsio.gen";
static constexpr std::string_view CLAIM = "user.rgw.fsio.claim";     // §4.2 step 1
static constexpr std::string_view DISPLACED_BY = "user.rgw.fsio.displaced_by";  // §4.2 step 3a
static constexpr std::string_view PM = "user.rgw.fsio.pm";
static constexpr std::string_view LOCKF = "user.rgw.fsio.lockf";   // FSIO_LOCKING_DESIGN.md §3
static constexpr std::string_view REFCOUNT = "refcount";       // cls_refcount's REFCOUNT_ATTR

std::string opens_name(uint64_t incarnation)
{
  return fmt::format("{}{:016x}", OPENS, incarnation);
}

/* the FSIO records as read, so a store writes only what changed */
struct loaded {
  std::map<std::string, ceph::buffer::list> fsio;
  std::map<std::string, ceph::buffer::list> all;    // every xattr read
  cls_rgw_fsio::head_attrs attrs;		// the head's, as read
  ceph::real_time mtime;			// the object's, as read
  uint64_t size = 0;
};

/* one stat and one getxattrs;  an absent object loads as not existing */
int read_attrs(cls_method_context_t hctx, bool& exists,
	       std::map<std::string, ceph::buffer::list>& attrs,
	       ceph::real_time* mtime_out = nullptr,
	       uint64_t* size_out = nullptr)
{
  uint64_t size;
  ceph::real_time mtime;
  int r = cls_cxx_stat2(hctx, size_out ? size_out : &size,
			mtime_out ? mtime_out : &mtime);
  if (r == -ENOENT) {
    exists = false;
    return 0;
  }
  if (r < 0) {
    return r;
  }
  exists = true;
  return cls_cxx_getxattrs(hctx, &attrs);
}

/* the head's fields from the xattrs in l.all, of an existing head */
int parse_head(cls_rgw_fsio_head& h, loaded& l)
{
  auto& attrs = l.all;
  try {
    for (auto& [k, v] : attrs) {
      if (k == ID_TAG) {
	h.id_tag = v.to_str();
      } else if (k == TAIL_TAG) {
	h.tail_tag = v.to_str();
      } else if (k == MANIFEST) {
	h.manifest = v;
      } else if (k == OLH_INFO) {
	/* §3.9:  what the OLH names, decoded here (DECISIONS 2026-12-06) */
	h.olh = true;
	RGWOLHInfo oi;
	auto it = v.cbegin();
	decode(oi, it);
	h.olh_removed = oi.removed;
	h.olh_instance = oi.target.key.instance;
      } else if (k.starts_with(OLH_PENDING)) {
	h.olh_pending = true;
      } else if (k == TAGS) {
	h.tags = v;
      } else if (k.starts_with(FSIO_PREFIX)) {
	l.fsio[k] = v;
	auto it = v.cbegin();
	if (k == HDR) {
	  h.hdr.emplace();
	  decode(*h.hdr, it);
	} else if (k.starts_with(OPENS)) {
	  const auto inc = std::stoull(k.substr(OPENS.size()), nullptr, 16);
	  decode(h.opens[inc], it);
	} else if (k == REPLACED) {
	  decode(h.replaced, it);
	} else if (k == DISPLACED_BY) {
	  h.displaced_by = v.to_str();
	} else if (k == LOCKF) {
	  h.lockf.emplace();
	  decode(*h.lockf, it);
	}
      }
    }
  } catch (const std::exception& e) {
    CLS_ERR("ERROR: %s: decoding the FSIO records: %s", __func__, e.what());
    return -EIO;
  }
  /* §3.5:  the lineage tag is user.rgw.lineage_tag if present, else the
   * tail tag;  a tracking-only head has none, but a created one */
  h.lineage_tag = fsio_lineage_tag(attrs);
  /* §3.5, §4.6:  the head's attributes */
  l.attrs = cls_rgw_fsio::load_head_attrs(attrs);
  h.attrs = l.attrs.fields;
  return 0;
}

int load_head(cls_method_context_t hctx, cls_rgw_fsio_head& h, loaded& l)
{
  int r = read_attrs(hctx, h.exists, l.all, &l.mtime, &l.size);
  if (r < 0 || !h.exists) {
    return r;
  }
  return parse_head(h, l);
}

/* fsio_s3_setattrs's load (§2.2).  A head with no FSIO header is read by
 * name, only what the method uses:  every reader of FSIO's other records
 * (an opens record kept for its last sequence numbers, a replaced-content
 * record) goes through the header -- setattrs_check(), stat() -- and the
 * method stores none of them.  The lock check's names are read too
 * (A.8):  the retention, the legal hold and each name set.  Every xattr
 * is read otherwise, and for Swift's prefix-replace, which removes every
 * other user-metadata name:  their number grows with the object's user
 * metadata */
int load_s3_head(cls_method_context_t hctx,
		 const cls_rgw_fsio_s3_setattrs_op& op,
		 cls_rgw_fsio_head& h, loaded& l)
{
  int r = cls_cxx_stat2(hctx, &l.size, &l.mtime);
  if (r == -ENOENT) {
    h.exists = false;
    return 0;
  }
  if (r < 0) {
    return r;
  }
  h.exists = true;
  if (!op.prefix_replace) {
    ceph::buffer::list hdr;
    r = cls_cxx_getxattr(hctx, HDR.data(), &hdr);
    if (r == -ENODATA) {
      std::set<std::string> names{std::string(ID_TAG), std::string(TAIL_TAG),
				  std::string(LINEAGE_TAG),
				  std::string(OLH_INFO),
				  std::string(DISPLACED_BY),	// stage 3
				  "user.rgw.replication-trace",
				  "user.rgw.object-retention",	// RGW_ATTR_OBJECT_RETENTION
				  "user.rgw.object-legal-hold"};	// RGW_ATTR_OBJECT_LEGAL_HOLD
      for (const auto& [n, v] : op.expected) {
	names.insert(n);
      }
      for (const auto& [n, v] : op.set) {
	names.insert(n);
      }
      names.insert(op.remove.begin(), op.remove.end());
      for (const auto& n : names) {
	ceph::buffer::list bl;
	r = cls_cxx_getxattr(hctx, n.c_str(), &bl);
	if (r == -ENODATA) {
	  continue;
	}
	if (r < 0) {
	  return r;
	}
	l.all[n] = std::move(bl);
      }
      return parse_head(h, l);
    }
    if (r < 0) {
      return r;
    }
  }
  if ((r = cls_cxx_getxattrs(hctx, &l.all)) < 0) {
    return r;
  }
  return parse_head(h, l);
}

int set_if_changed(cls_method_context_t hctx, const loaded& before,
		   const std::string& name, ceph::buffer::list& bl)
{
  auto i = before.fsio.find(name);
  if (i != before.fsio.end() && i->second.contents_equal(bl)) {
    return 0;
  }
  return cls_cxx_setxattr(hctx, name.c_str(), &bl);
}

/* writes each record whose encoding changed and removes each that went:
 * an incarnation's, the header.  RGW's own attributes are not written
 * here. */
int store_head(cls_method_context_t hctx, const loaded& before,
	       const cls_rgw_fsio_head& h)
{
  int r = 0;
  /* a lineage tag a transition gave the head (a create's, §3.1 step 0),
   * where the tail tag does not already carry it */
  if (h.lineage_tag && *h.lineage_tag != h.tail_tag) {
    auto i = before.all.find(std::string(LINEAGE_TAG));
    if (i == before.all.end() || i->second.to_str() != *h.lineage_tag) {
      ceph::buffer::list bl;
      bl.append(*h.lineage_tag);
      if ((r = cls_cxx_setxattr(hctx, LINEAGE_TAG.data(), &bl)) < 0) {
	return r;
      }
    }
  }
  if (h.hdr) {
    ceph::buffer::list bl;
    encode(*h.hdr, bl);
    r = set_if_changed(hctx, before, std::string(HDR), bl);
  } else if (before.fsio.count(std::string(HDR))) {
    r = cls_cxx_rmxattr(hctx, HDR.data());
  }
  if (r < 0) {
    return r;
  }
  std::set<std::string> kept;
  for (const auto& [inc, o] : h.opens) {
    auto name = opens_name(inc);
    kept.insert(name);
    ceph::buffer::list bl;
    encode(o, bl);
    if ((r = set_if_changed(hctx, before, name, bl)) < 0) {
      return r;
    }
  }
  for (const auto& [name, v] : before.fsio) {
    if (name.starts_with(OPENS) && !kept.count(name)) {
      if ((r = cls_cxx_rmxattr(hctx, name.c_str())) < 0) {
	return r;
      }
    }
  }
  /* §2.2:  the replaced-content records, one value, removed when empty */
  if (!h.replaced.empty()) {
    ceph::buffer::list bl;
    encode(h.replaced, bl);
    if ((r = set_if_changed(hctx, before, std::string(REPLACED), bl)) < 0) {
      return r;
    }
  } else if (before.fsio.count(std::string(REPLACED))) {
    if ((r = cls_cxx_rmxattr(hctx, REPLACED.data())) < 0) {
      return r;
    }
  }
  /* FSIO_LOCKING_DESIGN.md §3:  the lock record, removed when it goes */
  if (h.lockf) {
    ceph::buffer::list bl;
    encode(*h.lockf, bl);
    if ((r = set_if_changed(hctx, before, std::string(LOCKF), bl)) < 0) {
      return r;
    }
  } else if (before.fsio.count(std::string(LOCKF))) {
    if ((r = cls_cxx_rmxattr(hctx, LOCKF.data())) < 0) {
      return r;
    }
  }
  /* §3.5, §4.6:  the head's attributes, only what changed */
  for (const auto& [name, v] :
	 cls_rgw_fsio::store_head_attrs(before.attrs, h.attrs)) {
    if (v) {
      ceph::buffer::list bl = *v;
      r = cls_cxx_setxattr(hctx, name.c_str(), &bl);
    } else if (before.all.count(name)) {
      r = cls_cxx_rmxattr(hctx, name.c_str());
    }
    if (r < 0) {
      return r;
    }
  }
  return 0;
}

int load_instance(cls_method_context_t hctx, cls_rgw_fsio_instance_head& ih,
		  loaded& l)
{
  std::map<std::string, ceph::buffer::list> attrs;
  int r = read_attrs(hctx, ih.exists, attrs, &l.mtime, &l.size);
  if (r < 0 || !ih.exists) {
    return r;
  }
  l.all = attrs;
  try {
    for (auto& [k, v] : attrs) {
      if (k == ID_TAG) {
	ih.id_tag = v.to_str();
      } else if (k == TAIL_TAG) {
	ih.tail_tag = v.to_str();
      } else if (k == MANIFEST) {
	ih.manifest = v;
      } else if (k == CLAIM) {
	ih.claim = true;
      } else if (k == DISPLACED_BY) {
	ih.displaced_by = v.to_str();
      } else if (k == OCNT) {
	l.fsio[k] = v;
	auto it = v.cbegin();
	ih.ocnt.emplace();
	decode(*ih.ocnt, it);
      }
    }
  } catch (const std::exception& e) {
    CLS_ERR("ERROR: %s: decoding the open count: %s", __func__, e.what());
    return -EIO;
  }
  /* stage 3 (§3.9):  the version's attributes */
  l.attrs = cls_rgw_fsio::load_head_attrs(attrs);
  ih.attrs = l.attrs.fields;
  return 0;
}

/* the open count, and the ID tag, tail tag and manifest a version
 * removal clears (§2.5) */
int store_instance(cls_method_context_t hctx, const loaded& before,
		   const cls_rgw_fsio_instance_head& was,
		   const cls_rgw_fsio_instance_head& ih)
{
  int r = 0;
  if (ih.ocnt) {
    ceph::buffer::list bl;
    encode(*ih.ocnt, bl);
    r = set_if_changed(hctx, before, std::string(OCNT), bl);
  } else if (before.fsio.count(std::string(OCNT))) {
    r = cls_cxx_rmxattr(hctx, OCNT.data());
  }
  if (r < 0) {
    return r;
  }
  if (!was.id_tag.empty() && ih.id_tag.empty()) {
    if ((r = cls_cxx_rmxattr(hctx, ID_TAG.data())) < 0) {
      return r;
    }
  }
  if (!was.tail_tag.empty() && ih.tail_tag.empty()) {
    if ((r = cls_cxx_rmxattr(hctx, TAIL_TAG.data())) < 0) {
      return r;
    }
  }
  if (was.manifest.length() && !ih.manifest.length()) {
    if ((r = cls_cxx_rmxattr(hctx, MANIFEST.data())) < 0) {
      return r;
    }
  }
  /* stage 3 (§3.9):  the version's attributes, only what changed */
  for (const auto& [name, v] :
	 cls_rgw_fsio::store_head_attrs(before.attrs, ih.attrs)) {
    if (v) {
      ceph::buffer::list bl = *v;
      r = cls_cxx_setxattr(hctx, name.c_str(), &bl);
    } else if (before.all.count(name)) {
      r = cls_cxx_rmxattr(hctx, name.c_str());
    }
    if (r < 0) {
      return r;
    }
  }
  return 0;
}

/* §2.7, E2:  a clone of the head (or instance head) lives after the
 * bucket's heads, <marker>~fsio_<role><id>_<key part>;  the caller names
 * the marker, which the object's name must start with, then "_" */
int head_clone_name(cls_method_context_t hctx, const std::string& marker,
		    char role, const cls_rgw_fsio_id& id, std::string& name)
{
  const auto& oid = cls_get_object_info(hctx).soid.oid.name;
  if (marker.empty() || marker.find('~') != std::string::npos ||
      !oid.starts_with(marker + "_")) {
    CLS_ERR("ERROR: %s: marker %s does not name %s", __func__,
	    marker.c_str(), oid.c_str());
    return -EINVAL;
  }
  name = cls_rgw_fsio_clone_name(marker, role, id, oid);
  return 0;
}

/* §4.2, X31:  the OLH epoch a versioned publish links with, the OSD's
 * time in nanoseconds, as rgw_bucket_link_olh computes it;  never the
 * caller's, which would carry the gateway's clock skew */
uint64_t osd_epoch()
{
  using namespace std::chrono;
  return duration_cast<nanoseconds>(
    ceph::real_clock::now().time_since_epoch()).count();
}

/* the ops' fields as the core's inputs */
fsio::publish_intent to_core(const cls_rgw_fsio_intent& i)
{
  return {i.instance, i.token, i.now_epoch, i.displaced};
}

fsio::replace_in to_core(const cls_rgw_fsio_replace_op& op)
{
  fsio::replace_in in;
  in.mode = static_cast<fsio::replace_mode>(op.mode);
  in.r = op.r;
  in.expected_id_tag = op.expected_id_tag;
  in.renamer = op.renamer;
  in.nfs = op.nfs;
  in.caller = op.caller;
  in.shadow = op.shadow;
  in.versioned = op.versioned;
  in.complete = op.complete;
  in.expired = op.expired;
  in.keep_tail = op.keep_tail;
  in.expected_tags = op.expected_tags;
  in.owner = op.owner;
  in.now = op.now;
  in.last_write = op.last_write;
  return in;
}

/* the effects:  each clone by CLONE_TO, FSIO's records dropped from it
 * and its own record set;  a head with nothing left removed */
int apply(cls_method_context_t hctx, const std::string& marker,
	  const cls_rgw_fsio_effects& fx)
{
  for (const auto& c : fx.clones) {
    std::string dest;
    int r = head_clone_name(hctx, marker, c.role, c.r, dest);
    if (r < 0) {
      return r;
    }
    std::map<std::string, ceph::buffer::list> set;
    if (c.role == 'G') {
      encode(c.record, set[std::string(GEN)]);
    } else if (c.pm.length()) {
      set[std::string(PM)] = c.pm;	// the shadow's head clone, 'a' or 'd'
    }
    /* §2.3, §2.4, plan §6.7:  a clone drops FSIO's records, the head's
     * manifest (its record carries it) and cls_refcount's tags (X16) */
    r = cls_cxx_clone_to(hctx, dest,
			 {std::string(FSIO_PREFIX), std::string(MANIFEST),
			  std::string(REFCOUNT)}, set);
    if (r < 0 && r != -EEXIST) {   // EEXIST:  a resend's, done (§2.7)
      return r;
    }
  }
  if (fx.remove_head) {
    return cls_cxx_remove(hctx);
  }
  return 0;
}

/* §2.2, Z24:  no method creates a head */
int require(bool exists)
{
  return exists ? 0 : -ENOENT;
}

template <typename T>
int decode_op(ceph::buffer::list* in, T& op, const char* fn)
{
  try {
    auto it = in->cbegin();
    decode(op, it);
  } catch (const ceph::buffer::error&) {
    CLS_ERR("ERROR: %s: failed to decode its input", fn);
    return -EINVAL;
  }
  return 0;
}

/* a head method's frame:  load, the transition, store, apply;  a
 * transition that takes the loaded state as a third argument gets it
 * (the object's size and mtime from load_head()'s stat) */
template <typename F>
int on_head(cls_method_context_t hctx, const std::string& marker, F&& f,
	    bool may_create = false)
{
  cls_rgw_fsio_head h;
  loaded l;
  int r = load_head(hctx, h, l);
  if (r < 0) {
    return r;
  }
  /* §2.2:  only a writer's create-open makes a head (§3.1 step 0, Z24) */
  const bool existed = h.exists;
  if (!may_create && (r = require(h.exists)) < 0) {
    return r;
  }
  cls_rgw_fsio_effects fx;
  if constexpr (std::is_invocable_v<F&, cls_rgw_fsio_head&,
				    cls_rgw_fsio_effects&, const loaded&>) {
    r = f(h, fx, std::as_const(l));
  } else {
    r = f(h, fx);
  }
  if (r < 0) {
    return r;
  }
  if (fx.remove_head) {
    return apply(hctx, marker, fx);   // the head goes, its records with it
  }
  if (!existed && h.exists && (r = cls_cxx_create(hctx, true)) < 0) {
    CLS_ERR("ERROR: %s: cls_cxx_create returned %d", __func__, r);
    return r;
  }
  if ((r = store_head(hctx, l, h)) < 0) {
    return r;
  }
  return apply(hctx, marker, fx);
}

template <typename F>
int on_instance(cls_method_context_t hctx, const std::string& marker, F&& f)
{
  cls_rgw_fsio_instance_head ih;
  loaded l;
  int r = load_instance(hctx, ih, l);
  if (r < 0) {
    return r;
  }
  if ((r = require(ih.exists)) < 0) {
    return r;
  }
  const auto was = ih;
  cls_rgw_fsio_effects fx;
  if ((r = f(ih, fx)) < 0) {
    return r;
  }
  if (fx.remove_head) {
    return apply(hctx, marker, fx);
  }
  if ((r = store_instance(hctx, l, was, ih)) < 0) {
    return r;
  }
  return apply(hctx, marker, fx);
}

int rgw_fsio_join(cls_method_context_t hctx, ceph::buffer::list* in,
	      ceph::buffer::list* out)
{
  cls_rgw_fsio_join_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_join_ret ret;
  int r = on_head(hctx, op.marker, [&](auto& h, auto& fx, const auto& l) {
    fsio::join_in jin{op.caller, op.seq, op.writer, op.nonce, op.counter_seed,
		      op.expired, op.instance, op.identity};
    jin.create = static_cast<fsio::create_mode>(op.create);
    jin.absent = op.absent;
    jin.creation = op.creation;
    jin.now = op.now;
    jin.lineage_tag = op.lineage_tag;
    jin.bypass_deny_write = op.bypass_deny_write;
    jin.reclaim_client = op.reclaim_client;
    jin.move = op.move;
    jin.head_data = h.exists && l.size > 0;	// load_head()'s stat
    fsio::join_out jout;
    int r = fsio::join(h, jin, jout, fx);
    ret.bound = jout.bound;
    ret.construct = jout.construct;
    ret.already_applied = jout.already_applied;
    ret.state = static_cast<uint8_t>(jout.state);
    ret.others = jout.others;
    ret.last_run = jout.last_run;
    ret.lockf = h.lockf.has_value();	// FSIO_LOCKING_DESIGN.md §6
    return r;
  }, op.writer && op.create != 0);
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_construct(cls_method_context_t hctx, ceph::buffer::list* in,
		       ceph::buffer::list* out)
{
  cls_rgw_fsio_construct_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_construct_ret ret;
  int r = on_head(hctx, op.marker, [&](auto& h, auto& fx, const auto& l) {
    fsio::construct_in cin{op.caller, op.seq, op.cs, op.expired};
    cin.parent_lineage_tag = op.parent_lineage_tag;
    cin.offset = op.offset;
    cin.parent_size = op.parent_size;
    cin.start_identity = op.start_identity;
    cin.identity_seq = op.identity_seq;
    cin.start_mtime = op.start_mtime;
    cin.delegated = op.delegated;
    cin.head_data = h.exists && l.size > 0;	// load_head()'s stat
    fsio::construct_out cout;
    int r = fsio::construct(h, cin, cout, fx);
    ret.bound = cout.bound;
    ret.construct = cout.construct;
    ret.already_applied = cout.already_applied;
    ret.clone_from = cout.clone_from;
    ret.state = static_cast<uint8_t>(cout.state);
    ret.others = cout.others;
    ret.last_run = cout.last_run;
    ret.drained = cout.drained;
    ret.view_switched = cout.view_switched;
    ret.parent_size = cout.parent_size;
    ret.overwriting = cout.overwriting;
    return r;
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

/* §3.9:  not origin-checked:  any gateway, open or not, sends it */
/* §3.9 (stage 3):  fsio_setattrs on a version's instance head.  The
 * gateway decided it by what the OLH names;  an object with an FSIO header
 * or OLH info is not an instance head, and is not reinterpreted as one */
int setattrs_on_instance(cls_method_context_t hctx,
			 const cls_rgw_fsio_setattrs_op& op,
			 ceph::buffer::list* out)
{
  cls_rgw_fsio_instance_head ih;
  loaded l;
  int r = load_instance(hctx, ih, l);
  if (r < 0) {
    return r;
  }
  if (l.all.count(std::string(HDR)) || l.all.count(std::string(OLH_INFO))) {
    return -EINVAL;
  }
  const ceph::real_time cur = l.mtime;
  fsio::setattrs_in sin;
  sin.expected_id_tag = op.expected_id_tag;
  sin.id_tag = op.id_tag;
  sin.change = op.change;
  sin.creation = op.creation;
  sin.xattr_flags = op.xattr_flags;
  sin.now = op.now;			// gateway time (§4.6, A.4)
  sin.head_mtime = cur;
  sin.stale_tag = op.stale_tag;
  sin.locked = l.all.count("user.rgw.object-retention") ||	// RGW_ATTR_OBJECT_RETENTION
    l.all.count("user.rgw.object-legal-hold");		// RGW_ATTR_OBJECT_LEGAL_HOLD
  if (l.attrs.unix1) {
    if (l.attrs.unix1->fh_type != 1) {	// RGW_FS_TYPE_FILE
      return -EINVAL;
    }
    sin.unix1_ctime = l.attrs.unix1->ctime.to_real_time();
  }
  const auto was = ih;
  if ((r = fsio::setattrs_instance(ih, sin)) < 0) {
    return r;
  }
  /* step 3:  the mtime strictly increases */
  if (op.mtime <= cur) {
    encode(cls_rgw_fsio_setattrs_ret{cur}, *out);
    return -CLS_RGW_ERR_FSIO_MTIME;
  }
  if ((r = store_instance(hctx, l, was, ih)) < 0) {
    return r;
  }
  if (was.displaced_by && !ih.displaced_by &&
      (r = cls_cxx_rmxattr(hctx, DISPLACED_BY.data())) < 0) {
    return r;
  }
  encode(cls_rgw_fsio_setattrs_ret{op.mtime}, *out);
  /* step 6:  the new ID tag, and every peer zone refetches */
  ceph::buffer::list bl;
  bl.append(ih.id_tag);
  if ((r = cls_cxx_setxattr(hctx, ID_TAG.data(), &bl)) < 0) {
    return r;
  }
  if (l.all.count("user.rgw.replication-trace") &&	// RGW_ATTR_OBJ_REPLICATION_TRACE
      (r = cls_cxx_rmxattr(hctx, "user.rgw.replication-trace")) < 0) {
    return r;
  }
  return 0;
}

/* §3.9 (stage 3):  fsio_setattrs on the OLH head, the change into the
 * `changes` of every live session whose content is replaced;  the OLH
 * head's mtime moves strictly, as a tracking-only head's does (step 5) */
int setattrs_on_olh(cls_method_context_t hctx,
		    const cls_rgw_fsio_setattrs_op& op,
		    ceph::buffer::list* out)
{
  cls_rgw_fsio_head h;
  loaded l;
  int r = load_head(hctx, h, l);
  if (r < 0) {
    return r;
  }
  const ceph::real_time cur = l.mtime;
  fsio::setattrs_olh_in oin;
  oin.change = op.change;
  oin.creation = op.creation;
  oin.instance = op.instance;
  oin.instance_mtime = op.instance_mtime;
  oin.current_lineage_tag = op.current_lineage_tag;
  oin.gateway = op.gateway;
  oin.changer = op.caller;
  fsio::setattrs_olh_out oout;
  if ((r = fsio::setattrs_olh(h, oin, oout)) < 0) {
    return r;
  }
  if (op.mtime <= cur) {
    encode(cls_rgw_fsio_setattrs_ret{cur}, *out);
    return -CLS_RGW_ERR_FSIO_MTIME;
  }
  if ((r = store_head(hctx, l, h)) < 0) {
    return r;
  }
  cls_rgw_fsio_setattrs_ret ret{op.mtime};
  ret.found = oout.found;
  encode(ret, *out);
  return 0;
}

int rgw_fsio_setattrs(cls_method_context_t hctx, ceph::buffer::list* in,
		      ceph::buffer::list* out)
{
  cls_rgw_fsio_setattrs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  switch (op.target) {
  case cls_rgw_fsio_setattrs_target::HEAD:
    break;
  case cls_rgw_fsio_setattrs_target::INSTANCE_HEAD:
    return setattrs_on_instance(hctx, op, out);
  case cls_rgw_fsio_setattrs_target::OLH_HEAD:
    return setattrs_on_olh(hctx, op, out);
  default:
    return -EINVAL;
  }
  cls_rgw_fsio_head h;
  loaded l;
  int r = load_head(hctx, h, l);
  if (r < 0) {
    return r;
  }
  const ceph::real_time cur = l.mtime;	// load_head()'s stat
  fsio::setattrs_in sin;
  sin.expected_id_tag = op.expected_id_tag;
  sin.id_tag = op.id_tag;
  sin.change = op.change;
  sin.creation = op.creation;
  sin.xattr_flags = op.xattr_flags;
  sin.now = op.now;			// gateway time (§4.6, A.4)
  sin.head_mtime = cur;
  sin.stale_tag = op.stale_tag;
  sin.gateway = op.gateway;
  sin.locked = l.all.count("user.rgw.object-retention") ||	// RGW_ATTR_OBJECT_RETENTION
    l.all.count("user.rgw.object-legal-hold");		// RGW_ATTR_OBJECT_LEGAL_HOLD
  if (l.attrs.unix1) {
    /* symlinks and directories keep the legacy path (§4.6) */
    if (l.attrs.unix1->fh_type != 1) {	// RGW_FS_TYPE_FILE
      return -EINVAL;
    }
    sin.unix1_ctime = l.attrs.unix1->ctime.to_real_time();
  }
  const bool tagged = h.displaced_by.has_value();
  if ((r = fsio::setattrs(h, sin)) < 0) {
    return r;
  }
  /* step 3:  the mtime strictly increases;  the gateway resends at the
   * current + 1 ns */
  if (op.mtime <= cur) {
    encode(cls_rgw_fsio_setattrs_ret{cur}, *out);
    return -CLS_RGW_ERR_FSIO_MTIME;
  }
  if ((r = store_head(hctx, l, h)) < 0) {
    return r;
  }
  if (tagged && !h.displaced_by &&
      (r = cls_cxx_rmxattr(hctx, DISPLACED_BY.data())) < 0) {
    return r;
  }
  encode(cls_rgw_fsio_setattrs_ret{op.mtime, fsio::view_token(h)}, *out);
  /* step 6:  the new ID tag, and every peer zone refetches */
  if (!h.id_tag.empty()) {
    ceph::buffer::list bl;
    bl.append(h.id_tag);
    if ((r = cls_cxx_setxattr(hctx, ID_TAG.data(), &bl)) < 0) {
      return r;
    }
    if (l.all.count("user.rgw.replication-trace") &&	// RGW_ATTR_OBJ_REPLICATION_TRACE
	(r = cls_cxx_rmxattr(hctx, "user.rgw.replication-trace")) < 0) {
      return r;
    }
  }
  return 0;
}

/* fsio_s3_setattrs (§3.9, DECISIONS 2026-12-05):  an S3 or Swift in-place
 * attribute writer, its guard set checked and the xattrs written as given
 * between the gateway's index prepare and complete */
int rgw_fsio_s3_setattrs(cls_method_context_t hctx, ceph::buffer::list* in,
			 ceph::buffer::list* out)
{
  cls_rgw_fsio_s3_setattrs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_head h;
  loaded l;
  int r = load_s3_head(hctx, op, h, l);
  if (r < 0) {
    return r;
  }
  const ceph::real_time cur = l.mtime;	// load_head()'s stat
  fsio::s3_setattrs_in sin;
  sin.expected = std::move(op.expected);
  sin.set = std::move(op.set);
  sin.remove = std::move(op.remove);
  sin.prefix_replace = op.prefix_replace;
  sin.id_tag = op.id_tag;
  sin.stale_tag = op.stale_tag;
  sin.locked = l.all.count("user.rgw.object-retention") ||	// RGW_ATTR_OBJECT_RETENTION
    l.all.count("user.rgw.object-legal-hold");		// RGW_ATTR_OBJECT_LEGAL_HOLD
  const bool tagged = h.displaced_by.has_value();
  fsio::s3_setattrs_out sout;
  if ((r = fsio::s3_setattrs(h, l.all, sin, sout)) < 0) {
    return r;
  }
  cls_rgw_fsio_s3_setattrs_ret ret{cur};
  /* step 5:  failed, so nothing is applied, the reply saying why */
  if (sout.tracking_only) {
    ret.tracking_only = true;
    encode(ret, *out);
    return -ENOENT;
  }
  /* the guard set's mtime (§3.9):  a write computed from the head as of
   * a given mtime, nothing done when it has moved;  after the checks and
   * the guarded values, as a conflict on any of them is */
  if (op.expected_mtime && *op.expected_mtime != cur) {
    return -ECANCELED;
  }
  /* step 3:  a logged write's mtime strictly increases;  the gateway
   * resends at the current + 1 ns */
  if (op.log_op && op.mtime <= cur) {
    encode(ret, *out);
    return -CLS_RGW_ERR_FSIO_MTIME;
  }
  for (const auto& n : sout.remove) {
    if ((r = cls_cxx_rmxattr(hctx, n.c_str())) < 0) {
      return r;
    }
  }
  if (tagged && !h.displaced_by &&
      (r = cls_cxx_rmxattr(hctx, DISPLACED_BY.data())) < 0) {
    return r;
  }
  for (auto& [n, v] : sout.set) {
    if ((r = cls_cxx_setxattr(hctx, n.c_str(), &v)) < 0) {
      return r;
    }
  }
  /* step 6:  the new ID tag, and every peer zone refetches */
  ceph::buffer::list bl;
  bl.append(h.id_tag);
  if ((r = cls_cxx_setxattr(hctx, ID_TAG.data(), &bl)) < 0) {
    return r;
  }
  if (l.all.count("user.rgw.replication-trace") &&	// RGW_ATTR_OBJ_REPLICATION_TRACE
      (r = cls_cxx_rmxattr(hctx, "user.rgw.replication-trace")) < 0) {
    return r;
  }
  if (op.log_op) {
    ret.mtime = op.mtime;
  }
  ret.token = fsio::view_token(h);
  encode(ret, *out);
  return 0;
}

int rgw_fsio_ready(cls_method_context_t hctx, ceph::buffer::list* in,
	       ceph::buffer::list* out)
{
  cls_rgw_fsio_runs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_ready_ret ret;
  int r = on_head(hctx, {}, [&](cls_rgw_fsio_head& h, cls_rgw_fsio_effects&,
				const loaded& l) {
    /* the change value (2026-12-22, N-7):  a shadow built from this head
     * took its time into the record;  an S3 change in place since, which
     * waits for nothing, moved it, and the value would go back once the
     * shadow is ready.  The constructor takes the head's time again.
     * A caller that sends no time (zero) took none */
    if (h.hdr && !h.olh && !h.hdr->created &&
	!FSIO_SKIP_CHECK(READY_HEAD_UNMOVED)) {
      if (const auto* e = h.hdr->find(op.cs);
	  e && e->state == cls_rgw_fsio_cs_state::CONSTRUCTING && e->shadow &&
	  !e->shadow->parent && !ceph::real_clock::is_zero(op.mtime) &&
	  op.mtime != l.mtime) {
	return -CLS_RGW_ERR_FSIO_MTIME;
      }
    }
    return fsio::ready(h, op.caller, op.cs, op.runs, fsio::extent_max_runs,
		       &ret.drained);
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_truncate(cls_method_context_t hctx, ceph::buffer::list* in,
		      ceph::buffer::list* out)
{
  cls_rgw_fsio_truncate_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_truncate_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto&) {
    fsio::truncate_out tout;
    int r = fsio::truncate(h, op.caller, op.seq, op.cs, op.size, tout);
    ret.already_applied = tout.already_applied;
    ret.view = tout.view;
    return r;
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_writer_identity(cls_method_context_t hctx,
			     ceph::buffer::list* in, ceph::buffer::list* out)
{
  cls_rgw_fsio_identity_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_head(hctx, {}, [&](auto& h, auto&) {
    return fsio::writer_identity(h, op.caller, op.cs, op.identity);
  });
}

/* stage 4 (§4.6):  not sequenced, its effect set once */
int rgw_fsio_overwrite(cls_method_context_t hctx, ceph::buffer::list* in,
		       ceph::buffer::list* out)
{
  cls_rgw_fsio_overwrite_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_overwrite_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto&) {
    return fsio::overwrite(h, op.caller, op.cs, op.offset, &ret.overwriting,
			   &ret.parent_size);
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_extend(cls_method_context_t hctx, ceph::buffer::list* in,
		ceph::buffer::list* out)
{
  cls_rgw_fsio_runs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  if (op.runs.size() != 1) {
    return -EINVAL;
  }
  return on_head(hctx, {}, [&](auto& h, auto&) {
    return fsio::extend(h, op.caller, op.cs, op.runs.front());
  });
}

int rgw_fsio_leave(cls_method_context_t hctx, ceph::buffer::list* in,
	       ceph::buffer::list* out)
{
  cls_rgw_fsio_leave_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_leave_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto& fx) {
    std::optional<fsio::publish_intent> intent;
    if (op.intent) {
      intent = to_core(*op.intent);
      intent->now_epoch = osd_epoch();
    }
    fsio::leave_out lout;
    int r = fsio::leave(h, op.caller, op.seq, op.cs, op.writer, op.expired,
			lout, fx, intent ? &*intent : nullptr, op.handoff,
			op.discard, op.kept);
    ret.already_applied = lout.already_applied;
    ret.publishing = lout.publishing;
    ret.abandoned = lout.abandoned;
    ret.olh_epoch = lout.olh_epoch;
    ret.instance = lout.instance;
    ret.drained = lout.drained;
    ret.left = lout.left;
    ret.kept = lout.kept;
    ret.held = lout.held;
    return r;
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_rebind(cls_method_context_t hctx, ceph::buffer::list* in,
		ceph::buffer::list* out)
{
  cls_rgw_fsio_rebind_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_rebind_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto&) {
    fsio::rebind_out rout;
    int r = fsio::rebind(h, op.caller, op.seq, op.from, op.to, op.readers,
			 &rout);
    ret.already_applied = rout.already_applied;
    ret.drained = rout.drained;
    return r;
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_rejoin(cls_method_context_t hctx, ceph::buffer::list* in,
		    ceph::buffer::list* out)
{
  cls_rgw_fsio_rejoin_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_rejoin_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto& fx) {
    fsio::rejoin_in rin{op.caller, op.seq, op.cs, op.rcs, op.readers,
			op.expired, op.instance, op.lineage_tag};
    fsio::rejoin_out rout;
    int r = fsio::rejoin(h, rin, rout, fx);
    ret.bound = rout.bound;
    ret.already_applied = rout.already_applied;
    ret.state = static_cast<uint8_t>(rout.state);
    ret.others = rout.others;
    ret.last_run = rout.last_run;
    ret.drained = rout.drained;
    return r;
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_publish_release(cls_method_context_t hctx, ceph::buffer::list* in,
			 ceph::buffer::list* out)
{
  cls_rgw_fsio_cs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_head(hctx, {}, [&](auto& h, auto&) {
    return fsio::publish_release(h, op.caller, op.cs);
  });
}

int rgw_fsio_retarget(cls_method_context_t hctx, ceph::buffer::list* in,
		      ceph::buffer::list* out)
{
  cls_rgw_fsio_retarget_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_head(hctx, {}, [&](auto& h, auto&) {
    return fsio::retarget(h, op.caller, op.cs, op.displaced);
  });
}

int rgw_fsio_fenced_finalize(cls_method_context_t hctx, ceph::buffer::list* in,
			 ceph::buffer::list* out)
{
  cls_rgw_fsio_finalize_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_finalize_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto&) {
    std::optional<fsio::publish_intent> intent;
    if (op.intent) {
      intent = to_core(*op.intent);
      intent->now_epoch = osd_epoch();
    }
    return fsio::fenced_finalize(h, op.finalizer, op.from, op.expired, ret.to,
				 intent ? &*intent : nullptr, op.aborted,
				 &ret.moved_writers);
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_finalize_done(cls_method_context_t hctx, ceph::buffer::list* in,
			   ceph::buffer::list* out)
{
  cls_rgw_fsio_finalize_done_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_finalize_done_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto& fx) {
    return op.timed_out ? fsio::finalize_timed_out(h, op.finalizer, op.to) :
      fsio::finalize_done(h, op.finalizer, op.to, ret.publish, ret.drained, fx);
  });
  if (r == 0) {
    encode(ret, *out);
  }
  return r;
}

int rgw_fsio_expire(cls_method_context_t hctx, ceph::buffer::list* in,
		ceph::buffer::list* out)
{
  cls_rgw_fsio_expire_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_expire_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto& fx) {
    if (op.uncompleted) {
      /* §3.8, 8j:  an uncompleted publish taken;  versioned, its claim's
       * epoch the OSD's, as fsio_leave records a publisher's (X31) */
      std::optional<fsio::publish_intent> intent;
      if (op.intent) {
	intent = to_core(*op.intent);
	intent->now_epoch = osd_epoch();
      }
      return fsio::take_uncompleted(h, op.caller, *op.uncompleted,
				    intent ? &*intent : nullptr);
    }
    fsio::expire_out eout;
    int r = fsio::expire(h, op.caller, op.expired, op.clear, eout, fx, op.end);
    ret.drained = !eout.drained.empty();
    ret.finalize = eout.finalize;
    return r;
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_forget(cls_method_context_t hctx, ceph::buffer::list* in,
		ceph::buffer::list* out)
{
  cls_rgw_fsio_cs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_forget_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto& fx) {
    return fsio::forget(h, op.cs, fx, &ret.drained);
  });
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_drop_seqs(cls_method_context_t hctx, ceph::buffer::list* in,
		   ceph::buffer::list* out)
{
  cls_rgw_fsio_drop_seqs_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_head(hctx, {}, [&](auto& h, auto& fx) {
    return fsio::drop_seqs(h, op.incarnation, fx, op.last_handle);
  });
}

int rgw_fsio_hold_for_reclaim(cls_method_context_t hctx, ceph::buffer::list* in,
		     ceph::buffer::list* out)
{
  cls_rgw_fsio_hold_for_reclaim_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_head(hctx, {}, [&](auto& h, auto& fx) {
    return fsio::hold_for_reclaim(h, op.caller, op.client, op.owner, op.add, fx);
  });
}

int rgw_fsio_keep_seq(cls_method_context_t hctx, ceph::buffer::list* in,
		      ceph::buffer::list* out)
{
  cls_rgw_fsio_keep_seq_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_flags_ret ret;
  int r = on_head(hctx, {}, [&](auto& h, auto&) {
    return fsio::keep_seq(h, op.caller, op.seq, ret.already_applied);
  });
  if (r == 0) {
    encode(ret, *out);
  }
  return r;
}

int ocnt_reply(const fsio::ocnt_drain& d, ceph::buffer::list* out)
{
  cls_rgw_fsio_flags_ret ret;
  ret.drained = d.drained;
  ret.removed = d.removed;
  ret.left = d.left;
  encode(ret, *out);
  return 0;
}

int rgw_fsio_ocnt_add(cls_method_context_t hctx, ceph::buffer::list* in,
		  ceph::buffer::list* out)
{
  cls_rgw_fsio_ocnt_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_ocnt_add_ret ret;
  bool found = false;
  int r = on_instance(hctx, {}, [&](auto& ih, auto&) {
    found = true;
    fsio::ocnt_add_out o;
    int r = fsio::ocnt_add(ih, op.holder, &o);
    ret.gone = o.gone;
    ret.held = o.held;
    return r;
  });
  if (r == -ENOENT && !found) {
    /* §3:  an absent instance head is a version that is gone, holding
     * nothing;  a placeholder's ENOENT comes from the core */
    ret.gone = true;
    ret.held = false;
    r = 0;
  }
  if (r < 0) {
    return r;
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_ocnt_remove(cls_method_context_t hctx, ceph::buffer::list* in,
		     ceph::buffer::list* out)
{
  cls_rgw_fsio_ocnt_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  fsio::ocnt_drain d;
  int r = on_instance(hctx, {}, [&](auto& ih, auto&) {
    return fsio::ocnt_remove(ih, op.holder, d);
  });
  return r < 0 ? r : ocnt_reply(d, out);
}

int rgw_fsio_ocnt_expire(cls_method_context_t hctx, ceph::buffer::list* in,
		     ceph::buffer::list* out)
{
  cls_rgw_fsio_ocnt_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  fsio::ocnt_drain d;
  int r = on_instance(hctx, {}, [&](auto& ih, auto&) {
    return fsio::ocnt_expire(ih, op.expired, d);
  });
  return r < 0 ? r : ocnt_reply(d, out);
}

int rgw_fsio_ocnt_forget(cls_method_context_t hctx, ceph::buffer::list* in,
		     ceph::buffer::list* out)
{
  cls_rgw_fsio_ocnt_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_instance(hctx, {}, [&](auto& ih, auto& fx) {
    return fsio::ocnt_forget(ih, op.sent, fx);
  });
}

int rgw_fsio_remove_version(cls_method_context_t hctx, ceph::buffer::list* in,
			ceph::buffer::list* out)
{
  cls_rgw_fsio_remove_version_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_instance_head ih;
  loaded l;
  int r = load_instance(hctx, ih, l);
  if (r < 0) {
    return r;
  }
  if ((r = require(ih.exists)) < 0) {
    return r;
  }
  fsio::remove_out rout;
  cls_rgw_fsio_effects fx;
  if ((r = fsio::remove_version(ih, op.r, rout, fx)) < 0) {
    return r;
  }
  /* §2.5:  the clone to the sibling first (CLONE_TO clones the pre-op
   * object), then the instance head reset:  removed, and recreated with
   * its open count alone while the count keeps it */
  if ((r = apply(hctx, op.marker, fx)) < 0) {
    return r;
  }
  if ((r = cls_cxx_remove(hctx)) < 0) {
    CLS_ERR("ERROR: %s: cls_cxx_remove returned %d", __func__, r);
    return r;
  }
  if (ih.exists && ih.ocnt) {
    if ((r = cls_cxx_create(hctx, false)) < 0) {
      return r;
    }
    ceph::buffer::list bl;
    encode(*ih.ocnt, bl);
    if ((r = cls_cxx_setxattr(hctx, OCNT.data(), &bl)) < 0) {
      return r;
    }
  }
  cls_rgw_fsio_remove_version_ret ret{rout.keep_tail};
  encode(ret, *out);
  return 0;
}

/* every FSIO record of a head, encoded:  what a recreated head is given */
std::map<std::string, ceph::buffer::list> records_of(const cls_rgw_fsio_head& h)
{
  std::map<std::string, ceph::buffer::list> m;
  if (h.hdr) {
    encode(*h.hdr, m[std::string(HDR)]);
  }
  for (const auto& [inc, o] : h.opens) {
    encode(o, m[opens_name(inc)]);
  }
  if (!h.replaced.empty()) {
    encode(h.replaced, m[std::string(REPLACED)]);	// §2.2:  carried
  }
  if (h.lockf) {
    encode(*h.lockf, m[std::string(LOCKF)]);	// locks survive the replacement
  }
  return m;
}

/* design §3:  in one call, the FSIO state for the mode, the clones first
 * (CLONE_TO clones the pre-op object wherever the op places it), then,
 * for every mode but the versioned publish, the head removed and, if
 * anything stays, recreated with the RGW attributes the caller keeps
 * and the new FSIO records, as rgw_obj_remove() removes a head.  The
 * caller's own writes come after this call in its op (§3, the ordering
 * rule). */
/* §2.5, Y6:  fsio_replace_head's supersede on an instance head:  the
 * clone to the sibling first, then the head recreated with the caller's
 * prefixes and the open count, RGW's write following */
int rewrite_instance(cls_method_context_t hctx,
		     const cls_rgw_fsio_replace_op& op, ceph::buffer::list* out)
{
  cls_rgw_fsio_instance_head ih;
  loaded l;
  int r = load_instance(hctx, ih, l);
  if (r < 0) {
    return r;
  }
  const auto& all = l.all;
  fsio::remove_out rout;
  cls_rgw_fsio_effects fx;
  if ((r = fsio::rewrite_version(ih, op.r, op.keep_tail, rout, fx)) < 0) {
    return r;
  }
  if ((r = apply(hctx, op.marker, fx)) < 0) {
    return r;
  }
  std::map<std::string, ceph::buffer::list> kept;
  for (const auto& prefix : op.keep_attr_prefixes) {
    for (auto i = all.lower_bound(prefix);
	 i != all.end() && i->first.starts_with(prefix); ++i) {
      if (!i->first.starts_with(FSIO_PREFIX)) {
	kept[i->first] = i->second;
      }
    }
  }
  if (ih.ocnt) {
    encode(*ih.ocnt, kept[std::string(OCNT)]);
  }
  /* stage 3 (§4.2 step 3a):  a publish's displacement tag outlives a
   * rewrite of the version it displaces, as the open count does */
  if (auto d = all.find(std::string(DISPLACED_BY)); d != all.end() &&
      !FSIO_SKIP_CHECK(V_REWRITE_KEEPS_DISPLACED)) {
    kept[std::string(DISPLACED_BY)] = d->second;
  }
  if ((r = cls_cxx_remove(hctx)) < 0) {
    CLS_ERR("ERROR: %s: cls_cxx_remove returned %d", __func__, r);
    return r;
  }
  if ((r = cls_cxx_create(hctx, false)) < 0) {
    return r;
  }
  for (auto& [name, v] : kept) {
    if ((r = cls_cxx_setxattr(hctx, name.c_str(), &v)) < 0) {
      CLS_ERR("ERROR: %s: setting %s returned %d", __func__, name.c_str(), r);
      return r;
    }
  }
  cls_rgw_fsio_replace_ret ret{rout.keep_tail, false, std::nullopt};
  encode(ret, *out);
  return 0;
}

int rgw_fsio_replace_head(cls_method_context_t hctx, ceph::buffer::list* in,
			  ceph::buffer::list* out)
{
  cls_rgw_fsio_replace_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  /* §6.3:  the rename's hold and its release change FSIO's records only,
   * no head write with them */
  if (op.mode == static_cast<uint8_t>(fsio::replace_mode::RENAME_HOLD) ||
      op.mode == static_cast<uint8_t>(fsio::replace_mode::RELEASE_HOLD) ||
      op.mode == static_cast<uint8_t>(fsio::replace_mode::ATTR_CHANGE_BEGIN) ||
      op.mode == static_cast<uint8_t>(fsio::replace_mode::ATTR_CHANGE_END)) {
    cls_rgw_fsio_replace_ret ret;
    int r = on_head(hctx, op.marker, [&](auto& h, auto& fx, const auto&) {
      fsio::replace_out rout;
      int r = fsio::replace_head(h, to_core(op), rout, fx);
      ret.drained = rout.drained;
      return r;
    });
    if (r < 0) {
      return r;
    }
    encode(ret, *out);
    return 0;
  }
  /* §3, §4.3:  not origin-checked, the one call that is not:  a publish
   * rides RGW's librados head write, so its origin is the gateway's
   * librados client, not its incarnation;  it proceeds only for the
   * publisher recorded on a publishing shadow, which that publisher's
   * own origin-checked fsio_leave set */
  cls_rgw_fsio_head h;
  loaded l;
  int r = load_head(hctx, h, l);
  if (r < 0) {
    return r;
  }
  if ((r = require(h.exists)) < 0) {
    return r;
  }
  const auto in_core = to_core(op);
  /* §2.5, Y6:  a head write on an instance head with an open count, a
   * version rewritten in place:  its content deferred in the count */
  if (in_core.mode == fsio::replace_mode::SUPERSEDE &&
      l.all.count(std::string(OCNT))) {
    return rewrite_instance(hctx, op, out);
  }
  fsio::replace_out rout;
  cls_rgw_fsio_effects fx;
  if ((r = fsio::replace_head(h, in_core, rout, fx)) < 0) {
    return r;
  }
  cls_rgw_fsio_replace_ret ret{rout.keep_tail, rout.born_drained, rout.drained};
  /* A.5:  for a publish, the head's mtime before it and whether its
   * publisher was the only writer:  the alias's two conditions */
  if (in_core.mode == fsio::replace_mode::PUBLISH) {
    ret.prior_mtime = l.mtime;
  }
  /* §4.4:  a supersede's or a publish's new tail tag is the head write's,
   * later in the op:  a published view carries no token, "changed" */
  ret.token = fsio::view_token(h);
  if ((in_core.mode == fsio::replace_mode::SUPERSEDE ||
       in_core.mode == fsio::replace_mode::PUBLISH) &&
      ret.token &&
      ret.token->k == cls_rgw_fsio_view_token::kind::published) {
    ret.token.reset();
  }
  /* the clones first;  apply() would also remove a head with nothing
   * left, which the replacement below decides itself */
  auto clones = fx;
  clones.remove_head = false;
  if ((r = apply(hctx, op.marker, clones)) < 0) {
    return r;
  }
  if (in_core.mode == fsio::replace_mode::PUBLISH && in_core.versioned) {
    if ((r = store_head(hctx, l, h)) < 0) {   // the OLH head stays
      return r;
    }
    encode(ret, *out);
    return 0;
  }
  /* what the recreated head keeps:  the RGW attributes under the
   * caller's prefixes, read before the op, and the new FSIO records */
  std::map<std::string, ceph::buffer::list> kept;
  for (const auto& prefix : op.keep_attr_prefixes) {
    for (auto i = l.all.lower_bound(prefix);
	 i != l.all.end() && i->first.starts_with(prefix); ++i) {
      if (!i->first.starts_with(FSIO_PREFIX)) {
	kept[i->first] = i->second;
      }
    }
  }
  /* §3.5, Y18, Z15, C1:  the publish's only writer of tags:  those the
   * core kept (fsio_publish_tags()) */
  if (in_core.mode == fsio::replace_mode::PUBLISH && h.tags.length()) {
    kept[std::string(TAGS)] = h.tags;
  }
  /* §3.5, §4.6:  the published attributes, onto the recreated head */
  if (in_core.mode == fsio::replace_mode::PUBLISH) {
    cls_rgw_fsio::head_attrs none;
    none.policy = l.attrs.policy;	// its display names and grant types
    for (auto& [name, v] : cls_rgw_fsio::store_head_attrs(none, h.attrs)) {
      if (v) {
	kept[name] = std::move(*v);
      }
    }
  }
  if (!fx.remove_head) {
    kept.merge(records_of(h));
  }
  /* stage 3 (§4.2 step 3a):  a rewrite of a version a publish displaces
   * (an instance head with no open count, or the null version's head)
   * keeps the displacement tag */
  if (in_core.mode == fsio::replace_mode::SUPERSEDE &&
      !FSIO_SKIP_CHECK(V_REWRITE_KEEPS_DISPLACED)) {
    if (auto d = l.all.find(std::string(DISPLACED_BY)); d != l.all.end()) {
      kept[std::string(DISPLACED_BY)] = d->second;
    }
  }
  if ((r = cls_cxx_remove(hctx)) < 0) {
    CLS_ERR("ERROR: %s: cls_cxx_remove returned %d", __func__, r);
    return r;
  }
  if (!kept.empty()) {
    if ((r = cls_cxx_create(hctx, false)) < 0) {
      CLS_ERR("ERROR: %s: cls_cxx_create returned %d", __func__, r);
      return r;
    }
    for (auto& [name, v] : kept) {
      if ((r = cls_cxx_setxattr(hctx, name.c_str(), &v)) < 0) {
	CLS_ERR("ERROR: %s: setting %s returned %d", __func__, name.c_str(), r);
	return r;
      }
    }
  }
  encode(ret, *out);
  return 0;
}

/* the FSIO state index (§2.7):  the key leads with the incarnation, so
 * the expirer range-lists a dead incarnation's hints */
std::string incarnation_prefix(uint64_t incarnation)
{
  return fmt::format("{:016x}_", incarnation);
}

/* §4.3, 8j:  an uncompleted publish's hint is keyed by its head and
 * shadow, not an incarnation:  the gateway that wrote it may be alive */
constexpr std::string_view UNCOMPLETED_PREFIX = "uncompleted_";

std::string hint_key(const cls_rgw_fsio_hint& h, const std::string& oid)
{
  if (h.kind == cls_rgw_fsio_hint_kind::UNCOMPLETED_PUBLISH) {
    return fmt::format("{}{}_{}", UNCOMPLETED_PREFIX, oid,
		       h.r ? h.r->to_str() : std::string{});
  }
  if (h.kind == cls_rgw_fsio_hint_kind::CLIENT_OPEN) {
    return cls_rgw_fsio_client_open_key(h.incarnation, oid, h.client, h.owner);
  }
  auto k = fmt::format("{}{:016x}_{}_{}", incarnation_prefix(h.incarnation),
		       h.handle, static_cast<unsigned>(h.kind), oid);
  if (h.r) {
    k += "_" + h.r->to_str();
  }
  return k;
}

int rgw_fsio_state_index_add(cls_method_context_t hctx, ceph::buffer::list* in,
			   ceph::buffer::list* out)
{
  cls_rgw_fsio_hint_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  if (op.oid.empty()) {
    return -EINVAL;
  }
  ceph::buffer::list bl;
  encode(op.hint, bl);
  return cls_cxx_map_set_val(hctx, hint_key(op.hint, op.oid), &bl);
}

/* removing an absent hint succeeds:  a release after a resend;  but not
 * with must_exist */
int rgw_fsio_state_index_remove(cls_method_context_t hctx, ceph::buffer::list* in,
			      ceph::buffer::list* out)
{
  cls_rgw_fsio_hint_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  if (op.oid.empty()) {
    return -EINVAL;
  }
  const auto k = hint_key(op.hint, op.oid);
  if (op.must_exist) {
    ceph::buffer::list v;
    if (int r = cls_cxx_map_get_val(hctx, k, &v); r < 0) {
      return r;
    }
  }
  int r = cls_cxx_map_remove_key(hctx, k);
  return r == -ENOENT && !op.must_exist ? 0 : r;
}

/* the most keys one call reads, filtered or not */
constexpr uint32_t HINT_LIST_READ_MAX = 1000;

int rgw_fsio_state_index_list(cls_method_context_t hctx, ceph::buffer::list* in,
			    ceph::buffer::list* out)
{
  cls_rgw_fsio_hint_list_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  const uint32_t max = std::min(op.max ? op.max : HINT_LIST_READ_MAX,
				HINT_LIST_READ_MAX);
  /* the OSD seeks to the prefix when it sorts after the marker */
  const std::string prefix =
    op.uncompleted ? std::string(UNCOMPLETED_PREFIX) :
    op.incarnation ? incarnation_prefix(*op.incarnation) : std::string{};
  std::map<std::string, ceph::buffer::list> vals;
  bool more = false;
  int r = cls_cxx_map_get_vals(hctx, op.marker, prefix, HINT_LIST_READ_MAX,
			       &vals, &more);
  if (r < 0) {
    return r;
  }
  cls_rgw_fsio_hint_list_ret ret;
  ret.marker = op.marker;
  bool stopped = false;
  for (auto& [k, v] : vals) {
    if (ret.hints.size() == max) {
      stopped = true;
      break;
    }
    ret.marker = k;
    cls_rgw_fsio_hint h;
    try {
      auto it = v.cbegin();
      decode(h, it);
    } catch (const ceph::buffer::error&) {
      CLS_ERR("ERROR: %s: failed to decode hint %s", __func__, k.c_str());
      return -EIO;
    }
    if (op.bucket && !(h.bucket == *op.bucket)) {
      continue;
    }
    ret.hints.push_back(std::move(h));
  }
  ret.truncated = stopped || more;
  encode(ret, *out);
  return 0;
}

/* a key of fsio.incarnations (R6, §4.2):  read, changed by `f` if it is as
 * the caller read it, and written or removed */
template <typename F>
int on_incarnation(cls_method_context_t hctx, ceph::buffer::list* in,
		   ceph::buffer::list* out, const char* fn, F&& f)
{
  cls_rgw_fsio_inc_op op;
  if (int r = decode_op(in, op, fn); r < 0) {
    return r;
  }
  const auto name = cls_rgw_fsio_incarnation_key(op.incarnation,
						 op.generation);
  fsio::inc_key k;
  ceph::buffer::list bl;
  if (int r = cls_cxx_map_get_val(hctx, name, &bl); r == 0) {
    try {
      auto it = bl.cbegin();
      decode(k.emplace(), it);
    } catch (const ceph::buffer::error&) {
      CLS_ERR("ERROR: %s: failed to decode key %s", fn, name.c_str());
      return -EIO;
    }
  } else if (r != -ENOENT) {
    return r;
  }
  const auto was = k;
  if (int r = f(k, fsio::inc_in{op.actor, op.rearms, op.window_ver,
				op.max_gen}); r < 0) {
    return r;
  }
  if (k != was) {
    int r;
    if (k) {
      ceph::buffer::list v;
      encode(*k, v);
      r = cls_cxx_map_set_val(hctx, name, &v);
    } else {
      r = cls_cxx_map_remove_key(hctx, name);
    }
    if (r < 0) {
      return r;
    }
  }
  cls_rgw_fsio_inc_ret ret;
  if (k) {
    ret.rearms = k->rearms;
    ret.window_ver = k->window_ver;
    ret.declared_by = k->declared_by;
  }
  ret.key_removed = !k;
  encode(ret, *out);
  return 0;
}

/* fsio_inc_add (recovery core step 2;  DECISIONS 2026-12-23):  a new
 * incarnation's key, its id the sequence's next number;  a number whose
 * key is there already, from before the sequence, is passed over */
int rgw_fsio_inc_add(cls_method_context_t hctx, ceph::buffer::list* in,
		     ceph::buffer::list* out)
{
  cls_rgw_fsio_inc_add_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  if (int r = cls_cxx_create(hctx, false); r < 0) {
    return r;
  }
  uint64_t next = op.seed;
  ceph::buffer::list hdr;
  if (int r = cls_cxx_map_read_header(hctx, &hdr); r < 0) {
    return r;
  }
  if (hdr.length()) {
    try {
      auto it = hdr.cbegin();
      decode(next, it);
    } catch (const ceph::buffer::error&) {
      CLS_ERR("ERROR: %s: failed to decode the sequence", __func__);
      return -EIO;
    }
  }
  std::string name;
  for (int tries = 0; ; ++tries) {
    if (next == 0) {
      ++next;
    }
    name = cls_rgw_fsio_incarnation_key(next);
    ceph::buffer::list v;
    const int r = cls_cxx_map_get_val(hctx, name, &v);
    if (r == -ENOENT) {
      break;
    }
    if (r < 0) {
      return r;
    }
    if (tries == 64) {
      return -EEXIST;
    }
    ++next;
  }
  ceph::buffer::list v;
  encode(op.rec, v);
  if (int r = cls_cxx_map_set_val(hctx, name, &v); r < 0) {
    return r;
  }
  ceph::buffer::list nh;
  encode(next + 1, nh);
  if (int r = cls_cxx_map_write_header(hctx, &nh); r < 0) {
    return r;
  }
  encode(cls_rgw_fsio_inc_add_ret{next}, *out);
  return 0;
}

int rgw_fsio_inc_open(cls_method_context_t hctx, ceph::buffer::list* in,
		      ceph::buffer::list* out)
{
  return on_incarnation(hctx, in, out, __func__, fsio::inc_open);
}

int rgw_fsio_inc_succeed(cls_method_context_t hctx, ceph::buffer::list* in,
			 ceph::buffer::list* out)
{
  return on_incarnation(hctx, in, out, __func__, fsio::inc_succeed);
}

int rgw_fsio_inc_adopt(cls_method_context_t hctx, ceph::buffer::list* in,
		       ceph::buffer::list* out)
{
  return on_incarnation(hctx, in, out, __func__, fsio::inc_adopt);
}

int rgw_fsio_inc_end(cls_method_context_t hctx, ceph::buffer::list* in,
		     ceph::buffer::list* out)
{
  return on_incarnation(hctx, in, out, __func__, fsio::inc_end);
}

int rgw_fsio_inc_remove(cls_method_context_t hctx, ceph::buffer::list* in,
			ceph::buffer::list* out)
{
  return on_incarnation(hctx, in, out, __func__, fsio::inc_remove);
}

int rgw_fsio_inc_rearm(cls_method_context_t hctx, ceph::buffer::list* in,
		       ceph::buffer::list* out)
{
  return on_incarnation(hctx, in, out, __func__,
			[](fsio::inc_key& k, const fsio::inc_in&) {
			  return fsio::inc_rearm(k);
			});
}

/* fsio_stat (§4.7 rules 13, 15;  Z3):  read only */
int rgw_fsio_stat(cls_method_context_t hctx, ceph::buffer::list* in,
		  ceph::buffer::list* out)
{
  cls_rgw_fsio_stat_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_head h;
  loaded l;
  if (int r = load_head(hctx, h, l); r < 0) {
    return r;
  }
  fsio::stat_out s;
  fsio::stat(h, fsio::stat_in{op.session, op.versioned}, s);
  cls_rgw_fsio_stat_ret ret;
  ret.overwrite = fsio::current_overwrite(h);
  if (const auto d = fsio::write_deleg_holder(h)) {
    ret.deleg_incarnation = d->incarnation;
    ret.deleg_client = d->client_id;
    ret.deleg_held = d->held;
  }
  ret.view = static_cast<uint8_t>(s.view);
  ret.data_written = s.data_written;
  ret.live = s.live;
  if (s.recorded && s.cs && h.hdr) {
    ret.cs = s.cs;
    if (const auto* e = h.hdr->find(*s.cs); e && e->shadow) {
      ret.base = e->shadow->base;
    }
  }
  const bool fsio_view = s.view != fsio::stat_view_kind::NONE;
  if (h.exists && (fsio_view || op.xattrs)) {
    /* the head's xattrs, the FSIO records not among them */
    for (auto& [k, v] : l.all) {
      if (!k.starts_with(FSIO_PREFIX)) {
	ret.xattrs[k] = v;
      }
    }
  }
  if (fsio_view) {
    ret.head_mtime = l.mtime;		// load_head()'s stat
    ret.id_tag = h.id_tag;
    ret.tail_tag = h.tail_tag;
    /* as the view's attributes would leave them */
    for (auto& [k, v] : fsio::store_head_attrs(l.attrs, s.attrs)) {
      if (v) {
	ret.xattrs[k] = std::move(*v);
      } else {
	ret.xattrs.erase(k);
      }
    }
  }
  encode(ret, *out);
  return 0;
}

/* FSIO_LOCKING_DESIGN.md §4:  a gateway's write of the lock record */
int rgw_fsio_lockf(cls_method_context_t hctx, ceph::buffer::list* in,
		   ceph::buffer::list* out)
{
  cls_rgw_fsio_lockf_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_lockf_ret ret;
  int r = on_head(hctx, op.marker, [&](auto& h, auto& fx) {
    fsio::lockf_in lin{op.incarnation, op.delta, op.waiting, op.queue,
		       op.seq, op.expired, op.earlier,
		       op.reclaims_from, op.handles, op.held_from};
    fsio::lockf_out lout;
    int r = fsio::lockf_apply(h, lin, lout, fx);
    ret.present = lout.present;
    ret.version = lout.version;
    ret.already_applied = lout.already_applied;
    ret.refused = lout.refused;
    ret.conflict = lout.conflict;
    ret.waiting = lout.waiting;
    ret.opens = lout.opens;
    ret.finalizing = lout.finalizing;
    ret.held = h.opens.contains(op.incarnation);
    return r;
  });
  if (r < 0) {
    return r;
  }
  /* the reply's cap (§2.7 rule 4):  a waiting set too large goes, marked,
   * and the releaser tells every incarnation with the file open */
  encode(ret, *out);
  if (out->length() > CLS_RGW_FSIO_REPLY_MAX_BYTES) {
    ret.opens.clear();			// the caller reads them
    ret.opens_overflow = true;
    out->clear();
    encode(ret, *out);
  }
  if (out->length() > CLS_RGW_FSIO_REPLY_MAX_BYTES) {
    ret.waiting.clear();
    ret.waiting_overflow = true;
    out->clear();
    encode(ret, *out);
  }
  return 0;
}

/* design §2.2, DECISIONS 2026-12-08:  clear_olh()'s and
 * olh_cancel_modification()'s remove, with their guards as cmpxattr and
 * cls_rgw's obj_check_attrs_prefix apply them:  the OLH tag equal, the
 * OLH version equal as a decimal u64 (an empty one 0), or for the cancel
 * an empty OLH info, and no pending entry, ECANCELED otherwise.  A head
 * holding FSIO state loses its OLH attributes and ID tag, the
 * tracking-only head settle() removes with its last state;  otherwise it
 * is removed.  A head already stripped answers ENOENT, as an upstream
 * remove of a removed head does, so the caller clears the index entry */
/* inflight/fsio-rename.md V-3:  not origin-checked, as the head write it
 * rides is RGW's librados op */
int rgw_fsio_rename_check(cls_method_context_t hctx, ceph::buffer::list* in,
			  ceph::buffer::list* out)
{
  cls_rgw_fsio_rename_check_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_head h;
  loaded l;
  if (int r = load_head(hctx, h, l); r < 0) {
    return r;
  }
  if (int r = require(h.exists); r < 0) {
    return r;
  }
  return op.gateway ? fsio::remove_check(h, op.gateway) :
    fsio::rename_check(h, op.renamer);
}

int rgw_fsio_olh_clear(cls_method_context_t hctx, ceph::buffer::list* in,
		       ceph::buffer::list* out)
{
  cls_rgw_fsio_olh_clear_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  cls_rgw_fsio_head h;
  loaded l;
  if (int r = load_head(hctx, h, l); r < 0) {
    return r;
  }
  if (!h.exists) {
    return -ENOENT;
  }
  auto value = [&l](std::string_view k) {
    auto i = l.all.find(std::string(k));
    return i == l.all.end() ? std::string{} : i->second.to_str();
  };
  if (!l.all.count(std::string(OLH_ID_TAG)) && h.tracking_only()) {
    return -ENOENT;
  }
  if (value(OLH_ID_TAG) != op.olh_tag) {
    return -ECANCELED;
  }
  if (op.olh_ver) {
    const auto v = value(OLH_VER);
    if ((v.empty() ? 0 : std::strtoull(v.c_str(), nullptr, 10)) !=
	*op.olh_ver) {
      return -ECANCELED;
    }
  } else if (!value(OLH_INFO).empty()) {
    return -ECANCELED;
  }
  if (auto i = l.all.lower_bound(std::string(OLH_PENDING));
      i != l.all.end() && i->first.starts_with(OLH_PENDING)) {
    return -ECANCELED;
  }
  cls_rgw_fsio_olh_clear_ret ret;
  if (!fsio::olh_clear_strips(h)) {
    if (int r = cls_cxx_remove(hctx); r < 0) {
      return r;
    }
  } else {
    for (const auto& [k, v] : l.all) {
      if (k.starts_with(OLH_PREFIX) || k == ID_TAG) {
	if (int r = cls_cxx_rmxattr(hctx, k.c_str()); r < 0) {
	  CLS_ERR("ERROR: %s: cls_cxx_rmxattr %s returned %d", __func__,
		  k.c_str(), r);
	  return r;
	}
      }
    }
    ret.stripped = true;
  }
  encode(ret, *out);
  return 0;
}

constexpr std::string_view RECORD = "user.rgw.fsio.rec";
constexpr std::string_view CUT_N = "user.rgw.fsio.tn";
constexpr std::string_view FENCE = "user.rgw.fsio.fence";

/* the shadow head's record, its transition, the record stored and
 * returned;  absent, an empty one.  The clone must exist, and have no
 * fence (ECANCELED):  a finalize clones the record once it is fenced
 * (§3.7), so an update after would be lost */
template <typename F>
int on_record(cls_method_context_t hctx, ceph::buffer::list* out, F&& f)
{
  if (int r = cls_cxx_stat(hctx, nullptr, nullptr); r < 0) {
    return r;
  }
  ceph::buffer::list fence;
  if (int r = cls_cxx_getxattr(hctx, FENCE.data(), &fence); r >= 0) {
    return -ECANCELED;
  } else if (r != -ENODATA && r != -ENOENT) {
    return r;
  }
  cls_rgw_fsio_record_ret ret;
  ceph::buffer::list bl;
  if (int r = cls_cxx_getxattr(hctx, RECORD.data(), &bl);
      r < 0 && r != -ENODATA && r != -ENOENT) {
    return r;
  } else if (r >= 0 && bl.length()) {
    try {
      auto it = bl.cbegin();
      decode(ret.record, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
  }
  const auto was = ret.record;
  const int r = f(ret);
  if (r < 0) {
    return r;
  }
  if (!(ret.record == was)) {
    ceph::buffer::list nbl;
    encode(ret.record, nbl);
    if (int e = cls_cxx_setxattr(hctx, RECORD.data(), &nbl); e < 0) {
      return e;
    }
  }
  encode(ret, *out);
  return 0;
}

int rgw_fsio_record(cls_method_context_t hctx, ceph::buffer::list* in,
		    ceph::buffer::list* out)
{
  cls_rgw_fsio_record_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_record(hctx, out, [&](cls_rgw_fsio_record_ret& ret) {
    ret.result = fsio::record_update(ret.record, op.tc, op.size, op.mtime,
				     op.steps);
    if (ret.result == cls_rgw_fsio_record_ret::DONE && op.caller) {
      ret.record.recorded_by(*op.caller);	// W4 row 3
    }
    return 0;
  });
}

int rgw_fsio_trunc_begin(cls_method_context_t hctx, ceph::buffer::list* in,
			 ceph::buffer::list* out)
{
  cls_rgw_fsio_record_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_record(hctx, out, [&](cls_rgw_fsio_record_ret& ret) {
    ret.result = fsio::trunc_begin(ret.record, op.size);
    if (ret.result == cls_rgw_fsio_record_ret::DONE && op.caller) {
      ret.record.recorded_by(*op.caller);	// W4 row 3
    }
    return 0;
  });
}

int rgw_fsio_trunc_done(cls_method_context_t hctx, ceph::buffer::list* in,
			ceph::buffer::list* out)
{
  cls_rgw_fsio_record_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  return on_record(hctx, out, [&](cls_rgw_fsio_record_ret& ret) {
    const int r = fsio::trunc_done(ret.record, op.n, op.mtime);
    if (r == 0 && op.caller) {
      ret.record.recorded_by(*op.caller);	// W4 row 3
    }
    return r;
  });
}

int rgw_fsio_cut(cls_method_context_t hctx, ceph::buffer::list* in,
		 ceph::buffer::list* out)
{
  cls_rgw_fsio_cut_op op;
  if (int r = decode_op(in, op, __func__); r < 0) {
    return r;
  }
  uint64_t last = 0;
  ceph::buffer::list bl;
  if (int r = cls_cxx_getxattr(hctx, CUT_N.data(), &bl); r >= 0) {
    try {
      auto it = bl.cbegin();
      decode(last, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
  } else if (r != -ENODATA && r != -ENOENT) {
    return r;
  }
  if (!fsio::cut_applies(last, op.n)) {
    return 0;
  }
  if (op.length > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
    return -EINVAL;			// cls_cxx_truncate's offset is an int
  }
  if (int r = cls_cxx_create(hctx, false); r < 0) {
    return r;
  }
  if (int r = cls_cxx_truncate(hctx, static_cast<int>(op.length)); r < 0) {
    return r;
  }
  ceph::buffer::list nbl;
  encode(op.n, nbl);
  return cls_cxx_setxattr(hctx, CUT_N.data(), &nbl);
}

} // anonymous namespace

void cls_rgw_fsio_register(cls_handle_t h_class)
{
  using namespace cls::rgw::method;
  ClassRegistrar<cls::rgw::ClassId> cls(h_class);
  static cls_method_handle_t h[45];
  cls.register_cxx_method(fsio_join, rgw_fsio_join, &h[0]);
  cls.register_cxx_method(fsio_ready, rgw_fsio_ready, &h[1]);
  cls.register_cxx_method(fsio_extend, rgw_fsio_extend, &h[2]);
  cls.register_cxx_method(fsio_leave, rgw_fsio_leave, &h[3]);
  cls.register_cxx_method(fsio_rebind, rgw_fsio_rebind, &h[4]);
  cls.register_cxx_method(fsio_publish_release, rgw_fsio_publish_release, &h[5]);
  cls.register_cxx_method(fsio_fenced_finalize, rgw_fsio_fenced_finalize, &h[6]);
  cls.register_cxx_method(fsio_expire, rgw_fsio_expire, &h[7]);
  cls.register_cxx_method(fsio_forget, rgw_fsio_forget, &h[8]);
  cls.register_cxx_method(fsio_drop_seqs, rgw_fsio_drop_seqs, &h[9]);
  cls.register_cxx_method(fsio_ocnt_add, rgw_fsio_ocnt_add, &h[10]);
  cls.register_cxx_method(fsio_ocnt_remove, rgw_fsio_ocnt_remove, &h[11]);
  cls.register_cxx_method(fsio_ocnt_expire, rgw_fsio_ocnt_expire, &h[12]);
  cls.register_cxx_method(fsio_ocnt_forget, rgw_fsio_ocnt_forget, &h[13]);
  cls.register_cxx_method(fsio_remove_version, rgw_fsio_remove_version, &h[14]);
  cls.register_cxx_method(fsio_replace_head, rgw_fsio_replace_head, &h[15]);
  cls.register_cxx_method(fsio_state_index_add, rgw_fsio_state_index_add, &h[16]);
  cls.register_cxx_method(fsio_state_index_remove, rgw_fsio_state_index_remove,
			  &h[17]);
  cls.register_cxx_method(fsio_state_index_list, rgw_fsio_state_index_list, &h[18]);
  cls.register_cxx_method(fsio_truncate, rgw_fsio_truncate, &h[19]);
  cls.register_cxx_method(fsio_writer_identity, rgw_fsio_writer_identity,
			  &h[20]);
  cls.register_cxx_method(fsio_construct, rgw_fsio_construct, &h[21]);
  cls.register_cxx_method(fsio_setattrs, rgw_fsio_setattrs, &h[22]);
  cls.register_cxx_method(fsio_stat, rgw_fsio_stat, &h[23]);
  cls.register_cxx_method(fsio_rejoin, rgw_fsio_rejoin, &h[24]);
  cls.register_cxx_method(fsio_s3_setattrs, rgw_fsio_s3_setattrs, &h[25]);
  cls.register_cxx_method(fsio_retarget, rgw_fsio_retarget, &h[26]);
  cls.register_cxx_method(fsio_overwrite, rgw_fsio_overwrite, &h[27]);
  cls.register_cxx_method(fsio_lockf, rgw_fsio_lockf, &h[28]);
  cls.register_cxx_method(fsio_olh_clear, rgw_fsio_olh_clear, &h[29]);
  cls.register_cxx_method(fsio_inc_open, rgw_fsio_inc_open, &h[30]);
  cls.register_cxx_method(fsio_inc_succeed, rgw_fsio_inc_succeed, &h[31]);
  cls.register_cxx_method(fsio_inc_adopt, rgw_fsio_inc_adopt, &h[32]);
  cls.register_cxx_method(fsio_inc_end, rgw_fsio_inc_end, &h[33]);
  cls.register_cxx_method(fsio_inc_remove, rgw_fsio_inc_remove, &h[34]);
  cls.register_cxx_method(fsio_inc_rearm, rgw_fsio_inc_rearm, &h[35]);
  cls.register_cxx_method(fsio_record, rgw_fsio_record, &h[36]);
  cls.register_cxx_method(fsio_trunc_begin, rgw_fsio_trunc_begin, &h[37]);
  cls.register_cxx_method(fsio_trunc_done, rgw_fsio_trunc_done, &h[38]);
  cls.register_cxx_method(fsio_cut, rgw_fsio_cut, &h[39]);
  cls.register_cxx_method(fsio_rename_check, rgw_fsio_rename_check, &h[40]);
  cls.register_cxx_method(fsio_inc_add, rgw_fsio_inc_add, &h[41]);
  cls.register_cxx_method(fsio_hold_for_reclaim, rgw_fsio_hold_for_reclaim, &h[42]);
  cls.register_cxx_method(fsio_keep_seq, rgw_fsio_keep_seq, &h[43]);
  cls.register_cxx_method(fsio_finalize_done, rgw_fsio_finalize_done, &h[44]);
}
