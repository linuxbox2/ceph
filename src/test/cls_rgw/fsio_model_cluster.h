// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

/* The model's cluster tier (FSIO_RADOS_WORK_PLAN.md, Phase 4):  with
 * FSIO_MODEL_CLUSTER=1, every core call a walk makes is also sent, as
 * its CLS method, to a real head on a RADOS cluster, and the object is
 * compared with the in-memory core, the oracle.  Before each call the
 * target object is set to the oracle's state before the call (its RGW
 * part and FSIO's records), so the call tests the CLS layer's load,
 * store and apply alone;  after it, the object's records, its RGW part,
 * the clones the call made and its reply must be what the core says.
 * The first divergence in a walk is its violation. */

#include <cstring>
#include <map>
#include <optional>
#include <string>

#include <fmt/format.h>

#include "include/rados/librados.hpp"
#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw/cls_rgw_fsio_head_attrs.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"

namespace fsio_cluster {

/* the RGW and FSIO attribute names, as RGW and §2.7 give them */
constexpr std::string_view ID_TAG = "user.rgw.idtag";
constexpr std::string_view TAIL_TAG = "user.rgw.tail_tag";
constexpr std::string_view LINEAGE_TAG = "user.rgw.lineage_tag";
constexpr std::string_view MANIFEST = "user.rgw.manifest";
constexpr std::string_view OLH_INFO = "user.rgw.olh.info";
constexpr std::string_view OLH_PREFIX = "user.rgw.olh.";
constexpr std::string_view TAGS = "user.rgw.x-amz-tagging";
constexpr std::string_view FSIO_PREFIX = "user.rgw.fsio.";
constexpr std::string_view HDR = "user.rgw.fsio.hdr";
constexpr std::string_view OCNT = "user.rgw.fsio.ocnt";
constexpr std::string_view GEN = "user.rgw.fsio.gen";
constexpr std::string_view PM = "user.rgw.fsio.pm";
constexpr std::string_view REPLACED = "user.rgw.fsio.ra";

using attrs_t = std::map<std::string, ceph::buffer::list>;

/* an object as the cluster holds it, or as it should */
struct Obj {
  bool exists = false;
  std::string data;
  attrs_t attrs;
  /* the head's RADOS mtime, where a method reads it (fsio_setattrs);
   * else the cluster's own */
  std::optional<ceph::real_time> mtime;
};

inline std::string opens_name(uint64_t incarnation)
{
  return fmt::format("{}m.{:016x}", FSIO_PREFIX, incarnation);
}

inline ceph::buffer::list str_bl(const std::string& s)
{
  ceph::buffer::list bl;
  bl.append(s);
  return bl;
}

/* FSIO's records of a head, by §2.7's names */
inline attrs_t records_of(const cls_rgw_fsio_head& h)
{
  attrs_t m;
  if (h.hdr) {
    encode(*h.hdr, m[std::string(HDR)]);
  }
  for (const auto& [inc, o] : h.opens) {
    encode(o, m[opens_name(inc)]);
  }
  if (!h.replaced.empty()) {
    encode(h.replaced, m[std::string(REPLACED)]);	// §2.2
  }
  return m;
}

/* RGW_ATTR_OLH_INFO as RGW writes it, naming what the core head says:
 * the op layer decodes it (DECISIONS 2026-12-06) */
inline ceph::buffer::list olh_info(const std::string& instance, bool removed)
{
  RGWOLHInfo oi;
  oi.target.key.instance = instance;
  oi.removed = removed;
  ceph::buffer::list bl;
  encode(oi, bl);
  return bl;
}

/* RGW's part of a head:  its data stands in as the manifest token */
inline Obj rgw_part(bool exists, const std::string& id_tag,
		    const std::string& tail_tag,
		    const ceph::buffer::list& manifest, bool olh,
		    const std::string& olh_instance = {},
		    bool olh_removed = false)
{
  Obj o;
  o.exists = exists;
  if (!exists) {
    return o;
  }
  if (!id_tag.empty()) {
    o.data = manifest.to_str();
    o.attrs[std::string(ID_TAG)] = str_bl(id_tag);
  }
  if (!tail_tag.empty()) {
    o.attrs[std::string(TAIL_TAG)] = str_bl(tail_tag);
  }
  if (manifest.length()) {
    o.attrs[std::string(MANIFEST)] = manifest;
  }
  if (olh) {
    o.attrs[std::string(OLH_INFO)] = olh_info(olh_instance, olh_removed);
  }
  return o;
}

inline Obj head_obj(const cls_rgw_fsio_head& h)
{
  auto o = rgw_part(h.exists, h.id_tag, h.tail_tag, h.manifest, h.olh,
		    h.olh_instance, h.olh_removed);
  if (o.exists) {
    if (h.tags.length()) {
      o.attrs[std::string(TAGS)] = h.tags;
    }
    /* §3.5:  a lineage tag the tail tag does not carry (a create's) */
    if (h.lineage_tag && *h.lineage_tag != h.tail_tag) {
      o.attrs[std::string(LINEAGE_TAG)] = str_bl(*h.lineage_tag);
    }
    /* §3.5, §4.6:  the head's attributes as the CLS stores them, its S3
     * tags the head's own */
    auto a = h.attrs;
    a.tags = h.tags;
    for (auto& [k, v] : cls_rgw_fsio::store_head_attrs({}, a)) {
      if (v) {
	o.attrs[k] = std::move(*v);
      }
    }
    o.attrs.merge(records_of(h));
  }
  return o;
}

inline Obj instance_obj(const cls_rgw_fsio_instance_head& ih)
{
  auto o = rgw_part(ih.exists, ih.id_tag, ih.tail_tag, ih.manifest, false);
  if (o.exists && ih.ocnt) {
    encode(*ih.ocnt, o.attrs[std::string(OCNT)]);
  }
  /* stage 3:  the version's attributes as the CLS stores them, and the
   * displacement tag */
  if (o.exists) {
    for (auto& [k, v] : cls_rgw_fsio::store_head_attrs({}, ih.attrs)) {
      if (v) {
	o.attrs[k] = std::move(*v);
      }
    }
    if (ih.displaced_by) {
      o.attrs["user.rgw.fsio.displaced_by"] = str_bl(*ih.displaced_by);
    }
  }
  return o;
}

/* a result as -ENAME, or 0;  FSIO's own codes by number */
inline std::string err(int r)
{
  if (r >= 0) {
    return std::to_string(r);
  }
  if (const char* n = strerrorname_np(-r)) {
    return fmt::format("-{}", n);
  }
  return std::to_string(r);
}

inline std::string describe(const Obj& o)
{
  if (!o.exists) {
    return "absent";
  }
  std::string s = fmt::format("data '{}'", o.data);
  for (const auto& [k, v] : o.attrs) {
    s += fmt::format(", {} ({} bytes)", k, v.length());
  }
  return s;
}

/* the attributes both have, with different bytes:  each with both values
 * in hex, the cluster's first */
inline std::string differing(const Obj& got, const Obj& want)
{
  const auto hex = [](const ceph::buffer::list& bl) {
    std::string h;
    for (auto it = bl.begin(); it != bl.end(); ++it) {
      h += fmt::format("{:02x}", static_cast<uint8_t>(*it));
    }
    return h;
  };
  std::string s;
  for (const auto& [k, v] : got.attrs) {
    if (auto w = want.attrs.find(k); w != want.attrs.end() && !(w->second == v)) {
      s += fmt::format(";  {} differs:  cluster {}, core {}", k, hex(v),
		       hex(w->second));
    }
  }
  return s;
}

class Cluster {
  librados::Rados rados;
  librados::IoCtx io;
  std::optional<std::string> divergence;

