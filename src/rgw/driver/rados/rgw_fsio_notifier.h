// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4 (A), (B), (C), (D):  a gateway's per-change
 * invalidations.  Each change joins the pending set, keyed by object, the
 * latest view token kept;  the set is sent as one rgw_fsio_notify
 * rgw_fsio_invalidate_window_ms after its first entry, or at once when it
 * holds rgw_fsio_invalidate_batch_max, and at shutdown.  Nothing is added
 * while the gateway counts no other FSIO gateway.  Relaxed:  sent once
 * from the notifier's own thread, fire-and-forget. */

#pragma once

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
   * "changed" */
  void add(const rgw_fh_hk& hk,
	   const std::optional<cls_rgw_fsio_view_token>& token);

  /* for a test:  send what is pending now */
  void flush();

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
  std::mutex mtx;
  std::condition_variable cv;
  bool stopping = false;
  std::map<object, std::optional<cls_rgw_fsio_view_token>> pending;
  std::chrono::steady_clock::time_point first;
  std::thread worker;

  size_t batch_max() const;
  void send(std::map<object, std::optional<cls_rgw_fsio_view_token>>&& set);
};

} // namespace rgw::fsio
