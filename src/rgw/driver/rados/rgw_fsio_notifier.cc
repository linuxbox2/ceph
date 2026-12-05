// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

#include "rgw_fsio_notifier.h"

#include "common/Thread.h"
#include "common/dout_fmt.h"
#include "common/errno.h"
#include "rgw_fh_key.h"
#include "rgw_fsio_notify.h"

#define dout_subsys ceph_subsys_rgw

namespace rgw::fsio {

Notifier::Notifier(CephContext* cct,
		   Presence::Transport& transport,
		   Presence& presence,
		   uint64_t incarnation)
  : cct(cct), transport(transport), presence(presence),
    incarnation(incarnation), key(std::to_string(incarnation))
{
}

Notifier::~Notifier()
{
  stop();
}

unsigned Notifier::get_subsys() const
{
  return dout_subsys;
}

std::ostream& Notifier::gen_prefix(std::ostream& out) const
{
  return out << "FSIO notifier:  ";
}

size_t Notifier::batch_max() const
{
  return cct->_conf.get_val<uint64_t>("rgw_fsio_invalidate_batch_max");
}

void Notifier::start()
{
  worker = make_named_thread("fsio_notifier", [this] {
    std::unique_lock l{mtx};
    while (!stopping) {
      if (pending.empty()) {
	cv.wait(l, [this] { return stopping || !pending.empty(); });
	continue;
      }
      const auto window = std::chrono::milliseconds(
	cct->_conf.get_val<uint64_t>("rgw_fsio_invalidate_window_ms"));
      cv.wait_until(l, first + window, [this] {
	return stopping || pending.size() >= batch_max();
      });
      auto set = std::move(pending);
      pending.clear();
      l.unlock();
      send(std::move(set));
      l.lock();
    }
  });
}

void Notifier::stop()
{
  {
    std::lock_guard l{mtx};
    if (stopping) {
      return;
    }
    stopping = true;
  }
  cv.notify_all();
  if (worker.joinable()) {
    worker.join();
  }
  flush();				// an orderly shutdown sends the set
}

void Notifier::add(const rgw_fh_hk& hk,
		   const std::optional<cls_rgw_fsio_view_token>& token)
{
  /* §4.4 (C):  alone, its own handle was updated already (T11) */
  if (presence.others() == 0) {
    return;
  }
  {
    std::lock_guard l{mtx};
    if (pending.empty()) {
      first = std::chrono::steady_clock::now();
    }
    pending[{hk.bucket, hk.object}] = token;
  }
  cv.notify_all();			// the first, or a full set
}

void Notifier::flush()
{
  std::map<object, std::optional<cls_rgw_fsio_view_token>> set;
  {
    std::lock_guard l{mtx};
    set = std::move(pending);
    pending.clear();
  }
  if (!set.empty()) {
    send(std::move(set));
  }
}

void Notifier::send(
  std::map<object, std::optional<cls_rgw_fsio_view_token>>&& set)
{
  rgw_fsio_notify n;
  n.origin = incarnation;
  n.changes.reserve(set.size());
  for (auto& [o, t] : set) {
    rgw_fsio_change c;
    c.bucket_hash = o.first;
    c.object_hash = o.second;
    c.key_version = rgw::fh_key_version;
    c.token = std::move(t);
    n.changes.push_back(std::move(c));
  }
  /* (D):  sent once, not retried */
  int r = transport.send(this, key, n, nullptr);
  if (r < 0) {
    ldpp_dout_fmt(this, 1, "a batch of {} changes was not sent:  {}",
		  n.changes.size(), cpp_strerror(-r));
    return;
  }
  ldpp_dout_fmt(this, 20, "sent {} changes", n.changes.size());
}

} // namespace rgw::fsio
