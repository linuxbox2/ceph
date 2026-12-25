// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §4 (L5):  this gateway's writes of the lock
 * records of the heads its clients lock.  Every gateway writes its own
 * clients' rows.  Each file's record is kept as last read or written here,
 * and a call is planned from it and written against its version:  one
 * write, no read, while no other gateway writes the file.  Told the record
 * is no longer that version, it reads and plans again;  a conflict found
 * in a copy not read in the call is read again before it is answered.  A
 * write that shrinks a lock wakes the gateways the record lists as waiting
 * on another's. */

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <boost/container/flat_set.hpp>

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

/* a lock call decided:  what it writes, whether it answers a conflict
 * (and whether by queueing the request, the queue's last), and the queue
 * it leaves (none:  unchanged) */
struct LockPlanned {
  std::optional<cls_rgw_fsio_lockf_delta> delta;
  bool conflict = false;
  bool queued = false;
  /* a refused grant answers the call:  -EAGAIN, the conflict in the reply
   * (a lock without WAIT, granting nothing else) */
  bool refusal_answers = false;
  /* a refused grant queues the call (a lock with WAIT, granting nothing
   * else):  its plan queued behind the reply's conflicting lock, whose
   * owner the copy may lack, so its waiting write goes whatever the copy
   * says (`queue_unchecked`), the class checking the block */
  fu2::unique_function<LockPlanned(const lock_conflict&)> on_refusal;
  bool queue_unchecked = false;
  const lock_waits* waits = nullptr;
  /* §9 (R1):  incarnations presumed dead whose rows the delta removes
   * (the takeover's);  such a write goes alone, never merged */
  boost::container::flat_set<uint64_t> expired;
  /* R6's grace:  the dead incarnations a deny's or delegation's reclaim is
   * from (cls_rgw_fsio_lockf_op's) */
  boost::container::flat_set<uint64_t> reclaims_from;
  /* recovery core 1.3 (B6):  this gateway's handles whose requests the
   * delta carries (cls_rgw_fsio_lockf_op's);  one fenced, the write
   * returns FENCED */
  boost::container::flat_set<uint64_t> handles;
};
/* a plan's:  a conflict, -EAGAIN or queued */
LockPlanned planned(const lock_plan& p);
/* a lock call's plan, `q` from `incarnation`, made from the copy `rec`
 * into `p`.  A conflict there only with other gateways' locks is tried,
 * not read first (the write-up's §11):  without WAIT, the grant planned
 * from its own rows alone, the class's refusal answering it;  with WAIT,
 * its waiting write, the class listing it or answering not blocked */
LockPlanned plan_lock_call(const std::optional<cls_rgw_fsio_lockf>& rec,
			   const lock_waits& waits, const lock_request& q,
			   uint64_t incarnation, lock_plan* p);
/* §9 (R6):  the denies `its` names, each a dead incarnation's, removed for
 * their client's open reclaim.  Planned from the record as the write read
 * it (`conflict`), this gateway's kept releases applied:  never from a read
 * made before the call, whose denies may be gone since */
LockPlanned plan_deny_rebind(
  const std::optional<cls_rgw_fsio_lockf>& rec,
  fu2::function_view<bool(const cls_rgw_fsio_lockf&, const lock_deny&)> its);

class LockCoordinator {
public:
  /* `live`:  whether an incarnation is alive, presence's verdict */
  using Live = fu2::unique_function<bool(uint64_t incarnation)>;
  /* `lease`:  0 while this gateway's lease holds (§4.3), checked before
   * each write of the record;  none:  always held (a test's) */
  using Lease = fu2::unique_function<int(const DoutPrefixProvider*)>;
  /* a WAKE to `incarnation` for the head `oid`, with the releasing
   * write's delta;  none:  not sent (a test's) */
  using Wake = fu2::unique_function<void(const std::string& oid,
					 uint64_t incarnation,
					 const cls_rgw_fsio_lockf_delta& delta)>;

