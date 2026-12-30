// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <array>
#include <atomic>
#include <limits>
#include <cstdint>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "acconfig.h"
#include "common/ceph_mutex.h"
#include "common/ceph_time.h"
#include "include/function2.hpp"
#include "include/neorados/RADOS.hpp"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "cls/rgw/cls_rgw_fsio_types.h"
#include "rgw_fsio_geometry.h"
#include "rgw_sal.h"

namespace rgw::fsio { class MandatoryLocks; class LockCoordinator; struct LockPlanned; }

namespace rgw::sal {

class RadosBucket;

/* FSIO_RADOS_DESIGN.md §7, A.7:  RADOS's FSIO subinterface, for one
 * bucket */
class RadosFSIODriver : public FSIODriver {
  RadosStore* store;
  RadosBucket* bucket;
public:
  uint64_t origin = 0;		// the librgw mount, for notifications
public:
  RadosFSIODriver(RadosStore* store, RadosBucket* bucket)
    : store(store), bucket(bucket) {}
  void set_origin(uint64_t mount) override { origin = mount; }
  int reclaim_open(const DoutPrefixProvider* dpp, const rgw_obj_key& key,
		   const Object::FSIOObject::LockClient& client,
		   const std::string& owner, bool writer,
		   bc::flat_map<uint64_t, uint64_t>* from,
		   bc::flat_set<uint64_t>* recorded, bool* delegated) override;
  int client_delegated(const DoutPrefixProvider* dpp, const rgw_obj_key& key,
		       const Object::FSIOObject::LockClient& client,
		       bool writer) override;
  int retire_client_open(const DoutPrefixProvider* dpp,
			 const rgw_obj_key& key,
			 const Object::FSIOObject::LockClient& client,
			 const std::string& owner,
			 const bc::flat_set<uint64_t>& incs) override;
  void client_open(const DoutPrefixProvider* dpp, const rgw_obj_key& key,
		   const Object::FSIOObject::LockClient& client,
		   const std::string& owner, bool add) override;
  int reclaim_hold(const DoutPrefixProvider* dpp,
		   const rgw_obj_key& key, bool removal) override;
  Object::FSIOResult open(const DoutPrefixProvider* dpp,
			  const rgw_obj_key& key, uint32_t flags,
			  const Object::FSIOCreateSpec* spec,
			  const rgw_owner* writer,
			  const Object::FSIOReclaim* reclaim) override;
  int stat_view(const DoutPrefixProvider* dpp, const rgw_obj_key& key,
		struct stat* st, Attrs* attrs, FSIOView* view,
		uint32_t flags) override;
  /* the change in the attribute core's terms, an explicit mtime's set
   * time the gateway's (§4.6);  unversioned file heads only */
  int setattrs(const DoutPrefixProvider* dpp, const rgw_obj_key& key,
	       const FSIOAttrSet& set, const std::set<std::string>& remove,
	       const struct rgw_call_ctx* ctx, FSIOView& guard,
	       struct stat* st_out, uint64_t* change_out,
	       uint32_t flags) override;
  void entries_changed(const DoutPrefixProvider* dpp,
		       const std::string& dir) override;
  std::unique_ptr<Object::FSIOObject> renamer(
    const DoutPrefixProvider* dpp, const rgw_obj_key& key) override;
  int rename_destination(const DoutPrefixProvider* dpp, const rgw_obj_key& key,
			 FSIORenameCopy* copy) override;
};

class RadosStore;

/* FSIO_RADOS_DESIGN.md:  one handle's FSIO view of an object on RADOS.
 * The head's records name it by {incarnation, handle} (§2.2, Z4);  every
 * sequenced call it makes carries the next of its sequence numbers (§3,
 * Z22).  In a versioned bucket the head is the OLH, and the handle counts
 * itself on the instance it binds (§2.5).  Built a step at a time
 * (FSIO_RADOS_WORK_PLAN.md, Phase 3, the driver):  the open, then reads
 * and writes, the close, the publish;  an operation not built yet returns
 * -ENOTSUP. */
class RadosFSIOObject : public Object::FSIOObject {
public:
  RadosFSIOObject(RadosStore* store, const RGWBucketInfo& info,
		  rgw_obj_key key, std::string head_oid,
		  neorados::IOContext head_ioc, cls_rgw_fsio_handle h)
    : store(store), info(info), key(std::move(key)),
      head_oid(std::move(head_oid)), head_ioc(std::move(head_ioc)), h(h) {}
  ~RadosFSIOObject() override;

  /* §3.1, §4.1, §4.3:  the open hints, the instance's open count in a
   * versioned bucket, then fsio_join as a reader or a writer;  a writer is
   * bound to the generation it joined, its shadow built at its first data
   * write (ensure_constructed()), a create's at once */
  int open(const DoutPrefixProvider* dpp, bool writer,
	   const rgw_owner* identity = nullptr);
  /* §3.1 step 0, Z24:  before open(), a create-open's mode
   * (cls_rgw_fsio::create_mode) and what its create sets:  the attribute
   * clone's attributes, and the file's mtime */
  void set_create(uint8_t mode, const Object::FSIOCreateSpec* spec);

