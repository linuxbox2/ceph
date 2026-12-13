// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "common/ceph_time.h"
#include "include/encoding.h"
#include "include/neorados/RADOS.hpp"

class DoutPrefixProvider;

namespace rgw::fsio {

/* R6 (DECISIONS 2026-12-13):  the FSIO incarnations not yet ended, one
 * omap object in the zone's control pool, a key per incarnation (16 hex
 * digits).  An incarnation adds its key as FSIO starts, before it serves
 * anything;  an orderly stop holding no lock state removes it;  the end of
 * a dead incarnation's reclaim window, or its successor's grace, removes
 * it.  So the expirer finds every dead incarnation, listed between its
 * passes or not, and a reclaim reads its candidates by name */
inline const std::string incarnations_oid = "fsio.incarnations";

/* a key's value:  when it started, and its node (rgw_fsio_node_id;  empty,
 * none), whose record a window's end removes it from */
struct incarnation_record {
  ceph::real_time started;
  std::string node;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(started, bl);
    encode(node, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(started, bl);
    decode(node, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(incarnation_record)

/* adds `incarnation`'s key, the object made if absent */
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

} // namespace rgw::fsio
