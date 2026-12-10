// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §4:  this gateway as coordinator of record for
 * the heads it writes lock records on.  It caches each head's claim
 * epoch and sends fsio_lockf under it.  Told the claim is stale, it reads
 * the record:  its own claim at another epoch is taken up;  a claimant
 * presence reports dead is deposed (§4.1:  only on presence's verdict);
 * a live one's is -EBUSY, the coordinator unavailable (design §7.3,
 * (g1)).  Forwarding to a live coordinator comes with multi-gateway
 * operation;  on one gateway the only other claimant is its own dead
 * earlier incarnation. */

#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "include/function2.hpp"
#include "include/neorados/RADOS.hpp"
#include "cls/rgw/cls_rgw_fsio_ops.h"

class DoutPrefixProvider;

namespace rgw::fsio {

class LockCoordinator {
public:
  /* `live`:  whether an incarnation is alive, presence's verdict */
  using Live = fu2::unique_function<bool(uint64_t incarnation)>;
  /* `lease`:  0 while this gateway's lease holds (§4.3), checked before
   * each write of the record;  none:  always held (a test's) */
  using Lease = fu2::unique_function<int(const DoutPrefixProvider*)>;

  LockCoordinator(neorados::RADOS& rados, Live live, Lease lease = {})
    : rados(rados), live(std::move(live)), lease(std::move(lease)) {}

  /* the delta on the head `oid` in `ioc`, the bucket's `marker`;  `ret`
   * the record as left.  -EBUSY:  a live coordinator holds it.  A
   * sequenced call:  serialized with every other write of this
   * coordinator, its number newer than any it used before and the same
   * across its own retries, so a resend after a lost reply applies
   * nothing twice */
  int apply(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	    const std::string& oid, const std::string& marker,
	    const cls_rgw_fsio_lockf_delta& delta,
	    cls_rgw_fsio_lockf_ret* ret = nullptr);

  /* the delta `fn` makes from the record as read (none, absent),
   * applied:  a read and an apply under one mutex, so two writes from
   * this process do not choose the same row;  `fn` returning no delta,
   * nothing written (0).  `done`, with the result, under the same mutex:
   * where what the write decided is kept (the waiters, §5) */
  int update(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	     const std::string& oid, const std::string& marker,
	     fu2::function_view<std::optional<cls_rgw_fsio_lockf_delta>(
	       const std::optional<cls_rgw_fsio_lockf>&)> fn,
	     cls_rgw_fsio_lockf_ret* ret = nullptr,
	     fu2::function_view<void(int)> done = [](int) {});

  /* §5, §7.2:  a queued lock request's client and its callback:  at its
   * grant, or, `notify`, when it could be granted (nothing taken) */
  struct Waiter {
    rgw::fsio::lock_client client;
    fu2::unique_function<void()> granted;
    bool notify = false;
  };
  /* the waiting requests of the head `oid` (a copy, to stage changes
   * on), kept again by set_waits();  every waiter by request id.  Only
   * within update()'s `fn` and `done`, under its mutex */
  rgw::fsio::lock_waits waits_of(const std::string& oid) const {
    auto i = waits.find(oid);
    return i == waits.end() ? rgw::fsio::lock_waits{} : i->second;
  }
  void set_waits(const std::string& oid, rgw::fsio::lock_waits w) {
    if (w.empty()) {
      waits.erase(oid);
    } else {
      waits[oid] = std::move(w);
    }
  }
  std::map<uint64_t, Waiter>& waiters() { return waiters_; }

  /* the head's record as stored;  none when absent */
  int read(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	   const std::string& oid, std::optional<cls_rgw_fsio_lockf>* out);

  /* for a test:  the epoch cached for `oid` */
  std::optional<uint64_t> cached(const std::string& oid);

private:
  neorados::RADOS& rados;
  Live live;
  Lease lease;
  std::mutex mtx;
  std::map<std::string, uint64_t> epochs;	// by head oid
  std::mutex update_mtx;			// every write's
  /* the writes' numbers:  one counter for every coordinator in the
   * process, so the numbers under any claim -- one incarnation's, and an
   * incarnation is one process's -- only grow, whichever coordinator
   * object writes.  One coordinator per incarnation orders its writes
   * (update_mtx);  two writing one file at once would not be ordered */
  static inline std::atomic<uint64_t> last_seq{0};
  /* under update_mtx */
  std::map<std::string, rgw::fsio::lock_waits> waits;	// by head oid
  std::map<uint64_t, Waiter> waiters_;			// by request id

  int apply_locked(const DoutPrefixProvider* dpp,
		   const neorados::IOContext& ioc, const std::string& oid,
		   const std::string& marker,
		   const cls_rgw_fsio_lockf_delta& delta,
		   cls_rgw_fsio_lockf_ret* ret);
};

/* presence's verdict, from the liveness objects (FSIO_RADOS_DESIGN.md
 * §4.3):  the incarnations watching any of fsio.live.0 .. n-1 */
int live_incarnations(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control_ioc, int n,
		      std::set<uint64_t>* out);

} // namespace rgw::fsio
