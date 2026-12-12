// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <cstdint>
#include <string>

#include <fmt/format.h>

#include "include/neorados/RADOS.hpp"

class DoutPrefixProvider;

namespace rgw::fsio {

/* FSIO_LOCKING_DESIGN.md §9 (R6, DECISIONS 2026-12-12):  a dead
 * incarnation's reclaim window:  the period its held lock state is kept
 * for its clients to reclaim.  At rest, one object per dead incarnation
 * still holding lock state, in the zone's control pool, keyed by the
 * incarnation so nothing maps an incarnation to its node;  one xattr, its
 * state and its runner;  every change asserts the object's version.
 * Opened (exclusively) by a live gateway that finds the incarnation dead;
 * taken over by its successor;  adopted when its runner dies;  ended by
 * its runner, whose end fails once anyone else has changed it */
enum class rw_state : uint8_t {
  OPEN = 1,         // run by a live gateway
  SUCCEEDED = 2,    // taken over by the incarnation's successor
  ENDED = 3,        // ended by its runner:  its rows dropped, or dropping
};

struct reclaim_window {
  rw_state state = rw_state::OPEN;
  uint64_t runner = 0;   // the incarnation running it, or the successor
};

inline std::string reclaim_window_oid(uint64_t incarnation)
{
  return fmt::format("fsio.reclaim_window.{}", incarnation);
}

/* the record and the object's version;  absent, -ENOENT */
int window_read(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		const neorados::IOContext& control, uint64_t incarnation,
		reclaim_window* w, uint64_t* ver);

/* OPEN under `runner`, made exclusively:  one already there, -EEXIST */
int window_open(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		const neorados::IOContext& control, uint64_t incarnation,
		uint64_t runner);

/* the successor's takeover:  SUCCEEDED under it, asserted against the
 * version read, made so if absent (a later open then fails);  ENDED
 * already, -ESTALE:  its rows are dropped, nothing to reclaim */
int window_take_over(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		     const neorados::IOContext& control, uint64_t incarnation,
		     uint64_t successor);

/* `w` written, asserting `ver`;  changed since, -ECANCELED */
int window_write(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		 const neorados::IOContext& control, uint64_t incarnation,
		 const reclaim_window& w, uint64_t ver);

/* removed;  absent, 0 */
int window_remove(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		  const neorados::IOContext& control, uint64_t incarnation);

} // namespace rgw::fsio