  /* this gateway's `incarnation` (recovery core step 2:  not its RADOS
   * client's id) */
  LockCoordinator(neorados::RADOS& rados, uint64_t incarnation, Live live,
		  Lease lease = {}, Wake send_wake = {})
    : rados(rados), incarnation(incarnation), live(std::move(live)),
      lease(std::move(lease)), send_wake(std::move(send_wake)) {}
  /* a test's:  its RADOS client as its incarnation */
  LockCoordinator(neorados::RADOS& rados, Live live, Lease lease = {},
		  Wake send_wake = {})
    : LockCoordinator(rados, rados.instance_id(), std::move(live),
		      std::move(lease), std::move(send_wake)) {}

  /* update() with the one delta, whatever the record (a test's) */
  int apply(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	    const std::string& oid, const std::string& marker,
	    const cls_rgw_fsio_lockf_delta& delta,
	    cls_rgw_fsio_lockf_ret* ret = nullptr);

  /* what `fn` plans from the record as kept here (none, absent) on the
   * head `oid` in `ioc`, the bucket's `marker`, applied to that record and
   * no other:  if another gateway wrote since, it is read again and `fn`
   * called again, so `fn` keeps only its last answer.  Serialized with
   * this gateway's other writes to the same file;  other files' go on.  A sequenced call, its number newer
   * than any before, so a resend after a lost reply applies nothing twice.
   * Nothing to write, nothing written (0).  -EBUSY:  contended, an
   * acquisition given up;  `releases` retries until it applies (each
   * -ESTALE another gateway's write applied).  `ret`:  the record as
   * left.  `done`, with the result, once, under the same mutex:  where
   * what the write decided is kept (the waiters, §5) */
  int update(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	     const std::string& oid, const std::string& marker,
	     fu2::function_view<LockPlanned(
	       const std::optional<cls_rgw_fsio_lockf>&)> fn,
	     bool releases = false, cls_rgw_fsio_lockf_ret* ret = nullptr,
	     fu2::function_view<void(int)> done = [](int) {});

  /* §4 (L5):  a WAKE for `oid`, or the re-check standing for a lost one:
   * its waiting requests checked again, granted or told.  With the
   * releasing write's `delta` (the write-up's §10, the narrow push), against
   * the copy with it applied;  a request still waiting is checked again
   * against the record read afresh.  With none, against the record read
   * afresh */
  int wake(const DoutPrefixProvider* dpp, const std::string& oid,
	   const cls_rgw_fsio_lockf_delta* delta = nullptr);
  /* for a test:  WAKEs sent, and received with nothing waiting */
  uint64_t wakes_sent() const { return wakes_sent_; }
  /* for a test:  merged writes, and the calls they carried */
  uint64_t merged_writes() const { return merged_writes_; }
  uint64_t merged_calls() const { return merged_calls_; }
  uint64_t wakes_idle() const { return wakes_idle_; }
  /* wake() for every file with a request waiting here, and each failed
   * release retried:  the periodic re-check */
  void recheck(const DoutPrefixProvider* dpp);
  /* this gateway rearms:  a copy is exact for its own rows only while
   * nobody else removes them, as others may from one presumed dead, so
   * each copy with rows of its is read again before it answers */
  void forget_copies();
  /* for a test:  the failed releases kept, over every file */
  size_t unreleased() const;
  /* whether this gateway may hold a row anywhere:  a file kept holding
   * one (never pruned), one not known, or a release still owed */
  bool holds_rows() const;
  /* for a test:  the next lock write fails with this error, unsent */
  std::atomic<int> inject_write_error{0};
  /* for a test:  the next lock write is sent, and its reply lost:  this
   * error in its place */
  std::atomic<int> inject_reply_lost{0};
  /* for a test:  the next read of a lock record fails with this error */
  std::atomic<int> inject_read_error{0};
  /* for a test:  the next mandatory grant reads who has the file open, as
   * after a reply that does not list them */
  std::atomic<bool> inject_opens_unlisted{false};

