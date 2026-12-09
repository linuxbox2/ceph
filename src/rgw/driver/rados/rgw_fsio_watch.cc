// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_fsio_watch.h"

#include <algorithm>

#include <boost/asio/steady_timer.hpp>
#include <boost/system/errc.hpp>
#include <boost/system/system_error.hpp>

#include "common/async/blocked_completion.h"
#include "common/dout.h"
#include "common/dout_fmt.h"
#include "common/error_code.h"
#include "rgw_tools.h"

#define dout_subsys ceph_subsys_rgw

namespace sys = boost::system;

namespace rgw::fsio {

int Watch::start(const DoutPrefixProvider* dpp,
		 const rgw_pool& control_pool, int n)
{
  try {
    ioc = rgw::init_iocontext(dpp, rados, control_pool, rgw::create,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no ioctx for the control pool {}:  {}",
		  control_pool.to_str(), e.what());
    return ceph::from_error_code(e.code());
  }
  {
    std::lock_guard l{mtx};
    cookies.assign(n, 0);
    stopping = false;
  }
  /* sent with each watch, so the OSD drops it after the timeout the
   * lease's startup check compares rgw_fsio_lease with, not its own
   * osd_client_watch_timeout (§4.3) */
  timeout = std::chrono::seconds(
    dpp->get_cct()->_conf->osd_client_watch_timeout);
  int registered = 0;
  for (int i = 0; i < n; ++i) {
    sys::error_code ec;
    neorados::WriteOp op;
    op.create(true);
    rados.execute(neorados::Object{oid(i)}, ioc, std::move(op),
		  ceph::async::use_blocked[ec]);
    if (ec && ec != sys::errc::file_exists) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cannot create {}:  {}", oid(i),
		    ec.message());
      std::lock_guard l{mtx};
      retry(i);
      continue;
    }
    ec.clear();
    auto cookie = rados.watch(neorados::Object{oid(i)}, ioc, timeout,
			      Callback{shared_from_this(), i},
			      ceph::async::use_blocked[ec]);
    std::lock_guard l{mtx};
    if (ec) {
      ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cannot watch {}:  {}", oid(i),
		    ec.message());
      retry(i);
      continue;
    }
    cookies[i] = cookie;
    ++registered;
  }
  ldpp_dout_fmt(dpp, 1, "FSIO:  incarnation {} watches {} of {} liveness "
		"objects", rados.instance_id(), registered, n);
  return registered ? 0 : -EIO;
}

void Watch::stop()
{
  std::vector<uint64_t> registered;
  {
    std::lock_guard l{mtx};
    stopping = true;
    for (auto& c : cookies) {
      if (c) {
	registered.push_back(c);
	c = 0;
      }
    }
  }
  for (auto c : registered) {
    sys::error_code ec;
    rados.unwatch(c, ioc, ceph::async::use_blocked[ec]);
  }
  rados.flush_watch(ceph::async::use_blocked);
}

std::optional<ceph::timespan> Watch::since_confirmed()
{
  std::lock_guard l{mtx};
  std::optional<ceph::timespan> best;
  for (auto c : cookies) {
    if (!c) {
      continue;
    }
    if (auto t = rados.check_watch(c); t && (!best || *t < *best)) {
      best = *t;
    }
  }
  return best;
}

void Watch::Callback::operator()(sys::error_code ec,
			       uint64_t notify_id, uint64_t cookie,
			       uint64_t notifier_id,
			       ceph::buffer::list&& bl)
{
  if (!ec) {
    w->rados.notify_ack(neorados::Object{oid(i)}, w->ioc, notify_id, cookie,
			{}, [](sys::error_code) {});
    return;
  }
  w->dropped(i, cookie);
}

void Watch::dropped(int i, uint64_t cookie)
{
  /* the OSD dropped it (an error is delivered exactly then:  ENOTCONN on
   * a reconnect or ping, or a disconnect):  unregister it;  watch it
   * again while another is registered, else the incarnation has ended */
  bool end = false;
  {
    std::lock_guard l{mtx};
    if (stopping || cookies[i] != cookie) {
      return;
    }
    cookies[i] = 0;
    if (!ended && std::all_of(cookies.begin(), cookies.end(),
			      [](uint64_t c) { return c == 0; })) {
      ended = true;
      ++gen;
      end = true;
    }
  }
  rados.unwatch(cookie, ioc, [w = shared_from_this(), i](sys::error_code) {
    w->watch(i);			// a no-op once ended
  });
  if (end && on_end) {
    on_end();
  }
}

void Watch::restart()
{
  std::vector<int> idle;
  {
    std::lock_guard l{mtx};
    ended = false;
    for (int i = 0; i < static_cast<int>(cookies.size()); ++i) {
      if (!cookies[i]) {
	idle.push_back(i);
      }
    }
  }
  for (int i : idle) {
    watch(i);
  }
}

void Watch::inject_drop(std::optional<int> i)
{
  std::vector<std::pair<int, uint64_t>> drop;
  {
    std::lock_guard l{mtx};
    for (int k = 0; k < static_cast<int>(cookies.size()); ++k) {
      if (cookies[k] && (!i || *i == k)) {
	drop.emplace_back(k, cookies[k]);
      }
    }
  }
  for (const auto& [k, c] : drop) {
    dropped(k, c);
  }
}

void Watch::watch(int i)
{
  {
    std::lock_guard l{mtx};
    if (stopping || ended) {
      return;
    }
  }
  rados.watch(neorados::Object{oid(i)}, ioc, timeout,
	      Callback{shared_from_this(), i},
	      [w = shared_from_this(), i](sys::error_code ec, uint64_t cookie) {
		std::lock_guard l{w->mtx};
		if (w->stopping || w->ended) {
		  if (!ec) {
		    w->rados.unwatch(cookie, w->ioc, [](sys::error_code) {});
		  }
		  return;
		}
		if (ec) {
		  w->retry(i);
		  return;
		}
		w->cookies[i] = cookie;
	      });
}

void Watch::retry(int i)
{
  if (stopping || ended) {
    return;
  }
  auto t = std::make_shared<boost::asio::steady_timer>(rados.get_executor(),
						       std::chrono::seconds(1));
  t->async_wait([w = shared_from_this(), i, t](sys::error_code ec) {
    if (!ec) {
      w->watch(i);
    }
  });
}

} // namespace rgw::fsio