  /* §2.7:  a writer open reads its shadow, otherwise the bound content;
   * short at the size;  a missing shadow chunk inside it reads as zeros
   * (Z11), a missing published one fails */
  int preadv(const struct iovec* iov, int iovcnt, uint64_t ofs,
	     uint64_t* bytes_read, uint32_t flags) override;
  /* §2.7, §3.7:  into the shadow's chunks, each reserved first and each
   * write carrying the chunk write fence's check;  one that meets the
   * fence goes on in the shadow a finalize moved its writer to, once it
   * is ready (follow_finalize_move()), else returns -EIO */
  int pwritev(const struct iovec* iov, int iovcnt, uint64_t ofs,
	      uint64_t* bytes_written, uint32_t flags) override;
  std::optional<FSIOWritten> written(const std::string& session) const override;
  /* the recovery core 2.2:  NFS's barrier (COMMIT, a stable write's
   * fsync, and from librgw an unlock, a downgrade, a delegation's return):
   * the record updated with what this handle has written */
  int commit(const DoutPrefixProvider* dpp, uint32_t flags) override {
    return record_barrier(dpp);
  }
  /* §3.6:  an unlinked generation's shadow still publishes, last writer
   * wins:  only local state, of which the handle keeps none to drop */
  int discard(const DoutPrefixProvider* dpp, uint32_t flags) override {
    return 0;
  }
  /* §3.1:  a reader's handle joins as a writer too */
  /* §3.5 item 6:  a writer open records its identity at its join;  a
   * later one with another identity replaces it (fsio_writer_identity) */
  int begin_write(const DoutPrefixProvider* dpp, uint32_t flags,
		  const rgw_owner* writer = nullptr) override;
  void set_reclaim(const Object::FSIOReclaim* r) override {
    reclaim = r ? std::optional<Object::FSIOReclaim>(*r) : std::nullopt;
  }
  /* §9 (R6):  the open reclaim its joins are for */
  std::optional<Object::FSIOReclaim> reclaim;
  int begin_create(const DoutPrefixProvider* dpp, bool excl,
		   const rgw_owner* writer,
		   const Object::FSIOCreateSpec* spec) override;
  int revalidate(const DoutPrefixProvider* dpp, uint32_t flags) override;
  /* §4.7 rule 6:  a writer before its first write */
  bool before_first_write() const override {
    return writing && !constructed;
  }
  std::optional<FSIOPublished> last_publish() const override {
    std::lock_guard l{state_lock};
    return published;
  }
  void set_origin(uint64_t mount) override { origin = mount; }
  bool writes_session(const std::string& session) const override {
    auto s = write_session.load(std::memory_order_acquire);
    return s && std::find(s->begin(), s->end(), session) != s->end();
  }
  /* §3.4:  the record's barrier, then fsio_leave as writer;  the last
   * writer's freezes the shadow, which the publish (plan, driver step 8)
   * completes;  until it lands the freeze is released and -ENOTSUP */
  int end_write(const DoutPrefixProvider* dpp, uint32_t flags) override;
  /* §3.4:  fsio_leave, the instance's count, then the open hints go;
   * the lost-reply rule and the drain's GC chain are the close's step
   * (plan, driver step 7) */
  int close(const DoutPrefixProvider* dpp, uint32_t flags) override;
  int deleg(const DoutPrefixProvider* dpp, const LockClient& client,
	    uint32_t type) override;
  /* FSIO_LOCKING_DESIGN.md §6.3:  passed to fsio_construct */
  void set_write_delegated(bool d) override { write_delegated = d; }
  std::atomic<bool> write_delegated{false};
  /* FSIO_LOCKING_DESIGN.md §5, §7.2:  byte-range locks through the
   * coordinator;  its waiters, granted in the write that unblocks them */
  int lock(const DoutPrefixProvider* dpp, const LockOwner& o, uint8_t type,
	   const rgw::fsio::lock_range& r, uint64_t wait_id, bool notify,
	   LockGranted granted, rgw::fsio::lock_conflict* conflict) override;
  int unlock(const DoutPrefixProvider* dpp, const LockOwner& o,
	     const rgw::fsio::lock_range& r) override;
  int lock_test(const DoutPrefixProvider* dpp, const LockOwner& o,
		uint8_t type, const rgw::fsio::lock_range& r,
		rgw::fsio::lock_conflict* conflict) override;
  int lock_cancel(const DoutPrefixProvider* dpp, uint64_t wait_id) override;
  int lock_release(const DoutPrefixProvider* dpp, uint64_t open_id) override;
  std::optional<uint32_t> io_admit(uint64_t open_id, uint8_t access,
				   uint64_t ofs, uint64_t length) override;
  void io_release(uint32_t admitted) override;
  int share(const DoutPrefixProvider* dpp, const LockClient& client,
	    uint64_t open_id, uint8_t deny, const std::string& owner,
	    const rgw::sal::Object::FSIOReclaim* reclaim = nullptr) override;
  /* §7.5:  the writer joins for the global open, past DENY_WRITE */
  bool bypass_deny_write = false;
  /* §6.1:  the bucket's objects are to be encrypted, which a publish does
   * not do:  a write open returns -ENXIO */
  bool must_encrypt = false;
  /* §6:  the delegations of other gateways' clients its open conflicts
   * with, recalled */
  void recall_conflicting(const DoutPrefixProvider* dpp, bool writer);
  /* the same of a record read:  whether any was recalled */
  bool recall_conflicting(const DoutPrefixProvider* dpp,
			  const rgw::fsio::lock_table& t, bool writer);
  /* §2.7:  the size and mtime this handle sees:  a reader its content's,
   * a writer its shadow's as it knows them, rebased first when a
   * sequenced call's reply was lost (§3.3) */
  int fstat(struct stat* st, uint32_t flags) override;
  int stat_view(const DoutPrefixProvider* dpp, struct stat* st, Attrs* attrs,
		FSIOView* view, uint32_t flags) override;
  /* D3:  held bindings, of published content, unversioned;  -ENOTSUP for
   * a reader on a shadow or in a versioned bucket */
  int hold(const DoutPrefixProvider* dpp, BindingId* id) override;
  int merge(const DoutPrefixProvider* dpp, BindingId id) override;
  int release(const DoutPrefixProvider* dpp, BindingId id) override;
  int preadv_held(BindingId id, const struct iovec* iov, int iovcnt,
		  uint64_t ofs, uint64_t* bytes_read, uint32_t flags) override;
  int fstat_held(BindingId id, struct stat* st, uint32_t flags) override;
  /* §3.3:  the chunks first, each with the chunk write fence's check,
   * then fsio_truncate */
  int ftruncate(const DoutPrefixProvider* dpp, uint64_t size,
		uint32_t flags) override;
  /* §7, A.1:  the attribute calls act on the object, not the session:
   * the head's, exact values (§4.6, R9);  the name-by-name setters user
   * metadata only.  FSIO's own records, under user.rgw.fsio., are neither
   * shown nor set (-EINVAL) */
  int fgetattr(const DoutPrefixProvider* dpp, const std::string& name,
	       buffer::list& dest, uint32_t flags) override;
  int fsetattr(const DoutPrefixProvider* dpp, const std::string& name,
	       const buffer::list& val, uint32_t flags) override;
  int fgetattrs(const DoutPrefixProvider* dpp, Attrs& attrs,
		uint32_t flags) override;
  int fsetattrs(const DoutPrefixProvider* dpp, Attrs& attrs,
		uint32_t flags) override;
  int fremovexattr(const DoutPrefixProvider* dpp, const std::string& name,
		   uint32_t flags) override;
  int fsetattrs(const DoutPrefixProvider* dpp, const FSIOAttrSet& set,
		const std::set<std::string>& remove,
		const struct rgw_call_ctx* ctx, FSIOView& guard,
		struct stat* st_out, uint64_t* change_out,
		uint32_t flags) override;

  const cls_rgw_fsio_handle& handle() const { return h; }
  const cls_rgw_fsio_id& bound() const { return cs; }
  const cls_rgw_fsio_id& writing_to() const { return wcs; }
  /* §4.1:  the first data write's:  fsio_construct, retried while the
   * current shadow is being built, then the clones the reply names and
   * fsio_ready;  the handle's reader then follows its shadow.  Public for
   * the harness, which builds a shadow without a write */
  int ensure_constructed(const DoutPrefixProvider* dpp,
			 std::optional<uint64_t> offset = std::nullopt);
  /* the version it counts itself on;  empty when unversioned, or the null
   * version */
  const std::string& instance() const { return inst; }
  const std::string& instance_oid() const { return inst_oid; }
  /* where the bound content's inline head segment is read from, once an
   * overwrite or a rewrite moved it */
  const std::optional<std::string>& moved_segment() const { return seg_moved; }

