// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <compare>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/ceph_time.h"
#include "include/buffer.h"
#include "include/encoding.h"
#include "cls/rgw/cls_rgw_types.h"
#include "cls/rgw/cls_rgw_fsio_attrs.h"
#include "cls/rgw/cls_rgw_fsio_lockf.h"

/* FSIO on RADOS:  the head's FSIO state and the transitions of the
 * fsio_* methods, as pure functions over decoded state.  The cls_rgw
 * methods are thin wrappers (read the xattrs, call the transition, apply
 * its effects, write the xattrs);  the model checker
 * (test/cls_rgw/fsio_model.cc) explores the same functions. */

/* Each fix's guard is a named check (docs/FSIO_RADOS_ADVERSARIAL_REVIEW.md).
 * A build defining CLS_RGW_FSIO_SKIP_CHECKS (the unit test and the model
 * checker, never cls_rgw) can skip one, to show that the tests or the
 * model fail without it. */
enum class cls_rgw_fsio_check : uint16_t {
  NONE,
  W5_FINALIZE_RECHECKS_STATE,          // fsio_fenced_finalize
  W6_EXPIRE_TAKES_OVER_PUBLISH,        // fsio_expire
  W3_FINALIZE_CREATES_TO_PUBLISHING,   // fsio_fenced_finalize
  W3_RESUMED_FINALIZE_TAKES_OVER,      // fsio_fenced_finalize
  W3_PUBLISHING_TO_RETIRES_FROM,       // fsio_publish
  W1_SHADOW_STORES_PSEUDO_MANIFEST,    // fsio_join
  CUR_SHADOW_SUPERSEDE,                // fsio_replace_head:  cleared by a supersede
  CUR_SHADOW_PUBLISH,                  // fsio_publish:  cleared by a publish
  CUR_SHADOW_ABANDON,                  // fsio_expire:  cleared with an abandoned construction
  W7_LEAVE_RETURNS_VERSION_READ,       // fsio_leave
  W7_REBIND_WAITS_ON_PUBLISHING,       // fsio_rebind
  W7_PUBLISH_COUNTS_READERS_ONLY,      // the gateway's publish (the model);  a
                                       // refinement:  skipping it changes no result
  V1_FINALIZE_REQUIRES_ABORTED_CLAIM,  // fsio_fenced_finalize, versioned
  W9_HINT_SPARES_WRITTEN_VERSION,      // the expirer's instance-head hint (model)
  W9_HINT_WAITS_FOR_WRITER,            // the expirer's instance-head hint (model)
  V2_COMPLETE_REMOVES_DEAD_WRITERS,    // fsio_publish, versioned complete form
  V3_FINALIZER_HINTS_PLACEHOLDER,      // the expirer's versioned finalize (model)
  V4_HINT_WAITS_FOR_GRACE,             // the expirer's instance-head hint (model)
  V4_PUBLISHER_KEEPS_HINT,             // the gateway's failed instance write (model)
  NULL_IS_HEAD,                        // fsio_join, published_chunk_set:  null is the head's content
  NULL_REMOVAL_RETIRES,                // fsio_replace_head, remove-null mode
  NULL_REPLACED_KEEPS_ATTRS,           // fsio_replace_head:  the null version's, for its sessions (W42)
  PUBLISH_FOLLOWS_STATE,               // the gateway's publish, suspended bucket (model)
  OPEN_HINT_BEFORE_JOIN,           // the gateway's head open hint (model)
  OPEN_HINT_BEFORE_OCNT,           // the gateway's instance-head open hint (model)
  OPEN_HINT_HELD_UNTIL_RELEASED,   // the gateway's head open hint (model)
  H1_FAILED_RELEASE_KEEPS_HINT,        // the gateway's head open hint (model)
  H2_HINT_DROPPED_AFTER_GRACE,         // the expirer's open-hint drop (model)
  H3_PUBLISHER_HINTS_READERS,          // the gateway's versioned publish (model)
  H3_TRACKING_ONLY_IS_REMOVED,         // the expirer's claim resolution (model)
  H3_HINT_WAITS_FOR_LIVE_CLAIM,        // the expirer's open-hint drop (model)
  H3_PUBLISH_HINT_REMOVES_READER_HINTS, // the expirer's publish-hint rule (model)
  H3_PUBLISHER_CLEANUP_REMOVES_READER_HINTS,  // the gateway's aborted-placeholder cleanup (model)
  I4_PUBLISHER_NOT_COUNTED,            // the gateway's versioned publish (model)
  HINT_BEFORE_EVERY_OCNT_ADD,          // the gateway's versioned open (model)
  GONE_KEEPS_HINT_ONLY_IF_HELD,        // the gateway's versioned open (model)
  W10_RELEASE_ONLY_WITH_LIVE_CLAIM,    // the gateway's versioned release (model)
  W10_RELEASE_ABORTS_CLAIM_FIRST,      // the gateway's versioned release (model)
  W15_CONSTRUCTOR_MAY_ABANDON,         // fsio_leave, a constructing shadow
  MOVED_WRITER_READS_JOINED,           // fsio_construct, S1 (a)'s moved writers
  OCNT_FORGET_NAMES_SENT,              // fsio_ocnt_forget, §2.5
  LEAVE_KEEPS_CLOSING_WRITER,          // fsio_leave, C8 (b)
  PUBLISH_DROPS_KEPT_READERS,          // fsio_replace_head and the rest, C8 (b)
  W20_RELEASE_CHECKS_PUBLISHER,        // fsio_publish_release
  RESUME_RESOLVES_CLAIM,               // the expirer's resumed versioned finalize (model)
  RESUME_REPLACES_CLAIM,               // fsio_fenced_finalize, a takeover with an intent
  Z22_COUNTED_CALL_CHECKS_SEQ,         // fsio_join, fsio_leave, fsio_rebind
  Z22_ABANDON_WAITS_FOR_GRACE,         // the expirer's abandon of a construction (model)
  Z22_EXPIRY_KEEPS_SEQ,                // settle, an expired handle's last_seq
  Z11_EXTENT_CAPS_RUNS,                // fsio_extend, fsio_ready:  rgw_fsio_extent_max_runs
  Z6_INSTANCE_WRITE_DROPS_CLAIM,       // the versioned instance write's post op (model)
  Z6_RESOLUTION_TESTS_ID_TAG,          // the claim resolution and hint rule (model)
  A29_CLEAR_RECHECKS_CONSTRUCTOR,      // fsio_expire's clear
  A13_REWRITE_DEFERS,                  // fsio_replace_head on an instance head
  JOIN_BINDS_LINKED_PUBLISH,           // fsio_join, §3.1 step 4
  A26_KEEP_TAIL_RECORDS_NO_MANIFEST,   // fsio_replace_head's supersede, §3.6
  SHARED_TAIL_AFTER_LAST_READER,       // fsio_replace_head, §3.6
  W14_PUBLISHING_FREEZES_SIZE,         // fsio_truncate, §3.3
  LOST_REPLY_KEEPS_HINT,               // the gateway's lost reply (model)
  SETTLE_KEEPS_SIBLING_SEQ,            // settle():  per handle, Z4, Z22
  FINALIZE_RESEND_RETURNS_TO,          // fsio_fenced_finalize, §3.7
  FORGET_REPORTS_DRAIN_BY_STATE,       // fsio_forget, §3.4
  C1_PUBLISH_COMPARES_TAGS,            // fsio_replace_head's publish, §3.5
  OLH_BEGUN_ON_TRACKING_ONLY,          // RGW's OLH on a created head, §3.1 (model)
  REBIND_TO_OWN_BINDING,               // fsio_rebind, round 26
  MULTI_DRAIN_HEADER_READ,             // the gateway's drain, §3.4 (model)
  CLOSE_EINVAL_REREADS,                // the gateway's reader close, §3.4 (model)
  UNLINK_HIDES_NAME,                   // fsio_replace_head, an NFS unlink (D6 amended)
  UNLINKED_BUILD_NOT_CURRENT,          // fsio_construct after an NFS unlink
  CREATE_OVER_REMOVED_NAME,            // fsio_join, D4:  a create of a removed name
  UNLINK_MARKS_GENERATIONS,            // fsio_replace_head, an NFS unlink (§3.6)
  UNLINK_REMOVES_HELD_NAME,            // fsio_replace_head, an NFS unlink of a creation
  FIRST_WRITE_RECORDS_FLAGS,           // the gateway:  a bound writer's first write's fsio_construct
  HEAD_KEEPS_EXPIRED_SEQS,             // settle:  Z22, a removed head's kept last sequence numbers
  WRITER_BINDING_STAYS_IN_HEADER,      // fsio_construct, fsio_leave:  a writer naming an earlier header's chunk set
  REJOIN_KEEPS_UNLINKED,               // fsio_rejoin:  a writer of a file an NFS unlink removed
  REJOIN_PUBLISHES_FIRST,              // fsio_rejoin:  a ready shadow's last writer leaving it
  V_ORDER_KEY_ON_ONE_INSTANCE,         // fsio_setattrs on the OLH head, stage 3
  V_SETID_CLEAR_BY_KEYS,               // effective_changes(), stage 3
  V_NO_TARGET_TO_SESSIONS,             // fsio_setattrs on the OLH head, step 5a
  V_BUSY_WHILE_DISPLACING,             // fsio_setattrs on the OLH head, step 5a rule 2
  V_NULL_DISPLACED_BUSY,               // setattrs_check:  a displaced null version
  V_LINK_EXPECTS_CURRENT,              // the model:  a versioned link's expectation
  V_DISPLACED_IS_EXPECTED,             // the model:  step 3a's expectation names it
  V_REWRITE_KEEPS_DISPLACED,           // fsio_replace_head:  a rewrite keeps the tag
  V_EXPIRER_COMPLETES_RETARGET,        // the model:  the expirer's completion computes
  V_JOIN_KEYS_UNCONSTRUCTED,           // join, setattrs_olh:  a writer before its first write
  V_STALE_TAG_CLEARED,                 // setattrs:  a dead publish's tag removed, not BUSY
  V_EXPIRER_UNDISPLACES_AFTER_FINALIZE, // the model:  the tag cleared once the publisher is dead
  OVERWRITE_WRITE_ONCE,                // construct, truncate, overwrite:  the overwrite's identity set once
  V_IDENTITY_SEQ_GUARD,                // construct:  a stale read of the version's identity refused
  V_IDENTITY_TRACKED,                  // setattrs_olh:  identity changes applied to live sessions
  V_IDENTITY_TRACKED_IN_ORDER,         // setattrs_olh:  an older change than the last applied skipped
  NULL_REMOVAL_BUILDS_FROM_CLONE,      // construct:  the removed null version's writer builds from its clone
  OLH_CLEAR_STRIPS,                    // olh_clear_strips:  FSIO state keeps the head, stripped to tracking-only
  LOCKF_KEEPS_HEAD,                    // settle:  a lock record keeps a tracking-only head
  LOCKF_QUEUE_BLOCKED,                 // lockf_apply:  a waiting write's request still blocked
  LOCKF_RECHECK,                       // lockf_apply:  the whole-file re-check
  LOCKF_SEQ,                           // lockf_apply:  a resend of a sequenced write applied once
  LOCKF_RANGE_RECHECK,                 // lockf_apply:  owners' locks against each other and write delegations
  LOCKF_CAP,                           // lockf_apply:  the record's encoded size cap
  LOCKF_OWN_ROWS,                      // lockf_apply:  a gateway changes only its own clients' rows
  LOCKF_REBIND_FINDS_DEAD,             // lockf_apply:  an UNLOCK of a dead owner finds it (R6)
  LOCKF_ROWS_HELD,                     // lockf_apply:  a write planned from rows gone since
  LOCKS_END_WITH_PUBLISH,              // and so does the publish that ends a gateway's last open, a writer's (2026-12-28)
  LOCKS_END_WITH_LAST_OPEN,            // fsio_leave:  a gateway's last open on a head takes its lock rows
  DOWNGRADE_ASKED_AGAIN,               // the gateway:  a downgrade whose write failed is not answered so (model)
  MANDATORY_CONFIRM_AFTER_IO,          // the gateway:  a mandatory lock confirmed once earlier I/O is done
  MANDATORY_OPEN_READS_LOCKS,          // the gateway:  an open that finds a lock record reads it before I/O
  MANDATORY_WAITS_FOR_FENCE,           // lockf_apply:  a mandatory grant reports a fenced finalize under way
  DELEGATED_WRITER_KEEPS_GENERATION,   // construct:  a write-delegated writer builds from its joined generation
  INCARNATIONS_LISTED,                 // the model:  an incarnation adds itself to fsio.incarnations as FSIO starts (R6)
  R4_GRANT_UNDER_OPEN,                 // fsio_lockf:  a write adding lock state applies only under a named handle open on the head ((g3), 2026-12-27)
  R4_DROP_AFTER_OPENS,                 // the model:  a dead incarnation's rows dropped only once its opens are gone (R4)
  LOCKF_WAITING_FOLLOWS_OPENS,         // lockf, settle:  a waiting entry goes with its incarnation's opens, never by name alone
  EXPIRE_NAMES_HANDLES,                // an expiry:  past the last handle its caller saw of an incarnation, nothing goes
  R4_SENT_ROWS_ARE_USED,               // the model:  a row number is used once its write is sent (R4)
  R4_RECLAIM_ASKS_LIBRGW,              // the model:  a reclaim is answered by librgw, never from ganesha's own lock list (R4)
  R4_LOCK_ASKS_LIBRGW,                 // the model:  and so is a new lock (R4)
  R4_REARM_REJOINS,                    // the model:  a rearm takes up every open its gateway has (R4)
  LOCKF_DECIDES_FAILED_WRITE,                  // the model:  a gateway decides whether a failed lock write applied, the requests it woke held till then (2026-12-28)
  LOCKF_EMPTY_WRITE_FIRST,             // the model:  the record is read for a failed lock write's outcome only after an empty one is answered, so that the failed one cannot land after the read (2026-12-30)
  LOCKF_CALL_WAITS,                    // the model:  a lock call whose write's outcome is unknown waits for it, not answered (R1, 2026-12-28)
  LOCKF_CHECK_BEFORE_TAKE_UP,          // the model:  at a rearm a failed lock write's outcome is found before its file is taken up (P4, F6, 2026-12-28)
  LOCKF_REMOVAL_ANSWERED,              // the model:  an unlock whose write's outcome is unknown succeeds at once (R4, 2026-12-28)
  LOCKF_PENDING_ACROSS_LAPSE,          // the model:  a lock write under way as its gateway loses contact is pending, its outcome found before the file is taken up (2026-12-30)
  LOCKF_DROP_WAITS_FOR_DECLARED,       // the model:  a presumed-dead gateway's rows no client can reclaim stay until it is declared dead (1.1, S1, 2026-12-28)
  MOVE_RECHECKS_WAITERS,               // the model:  a gateway re-checks its waiting requests after a reclaim brought locks to it (the open move)
  MOVE_WITH_OPEN,                      // fsio_join:  a reclaimed open brings its deny and its locks (the open move, 2026-12-28)
  MOVE_LOW_ROW_STALE,                  // lockf:  a row below the next, or its client's second, a reclaiming join having come first:  ESTALE, not EINVAL (H-1)
  MOVE_IGNORES_BROUGHT,                // the model:  a failed lock write's outcome is found from what it names, each by itself, not from all of its gateway's rows, a reclaim's among them (2026-12-30)
  RECLAIM_ANSWERED_ONCE_READ,          // the model:  a reclaim made beside a lock write is answered once the record is read after it (2026-12-30)
  REMOVAL_FINDS_RECLAIMED,             // the model:  a removal under an open reclaimed beside a pending lock write is planned from what came with it (2026-12-30)
  IO_CHECKS_RECLAIMED,                 // the model:  and the gateway's own I/O is checked against that too (2026-12-30)
  HOLD_OWNER_LOOKED_UP,                // the model:  a call refused by a rename's hold clears one whose gateway is declared dead or has no key (2026-12-30)
  LOCK_CALL_LOOKS_UP,                  // the model:  a lock, a deny or a delegation that conflicts with what another gateway recorded looks up that gateway, and clears one whose window is over (2026-12-30)
  COUNT_OWNERS_LOOKED_UP,              // the model:  whoever leaves a version's old content to its readers, by a removal, a rewrite or a close, takes such a gateway's out of the count (2026-12-30)
  CHANGE_OWNER_LOOKED_UP,              // the model:  a delegation refused by a versioned attribute change's start clears one whose gateway is declared dead or has no key (2026-12-30)
  MOVE_NUMBER_KEPT,                    // a lost reclaiming join's sequence number stays until its incarnation's reclaim window ends (H-2)
  MOVE_JOIN_DECIDES,                   // fsio_join:  a reclaim only from a gateway whose record is there and has not come back, or that holds the open for reclaim (2026-12-28)
  MOVE_TAKEN_ELSEWHERE,                // fsio_join:  a reclaim waits where its open's locks or deny have been reclaimed at another live gateway (2026-12-29)
  MOVE_RECORD_HOLDS_ACCESS,            // fsio_join:  a dead gateway's record kept for sequence numbers alone does not show its window open (2026-12-29)
  RECLAIM_OWN_DELEGATION,              // fsio_join:  a client's own delegation, wherever recorded, does not refuse its reclaim of its open (D-15, 2026-12-29)
  LOCKF_TAKES_HELD_ONLY,               // lockf:  an NLM reclaim takes a live gateway's lock only while that gateway holds it for reclaim (2026-12-29)
  NLM_DEAD_FIRST,                      // the model:  an NLM reclaim takes the lock at a dead gateway, though its client has another at a live one (2026-12-29)
  NLM_LOOKS_AGAIN,                     // the model:  an NLM reclaim whose write is refused is answered by who has the lock then (2026-12-29)
  NLM_HELD_NOT_RELEASED,               // the model:  a timed-out NLM client's locks are held for reclaim where it reclaims elsewhere, not released (2026-12-29)
  FINALIZE_MOVES_WRITERS,              // fsio_fenced_finalize:  a live writer's open moves to the new shadow, in the op (2026-12-29)
  MOVED_WRITER_NOT_PUBLISHED,          // fsio_replace_head:  a finalizer does not publish a shadow a writer it moved has open (2026-12-29)
  MOVED_WRITER_CLOSE_WAITS,            // fsio_leave:  the close of a writer a finalize moved waits until the new shadow is ready (2026-12-29)
  MOVED_WRITER_WAITS_FOR_READY,        // the model:  a writer moved by a finalize writes the new shadow once it is ready (2026-12-29)
  RECLONE_KEEPS_CUT,                   // the model:  a finalize's clone of a chunk keeps the number of the truncate that last cut it (2026-12-29)
  FINALIZE_BEFORE_RECLAIM,             // the model:  a dead gateway's writes are shut out before a client reclaims from it (2026-12-29)
  FINALIZE_SESSION_IS_VIEW,            // fsio_join, fsio_stat:  while a finalize runs the session is the view, read where it is cloned from (2026-12-29)
  MOVED_WRITER_HOLDS_OLD_SHADOW,       // fsio_fenced_finalize:  the gateway of a writer it moves is counted on the old shadow until it moves its reads (2026-12-29)
  FINALIZE_KEEPS_SHADOW_ENTRY,         // fsio_fenced_finalize:  the new shadow's entry has all that the old one's has of the session (2026-12-30)
  READ_CHECKS_FENCE,                   // the model:  a read of a shadow's chunk is refused by its fence, and the head read (2026-12-29)
  MOVE_COUNTS_ROWS,                    // fsio_join:  more to move than the rows reserved, or below the next:  ESTALE, nothing done (H-1)
  MOVE_FENCES_FOR_READER,              // fsio_join:  a reader's reclaim fences the dead handles too (C5)
  NLM_OUTLIVES_OPEN,                   // settle, leave:  an NLM lock stays past its gateway's last open, and that gateway's record with it (N1, 2026-12-28)
  NLM_UNLOCK_ALONE,                    // the model:  an NLM unlock sent with nothing open grants no waiting request in the same call (§4.5, 2026-12-28)
  LOCKF_FENCE_SPARES_REMOVALS,         // lockf:  the fence is checked only for a call that adds lock state (2026-12-28)
  VIEW_AT_GRANT,                       // the model:  a grant drops its gateway's cached attributes (L-4, 2026-12-29)
  VIEW_BARRIER,                        // the model:  what was written under a lock is recorded before the lock goes (the write barrier)
  VIEW_BARRIER_AT_WAKE,                // the model:  and before a waiting read lock is granted over its owner's write lock (2026-12-29)
  VIEW_AT_OPEN,                        // the model:  and an open (L-4, 2026-12-29)
  VIEW_READ_DISCARDED,                 // the model:  attributes read before an invalidation are not cached after it (file::inval_seq)
  SETATTRS_DELEGATED,                  // fsio_setattrs:  refused while another gateway's delegation is recorded (C3)
  REMOVE_DELEGATED,                    // fsio_replace_head:  and an NFS remove, a rename's hold and its write over a name (C9)
  MANDATORY_TAKE_UP_READS_LOCKS,       // the model:  a rearmed gateway reads a file's mandatory locks before it serves it (S6)
  RECLAIM_CONFIRMS_MANDATORY,          // the model:  a reclaimed mandatory lock is confirmed again before its client is told (§6.2, 2026-12-29)
  REOPEN_BOTH_OR_NEITHER,              // the model:  a reopen whose deny is refused leaves the open as it was (D-13)
  REOPEN_TRUNCATES_LAST,               // the model:  a reopen that truncates does so once its deny is set, not before (D-13)
  DELEG_HERE_IS_AN_OPEN,               // the model:  and once the client's first reclaim has moved the delegation here, for its other opens (C1)
  DELEG_MOVED_FREES_OPEN,              // the model:  a gateway whose client's state has all been reclaimed elsewhere drops the open it kept for it (C4)
  NLM_TIMEOUT_ASKED_WHEN_WANTED,       // the model:  a timed-out NLM client's gateway is asked for a lock another waits for (N2)
  RECALL_REMOVES_NOBODYS,              // the model:  a recall no mount answers removes the entry (L-1)
  STAT_ANSWER_NOT_CACHED,              // the model:  what a GETATTR is answered under another's write delegation is not cached (C8)
  VIEW_READ_MOVES,                     // the model:  after a grant or an open the next READ moves the open to the current content (L-4)
  DELEG_IS_AN_OPEN,                    // the model:  a client's delegation at a gateway it may reclaim from counts as its open's record (C1)
  DELEG_ONE_PER_CLIENT,                // the model:  a client is declined a second delegation of a file, or the other type (C7)
  HELD_COUNTS_AT_ITS_OWN,              // what a gateway holds for reclaim counts against its own other clients too (2026-12-29)
  HELD_TAKEN_READS_LOCKS,              // the model:  finding an open it held for reclaim taken, a gateway reads the mandatory locks again (2026-12-29)
  HANDOFF_NAMES_ITS_SHADOW,            // a hand-off of a shadow its writer was moved off is refused:  the hint first (8j, 2026-12-29)
  TAKE_UP_LEAVES_CLOSED_WRITER,        // the model:  a take-up leaves the open of a writer closed and not yet handed off to its pass (2026-12-29)
  KEPT_LEAVE_SETTLES,                  // a kept leave settles the head though its count has gone:  it may have expired a dead gateway's reader (2026-12-29)
  ATTR_CHANGE_DELEGATED,               // a versioned attribute change does not begin under another gateway's delegation (C3)
  ATTR_CHANGE_NO_DELEG,                // no delegation is granted while one is under way
  ATTR_CHANGE_EXPIRED,                 // a dead gateway's goes with its opens
  V_REMOVE_DELEGATED,                  // a delete marker's write is refused under another gateway's delegation (C9)
  V_PENDING_NO_DELEG,                  // no delegation is granted while the OLH's change is pending
  REARM_KEEPS_LOCKS,                   // the model:  a gateway back in contact keeps its clients' locks (invariant 17)
  WINDOW_END_CLEARS_HELD,              // a window's end clears what its gateway held for reclaim (1.4a, step 6)
  LOCKF_NO_DELEG_WHILE_HELD,           // lockf:  no delegation is added while a rename holds the file (C9)
  STAT_ASKS_HOLDER,                    // the model:  a stat under another gateway's write delegation asks its holder (C8)
  RECALL_SPARES_HELD,                  // the model:  nor one it holds for reclaim (L-1, 2026-12-29)
  RECALL_COUNTS_GRANT,                 // the model:  a recall takes an entry for nobody's only if no grant of it is under way (L-1)
  RECALL_CHECKED_AT_REMOVAL,           // the model:  that no mount has a delegation is checked again as its entry's removal is planned (D-16, 2026-12-29)
  REMOVE_READS_DEAD_ROWS,              // the model:  a remove, rename or resize waits for what a dead gateway's client can reclaim (43a-2)
  NLM_TIMEOUT_CHECKED_AT_RELEASE,      // the model:  the NLM client timeout is checked in the step that releases its locks (N2)
  LOCKF_UNLOCK_ENDS_TRYING,            // the model:  an unlock of a waiting lock call's range ends its gateway's trying (F12)
  LOCKF_IO_OWN_VIEW,                   // the model:  a gateway's own I/O is checked against its own locks as it knows them (F4)
  LOCKF_UNLOCK_OVER_WOKEN,             // the model:  a grant of unknown outcome to a waiting request, unlocked since by its client, is not told, and waits again (2026-12-28)
  LOCKF_REFUSED_SENDS_KEPT,            // the model:  a refused lock write's kept removals are sent at once, and it is tried again (F10)
  LOCKF_DELEG_JUDGES_ADDED,            // a lock write is refused for a lock beside another client's write delegation only where it adds one of the two (2026-12-28)
  LOCKF_REMOVAL_KEPT,                  // the model:  and its removal is kept until it is done (R4)
  R4_DROP_WAKES_ITS_OWN,               // the model:  a peer's drop wakes the incarnation whose rows went (R4)
  R4_DROP_WAITS_FOR_NAMED,             // the model:  a peer's drop waits only for opens its expiry can name (R4)
  RECLAIM_FINDS_OWN,                   // the model:  a reclaim tried again finds the range under its client's own row
  R4_RESUME_NEW_HANDLE,                // the model:  a rearm takes its opens up under a new handle (R4)
  R4_WRITER_RESUMES,                   // the model:  a writer that has written resumes its own session at a rearm, never the view (R4)
  R4_WRITER_JOINS_SAME_CONTENT,        // the model:  a writer joining again at a rearm does so only over the content it joined (R4)
  R6_HELD_ACCESS,                      // the model:  a dead gateway's open access held to its window's end (R6's grace, (g-a))
  R6_END_RECORDS_ACT,                  // the model:  an end records its act in the key, conditional on rearms, and drops nothing if that fails (R6's T)
  R6_ENDED_ADOPTED,                    // the model:  an ENDED window whose runner died is adopted, its drops finished (R6's T)
  R6_WINDOW_IN_KEY,                    // the model:  a reclaim window is part of its incarnation's key (R6's T)
  R6_WINDOW_DECLARES,                      // inc_open:  whoever opens a dead incarnation's reclaim window declares it dead in the same op (2026-12-29)
  R6_SUCCESSOR_DECLARES,                   // the model:  a successor records declared_by in its predecessor's key as it starts (R6's T)
  R6_OWN_EXPIRY_LAST,                  // the model:  a rearm expires its own opens once its increment found it not declared dead (R6's G)
  MULTIGW_DECLARE_CHECKS_RETURN,          // the model:  declaring a gateway dead fails if it has come back since its key was read
  MULTIGW_LOCK_NAMES_HANDLE,              // the model:  the head refuses a lock call whose handle is not open there or is fenced
  MULTIGW_BEFORE_RECLAIM,                 // the model:  a client's old gateway is fenced of the file before its reclaim is answered
  MULTIGW_RECLAIM_ONLY_MOVES,             // the model:  a reclaim moves a lock from another gateway, never finds one its client asked for here
  MULTIGW_NEW_IDENTITY,                   // the model:  a process declared dead goes on under a new identity
  MULTIGW_DEAD_MET,                       // the model:  an identity declared dead, met at the head, is fenced and cleared
  MULTIGW_CLEARS_FENCED_ONLY,               // the model:  only a fenced open is cleared
  MULTIGW_KEEPS_LISTING,                  // the model:  a dead identity's listing that led to nothing is kept for a later sweep
  MULTIGW_NAMES_DATA,                     // the model:  a handle fenced is named in the shadow's data
  MULTIGW_UNLOCK_IS_A_BARRIER,            // the model:  an unlock records what its gateway has written
  MULTIGW_CLOSE_LOOKS,                    // the model:  a last close looks for identities declared dead
  MULTIGW_MOVED_CLIENT_ENDS,              // the model:  a gateway fenced takes up nothing of the moved client's under its new handle
  MULTIGW_GETATTR_HEAD_HOLDS,             // the model:  a GETATTR's two times are a pair, the head holding still across the clone's read
  MULTIGW_LETS_GO_HELD_ONLY,              // the model:  the end of a held open's time releases that open's state only
  MULTIGW_LETS_GO_ITS_OWN,                // the model:  a held open's timer releases what is held for that open, not for a later one of its client's
  MULTIGW_OPEN_WITHOUT_DELEG,             // the model:  an open whose delegation conflicts is granted with none
  MULTIGW_LET_GO_TRIED_AGAIN,             // the model:  a held open's release refused by a fence is sent again under the new handle
  MULTIGW_GETATTR_WAITS_FOR_RECORD,       // the model:  a GETATTR's read of the record waits out its gateway's own update under way
  MULTIGW_GETATTR_TAKES_NEWER,            // the model:  a GETATTR goes by the newer of the record it read and its gateway's last update
  MULTIGW_WRITE_DROPS_ALIAS,              // the model:  a change made after its own publish ends a gateway's alias
  MULTIGW_FINALIZED_HAS_NO_ALIAS,         // the model:  no alias for the publish of a shadow a finalize made
  MULTIGW_ONE_ATTRS_READ,                 // the model:  a gateway reads a file's attributes once at a time, others waiting for it
  READY_HEAD_UNMOVED,                  // fsio_ready:  the head's time is still the one the clone took
  MULTIGW_JOIN_WAITS_FOR_HOLD,            // the model:  no open joins a file a rename holds (§6.3 step 2)
  MULTIGW_RENAME_UNLINK_GUARDED,          // the model:  a rename's unlink requires its hold, still its own
  MULTIGW_RENAME_UNLINK_ID_TAG,           // the model:  a rename's unlink requires the ID tag its copy read
  MULTIGW_RENAME_READS_KEY,               // the model:  a renamer declared dead takes no hold
  MULTIGW_RENAME_COPY_DST_ID_TAG,         // the model:  a rename's copy requires the destination's ID tag it read
  MULTIGW_REMOVE_TAIL_TAG,                // the model:  an NFS remove that finds its object replaced leaves it
  RENAME_HOLD_REFUSES_WRITERS,            // rename-hold:  BUSY while a writer, a shadow or a finalize is there (§6.3 step 1)
  JOIN_REFUSED_BY_HOLD,                   // fsio_join:  BUSY while a rename holds the head (§6.3 step 2)
  RENAME_UNLINK_REQUIRES_HOLD,            // a rename's UNLINK:  the hold still names its renamer (P-7)
  EXPIRE_RELEASES_RENAME_HOLD,            // fsio_expire:  a declared-dead renamer's hold goes (P-3.7)
  V_RENAME_CHECK_REQUIRES_HOLD,           // fsio_rename_check:  the OLH head's hold names the renamer (V-3)
  V_RENAME_HOLD_NEEDS_A_VERSION,          // rename-hold:  ENOENT while the OLH names a delete marker (V-1)
  READY_WAITS_FOR_DECLARED,               // the model:  a missing gateway's ready shadow is published only once it is declared dead (invariant 18)
  FENCED_HANDLE_REFUSED,                  // the head:  a call naming a handle at or below its incarnation's fence (recovery core 1.3, step 3a)
  RECLAIM_FENCES,                         // fsio_join:  a writer's open reclaim fences the dead handles it names (step 3a)
  EXPIRY_FENCES,                          // an expiry fences the handles whose opens it clears (recovery core 1.6, P7)
  DROP_FENCES_KEPT_READERS,                    // a publish or a discard fences a declared-dead incarnation whose kept reader it drops (P7, 2026-12-27)
  COMPLETE_FENCES_WRITERS,                        // a completing publish fences a declared-dead incarnation whose writer open it removes (P7, 2026-12-27)
  COMPLETE_TAKES_OWN_TAKEOVER,                    // a completing publish accepts the publish its caller's expiry took over (W6, 2026-12-27)
  TAG_WAITS_FOR_WINDOW,                // the model:  a dead publisher's displacement tag is cleared at its window's end (2026-12-27)
  R4_DECLARED_STOPS,                      // the model:  a gateway that finds itself declared dead at its rearm does not serve again (recovery core 1.1, P1)
  TAKEOVER_ABORTS_CLAIM,                  // the model:  a reclaim that takes a versioned publish over aborts its claim before it publishes the data itself ((43a-1), 2026-12-28)
  TAKEOVER_READS_AGAIN,                   // the model:  the abort refused, the version is read again, not taken for one never written ((43a-1))
  TAKEOVER_KEEPS_HINT,                    // the model:  a publish hint goes only once its claim's end is known ((43a-1))
  TAKEOVER_REWRITE_ID_TAG,                // the model:  a retarget's rewrite requires the ID tag its caller read ((43a-1), 1.8)
  OPENMOVE_MARK_STAYS,                    // the model:  a lost reclaiming join's sequence number is left on the head, its gateway's record made if there is none (the open move, 2026-12-28)
  OPENMOVE_COUNTS_LOCKS,                  // the model:  a reclaiming join refuses more locks than its caller counted (the open move)
  OPENMOVE_FENCES,                        // the model:  a reclaiming join fences the dead gateway's handles, a reader's too ((C5))
  OPENMOVE_MATCHES_OWNER,                 // the model:  it moves the locks of its open-owner alone (the open move)
  OPENMOVE_LOW_ROW_STALE,                 // the model:  a lock write whose new row is below the next, a reclaim's having come first, is planned again, not failed (H-1, 2026-12-28)
  OPENMOVE_ONE_CLIENT_ROW,                // the model:  and one that adds a row for a client that has one here since (the open move)
  OPENMOVE_IGNORES_BROUGHT,               // the model:  the same, of the open move's lock writes
  OPENMOVE_NUMBER_KEPT,                   // the model:  a lost reclaiming join's sequence number stays on the head while its gateway's incarnation does (H-2, 2026-12-28)
};

