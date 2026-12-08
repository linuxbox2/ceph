// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_LOCKING_DESIGN.md §4.3:  a gateway's inbox, for unicast.  Each NFS
 * gateway incarnation creates fsio.inbox.<incarnation> in the control
 * pool and alone watches it;  a sender notifies that one object and gets
 * the receiver's reply.  The receiver's sink answers at once and queues
 * the work, as the control objects' receiver does:  it runs on the watch's
 * callback and must not block there.  An orderly stop removes the object;
 * a dead incarnation's is left behind, for a later sweep. */

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include <fmt/format.h>

#include "include/neorados/RADOS.hpp"
#include "rgw_pool_types.h"
#include "rgw_fsio_notify.h"

class DoutPrefixProvider;

namespace rgw::fsio {

/* what an inbox delivers to */
class InboxSink {
public:
  virtual ~InboxSink() = default;
  /* a message, from the incarnation `notifier_id` names;  returns at once,
   * the reply's result:  0 taken, else a negative errno */
  virtual int handle(const rgw_fsio_lock_msg& m, uint64_t notifier_id) = 0;
};

class Inbox : public std::enable_shared_from_this<Inbox> {
public:
  explicit Inbox(neorados::RADOS& rados) : rados(rados) {}

  /* creates this incarnation's inbox (an exclusive create) and watches
   * it, delivering to `sink` */
  int start(const DoutPrefixProvider* dpp, const rgw_pool& control_pool,
	    InboxSink* sink);
  /* unwatches it, waits for its callbacks, and removes it */
  void stop();

  static std::string oid(uint64_t incarnation) {
    return fmt::format("fsio.inbox.{:016x}", incarnation);
  }

private:
  struct Callback {
    std::shared_ptr<Inbox> in;
    void operator()(boost::system::error_code ec, uint64_t notify_id,
		    uint64_t cookie, uint64_t notifier_id,
		    ceph::buffer::list&& bl);
  };
  void watch();
  void retry();

  neorados::RADOS& rados;
  neorados::IOContext ioc;
  std::mutex mtx;
  InboxSink* sink = nullptr;
  uint64_t cookie = 0;
  bool stopping = false;
};

/* a message to `incarnation`'s inbox, its reply in `reply`:  -ENOENT when
 * it has no inbox (gone, or never an NFS gateway), -ETIMEDOUT when it did
 * not answer in `timeout` */
int send(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	 const neorados::IOContext& control_ioc, uint64_t incarnation,
	 const rgw_fsio_lock_msg& m, std::chrono::seconds timeout,
	 rgw_fsio_lock_reply* reply);

} // namespace rgw::fsio