  /* the shadow's chunk holding ofs, as named on RADOS */
  rgw_raw_obj shadow_chunk(uint64_t ofs) const;
  /* test only:  the publish's head write applied, its reply treated as
   * lost, so the publish decides as the expirer would (§4.2, W21) */
  void lose_publish_reply(bool on) { lose_reply = on; }
  /* test only:  the versioned instance write's reply lost:  1 after it
   * applied, 2 without sending it;  the publish decides from the
   * instance head (§4.2) */
  void lose_instance_reply(int how) { lose_instance = how; }
  /* test only:  the next n reads of its shadow head return -EIO, as if
   * unreadable, so a publish fails before its instance write (W10) */
  void fail_attr_read(int n = 1) { fail_attrs = n; }
  /* test only:  a fenced finalize's reads of the shadow head get no reply */
  void lose_attr_reads() { lose_attrs = true; }
  /* test only:  called between the instance write and the link (Z34) */
  void after_instance_write(fu2::unique_function<void()> f) {
    instance_written = std::move(f);
  }
  /* test only:  called between the link and fsio_publish (§3.1 step 4) */
  void after_link(fu2::unique_function<void()> f) { linked = std::move(f); }
  /* test only:  called by each binding change once it holds its Quiesce
   * (§4.7 open question 4) */
  void on_quiesced(fu2::unique_function<void()> f) { quiesce_hook = std::move(f); }
  /* test only:  called by a fenced finalize once its call has removed the
   * dead writers' opens, before it fences a chunk (§3.7) */
  void on_finalizing(fu2::unique_function<void()> f) { finalize_hook = std::move(f); }
  /* test only:  the next n ops on chunks of its next fenced finalize fail with
   * EIO, not sent */
  void fail_finalize_ops(int n) { fail_chunk_ops = n; }
  /* test only:  called by each record update once it has landed, its result
   * not yet taken */
  void on_recording(fu2::unique_function<void()> f) { record_hook = std::move(f); }
  /* test only:  as a publish that failed gives its claim up, its release of
   * the shadow, not sent, and its read of the head after fail with EIO */
  void fail_release_of_claim() { fail_release = true; }
  /* test only:  the next n reads of a version that tell whether its publish
   * wrote it fail with EIO, any handle's */
  static inline std::atomic<int> fail_version_reads{0};
  /* the most bytes of a manifest its holes may take (a test sets it less) */
  static inline std::atomic<size_t> holes_max_bytes{16 * 1024};
  /* for a test:  the last publish's count of stripes its source had and its
   * shadow did not, with no truncate on record (Scan::lost) */
  uint64_t lost_stripes() const { return n_lost; }
  /* §4.3 (DECISIONS 2026-12-08;  self-expiry, increment 2;  step 10):
   * the FSIO expirer's pass over `target`'s hints, through the expirer's
   * own handle 0 (§3.7) for the hint's head, which this object is made
   * with:  every call is the expirer's, naming `target` in `expired`.
   * The pass over its own incarnation, while it rearms, is not
   * lease-checked;  an expirer for another incarnation is.  `live`:  the
   * target is alive (a hand-off's uncompleted publish, §4.3, 8j):  it is
   * named in no `expired`, and only what the pass itself took is its.
   * `graced`:  its grace has elapsed (§4.3 rule 3);  before it, the steps
   * a late op of a zombie would race wait, and its hints stay */
  void set_expiring(uint64_t target, bool live = false, bool graced = true,
		    uint64_t last_handle = cls_rgw_fsio_expired::EVERY);
  /* a open hint on the head:  fsio_expire for the incarnation (its
   * opens expired, its publishes in flight taken over), every drained
   * chunk set sent and forgotten, then its kept sequence numbers dropped
   * (steps 1, 5, 6;  grace has passed, the rearm waited it).  `cleared`:
   * the head holds none of its state now, so its hint may go;  a shadow
   * it still holds (a writer that constructed) is step 5's fenced
   * finalize, increment 3, and keeps the hint.  Before grace:  steps 1,
   * 2 and 5;  step 3's abandon and step 6 wait, and the hint stays */
  int expire_own_head(const DoutPrefixProvider* dpp, bool* cleared);
  /* the head's lock table, as read;  empty if none */
  int lock_record(const DoutPrefixProvider* dpp, rgw::fsio::lock_table* t);
  /* §9, R (DECISIONS 2026-12-11, 2026-12-12, 2026-12-28):  `target`,
   * declared dead:  its rows no client can reclaim and its waiting listing
   * removed, by a write naming it dead;  `all`, every row of its,
   * delegations included (grace's or its window's end) */
  int drop_dead_locks(const DoutPrefixProvider* dpp, bool all = false);
  /* R6's grace, (g-a) (DECISIONS 2026-12-17):  `target`'s reclaim window
   * (or its successor's grace) has ended:  the open access held for its
   * clients' reclaims goes, by an expire naming it */
  int end_held(const DoutPrefixProvider* dpp);
  /* `target` has no reclaim window to come:  the pass ends the access
   * held for it, which an expiry after its window's end left */
  void set_window_over() {
    target_window_over = true;
  }
  /* `target` has been declared dead (its key gone, or declared_by in it):
   * it never serves again, so its ready shadows are the pass's to publish
   * (FSIO invariant 18) */
  void set_declared() {
    target_declared = true;
  }
  /* §9 (R3, R6, (B′)):  an open reclaim of `client`'s open-owner `owner`
   * (RadosFSIODriver::reclaim_open) */
  int reclaim_open(const DoutPrefixProvider* dpp, const LockClient& client,
		   const std::string& owner, bool writer,
		   bc::flat_map<uint64_t, uint64_t>* from,
		   bc::flat_set<uint64_t>* recorded, bool* delegated);
  /* R6 (M2):  -EBUSY while the head holds a row a client can reclaim, of
   * a dead incarnation whose reclaim window has not ended (none yet
   * included).  `removal`
   * (§6.3):  -EAGAIN, the delegations recalled, while a live gateway's
   * client holds one */
  int reclaim_hold(const DoutPrefixProvider* dpp, bool removal);
  /* inflight/fsio-rename.md P-3.1-3.3, P-3.6 */
  int rename_hold(const DoutPrefixProvider* dpp) override;
  int rename_release(const DoutPrefixProvider* dpp) override;
  void rename_unlink(FSIORenameUnlink* u) const override;
  /* §4.2 item 5:  whether a publish of `size` bytes would exceed the
   * bucket's or its owner's quota */
  bool quota_exceeded(const DoutPrefixProvider* dpp, uint64_t size);
  /* §9 (R6, DECISIONS 2026-12-12):  of the incarnations `cands` names,
   * those whose state a reclaim here may rebind:  this gateway's
   * predecessors, and those with an OPEN reclaim window (or one this
   * gateway took over).  One still listed, or dead with no window yet:
   * -EBUSY, reclaimed again later.  Ended, or another's successor's:  left
   * out */
  int reclaim_authority(const DoutPrefixProvider* dpp,
			const bc::flat_set<uint64_t>& cands,
			bc::flat_set<uint64_t>* auth);
  /* a open hint on an instance head:  fsio_ocnt_expire for the
   * incarnation, and what drained sent and forgotten (H2) */
  /* drop_dead_readers() on the version `instance`, for the FSIO expirer */
  int look_at_readers(const DoutPrefixProvider* dpp, const std::string& instance);
  int expire_own_instance(const DoutPrefixProvider* dpp,
			  const std::string& instance);
  /* §3.7 (DECISIONS 2026-12-08;  increment 3):  the fenced finalize of
   * `from`, a shadow whose writers, or whose publisher, were this
   * incarnation's:  fsio_fenced_finalize, then every chunk in its extent
   * fenced (an absent one a fenced hole) and recloned to the finalize's
   * new shadow, its shadow head with it, a window of them at once.  Then
   * the new shadow published;  or, live writers moved to it, made
   * ready, for the last one's close to publish (§4.3a 1.6a).  A chunk whose op
   * fails is tried again;  one not done within rgw_fsio_reclaim_window is
   * recorded, so that they do not wait, and the next pass goes on.
   * CONFLICT from the call:  not this pass's to finalize (the call rechecks
   * every condition, W5), 0 */
  int finalize_own(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& from,
		   const std::string& aborted = {});
  /* the attributes of a version's head, by which its publish is judged
   * written or not */
  boost::system::error_code read_version(
    const std::string& oid, const neorados::IOContext& ioc,
    boost::container::flat_map<std::string, ceph::buffer::list>* attrs);
  /* §4.2 (increment 3b):  this incarnation's versioned publish of `from`,
   * taken over by the pass's expire, resolved by its instance head's
   * claim:  still its token, aborted then finalized;  aborted already,
   * finalized;  written (an ID tag), completed:  linked under the validity
   * fence, fsio_publish with `complete`;  neither, written then removed,
   * fsio_publish with `complete` and no link */
  int resolve_own(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& from);
  /* the pass's handle bound to `cs`, as its writer was:  versioned, to the
   * version it was built from (its shadow's `base`), beside which its
   * clones are placed;  its shadow head read (`pm` its pseudo-
   * manifest) and its geometry made from it */
  int bind_shadow(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& cs,
		  std::string* aoid, neorados::IOContext* aioc,
		  ceph::buffer::list* pm,
		  std::optional<ceph::mono_time> until = std::nullopt);
  /* §4.3 (increment 3b):  this incarnation's publish hint, after the pass:
   * on an instance head, W9's cases;  on a head, the leaf clone's (W21,
   * Z2).  `drop`:  the hint may go */
  int resolve_publish_hint(const DoutPrefixProvider* dpp,
			   const cls_rgw_fsio_hint& hint, bool* drop);
  /* §3.8 steps 3-4 (increment 4):  a constructing shadow this incarnation
   * drew, its grace passed:  its GC entries, then the second fsio_expire
   * with `clear` (A29 rechecks the constructor), then what drained */
  int abandon_own(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& cs,
		  const std::vector<cls_rgw_fsio_run>& extent,
		  const std::string& base);
  /* §4.3, 8j (increment 4):  an uncompleted-publish hint this incarnation
   * left:  the shadow gone or published, the hint goes;  retired and
   * drained, drained;  publishing under this incarnation, resolved or
   * finalized;  ready with no writer, taken (fsio_expire's `uncompleted`,
   * with a claim when versioned) and published as it is */
  int resolve_uncompleted(const DoutPrefixProvider* dpp,
			  const cls_rgw_fsio_hint& hint, bool* drop);
  /* test only:  the instance its last placeholder was for */
  const std::string& placed_instance() const { return placed; }
  /* test only:  the next n publish calls (a head or instance write, a
   * link, the versioned fsio_replace_head) return ERR_BUSY_RESHARDING
   * without being sent (W13) */
  void busy_publish_calls(int n) { busy_calls = n; }
  /* test only:  the retargets its versioned links made, and whether a
   * written, unlinked publish is kept for the next end_write() (W10;
   * DECISIONS 2026-12-08, the validity fence) */
  int retarget_count() const { return retargets; }
  bool linking_kept() const { return linking.has_value(); }
  /* test only:  called on each try of the publish's head write, after
   * its read of the tags it evaluated, which it is given, and before the
   * write, so a test can write the tags in between (C1) */
  void after_tags_read(fu2::unique_function<void(const ceph::buffer::list&)> f) {
    tags_read = std::move(f);
  }
  /* test only:  each sequenced call sent twice with one sequence number,
   * the second reply kept, as the Objecter's resend past the PG log's
   * dup window returns it (Z22) */
  void send_sequenced_twice(bool on) { twice = on; }