  /* §5, §7.2:  a queued lock request's callback:  at its grant, or,
   * `notify`, when it could be granted (nothing taken) */
  using Waiter = fu2::unique_function<void()>;
  /* the waiting requests of the head `oid` (a copy, to stage changes
   * on), kept again by set_waits().  Only within update()'s `fn` and
   * `done`, under the file's mutex */
  rgw::fsio::lock_waits waits_of(const std::string& oid) const;
  /* (k1), R4:  the head `oid`'s copy without the failed releases kept
   * (`fn` is given it with them applied), none if not known:  an unlock
   * finding its lock gone only through them is answered done.  Only
   * within update()'s `fn` */
  std::optional<rgw::fsio::lock_table> unkept_of(const std::string& oid) const;
  void set_waits(const std::string& oid, rgw::fsio::lock_waits w);
  /* every waiter by request id:  one added when its request is queued,
   * one taken back on its cancel */
  void add_waiter(uint64_t id, Waiter w);
  void erase_waiter(uint64_t id);
  /* a plan whose write applied, or had nothing to write:  its queue kept;
   * the callbacks of those it woke, to call with no lock held.  Within
   * `done` */
  std::vector<Waiter> take_granted(const std::string& oid, lock_plan& p);

  /* the head `oid`'s mandatory locks, one object while a handle holds it */
  std::shared_ptr<MandatoryLocks> mandatory_of(const neorados::IOContext& ioc,
					       const std::string& oid);
  /* a MANDATORY for `oid`:  nothing here has it open, 0 at once */
  void confirm_mandatory(const std::string& oid, MandatoryLocks::Reply reply);
  bool is_live(uint64_t incarnation) { return live(incarnation); }

  /* the head's record as stored;  none when absent */
  int read(const DoutPrefixProvider* dpp, const neorados::IOContext& ioc,
	   const std::string& oid, std::optional<cls_rgw_fsio_lockf>* out);
  /* for a test:  the records read so far */
  uint64_t reads() const { return reads_; }

private:
  /* one file's, under its own mutex:  a write to one file does not wait
   * for another's (tactic 4) */
  /* one call of update(), while it waits in a file's batch (tactic 4) */
  struct Call {
    fu2::function_view<LockPlanned(const std::optional<cls_rgw_fsio_lockf>&)> fn;
    bool releases = false;
    cls_rgw_fsio_lockf_ret* ret = nullptr;
    fu2::function_view<void(int)> done;
    int r = 0;
    bool finished = false;
    lock_set<uint64_t> tell;
    cls_rgw_fsio_lockf_delta applied;
  };
  struct File {
    std::mutex mtx;			// what follows
    /* a group commit:  one call writes at a time, the mutex released while
     * its write is out;  calls arriving meanwhile wait in `pending`, and
     * the writer takes them all as its next batch, in arrival order */
    bool writing = false;
    std::vector<Call*> pending;
    std::condition_variable cv;
    bool known = true;			// `rec` is the record as last written,
					// or read;  an entry made new:  absent
    std::optional<cls_rgw_fsio_lockf> rec;
    rgw::fsio::lock_waits waits;
    neorados::IOContext ioc;		// for a wake's write
    std::string marker;
    /* §9 (R2, DECISIONS 2026-12-11):  the removals of releases whose
     * write failed (applied or not, not known), oldest first;  (k1), R4:
     * carried ahead of the call in the file's next write, the periodic
     * re-check's if no call comes, and kept until a write carrying them
     * returns;  a removal of what is gone changes nothing, so carrying one
     * again is always safe.  In memory:  an abend leaves them to recovery,
     * whose window's end drops the rows no client reclaims */
    std::vector<cls_rgw_fsio_lockf_delta> unreleased;
    /* each one's handles, by position (B6):  one refused as fenced is
     * dropped, its rows the reclaim's or its window's end's */
    std::vector<boost::container::flat_set<uint64_t>> unreleased_handles;
    /* the incarnations presumed dead whose rows they remove (a drop's
     * `expired`), sent with every write carrying them:  a dead incarnation
     * stays dead, so the set never goes stale */
    boost::container::flat_set<uint64_t> unreleased_expired;
  };
  /* a failed release's removals, kept on its file */
  static void keep_unreleased(File& f, const cls_rgw_fsio_lockf_delta& d,
			  const boost::container::flat_set<uint64_t>& expired,
			  const boost::container::flat_set<uint64_t>& handles);
  /* B6:  a write carrying kept releases returned FENCED:  each sent alone,
   * one refused as fenced dropped, the rest kept or applied */
  void resend_unreleased(const DoutPrefixProvider* dpp,
			 const std::string& oid, File& f,
			 std::unique_lock<std::mutex>& l,
			 lock_set<uint64_t>* tell);

