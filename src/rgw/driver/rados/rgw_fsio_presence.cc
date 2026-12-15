// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

#include "rgw_fsio_presence.h"

#include <set>

#include "common/Thread.h"

#include "common/dout_fmt.h"
#include "common/errno.h"
#include "rgw_fsio_notify.h"

#define dout_subsys ceph_subsys_rgw

namespace rgw::fsio {

Presence::Presence(CephContext* cct, Transport& transport,
		   uint64_t incarnation, bool counted)
  : cct(cct), transport(transport), incarnation(incarnation),
    counted(counted), key(std::to_string(incarnation))
{
}

Presence::~Presence()
{
  stop();
}

unsigned Presence::get_subsys() const
{
  return dout_subsys;
}

std::ostream& Presence::gen_prefix(std::ostream& out) const
{
  return out << "FSIO presence:  ";
}

void Presence::start()
{
  worker = make_named_thread("fsio_presence", [this] {
    const auto period = std::chrono::seconds(
      cct->_conf.get_val<std::chrono::seconds>(
	"rgw_fsio_watchers_refresh_secs"));
    auto next_refresh = std::chrono::steady_clock::now() + period;
    std::unique_lock l{mtx};
    while (!stopping) {
      cv.wait_until(l, next_refresh,
		    [this] { return stopping || want_present; });
      if (stopping) {
	break;
      }
      l.unlock();
      run_once();
      l.lock();
      if (std::chrono::steady_clock::now() >= next_refresh) {
	next_refresh = std::chrono::steady_clock::now() + period;
      }
    }
  });
}

void Presence::stop()
{
  {
    std::lock_guard l{mtx};
    stopping = true;
  }
  cv.notify_all();
  if (worker.joinable()) {
    worker.join();
  }
}

size_t Presence::others()
{
  std::lock_guard l{mtx};
  return gateways.size();
}

bool Presence::present_acked()
{
  std::lock_guard l{mtx};
  return acked;
}

void Presence::run_once()
{
  bool send;
  {
    std::lock_guard l{mtx};
    send = want_present;
    want_present = false;
  }
  if (send) {
    send_present();
  }
  refresh();
}

/* §4.4 (C), Y5:  each ack carrying "FSIO present" is another FSIO
 * gateway;  a watcher that timed out is not counted, and the gateway goes
 * on (round 23 RGW D5) */
void Presence::send_present()
{
  rgw_fsio_notify n;
  n.origin = incarnation;
  n.present = true;
  n.counted = counted;
  std::vector<RGWSI_Notify::fsio_ack> acks;
  int r = transport.send(this, key, n, &acks);
  if (r < 0) {
    ldpp_dout_fmt(this, 1, "sending present failed:  {}", cpp_strerror(-r));
    std::lock_guard l{mtx};
    want_present = true;			// again at the next pass
    return;
  }
  {
    std::lock_guard l{mtx};
    for (const auto& a : acks) {
      if (a.payload.length() == 0) {
	continue;				// an S3-only instance, or an old one
      }
      rgw_fsio_present_ack ack;
      try {
	auto p = a.payload.cbegin();
	decode(ack, p);
      } catch (const ceph::buffer::error& e) {
	ldpp_dout_fmt(this, 1, "an ack from {} is not FSIO's:  {}",
		      a.notifier_id, e.what());
	continue;
      }
      if (ack.instance != incarnation) {
	gateways[ack.instance] = a.notifier_id;
      }
    }
    acked = true;
    ldpp_dout_fmt(this, 10, "present acked;  {} other FSIO gateways",
		  gateways.size());
  }
  if (auto* r = receiver.load()) {
    r->trusted(true);
  }
}

/* §4.4 (C), Z2:  only those that stopped watching are removed */
void Presence::refresh()
{
  std::vector<uint64_t> ids;
  int r = transport.watchers(this, key, &ids);
  if (r < 0) {
    ldpp_dout_fmt(this, 1, "listing the watchers failed:  {}",
		  cpp_strerror(-r));
    return;
  }
  const boost::container::flat_set<uint64_t> watching(ids.begin(), ids.end());
  std::lock_guard l{mtx};
  std::erase_if(gateways, [&](const auto& g) {
    return !watching.contains(g.second);
  });
}

void Presence::handle_fsio(const DoutPrefixProvider* dpp,
			   const rgw_fsio_notify& n,
			   uint64_t notifier_id,
			   ceph::buffer::list& reply, Ack& ack)
{
  if (!n.present) {
    /* its own:  its own-view update applied them (§4.6) */
    if (n.origin != incarnation && !drop_changes) {
      if (auto* r = receiver.load()) {
	/* a barrier event is acked once the receiver has applied it and
	 * everything before it;  any other message at once */
	Receiver::Ack done;
	if (n.reliable) {
	  done = [a = std::move(ack)]() mutable { a({}); };
	  ack = nullptr;
	}
	r->changes(n, std::move(done));
      }
    }
    return;
  }
  if (counted) {
    rgw_fsio_present_ack ack;
    ack.instance = incarnation;
    encode(ack, reply);
  }
  if (n.origin == incarnation || !n.counted) {
    return;
  }
  std::lock_guard l{mtx};
  gateways[n.origin] = notifier_id;
}

bool Presence::local_change(const rgw_fsio_change& c, uint64_t origin_mount)
{
  auto* r = receiver.load();
  if (!r) {
    return false;
  }
  rgw_fsio_notify n;
  n.origin = incarnation;
  n.changes.push_back(c);
  r->local(n, origin_mount, nullptr);
  return true;
}

void Presence::local_barrier()
{
  auto* r = receiver.load();
  if (!r) {
    return;
  }
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  rgw_fsio_notify n;
  n.origin = incarnation;
  n.reliable = true;
  r->local(n, 0, [&] {
    std::lock_guard l{m};
    done = true;
    cv.notify_all();
  });
  std::unique_lock l{m};
  cv.wait(l, [&] { return done; });
}

/* every time its watches are all set again it sends a *present*, and
 * serves no attributes until that is acked (F12) */
void Presence::set_enabled(bool status)
{
  {
    std::lock_guard l{mtx};
    if (status) {
      want_present = true;
    } else {
      acked = false;
    }
  }
  if (!status) {
    if (auto* r = receiver.load()) {
      r->trusted(false);
    }
  }
  cv.notify_all();
}

void Presence::set_receiver(Receiver* r)
{
  receiver.store(r);
  if (r && present_acked()) {
    r->trusted(true);
  }
}

} // namespace rgw::fsio