  /* the fsio_extend calls this handle has made */
  uint64_t extends() const { return n_extends; }
  /* plan 9g:  where a write session's time goes;  timed only when built
   * WITH_RGW_FSIO_PHASES.  construct excludes its ready, write its
   * extend, when reported */
  enum class Phase : uint8_t { hint_in, join, construct, ready, extend,
			       write, attrs, report, leave, pub_hint, prepare,
			       head_write, cleanup, hint_out, n };
  static const char* phase_name(Phase p);
  struct Phases {
    std::array<ceph::timespan, size_t(Phase::n)> t{};
    std::array<uint32_t, size_t(Phase::n)> calls{};
    uint32_t busy = 0;			// fsio_join BUSY replies
    ceph::timespan slept{};		// its backoff sleeps
    uint32_t publish_retries = 0;	// head writes retried
  };
  /* nullopt when built without the option */
  std::optional<Phases> phases() const;
  /* test only:  ops sent to the index shard (§4.3) */
  uint64_t hint_ops() const { return n_hint_ops; }
  /* test only:  reads of the shadow head (plan 9g) */
  uint64_t clone_reads() const { return n_clone_reads; }
  /* test only:  write ops sent to chunks (§4.5) */
  uint64_t chunk_writes() const { return n_chunk_writes; }

private:
  /* an object's head as a guard reads it:  its ID tag, its tail tag, its
   * manifest, the head object's own size (inline data), the object's
   * size, its mtime */
  struct Source {
    std::string oid;		// the head it was read from, or the instance's
    ceph::buffer::list id_tag;
    ceph::buffer::list tail_tag;
    ceph::buffer::list manifest;
    uint64_t head_size = 0;
    uint64_t size = 0;
    ceph::real_time mtime;
    /* §3.5:  its content's lineage tag (user.rgw.lineage_tag, else the
     * tail tag);  versioned, a session's parent (stage 3) */
    std::optional<std::string> lineage_tag;
    /* stage 4:  its NFS identity, as the class would load it */
    cls_rgw_fsio_identity identity;
    /* §6.1, §6.2:  why it is not served, if it is not:  compressed or
     * encrypted, a Swift large-object manifest, a cloud-tiered stub */
    const char* declined = nullptr;
    /* recovery core 1.2:  the other incarnations with an opens record on
     * it, as read */
    boost::container::flat_set<uint64_t> incarnations;
  };
  int read_source(const DoutPrefixProvider* dpp, const std::string& oid,
		  const neorados::IOContext& ioc, Source* src);
  /* Z24:  a created name's layout:  a random tail prefix, the
   * placement's stripe size, head size 0 and object size 0 (§3.1 step 7) */
  int fresh_layout(const DoutPrefixProvider* dpp, ceph::buffer::list* pm);
  /* Z24:  a created head's shadow:  its shadow head written here,
   * the fresh layout as its pseudo-manifest, then fsio_ready */
  int construct_created(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& id);
  /* Z24:  joined a created head, whose first publish lists it (§4.4,
   * A.5);  other gateways see it grow by its record (the recovery core
   * 2.4) */
  bool created_head = false;
  /* §2.4:  a shadow's pseudo-manifest, from its shadow head */
  int shadow_pm(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& id,
		ceph::buffer::list* pm);
  /* DECISIONS 2026-12-22, W4 row 8:  the pseudo-manifest and the record
   * in one read of the shadow head, where it is named by the head;  *rr
   * the record's result, -ENOENT none yet */
  int shadow_head_read(const DoutPrefixProvider* dpp,
		       const cls_rgw_fsio_id& id, ceph::buffer::list* pm,
		       cls_rgw_fsio_record* rec, int* rr);
  /* the OLH as the versioned join's guard reads it (§3.1) */
  struct Olh {
    std::string instance;
    ceph::buffer::list id_tag;
    ceph::buffer::list ver;
    bool removed = false;	// a delete marker is current (§4.1, 8i)
    /* recovery core 1.2:  the other incarnations with an opens record on
     * the OLH head, as read */
    boost::container::flat_set<uint64_t> incarnations;
  };
  /* 0 and the OLH, `removed` for a delete marker;  -ENOENT when the head
   * is no OLH */
  int read_olh(const DoutPrefixProvider* dpp, Olh* olh);
  /* §2.5, §4.3:  the open hint on the instance head, then ocnt_add;
   * and the reverse */
  int ocnt_add(const DoutPrefixProvider* dpp);
  int ocnt_remove(const DoutPrefixProvider* dpp);
  /* §4.1 step 1:  the content this handle counted itself for, deferred by a
   * rewrite or removal since:  its record in the count's deferred list */
  int find_deferred(const DoutPrefixProvider* dpp, cls_rgw_fsio_replaced* rec);
  /* §3.1:  the guard, then fsio_join, in one op, retried while an S3
   * write or a relink lands in between */
  int join(const DoutPrefixProvider* dpp, bool writer, Source* src,
	   FSIOGeometry* g, cls_rgw_fsio_join_ret* ret);
  /* §4.1:  versioned, the instance head's clone first;  then every chunk
   * but the head's cloned to f(anchor, id), then fsio_ready */
  int construct(const DoutPrefixProvider* dpp, const Source& src,
		const cls_rgw_fsio_id& id);
  /* §4.1, F5:  a deferred generation's shadow:  the leaf clone f(head, r)
   * cloned into its shadow head, its record's manifest the
   * pseudo-manifest, then its chunks and fsio_ready */
  int construct_deferred(const DoutPrefixProvider* dpp,
			 const cls_rgw_fsio_id& r, const cls_rgw_fsio_id& id,
			 Source* src);
  /* §3.4, fsio_rebind:  its reader follows its own shadow, so the head
   * knows which chunk set each open reads */
  int follow_own_shadow(const DoutPrefixProvider* dpp);
  /* §3.4, S1 (a):  a writer that never wrote, moved since into a shadow
   * another writer of its generation built:  that shadow adopted as its
   * own, its layout from the shadow head */
  int adopt_shadow(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& id);
  /* §4.7 rule 6 (2026-12-05):  a write open before its first write
   * follows the view as a new open would, its reader with it
   * (fsio_rejoin);  the caller holds the quiesce */
  int rejoin(const DoutPrefixProvider* dpp);
  /* every chunk of g's source but skip_oid, its head's, cloned to
   * f(anchor, id);  runs, the source's chunks less its holes (§2.7) */
  int clone_chunks(const DoutPrefixProvider* dpp, const FSIOGeometry& g,
		   const std::string& skip_oid, const cls_rgw_fsio_id& id,
		   std::vector<cls_rgw_fsio_run>* runs);
  /* `src`'s geometry, to be read or built from:  -ENXIO when it is not
   * served (§6.1, §6.2), or as make_geometry() */
  int source_geometry(const DoutPrefixProvider* dpp, const Source& src,
		      FSIOGeometry* g);
  /* the geometry of a manifest (§2.7);  -ENXIO when it has none (§6.2) */
  int make_geometry(const DoutPrefixProvider* dpp,
		    const ceph::buffer::list& manifest, FSIOGeometry* g);

  /* §3.7:  the chunk at index is in a run this writer knows is reserved,
   * or fsio_extend reserves ahead to cover it */
  int reserve(const DoutPrefixProvider* dpp, uint64_t index);
  void know(const std::vector<cls_rgw_fsio_run>& runs);