  int read(const std::string& oid, Obj& o) {
    librados::ObjectReadOperation op;
    ceph::buffer::list data;
    int rd = 0, rx = 0;
    op.read(0, 0, &data, &rd);
    op.getxattrs(&o.attrs, &rx);
    int r = io.operate(oid, &op, nullptr);
    if (r == -ENOENT) {
      o = Obj{};
      return 0;
    }
    if (r < 0) {
      return r;
    }
    o.exists = true;
    o.data = data.to_str();
    return 0;
  }

  /* the object set to `o`:  removed, then created with o's data and
   * attributes */
  int write(const std::string& oid, const Obj& o) {
    librados::ObjectWriteOperation rm;
    rm.remove();
    int r = io.operate(oid, &rm);
    if (r < 0 && r != -ENOENT) {
      return r;
    }
    if (!o.exists) {
      return 0;
    }
    librados::ObjectWriteOperation w;
    w.create(true);
    if (o.mtime) {
      auto ts = ceph::real_clock::to_timespec(*o.mtime);
      w.mtime2(&ts);
    }
    if (!o.data.empty()) {
      w.write_full(str_bl(o.data));
    }
    for (const auto& [k, v] : o.attrs) {
      w.setxattr(k.c_str(), v);
    }
    return io.operate(oid, &w);
  }

  void diverge(std::string s) {
    if (!divergence) {
      divergence = std::move(s);
    }
  }

