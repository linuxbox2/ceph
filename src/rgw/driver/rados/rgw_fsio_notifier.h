// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4 (A), (B), (C), (D):  a gateway's per-change
 * invalidations.  Each change joins the pending set, keyed by object, the
 * latest view token kept;  the set is sent as one rgw_fsio_notify
 * rgw_fsio_invalidate_window_ms after its first entry, or at once when it
 * holds rgw_fsio_invalidate_batch_max, and at shutdown.  Nothing is added
 * while the gateway counts no other FSIO gateway.  Relaxed:  sent once
 * from the notifier's own thread, fire-and-forget.  A barrier sends what
 * is pending as a barrier event, which every receiver acks only once it
 * has applied everything this gateway sent before it:  so the barrier
 * returns when every change added before it has been applied by every
 * live FSIO gateway (or its notify timed out, §4.3).  Sends are
 * serialized, and a batch is taken only under the send lock, so a
 * barrier event follows every batch taken before it. */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "include/rados/rgw_file.h"
#include "rgw_fsio_presence.h"

namespace rgw::fsio {

class Notifier : public DoutPrefixProvider {
public:
  Notifier(CephContext* cct, Presence::Transport& transport,
	   Presence& presence, uint64_t incarnation);
  ~Notifier() override;

  void start();
  /* sends what is pending, then stops */
  void stop();

  /* a change to the object `hk` names, its view after it;  none:
   * "changed".  `origin_mount`, the librgw mount whose call made it, 0
   * for an S3 request's */
  void add(const rgw_fh_hk& hk,
	   const std::optional<cls_rgw_fsio_view_token>& token,
	   uint64_t origin_mount = 0);

  /* for a test:  send what is pending now */
  void flush();

  /* the barrier (§4.4):  what is pending, sent as a barrier event;
   * returns once it is acked, the stream flushed to every receiver */
  int barrier(const DoutPrefixProvider* dpp);

  /* for a test:  that coalescing happened -- batches sent with more than
   * one change, and changes a later one for the same object replaced
   * before they were sent */
  uint64_t batched() const { return n_batched; }
  uint64_t replaced() const { return n_replaced; }

  CephContext* get_cct() const override { return cct; }
  unsigned get_subsys() const override;
  std::ostream& gen_prefix(std::ostream& out) const override;

private:
  CephContext* cct;
  Presence::Transport& transport;
  Presence& presence;
  const uint64_t incarnation;
  const std::string key;		// the control object it sends through

  using object = std::pair<uint64_t, uint64_t>;
  struct change {
    std::optional<cls_rgw_fsio_view_token> token;	// the last one's
    bool nfs = false;			// any of them an NFS client's
  };
  std::mutex send_mtx;			// held from a batch's take to its send
  std::mutex mtx;
  std::condition_variable cv;
  bool stopping = false;
  std::map<object, change> pending;
  /* a change added since a barrier last took the stream:  clean, a
   * barrier has nothing to flush and returns at once */
  bool dirty = false;
  /* a local change queued since the last barrier (DECISIONS 2026-12-07) */
  std::atomic<bool> local_dirty{false};
  std::atomic<uint64_t> n_batched{0}, n_replaced{0};
  std::chrono::steady_clock::time_point first;
  std::thread worker;

  size_t batch_max() const;
  int send(std::map<object, change>&& set, bool barrier);
};

} // namespace rgw::fsio
