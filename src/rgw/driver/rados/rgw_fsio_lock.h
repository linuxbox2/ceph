// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §4:  this gateway as coordinator of record for
 * the heads it writes lock records on.  Each write starts from a read of
 * the record:  its own claim is written under;  a claimant presence
 * reports dead is deposed (§4.1:  only on presence's verdict);  a live
 * one's is -EBUSY, the coordinator unavailable (design §7.3, (g1)).  Told
 * the record is no longer the one it read, it starts again.  Forwarding to a live coordinator comes with multi-gateway
 * operation;  on one gateway the only other claimant is its own dead
 * earlier incarnation. */

#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "include/function2.hpp"
#include "include/neorados/RADOS.hpp"
#include "cls/rgw/cls_rgw_fsio_ops.h"

class DoutPrefixProvider;

namespace rgw::fsio {

/* §6.2:  one file's mandatory locks, as this process last wrote or read
 * them:  what its I/O is checked against.  Shared by the file's handles in
 * the process */
class MandatoryLocks {
  std::atomic<bool> any{false};
  mutable std::mutex mtx;
  std::shared_ptr<const lock_table> table;
public:
  void set(const lock_table& t) {
    auto n = t.has_mandatory() ? std::make_shared<const lock_table>(t) : nullptr;
    std::lock_guard l{mtx};
    table = std::move(n);
    any.store(table != nullptr, std::memory_order_release);
  }
  bool conflicts(uint64_t incarnation, uint64_t open_id, lock_type access,
		 uint64_t ofs, uint64_t length) const {
    if (!any.load(std::memory_order_acquire)) {
      return false;
    }
    std::shared_ptr<const lock_table> t;
    {
      std::lock_guard l{mtx};
      t = table;
    }
    return t && t->io_conflict(incarnation, open_id, access, ofs, length);
  }
};

class LockCoordinator {
public:
  /* `live`:  whether an incarnation is alive, presence's verdict */
  using Live = fu2::unique_function<bool(uint64_t incarnation)>;
  /* `lease`:  0 while this gateway's lease holds (§4.3), checked before
   * each write of the record;  none:  always held (a test's) */
  using Lease = fu2::unique_function<int(const DoutPrefixProvider*)>;

  LockCoordinator(neorados::RADOS& rados, Live live, Lease lease = {})
    : rados(rados), live(std::move(live)), lease(std::move(lease)) {}

  /* update() with the one delta, whatever the record (a test's) */
  int apply(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	    const std::string& oid, const std::string& marker,
	    const cls_rgw_fsio_lockf_delta& delta,
	    cls_rgw_fsio_lockf_ret* ret = nullptr);

  /* the delta `fn` makes from the record as read (none, absent) on the
   * head `oid` in `ioc`, the bucket's `marker`, applied to that record and
   * no other:  if another coordinator wrote since, it is read again and
   * `fn` called again, so `fn` keeps only its last answer.  Serialized
   * with every other write of this coordinator.  A sequenced call, its
   * number newer than any before, so a resend after a lost reply applies
   * nothing twice.  `fn` returning no delta, nothing written (0).  -EBUSY:
   * a live coordinator holds the record.  `ret`:  the record as left.
   * `done`, with the result, once, under the same mutex:  where what the
   * write decided is kept (the waiters, §5) */
  int update(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	     const std::string& oid, const std::string& marker,
	     fu2::function_view<std::optional<cls_rgw_fsio_lockf_delta>(
	       const std::optional<cls_rgw_fsio_lockf>&)> fn,
	     cls_rgw_fsio_lockf_ret* ret = nullptr,
	     fu2::function_view<void(int)> done = [](int) {});

  /* §5, §7.2:  a queued lock request's callback:  at its grant, or,
   * `notify`, when it could be granted (nothing taken) */
  using Waiter = fu2::unique_function<void()>;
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

  /* the head `oid`'s mandatory locks, one object while a handle holds it */
  std::shared_ptr<MandatoryLocks> mandatory_of(const std::string& oid) {
    std::lock_guard l{mandatory_mtx};
    std::erase_if(mandatory, [](const auto& m) { return m.second.expired(); });
    auto& w = mandatory[oid];
    auto m = w.lock();
    if (!m) {
      m = std::make_shared<MandatoryLocks>();
      w = m;
    }
    return m;
  }
  /* the table a lock call left, or read */
  void set_mandatory(const std::string& oid, const lock_table& t) {
    std::shared_ptr<MandatoryLocks> m;
    {
      std::lock_guard l{mandatory_mtx};
      if (auto i = mandatory.find(oid); i != mandatory.end()) {
	m = i->second.lock();
      }
    }
    if (m) {
      m->set(t);
    }
  }

  /* the head's record as stored;  none when absent */
  int read(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	   const std::string& oid, std::optional<cls_rgw_fsio_lockf>* out);

private:
  neorados::RADOS& rados;
  Live live;
  Lease lease;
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
  std::mutex mandatory_mtx;
  std::map<std::string, std::weak_ptr<MandatoryLocks>> mandatory;	// by head oid
};

/* presence's verdict, from the liveness objects (FSIO_RADOS_DESIGN.md
 * §4.3):  the incarnations watching any of fsio.live.0 .. n-1 */
int live_incarnations(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control_ioc, int n,
		      std::set<uint64_t>* out);

} // namespace rgw::fsio
