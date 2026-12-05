// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#pragma once

#include "common/Finisher.h"
#include "include/function2.hpp"
#include "driver/rados/rgw_service.h"
#include "driver/rados/rgw_tools.h"


class RGWSI_Zone;

class RGWWatcher;
struct RGWCacheNotifyInfo;
struct rgw_fsio_notify;

class RGWSI_Notify : public RGWServiceInstance
{
  friend class RGWWatcher;
  friend struct RGWServices_Def;

public:
  class CB;
  class FSIOCB;

private:
  RGWSI_Zone *zone_svc{nullptr};
  librados::Rados *rados{nullptr};
  neorados::RADOS *rados_neo{nullptr};
  std::optional<neorados::IOContext> control_ioc;	// FSIO's reads of it
  Finisher finisher;

  ceph::shared_mutex watchers_lock = ceph::make_shared_mutex("watchers_lock");
  rgw_pool control_pool;

  int num_watchers{0};
  std::vector<RGWWatcher> watchers;
  std::set<int> watchers_set;

  bool enabled{false};
  /* the cache uses the watches;  FSIO uses them too when the zonegroup
   * has the fsio feature (FSIO design 4.4) */
  bool have_cache{false};

  double inject_notify_timeout_probability{0};
  uint64_t max_notify_retries = 10;

  std::string get_control_oid(int i);
  rgw_rados_ref pick_control_obj(const std::string& key);

  CB *cb{nullptr};
  FSIOCB *fsio_cb{nullptr};

  bool finalized{false};
  /* constructed always (FSIO design 4.4), so it may be destroyed unstarted:
   * its finisher runs only once started */
  bool finisher_started{false};

  int init_watch(const DoutPrefixProvider *dpp,
                 boost::asio::yield_context yield);
  void finalize_watch(boost::asio::yield_context yield);

  void init(RGWSI_Zone *_zone_svc,
            librados::Rados* rados_,
            neorados::RADOS* rados_neo_,
            bool have_cache_) {
    zone_svc = _zone_svc;
    rados = rados_;
    rados_neo = rados_neo_;
    have_cache = have_cache_;
  }
  int do_start(optional_yield, const DoutPrefixProvider *dpp) override;
  void shutdown() override;

  int unwatch(const DoutPrefixProvider* dpp, rgw_rados_ref& obj,
              uint64_t handle, optional_yield y);
  void add_watcher(int i);
  void remove_watcher(int i);

  /* `ack` answers the notify with `reply`;  FSIO's consumer may take it
   * to answer later, a barrier event's (FSIO design 4.4) */
  int watch_cb(const DoutPrefixProvider *dpp,
               uint64_t notify_id,
               uint64_t cookie,
               uint64_t notifier_id,
               bufferlist& bl,
               bufferlist& reply,
               fu2::unique_function<void(bufferlist&&)>& ack);
  void _set_enabled(bool status);
  void set_enabled(bool status);

  int robust_notify(const DoutPrefixProvider *dpp, rgw_rados_ref& notify_obj,
		    const RGWCacheNotifyInfo& bl, optional_yield y);

  void schedule_context(Context *c);
public:
  RGWSI_Notify(CephContext *cct);

  virtual ~RGWSI_Notify() override;

  class CB {
    public:
      virtual ~CB() {}
      virtual int watch_cb(const DoutPrefixProvider *dpp,
                           uint64_t notify_id,
                           uint64_t cookie,
                           uint64_t notifier_id,
                           bufferlist& bl) = 0;
      virtual void set_enabled(bool status) = 0;
  };

  /* FSIO's consumer (FSIO design 4.4):  a message of its own, decoded;
   * `reply` is the ack's payload.  It may take `ack` to answer later,
   * as for a barrier event;  left, the notify is acked on return */
  class FSIOCB {
    public:
      using Ack = fu2::unique_function<void(bufferlist&&)>;
      virtual ~FSIOCB() {}
      virtual void handle_fsio(const DoutPrefixProvider *dpp,
                               const rgw_fsio_notify& n,
                               uint64_t notifier_id,
                               bufferlist& reply, Ack& ack) = 0;
      virtual void set_enabled(bool status) = 0;
  };

  /* one watcher's ack to an FSIO notify */
  struct fsio_ack {
    uint64_t notifier_id;
    uint64_t cookie;
    bufferlist payload;
  };

  /* whether FSIO may send:  the zonegroup has the fsio feature */
  bool fsio_enabled() const;

  /* FSIO's message to every gateway, through the control object `key`
   * picks, waiting for the acks:  no single-object fallback, which a
   * batch has no object for (FSIO design 4.4);  `acks` the watchers'
   * replies, `timeouts` how many did not answer */
  int distribute(const DoutPrefixProvider *dpp, const std::string& key,
                 const rgw_fsio_notify& n,
                 std::vector<fsio_ack>* acks, size_t* timeouts,
                 optional_yield y);

  /* the watchers of the control object `key` picks:  their client ids */
  int list_watchers(const DoutPrefixProvider *dpp, const std::string& key,
                    std::vector<uint64_t>* ids);

  void register_fsio_cb(FSIOCB *cb);

  int distribute(const DoutPrefixProvider *dpp, const std::string& key, const RGWCacheNotifyInfo& bl,
		 optional_yield y);

  void register_watch_cb(CB *cb);
};
