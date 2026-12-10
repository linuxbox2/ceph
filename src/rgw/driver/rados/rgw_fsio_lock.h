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

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "include/function2.hpp"
#include "include/neorados/RADOS.hpp"
#include "cls/rgw/cls_rgw_fsio_ops.h"

class DoutPrefixProvider;

namespace rgw::fsio {

/* §6.2:  one file's mandatory locks, as this process last read them:  what
 * its I/O is checked against.  Shared by the file's handles in the process,
 * and made before the first of them joins.
 *
 * The copy may hold a lock since released, never lack one whose holder has
 * been told of it:  the record is read again before I/O is blocked, after
 * each join that finds a lock record, and at each gateway's MANDATORY.  A
 * read applies only if no read begun after it has.
 *
 * I/O is admitted, then checked;  confirm() answers once every I/O admitted
 * before the new copy has been released.  Nothing waits:  the last such
 * I/O's release answers */
class MandatoryLocks : public std::enable_shared_from_this<MandatoryLocks> {
public:
  using Reply = fu2::unique_function<void(int)>;

  MandatoryLocks(neorados::RADOS& rados, neorados::IOContext ioc,
		 std::string oid)
    : rados(rados), ioc(std::move(ioc)), oid(std::move(oid)) {}

  /* reads the record again;  a failed read leaves `unread`, and I/O reads
   * it before it goes on */
  int refresh();
  /* refresh(), without waiting, then `reply` once no I/O admitted before
   * it remains */
  void confirm(Reply reply);
  /* admits I/O that conflicts with no mandatory lock:  the value to
   * release() it with;  none, a conflict, the record just read */
  std::optional<uint32_t> admit(uint64_t incarnation, uint64_t open_id,
				lock_type access, uint64_t ofs,
				uint64_t length);
  void release(uint32_t slot);

private:
  neorados::RADOS& rados;
  const neorados::IOContext ioc;
  const std::string oid;

  std::atomic<bool> any{false};		// or unread:  the slow path
  std::atomic<uint64_t> begun{0};	// reads of the record, numbered
  std::mutex mtx;			// what follows, to `later`
  uint64_t applied = 0;
  bool unread = false;
  std::shared_ptr<const lock_table> table;
  /* confirm()'s:  those waiting for the I/O admitted in the slot before
   * the last turn, and those that came since */
  std::vector<Reply> waiting;
  std::vector<Reply> later;

  std::atomic<uint32_t> slot{0};
  std::atomic<bool> draining{false};
  std::array<std::atomic<uint64_t>, 2> admitted{};

  void apply(uint64_t n, int r, const ceph::buffer::list& bl);
  bool conflicts(uint64_t incarnation, uint64_t open_id, lock_type access,
		 uint64_t ofs, uint64_t length, bool* must_read);
  void drain(std::unique_lock<std::mutex>& l);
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
  std::shared_ptr<MandatoryLocks> mandatory_of(const neorados::IOContext& ioc,
					       const std::string& oid);
  /* a MANDATORY for `oid`:  nothing here has it open, 0 at once */
  void confirm_mandatory(const std::string& oid, MandatoryLocks::Reply reply);
  bool is_live(uint64_t incarnation) { return live(incarnation); }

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
