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
      l.unlock();
      {
	std::lock_guard sl{send_mtx};
	std::map<object, change> set;
	{
	  std::lock_guard g{mtx};
	  set = std::move(pending);
	  pending.clear();
	}
	if (!set.empty()) {
	  send(std::move(set), false);
	}
      }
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
		   const std::optional<cls_rgw_fsio_view_token>& token,
		   uint64_t origin_mount)
{
  /* this gateway's other mounts, as other gateways, but at once:  each
   * but the origin applies it (DECISIONS 2026-12-07) */
  {
    rgw_fsio_change c;
    c.bucket_hash = hk.bucket;
    c.object_hash = hk.object;
    c.key_version = rgw::fh_key_version;
    c.token = token;
    c.nfs = origin_mount != 0;
    if (presence.local_change(c, origin_mount)) {
      local_dirty = true;
    }
  }
  /* §4.4 (C):  alone, its own handle was updated already (T11) */
  if (presence.others() == 0) {
    return;
  }
  {
    std::lock_guard l{mtx};
    if (pending.empty()) {
      first = std::chrono::steady_clock::now();
    }
    auto [i, added] = pending.try_emplace({hk.bucket, hk.object});
    if (!added) {
      ++n_replaced;
    }
    i->second.token = token;
    i->second.nfs |= origin_mount != 0;
    dirty = true;
  }
  cv.notify_all();			// the first, or a full set
}

void Notifier::flush()
{
  std::lock_guard sl{send_mtx};
  std::map<object, change> set;
  {
    std::lock_guard l{mtx};
    set = std::move(pending);
    pending.clear();
  }
  if (!set.empty()) {
    send(std::move(set), false);
  }
}

int Notifier::barrier(const DoutPrefixProvider* dpp)
{
  /* its other mounts first:  local semantics no weaker than remote ones */
  if (local_dirty.exchange(false)) {
    presence.local_barrier();
  }
  /* §4.4 (C):  alone, nobody to wait for */
  if (presence.others() == 0) {
    return 0;
  }
  /* behind any batch or barrier event in flight:  a barrier finding the
   * stream clean has waited for the one that carried its changes */
  std::lock_guard sl{send_mtx};
  std::map<object, change> set;
  {
    std::lock_guard l{mtx};
    if (!dirty) {
      return 0;
    }
    dirty = false;
    set = std::move(pending);
    pending.clear();
  }
  /* its changes, or the event alone when a batch already carried them */
  return send(std::move(set), true);
}

int Notifier::send(std::map<object, change>&& set, bool barrier)
{
  rgw_fsio_notify n;
  n.origin = incarnation;
  n.reliable = barrier;
  n.changes.reserve(set.size());
  for (auto& [o, p] : set) {
    rgw_fsio_change c;
    c.bucket_hash = o.first;
    c.object_hash = o.second;
    c.key_version = rgw::fh_key_version;
    c.token = std::move(p.token);
    c.nfs = p.nfs;
    n.changes.push_back(std::move(c));
  }
  if (n.changes.size() > 1) {
    ++n_batched;
  }
  /* (D):  sent once, not retried;  a barrier event's notify returns once
   * every watcher acked it, or timed out (§4.3) */
  int r = transport.send(this, key, n, nullptr);
  if (r < 0) {
    ldpp_dout_fmt(this, 1, "a {} of {} changes was not sent:  {}",
		  barrier ? "barrier" : "batch", n.changes.size(),
		  cpp_strerror(-r));
    return r;
  }
  ldpp_dout_fmt(this, 20, "sent {} changes{}", n.changes.size(),
		barrier ? ", a barrier" : "");
  return 0;
}

} // namespace rgw::fsio