#ifdef CLS_RGW_FSIO_SKIP_CHECKS
namespace cls_rgw_fsio {
/* defined in cls_rgw_fsio.cc;  a second, for a check observable only
 * once another is skipped too */
extern cls_rgw_fsio_check skipped_check, also_skipped_check;
}
#define FSIO_SKIP_CHECK(c) \
  (::cls_rgw_fsio::skipped_check == cls_rgw_fsio_check::c || \
   ::cls_rgw_fsio::also_skipped_check == cls_rgw_fsio_check::c)
#else
#define FSIO_SKIP_CHECK(c) false
#endif

/* what one fsio_* method sees and changes:  the head's RGW attributes it
 * reads, and every user.rgw.fsio. xattr */
struct cls_rgw_fsio_head {
  bool exists = false;
  std::string id_tag;                  // RGW_ATTR_ID_TAG;  empty when tracking-only
  std::string tail_tag;                // RGW_ATTR_TAIL_TAG, when set
  ceph::buffer::list manifest;         // RGW_ATTR_MANIFEST, opaque
  std::optional<cls_rgw_fsio_hdr> hdr;
  /* by incarnation.  Flat, as the records in it are:  small, and decoded
   * and encoded with each op, but an insert or erase moves the others */
  boost::container::flat_map<uint64_t, cls_rgw_fsio_opens> opens;
  bool olh = false;                    // carries RGW_ATTR_OLH_INFO (versioned)
  /* what the OLH names (RGWOLHInfo, decoded by the op layer):  the
   * current version's instance, or a delete marker (`olh_removed`) */
  std::string olh_instance;
  bool olh_removed = false;
  /* a change of what it names is pending (RGW_ATTR_OLH_PENDING_PREFIX) */
  bool olh_pending = false;
  /* stage 3 (§4.2 step 3a):  a versioned publish displacing the null
   * version, whose instance head is this one, tags it here
   * (`user.rgw.fsio.displaced_by`) */
  std::optional<std::string> displaced_by;
  ceph::buffer::list tags;             // RGW_ATTR_TAGS, opaque;  empty when absent
  /* the head's lineage tag (§3.5:  user.rgw.lineage_tag, else the tail
   * tag);  none on a tracking-only head, except a created one's, which
   * its creating join gives it (§3.1 step 0) */
  std::optional<std::string> lineage_tag;
  /* §3.5, §4.6:  the head's attributes, as the attribute core reads them
   * (cls_rgw_fsio_head_attrs.h);  and §2.2's user.rgw.fsio.ra, the write
   * sessions' replaced-content records by parent lineage tag */
  cls_rgw_fsio_attrs attrs;
  std::map<std::string, cls_rgw_fsio_replaced_attrs> replaced;
  /* FSIO_LOCKING_DESIGN.md §3:  user.rgw.fsio.lockf, the lock record;
   * while present it keeps a tracking-only head */
  std::optional<cls_rgw_fsio_lockf> lockf;

