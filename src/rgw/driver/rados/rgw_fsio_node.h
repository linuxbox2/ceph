// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <cstdint>
#include <string>

#include <boost/container/flat_set.hpp>
#include <fmt/format.h>

#include "include/neorados/RADOS.hpp"

class DoutPrefixProvider;

namespace rgw::fsio {

/* FSIO_LOCKING_DESIGN.md §9 (R2, DECISIONS 2026-12-11):  a node's record,
 * in the zone's control pool:  the node's incarnations whose lock state is
 * not yet swept.  A gateway with a node id (rgw_fsio_node_id) joins it as
 * FSIO starts, finding its predecessors there;  an incarnation leaves it
 * once swept.  Each change is guarded by the object's version, so two
 * changes never lose each other's.  Nothing is dropped for a predecessor
 * the watcher listing does not show dead, so two gateways misconfigured
 * with one node id harm nothing */
inline std::string node_oid(const std::string& node)
{
  return fmt::format("fsio.node.{}", node);
}

/* adds `incarnation` to `node`'s record, made if absent;  `predecessors`,
 * the incarnations it listed before */
int node_join(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	      const neorados::IOContext& control, const std::string& node,
	      uint64_t incarnation,
	      boost::container::flat_set<uint64_t>* predecessors);

/* removes `incarnation` from `node`'s record:  swept;  absent, 0 */
int node_swept(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	       const neorados::IOContext& control, const std::string& node,
	       uint64_t incarnation);

/* the record's incarnations, as read;  absent, none */
int node_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	      const neorados::IOContext& control, const std::string& node,
	      boost::container::flat_set<uint64_t>* incarnations);

} // namespace rgw::fsio
