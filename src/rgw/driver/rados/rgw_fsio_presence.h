// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

/* FSIO_RADOS_DESIGN.md §4.4 (C):  the *present* protocol.  A gateway whose
 * watches on the control objects are all set sends a *present* and counts
 * the acks carrying "FSIO present";  it counts every FSIO gateway whose
 * *present* it receives;  and at rgw_fsio_watchers_refresh_secs it drops
 * those no longer watching.  While it counts no other, a gateway sends no
 * per-change invalidation.  An S3-only instance sends a *present* not
 * counted, and acks with the empty reply (Z2, Y5). */

#pragma once

#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>

#include "services/svc_notify.h"

class RGWFSIOPresence : public RGWSI_Notify::FSIOCB,
			public DoutPrefixProvider {
public:
  /* the transport the protocol uses, RGWSI_Notify's, or a test's */
  struct Transport {
    virtual ~Transport() = default;
    virtual int send(const DoutPrefixProvider* dpp, const std::string& key,
		     const rgw_fsio_notify& n,
		     std::vector<RGWSI_Notify::fsio_ack>* acks) = 0;
    virtual int watchers(const DoutPrefixProvider* dpp,
			 const std::string& key,
			 std::vector<uint64_t>* ids) = 0;
  };

  /* `counted`:  this process serves NFS, an FSIO gateway */
  RGWFSIOPresence(CephContext* cct, Transport& transport,
		  uint64_t incarnation, bool counted);
  ~RGWFSIOPresence() override;

  void start();
  void stop();

  /* the other FSIO gateways counted */
  size_t others();
  /* F12:  this gateway's *present* has been sent and acked since its
   * watches were last set */
  bool present_acked();

  /* FSIOCB */
  void handle_fsio(const DoutPrefixProvider* dpp, const rgw_fsio_notify& n,
		   uint64_t notifier_id, ceph::buffer::list& reply) override;
  void set_enabled(bool status) override;

  /* for a test:  one pass of the worker's loop, its sends and refresh */
  void run_once();

  CephContext* get_cct() const override { return cct; }
  unsigned get_subsys() const override;
  std::ostream& gen_prefix(std::ostream& out) const override;

private:
  CephContext* cct;
  Transport& transport;
  const uint64_t incarnation;
  const bool counted;
  const std::string key;		// the control object it sends through

  std::mutex mtx;
  std::condition_variable cv;
  bool stopping = false;
  bool want_present = false;
  bool acked = false;
  std::map<uint64_t, uint64_t> gateways;	// incarnation -> client id
  std::thread worker;

  void send_present();
  void refresh();
};