  /* a pool's IOContext, cached, keyed with the object's locator */
  int ioc_for(const DoutPrefixProvider* dpp, const rgw_raw_obj& raw,
	      neorados::IOContext* ioc);
  /* len bytes at off in chunk c of the content (no id) or the shadow;  the
   * inline head segment of the bound content guarded by its ID tag, and
   * read from where an overwrite or a rewrite moved it once it fails */
  /* D3:  published content a held binding's readers keep:  its chunk
   * set, geometry, head segment and where it moved, and its mtime */
  struct Content {
    cls_rgw_fsio_id cs;
    FSIOGeometry geo;
    std::string seg_oid;
    ceph::buffer::list seg_tag;
    std::optional<std::string> seg_moved;
    ceph::real_time mtime;
  };
  /* the read of iov at ofs from the shadow or published content g, short
   * at end;  a held binding's content, or the view's (null).  A
   * shadow's chunk a finalize has fenced:  ECANCELED, unless `fenced_too` */
  int read_from(const DoutPrefixProvider* dpp, const struct iovec* iov,
		int iovcnt, uint64_t ofs, uint64_t* bytes_read, bool shadow,
		const FSIOGeometry& g, uint64_t end, Content* held,
		bool fenced_too = false);
  /* §3.7:  a read of shadow `was` met a finalize's fence.  `fenced_too`:  it
   * is the session's still, and read as it is;  else the handle has moved */
  int read_refused(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& was,
		   bool* fenced_too);
  int read_piece(const DoutPrefixProvider* dpp, const FSIOChunk& c,
		 bool shadow, uint64_t off, uint64_t len,
		 ceph::buffer::list* bl, Content* held = nullptr);
  /* §3.4 steps 2-3:  a drained chunk set's GC entry, then fsio_forget,
   * and the same for any holder that hands back, then for every other
   * drained chunk set the header shows */
  int drain(const DoutPrefixProvider* dpp, cls_rgw_fsio_id id);
  /* §2.5:  a drained instance count's deferred contents, then
   * fsio_ocnt_forget, any failure of which counts as done */
  int drain_count(const DoutPrefixProvider* dpp);
  /* recovery core 1.2 (2026-12-30):  content of the instance joined left to the
   * readers in its open count:  those of a gateway declared dead, or with no key,
   * taken out, and the content sent to GC once none remains */
  int drop_dead_readers(const DoutPrefixProvider* dpp);
  /* §4.2 steps 1-5:  the last writer's publish of the shadow its leave
   * froze */
  int publish(const DoutPrefixProvider* dpp);
  /* §4.2 steps 2-3, §3.5:  what either publish writes:  the size, the
   * manifest, the attribute set with its ACL and ETag, the clone's tags,
   * the owner, the sync policy */
  struct Prepared {
    RGWObjManifest m;
    /* versioned (A.5):  the displaced version's RADOS mtime, read after
     * step 3a, while its tag holds off every change to it */
    ceph::real_time displaced_mtime;
    uint64_t size = 0;
    std::map<std::string, ceph::buffer::list> attrs;
    ceph::buffer::list clone_tags;
    std::optional<std::string> parent_lineage_tag;	// the shadow's (§3.5)
    /* stage 3 (§4.2 step 3a):  the publishing identity */
    std::string publisher;
    std::optional<ceph::real_time> last_write;
    /* the session's record named this handle its only recorder (A.5;
     * DECISIONS 2026-12-22, W4 row 3) */
    bool sole_recorder = false;
    /* the bucket index OLH entry's current version as step 3a read it:
     * the link's expectation (§4.2) */
    std::optional<rgw_bucket_olh_current> expect;
    RGWAccessControlPolicy policy;
    rgw_owner bowner;
    RGWBucketSyncPolicyHandlerRef sync;
    ceph::real_time mtime;
    /* versioned:  the publish's `expired`, add_declared_kept_readers() */
    cls_rgw_fsio_expired declared;
  };
  int prepare_publish(const DoutPrefixProvider* dpp, Prepared* p);
  /* §3.5, C1:  PENDING when the sync policy exports the object with the
   * tags it will keep */
  int replication_status(const DoutPrefixProvider* dpp, const Prepared& p,
			 const ceph::buffer::list& tags,
			 std::map<std::string, ceph::buffer::list>* attrs);
  /* §3.5:  the publish hint naming the leaf clone f(head, r) */
  int publish_hint(const DoutPrefixProvider* dpp, bool add,
		   const cls_rgw_fsio_id& r);
  /* §2.3:  the content replaced under the leaf clone f(head, r):  its
   * tail to GC from the clone's record, then the clone */
  int collect_leaf(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& r);
  /* §2.7:  the size from the chunks:  the highest existing chunk in the
   * shadow's extent that is not a fenced hole */
  struct Scan {
    uint64_t size = 0;
    RGWObjHoles holes;		// below it, the stripes with no chunk
    /* chunks to make whole:  found short of their stripe's end, though not
     * the last */
    std::vector<FSIOChunk> cut;
    /* the holes wholly within the extent, where alone a chunk may be made */
    std::vector<RGWObjHoles::hole> inside;
    uint64_t lost = 0;		// holes the source had a chunk at
    /* the recovery core 2.3:  chunks a truncate emptied, past the end or
     * holes below it, which no manifest names:  removed with the publish */
    std::vector<FSIOChunk> emptied;
  };
  int scan_chunks(const DoutPrefixProvider* dpp, Scan* scan);
  /* the manifest's record of them too large:  the shortest of `inside` to be
   * chunks of no data, added to `cut` */
  void fill_holes(const DoutPrefixProvider* dpp, Scan* scan);
  /* each a whole stripe, made if absent;  nothing is written */
  int make_whole(const DoutPrefixProvider* dpp,
		 const std::vector<FSIOChunk>& chunks);

  /* §4.1, W15:  a shadow's chunks and shadow head to GC;  in a
   * versioned bucket its clones are beside `base`, the version it was
   * built from (§2.2) */
  int collect_shadow(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& id,
		     const std::vector<cls_rgw_fsio_run>& extent,
		     const ceph::buffer::list* pm = nullptr,
		     const std::string& base = {});
  /* §3.4, W15:  a construction that failed:  its clones to GC, then
   * fsio_leave as writer, which abandons the shadow */
  int abandon(const DoutPrefixProvider* dpp, const Source& src);
  /* §3, Z22:  after a lost reply, whether the head still holds this
   * handle's opens it gave up, or its last sequence number alone */
  int keeps_hint(const DoutPrefixProvider* dpp, bool* keep);
  /* fsio_leave of cs in a role, through sequenced() */
  int leave(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& cs,
	    bool writer, cls_rgw_fsio_leave_ret* ret,
	    const cls_rgw_fsio_intent* intent = nullptr, bool handoff = false,
	    bool discard = false, bool kept = false,
	    const cls_rgw_fsio_expired* expired = nullptr);
  /* §4.1, C8 (b):  the kept binding checked against the head:  `live`
   * while its shadow is unpublished;  else ended (end_kept()) */
  int check_kept(const DoutPrefixProvider* dpp, bool* live);
  /* its kept-leave:  the count given up, or the sequence number its
   * publish left;  the open hint then goes if the handle holds
   * nothing else */
  int end_kept(const DoutPrefixProvider* dpp);
  /* after a writer leave's lost reply:  the kept binding from the record */
  void kept_from_record(const DoutPrefixProvider* dpp);
  /* §4.2, 8j:  a close whose publish could not complete hands it off:
   * the uncompleted-publish hint, then the hand-off leave;  the handle
   * then holds nothing of the write */
  int handoff(const DoutPrefixProvider* dpp);
  /* §4.3 (DECISIONS 2026-12-08):  its versioned publish taken over
   * (CONFLICT), the expirer's now:  its session ends as after a hand-off,
   * and its own hints go;  its records went with the takeover's expiry */
  void publish_taken_over(const DoutPrefixProvider* dpp,
  		    const std::string& instance);

  /* §4.2 (DECISIONS 2026-12-07):  a completed publish's Journal-mode
   * logging record, from what it published, else its object as read */
  void log_publish(const DoutPrefixProvider* dpp, const std::string& instance,
		   const Prepared* p);
  /* §4.2, versioned:  an instance head's object, by its instance */
  int instance_obj(const std::string& instance, std::string* oid,
		   neorados::IOContext* ioc);
  /* §2.7, §4.3:  a hint on an instance head, for `who` */
  int instance_hint(const DoutPrefixProvider* dpp, bool add,
		    cls_rgw_fsio_hint_kind kind, const std::string& instance,
		    const cls_rgw_fsio_handle& who);
  /* §4.2 step 3:  the handles with readers bound to a shadow;  and the
   * publish's `expired`, add_declared_kept_readers() */
  int shadow_readers(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& cs,
		     bc::flat_set<cls_rgw_fsio_handle>* readers,
		     cls_rgw_fsio_expired* declared);
  /* §4.2 step 1:  an instance id and a token, the publish hint naming the
   * instance head, and its placeholder holding the claim */
  int place(const DoutPrefixProvider* dpp, cls_rgw_fsio_intent* intent);
  /* the placeholder deleted while its claim is `claim`, then the hint */
  void unplace(const DoutPrefixProvider* dpp, const cls_rgw_fsio_intent& intent,
	       const std::string& claim);
  /* §4.2 steps 3-6:  the versioned publish of the shadow the leave froze
   * under `intent`, linked at `epoch` */
  int publish_versioned(const DoutPrefixProvider* dpp,
			const cls_rgw_fsio_intent& intent, uint64_t epoch);
  /* §4.2 steps 5-6:  the link at `epoch` and fsio_publish;  kept in
   * `linking`, with the publish's attributes, for the next end_write()
   * when either does not complete.  Every link expects the version the
   * attributes were derived from still current, and retargets otherwise
   * while its epoch would make it current;  BUSY once `until` passes
   * (DECISIONS 2026-12-08, the validity fence) */
  int complete_versioned(const DoutPrefixProvider* dpp,
			 const cls_rgw_fsio_intent& intent, uint64_t epoch,
			 ceph::mono_time until, Prepared& p,
			 ceph::buffer::list& tags);
  /* stage 3 (§4.2 step 3a):  the displacement tag on the version `inst`
   * a publish displaces -- with a new ID tag, guarded on the one read, BUSY
   * if another publish's is there (G6) -- and its removal */
  int displace(const DoutPrefixProvider* dpp,
	       const cls_rgw_fsio_intent& intent, const std::string& inst);
  void undisplace(const DoutPrefixProvider* dpp,
		  const cls_rgw_fsio_intent& intent, const std::string& inst);
  /* the bucket index OLH entry's current version, if it has one */
  std::optional<rgw_bucket_olh_current> olh_current(
    const DoutPrefixProvider* dpp);
  /* stage 3 (§4.2 step 3a):  the link's expectation read after the tag,
   * which must name the version the attributes are read from:  naming
   * another (a version linked or removed since the leave recorded it), the
   * record and the tag move to that one (G2), as a retarget's do */
  int settle_displaced(const DoutPrefixProvider* dpp,
		       cls_rgw_fsio_intent& intent, Prepared* p, bool* tagged);
  /* stage 3 (§4.2 step 3a):  the published version's attributes by the
   * attribute core, over `p->attrs`;  its tags in `tags` */
  int versioned_publish_attrs(const DoutPrefixProvider* dpp,
			      const std::string& displaced, Prepared* p,
			      ceph::buffer::list* tags);
  /* W13:  a publish call retried on ERR_BUSY_RESHARDING and EAGAIN, with
   * backoff, until `until` */
  int publish_wait(const DoutPrefixProvider* dpp, ceph::mono_time until,
		   fu2::function_view<int()> call);
  /* §4.2, W10:  before the instance write:  its claim aborted, the shadow
   * released, then the cleanup */
  int release_versioned(const DoutPrefixProvider* dpp,
			const cls_rgw_fsio_intent& intent,
			const bc::flat_set<cls_rgw_fsio_handle>& readers);
  /* §4.2, V4, H3f:  once no chunk-set entry names the instance, the
   * readers' hints, the aborted placeholder and the publish hint */
  void cleanup_versioned(const DoutPrefixProvider* dpp,
			 const cls_rgw_fsio_intent& intent,
			 const bc::flat_set<cls_rgw_fsio_handle>& readers);
  /* §2.5, W7:  a reader off the count of the version its leave returned,
   * when it is not the one it counted itself on */
  int leave_count(const DoutPrefixProvider* dpp, const std::string& instance);

