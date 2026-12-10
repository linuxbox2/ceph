// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "rgw_fsio_inbox.h"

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

int Inbox::start(const DoutPrefixProvider* dpp, const rgw_pool& control_pool,
		 InboxSink* s)
{
  try {
    ioc = rgw::init_iocontext(dpp, rados, control_pool, rgw::create,
			      ceph::async::use_blocked);
  } catch (const sys::system_error& e) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  no ioctx for the control pool {}:  {}",
		  control_pool.to_str(), e.what());
    return ceph::from_error_code(e.code());
  }
  const auto name = oid(rados.instance_id());
  sys::error_code ec;
  neorados::WriteOp op;
  op.create(true);
  rados.execute(neorados::Object{name}, ioc, std::move(op),
		ceph::async::use_blocked[ec]);
  if (ec && ec != sys::errc::file_exists) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cannot create {}:  {}", name,
		  ec.message());
    return ceph::from_error_code(ec);
  }
  {
    std::lock_guard l{mtx};
    sink = s;
    stopping = false;
  }
  ec.clear();
  auto c = rados.watch(neorados::Object{name}, ioc, std::nullopt,
		       Callback{shared_from_this()},
		       ceph::async::use_blocked[ec]);
  if (ec) {
    ldpp_dout_fmt(dpp, 0, "ERROR: FSIO:  cannot watch {}:  {}", name,
		  ec.message());
    return ceph::from_error_code(ec);
  }
  std::lock_guard l{mtx};
  cookie = c;
  ldpp_dout_fmt(dpp, 1, "FSIO:  incarnation {} watches its inbox {}",
		rados.instance_id(), name);
  return 0;
}

void Inbox::stop()
{
  uint64_t c;
  {
    std::lock_guard l{mtx};
    if (stopping) {
      return;
    }
    stopping = true;
    c = std::exchange(cookie, 0);
  }
  sys::error_code ec;
  if (c) {
    rados.unwatch(c, ioc, ceph::async::use_blocked[ec]);
  }
  rados.flush_watch(ceph::async::use_blocked);
  {
    std::lock_guard l{mtx};
    sink = nullptr;
  }
  neorados::WriteOp op;
  op.remove();
  ec.clear();
  rados.execute(neorados::Object{oid(rados.instance_id())}, ioc,
		std::move(op), ceph::async::use_blocked[ec]);
}

void Inbox::Callback::operator()(sys::error_code ec, uint64_t notify_id,
				 uint64_t cookie, uint64_t notifier_id,
				 ceph::buffer::list&& bl)
{
  const auto name = oid(in->rados.instance_id());
  if (!ec) {
    auto reply = [in = in, name, notify_id, cookie](int result) {
      rgw_fsio_lock_reply r;
      r.result = result;
      ceph::buffer::list out;
      encode(r, out);
      in->rados.notify_ack(neorados::Object{name}, in->ioc, notify_id, cookie,
			   std::move(out), [](sys::error_code) {});
    };
    int result;
    try {
      rgw_fsio_lock_msg m;
      auto it = bl.cbegin();
      decode(m, it);
      std::lock_guard l{in->mtx};
      if (in->sink && m.type == rgw_fsio_lock_msg::MANDATORY) {
	in->sink->handle_mandatory(m, std::move(reply));
	return;
      }
      result = in->sink ? in->sink->handle(m, notifier_id) : -ESHUTDOWN;
    } catch (const ceph::buffer::error&) {
      result = -EINVAL;
    }
    reply(result);
    return;
  }
  /* the watch failed:  unregister it, then watch again */
  {
    std::lock_guard l{in->mtx};
    if (in->stopping) {
      return;
    }
    in->cookie = 0;
  }
  in->rados.unwatch(cookie, in->ioc, [in = in](sys::error_code) {
    in->watch();
  });
}

void Inbox::watch()
{
  {
    std::lock_guard l{mtx};
    if (stopping) {
      return;
    }
  }
  rados.watch(neorados::Object{oid(rados.instance_id())}, ioc, std::nullopt,
	      Callback{shared_from_this()},
	      [in = shared_from_this()](sys::error_code ec, uint64_t c) {
		std::lock_guard l{in->mtx};
		if (in->stopping) {
		  if (!ec) {
		    in->rados.unwatch(c, in->ioc, [](sys::error_code) {});
		  }
		  return;
		}
		if (ec) {
		  in->retry();
		  return;
		}
		in->cookie = c;
	      });
}

void Inbox::retry()
{
  if (stopping) {
    return;
  }
  auto t = std::make_shared<boost::asio::steady_timer>(rados.get_executor(),
						       std::chrono::seconds(1));
  t->async_wait([in = shared_from_this(), t](sys::error_code ec) {
    if (!ec) {
      in->watch();
    }
  });
}

int send(const DoutPrefixProvider* dpp, neorados::RADOS& rados,
	 const neorados::IOContext& control_ioc, uint64_t incarnation,
	 const rgw_fsio_lock_msg& m, std::chrono::seconds timeout,
	 rgw_fsio_lock_reply* reply)
{
  ceph::buffer::list bl;
  encode(m, bl);
  const auto name = Inbox::oid(incarnation);
  sys::error_code ec;
  auto [replies, missed] =
    rados.notify(neorados::Object{name}, control_ioc, std::move(bl), timeout,
		 ceph::async::use_blocked[ec]);
  if (ec == sys::errc::no_such_file_or_directory) {
    return -ENOENT;
  }
  if (ec && ec != sys::errc::timed_out) {
    ldpp_dout_fmt(dpp, 1, "FSIO:  a message to {}:  {}", name, ec.message());
    return ceph::from_error_code(ec);
  }
  for (const auto& [who, payload] : replies) {
    if (who.first != incarnation) {
      continue;			// only the incarnation's own watch counts
    }
    rgw_fsio_lock_reply r;
    try {
      auto it = payload.cbegin();
      decode(r, it);
    } catch (const ceph::buffer::error&) {
      return -EIO;
    }
    if (reply) {
      *reply = r;
    }
    return 0;
  }
  /* no watch:  an inbox whose incarnation is gone, or did not answer */
  return replies.empty() && missed.empty() ? -ENOENT : -ETIMEDOUT;
}

} // namespace rgw::fsio