  /* §2.2:  no ID tag and no OLH info */
  bool tracking_only() const { return exists && id_tag.empty() && !olh; }
  /* every handle's counts bound to cs, summed */
  cls_rgw_fsio_counts bound(const cls_rgw_fsio_id& cs) const;
  /* one handle's opens, or null */
  cls_rgw_fsio_handle_opens* find(const cls_rgw_fsio_handle& c);
  /* any handle's opens;  an expired handle's kept last_seq is not one */
  bool holds_opens() const;
  /* one handle's counts on cs, created if absent */
  cls_rgw_fsio_counts& counts(const cls_rgw_fsio_handle& c,
			      const cls_rgw_fsio_id& cs);

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(exists, bl);
    encode(id_tag, bl);
    encode(manifest, bl);
    encode(hdr, bl);
    encode(opens, bl);
    encode(olh, bl);
    encode(tags, bl);
    encode(lineage_tag, bl);
    encode(attrs, bl);
    encode(replaced, bl);
    encode(olh_instance, bl);
    encode(olh_removed, bl);
    encode(displaced_by, bl);
    encode(lockf, bl);
    encode(olh_pending, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(exists, bl);
    decode(id_tag, bl);
    decode(manifest, bl);
    decode(hdr, bl);
    decode(opens, bl);
    decode(olh, bl);
    decode(tags, bl);
    decode(lineage_tag, bl);
    decode(attrs, bl);
    decode(replaced, bl);
    decode(olh_instance, bl);
    decode(olh_removed, bl);
    decode(displaced_by, bl);
    decode(lockf, bl);
    decode(olh_pending, bl);
    DECODE_FINISH(bl);
  }
  /* §2.5a:  the OLH names the null version, whose instance head is this
   * object:  an rgw_file change is made on it as on an unversioned head */
  bool olh_names_null() const {
    return olh && !olh_removed &&
      (olh_instance.empty() || olh_instance == "null");
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_head)

/* §3.5:  a head's lineage tag:  user.rgw.lineage_tag if present, else its
 * tail tag;  none without either */
template <typename Xattrs>
std::optional<std::string> fsio_lineage_tag(const Xattrs& x)
{
  if (auto i = x.find("user.rgw.lineage_tag"); i != x.end()) {
    return i->second.to_str();
  }
  if (auto i = x.find("user.rgw.tail_tag");	// RGW_ATTR_TAIL_TAG
      i != x.end() && i->second.length()) {
    return i->second.to_str();
  }
  return std::nullopt;
}

/* what the instance-head methods see and change */
struct cls_rgw_fsio_instance_head {
  bool exists = false;
  std::string id_tag;                  // empty once removed:  tracking-only
  std::string tail_tag;                // RGW_ATTR_TAIL_TAG, when set
  ceph::buffer::list manifest;         // RGW_ATTR_MANIFEST, opaque
  std::optional<cls_rgw_fsio_ocnt> ocnt;
  /* stage 3 (§3.9):  the version's attributes, as the attribute core reads
   * them;  `user.rgw.fsio.displaced_by`, the claim token of a versioned
   * publish displacing this version (§4.2 step 3a);  and whether a claim
   * is on it (`user.rgw.fsio.claim`), a placeholder's when it has no ID
   * tag (§4.2 step 1) */
  cls_rgw_fsio_attrs attrs;
  std::optional<std::string> displaced_by;
  bool claim = false;