  /* the head's FSIO header */
  int read_header(const DoutPrefixProvider* dpp, cls_rgw_fsio_hdr* hdr);
  /* a sequenced call on the head:  the op exec, then seq advanced;
   * twice when the test asks */
  int sequenced(const DoutPrefixProvider* dpp,
		fu2::function_view<void(neorados::WriteOp&)> build);

  /* §2.3, §2.5:  where the bound content's head segment went:  the
   * generation's leaf clone f(head, r), or the deferred sibling;  a held
   * binding's, or the view's (null) */
  int find_moved_segment(const DoutPrefixProvider* dpp,
			 Content* held = nullptr);

  /* §2.7:  this handle's open hint on the head or the instance head */
  int open_hint(const DoutPrefixProvider* dpp, bool add, bool on_instance);
  /* the hint ops, and their shard:  the open hint, a publish hint */
  cls_rgw_fsio_hint_op open_op(bool on_instance) const;
  cls_rgw_fsio_hint_op publish_op(const cls_rgw_fsio_id& r) const;
  std::string hint_shard(const DoutPrefixProvider* dpp,
			 const std::string& oid) const;
  /* §4.3:  a publish's hint and the head's open hint, removed in one
   * op when nothing comes between them */
  int unhint_both(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& r);
  /* a write op, synchronously;  0 or its error */
  /* §2.4:  the writer's shadow head f(head_oid, id), role 'd' where
   * the head segment is inline, else 'a', beside the instance head it was
   * cloned from in a versioned bucket (§4.1);  its xattrs, if asked */
  /* stage 3 (§2.5):  the attributes of the version the handle joined, a
   * versioned session's parent:  its instance head's, or once it was
   * removed, its sibling's (the deferred record's clone) */
  int joined_attrs(
    const DoutPrefixProvider* dpp,
    boost::container::flat_map<std::string, ceph::buffer::list>* x);
  /* stage 3 (§4.7 rule 13, Z3):  a versioned writer's live attributes,
   * composed here by the attribute core:  the version now current's when
   * its content is unreplaced, else the version it joined with its
   * session's changes from the OLH head's record */
  int versioned_live_attrs(
    const DoutPrefixProvider* dpp,
    boost::container::flat_map<std::string, ceph::buffer::list>* x);
  int shadow_head(const DoutPrefixProvider* dpp, std::string* oid,
		 neorados::IOContext* ioc,
		 boost::container::flat_map<std::string, ceph::buffer::list>* xattrs,
		 std::optional<ceph::mono_time> until = std::nullopt);
  int exec(const std::string& oid, const neorados::IOContext& ioc,
	   neorados::WriteOp op);
  /* §4.3, the lease, before each of its writes on either client:  EAGAIN
   * while lapsed, ESTALE once a watch was lost since its open (its
   * generation, taken at its first write, the open's join).  Its chunk
   * writes are not checked:  they meet the shadow's fence, harmless late */
  int leased();
  std::atomic<uint64_t> lease_gen{std::numeric_limits<uint64_t>::max()};
  /* ESTALE returned once:  its lease lapsed since its open, and its
   * state is the pass's over that incarnation (§4.3);  its destruction is
   * a close, not one while open */
  std::atomic<bool> stale{false};
  /* the dead incarnations' removals `plan` makes from the record:
   * through the coordinator, or a write of this gateway's own;  `what`,
   * for the log */
  /* a lock write of this handle's, through the coordinator:  each plan
   * names it (B6);  refused as fenced, ESTALE, as exec() */
  int lock_update(rgw::fsio::LockCoordinator& co,
		  const DoutPrefixProvider* dpp,
		  fu2::function_view<rgw::fsio::LockPlanned(
		    const std::optional<cls_rgw_fsio_lockf>&)> fn,
		  bool releases = false, cls_rgw_fsio_lockf_ret* ret = nullptr,
		  fu2::function_view<void(int)> done = [](int) {});
  int remove_dead(const DoutPrefixProvider* dpp,
		  fu2::function_view<rgw::fsio::LockPlanned(
		    const std::optional<cls_rgw_fsio_lockf>&)> plan,
		  const std::string& what);
  int read_dead(const DoutPrefixProvider* dpp,
		std::optional<cls_rgw_fsio_lockf>* rec, bool* rearmed);
  bool expiring = false;	// set_expiring()
  bool target_window_over = false;	// set_window_over()
  bool target_declared = false;		// set_declared()
  uint64_t target = 0;		// the incarnation the pass expires
  /* the last of its handles the pass knew when it found it dead:  one past
   * it was opened since, by the target rearmed, and is not the pass's */
  uint64_t target_last = cls_rgw_fsio_expired::EVERY;
  bool of_target(const cls_rgw_fsio_handle& c) const {
    return c.incarnation == target && c.handle <= target_last;
  }
  bool target_live = false;
  bool target_graced = true;
  /* before its window's end (its grace, for this gateway's own earlier
   * incarnation), the target holds a versioned publish on this head:
   * named in no call's `expired` here, its publish not the pass's, since
   * a takeover does not abort its claim and a zombie's instance write,
   * rewrite and link would land after (DECISIONS 2026-12-08, moved to
   * the window's end 2026-12-27;  the model's expirable()) */
  bool spared = false;
  /* the header `spared` was decided on, which guards the call naming the
   * target;  none once it cannot be spared */
  std::optional<ceph::buffer::list> judged;
  /* `spared` and `judged`, from the header as it is now */
  int judge(const DoutPrefixProvider* dpp, cls_rgw_fsio_hdr* hdr = nullptr);
  /* the call guarded on the header judged:  changed since, ECANCELED, and
   * the step is a later pass's */
  void guard_judged(neorados::WriteOp& op) const;
  /* a publish the pass owns:  a dead target's, or taken over by its
   * expire (the publisher is then this handle;  §4.3 step 5) */
  bool passes(const cls_rgw_fsio_handle& publisher) const {
    return (!target_live && !spared && of_target(publisher)) ||
      publisher == h;
  }
  /* a finalize's `expired` beyond gone():  each other incarnation writing
   * `from` that has been declared dead, whose writer would otherwise hold
   * the shadow, its own pass naming only itself (FSIO invariant 18) */
  int add_declared_writers(const DoutPrefixProvider* dpp,
			   const cls_rgw_fsio_id& from,
			   cls_rgw_fsio_expired* expired);
  /* a publish's `expired`:  each other incarnation with a kept reader on
   * `shadow` (C8 (b)) that has been declared dead, so the publish dropping
   * it fences it (P7, DECISIONS 2026-12-27);  from the head's attributes
   * as read */
  int add_declared_kept_readers(
    const DoutPrefixProvider* dpp,
    const boost::container::flat_map<std::string, ceph::buffer::list>& attrs,
    const cls_rgw_fsio_id& shadow, cls_rgw_fsio_expired* expired);
  /* recovery core 1.2:  after a join, each other incarnation on the head
   * whose key is gone, as declared dead with its window over:  the pass
   * over this head for it, so what of its landed late, which no hint leads
   * a pass to, does not stay.  Best effort, the join done */
  void clear_dead_records(const DoutPrefixProvider* dpp,
			  const boost::container::flat_set<uint64_t>& incarnations);
  /* the calls' `expired`:  the target, presumed dead, and declared dead
   * if its key says so (P7:  what is cleared of it fences it whole);  none
   * when live or spared */
  cls_rgw_fsio_expired gone() const {
    cls_rgw_fsio_expired e;
    if (!target_live && !spared) {
      e.add(target, target_last);
      if (target_declared) {
	e.declared.insert(target);
      }
    }
    return e;
  }
  /* §2.2:  an op to a head, an instance head or an OLH head that is not
   * an S3 write:  an explicit zero mtime, so the head's RADOS mtime (S3's
   * Last-Modified, RADOS's change attribute) does not move */
  int exec_head(const std::string& oid, const neorados::IOContext& ioc,
  		neorados::WriteOp op);
  /* §4.5:  one call's chunk operations;  a write piece waiting for its
   * chunk's op in flight;  per chunk, at most one write op in flight, the
   * writes arriving meanwhile waiting in arrival order */
  struct IoBatch;
  struct Pending {
    uint64_t off;			// within the chunk
    ceph::buffer::list data;
    std::shared_ptr<IoBatch> batch;	// its call's
    uint64_t pos;			// in the file
  };
  struct ChunkQueue {
    bool sending = false;
    std::vector<Pending> waiting;
  };
  /* §4.5:  one op for these writes to a chunk, then the next waiting */
  void send_chunk(uint64_t index, const rgw_raw_obj& raw,
		  const neorados::IOContext& ioc, std::vector<Pending> writes);
  void chunk_done(uint64_t index, const rgw_raw_obj& raw,
		  const neorados::IOContext& ioc, std::vector<Pending> writes,
		  int r);
  /* §4.5:  a read or write in flight, which a session change waits for */
  void io_begin();
  void io_end();
  /* §4.5, §4.7 open question 4:  a binding change runs with no read or
   * write in flight, and none admitted until it ends:  io_begin() waits
   * while one is wanted or held, so a change cannot starve.  Re-entrant
   * on its thread (merge() calls revalidate(), close() release()) */
  class Quiesce {
    RadosFSIOObject* o;
  public:
    explicit Quiesce(RadosFSIOObject* o);
    ~Quiesce();
    Quiesce(const Quiesce&) = delete;
    Quiesce& operator=(const Quiesce&) = delete;
  };
  /* the recovery core 2.2, 2.3:  the writer's shadow head, which holds
   * the record;  the barrier's update;  the record's first value, on a new
   * shadow before its fsio_ready;  a truncate's intent finished, as found
   * by whoever finds it [P9];  the cuts of ftruncate() */
  int shadow_head_of(const DoutPrefixProvider* dpp, std::string* oid,
		    neorados::IOContext* ioc);
  int record_call(const DoutPrefixProvider* dpp,
		  fu2::function_view<void(neorados::WriteOp&)> f);
  int record_barrier(const DoutPrefixProvider* dpp);
  int record_barrier_locked(const DoutPrefixProvider* dpp);
  int ftruncate_once(const DoutPrefixProvider* dpp, uint64_t size,
		     cls_rgw_fsio_id* on);
  /* pieces of `all`, the data at ofs, from *pos on, which it moves past what
   * was written;  into shadow `on` */
  int write_once(const DoutPrefixProvider* dpp, const ceph::buffer::list& all,
		 uint64_t ofs, uint64_t* pos, cls_rgw_fsio_id* on);

