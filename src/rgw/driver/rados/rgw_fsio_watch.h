// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <boost/system/error_code.hpp>
#include <fmt/format.h>

#include "include/neorados/RADOS.hpp"
#include "common/ceph_time.h"
#include "rgw_pool_types.h"

class DoutPrefixProvider;

namespace rgw::fsio {

/* FSIO_RADOS_DESIGN.md §4.3:  this gateway's watches on the zone's FSIO
 * liveness objects, through its neorados client, whose global id is the
 * incarnation.  Nothing notifies the objects;  they exist to be watched,
 * and an incarnation is live while it watches any of them.  Made shared,
 * since its asynchronous handlers hold it. */
class Watch : public std::enable_shared_from_this<Watch> {
public:
  explicit Watch(neorados::RADOS& rados) : rados(rados) {}

  /* creates the n objects if absent (never written:  an exclusive create,
   * EEXIST counted done) and watches each;  0 when at least one watch is
   * registered, a failed one retried in the background */
  int start(const DoutPrefixProvider* dpp, const rgw_pool& control_pool,
	    int n);
  /* unwatches each, and waits for its callbacks:  orderly shutdown */
  void stop();
  /* after an end (below):  watches each again */
  void restart();

  /* §4.3, the lease (DECISIONS 2026-12-08):  a dropped watch is watched
   * again while another is registered, the incarnation still live in that
   * object's listing;  when none is, it has *ended*:  anyone may presume
   * it dead.  It then watches nothing until restart(), its generation
   * moves, and `on_end` is called once, from the watch's strand */
  void set_on_end(std::function<void()> f) { on_end = std::move(f); }
  uint64_t generation() const { return gen.load(); }
  /* test only:  the OSD's drop of watch i, or of every watch */
  void inject_drop(std::optional<int> i = std::nullopt);

  /* the lease (§4.3, item 1):  the time since the most recently confirmed
   * of its watches;  nullopt when none is registered */
  std::optional<ceph::timespan> since_confirmed();

  static std::string oid(int i) { return fmt::format("fsio.live.{}", i); }

private:
  /* a watch's callback:  acks a notify, though none is expected;  on an
   * error, unwatches and watches again */
  struct Callback {
    std::shared_ptr<Watch> w;
    int i;
    void operator()(boost::system::error_code ec, uint64_t notify_id,
		    uint64_t cookie, uint64_t notifier_id,
		    ceph::buffer::list&& bl);
  };

  std::atomic<uint64_t> gen{0};
  std::function<void()> on_end;
  std::chrono::seconds timeout{0};	// each watch's, set by start()
  /* an error delivered for watch i, its cookie `cookie` */
  void dropped(int i, uint64_t cookie);
  void watch(int i);			// asynchronous:  records the cookie
  void retry(int i);			// mtx held:  watch(i) after a second

  neorados::RADOS& rados;
  neorados::IOContext ioc;
  std::mutex mtx;
  std::vector<uint64_t> cookies;	// 0:  not registered
  bool stopping = false;
  bool ended = false;			// every watch dropped;  until restart()
};

} // namespace rgw::fsio