  /* the calls that succeeded on the cluster, by method (and replace
   * mode):  the tier's reach */
  std::map<std::string, uint64_t> calls;

public:
  bool on = false;
  std::string marker;            // per walk
  const std::string key = "k";

  int connect(const std::string& pool) {
    int r = rados.init(nullptr);
    if (r >= 0) {
      r = rados.conf_read_file(nullptr);
    }
    if (r >= 0) {
      r = rados.conf_parse_env(nullptr);
    }
    if (r >= 0) {
      r = rados.connect();
    }
    if (r < 0) {
      return r;
    }
    r = rados.ioctx_create(pool.c_str(), io);
    if (r == -ENOENT) {
      if ((r = rados.pool_create(pool.c_str())) < 0 && r != -EEXIST) {
	return r;
      }
      r = rados.ioctx_create(pool.c_str(), io);
    }
    on = r >= 0;
    return r;
  }

  /* each walk its own names:  <marker>_k, after §2.7's form */
  void begin_walk(uint64_t seed, uint64_t walk) {
    marker = fmt::format("fsiom.{:x}.{:x}.{:x}", getpid(), seed, walk);
    divergence.reset();
  }

  std::optional<std::string> take() {
    auto d = std::move(divergence);
    divergence.reset();
    return d;
  }

  std::string head_oid() const { return marker + "_" + key; }
  std::string instance_oid(const std::string& inst) const {
    return inst == "null" ? head_oid() :
      fmt::format("{}__:{}_{}", marker, inst, key);
  }

  /* one call:  the target set to `pre`, the clones the core made cleared
   * of any left from a call the model rolled back, the method sent with
   * RETURNVEC;  returns its result, its reply in `reply` */
  template <typename Method>
  int call(const std::string& oid, const Obj& pre,
	   const cls_rgw_fsio_effects& fx, const Method& method,
	   const ceph::buffer::list& in, ceph::buffer::list& reply,
	   std::optional<ceph::real_time> op_mtime = std::nullopt) {
    if (int r = write(oid, pre); r < 0) {
      diverge(fmt::format("cluster:  setting {} returned {}", oid, err(r)));
      return r;
    }
    for (const auto& c : fx.clones) {
      librados::IoCtx keyed;
      keyed.dup(io);
      keyed.locator_set_key(oid);
      keyed.remove(cls_rgw_fsio_clone_name(marker, c.role, c.r, oid));
    }
    librados::ObjectWriteOperation op;
    if (op_mtime) {
      auto ts = ceph::real_clock::to_timespec(*op_mtime);
      op.mtime2(&ts);
    }
    int rval = 0;
    auto inbl = in;                // librados's exec takes it non-const
    op.exec(method, inbl, &reply, &rval);
    call_start = now_ns();
    int r = io.operate(oid, &op, librados::OPERATION_RETURNVEC);
    call_end = now_ns();
    return r < 0 ? r : rval;
  }