  /* §3.7, §4.3a 1.6a:  a finalize, a gateway writing the shadow having died,
   * moves this handle's writer to a new shadow, and its gateway finds out
   * when a call on the old one is refused (refused()), or, for a GETATTR, by
   * the shadow the head names.  The head decides:
   * MOVED, its writer is on another shadow, which is ready;  RUNNING, the
   * finalize is not done;  TIMED_OUT, nor is it to be waited for;  STAYS, on
   * the one it writes, no finalize having moved it;  GONE, on none */
  enum class FinalizeMove : uint8_t { MOVED, RUNNING, TIMED_OUT, STAYS, GONE };
  /* what a call on a shadow since fenced, or frozen, returns */
  static bool refused(int r) {
    return r == -ECANCELED || r == -CLS_RGW_ERR_FSIO_BUSY || r == -EINVAL;
  }
  int look_finalize_move(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& was,
		   FinalizeMove* to, cls_rgw_fsio_id* at);
  /* the handle moved off `was`, by this call or another;  RUNNING, waited for
   * until `until`:  one look when it is past */
  int follow_finalize_move(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& was,
		     ceph::mono_time until, FinalizeMove* to);
  /* its writer, and the reader bound with it, to `to`, ready:  the same
   * chunks and layout under a new id.  Under Quiesce */
  int move_writer(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& to);
  /* a call on `was` returned `r`, a refusal:  0, to be sent again;  EAGAIN,
   * still running at `until`;  else its error */
  int follow_refused(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& was,
		     ceph::mono_time until, int r);
  /* a writer's leave, which a finalize under way refuses until it is done or
   * timed out */
  int leave_writer(const DoutPrefixProvider* dpp, cls_rgw_fsio_leave_ret* ret,
		   const cls_rgw_fsio_intent* intent = nullptr,
		   bool discard = false,
		   const cls_rgw_fsio_expired* expired = nullptr);
  cls_rgw_fsio_id write_binding() const {
    std::lock_guard l{state_lock};
    return wcs;
  }
  /* a record update:  counted in flight from its start until `done`, which
   * has taken its result, both under state_lock.  Under record_lock */
  int update_record(const DoutPrefixProvider* dpp,
		    fu2::function_view<void(neorados::WriteOp&)> f,
		    fu2::function_view<void()> done);
  /* shadow `of`'s record, as written or read:  kept unless the one kept is
   * newer, a read begun before an update of this handle's coming after it.
   * Under state_lock */
  void heard_record(const cls_rgw_fsio_id& of, const cls_rgw_fsio_record& r) {
    if (!(rec_of == of) || r.mtime >= rec_mtime) {
      rec_of = of;
      rec_size = r.size;
      rec_mtime = r.mtime;
      rec_updated = r.recorder.has_value();
    }
  }
  int init_record(const DoutPrefixProvider* dpp, uint64_t size,
		  ceph::real_time mtime);
  /* rec_size and rec_mtime from the record on the bound shadow's
   * shadow head, and the record into `rec`:  ENOENT before it has one */
  int reread_record(const DoutPrefixProvider* dpp,
		    cls_rgw_fsio_record* rec = nullptr, bool fenced_too = true);
  /* shadow `of`'s record, as it is;  ECANCELED where a finalize has fenced its
   * shadow head, unless `fenced_too` */
  int read_record_of(const DoutPrefixProvider* dpp, const cls_rgw_fsio_id& of,
		     cls_rgw_fsio_record* rec, bool fenced_too);
  int finish_truncate(const DoutPrefixProvider* dpp,
		      const cls_rgw_fsio_trunc_intent& t);
  int cut_chunks(const DoutPrefixProvider* dpp, uint64_t size, uint64_t n);

