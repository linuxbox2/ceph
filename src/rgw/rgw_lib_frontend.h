// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#pragma once

#include <boost/container/flat_map.hpp>

#include "include/function2.hpp"

#include "rgw_lib.h"
#include "rgw_file_int.h"

namespace rgw {

  class RGWLibProcess : public RGWProcess {
    RGWAccessKey access_key;
    std::mutex mtx;
    std::condition_variable cv;
    int gen;
    bool shutdown;

    typedef flat_map<RGWLibFS*, RGWLibFS*> FSMAP;
    FSMAP mounted_fs;

    using lock_guard = std::lock_guard<std::mutex>;
    using unique_lock = std::unique_lock<std::mutex>;

  public:
    RGWLibProcess(CephContext* cct, RGWProcessEnv& pe, int num_threads,
		  std::string uri_prefix, RGWFrontendConfig* _conf) :
      RGWProcess(cct, pe, num_threads, std::move(uri_prefix), _conf),
      gen(0), shutdown(false) {}

    void run() override;
    void checkpoint();

    void stop() {
      shutdown = true;
      /* the orderly shutdown's drain (FSIO_RADOS_DESIGN.md §4.3), every
       * export at once, before the driver drops its watches */
      for (const auto& fs: mounted_fs) {
	fs.second->begin_drain();
      }
      const auto deadline = std::chrono::steady_clock::now() +
	RGWLibFS::shutdown_grace(cct);
      for (const auto& fs: mounted_fs) {
	fs.second->finish_drain(deadline);
      }
      for (const auto& fs: mounted_fs) {
	fs.second->stop();
      }
      cv.notify_all();
    }

    /* §7, the conflicting-exports rule, per process:  every mount of a
     * bucket has one delivery mode, "/" counting as every bucket */
    int register_fs(RGWLibFS* fs) {
      lock_guard guard(mtx);
      const auto b = fs->served_bucket();
      for (const auto& [k, other] : mounted_fs) {
	const auto ob = other->served_bucket();
	if ((b.empty() || ob.empty() || b == ob) &&
	    other->fsio_delivery != fs->fsio_delivery) {
	  return -EINVAL;
	}
      }
      mounted_fs.insert(FSMAP::value_type(fs, fs));
      ++gen;
      return 0;
    }

    /* each mounted fs, held while `f` runs, the process lock not held */
    void for_each_fs(fu2::function_view<void(RGWLibFS*)> f) {
      std::vector<RGWLibFS*> held;
      {
	lock_guard guard(mtx);
	for (const auto& fs : mounted_fs) {
	  held.push_back(fs.second->ref());
	}
      }
      for (auto* fs : held) {
	f(fs);
	intrusive_ptr_release(fs);
      }
    }

    void unregister_fs(RGWLibFS* fs) {
      lock_guard guard(mtx);
      FSMAP::iterator it = mounted_fs.find(fs);
      if (it != mounted_fs.end()) {
	mounted_fs.erase(it);
	++gen;
      }
    }

    void enqueue_req(RGWLibRequest* req) {

      lsubdout(g_ceph_context, rgw, 10)
	<< __func__ << " enqueue request req="
	<< std::hex << req << std::dec << dendl;

      req_throttle.get(1);
      req_wq.queue(req);
    } /* enqueue_req */

    /* "regular" requests */
    void handle_request(const DoutPrefixProvider *dpp, RGWRequest* req) override; // async handler, deletes req
    int process_request(RGWLibRequest* req);
    int process_request(RGWLibRequest* req, RGWLibIO* io);
    void set_access_key(RGWAccessKey& key) { access_key = key; }

    /* requests w/continue semantics */
    int start_request(RGWLibContinuedReq* req);
    int finish_request(RGWLibContinuedReq* req);
  }; /* RGWLibProcess */

  class RGWLibFrontend : public RGWProcessFrontend {
  public:
    RGWLibFrontend(RGWProcessEnv& pe, RGWFrontendConfig *_conf)
      : RGWProcessFrontend(pe, _conf) {}
		
    int init() override;

    void stop() override {
      RGWProcessFrontend::stop();
      get_process()->stop();
    }

    RGWLibProcess* get_process() {
      return static_cast<RGWLibProcess*>(pprocess);
    }

    inline void enqueue_req(RGWLibRequest* req) {
      static_cast<RGWLibProcess*>(pprocess)->enqueue_req(req); // async
    }

    inline int execute_req(RGWLibRequest* req) {
      return static_cast<RGWLibProcess*>(pprocess)->process_request(req); // !async
    }

    inline int start_req(RGWLibContinuedReq* req) {
      return static_cast<RGWLibProcess*>(pprocess)->start_request(req);
    }

    inline int finish_req(RGWLibContinuedReq* req) {
      return static_cast<RGWLibProcess*>(pprocess)->finish_request(req);
    }

  }; /* RGWLibFrontend */

} /* namespace rgw */