  /* after a call:  its result, the object, and each clone */
  void check(const char* method, const std::string& oid, int r_core,
	     int r_cls, const Obj& pre, const Obj& want,
	     const cls_rgw_fsio_effects& fx, bool may_create = false) {
    if (r_cls == 0) {
      ++calls[method];
    }
    if (divergence) {
      return;
    }
    /* §2.2:  no method creates a head, except fsio_join for a writer's
     * create (Z24), which is compared as any call is;  each other returns
     * ENOENT on an absent one;  the core has no such check, and where the
     * oracle's head is absent its result has no counterpart:  RGW's PUT
     * makes no call there (state->exists), a gateway or the expirer gets
     * ENOENT */
    if (!pre.exists && !may_create) {
      Obj got;
      if (r_cls != -ENOENT) {
	diverge(fmt::format("cluster:  {} on the absent {} returned {}, not "
			    "-ENOENT", method, oid, err(r_cls)));
      } else if (read(oid, got) == 0 && got.exists) {
	diverge(fmt::format("cluster:  {} on the absent {} created it:  {}",
			    method, oid, describe(got)));
      }
      return;
    }
    if (r_core != r_cls) {
      /* §3, Z28:  the model sends every incarnation's calls from one
       * client, so the OSDs' origin check must be off */
      diverge(fmt::format("cluster:  {} on {} returned {};  the core returned "
			  "{}{}", method, oid, err(r_cls), err(r_core),
			  r_cls == -EPERM ? "  (is rgw_fsio_check_origin off on "
			  "the OSDs?)" : ""));
      return;
    }
    Obj got;
    if (int r = read(oid, got); r < 0) {
      diverge(fmt::format("cluster:  reading {} returned {}", oid, err(r)));
      return;
    }
    const Obj& expect = r_core < 0 ? pre : want;
    if (r_core == 0 && !olh_epoch_from_osd(method, got, expect)) {
      return;
    }
    if (got.exists != expect.exists || got.data != expect.data ||
	got.attrs != expect.attrs) {
      diverge(fmt::format("cluster:  after {} (returned {}), {} is {};  the "
			  "core says {}{}", method, err(r_core), oid, describe(got),
			  describe(expect), differing(got, expect)));
      return;
    }
    if (r_core < 0) {
      return;
    }
    librados::IoCtx keyed;
    keyed.dup(io);
    keyed.locator_set_key(oid);
    for (const auto& c : fx.clones) {
      const auto name = cls_rgw_fsio_clone_name(marker, c.role, c.r, oid);
      Obj want_clone;
      want_clone.exists = true;
      want_clone.data = pre.data;
      /* a clone drops FSIO's records, the manifest and refcount (§2.3,
       * §2.4) */
      for (const auto& [k, v] : pre.attrs) {
	if (!k.starts_with(FSIO_PREFIX) && k != MANIFEST && k != "refcount") {
	  want_clone.attrs[k] = v;
	}
      }
      if (c.role == 'G') {
	encode(c.record, want_clone.attrs[std::string(GEN)]);
      } else if (c.pm.length()) {
	want_clone.attrs[std::string(PM)] = c.pm;
      }
      Obj got_clone;
      librados::ObjectReadOperation op;
      ceph::buffer::list data;
      int rd = 0, rx = 0;
      op.read(0, 0, &data, &rd);
      op.getxattrs(&got_clone.attrs, &rx);
      int r = keyed.operate(name, &op, nullptr);
      got_clone.exists = r == 0;
      got_clone.data = data.to_str();
      if (r < 0) {
	got_clone.attrs.clear();
      }
      if (got_clone.exists != want_clone.exists ||
	  got_clone.data != want_clone.data ||
	  got_clone.attrs != want_clone.attrs) {
	diverge(fmt::format("cluster:  after {}, clone {} is {};  the core "
			    "says {}", method, name, describe(got_clone),
			    describe(want_clone)));
	return;
      }
    }
  }

  /* the client's clock around the last call:  vstart's OSDs share it */
  uint64_t call_start = 0, call_end = 0;
  static uint64_t now_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
      ceph::real_clock::now().time_since_epoch()).count();
  }
  bool in_call(uint64_t epoch) const {
    return epoch >= call_start && epoch <= call_end;
  }

  /* §4.2, X31:  fsio_leave and fsio_fenced_finalize record the OSD's time
   * as a publish's OLH epoch, where the model's core records its logical
   * one;  each entry whose epoch differs must hold one taken during the
   * call, and then takes the core's, so the rest compares exactly */
  bool olh_epoch_from_osd(const char* method, Obj& got, const Obj& expect) {
    if (std::string_view(method) != "fsio_leave" &&
	std::string_view(method) != "fsio_fenced_finalize") {
      return true;
    }
    auto g = got.attrs.find(std::string(HDR));
    auto e = expect.attrs.find(std::string(HDR));
    if (g == got.attrs.end() || e == expect.attrs.end()) {
      return true;
    }
    cls_rgw_fsio_hdr gh, eh;
    try {
      auto gi = g->second.cbegin();
      decode(gh, gi);
      auto ei = e->second.cbegin();
      decode(eh, ei);
    } catch (const ceph::buffer::error&) {
      return true;                 // the comparison reports it
    }
    for (auto& c : gh.chunk_sets) {
      const auto* w = eh.find(c.id);
      if (!c.publishing || !w || !w->publishing ||
	  c.publishing->olh_epoch == w->publishing->olh_epoch) {
	continue;
      }
      if (!in_call(c.publishing->olh_epoch)) {
	diverge(fmt::format("cluster:  after {}, {}'s OLH epoch {} is not "
			    "the OSD's time during the call [{}, {}]", method,
			    c.id.to_str(), c.publishing->olh_epoch, call_start,
			    call_end));
	return false;
      }
      c.publishing->olh_epoch = w->publishing->olh_epoch;
    }
    g->second.clear();
    encode(gh, g->second);
    return true;
  }

  /* a finer count of a call that succeeded, as fsio_replace_head's modes */
  void count(const std::string& what) {
    ++calls[what];
  }

  std::string reach() const {
    std::string s;
    for (const auto& [k, n] : calls) {
      s += fmt::format("  {:<44} {}\n", k, n);
    }
    return s;
  }

  void reply_mismatch(const char* method, const std::string& what) {
    diverge(fmt::format("cluster:  {}'s reply:  {}", method, what));
  }
};

} // namespace fsio_cluster