  neorados::RADOS& rados;
  const uint64_t incarnation;
  Live live;
  Lease lease;
  Wake send_wake;
  std::atomic<uint64_t> reads_{0};
  std::atomic<uint64_t> wakes_sent_{0}, wakes_idle_{0};
  std::atomic<uint64_t> merged_writes_{0}, merged_calls_{0};
  /* the writes' numbers:  one counter for every coordinator in the
   * process, so an incarnation's numbers only grow, whichever coordinator
   * object writes;  a file's writes, under its mutex, take them in order */
  static inline std::atomic<uint64_t> last_seq{0};
  /* the files with a record holding this gateway's rows, or its waiting
   * requests, or not known;  any other is believed absent, which a write
   * against it corrects.  The map under files_mtx, held only to look up;
   * each File under its own.  A file's mutex may be held while taking
   * files_mtx, never the reverse */
  mutable std::mutex files_mtx;
  std::map<std::string, std::shared_ptr<File>> files;	// by head oid
  std::mutex waiters_mtx;
  std::map<uint64_t, Waiter> waiters_;			// by request id
  /* this incarnation's next row (rows numbered per incarnation):  one
   * counter for every file, never lower than any record's for it -- only
   * this gateway advances that -- so a copy dropped or emptied never
   * numbers a row twice */
  std::atomic<uint64_t> next_row_n{1};

  std::shared_ptr<File> file_of(const std::string& oid);

  /* a batch:  merged into one write when every call's plan allows, else
   * one at a time */
  void run(const DoutPrefixProvider* dpp, const std::string& oid, File& f,
	   std::unique_lock<std::mutex>& l, std::vector<Call*>& batch);
  bool merged(const DoutPrefixProvider* dpp, const std::string& oid,
	      File& f, std::unique_lock<std::mutex>& l,
	      std::vector<Call*>& batch);
  int write(const DoutPrefixProvider* dpp, const std::string& oid, File& f,
	    std::unique_lock<std::mutex>& l,
	    fu2::function_view<LockPlanned(
	      const std::optional<cls_rgw_fsio_lockf>&)> fn,
	    bool releases, cls_rgw_fsio_lockf_ret* ret,
	    lock_set<uint64_t>* tell, cls_rgw_fsio_lockf_delta* applied);
  /* the incarnations with `oid` open, from its head */
  int open_incarnations(const DoutPrefixProvider* dpp,
			const neorados::IOContext& ioc, const std::string& oid,
			lock_set<uint64_t>* out);
  std::mutex mandatory_mtx;
  std::map<std::string, std::weak_ptr<MandatoryLocks>> mandatory;	// by head oid
};

/* presence's verdict, from the liveness objects (FSIO_RADOS_DESIGN.md
 * §4.3):  the incarnations whose RADOS client, as their keys in
 * fsio.incarnations record it, watches any of fsio.live.0 .. n-1 */
int live_incarnations(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
		      const neorados::IOContext& control_ioc, int n,
		      boost::container::flat_set<uint64_t>* out);

} // namespace rgw::fsio