  RadosStore* store;
  RGWBucketInfo info;
  rgw_obj_key key;
  std::string head_oid;
  neorados::IOContext head_ioc;
  cls_rgw_fsio_handle h;
  /* §6.2:  the file's mandatory locks in this process, from before the
   * first join */
  std::shared_ptr<rgw::fsio::MandatoryLocks> mandatory;
  /* every gateway with the file open, this one among them, checks its I/O
   * against the record's mandatory locks:  0;  else -EBUSY */
  /* `ret`, the lock write's reply:  whom to ask, unless it overflowed */
  int confirm_mandatory(const DoutPrefixProvider* dpp,
			const cls_rgw_fsio_lockf_ret* ret = nullptr);
  /* `op`:  lock_op::UNLOCK, or RETRACT of `type` */
  int remove_lock(const DoutPrefixProvider* dpp, const LockOwner& o,
		  uint8_t op, uint8_t type, const rgw::fsio::lock_range& r);
  uint64_t seq = 0;		// its last sequenced call's
  cls_rgw_fsio_id cs;		// the chunk set its reader is bound to
  cls_rgw_fsio_id wcs;		// the chunk set its writer is bound to:  its
				// shadow once constructed (§4.1)
  std::string inst;		// the instance it counts itself on
  ceph::buffer::list counted_tail_tag;	// the content it counted itself for:
  std::string counted_gc_tag;	// its tail tag, and its tail tag else its ID tag
  std::string inst_oid;
  neorados::IOContext inst_ioc;
  FSIOGeometry rgeo;		// the bound content's, read under the join's guard
  FSIOGeometry wgeo;		// the shadow's:  its source's
  std::string seg_oid;		// the bound content's inline head segment,
  ceph::buffer::list seg_tag;	//   guarded by its tail tag
  std::optional<std::string> seg_moved;	// where it went, once it moved
  /* the recovery core 2.1:  the shadow's record's size and time, as this
   * handle last read or wrote it, and the shadow it is of (heard_record()) */
  uint64_t rec_size = 0;
  ceph::real_time rec_mtime;
  cls_rgw_fsio_id rec_of;
  bool rec_updated = false;	// since the shadow was made, by any handle
  /* Part 2, item 5:  this handle's record updates begun, and those over,
   * their results taken:  a GETATTR's read of the record waits for the one
   * under way as it ends */
  uint64_t rec_begun = 0, rec_over = 0;
  ceph::condition_variable rec_cond;
  uint64_t hwm = 0;		// the end of this handle's writes
  std::vector<cls_rgw_fsio_run> known;	// runs it knows are reserved, merged
  /* the recovery core 2.2:  the record's truncate count as this handle
   * last heard it, and how many of its writes are not recorded */
  uint64_t rec_tc = 0;
  uint64_t unrec = 0;
  /* DECISIONS 2026-12-22, W4 row 1:  another handle bound to the session,
   * as the join, construct and rejoin replies say;  and when this handle
   * last recorded, for the shared-file cadence */
  bool others = false;
  ceph::mono_time last_record;
  /* one record update or truncate at a time on the handle */
  std::mutex record_lock;
  bool twice = false;		// test only:  send_sequenced_twice()
  bool lose_reply = false;	// test only:  lose_publish_reply()
  fu2::unique_function<void(const ceph::buffer::list&)> tags_read;	// test only
  int lose_instance = 0;	// test only:  lose_instance_reply()
  bool fail_release = false;	// fail_release_of_claim()
  int fail_attrs = 0;		// test only:  fail_attr_read()
  bool lose_attrs = false;	// test only:  lose_attr_reads()
  int busy_calls = 0;		// test only:  busy_publish_calls()
  int retargets = 0;		// test only:  retarget_count()
  /* a versioned publish written and not yet linked:  its intent, epoch
   * and attributes, which the next end_write() completes with (W10;  the
   * link's expectation, DECISIONS 2026-12-08) */
  struct Linking {
    cls_rgw_fsio_intent intent;
    uint64_t epoch = 0;
    Prepared p;
    ceph::buffer::list tags;
  };
  std::optional<Linking> linking;
  fu2::unique_function<void()> instance_written;	// test only
  fu2::unique_function<void()> linked;	// test only
  fu2::unique_function<void()> quiesce_hook;	// test only
  fu2::unique_function<void()> finalize_hook;	// test only
  int fail_chunk_ops = 0;		// test only:  fail_finalize_ops()
  fu2::unique_function<void()> record_hook;	// test only
  uint64_t n_lost = 0;		// test only
  std::string placed;		// test only:  placed_instance()
  std::string identity;		// the writer open's, as the join records it
  uint8_t create = 0;		// a create-open's cls_rgw_fsio::create_mode
  std::map<std::string, ceph::buffer::list> create_attrs;	// its create's
  /* A.1, §7:  its create's attributes, sent in the creating join */
  std::optional<cls_rgw_fsio_change> creation;
  ceph::real_time wmtime;	// its last write's
  ceph::real_time rmtime;	// the bound content's
  /* A.5:  the last publish this handle made, until its next write session.
   * Under state_lock */
  std::optional<FSIOPublished> published;
  uint64_t origin = 0;		// the librgw mount, for notifications
  /* stage 4 (§4.6):  the session this handle writes, built, as
   * writes_session() reads it lock-free;  stored wherever `writing`,
   * `constructed` or `wcs` change together */
  std::atomic<std::shared_ptr<const std::vector<std::string>>> write_session;
  /* the ids the session had before a finalize moved it to `wcs`:  its own
   * still, to a caller with attributes from before */
  std::vector<std::string> earlier_ids;
  void publish_session() {
    if (!writing || !constructed) {
      earlier_ids.clear();
      write_session.store(nullptr, std::memory_order_release);
      return;
    }
    auto s = std::make_shared<std::vector<std::string>>(earlier_ids);
    s->push_back(wcs.to_str());
    write_session.store(std::move(s), std::memory_order_release);
  }
  uint64_t n_extends = 0;
  std::map<rgw_pool, neorados::IOContext> iocs;
  std::optional<NoDoutPrefix> ndp;	// preadv and pwritev take no dpp
  bool hinted = false;		// on the head
  /* R6's grace, (g-a):  the head holds this incarnation's expired open
   * access, as its last fsio_leave's reply or keeps_hint() saw:  the open
   * hint is not removed, for its reclaim window's end */
  bool access_held = false;
  bool inst_hinted = false;
  bool rename_hinted = false;	// the rename's hint on the head (P-3.1)
  bool rename_held = false;	// the rename hold, this handle's (P-3.3)
  bool counted = false;
  bool reading = false;
  bool writing = false;
  bool reader_on_shadow = false;	// its reader followed its shadow (rebind)
  /* D3:  its held bindings, each one reader on its content */
  std::map<BindingId, Content> held;
  BindingId next_held = 1;
  /* §4.1, C8 (b):  a write closed while the session continued:  the
   * shadow its reader count is kept on, which it serves until the publish */
  std::optional<cls_rgw_fsio_id> kept;
  /* §4.1:  its writer is bound to a shadow;  until then to the generation
   * it joined, read as its content */
  std::atomic<bool> constructed{false};
  /* §3.5:  this writer's first data write recorded (data_written), its
   * fsio_construct sent:  a writer
   * a creating join or a built session bound has its shadow already, and
   * sends the call for the flag alone (first_write()) */
  std::atomic<bool> first_written{false};
  int first_write(const DoutPrefixProvider* dpp,
		  std::optional<uint64_t> offset);
  /* stage 4 (§4.6):  the session's parent size, and whether the head
   * records it overwriting;  a later write below the size sends
   * fsio_overwrite first (overwrite_first()).  From the constructor's
   * guarded source read, or the construct's or fsio_overwrite's reply */
  uint64_t parent_size = 0;
  bool overwriting = false;
  int overwrite_first(const DoutPrefixProvider* dpp, uint64_t offset,
		      const cls_rgw_fsio_id& on);
  void notify_session(const cls_rgw_fsio_id& session);
  int head_change(const DoutPrefixProvider* dpp, const FSIOAttrSet& set,
		  const std::set<std::string>& remove);
  ceph::mutex construct_lock = ceph::make_mutex("RadosFSIOObject::construct");
  /* §4.5:  what concurrent reads and writes share (the runs held, hwm,
   * rec_size, rec_mtime, wmtime, unrec, rec_tc,
   * n_extends, seg_moved, iocs), never held across a RADOS operation */
  mutable ceph::mutex state_lock = ceph::make_mutex("RadosFSIOObject::state");
  ceph::condition_variable io_cond;
  unsigned in_flight = 0;		// reads and writes in progress
  unsigned quiesce_wanted = 0;		// Quiesce:  waiting to begin
  unsigned quiesce_depth = 0;		//   held, by quiesce_owner
  std::thread::id quiesce_owner;
  /* §4.5:  fsio_extend calls one at a time */
  ceph::mutex extend_lock = ceph::make_mutex("RadosFSIOObject::extend");
  /* §4.5:  the chunks' write queues, never held across a RADOS operation */
  ceph::mutex queue_lock = ceph::make_mutex("RadosFSIOObject::queue");
  std::map<uint64_t, ChunkQueue> chunkq;	// by chunk index
  std::atomic<uint64_t> n_chunk_writes{0};
  /* plan 9g:  the writer's shadow head's role, 'd' or 'a', once its
   * construction or a probe found it;  0 unknown */
  std::atomic<char> shadow_head_role{0};
  /* §4.3:  a publish hint still to remove, with the open hint */
  std::optional<cls_rgw_fsio_id> unhint;
  std::atomic<uint64_t> n_hint_ops{0};
  std::atomic<uint64_t> n_clone_reads{0};
#ifdef WITH_RGW_FSIO_PHASES
  Phases phases_;			// under state_lock
  class Timed {
    RadosFSIOObject& o;
    Phase p;
    ceph::mono_time t0;
  public:
    Timed(RadosFSIOObject& o, Phase p)
      : o(o), p(p), t0(ceph::mono_clock::now()) {}
    ~Timed();
  };
  void phase_busy(ceph::timespan slept);
  void phase_retry();
  void log_phases(const DoutPrefixProvider* dpp);
#else
  struct Timed {
    Timed(RadosFSIOObject&, Phase) {}
  };
  void phase_busy(ceph::timespan) {}
  void phase_retry() {}
  void log_phases(const DoutPrefixProvider*) {}
#endif
};

} // namespace rgw::sal
