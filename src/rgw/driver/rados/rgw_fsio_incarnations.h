// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "common/ceph_time.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "include/neorados/RADOS.hpp"

class DoutPrefixProvider;

namespace rgw::fsio {

/* R6 (DECISIONS 2026-12-13):  the FSIO incarnations not yet declared dead, one
 * omap object in the zone's control pool, a key per incarnation
 * (cls_rgw_fsio_incarnation_key()).  An incarnation adds its key as FSIO
 * starts, before it serves anything;  an orderly stop holding no lock
 * state removes it;  the end of a dead incarnation's reclaim window, or
 * its successor's grace, removes it.  So the expirer finds every dead incarnation, listed between its
 * passes or not, and a reclaim reads its candidates by name */
inline const std::string incarnations_oid = "fsio.incarnations";

/* a key's value:  when it started, and its node (rgw_fsio_node_id;  empty,
 * none), whose record a window's end removes it from;  its rearms, what
 * ends it, and its reclaim window, the class's (fsio_inc_*) */
using incarnation_record = cls_rgw_fsio_incarnation;

/* a new incarnation (recovery core step 2;  DECISIONS 2026-12-23):  its
 * key added with `rec`, its id the class's next, returned in
 * `incarnation`;  the sequence started at a random point if there is none */
int incarnation_create(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		       const neorados::IOContext& control,
		       const incarnation_record& rec, uint64_t* incarnation);

/* adds `incarnation`'s key as given, the object made if absent:  a key
 * not from the sequence, a test's */
int incarnation_add(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		    const neorados::IOContext& control, uint64_t incarnation,
		    const incarnation_record& rec);

/* removes `incarnation`'s key;  absent, 0 */
int incarnation_remove(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		       const neorados::IOContext& control, uint64_t incarnation);

/* every key, as read;  no object, none */
int incarnations_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control,
		      std::map<uint64_t, incarnation_record>* incs);

/* `incarnation`'s key;  none, -ENOENT:  it has been declared dead */
int incarnation_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		     const neorados::IOContext& control, uint64_t incarnation,
		     incarnation_record* rec);

/* `incarnation` rearms, watching again and not serving yet:  ends decided
 * before fail, and a peer's open window over it goes.  `declared`:  another
 * has declared it dead, or is declaring it, and it is not to serve;  so
 * too with no key, -ENOENT */
int incarnation_rearm(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control, uint64_t incarnation,
		      std::optional<cls_rgw_fsio_declared_by>* declared);

/* R6 (DECISIONS 2026-12-12, 2026-12-19):  the reclaim window of a dead
 * `incarnation`, in its key.  Each changes the key only as `rec`, read
 * before, has it (the class's fsio_inc_*):  changed since, -ECANCELED;  no
 * key, -ENOENT */

/* opened by `runner`, which read `rec` and then listed the live without
 * it;  one there already, -EEXIST */
int window_open(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		const neorados::IOContext& control, uint64_t incarnation,
		const incarnation_record& rec, uint64_t runner);

/* taken over by its successor as it starts, or made so, and declared_by
 * recorded:  the incarnation never serves again.  ENDED already, -ESTALE */
int window_succeed(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		   const neorados::IOContext& control, uint64_t incarnation,
		   uint64_t successor);

/* its runner dead, run by `runner`;  an ENDED one, to finish its drops */
int window_adopt(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		 const neorados::IOContext& control, uint64_t incarnation,
		 const incarnation_record& rec, uint64_t runner);

/* declared dead by its `runner`, with declared_by, and its window ended,
 * before anything is dropped;  `rec` as that leaves it */
int window_end(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	       const neorados::IOContext& control, uint64_t incarnation,
	       incarnation_record* rec, uint64_t runner);

/* its drops made:  the key removed, the window with it;  rearmed since,
 * the window alone */
int window_remove(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		  const neorados::IOContext& control, uint64_t incarnation,
		  const incarnation_record& rec, uint64_t runner);

} // namespace rgw::fsio