  void encode(ceph::buffer::list& bl) const {
    ENCODE_START(1, 1, bl);
    encode(exists, bl);
    encode(id_tag, bl);
    encode(manifest, bl);
    encode(ocnt, bl);
    encode(tail_tag, bl);
    encode(attrs, bl);
    encode(displaced_by, bl);
    encode(claim, bl);
    ENCODE_FINISH(bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(exists, bl);
    decode(id_tag, bl);
    decode(manifest, bl);
    decode(ocnt, bl);
    decode(tail_tag, bl);
    decode(attrs, bl);
    decode(displaced_by, bl);
    decode(claim, bl);
    DECODE_FINISH(bl);
  }
};
WRITE_CLASS_ENCODER(cls_rgw_fsio_instance_head)

/* a CLONE_TO the method issues before it touches the head (§3) */
struct cls_rgw_fsio_clone {
  cls_rgw_fsio_id r;
  char role = 'G';           // sorts before 'a' and 'd':  a clone source (§2.7)
  cls_rgw_fsio_gen record;   // set_attrs, for role 'G'
  ceph::buffer::list pm;     // set_attrs, for role 'a':  the pseudo-manifest (§2.4)
};

struct cls_rgw_fsio_effects {
  std::vector<cls_rgw_fsio_clone> clones;
  bool remove_head = false;   // tracking-only, nothing left (§2.2)
};

namespace cls_rgw_fsio {

using expired_t = cls_rgw_fsio_expired;

/* §3.5, §4.6:  the attribute core's view of a head:  its attributes,
 * lineage tag and replaced-content records, a write session per shadow
 * (its parent lineage tag and flags;  its last write the record's, which
 * the publish passes), and the lineages of the chunk sets writers not yet
 * constructed are bound to;  and its results written back */
attr_state attr_view(const cls_rgw_fsio_head& h);
void attr_apply(cls_rgw_fsio_head& h, const attr_state& s);

/* fsio_stat (§4.7 rules 13, 15;  Z3):  the view GETATTR shows of a name,
 * when it is FSIO's rather than the S3 object's:  a creation under way;
 * the current session with data written, NFS's one mutable view, over an
 * object or a removed name (D6, rule 11);  or the caller's own session
 * (`session`), which an NFS unlink left not the name's.  Its attributes are the session's live ones
 * (attrs_live()), a creation not yet written the head's.  NONE:  the S3
 * object path's (an object, a versioned bucket's, none), with the
 * current shadow's record named */
enum class stat_view_kind : uint8_t { NONE, CREATION, SESSION };
struct stat_in {
  std::optional<cls_rgw_fsio_id> session;
  bool versioned = false;
};
struct stat_out {
  stat_view_kind view = stat_view_kind::NONE;
  std::optional<cls_rgw_fsio_id> cs;
  cls_rgw_fsio_attrs attrs;
  /* the size and time are `cs`'s record's (the recovery core 2.5):  the
   * view's session's, or over the S3 object the current shadow's, ready
   * or publishing (rule 15) */
  bool recorded = false;
  bool data_written = false;
  bool live = false;			// data written and ready (§4.7 rules 7, 8)
  /* how the attributes were chosen:  the session's content replaced, and
   * whether a replaced-content record held its parent's */
  bool replaced = false;
  bool parent_record = false;
};
/* the client with a write delegation of the file, (C8):  the gateway asking for
 * the attributes asks that one's, unless it is its own */
struct deleg_holder {
  uint64_t incarnation = 0;
  uint64_t client_id = 0;
  /* its gateway holds it for reclaim:  nobody there to ask, that gateway's own
   * clients told to try again as any other's */
  bool held = false;
};
std::optional<deleg_holder> write_deleg_holder(const cls_rgw_fsio_head& h);
void stat(const cls_rgw_fsio_head& h, const stat_in& in, stat_out& out);

/* §4.4:  the view an FSIO invalidation carries:  a session that is the
 * view (rule 15, D6), else the published content's tail tag, else none,
 * a removed name;  nullopt in a versioned bucket, whose view is the OLH's
 * current instance (not yet carried:  "changed") */
std::optional<cls_rgw_fsio_view_token> view_token(const cls_rgw_fsio_head& h);

/* the sequenced calls (fsio_join, fsio_leave, fsio_rebind,
 * fsio_truncate) carry the handle's sequence number;  one not newer
 * than the handle's last_seq changes nothing and returns
 * already_applied (§3, Z22) */
/* §3.1 step 0, Z24:  a writer's create-open */
enum class create_mode : uint8_t { NONE, UNCHECKED, EXCLUSIVE };
struct join_in {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  bool writer = false;
  uint64_t nonce = 0;
  uint64_t counter_seed = 0;
  expired_t expired;
  std::string instance;             // versioned:  the instance the OLH named
  std::string identity;             // a writer:  its NFS open's (§3.5, Y16)
  /* §2.7:  the head object holds data, an inline head segment, so its
   * clone is that segment's data chunk, role 'd';  else 'a' */
  bool head_data = false;
  create_mode create = create_mode::NONE;
  /* with create, versioned:  the caller read a delete marker as the
   * name's current version, so the name has none (§3.1 step 0, 8i) */
  bool absent = false;
  /* A.1, §7:  a create's own attributes, applied in the op that creates
   * the name (unversioned), a creation;  `now` the gateway's */
  std::optional<cls_rgw_fsio_change> creation;
  ceph::real_time now;
  /* stage 3:  versioned, the joined instance's lineage tag, which a
   * writer bound to its published entry before its first write is keyed
   * by (attr_view()'s `bound`) */
  std::optional<std::string> lineage_tag;
  /* §7.5:  a write through the global open (NLM shares, stateless I/O):
   * past DENY_WRITE, never DENY_WRITE_MAND */
  bool bypass_deny_write = false;
  std::string reclaim_client;       // §9 (R6):  an open reclaim's client
  std::optional<cls_rgw_fsio_open_move> move;   // locking design §9
};
struct join_out {
  cls_rgw_fsio_id bound;
  bool construct = false;
  bool already_applied = false;
  /* §3.1:  what the joining gateway needs, as the join saw it */
  cls_rgw_fsio_cs_state state{};        // the bound chunk set's
  bool others = false;                  // another handle bound here (Z4)
  std::optional<cls_rgw_fsio_run> last_run;   // extent's highest run (Y23)
  /* the open move:  what came with it, locks' owners and denies;  whether an
   * open held for reclaim was taken */
  uint32_t moved = 0;
  bool took_held = false;
};
/* recovery core 1.4a, step 4:  `caller`'s gateway gives up its open for
 * `client`, by its open-owner;  not `add`, its client's time is over */
int hold_for_reclaim(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	    const std::string& client, const std::string& owner, bool add,
	    cls_rgw_fsio_effects& fx);
int join(cls_rgw_fsio_head& h, const join_in& in, join_out& out,
	 cls_rgw_fsio_effects& fx);
/* locking design §9 (H-2):  `caller`'s reclaiming join `seq` was never
 * answered:  `was_applied`, or it changes nothing whenever it lands */
int keep_seq(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     uint64_t seq, bool& was_applied);

/* §4.1:  a writer's first data write builds its shadow from the
 * generation it joined, the chunk set its writer open is bound to:  the
 * published one (the head cloned, or versioned the instance head by the
 * gateway), a retired one (a deferred generation's shadow, the gateway
 * cloning the leaf clone), or a ready current shadow, rebound to.  Lazy
 * expiry first;  every live writer bound to that chunk set moves with
 * the caller (S1 (a)).  Sequenced (Z22) */
struct construct_in {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  cls_rgw_fsio_id cs;               // the chunk set its writer open is bound to
  expired_t expired;
  bool head_data = false;           // as join_in's
  /* stage 3 (§3.5):  versioned, the joined instance's lineage tag, the
   * session's parent lineage tag */
  std::optional<std::string> parent_lineage_tag;
  /* stage 4 (§4.6):  the data write's offset;  the published object's
   * size, recorded on a shadow this call builds */
  std::optional<uint64_t> offset;
  uint64_t parent_size = 0;
  /* versioned (increment 6):  the joined version's identity as read, and
   * the header's identity_seq it was read under */
  std::optional<cls_rgw_fsio_identity> start_identity;
  std::optional<uint64_t> identity_seq;
  ceph::real_time start_mtime;
  /* FSIO_LOCKING_DESIGN.md §6.3 (2026-12-09):  the writer holds a write
   * delegation, a forward proposal against the content it joined:  it
   * builds from that generation, never the current one an S3 PUT made */
  bool delegated = false;
};
struct construct_out {
  cls_rgw_fsio_id bound;            // the shadow its writer open is now bound to
  bool construct = false;           // the caller builds it, then fsio_ready
  bool already_applied = false;
  /* a deferred generation's shadow:  the leaf clone f(head, r) the
   * gateway clones into its shadow head (F5) */
  std::optional<cls_rgw_fsio_id> clone_from;
  cls_rgw_fsio_cs_state state{};
  bool others = false;
  std::optional<cls_rgw_fsio_run> last_run;
  /* a chunk set the move left with nothing bound:  a tail-keeping
   * supersede's retired one (§3.6) */
  std::optional<cls_rgw_fsio_id> drained;
  /* §4.4 (2026-12-04):  the construct made its session the name's view
   * in place of another, the gateway's to send */
  bool view_switched = false;
  /* stage 4:  the bound session's parent size, and whether it overwrites */
  uint64_t parent_size = 0;
  bool overwriting = false;
};
int construct(cls_rgw_fsio_head& h, const construct_in& in, construct_out& out,
	      cls_rgw_fsio_effects& fx);

/* rgw_fsio_extent_max_runs's default (§7) */
constexpr size_t extent_max_runs = 64;

/* adds a run to an extent:  runs that overlap or touch merge, and past
 * max_runs the adjacent pair with the smallest gap merges (§2.7, Z11) */
void add_run(std::vector<cls_rgw_fsio_run>& extent, cls_rgw_fsio_run run,
	     size_t max_runs);

/* §3.5, Y16:  a later write open on the handle with another identity:
 * its writer count on the chunk set takes it;  idempotent by its
 * effect, so not a sequenced call */
int writer_identity(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		    const cls_rgw_fsio_id& cs, const std::string& identity);

/* §4.6, stage 4 (the overwrite access check):  a write or truncate of a session
 * starting at `offset`:  below its parent's size, on a session built from
 * the head's content (its parent lineage tag the head's), the session
 * overwrites, and the head's NFS identity becomes the overwrite's, once.
 * Unversioned (versioned:  increment 6) */
void overwrote(const cls_rgw_fsio_head& h, cls_rgw_fsio_shadow& sh,
	       uint64_t offset);

/* fsio_overwrite:  a later write of the caller's writer open on cs;  0
 * whether or not it set the identity, with whether the session overwrites
 * and its parent size;  EINVAL without a writer open on a shadow.  Not
 * sequenced:  its effect is set once */
int overwrite(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	      const cls_rgw_fsio_id& cs, uint64_t offset,
	      bool* overwriting = nullptr, uint64_t* parent_size = nullptr);

/* §4.6, stage 4:  the current overwrite:  the current shadow, a live
 * session built from the head's content, overwriting:  it and its
 * identity;  else none.  Unversioned for now (increment 6) */
std::optional<cls_rgw_fsio_overwrite> current_overwrite(const cls_rgw_fsio_head& h);

/* the constructor's clones done:  the shadow is ready, its extent the
 * runs it cloned */
int ready(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	  const cls_rgw_fsio_id& cs,
	  const std::vector<cls_rgw_fsio_run>& runs,
	  size_t max_runs = extent_max_runs,
	  std::optional<cls_rgw_fsio_id>* drained = nullptr);

/* a writer reserves a run before creating a chunk in it */
int extend(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   const cls_rgw_fsio_id& cs, const cls_rgw_fsio_run& run,
	   size_t max_runs = extent_max_runs);

/* §3.3:  ftruncate(), after its record's intent and cuts (the recovery
 * core 2.3):  a data write, and an overwrite below the parent's size;
 * its size and time are the record's.  A sequenced call (§2.2, Z22):  one
 * no newer than the handle's last_seq changes nothing and returns
 * already applied */
struct truncate_out {
  bool already_applied = false;
  /* §4.4 (2026-12-05):  the shadow is the name's view:  the gateway sends
   * the per-change invalidation, as for an fsio_setattrs */
  bool view = false;
};
int truncate(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     uint64_t seq, const cls_rgw_fsio_id& cs, uint64_t size,
	     truncate_out& out);

/* versioned:  the publish the last writer's transition records (§4.2) */
struct publish_intent {
  std::string instance;             // chosen before the placeholder
  std::string token;                // the claim on the placeholder
  uint64_t now_epoch = 0;           // the OSD's, set by the CLS wrapper (X31)
  /* stage 3 (§4.2 step 2, F2):  the version the publish displaces, which
   * step 3a tags;  none when no version is current */
  std::string displaced;
};

struct leave_out {
  bool already_applied = false;
  bool publishing = false;
  bool abandoned = false;           // a constructing shadow, its constructor gave up (§3.4)
  uint64_t olh_epoch = 0;           // versioned:  recorded at the transition
  std::string instance;             // versioned:  the version the open read (§2.5)
  std::optional<cls_rgw_fsio_id> drained;
  /* the chunk set the leave applied to:  the one named, or a writer's
   * moved since (§3.4, S1 (a)) */
  cls_rgw_fsio_id left;
  /* §4.1, C8 (b):  not the last writer:  bound as a reader until the
   * publish */
  bool kept = false;
  /* R6's grace, (g-a):  an expiry holds open access of the caller's
   * incarnation here:  its hint stays, for its reclaim window's end;  or an
   * NLM lock of its is (locking design §4.5, N1):  its hint stays with it */
  bool held = false;
};
int leave(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	  uint64_t seq, const cls_rgw_fsio_id& cs, bool writer,
	  const expired_t& expired, leave_out& out, cls_rgw_fsio_effects& fx,
	  const publish_intent* intent = nullptr, bool handoff = false,
	  bool discard = false, bool kept = false);

/* §3.8, 8j:  the expirer takes an uncompleted publish:  a ready shadow
 * with uncompleted_publish and no writer bound becomes publishing, the
 * caller its publisher;  versioned, with the caller's claim and epoch */
int take_uncompleted(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		     const cls_rgw_fsio_id& cs,
		     const publish_intent* intent = nullptr);

struct rebind_out {
  bool already_applied = false;
  std::optional<cls_rgw_fsio_id> drained;   // a retired chunk set it emptied (§3.4)
};
int rebind(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   uint64_t seq, const cls_rgw_fsio_id& from, const cls_rgw_fsio_id& to,
	   uint32_t readers, rebind_out* out = nullptr);

/* §4.7 rule 6 (2026-12-05):  a write open before its first write
 * follows the view as a new open would.  The caller's writer, bound to
 * `cs` or where a construction moved it (S1), and `readers` of its
 * reader counts on `rcs`, move to what a writer's join binds now:  the
 * current shadow, else the published chunk set.  A writer on a shadow
 * other than the current one never moves (EINVAL), nor one of a file an
 * NFS unlink removed (§3.6);  a removed name with no session has
 * nothing to follow (ENOENT).  Versioned, `instance` is the version the
 * OLH names, which the caller is counted on, as a join's */
struct rejoin_in {
  cls_rgw_fsio_handle caller;
  uint64_t seq = 0;
  cls_rgw_fsio_id cs;
  cls_rgw_fsio_id rcs;
  uint32_t readers = 0;
  expired_t expired;
  std::string instance;
  std::optional<std::string> lineage_tag;   // stage 3:  as join_in's
};
struct rejoin_out : join_out {
  std::optional<cls_rgw_fsio_id> drained;   // what the move emptied (§3.4)
};
int rejoin(cls_rgw_fsio_head& h, const rejoin_in& in, rejoin_out& out,
	   cls_rgw_fsio_effects& fx);

enum class replace_mode { SUPERSEDE, DELETE, PUBLISH,
  REMOVE_NULL,                     // version removal of the null version (§2.5a)
  UNLINK,                          // an NFS client's own DELETE (§3.6, D6 amended)
  RENAME_HOLD,                     // §6.3 step 1:  the renamer's hold, `caller`
  RELEASE_HOLD,                    // §6.3:  the hold goes, if `caller`'s
  /* versioned (locking design §6.3, (C3)):  an NFS attribute change of the
   * current version begins, `caller` its own handle, and ends */
  ATTR_CHANGE_BEGIN, ATTR_CHANGE_END };
struct replace_in {
  replace_mode mode = replace_mode::SUPERSEDE;
  cls_rgw_fsio_id r;
  std::string expected_id_tag;      // DELETE
  /* UNLINK:  a rename's, which requires the hold still to name it (P-7) */
  std::optional<cls_rgw_fsio_handle> renamer;
  /* PUBLISH:  the publisher;  the holds:  the renamer;  UNLINK, and a SUPERSEDE
   * with `nfs`:  the gateway asking, whose own clients' delegations are its to
   * check */
  cls_rgw_fsio_handle caller;
  /* SUPERSEDE:  an NFS rename's write over the name (§6.3 of the locking
   * design, (C9)):  a delegation refuses it, as an UNLINK.  An S3 write's not */
  bool nfs = false;
  cls_rgw_fsio_id shadow;           // PUBLISH
  bool versioned = false;           // PUBLISH:  the standalone call on the OLH
  bool complete = false;            // versioned PUBLISH:  for a dead publisher
  expired_t expired;                // with complete
  bool keep_tail = false;           // SUPERSEDE:  the new object reuses the tail (Y2)
  /* unversioned PUBLISH:  the tags the publisher evaluated policy with;
   * the publish fails with ECANCELED if it would keep others (C1) */
  std::optional<ceph::buffer::list> expected_tags;
  /* unversioned PUBLISH:  the published ACL's owner, by the bucket's
   * ownership setting, and the time it publishes at (§3.5, §4.6) */
  std::string owner;
  ceph::real_time now;
  /* unversioned PUBLISH:  the session's last data write, its record's
   * time (the recovery core 2.1) */
  std::optional<ceph::real_time> last_write;
};
struct replace_out {
  bool keep_tail = false;           // else the caller collects the replaced chain
  bool born_drained = false;        // PUBLISH:  the replaced content named only by the hint
  std::optional<cls_rgw_fsio_id> drained;
};
int replace_head(cls_rgw_fsio_head& h, const replace_in& in, replace_out& out,
		 cls_rgw_fsio_effects& fx);
/* inflight/fsio-rename.md V-3:  a versioned rename's unlink, its delete
 * marker's init-modification on the OLH head:  the hold still names the
 * renamer */
int rename_check(const cls_rgw_fsio_head& h,
		 const cls_rgw_fsio_handle& renamer);
/* versioned, FSIO_LOCKING_DESIGN.md §6.3 (C9):  an NFS remove, or a rename over
 * the name, through `gateway`, in the op that makes the OLH's change pending */
int remove_check(const cls_rgw_fsio_head& h, uint64_t gateway);

int publish_release(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
		    const cls_rgw_fsio_id& cs);

/* stage 3 (§4.2, G2):  a versioned publish's retarget records the version
 * now current as the one it displaces, before it tags it;  only its
 * recorded publisher, as for a release */
int retarget(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	     const cls_rgw_fsio_id& cs, const std::string& displaced);

/* §3.9:  fsio_setattrs on an unversioned head, an rgw_file attribute
 * change;  the op layer checks the strict mtime (step 3) */
struct setattrs_in {
  std::string expected_id_tag;      // the guard:  the handle's (A.2, A.3)
  std::string id_tag;               // the index prepare's;  none when tracking-only
  cls_rgw_fsio_change change;
  bool creation = false;            // the chown clear exempt
  ceph::real_time now;              // ctime's clock
  /* the head's RADOS mtime:  the first-setattr wtime (§4.6, A.4) */
  ceph::real_time head_mtime;
  /* an object that predates the fields:  UNIX1's ctime, its converted
   * mtime_set (§4.6) */
  std::optional<ceph::real_time> unix1_ctime;
  /* §7, RFC 8276:  cls_rgw_fsio_setattrs_op's XATTR_CREATE (a name it
   * sets must be absent) and XATTR_REPLACE (present);  a name it removes
   * must be present */
  static constexpr uint8_t XATTR_CREATE = 1, XATTR_REPLACE = 2;
  uint8_t xattr_flags = 0;
  /* stage 3 (§4.2 step 3a, DECISIONS 2026-12-06):  a displacement tag
   * the gateway found dead -- read after the tag, the OLH head's
   * publishing fields name no publish with its token -- which the change
   * removes instead of waiting on */
  std::optional<std::string> stale_tag;
  /* A.8:  the object has a retention or a legal hold, in force or not:  a
   * change to its user metadata or identity returns -EPERM.  Read by the
   * method, not sent */
  bool locked = false;
  uint64_t gateway = 0;				// cls_rgw_fsio_setattrs_op's
};
int setattrs(cls_rgw_fsio_head& h, const setattrs_in& in);

/* §3.9 (stage 3):  fsio_setattrs on a version's instance head, an
 * rgw_file attribute change to its fields, as setattrs() makes one;  the
 * change reaches a live session's `changes` by the OLH head's call.  The
 * op layer checks the strict mtime (step 3) */
int setattrs_instance(cls_rgw_fsio_instance_head& ih, const setattrs_in& in);

/* §3.9 (stage 3):  fsio_setattrs on the OLH head, the second call of a
 * versioned rgw_file change:  into the `changes` of every live write
 * session whose content is replaced, by the order key (A.1);  no field
 * written here.  The op layer checks the strict mtime (step 3) */
struct setattrs_olh_in {
  cls_rgw_fsio_change change;
  bool creation = false;            // the chown clear exempt
  /* the instance the first call wrote, which the gateway read as current,
   * and that call's resulting mtime:  the order key */
  std::string instance;
  ceph::real_time instance_mtime;
  /* that version's lineage tag, the replaced test's (§3.5) */
  std::optional<std::string> current_lineage_tag;
  uint64_t gateway = 0;			// cls_rgw_fsio_setattrs_op's
  std::optional<cls_rgw_fsio_handle> changer;	// its `attr_changes` entry goes
};
struct setattrs_olh_out {
  /* a live session's record took it;  else the gateway resolves the
   * current version again and writes it there too (§3.9) */
  bool found = false;
};
int setattrs_olh(cls_rgw_fsio_head& h, const setattrs_olh_in& in,
		 setattrs_olh_out& out);

/* §3.9 steps 1 and 4:  what both forms of an in-place attribute write on
 * a head check first;  an OLH head is one only while the OLH names the
 * null version (§2.5a, the per-object rule), else the call belonged on
 * the instance head or the OLH head (EINVAL) */
int setattrs_check(const cls_rgw_fsio_head& h,
		   const std::optional<std::string>& stale_tag = std::nullopt);

/* §3.9:  fsio_s3_setattrs, an S3 or Swift in-place attribute writer on a
 * file head in an FSIO bucket (A.1, A.2;  DECISIONS 2026-12-05).  It
 * writes the head's xattrs as given, never its decoded fields, a
 * session's `changes` or a unix field;  the op layer checks the strict
 * mtime (step 3) */
struct s3_setattrs_in {
  /* the guard set:  each value the write was computed from, as the op
   * read it, an absent one as empty (A.1) */
  std::map<std::string, ceph::buffer::list> expected;
  std::map<std::string, ceph::buffer::list> set;
  std::set<std::string> remove;
  /* Swift POST (A.2):  the request's user metadata replaces the head's,
   * the S3 Files POSIX metadata exempt (A.8) */
  bool prefix_replace = false;
  std::string id_tag;               // the index prepare's
  /* A.8:  as setattrs_in's:  a retention or a legal hold, in force or
   * not.  Read by the method, not sent */
  bool locked = false;
  std::optional<std::string> stale_tag;   // stage 3:  as setattrs_in's
};
struct s3_setattrs_out {
  bool tracking_only = false;       // nothing written:  the caller's 404
  std::map<std::string, ceph::buffer::list> set;
  std::set<std::string> remove;
};
int s3_setattrs(cls_rgw_fsio_head& h,
		const std::map<std::string, ceph::buffer::list>& xattrs,
		const s3_setattrs_in& in, s3_setattrs_out& out);

/* FSIO_LOCKING_DESIGN.md §4 (L5, semantic writes):  a gateway's write of
 * the lock record.  A call carrying a fenced handle is refused first
 * (FENCED);  a resend is then answered, already applied.  The
 * delta may touch only the caller's own clients' rows, denies and
 * delegations, else EPERM.  A waiting write (`queue`) lists the caller
 * only while another incarnation's lock blocks its request, else ESTALE.
 * The delta is applied, then re-checked (always on):  no two conflicting
 * delegations, no delegation against another incarnation's opens, no deny
 * against another incarnation's access (CONFLICT);  no two owners'
 * conflicting locks, else refused:  0, nothing applied, the call not
 * counted, one conflicting lock in `out`.  An emptied record goes.
 * `out.waiting`:  the waiting set as the write found it */
struct lockf_in {
  uint64_t incarnation = 0;
  cls_rgw_fsio_lockf_delta delta;
  int8_t waiting = 0;               // cls_rgw_fsio_lockf_op's
  std::vector<cls_rgw_fsio_lockf_queue> queue;
  uint64_t seq = 0;                 // the caller's sequenced call
  /* presumed dead:  their rows removable */
  boost::container::flat_set<uint64_t> expired;
  /* cls_rgw_fsio_lockf_op's:  applied first, in order;  `delta` last */
  std::vector<cls_rgw_fsio_lockf_delta> earlier;
  boost::container::flat_set<uint64_t> reclaims_from;	// likewise
  boost::container::flat_set<uint64_t> handles;		// likewise
  boost::container::flat_set<uint64_t> held_from;	// likewise
};
struct lockf_out {
  cls_rgw_fsio_lockf_version version;   // the record's, if present
  bool present = false;
  bool already_applied = false;     // a resend:  nothing changed
  bool refused = false;
  std::optional<rgw::fsio::lock_conflict> conflict;
  rgw::fsio::lock_set<uint64_t> waiting;
  /* a mandatory lock granted:  the other incarnations with the file open,
   * CLS_RGW_FSIO_OPEN_READER, _WRITER */
  rgw::fsio::lock_map<uint64_t, uint8_t> opens;
  /* and a fenced finalize is under way:  the writers it removed, no longer
   * listed, may write until it has fenced their chunks (§3.7) */
  bool finalizing = false;
};
int lockf_apply(cls_rgw_fsio_head& h, const lockf_in& in, lockf_out& out,
		cls_rgw_fsio_effects& fx);

/* design §2.2, the strip (DECISIONS 2026-12-08):  FSIO state that keeps a
 * head through settle()'s tracking-only removal:  a header, a handle's
 * opens or kept sequence numbers, a lock record */
bool holds_state(const cls_rgw_fsio_head& h);
/* fsio_olh_clear's choice:  true, strip the head to tracking-only;
 * false, remove it */
bool olh_clear_strips(const cls_rgw_fsio_head& h);

/* after an incarnation's grace:  the last_seq its expired handles kept
 * goes (§4.3, Z22), up to `last_handle`'s */
int drop_seqs(cls_rgw_fsio_head& h, uint64_t incarnation,
	      cls_rgw_fsio_effects& fx,
	      uint64_t last_handle = expired_t::EVERY);

/* §3.4, §3.6:  `drained`, a chunk set the removal let drain (a shared
 * tail's holder), which the caller sends and forgets in turn */
int forget(cls_rgw_fsio_head& h, const cls_rgw_fsio_id& cs,
	   cls_rgw_fsio_effects& fx,
	   std::optional<cls_rgw_fsio_id>* drained = nullptr);

int fenced_finalize(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& finalizer,
		    const cls_rgw_fsio_id& from, const expired_t& expired,
		    cls_rgw_fsio_id& to, const publish_intent* intent = nullptr,
		    const std::string& aborted = {}, bool* moved_writers = nullptr);
/* §3.7 (2026-12-29):  its chunks cloned:  `to` ready for the writers moved
 * to it, or, none left, `publish`;  or what waits on it told that it timed out */
int finalize_done(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& finalizer,
		  const cls_rgw_fsio_id& to, bool& publish,
		  std::optional<cls_rgw_fsio_id>& drained,
		  cls_rgw_fsio_effects& fx);
int finalize_timed_out(cls_rgw_fsio_head& h,
		       const cls_rgw_fsio_handle& finalizer,
		       const cls_rgw_fsio_id& to);

struct expire_out {
  std::vector<cls_rgw_fsio_id> drained;
  bool finalize = false;    // a shadow needs a fenced finalize (§3.8)
};
/* `end` (R6's grace, (g-a)):  the reclaim windows of those `expired`
 * have ended:  their held open access goes, and no open is expired */
int expire(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& caller,
	   const expired_t& expired,
	   const std::optional<cls_rgw_fsio_id>& clear, expire_out& out,
	   cls_rgw_fsio_effects& fx, bool end = false);

/* the instance head's methods (§2.5) */

/* when the open count empties with content deferred or the version
 * removed:  what the caller sends to GC before ocnt_forget() */
struct ocnt_drain {
  bool drained = false;
  std::vector<cls_rgw_fsio_replaced> deferred;
  bool removed = false;
  bool left = false;		// content deferred still, for the holders that remain
};

/* §3, §4.3:  on a version that is gone (absent, or its count removed),
 * nothing is added:  gone, and whether the count holds the holder */
struct ocnt_add_out {
  bool gone = false;
  bool held = false;
};
int ocnt_add(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_handle& holder,
	     ocnt_add_out* out = nullptr);
int ocnt_remove(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_handle& holder,
		ocnt_drain& out);
int ocnt_expire(cls_rgw_fsio_instance_head& ih, const expired_t& expired,
		ocnt_drain& out);
/* after the GC send:  the deferred entries sent, named by their clone ids,
 * removed;  the count with them once no holder and no entry is left (a
 * reader may have joined, or a rewrite deferred more, since the drain) */
int ocnt_forget(cls_rgw_fsio_instance_head& ih,
		const std::vector<cls_rgw_fsio_id>& sent,
		cls_rgw_fsio_effects& fx);

struct remove_out {
  bool keep_tail = false;           // else the caller collects the chain
};
int remove_version(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_id& r,
		   remove_out& out, cls_rgw_fsio_effects& fx);
/* §2.5, Y6:  a version rewritten in place (a lifecycle or cloud-tier
 * transition, a restore, an admin rewrite) under a non-empty open count:
 * its old content cloned to a sibling and recorded in `deferred`, the
 * tail kept;  the version stays.  A write reusing the tail records no
 * manifest (§3.6, Y2) */
int rewrite_version(cls_rgw_fsio_instance_head& ih, const cls_rgw_fsio_id& r,
		    bool keep_tail, remove_out& out, cls_rgw_fsio_effects& fx);

/* R6 (§4.2):  a key of fsio.incarnations, and what ends a dead
 * incarnation's state.  `k`, none, the key absent.  Each is made only on
 * the key as its caller read it:  -ECANCELED, changed since;  -ENOENT, no
 * key:  ended.  Sent again by the same actor, its reply lost, it finds its
 * own change and succeeds */
using inc_key = std::optional<cls_rgw_fsio_incarnation>;
struct inc_in {
  uint64_t actor = 0;
  uint32_t rearms = 0;              // as read
  uint64_t window_ver = 0;          // as read
  uint32_t max_gen = 0;
};
/* a gateway that found it dead opens its window;  there is one, -EEXIST */
int inc_open(inc_key& k, const inc_in& in);
/* its successor, as it starts, takes its window over, or makes one, and
 * records declared_by:  it never serves again.  ENDED already, -ESTALE */
int inc_succeed(inc_key& k, const inc_in& in);
/* a live gateway runs the window of a runner that died;  an ENDED one
 * stays ENDED, for its drops to be finished */
int inc_adopt(inc_key& k, const inc_in& in);
/* its runner ends it, before anything is dropped:  declared_by and ENDED */
int inc_end(inc_key& k, const inc_in& in);
/* the drops made:  the key goes, its window with it;  rearmed since it was
 * read, the window alone, and a later pass opens another */
int inc_remove(inc_key& k, const inc_in& in);
/* it rearms, listed again and not serving yet:  ends that read its rearms
 * before fail from here on, and a window a peer opened goes.  declared_by
 * there, it is not to serve */
int inc_rearm(inc_key& k);

/* the recovery core 2.2, 2.3:  the record's transitions (fsio_record,
 * fsio_trunc_begin, fsio_trunc_done);  each returns
 * cls_rgw_fsio_record's result and changes nothing unless DONE */
uint8_t record_update(cls_rgw_fsio_record& r, uint64_t tc, uint64_t size,
		      ceph::real_time mtime, uint64_t steps);
uint8_t trunc_begin(cls_rgw_fsio_record& r, uint64_t size);
/* -ESTALE:  `n` neither under way nor finished */
int trunc_done(cls_rgw_fsio_record& r, uint64_t n, ceph::real_time mtime);
/* [P10]:  whether truncate `n` cuts an object whose last was `last` */
inline bool cut_applies(uint64_t last, uint64_t n) { return n > last; }

} // namespace cls_rgw_fsio
