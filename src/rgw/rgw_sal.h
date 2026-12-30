// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

/*
 * Ceph - scalable distributed file system
 *
 * Copyright (C) 2019 Red Hat, Inc.
 *
 * This is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License version 2.1, as published by the Free Software
 * Foundation. See file COPYING.
 *
 */

#pragma once

#include <sys/stat.h>
#include <sys/uio.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <boost/intrusive_ptr.hpp>
#include <boost/smart_ptr/intrusive_ref_counter.hpp>

#include "common/tracer.h"
#include "rgw_cksum.h"
#include "rgw_sal_fwd.h"
#include "rgw_lua.h"
#include "rgw_notify_event_type.h"
#include "rgw_req_context.h"
#include "include/function2.hpp"
#include "rgw_fsio_lockf.h"

// FIXME: following subclass dependencies
#include "driver/rados/rgw_datalog_notify.h"

#define RGW_NO_SHARD -1

struct RGWBucketEnt;
class RGWRESTMgr;
class RGWLC;
struct rgw_user_bucket;
class RGWUsageBatch;
class RGWCoroutinesManagerRegistry;
class RGWBucketSyncPolicyHandler;
using RGWBucketSyncPolicyHandlerRef = std::shared_ptr<RGWBucketSyncPolicyHandler>;
class RGWDataSyncStatusManager;
class RGWSyncModuleInstance;
typedef std::shared_ptr<RGWSyncModuleInstance> RGWSyncModuleInstanceRef;
struct RGWCompressionInfo;
struct rgw_pubsub_topics;
struct rgw_pubsub_bucket_topics;
struct RGWZonePlacementInfo;
struct rgw_pubsub_topic;
struct RGWOIDCProviderInfo;
struct RGWRoleInfo;
class RGWGetObj_Filter;

using RGWBucketListNameFilter = std::function<bool (const std::string&)>;


struct rgw_call_ctx;		// include/rados/rgw_file.h

namespace rgw {
  class Aio;
  namespace IAM { struct Policy; }
}

namespace rgw::fsio { class Receiver; class InboxSink; }

namespace rgw::restore {
  class Restore;
  struct RestoreEntry;
}

namespace rgw::lua {
  class Background;
}

class RGWGetDataCB {
public:
  virtual int handle_data(bufferlist& bl, off_t bl_ofs, off_t bl_len) = 0;
  RGWGetDataCB() {}
  virtual ~RGWGetDataCB() {}
};

struct RGWUsageIter {
  std::string read_iter;
  uint32_t index;

  RGWUsageIter() : index(0) {}
};

/**
 * @struct RGWClusterStat
 * Cluster-wide usage information
 */
struct RGWClusterStat {
  /// total device size
  uint64_t kb;
  /// total used
  uint64_t kb_used;
  /// total available/free
  uint64_t kb_avail;
  /// number of objects
  uint64_t num_objects;
};

/**
 * @defgroup RGWSAL RGW Store Abstraction Layer
 *
 * The Store Abstraction Layer is an API that separates the top layer of RGW that
 * handles client protocols (such as S3 or Swift) from the bottom layer of RGW that
 * interacts with a backing store.  It allows the creation of multiple backing stores
 * that can co-exist with a single RGW instance, and allows the creation of stacking
 * layers of translators that can modify operations as they pass down the stack.
 * Examples of translators might be a cache layer, a duplication layer that copies
 * operations to multiple stores, or a policy layer that sends some operations to one
 * store and some to another.
 *
 * The basic unit of a SAL implementation is the Store.  Whether an actual backing store
 * or a translator, there will be a Store implementation that represents it.  Examples
 * are the RadosStore that communicates via RADOS with a Ceph cluster, and the DBStore
 * that uses a SQL db (such as SQLite3) as a backing store.  There is a singleton
 * instance of each Store.
 *
 * Data within RGW is owned by a User.  The User is the unit of authentication and
 * access control.
 *
 * Data within RGW is stored as an Object.  Each Object is a single chunk of data, owned
 * by a single User, contained within a single Bucket.  It has metadata associated with
 * it, such as size, owner, and so on, and a set of key-value attributes that can
 * contain anything needed by the top half.
 *
 * Data with RGW is organized into Buckets.  Each Bucket is owned by a User, and
 * contains Objects.  There is a single, flat layer of Buckets, there is no hierarchy,
 * and each Object is contained in a single Bucket.
 *
 * Instantiations of SAL classes are done as unique pointers, using std::unique_ptr.
 * Instances of these classes are acquired via getters, and it's up to the caller to
 * manage the lifetime.
 *
 * @note Anything using RGWObjContext is subject to change, as that type will not be
 * used in the final API.
 * @{
 */

/**
 * @file rgw_sal.h
 * @brief Base abstractions and API for SAL
 */

namespace rgw { namespace sal {

/**
 * @addtogroup RGWSAL
 * @{
 */

#define RGW_SAL_VERSION 1

class MPSerializer;
class GCChain;
class RGWRole;

enum AttrsMod {
  ATTRSMOD_NONE    = 0,
  ATTRSMOD_REPLACE = 1,
  ATTRSMOD_MERGE   = 2,
  ATTRSMOD_RENAME  = 3		/* an NFS rename's copy:  MERGE, the source's ACL */
};

/** inflight/fsio-rename.md P-3.4:  an NFS rename's copy, from RGWCopyObj to
 *  the driver's head write.  The destination's ID tag as the renamer read
 *  it before its hold, which the write requires (empty:  the name absent);
 *  and the source's, as the copy read it, which the unlink requires */
struct FSIORenameCopy {
  ceph::buffer::list dst_id_tag;
  /* versioned (3b, V-4):  the destination's current version as read, which
   * the copy's link requires:  none, a version, or a delete marker */
  bool dst_current = false;
  std::string dst_instance;
  bool dst_delete_marker = false;
  ceph::buffer::list src_id_tag;	// set by the copy
  std::string src_instance;		// set by the copy:  the version it read
};

/** inflight/fsio-rename.md P-7:  an NFS rename's unlink of its source:  the
 *  renamer's handle, whose hold the unlink requires, and the source's ID
 *  tag as the copy read it, which it requires in place of the one read
 *  now;  a failed guard fails the unlink, not retried */
struct FSIORenameUnlink {
  uint64_t incarnation = 0;
  uint64_t handle = 0;
  ceph::buffer::list src_id_tag;
  std::string src_instance;	// versioned (V-3):  the version the copy read
};

static constexpr uint32_t FLAG_LOG_OP = 0x0001;
static constexpr uint32_t FLAG_PREVENT_VERSIONING = 0x0002;

// if cannot do all elements of op, do as much as possible (e.g.,
// delete object where head object is missing)
static constexpr uint32_t FLAG_FORCE_OP = 0x0004;
static constexpr uint32_t FLAG_SKIP_UPDATE_OLH = 0x0008;
/* set_obj_attrs():  the request's user metadata (RGW_ATTR_META_PREFIX)
 * replaces the object's, atomically where the driver can;  delattrs still
 * names what the caller read, for a driver that cannot */
static constexpr uint32_t FLAG_PREFIX_REPLACE = 0x0010;

enum class RGWRestoreStatus : uint8_t {
  None  = 0,
  RestoreAlreadyInProgress = 1,
  CloudRestored = 2,
  RestoreFailed = 3
};

std::string_view rgw_restore_status_dump(rgw::sal::RGWRestoreStatus status);

enum class RGWRestoreType : uint8_t {
  None = 0,
  Temporary = 1,
  Permanent = 2
};

std::string_view rgw_restore_type_dump(rgw::sal::RGWRestoreType type);

// a simple streaming data processing abstraction
/**
 * @brief A simple streaming data processing abstraction
 */
class DataProcessor {
 public:
  virtual ~DataProcessor() {}

  /**
   * @brief Consume a bufferlist in its entirety at the given object offset.
   *
   * An empty bufferlist is given to request that any buffered data be flushed, though this doesn't
   * wait for completions
   */
  virtual int process(bufferlist&& data, uint64_t offset) = 0;
};

/**
 * @brief a data consumer that writes an object in a bucket
 */
class ObjectProcessor : public DataProcessor {
 public:
  /** prepare to start processing object data */
  virtual int prepare(optional_yield y) = 0;

  /** complete the operation and make its result visible to clients */
  virtual int complete(size_t accounted_size, const std::string& etag,
                       ceph::real_time *mtime, ceph::real_time set_mtime,
                       std::map<std::string, bufferlist>& attrs,
		       const std::optional<rgw::cksum::Cksum>& cksum,
                       ceph::real_time delete_at,
                       const char *if_match, const char *if_nomatch,
                       const std::string *user_data,
                       rgw_zone_set *zones_trace, bool *canceled,
                       const req_context& rctx,
                       uint32_t flags) = 0;
};

/**
 * @brief A list of buckets
 *
 * This is the result from a bucket listing operation.
 */
struct BucketList {
  /// The list of results, sorted by bucket name
  std::vector<RGWBucketEnt> buckets;
  /// The next marker to resume listing, or empty
  std::string next_marker;
};

/// A list of roles
struct RoleList {
  /// The list of results, sorted by name
  std::vector<RGWRoleInfo> roles;
  /// The next marker to resume listing, or empty
  std::string next_marker;
};

/// A list of users
struct UserList {
  /// The list of results, sorted by name
  std::vector<RGWUserInfo> users;
  /// The next marker to resume listing, or empty
  std::string next_marker;
};

/// A list of groups
struct GroupList {
  /// The list of results, sorted by name
  std::vector<RGWGroupInfo> groups;
  /// The next marker to resume listing, or empty
  std::string next_marker;
};

/// A list of topic names
struct TopicList {
  /// The list of results, sorted by name
  std::vector<std::string> topics;
  /// The next marker to resume listing, or empty
  std::string next_marker;
};

/**
 * @brief A factory for DataProcessor instances
 *
 * This factory is used to create DataProcessor instances that can process data
 * in a streaming fashion. It is used by the RGWGetDataCB interface to allow
 * data to be processed as it is read from the backing store.
 * The factory is responsible for passing the read data to the DataProcessor
 * passed through the set_writer() method.
 */
class DataProcessorFactory {
 public:
  DataProcessorFactory() {}
  virtual ~DataProcessorFactory() {}

  virtual int set_writer(DataProcessor* writer,
                         Attrs& attrs,
                         const DoutPrefixProvider *dpp,
                         optional_yield y) = 0;
  virtual RGWGetObj_Filter* get_filter() = 0;
  virtual bool need_copy_data() = 0;
  virtual void finalize_attrs(Attrs& attrs) { /* default implementation does nothing */ }

  /*
   * Override the accounted size for the bucket index.  Called after
   * finalize_attrs().  Returns the logical object size when the
   * factory knows better than the default heuristic, e.g. after
   * decompressing data whose recompression was a no-op.
   */
  virtual uint64_t get_accounted_size(uint64_t default_size) {
    return default_size;
  }
};

/**
 * @brief Base singleton representing a Store or Filter
 *
 * The Driver is the base abstraction of the SAL layer.  It represents a base storage
 * mechanism, or a intermediate stacking layer.  There is a single instance of a given
 * Driver per RGW, and this Driver mediates all access to it's backing.
 *
 * A Driver contains, loosely, @a User, @a Bucket, and @a Object entities.  The @a Object
 * contains data, and it's associated metadata.  The @a Bucket contains Objects, and
 * metadata about the bucket.  Both Buckets and Objects are owned by a @a User, which is
 * the basic unit of access control.
 *
 * A Driver also has metadata and some global responsibilities.  For example, a driver is
 * responsible for managing the LifeCycle activities for it's data.
 */
class Driver {
  public:
    Driver() {}
    virtual ~Driver() = default;

    virtual bool have_fsio() const { return false; } /* Supports POSIX-style positional i/o */

    /** Post-creation initialization of driver */
    virtual int initialize(CephContext *cct, const DoutPrefixProvider *dpp) = 0;
    /** Name of this driver provider (e.g., "rados") */
    virtual const std::string get_name() const = 0;
    /** Get cluster unique identifier */
    virtual std::string get_cluster_id(const DoutPrefixProvider* dpp,  optional_yield y) = 0;
    /** Get a User from a rgw_user.  Does not query driver for user info, so quick */
    virtual std::unique_ptr<User> get_user(const rgw_user& u) = 0;
    /** Lookup a User by access key.  Queries driver for user info. */
    virtual int get_user_by_access_key(const DoutPrefixProvider* dpp, const std::string& key, optional_yield y, std::unique_ptr<User>* user) = 0;
    /** Lookup a User by email address.  Queries driver for user info. */
    virtual int get_user_by_email(const DoutPrefixProvider* dpp, const std::string& email, optional_yield y, std::unique_ptr<User>* user) = 0;
    /** Lookup a User by swift username.  Queries driver for user info. */
    virtual int get_user_by_swift(const DoutPrefixProvider* dpp, const std::string& user_str, optional_yield y, std::unique_ptr<User>* user) = 0;

    /** Lookup RGWAccountInfo by id */
    virtual int load_account_by_id(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   std::string_view id,
                                   RGWAccountInfo& info,
                                   Attrs& attrs,
                                   RGWObjVersionTracker& objv) = 0;
    /** Lookup RGWAccountInfo by name */
    virtual int load_account_by_name(const DoutPrefixProvider* dpp,
                                     optional_yield y,
                                     std::string_view tenant,
                                     std::string_view name,
                                     RGWAccountInfo& info,
                                     Attrs& attrs,
                                     RGWObjVersionTracker& objv) = 0;
    /** Lookup RGWAccountInfo by email address */
    virtual int load_account_by_email(const DoutPrefixProvider* dpp,
                                      optional_yield y,
                                      std::string_view email,
                                      RGWAccountInfo& info,
                                      Attrs& attrs,
                                      RGWObjVersionTracker& objv) = 0;
    /** Write or overwrite an account */
    virtual int store_account(const DoutPrefixProvider* dpp,
                              optional_yield y, bool exclusive,
                              const RGWAccountInfo& info,
                              const RGWAccountInfo* old_info,
                              const Attrs& attrs,
                              RGWObjVersionTracker& objv) = 0;
    /** Delete an account */
    virtual int delete_account(const DoutPrefixProvider* dpp,
                               optional_yield y,
                               const RGWAccountInfo& info,
                               RGWObjVersionTracker& objv) = 0;

    /** Load cumulative bucket storage stats for the given owner */
    virtual int load_stats(const DoutPrefixProvider* dpp,
                           optional_yield y,
                           const rgw_owner& owner,
                           RGWStorageStats& stats,
                           ceph::real_time& last_synced,
                           ceph::real_time& last_updated) = 0;
    /** Load owner storage stats asynchronously */
    virtual int load_stats_async(const DoutPrefixProvider* dpp,
                                 const rgw_owner& owner,
                                 boost::intrusive_ptr<ReadStatsCB> cb) = 0;
    /** Recalculate the sum of bucket stats */
    virtual int reset_stats(const DoutPrefixProvider *dpp,
                            optional_yield y,
                            const rgw_owner& owner) = 0;
    /** Finish syncing owner stats by updating last_synced timestamp */
    virtual int complete_flush_stats(const DoutPrefixProvider* dpp,
                                     optional_yield y,
                                     const rgw_owner& owner) = 0;

    /** Look up the owner (user or account) for the given email address */
    virtual int load_owner_by_email(const DoutPrefixProvider* dpp,
                                    optional_yield y,
                                    std::string_view email,
                                    rgw_owner& owner) = 0;

    /** Count the number of roles belonging to the given account. */
    virtual int count_account_roles(const DoutPrefixProvider* dpp,
                                    optional_yield y,
                                    std::string_view account_id,
                                    uint32_t& count) = 0;
    /** Return a paginated listing of the account's roles. */
    virtual int list_account_roles(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   std::string_view account_id,
                                   std::string_view path_prefix,
                                   std::string_view marker,
                                   uint32_t max_items,
                                   RoleList& listing) = 0;

    /** Load an account's user by username. */
    virtual int load_account_user_by_name(const DoutPrefixProvider* dpp,
                                          optional_yield y,
                                          std::string_view account_id,
                                          std::string_view tenant,
                                          std::string_view username,
                                          std::unique_ptr<User>* user) = 0;
    /** Count the number of users belonging to the given account. */
    virtual int count_account_users(const DoutPrefixProvider* dpp,
                                    optional_yield y,
                                    std::string_view account_id,
                                    uint32_t& count) = 0;
    /** Return a paginated listing of the account's users. */
    virtual int list_account_users(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   std::string_view account_id,
                                   std::string_view tenant,
                                   std::string_view path_prefix,
                                   std::string_view marker,
                                   uint32_t max_items,
                                   UserList& listing) = 0;

    /// @group Group
    ///@{
    /** Load an account's group by id. */
    virtual int load_group_by_id(const DoutPrefixProvider* dpp,
                                 optional_yield y,
                                 std::string_view id,
                                 RGWGroupInfo& info, Attrs& attrs,
                                 RGWObjVersionTracker& objv) = 0;
    /** Load an account's group by name. */
    virtual int load_group_by_name(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   std::string_view account_id,
                                   std::string_view name,
                                   RGWGroupInfo& info, Attrs& attrs,
                                   RGWObjVersionTracker& objv) = 0;
    /** Write or overwrite a group. */
    virtual int store_group(const DoutPrefixProvider* dpp, optional_yield y,
                            const RGWGroupInfo& info, const Attrs& attrs,
                            RGWObjVersionTracker& objv, bool exclusive,
                            const RGWGroupInfo* old_info) = 0;
    /** Remove a group. */
    virtual int remove_group(const DoutPrefixProvider* dpp, optional_yield y,
                             const RGWGroupInfo& info,
                             RGWObjVersionTracker& objv) = 0;
    /** Return a paginated listing of the group's users. */
    virtual int list_group_users(const DoutPrefixProvider* dpp,
                                 optional_yield y,
                                 std::string_view tenant,
                                 std::string_view id,
                                 std::string_view marker,
                                 uint32_t max_items,
                                 UserList& listing) = 0;
    /** Count the number of groups belonging to the given account. */
    virtual int count_account_groups(const DoutPrefixProvider* dpp,
                                     optional_yield y,
                                     std::string_view account_id,
                                     uint32_t& count) = 0;
    /** Return a paginated listing of the account's groups. */
    virtual int list_account_groups(const DoutPrefixProvider* dpp,
                                    optional_yield y,
                                    std::string_view account_id,
                                    std::string_view path_prefix,
                                    std::string_view marker,
                                    uint32_t max_items,
                                    GroupList& listing) = 0;
    ///@}

    /** Get a basic Object.  This Object is not looked up, and is incomplete, since is
     * does not have a bucket.  This should only be used when an Object is needed before
     * there is a Bucket, otherwise use the get_object() in the Bucket class. */
    virtual std::unique_ptr<Object> get_object(const rgw_obj_key& k) = 0;
    /** Get a Bucket by info.  Does not query the driver, just uses the give bucket info. */
    virtual std::unique_ptr<Bucket> get_bucket(const RGWBucketInfo& i) = 0;
    /** Load a Bucket by key.  Queries driver for bucket info.  On -ENOENT, the
     * bucket must still be allocated to support bucket->create(). */
    virtual int load_bucket(const DoutPrefixProvider* dpp, const rgw_bucket& b,
                            std::unique_ptr<Bucket>* bucket, optional_yield y) = 0;
    /** List the buckets of a given owner */
    virtual int list_buckets(const DoutPrefixProvider* dpp,
			     const rgw_owner& owner, const std::string& tenant,
			     const std::string& marker, const std::string& end_marker,
			     uint64_t max, bool need_stats, BucketList& buckets,
			     optional_yield y) = 0;
    /** For multisite, this driver is the zone's master */
    virtual bool is_meta_master() = 0;
    /** Get zone info for this driver */
    virtual Zone* get_zone() = 0;
    /** Get a unique ID specific to this zone. */
    virtual std::string zone_unique_id(uint64_t unique_num) = 0;
    /** Get a unique Swift transaction ID specific to this zone */
    virtual std::string zone_unique_trans_id(const uint64_t unique_num) = 0;
    /** Lookup a zonegroup by ID */
    virtual int get_zonegroup(const std::string& id, std::unique_ptr<ZoneGroup>* zonegroup) = 0;
    /** List all zones in all zone groups by ID */
    virtual int list_all_zones(const DoutPrefixProvider* dpp, std::list<std::string>& zone_ids) = 0;
    /** Get statistics about the cluster represented by this driver */
    virtual int cluster_stat(RGWClusterStat& stats) = 0;
    /** Get a @a Lifecycle object. Used to manage/run lifecycle transitions */
    virtual std::unique_ptr<Lifecycle> get_lifecycle(void) = 0;
    /** Get a @a Restore object. Used to manage/run restore objects */
    virtual std::unique_ptr<Restore> get_restore(void) = 0;
    /** Reset the temporarily restored objects which are expired */
    virtual bool process_expired_objects(const DoutPrefixProvider *dpp, optional_yield y) = 0;

     /** Get a @a Notification object.  Used to communicate with non-RGW daemons, such as
      * management/tracking software */
    /** RGWOp variant */
    virtual std::unique_ptr<Notification> get_notification(rgw::sal::Object* obj, rgw::sal::Object* src_obj, req_state* s,
        rgw::notify::EventType event_type, optional_yield y, const std::string* object_name=nullptr) = 0;
    /** No-req_state variant (e.g., rgwlc) */
    virtual std::unique_ptr<Notification> get_notification(
        const DoutPrefixProvider* dpp,
        rgw::sal::Object* obj,
        rgw::sal::Object* src_obj,
        const rgw::notify::EventTypeList& event_types,
        rgw::sal::Bucket* _bucket,
        std::string& _user_id,
        std::string& _user_tenant,
        std::string& _req_id,
        optional_yield y) = 0;
    /** Read the topic config entry into @a data and (optionally) @a objv_tracker */
    virtual int read_topics(const std::string& tenant, rgw_pubsub_topics& topics, RGWObjVersionTracker* objv_tracker,
        optional_yield y, const DoutPrefixProvider *dpp) = 0;
    /** check if the v1 topics object exists */
    virtual int stat_topics_v1(const std::string& tenant, optional_yield y, const DoutPrefixProvider *dpp) = 0;
    /** Write @a info and (optionally) @a objv_tracker into the config */
    virtual int write_topics(const std::string& tenant, const rgw_pubsub_topics& topics, RGWObjVersionTracker* objv_tracker,
        optional_yield y, const DoutPrefixProvider *dpp) = 0;
    /** Remove the topic config, optionally a specific version */
    virtual int remove_topics(const std::string& tenant, RGWObjVersionTracker* objv_tracker,
        optional_yield y,const DoutPrefixProvider *dpp) = 0;
    /** Read the topic config entry into data and (optionally) objv_tracker */
    virtual int read_topic_v2(const std::string& topic_name,
                              const std::string& tenant,
                              rgw_pubsub_topic& topic,
                              RGWObjVersionTracker* objv_tracker,
                              optional_yield y,
                              const DoutPrefixProvider* dpp) = 0;
    /** Write topic info and @a objv_tracker into the config */
    virtual int write_topic_v2(const rgw_pubsub_topic& topic, bool exclusive,
                               RGWObjVersionTracker& objv_tracker,
                               optional_yield y,
                               const DoutPrefixProvider* dpp) = 0;
    /** Remove the topic config, optionally a specific version */
    virtual int remove_topic_v2(const std::string& topic_name,
                                const std::string& tenant,
                                RGWObjVersionTracker& objv_tracker,
                                optional_yield y,
                                const DoutPrefixProvider* dpp) = 0;
    /** Return a paginated listing of the account's topic names */
    virtual int list_account_topics(const DoutPrefixProvider* dpp,
                                    optional_yield y,
                                    std::string_view account_id,
                                    std::string_view marker,
                                    uint32_t max_items,
                                    TopicList& listing) = 0;

    // TODO: backends should manage persistent topic queues internally on
    // write_topic_v2()/remove_topic_v2()
    virtual int add_persistent_topic(const DoutPrefixProvider* dpp,
                                     optional_yield y,
                                     const std::string& topic_queue) = 0;
    virtual int remove_persistent_topic(const DoutPrefixProvider* dpp,
                                        optional_yield y,
                                        const std::string& topic_queue) = 0;

    /** Update the bucket-topic mapping in the store, if |add_mapping|=true then
     * adding the |bucket_key| |topic| mapping to store, else delete the
     * |bucket_key| |topic| mapping from the store.  The |bucket_key| is
     * in the format |tenant_name + "/" + bucket_name| if tenant is not empty
     * else |bucket_name|*/
    virtual int update_bucket_topic_mapping(const rgw_pubsub_topic& topic,
                                            const std::string& bucket_key,
                                            bool add_mapping,
                                            optional_yield y,
                                            const DoutPrefixProvider* dpp) = 0;
    /** Remove the |bucket_key| from bucket-topic mapping in the store, for all
    the topics under |bucket_topics|*/
    virtual int remove_bucket_mapping_from_topics(
        const rgw_pubsub_bucket_topics& bucket_topics,
        const std::string& bucket_key,
        optional_yield y,
        const DoutPrefixProvider* dpp) = 0;
    /** Get the bucket-topic mapping from the backend store. The |bucket_keys|
     * are in the format |tenant_name + "/" + bucket_name| if tenant is not
     * empty else |bucket_name|*/
    virtual int get_bucket_topic_mapping(const rgw_pubsub_topic& topic,
                                         std::set<std::string>& bucket_keys,
                                         optional_yield y,
                                         const DoutPrefixProvider* dpp) = 0;
    /** Get access to the lifecycle management thread */
    virtual RGWLC* get_rgwlc(void) = 0;
    /** Get access to the tier restore management thread */
    virtual rgw::restore::Restore* get_rgwrestore(void) = 0;   
    /** Get access to the coroutine registry.  Used to create new coroutine managers */
    virtual RGWCoroutinesManagerRegistry* get_cr_registry() = 0;

    /** Log usage data to the driver.  Usage data is things like bytes sent/received and
     * op count */
    virtual int log_usage(const DoutPrefixProvider *dpp, std::map<rgw_user_bucket, RGWUsageBatch>& usage_info, optional_yield y) = 0;
    /** Log OP data to the driver.  Data is opaque to SAL */
    virtual int log_op(const DoutPrefixProvider *dpp, std::string& oid, bufferlist& bl) = 0;
    /** Register this driver to the service map.  Somewhat Rados specific; may be removed*/
    virtual int register_to_service_map(const DoutPrefixProvider *dpp, const std::string& daemon_type,
					const std::map<std::string, std::string>& meta) = 0;
    /** Get default quota info.  Used as fallback if a user or bucket has no quota set*/
    virtual void get_quota(RGWQuota& quota) = 0;
    /** Get global rate limit configuration*/
    virtual void get_ratelimit(RGWRateLimitInfo& bucket_ratelimit, RGWRateLimitInfo& user_ratelimit,
      RGWRateLimitInfo& account_ratelimit, RGWRateLimitInfo& anon_ratelimit) = 0;
    /** Enable or disable a set of bucket.  e.g. if a User is suspended */
    virtual int set_buckets_enabled(const DoutPrefixProvider* dpp, std::vector<rgw_bucket>& buckets, bool enabled, optional_yield y) = 0;
    /** Get a new request ID */
    virtual uint64_t get_new_req_id() = 0;
    /** Get a handler for bucket sync policy. */
    virtual int get_sync_policy_handler(const DoutPrefixProvider* dpp,
					std::optional<rgw_zone_id> zone,
					std::optional<rgw_bucket> bucket,
					RGWBucketSyncPolicyHandlerRef* phandler,
					optional_yield y) = 0;
    /** Get a status manager for bucket sync */
    virtual RGWDataSyncStatusManager* get_data_sync_manager(const rgw_zone_id& source_zone) = 0;
    /** Wake up sync threads for bucket metadata sync */
    virtual void wakeup_meta_sync_shards(std::set<int>& shard_ids) = 0;
    /** Wake up sync threads for bucket data sync */
    virtual void wakeup_data_sync_shards(const DoutPrefixProvider *dpp, const rgw_zone_id& source_zone, boost::container::flat_map<int, boost::container::flat_set<rgw_data_notify_entry>>& shard_ids) = 0;
    /** Clear all usage statistics globally */
    virtual int clear_usage(const DoutPrefixProvider *dpp, optional_yield y) = 0;
    /** Get usage statistics for all users and buckets */
    virtual int read_all_usage(const DoutPrefixProvider *dpp, uint64_t start_epoch, uint64_t end_epoch,
			       uint32_t max_entries, bool* is_truncated,
			       RGWUsageIter& usage_iter,
			       std::map<rgw_user_bucket, rgw_usage_log_entry>& usage) = 0;
    /** Trim usage log for all users and buckets */
    virtual int trim_all_usage(const DoutPrefixProvider *dpp, uint64_t start_epoch, uint64_t end_epoch, optional_yield y) = 0;
    /** Get a configuration value for the given name */
    virtual int get_config_key_val(std::string name, bufferlist* bl) = 0;
    /** Start a metadata listing of the given section */
    virtual int meta_list_keys_init(const DoutPrefixProvider *dpp, const std::string& section, const std::string& marker, void** phandle) = 0;
    /** Get the next key from a metadata list */
    virtual int meta_list_keys_next(const DoutPrefixProvider *dpp, void* handle, int max, std::list<std::string>& keys, bool* truncated) = 0;
    /** Complete a metadata listing */
    virtual void meta_list_keys_complete(void* handle) = 0;
    /** Get the marker associated with the current metadata listing */
    virtual std::string meta_get_marker(void* handle) = 0;
    /** Remove a specific metadata key */
    virtual int meta_remove(const DoutPrefixProvider* dpp, std::string& metadata_key, optional_yield y) = 0;
    /** Get an instance of the Sync module for bucket sync */
    virtual const RGWSyncModuleInstanceRef& get_sync_module() = 0;
    /** Get the ID of the current host */
    virtual std::string get_host_id() = 0;
    /** Get a Lua script manager for running lua scripts and reloading packages */
    virtual std::unique_ptr<LuaManager> get_lua_manager(const std::string& luarocks_path) = 0;
    /** Get an IAM Role by name etc. */
    virtual std::unique_ptr<RGWRole> get_role(std::string name,
					      std::string tenant,
					      rgw_account_id account_id,
					      std::string path="",
					      std::string trust_policy="",
					      std::string description="",
					      std::string max_session_duration_str="",
                std::multimap<std::string,std::string> tags={}) = 0;
    /** Get an IAM Role by ID */
    virtual std::unique_ptr<RGWRole> get_role(std::string id) = 0;
    virtual std::unique_ptr<RGWRole> get_role(const RGWRoleInfo& info) = 0;
    /** Get all IAM Roles optionally filtered by path */
    virtual int list_roles(const DoutPrefixProvider *dpp,
			   optional_yield y,
			   const std::string& tenant,
			   const std::string& path_prefix,
			   const std::string& marker,
			   uint32_t max_items,
			   RoleList& listing) = 0;
    virtual int store_oidc_provider(const DoutPrefixProvider* dpp,
                                    optional_yield y,
                                    const RGWOIDCProviderInfo& info,
                                    bool exclusive,
                                    RGWObjVersionTracker* objv_tracker) = 0;
    virtual int load_oidc_provider(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   std::string_view tenant,
                                   std::string_view url,
                                   RGWOIDCProviderInfo& info,
                                   RGWObjVersionTracker* objv_tracker) = 0;
    virtual int delete_oidc_provider(const DoutPrefixProvider* dpp,
                                     optional_yield y,
                                     std::string_view tenant,
                                     std::string_view url) = 0;
    /** Get all Open ID Connector providers, optionally filtered by tenant  */
    virtual int get_oidc_providers(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   std::string_view tenant,
                                   std::vector<RGWOIDCProviderInfo>& providers) = 0;
    /** Get a Writer that appends to an object */
    virtual std::unique_ptr<Writer> get_append_writer(const DoutPrefixProvider *dpp,
				  optional_yield y,
				  rgw::sal::Object* obj,
				  const ACLOwner& owner,
				  const rgw_placement_rule *ptail_placement_rule,
				  const std::string& unique_tag,
				  uint64_t position,
				  uint64_t *cur_accounted_size) = 0;
    /** Get a Writer that atomically writes an entire object */
    virtual std::unique_ptr<Writer> get_atomic_writer(const DoutPrefixProvider *dpp,
				  optional_yield y,
				  rgw::sal::Object* obj,
				  const ACLOwner& owner,
				  const rgw_placement_rule *ptail_placement_rule,
				  uint64_t olh_epoch,
				  const std::string& unique_tag) = 0;

    /** Get the compression type of a placement rule */
    virtual const std::string& get_compression_type(const rgw_placement_rule& rule) = 0;
    /** Check to see if this placement rule is valid */
    virtual bool valid_placement(const rgw_placement_rule& rule) = 0;

    /** Load a VectorBucket by key.  Queries driver for vector bucket info.  On -ENOENT, the
     * bucket must still be allocated to support bucket->create(). */
    virtual int load_vector_bucket(const DoutPrefixProvider* dpp, const rgw_bucket& b,
                            std::unique_ptr<VectorBucket>* bucket, optional_yield y) = 0;
    /** List the vector buckets of a given owner. "ns" is the namespace of the vector
     * buckets: the ID of the account when the owner is an account, and the tenant
     * of the owner otherwise */
    virtual int list_vector_buckets(const DoutPrefixProvider* dpp,
			     const rgw_owner& owner, const std::string& ns,
			     const std::string& marker, const std::string& end_marker,
			     uint64_t max, BucketList& buckets,
			     optional_yield y) = 0;

    /** Shut down background tasks, to be called while Asio is running. */
    virtual void shutdown(void) { };

    /** Clean up a driver for termination */
    virtual void finalize(void) = 0;

    /** Get the Ceph context associated with this driver.  May be removed. */
    virtual CephContext* ctx(void) = 0;

    /** Register admin APIs unique to this driver */
    virtual void register_admin_apis(RGWRESTMgr* mgr) = 0;

    /** Send a driver-level hint with optional parameters.
     *  Hints are string-keyed, extensible commands for debug, testing,
     *  and administrative operations that don't warrant dedicated SAL
     *  methods.  Returns 0 on success, -ENOTSUP if unrecognized.
     *
     *  If out is non-null the hint may fill it with results, which is
     *  what lets a hint assert on driver state rather than only act on
     *  it.  Keeping it symmetric with params (string to string both
     *  ways) means a caller can serialize the result without any type
     *  machinery;  a hint needing structure can put JSON in a value. */
    virtual int driver_hint(const DoutPrefixProvider* dpp,
                            const std::string& hint,
                            const std::map<std::string, std::string>& params,
                            std::map<std::string, std::string>* out = nullptr) {
      return -ENOTSUP;
    }

    /** FSIO_RADOS_DESIGN.md §4.4:  where other gateways' FSIO changes go,
     *  a librgw process's receiver;  a driver with no notify has none to
     *  deliver */
    virtual void set_fsio_receiver(rgw::fsio::Receiver* r) {}
    /** FSIO_LOCKING_DESIGN.md §4.3:  where this gateway's inbox delivers,
     *  a librgw process's lock events;  a driver with no notify has no
     *  inbox */
    virtual void set_fsio_lock_sink(rgw::fsio::InboxSink* s) {}
    /** FSIO_RADOS_DESIGN.md §4.4:  a barrier:  returns once every FSIO
     *  change this process made before it has been applied by every live
     *  FSIO gateway;  a librgw call through a reliable export ends with
     *  it.  A driver with no notify has nothing to wait for */
    virtual int fsio_barrier(const DoutPrefixProvider* dpp) { return 0; }
    /** FSIO_LOCKING_DESIGN.md §9:  the caller's grace period has ended:
     *  the lock state of this gateway's predecessors no client reclaimed
     *  is dropped (rgw_grace_ended()) */
    virtual int fsio_grace_ended(const DoutPrefixProvider* dpp) { return 0; }
    /** §9 (R3, provisional):  the heads this gateway's predecessors held
     *  state on, by bucket and key name, as their open hints list
     *  them:  a restarted gateway looks them up before its grace, so the
     *  handles its clients reclaim by are found */
    virtual int fsio_predecessor_heads(
      const DoutPrefixProvider* dpp,
      std::vector<std::pair<rgw_bucket, std::string>>* heads) { return 0; }
    /** §9 (R6, DECISIONS 2026-12-12):  the heads the dead incarnations
     *  with an unended reclaim window, or one still pending (presumed
     *  dead, no record yet), held state on, as their open hints
     *  list them:  a handle a failed-over client presents is found among
     *  them */
    virtual int fsio_window_heads(
      const DoutPrefixProvider* dpp,
      std::vector<std::pair<rgw_bucket, std::string>>* heads) { return 0; }
}; // class Driver


/// \brief Ref-counted callback object for User/Bucket read_stats_async().
class ReadStatsCB : public boost::intrusive_ref_counter<ReadStatsCB> {
 public:
  virtual ~ReadStatsCB() {}
  virtual void handle_response(int r, const RGWStorageStats& stats) = 0;
};

/**
 * @brief User abstraction
 *
 * This represents a user.  In general, there will be a @a User associated with an OP
 * (the user performing the OP), and potentially several others acting as owners.
 * Lifetime of a User is a bit tricky , since it must last as long as any Buckets
 * associated with it.  A User has associated metadata, including a set of key/value
 * attributes, and statistics (including usage) about the User.
 */
class User {
  public:
    User() {}
    virtual ~User() = default;

    /** Clone a copy of this user.  Used when modification is necessary of the copy */
    virtual std::unique_ptr<User> clone() = 0;

    /** Get the display name for this User */
    virtual std::string& get_display_name() = 0;
    /** Get the tenant name for this User */
    virtual const std::string& get_tenant() = 0;
    /** Set the tenant name for this User */
    virtual void set_tenant(std::string& _t) = 0;
    /** Get the namespace for this User */
    virtual const std::string& get_ns() = 0;
    /** Set the namespace for this User */
    virtual void set_ns(std::string& _ns) = 0;
    /** Clear the namespace for this User */
    virtual void clear_ns() = 0;
    /** Get the full ID for this User */
    virtual const rgw_user& get_id() const = 0;
    /** Get the type of this User */
    virtual uint32_t get_type() const = 0;
    /** Get the maximum number of buckets allowed for this User */
    virtual int32_t get_max_buckets() const = 0;
    /** Set the maximum number of buckets allowed for this User */
    virtual void set_max_buckets(int32_t _max_buckets) = 0;
    /** Set quota info */
    virtual void set_info(RGWQuotaInfo& _quota) = 0;
    /** Get the capabilities for this User */
    virtual const RGWUserCaps& get_caps() const = 0;
    /** Get the version tracker for this User */
    virtual RGWObjVersionTracker& get_version_tracker() = 0;
    /** Get the cached attributes for this User */
    virtual Attrs& get_attrs() = 0;
    /** Set the cached attributes fro this User */
    virtual void set_attrs(Attrs& _attrs) = 0;
    /** Check if a User is empty */
    virtual bool empty() const = 0;
    /** Check if a User pointer is empty */
    static bool empty(const User* u) { return (!u || u->empty()); }
    /** Check if a User unique_pointer is empty */
    static bool empty(const std::unique_ptr<User>& u) { return (!u || u->empty()); }
    /** Read the User attributes from the backing Store */
    virtual int read_attrs(const DoutPrefixProvider* dpp, optional_yield y) = 0;
    /** Set the attributes in attrs, leaving any other existing attrs set, and
     * write them to the backing store; a merge operation */
    virtual int merge_and_store_attrs(const DoutPrefixProvider* dpp, Attrs& new_attrs, optional_yield y) = 0;
    /** Read detailed usage stats for this User from the backing store */
    virtual int read_usage(const DoutPrefixProvider *dpp, uint64_t start_epoch,
			   uint64_t end_epoch, uint32_t max_entries,
			   bool* is_truncated, RGWUsageIter& usage_iter,
			   std::map<rgw_user_bucket, rgw_usage_log_entry>& usage) = 0;
    /** Trim User usage stats to the given epoch range */
    virtual int trim_usage(const DoutPrefixProvider *dpp, uint64_t start_epoch, uint64_t end_epoch, optional_yield y) = 0;

    /** Load this User from the backing store.  requires ID to be set, fills all other fields. */
    virtual int load_user(const DoutPrefixProvider* dpp, optional_yield y) = 0;
    /** Store this User to the backing store */
    virtual int store_user(const DoutPrefixProvider* dpp, optional_yield y, bool exclusive, RGWUserInfo* old_info = nullptr) = 0;
    /** Remove this User from the backing store */
    virtual int remove_user(const DoutPrefixProvider* dpp, optional_yield y) = 0;
    /** Verify multi-factor authentication for this user */
    virtual int verify_mfa(const std::string& mfa_str, bool* verified, const DoutPrefixProvider* dpp, optional_yield y) = 0;
    /** Return a paginated listing of the user's groups. */
    virtual int list_groups(const DoutPrefixProvider* dpp, optional_yield y,
                            std::string_view marker, uint32_t max_items,
                            GroupList& listing) = 0;

    /* dang temporary; will be removed when User is complete */
    virtual RGWUserInfo& get_info() = 0;
    virtual const RGWUserInfo& get_info() const = 0;

    /** Print the User to @a out */
    virtual void print(std::ostream& out) const = 0;

    friend inline std::ostream& operator<<(std::ostream& out, const User& u) {
      u.print(out);
      return out;
    }

    friend inline std::ostream& operator<<(std::ostream& out, const User* u) {
      if (!u)
	out << "<NULL>";
      else
	u->print(out);
      return out;
    }

    friend inline std::ostream& operator<<(std::ostream& out, const std::unique_ptr<User>& p) {
      out << p.get();
      return out;
    }
};

/**
 * @brief Bucket abstraction
 *
 * This represents a bucket.  A bucket is a container for objects.  It is owned by a user, and has
 * it's own set of metadata, including a set of key/value attributes.  A bucket may not contain
 * other buckets, only objects.  Buckets have Access Control Lists (ACLs) that control what users
 * can access the contents of the bucket, and in what ways.
 */
class FSIODriver;

class Bucket {
  public:

    /**
     * @brief Parameters for a bucket list operation
     */
    struct ListParams {
      std::string prefix;
      std::string delim;
      rgw_obj_key marker;
      rgw_obj_key end_marker;
      std::string ns;
      bool enforce_ns{true};
      rgw::AccessListFilter access_list_filter{};
      RGWBucketListNameFilter force_check_filter;
      bool list_versions{false};
      bool allow_unordered{false};
      int shard_id{RGW_NO_SHARD};

      friend std::ostream& operator<<(std::ostream& out, const ListParams& p) {
	out << "rgw::sal::Bucket::ListParams{ prefix=\"" << p.prefix <<
	  "\", delim=\"" << p.delim <<
	  "\", marker=\"" << p.marker <<
	  "\", end_marker=\"" << p.end_marker <<
	  "\", ns=\"" << p.ns <<
	  "\", enforce_ns=" << p.enforce_ns <<
	  ", list_versions=" << p.list_versions <<
	  ", allow_unordered=" << p.allow_unordered <<
	  ", shard_id=" << p.shard_id <<
	  " }";
	return out;
      }
    };
    /**
     * @brief Results from a bucket list operation
     */
    struct ListResults {
      std::vector<rgw_bucket_dir_entry> objs;
      std::map<std::string, bool> common_prefixes;
      bool is_truncated{false};
      rgw_obj_key next_marker;
    };

    Bucket() = default;
    virtual ~Bucket() = default;

    /** Get an @a Object belonging to this bucket */
    virtual std::unique_ptr<Object> get_object(const rgw_obj_key& key) = 0;
    /** List the contents of this bucket */
    virtual int list(const DoutPrefixProvider* dpp, ListParams&, int, ListResults&, optional_yield y) = 0;
    /** Get the cached attributes associated with this bucket */
    virtual Attrs& get_attrs(void) = 0;
    /** Set the cached attributes on this bucket */
    virtual int set_attrs(Attrs a) = 0;
    /** Remove this bucket from the backing store */
    virtual int remove(const DoutPrefixProvider* dpp, bool delete_children, optional_yield y) = 0;
    /** Remove this bucket, bypassing garbage collection.  May be removed */
    virtual int remove_bypass_gc(int concurrent_max, bool
				 keep_index_consistent,
				 optional_yield y, const
				 DoutPrefixProvider *dpp) = 0;
    /** Get then ACL for this bucket */
    virtual RGWAccessControlPolicy& get_acl(void) = 0;
    /** Set the ACL for this bucket */
    virtual int set_acl(const DoutPrefixProvider* dpp, RGWAccessControlPolicy& acl, optional_yield y) = 0;

    /// Input parameters for create().
    struct CreateParams {
      rgw_owner owner;
      std::string zonegroup_id;
      rgw_placement_rule placement_rule;
      // zone placement is optional on buckets created for another zonegroup
      const RGWZonePlacementInfo* zone_placement = nullptr;
      RGWAccessControlPolicy policy;
      Attrs attrs;
      bool obj_lock_enabled = false;
      std::string marker;
      std::string bucket_id;
      std::optional<std::string> swift_ver_location;
      std::optional<RGWQuotaInfo> quota;
      std::optional<ceph::real_time> creation_time;
      std::optional<rgw::BucketIndexType> index_type;
      std::optional<uint32_t> index_shards;
    };

    /// Create this bucket in the backing store.
    virtual int create(const DoutPrefixProvider* dpp,
                       const CreateParams& params,
                       optional_yield y) = 0;

    /** Load this bucket from the backing store.  Requires the key to be set, fills other fields. */
    virtual int load_bucket(const DoutPrefixProvider* dpp, optional_yield y) = 0;
    /** Read the bucket stats from the backing Store, synchronous */
    virtual int read_stats(const DoutPrefixProvider *dpp, optional_yield y,
			   const bucket_index_layout_generation& idx_layout,
			   int shard_id, std::string* bucket_ver, std::string* master_ver,
			   std::map<RGWObjCategory, RGWStorageStats>& stats,
			   std::string* max_marker = nullptr,
			   bool* syncstopped = nullptr) = 0;
    /** Read the bucket stats from the backing Store, asynchronous */
    virtual int read_stats_async(const DoutPrefixProvider *dpp,
				 const bucket_index_layout_generation& idx_layout,
				 int shard_id, boost::intrusive_ptr<ReadStatsCB> cb) = 0;
    /** Sync this bucket's stats to the owning user's stats in the backing store */
    virtual int sync_owner_stats(const DoutPrefixProvider *dpp, optional_yield y,
                                 RGWBucketEnt* optional_ent) = 0;
    /** Check if this bucket needs resharding, and schedule it if it does */
    virtual int check_bucket_shards(const DoutPrefixProvider* dpp,
                                    uint64_t num_objs, optional_yield y) = 0;
    /** Change the owner of this bucket in the backing store.  Current owner must be set.  Does not
     * change ownership of the objects in the bucket. */
    virtual int chown(const DoutPrefixProvider* dpp,
                      const rgw_owner& new_owner,
                      const std::string& new_owner_name,
                      optional_yield y) = 0;
    /** Store the cached bucket info into the backing store */
    virtual int put_info(const DoutPrefixProvider* dpp, bool exclusive, ceph::real_time mtime, optional_yield y) = 0;
    /** Get the owner of this bucket */
    virtual const rgw_owner& get_owner() const = 0;
    /** Check in the backing store if this bucket is empty */
    virtual int check_empty(const DoutPrefixProvider* dpp, optional_yield y) = 0;
    /** Check if the given size fits within the quota */
    virtual int check_quota(const DoutPrefixProvider *dpp, RGWQuota& quota, uint64_t obj_size, optional_yield y, bool check_size_only = false) = 0;
    /** Set the attributes in attrs, leaving any other existing attrs set, and
     * write them to the backing store; a merge operation */
    virtual int merge_and_store_attrs(const DoutPrefixProvider* dpp, Attrs& new_attrs, optional_yield y) = 0;
    /** Try to refresh the cached bucket info from the backing store.  Used in
     * read-modify-update loop. */
    virtual int try_refresh_info(const DoutPrefixProvider* dpp, ceph::real_time* pmtime, optional_yield y) = 0;
    /** Read usage information about this bucket from the backing store */
    virtual int read_usage(const DoutPrefixProvider *dpp, uint64_t start_epoch, uint64_t end_epoch, uint32_t max_entries,
			   bool* is_truncated, RGWUsageIter& usage_iter,
			   std::map<rgw_user_bucket, rgw_usage_log_entry>& usage) = 0;
    /** Trim the usage information to the given epoch range */
    virtual int trim_usage(const DoutPrefixProvider *dpp, uint64_t start_epoch, uint64_t end_epoch, optional_yield y) = 0;
    /** Remove objects from the bucket index of this bucket.  May be removed from API */
    virtual int remove_objs_from_index(const DoutPrefixProvider *dpp, std::list<rgw_obj_index_key>& objs_to_unlink) = 0;
    /** Check the state of the bucket index, and get stats from it.  May be removed from API */
    virtual int check_index(const DoutPrefixProvider *dpp, optional_yield y,
                            std::map<RGWObjCategory, RGWStorageStats>& existing_stats,
                            std::map<RGWObjCategory, RGWStorageStats>& calculated_stats) = 0;
    /** Rebuild the bucket index.  May be removed from API */
    virtual int rebuild_index(const DoutPrefixProvider *dpp, optional_yield y) = 0;
    /** Set a timeout on the check_index() call.  May be removed from API */
    virtual int set_tag_timeout(const DoutPrefixProvider *dpp, optional_yield y, uint64_t timeout) = 0;
    /** Remove this specific bucket instance from the backing store.  May be removed from API */
    virtual int purge_instance(const DoutPrefixProvider* dpp, optional_yield y) = 0;

    /** Check if this instantiation is empty */
    virtual bool empty() const = 0;
    /** Get the cached name of this bucket */
    virtual const std::string& get_name() const = 0;
    /** Get the cached tenant of this bucket */
    virtual const std::string& get_tenant() const = 0;
    /** Get the cached marker of this bucket */
    virtual const std::string& get_marker() const = 0;
    /** Get the cached ID of this bucket */
    virtual const std::string& get_bucket_id() const = 0;
    /** Get the cached placement rule of this bucket */
    virtual rgw_placement_rule& get_placement_rule() = 0;
    /** Get the cached creation time of this bucket */
    virtual ceph::real_time& get_creation_time() = 0;
    /** Get the cached modification time of this bucket */
    virtual ceph::real_time& get_modification_time() = 0;
    /** Get the cached version of this bucket */
    virtual obj_version& get_version() = 0;
    /** Set the cached version of this bucket */
    virtual void set_version(obj_version &ver) = 0;
    /** Check if this bucket is versioned */
    virtual bool versioned() = 0;
    /** Check if this bucket has versioning enabled */
    virtual bool versioning_enabled() = 0;
    /** Check if this bucket supports POSIX-style positional i/o.  False
     * unless the driver can serve it on this bucket;  librgw refuses an
     * FSIO open on a bucket that does not.  Asked per bucket, not only
     * per driver, because one mount sees many buckets, and a driver may
     * serve the positional view on some and not others -- by layout,
     * by placement, or by how far a bucket's own state has come. */
    virtual bool have_fsio() const { return false; }
    /** FSIO_RADOS_DESIGN.md §7, A.7:  the calls on this bucket's names
     *  that need no open handle;  null where it serves no positional
     *  view */
    virtual FSIODriver* fsio() { return nullptr; }

    /** Check if a Bucket pointer is empty */
    static bool empty(const Bucket* b) { return (!b || b->empty()); }
    /** Check if a Bucket unique pointer is empty */
    static bool empty(const std::unique_ptr<Bucket>& b) { return (!b || b->empty()); }
    /** Clone a copy of this bucket.  Used when modification is necessary of the copy */
    virtual std::unique_ptr<Bucket> clone() = 0;

    /** Create a multipart upload in this bucket */
    virtual std::unique_ptr<MultipartUpload> get_multipart_upload(
				const std::string& oid,
				std::optional<std::string> upload_id=std::nullopt,
				ACLOwner owner={}, ceph::real_time mtime=real_clock::now()) = 0;
    /** List multipart uploads currently in this bucket */
    virtual int list_multiparts(const DoutPrefixProvider *dpp,
				const std::string& prefix,
				std::string& marker,
				const std::string& delim,
				const int& max_uploads,
				std::vector<std::unique_ptr<MultipartUpload>>& uploads,
				std::map<std::string, bool> *common_prefixes,
				bool *is_truncated, optional_yield y) = 0;
    /** Abort multipart uploads in a bucket */
    virtual int abort_multiparts(const DoutPrefixProvider* dpp,
				 CephContext* cct, optional_yield y) = 0;

    /** Read the bucket notification config into @a notifications with and (optionally) @a objv_tracker */
    virtual int read_topics(rgw_pubsub_bucket_topics& notifications, 
        RGWObjVersionTracker* objv_tracker, optional_yield y, const DoutPrefixProvider *dpp) = 0;
    /** Write @a notifications with (optionally) @a objv_tracker into the bucket notification config */
    virtual int write_topics(const rgw_pubsub_bucket_topics& notifications, RGWObjVersionTracker* objv_tracker,
        optional_yield y, const DoutPrefixProvider *dpp) = 0;
    /** Remove the bucket notification config with (optionally) @a objv_tracker */
    virtual int remove_topics(RGWObjVersionTracker* objv_tracker, 
        optional_yield y, const DoutPrefixProvider *dpp) = 0;

    /** Read the name of the pending bucket logging object name */
    virtual int get_logging_object_name(std::string& obj_name,
        const std::string& prefix,
        optional_yield y,
        const DoutPrefixProvider *dpp,
        RGWObjVersionTracker* objv_tracker) = 0;
    /** Update the name of the pending bucket logging object name */
    virtual int set_logging_object_name(const std::string& obj_name,
        const std::string& prefix,
        optional_yield y,
        const DoutPrefixProvider *dpp,
        bool new_obj,
        RGWObjVersionTracker* objv_tracker) = 0;
    /** Remove the object holding the name of the pending bucket logging object */
    virtual int remove_logging_object_name(const std::string& prefix,
        optional_yield y,
        const DoutPrefixProvider *dpp,
        RGWObjVersionTracker* objv_tracker) = 0;
    /** Move the pending bucket logging object into the bucket
     if "last_committed" is not null, it will be set to the name of the last committed object
     if async is true, write the entry to the commit lists to be processed by the BucketLoggingManager
     * */
    virtual int commit_logging_object(const std::string& obj_name, optional_yield y,
	const DoutPrefixProvider *dpp, const std::string& prefix,
	std::string* last_committed, bool async) = 0;
    //** Remove the pending bucket logging object */
    virtual int remove_logging_object(const std::string& obj_name, const std::string& prefix, optional_yield y, const DoutPrefixProvider *dpp) = 0;
    /** Write a record to the pending bucket logging object */
    virtual int write_logging_object(const std::string& obj_name, const std::string& record, const std::string& prefix, optional_yield y, const DoutPrefixProvider *dpp, bool async_completion) = 0;
    /** Mark this as a cache request */
    virtual void set_cache_request() = 0;

    /* dang - This is temporary, until the API is completed */
    virtual rgw_bucket& get_key() = 0;
    virtual RGWBucketInfo& get_info() = 0;

    /** Print the User to @a out */
    virtual void print(std::ostream& out) const = 0;

    friend inline std::ostream& operator<<(std::ostream& out, const Bucket& b) {
      b.print(out);
      return out;
    }

    friend inline std::ostream& operator<<(std::ostream& out, const Bucket* b) {
      if (!b)
	out << "<NULL>";
      else
	b->print(out);
      return out;
    }

    friend inline std::ostream& operator<<(std::ostream& out, const std::unique_ptr<Bucket>& p) {
      out << p.get();
      return out;
    }

    virtual bool operator==(const Bucket& b) const = 0;
    virtual bool operator!=(const Bucket& b) const = 0;
};

/**
 * @brief Object abstraction
 *
 * This represents an Object.  An Object is the basic unit of data storage.  It
 * represents a blob of data, a set of metadata (such as size, owner, ACLs, etc.) and
 * a set of key/value attributes.  Objects may be versioned.  If a versioned object
 * is written to, a new object with the same name but a different version is created,
 * and the old version of the object is still accessible.  If an unversioned object
 * is written to, it is replaced, and the old data is not accessible.
 */
/** An attribute write's guard set (FSIO_RADOS_DESIGN.md §3.9):  the values
 *  the write was computed from, as its op read them, an absent one empty;
 *  and the object's mtime, when the write depends on it.  A conflict
 *  returns -ECANCELED;  a driver that has no such comparison ignores it */
struct AttrGuard {
  Attrs values;
  std::optional<ceph::real_time> mtime;

  /** the names' values as `read` has them */
  static AttrGuard of(const Attrs& read,
		      std::initializer_list<std::string_view> names) {
    AttrGuard g;
    for (auto n : names) {
      auto i = read.find(std::string(n));
      g.values[std::string(n)] =
	i == read.end() ? ceph::buffer::list{} : i->second;
    }
    return g;
  }
};

/** An rgw_file attribute change (FSIO_RADOS_DESIGN.md §3.9, §7), field by
 *  field:  each optional set when given;  `xattrs` by RGW attribute name,
 *  each value the client's exact bytes, the driver storing its own form
 *  (§4.6, R9) */
struct FSIOAttrSet {
  std::optional<uint32_t> uid, gid, mode;
  std::optional<ceph::real_time> mtime;	/* an explicit set */
  bool mtime_server{false};		/* the set was server time (§4.6) */
  std::optional<ceph::real_time> atime;
  Attrs xattrs;
};

/** The view of an object a caller's last stat, lookup or change gave it:
 *  the change token (on RADOS the head's ID tag, empty for an object not
 *  yet published) and the head's mtime, on which a change is guarded and
 *  its mtime follows;  and the identity fields the object has, the
 *  caller's defaults applying to the rest */
/* §4.6, A.5:  a handle's last publish, for its gateway's alias:  the head's
 * mtime it published (the version's, versioned), the head's before it (the
 * version it displaced), and whether the session's record named it its only
 * recorder (DECISIONS 2026-12-22, W4 row 3) */
struct FSIOPublished {
  ceph::real_time published;
  ceph::real_time prior;
  bool sole_recorder = false;
};

/* §4.6, stage 4:  the current overwrite of an object:  the session that
 * overwrites (its id, opaque here), and the raw identity it began under,
 * each member present by the mask (cls_rgw_fsio_identity's) */
struct FSIOOverwrite {
  std::string session;
  uint8_t present = 0;
  uint32_t uid = 0, gid = 0, mode = 0;
  bool operator==(const FSIOOverwrite&) const = default;
};

struct FSIOView {
  std::string token;
  ceph::real_time mtime;
  bool valid{false};			/* the driver keeps one */
  bool has_uid{false}, has_gid{false}, has_mode{false};
  /* what a reader's rebind or follow is triggered by (§4.7 rule 7):  the
   * published content's tail tag, and a live write session with data
   * written, at its reported size */
  std::string content_tag;
  bool live{false};
  uint64_t live_size{0};
  /* stage 3 (§3.9):  in a versioned bucket, the version the view is of --
   * none for the head itself (no OLH, or the null version) -- and its
   * content's lineage tag;  a change is made on that version, guarded on
   * `token`, its ID tag */
  std::string instance;
  std::optional<std::string> lineage_tag;
  /* stage 4:  the current overwrite, read with the attributes the view installs */
  std::optional<FSIOOverwrite> overwrite;
  /* the recovery core 2.4:  the time on the view's shadow's record;  zero
   * with no shadow, or none recorded;  and that shadow (FSIOOverwrite's
   * form), empty with none */
  ceph::real_time record_mtime;
  std::string session;
};

/* §4.3a Part 2, item 5:  what a handle has written to its session, all as of
 * one moment:  its shadow's record as this handle last wrote or read it
 * (`record_mtime` zero, neither), whether any handle has updated it since the
 * shadow was made, and how many of this one's writes are not in it, the end of
 * them and the last one's time */
struct FSIOWritten {
  uint64_t record_size = 0;
  ceph::real_time record_mtime;
  bool recorded = false;
  uint64_t unrecorded = 0;
  uint64_t end = 0;
  ceph::real_time last;
};

class Object {
  public:

  /**
   * A handle exposing a posix-like, mutable i/o view on an Object
   */
    struct FSIOCreateSpec;
    /** §9 (R6, DECISIONS 2026-12-12):  an open reclaim's client (its
     *  reclaim key) and the dead incarnations it reclaims from, each with
     *  the last of its handles open on the object when it was found dead:
     *  its own delegations held by them do not refuse its open, and those
     *  opens end with its join */
    struct FSIOReclaim {
      std::string client;
      boost::container::flat_map<uint64_t, uint64_t> from;
    };
    class FSIOObject {
    public:
      /* FSIODriver::open() flags */
      static constexpr uint32_t OPEN_FLAG_NONE =      0x0000;
      static constexpr uint32_t OPEN_FLAG_CREATE =    0x0001;
      static constexpr uint32_t OPEN_FLAG_EXCL =      0x0002;
      static constexpr uint32_t OPEN_FLAG_TRUNC =     0x0004;
      static constexpr uint32_t OPEN_FLAG_EPHEMERAL = 0x0008;
      /* the caller intends to write:  a shadow is created if none
       * exists.  absent it no shadow is ever constructed--a reader
       * binds to the published object, and follows the shadow if a
       * writer later creates one.  OPEN_FLAG_CREATE without it creates an
       * absent object, empty, and returns a reader bound to it */
      static constexpr uint32_t OPEN_FLAG_WRITE =     0x0010;
      /* FSIO_LOCKING_DESIGN.md §7.5:  the global open's writer:  past
       * another gateway's DENY_WRITE, never DENY_WRITE_MAND */
      static constexpr uint32_t OPEN_FLAG_BYPASS_DENY_WRITE = 0x0020;

      /* commit flags */
      static constexpr uint32_t COMMIT_FLAG_NONE =    0x0000;

      /* begin_write and end_write flags */
      static constexpr uint32_t WRITE_FLAG_NONE =     0x0000;
      /* the closing writer's publish was refused (FSIO design §3.5 item
       * 4):  its writes are discarded if it was the last writer, and
       * otherwise left to the writers still bound */
      static constexpr uint32_t WRITE_FLAG_DISCARD =  0x0001;
      /* FSIO_LOCKING_DESIGN.md §7.5:  begin_write() for the global open:
       * past another gateway's DENY_WRITE, never DENY_WRITE_MAND */
      static constexpr uint32_t WRITE_FLAG_BYPASS_DENY_WRITE = 0x0002;

      /* close flags */
      static constexpr uint32_t CLOSE_FLAG_NONE =     0x0000;
      static constexpr uint32_t CLOSE_FLAG_DETACH =   0x0001;
      /* as WRITE_FLAG_DISCARD, for a write the close ends */
      static constexpr uint32_t CLOSE_FLAG_DISCARD =  0x0002;

      virtual int preadv(const struct iovec* iov, int iovcnt,
			  uint64_t ofs, uint64_t* bytes_read,
			  uint32_t flags) = 0;
      virtual int pwritev(const struct iovec* iov, int iovcnt,
			   uint64_t ofs, uint64_t* bytes_written,
			   uint32_t flags) = 0;
      /* §7, A.1:  an rgw_file attribute change through this open file, as
       * FSIODriver::setattrs():  on the object, not the session */
      virtual int fsetattrs(const DoutPrefixProvider* dpp,
			    const FSIOAttrSet& set,
			    const std::set<std::string>& remove,
			    const struct rgw_call_ctx* ctx, FSIOView& guard,
			    struct stat* st_out, uint64_t* change_out,
			    uint32_t flags) {
	return -ENOTSUP;
      }
      virtual int commit(const DoutPrefixProvider* dpp, uint32_t flags) = 0;
      /* this handle's first write open on the file:  the driver joins as a
       * writer, and makes the shadow its writes go to, recloning if the
       * one it followed was published.  writer, the write open's identity,
       * for a driver whose published object belongs to its writer */
      virtual int begin_write(const DoutPrefixProvider* dpp, uint32_t flags,
			      const rgw_owner* writer = nullptr) = 0;
      /* §9 (R6):  the open reclaim the next join is for (begin_write's,
       * begin_create's);  none, cleared */
      virtual void set_reclaim(const FSIOReclaim* r) {}
      /* D4:  a create-open on a handle an earlier open made, of a name
       * that is gone:  as begin_write(), its join a create (exclusive
       * with excl), applying spec as a create-open does.  -ENOTSUP:  the
       * driver creates only at its handle's first open */
      virtual int begin_create(const DoutPrefixProvider* dpp, bool excl,
			       const rgw_owner* writer,
			       const FSIOCreateSpec* spec) {
	return -ENOTSUP;
      }
      /* a read open after the handle's first (FSIO design W12):  the
       * handle becomes a reader if it is not one -- of its own shadow if
       * it writes -- and, with no writer on it, its readers rebind to the
       * published content if that moved.  A driver whose handle reads
       * without it returns 0 */
      virtual int revalidate(const DoutPrefixProvider* dpp, uint32_t flags) {
	return 0;
      }
      /* §4.7 rule 6 (2026-12-05):  the handle's writer has not written
       * yet, so its view moves at the next READ as a reader's does
       * (revalidate());  a driver whose writer never moves returns false */
      virtual bool before_first_write() const {
	return false;
      }
      /* the recovery core 2.4, Part 2 item 5:  what this handle has written
       * to `session` (FSIOView's;  empty, whichever it writes), for the size,
       * times and change value GETATTR shows:  from memory, waiting for no
       * operation.  None if it writes no built session, or another */
      virtual std::optional<FSIOWritten> written(
	const std::string& session) const {
	return std::nullopt;
      }
      /* A.5:  the last publish this handle made, until its next write
       * session;  none from a driver that keeps none */
      virtual std::optional<FSIOPublished> last_publish() const {
	return std::nullopt;
      }
      /* stage 4 (§4.6):  this handle writes `session` (FSIOOverwrite's),
       * built:  its writers read the session, never the overwritten
       * content, so the overwrite access check does not apply to them.
       * Lock-free */
      virtual bool writes_session(const std::string& session) const {
	return false;
      }
      /* the librgw mount this handle serves, which its changes'
       * notifications carry so that mount skips them (DECISIONS
       * 2026-12-07);  0 for none */
      virtual void set_origin(uint64_t mount) {}
      /* this handle's last write open returned while read opens remain:
       * the driver publishes if no writer remains, and the handle stays
       * a reader */
      virtual int end_write(const DoutPrefixProvider* dpp, uint32_t flags) = 0;
      /* the handle's last open returned:  a write it still holds is
       * published, as end_write() does, then the handle is released;
       * returns the publish's result.  Destroying a handle still open
       * closes it */
      virtual int close(const DoutPrefixProvider* dpp, uint32_t flags) = 0;
      /* FSIO_LOCKING_DESIGN.md §7.4:  a delegation of the file, DELEG_READ
       * or DELEG_WRITE, for `client`, or its return, DELEG_NONE:  0;
       * -EAGAIN on a conflict (the record's re-check);  -EBUSY with no
       * coordinator to write it;  -ENOLCK at the record's cap */
      static constexpr uint32_t DELEG_NONE = 0;
      static constexpr uint32_t DELEG_READ = 1;
      static constexpr uint32_t DELEG_WRITE = 2;
      struct LockClient {
	uint32_t owner_type = 0;	// rgw_file.h's RGW_STATE_OWNER_*
	uint64_t client_id = 0;
	std::string client;		// NLM caller name;  SMB opaque part
	std::string client_owner;	// the long-form identity
      };
      /* FSIO_LOCKING_DESIGN.md §7.1, §7.2:  who holds byte-range locks:  a
       * client's lock owner, under one open, POSIX or [MS-FSA] */
      struct LockOwner {
	LockClient client;
	uint64_t open_id = 0;		// the open the locks come under
	uint64_t owner_id = 0;		// NLM svid;  SMB lock key
	std::string owner;		// lock_owner4/open_owner4;  SMB opaque
	bool windows = false;
	bool mandatory = false;		// its locks block I/O (§6.2)
	/* §9 (R3):  a lock call reclaiming what the owner held through a
	 * predecessor of this gateway's */
	bool reclaim = false;
      };
      /* a queued lock granted:  called once, with no lock held */
      using LockGranted = fu2::unique_function<void()>;
      /* §7.2:  `type` (rgw::fsio::lock_type) over `r` for `o`.  0
       * granted;  -EAGAIN a conflict, `conflict` filled;  with `wait_id`
       * (non-zero, unique while queued) -EINPROGRESS:  queued, and
       * `granted` is called once it is granted -- or, `notify`, once no
       * held lock conflicts, nothing granted.  -EBUSY:  no coordinator;  or
       * a mandatory lock another gateway did not confirm (§6.2), released
       * again.  A mandatory owner's `wait_id` needs `notify` */
      virtual int lock(const DoutPrefixProvider* dpp, const LockOwner& o,
		       uint8_t type, const rgw::fsio::lock_range& r,
		       uint64_t wait_id, bool notify, LockGranted granted,
		       rgw::fsio::lock_conflict* conflict) {
	return -ENOTSUP;
      }
      /* the range released;  [MS-FSA]:  -ENOENT for no such lock */
      virtual int unlock(const DoutPrefixProvider* dpp, const LockOwner& o,
			 const rgw::fsio::lock_range& r) {
	return -ENOTSUP;
      }
      /* the check alone, from the record:  0 clear, -EAGAIN a conflict */
      virtual int lock_test(const DoutPrefixProvider* dpp,
			    const LockOwner& o, uint8_t type,
			    const rgw::fsio::lock_range& r,
			    rgw::fsio::lock_conflict* conflict) {
	return -ENOTSUP;
      }
      /* `wait_id`'s queued request removed:  0;  -ENOENT, not queued
       * (granted, or never) */
      virtual int lock_cancel(const DoutPrefixProvider* dpp,
			      uint64_t wait_id) {
	return -ENOTSUP;
      }
      /* §7.2:  every lock and queued request of this gateway's open
       * `open_id`, released at its close */
      virtual int lock_release(const DoutPrefixProvider* dpp,
			       uint64_t open_id) {
	return -ENOTSUP;
      }
      /* §6.2:  admits `access` (rgw::fsio::lock_type) to `length` bytes at
       * `ofs` by this gateway's open `open_id` (0:  one that has locked
       * nothing):  a value to release it with once the I/O is done;  none, a
       * mandatory lock conflicts.  On every write, so from memory, and
       * without a mutex while the file has no mandatory lock */
      virtual std::optional<uint32_t> io_admit(uint64_t open_id,
					       uint8_t access, uint64_t ofs,
					       uint64_t length) {
	return 0;
      }
      virtual void io_release(uint32_t admitted) {}
      virtual int deleg(const DoutPrefixProvider* dpp,
			const LockClient& client, uint32_t type) {
	return -ENOTSUP;
      }
      /* FSIO_LOCKING_DESIGN.md §6.3:  the session's writer holds a write
       * delegation, a forward proposal:  its first write builds from the
       * content it joined */
      virtual void set_write_delegated(bool d) {}
      /* FSIO_LOCKING_DESIGN.md §7.5:  this open's share deny on the file
       * (rgw::fsio::lock_deny's bits), replacing what it denied;  0
       * removes it.  Kept under `client`'s row (DECISIONS 2026-12-11),
       * with its open-owner `owner`, which a reclaim retires it by
       * (2026-12-12).  -ETXTBSY:  another gateway's open conflicts, or a
       * dead gateway's, held for its clients' reclaims, but for one
       * `reclaim` says this client's open is reclaimed from */
      virtual int share(const DoutPrefixProvider* dpp,
			const LockClient& client, uint64_t open_id,
			uint8_t deny, const std::string& owner,
			const FSIOReclaim* reclaim = nullptr) {
	return -ENOTSUP;
      }
      /* the object has been unlinked:  this handle's shadow leaves the
       * name's view, where the unlink did not already take it out, and
       * still publishes at the last close, last writer wins
       * (FSIO_RADOS_DESIGN.md §3.6) */
      virtual int discard(const DoutPrefixProvider* dpp, uint32_t flags) {
	return -ENOTSUP;
      }
      /* truncate the shadow in place;  clients rendezvoused on it
       * follow, which unlinking and recreating it would defeat */
      virtual int ftruncate(const DoutPrefixProvider* dpp, uint64_t size,
			     uint32_t flags) {
	return -ENOTSUP;
      }

      virtual int fstat(struct stat* st, uint32_t flags) = 0;
      /* the name's view as this handle's write session shows it (§4.7
       * rule 13, Z3):  FSIODriver::stat_view()'s, with the session's live
       * attributes and hints, which an S3 write replacing the head does
       * not change;  -ENOTSUP when the handle has no write session
       * constructed, FSIODriver::stat_view() then */
      virtual int stat_view(const DoutPrefixProvider* dpp, struct stat* st,
			    Attrs* attrs, FSIOView* view, uint32_t flags) {
	return -ENOTSUP;
      }
      virtual int fgetattr(const DoutPrefixProvider* dpp,
			    const std::string& name, buffer::list& dest,
			    uint32_t flags) = 0;
      virtual int fsetattr(const DoutPrefixProvider* dpp,
			    const std::string& name, const buffer::list& val,
			    uint32_t flags) = 0;
      virtual int fgetattrs(const DoutPrefixProvider* dpp,
			     Attrs& attrs, uint32_t flags) = 0;
      virtual int fsetattrs(const DoutPrefixProvider* dpp,
			     Attrs& attrs, uint32_t flags) = 0;
      virtual int fremovexattr(const DoutPrefixProvider* dpp,
				const std::string& name, uint32_t flags) = 0;

      /* D3 (2026-12-04):  the handle's bindings.  VIEW is the mutable
       * view's readers, which move with the handle (revalidate(), §4.7
       * rules 2 and 7);  a held binding keeps readers on content the view
       * has left, until they move or end.  At most one writer binding,
       * always on the view.  A driver holding one binding returns
       * -ENOTSUP from these */
      /* inflight/fsio-rename.md P-3:  a renamer's handle (FSIODriver::
       * renamer()) holds its object for the rename:  the hint, its own
       * key (declared dead:  -EAGAIN, no hold), then the hold, BUSY
       * retried for rgw_fsio_join_wait and then -EPERM;  the release,
       * retried, the hint going after it;  and the unlink's context,
       * naming this handle.  A driver without them returns -ENOTSUP */
      virtual int rename_hold(const DoutPrefixProvider* dpp) {
	return -ENOTSUP;
      }
      virtual int rename_release(const DoutPrefixProvider* dpp) {
	return -ENOTSUP;
      }
      virtual void rename_unlink(FSIORenameUnlink* u) const {}
      using BindingId = uint32_t;
      static constexpr BindingId VIEW = 0;
      /* the view binding's readers, as they stand, become a held binding:
       * the view's moves no longer take them */
      virtual int hold(const DoutPrefixProvider* dpp, BindingId* held) {
	return -ENOTSUP;
      }
      /* a held binding's readers move to the view binding, and the held
       * binding ends */
      virtual int merge(const DoutPrefixProvider* dpp, BindingId held) {
	return -ENOTSUP;
      }
      /* a held binding's last reader ended:  it is given up */
      virtual int release(const DoutPrefixProvider* dpp, BindingId held) {
	return -ENOTSUP;
      }
      /* preadv() and fstat() of a held binding */
      virtual int preadv_held(BindingId held, const struct iovec* iov,
			      int iovcnt, uint64_t ofs, uint64_t* bytes_read,
			      uint32_t flags) {
	return -ENOTSUP;
      }
      virtual int fstat_held(BindingId held, struct stat* st,
			     uint32_t flags) {
	return -ENOTSUP;
      }

      /* what this handle's i/o fd is currently bound to */
      enum class Binding : uint8_t {
        PUBLISHED,        /* no shadow exists;  bound to published object */
        SHADOW,           /* bound to the active, unpublished shadow */
        SHADOW_PUBLISHED, /* shadow was published;  a write must re-fork */
      };

      bool resumed() const { return resumed_existing; }

      FSIOObject() {}
      virtual ~FSIOObject() {}

    protected:
      bool resumed_existing{false};
      Binding binding{Binding::SHADOW};
    }; /* FSIOObject */

    /**
     * @brief Read operation on an Object
     *
     * This represents a Read operation on an Object.  Read operations are optionally
     * asynchronous, using the iterate() API.
     */
    struct ReadOp {
      struct Params {
        const ceph::real_time* mod_ptr{nullptr};
        const ceph::real_time* unmod_ptr{nullptr};
        bool high_precision_time{false};
        uint32_t mod_zone_id{0};
        uint64_t mod_pg_ver{0};
        const char* if_match{nullptr};
        const char* if_nomatch{nullptr};
        ceph::real_time* lastmod{nullptr};
        rgw_obj* target_obj{nullptr}; // XXX dang remove?

        /// If non-null, read data/attributes from the given multipart part.
        int* part_num{nullptr};
        /// If the object is multipart, the total number of multipart
        /// parts is assigned to this output parameter.
        std::optional<int> parts_count;
      } params;

      virtual ~ReadOp() = default;

      /** Prepare the Read op.  Must be called first */
      virtual int prepare(optional_yield y, const DoutPrefixProvider* dpp) = 0;

      /** Synchronous read. Read from @a ofs to @a end (inclusive)
       * into @a bl. Length is `end - ofs + 1`. */
      virtual int read(int64_t ofs, int64_t end, bufferlist& bl,
		       optional_yield y, const DoutPrefixProvider* dpp) = 0;

      /** Asynchronous read.  Read from @a ofs to @a end (inclusive)
       * calling @a cb on each read chunk. Length is `end - ofs +
       * 1`. */
      virtual int iterate(const DoutPrefixProvider* dpp, int64_t ofs,
			  int64_t end, RGWGetDataCB* cb, optional_yield y) = 0;

      /** Get an attribute by name */
      virtual int get_attr(const DoutPrefixProvider* dpp, const char* name, bufferlist& dest, optional_yield y) = 0;
    };

    /**
     * @brief Delete operation on an Object
     *
     * This deletes an Object from the backing store.
     */
    struct DeleteOp {
      struct Params {
        rgw_owner bucket_owner; //< bucket owner for usage/quota accounting
        ACLOwner obj_owner; //< acl owner for delete marker if necessary
        int versioning_status{0};
        bool null_verid{false};
        uint64_t olh_epoch{0};
	std::string marker_version_id;
        uint32_t bilog_flags{0};
        std::list<rgw_obj_index_key>* remove_objs{nullptr};
        ceph::real_time expiration_time;
        ceph::real_time unmod_since;
        ceph::real_time last_mod_time_match;
        bool last_mod_time_match_precise{false};
        ceph::real_time mtime;
        std::optional<uint64_t> size_match;
        const char *if_match{nullptr};
        bool high_precision_time{false};
        rgw_zone_set* zones_trace{nullptr};
	bool abortmp{false};
	uint64_t parts_accounted_size{0};
        RGWObjVersionTracker* objv_tracker = nullptr;
        bool fsio_unlink{false}; //< an NFS client's own unlink (FSIO)
        const FSIORenameUnlink* fsio_rename{nullptr}; //< an NFS rename's (FSIO)
      } params;

      struct Result {
        bool delete_marker{false};
	std::string version_id;
      } result;

      virtual ~DeleteOp() = default;

      /** Delete the object */
      virtual int delete_obj(const DoutPrefixProvider* dpp, optional_yield y, uint32_t flags) = 0;
    };

    Object() {}
    virtual ~Object() = default;

    /** Shortcut synchronous delete call for common deletes */
    virtual int delete_object(const DoutPrefixProvider* dpp,
			      optional_yield y,
			      uint32_t flags,
			      std::list<rgw_obj_index_key>* remove_objs,
			      RGWObjVersionTracker* objv) = 0;
    /** Copy an this object to another object. */
    virtual int copy_object(const ACLOwner& owner, const rgw_user& remote_user,
               req_info* info, const rgw_zone_id& source_zone,
               rgw::sal::Object* dest_object, rgw::sal::Bucket* dest_bucket,
               rgw::sal::Bucket* src_bucket,
               const rgw_placement_rule& dest_placement,
               ceph::real_time* src_mtime, ceph::real_time* mtime,
               const ceph::real_time* mod_ptr, const ceph::real_time* unmod_ptr,
               bool high_precision_time,
               const char* if_match, const char* if_nomatch,
               AttrsMod attrs_mod, bool copy_if_newer, Attrs& attrs,
               RGWObjCategory category, uint64_t olh_epoch,
	       boost::optional<ceph::real_time> delete_at,
               std::string* version_id, std::string* tag, std::string* etag,
               void (*progress_cb)(off_t, void *), void* progress_data,
               DataProcessorFactory* dp_factory,
               const DoutPrefixProvider* dpp, optional_yield y) = 0;

    /** Move this object to another name, and optionally another bucket,
     * without copying its data.
     *
     * PROVISIONAL.  This is the single-object case, which is the degenerate
     * form of what the general operation is expected to be:  a
     * prefix-capable rebinding of names onto objects.  Do not build on this
     * signature.
     *
     * The contract is atomic from the caller's view;  a driver which cannot
     * achieve that natively is responsible for making it so, not for
     * advertising that it cannot.  Backends with no cheap way to move a name
     * return -ENOTSUP and the caller falls back to copy-and-delete.
     *
     * History moves with the object.  A destination bucket which cannot hold
     * the source's history -- unversioned, when the source has non-current
     * versions -- is refused unless FLAG_SLICE_VERSIONS is given, in which
     * case the current version moves and the history is dropped.
     */
    static constexpr uint32_t FLAG_RENAME_NONE = 0x0000;
    static constexpr uint32_t FLAG_SLICE_VERSIONS = 0x0001;

    virtual int rename(const DoutPrefixProvider* dpp, optional_yield y,
		       Bucket* dest_bucket, const rgw_obj_key& dest_key,
		       uint32_t flags) {
      return -ENOTSUP;
    }

    /** return logging subsystem */
    virtual unsigned get_subsys() { return ceph_subsys_rgw; };
    /** Get the ACL for this object */
    virtual RGWAccessControlPolicy& get_acl(void) = 0;
    /** Set the ACL for this object */
    virtual int set_acl(const RGWAccessControlPolicy& acl) = 0;
    /** Mark further operations on this object as being atomic */
    virtual void set_atomic(bool atomic) = 0;
    /** Check if this object is atomic */
    virtual bool is_atomic() = 0;
    /** Pre-fetch data when reading */
    virtual void set_prefetch_data() = 0;
    /** Check if this object should prefetch */
    virtual bool is_prefetch_data() = 0;
    /** Mark data as compressed */
    virtual void set_compressed() = 0;
    /** Check if this object is compressed */
    virtual bool is_compressed() = 0;
    /** True if this object is a delete marker (newest version is deleted) */
    virtual bool is_delete_marker() = 0;
    /** Check if object is synced */
    virtual bool is_sync_completed(const DoutPrefixProvider* dpp,
                                   optional_yield y,
                                   const ceph::real_time& obj_mtime) = 0;
    /** Invalidate cached info about this object, except atomic, prefetch, and
     * compressed */
    virtual void invalidate() = 0;

    /** Check to see if this object has an empty key.  This means it's uninitialized */
    virtual bool empty() const = 0;
    /** Get the name of this object */
    virtual const std::string &get_name() const = 0;

    /** What a create should apply to a new shadow before it becomes
     *  visible under its name.
     *
     *  Passed in rather than applied by the caller afterwards, so the
     *  shadow is linked into place only once it is complete.  Nothing can
     *  then rendezvous onto a half-built view, and a failure leaves
     *  nothing behind -- which matters because a leftover attribute-less
     *  shadow would reject every later exclusive create on that name,
     *  with no mechanism to reap it. */
    struct FSIOCreateSpec {
      Attrs* attrs{nullptr};                 /* xattrs to set */
      const struct timespec* times{nullptr}; /* [2]: atime, mtime */
      int64_t size{-1};                      /* >= 0 to set */
      /* §7, A.1:  the creation's attributes as a change, for a driver
       * that applies them in the call that creates the name */
      const FSIOAttrSet* set{nullptr};
    };

    /** What FSIODriver::open() returns:  0 and the handle, or an error */
    using FSIOResult = std::tuple<int, std::unique_ptr<FSIOObject>>;

    /** Load the object state for this object. */
    virtual int load_obj_state(const DoutPrefixProvider* dpp, optional_yield y, bool follow_olh = true) = 0;
    /** Apply pending olh log entries left by deletes with FLAG_SKIP_UPDATE_OLH */
    virtual int update_olh(const DoutPrefixProvider* dpp, optional_yield y, uint32_t flags) = 0;
    /** Set attributes for this object from the backing store.  Attrs can be set or
     * deleted.  @note the attribute APIs may be revisited in the future. */
    virtual int set_obj_attrs(const DoutPrefixProvider* dpp, Attrs* setattrs, Attrs* delattrs, optional_yield y, uint32_t flags) = 0;
    /** Get attributes for this object */
    virtual int get_obj_attrs(optional_yield y, const DoutPrefixProvider* dpp) = 0;
    /** Modify attributes for this object. */
    virtual int modify_obj_attrs(const char* attr_name, bufferlist& attr_val, optional_yield y, const DoutPrefixProvider* dpp,
                                 uint32_t flags = rgw::sal::FLAG_LOG_OP) = 0;
    /** Delete attributes for this object */
    virtual int delete_obj_attrs(const DoutPrefixProvider* dpp, const char* attr_name, optional_yield y) = 0;
    /** The same three, guarded on `guard` (AttrGuard).  FSIO on RADOS
     * compares it on a file head in an FSIO bucket (FSIO_RADOS_DESIGN.md
     * §3.9);  a driver that has no such comparison ignores it */
    virtual int set_obj_attrs(const DoutPrefixProvider* dpp, Attrs* setattrs, Attrs* delattrs, optional_yield y, uint32_t flags,
                              const AttrGuard* guard) {
      return set_obj_attrs(dpp, setattrs, delattrs, y, flags);
    }
    virtual int modify_obj_attrs(const char* attr_name, bufferlist& attr_val, optional_yield y, const DoutPrefixProvider* dpp,
                                 uint32_t flags, const AttrGuard* guard) {
      return modify_obj_attrs(attr_name, attr_val, y, dpp, flags);
    }
    virtual int delete_obj_attrs(const DoutPrefixProvider* dpp, const char* attr_name, optional_yield y,
                                 const AttrGuard* guard) {
      return delete_obj_attrs(dpp, attr_name, y);
    }
    /** Check to see if this object has expired */
    virtual bool is_expired() = 0;
    /** Create a randomized instance ID for this object */
    virtual void gen_rand_obj_instance_name() = 0;
    /** Get a multipart serializer for this object */
    virtual std::unique_ptr<MPSerializer> get_serializer(const DoutPrefixProvider *dpp, optional_yield y,
							 const std::string& lock_name) = 0;
    /** Move the data of an object to new placement storage */
    virtual int transition(Bucket* bucket,
			   const rgw_placement_rule& placement_rule,
			   const real_time& mtime,
			   uint64_t olh_epoch,
			   const DoutPrefixProvider* dpp,
			   optional_yield y,
                           uint32_t flags) = 0;
    /** Move an object to the cloud */
    virtual int transition_to_cloud(Bucket* bucket,
			   rgw::sal::PlacementTier* tier,
			   rgw_bucket_dir_entry& o,
			   std::set<std::string>& cloud_targets,
			   CephContext* cct,
			   bool update_object,
			   const DoutPrefixProvider* dpp,
			   optional_yield y) = 0;
    virtual int restore_obj_from_cloud(Bucket* bucket,
			   rgw::sal::PlacementTier* tier,
			   CephContext* cct,
		           std::optional<uint64_t> days,
   	 		   bool& in_progress,
			   uint64_t& size,
			   const DoutPrefixProvider* dpp,
			   optional_yield y) = 0;
    /** Check to see if two placement rules match */
    virtual bool placement_rules_match(rgw_placement_rule& r1, rgw_placement_rule& r2) = 0;
    /** Dump driver-specific object layout info in JSON */
    virtual int dump_obj_layout(const DoutPrefixProvider *dpp, optional_yield y, Formatter* f) = 0;

  /* A transfer data type describing metadata specific to one part of a
   * completed multipart upload object, following the GetObjectAttributes
   * response syntax for Object::Parts here:
   * https://docs.aws.amazon.com/AmazonS3/latest/API/API_GetObjectAttributes.html */
    class Part
    {
    public:
      int part_number;
      uint32_t part_size;
      rgw::cksum::Cksum cksum;
    }; /* Part */

    /* callback function/object used by list_parts */
    using list_parts_each_t =
      const fu2::unique_function<int(const Part&) const>;
  
    /** If multipart, enumerate (a range [marker..marker+[min(max_parts, parts_count-1)] of) parts of the object */
    virtual int list_parts(const DoutPrefixProvider* dpp, CephContext* cct,
			   int max_parts, int marker, int* next_marker,
			   bool* truncated, list_parts_each_t&& each_func,
			   optional_yield y) = 0;

    /** Get the cached attributes for this object */
    virtual Attrs& get_attrs(void) = 0;
    /** Get the (const) cached attributes for this object */
    virtual const Attrs& get_attrs(void) const = 0;
    /** Set the cached attributes for this object */
    virtual int set_attrs(Attrs a) = 0;
    /** Check to see if attributes are cached on this object */
    virtual bool has_attrs(void) = 0;
    /** Check to see if an attribute exists, and return it's value if it does */
    virtual bool get_attr(const std::string& name, bufferlist &dest) = 0;
    /** Get the cached modification time for this object */
    virtual ceph::real_time get_mtime(void) const = 0;
    /** Set the cached modification time for this object */
    virtual void set_mtime(ceph::real_time&) = 0;
    /** Get the cached size for this object */
    virtual uint64_t get_size(void) const = 0;
    /** Get the cached accounted size for this object */
    virtual uint64_t get_accounted_size(void) const = 0;
    /** Set the cached accounted size for this object */
    virtual void set_accounted_size(uint64_t) = 0;
    /** Get the cached epoch for this object */
    virtual uint64_t get_epoch(void) const = 0;
    /** Set the cached epoch for this object */
    virtual void set_epoch(uint64_t) = 0;
    /** Get the cached short zone id for this object */
    virtual uint32_t get_short_zone_id(void) const = 0;
    /** Set the cached short zone id for this object */
    virtual void set_short_zone_id(uint32_t) = 0;
    /** Get the bucket containing this object */
    virtual Bucket* get_bucket(void) const = 0;
    /** Set the bucket containing this object */
    virtual void set_bucket(Bucket* b) = 0;
    /** Get the sharding hash representation of this object */
    virtual std::string get_hash_source(void) = 0;
    /** Set the sharding hash representation of this object */
    virtual void set_hash_source(std::string s) = 0;
    /** Build an Object Identifier string for this object */
    virtual std::string get_oid(void) const = 0;
    /** True if this object is stored in the extra data pool */
    virtual bool get_in_extra_data(void) = 0;
    /** True if this object exists in the store */
    virtual bool exists(void) = 0;
    /** Set the in_extra_data field */
    virtual void set_in_extra_data(bool i) = 0;
    /** Helper to sanitize object size, offset, and end values */
    int range_to_ofs(uint64_t obj_size, int64_t &ofs, int64_t &end);
    /** Set the cached size of this object */
    virtual void set_obj_size(uint64_t s) = 0;
    /** Set the cached name of this object */
    virtual void set_name(const std::string& n) = 0;
    /** Set the cached key of this object */
    virtual void set_key(const rgw_obj_key& k) = 0;
    /** Get an rgw_obj representing this object */
    virtual rgw_obj get_obj(void) const = 0;

    /** Restore the previous swift version of this object */
    virtual int swift_versioning_restore(const ACLOwner& owner,
                                         const rgw_user& remote_user,
                                         bool& restored,
                                         const DoutPrefixProvider* dpp,
                                         optional_yield y) = 0;
    /** Copy the current version of a swift object to the configured destination bucket*/
    virtual int swift_versioning_copy(const ACLOwner& owner,
                                      const rgw_user& remote_user,
				      const DoutPrefixProvider* dpp,
				      optional_yield y) = 0;

    /** Get a new ReadOp for this object */
    virtual std::unique_ptr<ReadOp> get_read_op() = 0;
    /** Get a new DeleteOp for this object */
    virtual std::unique_ptr<DeleteOp> get_delete_op() = 0;

    /// Return stored torrent info or -ENOENT if there isn't any.
    virtual int get_torrent_info(const DoutPrefixProvider* dpp,
                                 optional_yield y, bufferlist& bl) = 0;

    /** Get the version tracker for this object */
    virtual RGWObjVersionTracker& get_version_tracker() = 0;

    /** Get the OMAP values matching the given set of keys */
    virtual int omap_get_vals_by_keys(const DoutPrefixProvider *dpp, const std::string& oid,
			      const std::set<std::string>& keys,
			      Attrs* vals) = 0;
    /** Get a single OMAP value matching the given key */
    virtual int omap_set_val_by_key(const DoutPrefixProvider *dpp, const std::string& key, bufferlist& val,
				    bool must_exist, optional_yield y) = 0;
    /** Change the ownership of this object */
    virtual int chown(const DoutPrefixProvider* dpp,
                      const rgw_owner& new_owner,
                      const std::string& new_owner_name,
                      optional_yield y) = 0;

    /** Check to see if the given object pointer is uninitialized */
    static bool empty(const Object* o) { return (!o || o->empty()); }
    /** Check to see if the given object unique pointer is uninitialized */
    static bool empty(const std::unique_ptr<Object>& o) { return (!o || o->empty()); }
    /** Get a unique copy of this object */
    virtual std::unique_ptr<Object> clone() = 0;

    virtual jspan_context& get_trace() = 0;
    virtual void set_trace (jspan_context&& _trace_ctx) = 0;
    /** FSIO:  the librgw mount an operation on this object serves, which
     *  the notification of its change carries, so that mount skips it;
     *  0 for none */
    virtual void set_fsio_origin(uint64_t mount) {}
    virtual uint64_t get_fsio_origin() const { return 0; }
    /** FSIO:  a copy onto this object is an NFS rename's;  null for none */
    virtual void set_fsio_rename(FSIORenameCopy* r) {}
    virtual FSIORenameCopy* get_fsio_rename() const { return nullptr; }

    /* dang - This is temporary, until the API is completed */
    /** Get the key for this object */
    virtual rgw_obj_key& get_key() = 0;
    /** Set the instance for this object */
    virtual void set_instance(const std::string &i) = 0;
    /** Get the instance for this object */
    virtual const std::string &get_instance() const = 0;
    /** Check to see if this object has an instance set */
    virtual bool have_instance(void) = 0;
    /** Clear the instance on this object */
    virtual void clear_instance() = 0;
    /** Mark this as a cache request */
    virtual void set_cache_request() = 0;

    /** Print the User to @a out */
    virtual void print(std::ostream& out) const = 0;

    friend inline std::ostream& operator<<(std::ostream& out, const Object& o) {
      o.print(out);
      return out;
    }
    friend inline std::ostream& operator<<(std::ostream& out, const Object* o) {
      if (!o)
	out << "<NULL>";
      else
	o->print(out);
      return out;
    }
    friend inline std::ostream& operator<<(std::ostream& out, const std::unique_ptr<Object>& p) {
      out << p.get();
      return out;
    }
};

/** FSIO_RADOS_DESIGN.md §7, A.7:  the FSIO subinterface, a bucket's
 *  calls that need no open handle */
class FSIODriver {
public:
  virtual ~FSIODriver() = default;

  /** the librgw mount these calls serve:  their changes' notifications,
   *  and the handles open() returns, carry it (DECISIONS 2026-12-07) */
  virtual void set_origin(uint64_t mount) {}

  /** FSIO_LOCKING_DESIGN.md §9 (R3, R6, DECISIONS 2026-12-12 (B′)):  an
   *  open reclaim of `client`'s open-owner `owner` on `key`, before the
   *  open joins:  the open recorded for it (its CLIENT_OPEN hint), or its
   *  denies, at a dead incarnation it may reclaim from;  its denies
   *  retired, guarded;  `from`, FSIOReclaim's, for the open's join;
   *  `recorded`, those holding its hint, for retire_client_open() once the
   *  open is made.  With neither, the client's delegation of the file counts
   *  as its open's record (DECISIONS 2026-12-28, (C1)), one to read for an open
   *  not to write (`writer`) only:  `delegated`, for client_delegated() once
   *  the open is made.  -EBUSY:  one still listed or pending, reclaimed again
   *  later;  -ESRCH:  nothing of the open-owner's to reclaim */
  virtual int reclaim_open(const DoutPrefixProvider* dpp,
			   const rgw_obj_key& key,
			   const Object::FSIOObject::LockClient& client,
			   const std::string& owner, bool writer,
			   boost::container::flat_map<uint64_t, uint64_t>* from,
			   boost::container::flat_set<uint64_t>* recorded,
			   bool* delegated) {
    return -ESRCH;
  }
  /** §9 ((C1)):  an open reclaimed by its client's delegation made:  0, the
   *  delegation recorded still, here or where it was;  gone (the window ended
   *  meanwhile), -ESRCH */
  virtual int client_delegated(const DoutPrefixProvider* dpp,
			       const rgw_obj_key& key,
			       const Object::FSIOObject::LockClient& client,
			       bool writer) {
    return -ESRCH;
  }
  /** §9 (R6, (B′)):  a reclaimed open made:  its CLIENT_OPEN hint at
   *  `incs` removed, guarded;  none found (the window ended meanwhile),
   *  -ESRCH */
  virtual int retire_client_open(const DoutPrefixProvider* dpp,
				 const rgw_obj_key& key,
				 const Object::FSIOObject::LockClient& client,
				 const std::string& owner,
				 const boost::container::flat_set<uint64_t>& incs) {
    return -ESRCH;
  }
  /** §9 (R6, (B′)):  `client`'s open-owner `owner` has an NFSv4 open of
   *  `key` (`add`), or no longer:  its CLIENT_OPEN hint set or removed,
   *  not waited */
  virtual void client_open(const DoutPrefixProvider* dpp,
			   const rgw_obj_key& key,
			   const Object::FSIOObject::LockClient& client,
			   const std::string& owner, bool add) {}

  /** FSIO_LOCKING_DESIGN.md §9 (R6, review M2, DECISIONS 2026-12-12):
   *  a REMOVE, RENAME or size change of `key` while it holds lock state of
   *  a dead incarnation whose reclaim window has not ended:  -EBUSY, so
   *  its clients' reclaims find the file as they left it.  `removal`
   *  (§6.3), an NFS REMOVE or RENAME:  -EAGAIN while another gateway's
   *  client holds a delegation of it, which is recalled */
  virtual int reclaim_hold(const DoutPrefixProvider* dpp,
			   const rgw_obj_key& key, bool removal) {
    return 0;
  }

  /** an FSIO view on an object or object prototype */
  virtual Object::FSIOResult open(
    const DoutPrefixProvider* dpp, const rgw_obj_key& key,
    uint32_t flags = Object::FSIOObject::OPEN_FLAG_NONE,
    const Object::FSIOCreateSpec* spec = nullptr,
    const rgw_owner* writer = nullptr,
    const Object::FSIOReclaim* reclaim = nullptr) = 0;

  /** Resolve the positional (NFS) view of this name: the active
   *  shadow if one exists, else the published object.  A probe, not
   *  an open--it constructs no FSIOObject, retains no descriptor, and
   *  never creates a shadow, so it is cheap enough for a lookup which
   *  runs per dirent.  st->st_mode carries the type, so one call
   *  disambiguates a file from a directory;  `view`, when given, the
   *  view a change is then guarded on.
   *
   *  Returns -ENOENT when neither view exists, and -ENOTSUP when the
   *  driver has no positional view of this name:  a name only the S3 op
   *  path can resolve.  On RADOS that is any name with no head, since
   *  its directories are prefixes;  a name being created is answered
   *  from its head (FSIO_RADOS_DESIGN.md §3.1).  A caller which gets
   *  -ENOTSUP falls back to resolving through the S3 op path, which is
   *  frozen legacy and should not be extended.
   */
  virtual int stat_view(const DoutPrefixProvider* dpp,
			const rgw_obj_key& key, struct stat* st,
			Attrs* attrs, FSIOView* view, uint32_t flags) = 0;

  /* setattrs() flags */
  static constexpr uint32_t SETATTRS_CREATION = 0x0001;	/* no chown clear */
  static constexpr uint32_t SETATTRS_XATTR_CREATE = 0x0002;	/* RFC 8276 */
  static constexpr uint32_t SETATTRS_XATTR_REPLACE = 0x0004;

  /** An rgw_file attribute change in place (§3.9), guarded on `guard`,
   *  which a success updates;  `st_out` and `change_out` the object
   *  after it.  -ECANCELED:  the guard is stale;  -ENOTSUP:  the caller
   *  keeps its own path (a name this driver does not serve so) */
  virtual int setattrs(const DoutPrefixProvider* dpp,
		       const rgw_obj_key& key, const FSIOAttrSet& set,
		       const std::set<std::string>& remove,
		       const struct rgw_call_ctx* ctx, FSIOView& guard,
		       struct stat* st_out, uint64_t* change_out,
		       uint32_t flags) = 0;

  /** §4.4, A.5:  librgw changed the entries of the directory `dir` names
   *  (its key in the bucket;  empty, the bucket's own):  other gateways
   *  drop their cached listings and negative entries */
  virtual void entries_changed(const DoutPrefixProvider* dpp,
			       const std::string& dir) {}
  /** inflight/fsio-rename.md P-1:  a whole rename of `src` to `dst` in
   *  `dst_bucket`, for a backend that can make one transactionally;
   *  -ENOTSUP, the caller takes the steps, through renamer() */
  virtual int rename(const DoutPrefixProvider* dpp, const rgw_obj_key& src,
		     Bucket* dst_bucket, const rgw_obj_key& dst) {
    return -ENOTSUP;
  }
  /** 3b, V-4:  a versioned destination's current version, before the
   *  hold, into `copy`;  -ENOTSUP where the steps are not offered */
  virtual int rename_destination(const DoutPrefixProvider* dpp,
				 const rgw_obj_key& key,
				 FSIORenameCopy* copy) {
    return -ENOTSUP;
  }
  /** P-3:  a handle of the rename's own on `key` (Z4), joined to nothing;
   *  null where the steps are not offered */
  virtual std::unique_ptr<Object::FSIOObject> renamer(
    const DoutPrefixProvider* dpp, const rgw_obj_key& key) {
    return nullptr;
  }
};

/**
 * @brief Abstraction of a single part of a multipart upload
 */
class MultipartPart {
public:
  MultipartPart() = default;
  virtual ~MultipartPart() = default;

  /** Get the part number of this part */
  virtual uint32_t get_num() = 0;
  /** Get the size of this part */
  virtual uint64_t get_size() = 0;
  /** Get the etag of this part */
  virtual const std::string& get_etag() = 0;
  /** Get the modification time of this part */
  virtual ceph::real_time& get_mtime() = 0;
  /** Get computed (or default/empty) checksum */
  virtual const std::optional<rgw::cksum::Cksum>& get_cksum() = 0;
};

/**
 * @brief Abstraction of a multipart upload
 *
 * This represents a multipart upload.  For large objects, it's inefficient to do a
 * single, long-lived upload of the object.  Instead, protocols such as S3 allow the
 * client to start a multipart upload, and then upload object in smaller parts in
 * parallel.  A MultipartUpload consists of a target bucket, a unique identifier, and a
 * set of upload parts.
 */
class MultipartUpload {
public:
  using prefix_map_t = boost::container::flat_map<uint32_t, boost::container::flat_set<std::string>>;

  //object lock
  std::optional<RGWObjectRetention> obj_retention = std::nullopt;
  std::optional<RGWObjectLegalHold> obj_legal_hold = std::nullopt;

  rgw::cksum::Type cksum_type = rgw::cksum::Type::none;

  // only a few (currently CRC) checksums are not composite
  uint16_t cksum_flags{rgw::cksum::Cksum::FLAG_COMPOSITE};

  MultipartUpload() = default;
  virtual ~MultipartUpload() = default;

  /** Get the name of the object representing this upload in the backing store */
  virtual const std::string& get_meta() const = 0;
  /** Get the name of the target object for this upload */
  virtual const std::string& get_key() const = 0;
  /** Get the unique ID of this upload */
  virtual const std::string& get_upload_id() const = 0;
  /** Get the owner of this upload */
  virtual const ACLOwner& get_owner() const = 0;
  /** Get the modification time of this upload */
  virtual ceph::real_time& get_mtime() = 0;

  /** Get all the cached parts that make up this upload */
  virtual std::map<uint32_t, std::unique_ptr<MultipartPart>>& get_parts() = 0;

  /** Get the trace context of this upload */
  virtual jspan_context& get_trace() = 0;

  /** Get the Object that represents this upload */
  virtual std::unique_ptr<rgw::sal::Object> get_meta_obj() = 0;

  /** True if this store persists per-part GCM salts; gates AEAD UploadPart salt emission. */
  virtual bool supports_crypt_part_salts() const { return false; }

  /** Initialize this upload */
  virtual int init(const DoutPrefixProvider* dpp, optional_yield y, ACLOwner& owner, rgw_placement_rule& dest_placement, rgw::sal::Attrs& attrs) = 0;
  /** List all the parts of this upload, filling the parts cache */
  virtual int list_parts(const DoutPrefixProvider* dpp, CephContext* cct,
			 int max_parts, int marker,
			 int* next_marker, bool* truncated, optional_yield y,
			 bool assume_unsorted = false) = 0;
  /** Abort this upload */
  virtual int abort(const DoutPrefixProvider* dpp, CephContext* cct, optional_yield y) = 0;
  /** Complete this upload, making it available as a normal object */
  virtual int complete(const DoutPrefixProvider* dpp,
		       optional_yield y, CephContext* cct,
		       std::map<int, std::string>& part_etags,
		       std::list<rgw_obj_index_key>& remove_objs,
		       uint64_t& accounted_size, bool& compressed,
		       RGWCompressionInfo& cs_info, off_t& ofs,
		       std::string& tag, ACLOwner& owner,
		       uint64_t olh_epoch,
		       rgw::sal::Object* target_obj,
           prefix_map_t& processed_prefixes,
           const char *if_match = nullptr,
           const char *if_nomatch = nullptr) = 0;
  /** Cleanup orphaned parts caused by racing condition involving part upload retry */
  virtual int cleanup_orphaned_parts(const DoutPrefixProvider *dpp,
                                     CephContext *cct, optional_yield y,
                                     const rgw_obj& obj,
                                     std::list<rgw_obj_index_key>& remove_objs,
                                     prefix_map_t& processed_prefixes) = 0;

  /** Get placement and/or attribute info for this upload */
  virtual int get_info(const DoutPrefixProvider *dpp, optional_yield y, rgw_placement_rule** rule, rgw::sal::Attrs* attrs = nullptr) = 0;

  /** Get a Writer to write to a part of this upload */
  virtual std::unique_ptr<Writer> get_writer(const DoutPrefixProvider *dpp,
			  optional_yield y,
			  rgw::sal::Object* obj,
			  const ACLOwner& owner,
			  const rgw_placement_rule *ptail_placement_rule,
			  uint64_t part_num,
			  const std::string& part_num_str) = 0;

  /** Print the Upload to @a out */
  virtual void print(std::ostream& out) const = 0;

  friend inline std::ostream& operator<<(std::ostream& out, const MultipartUpload& u) {
    u.print(out);
    return out;
  }
  friend inline std::ostream& operator<<(std::ostream& out, const MultipartUpload* u) {
    if (!u)
      out << "<NULL>";
    else
      u->print(out);
    return out;
  }
  friend inline std::ostream& operator<<(std::ostream& out, const
				    std::unique_ptr<MultipartUpload>& p) {
    out << p.get();
    return out;
  }
};

/**
 * @brief Interface of a lock/serialization
 */
class Serializer {
public:
  Serializer() = default;
  virtual ~Serializer() = default;

  /** Try to take the lock for the given amount of time. */
  virtual int try_lock(const DoutPrefixProvider *dpp, ceph::timespan dur, optional_yield y) = 0;
  /** Unlock the lock */
  virtual int unlock(const DoutPrefixProvider *dpp, optional_yield y)  = 0;

  /** Print the Serializer to @a out */
  virtual void print(std::ostream& out) const = 0;

  friend inline std::ostream& operator<<(std::ostream& out, const Serializer& s) {
    s.print(out);
    return out;
  }
  friend inline std::ostream& operator<<(std::ostream& out, const Serializer* s) {
    if (!s)
      out << "<NULL>";
    else
      s->print(out);
    return out;
  }
};

/** @brief Abstraction of a serializer for multipart uploads
 */
class MPSerializer : public Serializer {
public:
  MPSerializer() = default;
  virtual ~MPSerializer() = default;

  virtual void clear_locked() = 0;
  /** Check to see if locked */
  virtual bool is_locked() = 0;
};

/** @brief Abstraction of a serializer for Lifecycle
 */
class LCSerializer : public Serializer {
public:
  LCSerializer() {}
  virtual ~LCSerializer() = default;
};

/** Head of a lifecycle run.  Used for tracking parallel lifecycle runs. */
struct LCHead {
  time_t start_date = 0;
  std::string marker;
  time_t shard_rollover_date = 0;
};

/** Single entry in a lifecycle run.  Multiple entries can exist processing different
 * buckets. */
struct LCEntry {
  std::string bucket;
  uint64_t start_time = 0;
  uint32_t status = 0;
};

/**
 * @brief Abstraction for lifecycle processing
 *
 * Lifecycle processing loops over the objects in a bucket, applying per-bucket policy
 * to each object.  Examples of policy can be deleting after a certain amount of time,
 * deleting extra versions, changing the storage class, and so on.
 */
class Lifecycle {
public:
  Lifecycle() = default;
  virtual ~Lifecycle() = default;

  /** Get an entry matching the given marker */
  virtual int get_entry(const DoutPrefixProvider* dpp, optional_yield y,
                        const std::string& oid, const std::string& marker,
                        LCEntry& entry) = 0;
  /** Get the entry following the given marker */
  virtual int get_next_entry(const DoutPrefixProvider* dpp, optional_yield y,
                             const std::string& oid, const std::string& marker,
                             LCEntry& entry) = 0;
  /** Store a modified entry in then backing store */
  virtual int set_entry(const DoutPrefixProvider* dpp, optional_yield y,
                        const std::string& oid, const LCEntry& entry) = 0;
  /** List all known entries */
  virtual int list_entries(const DoutPrefixProvider* dpp, optional_yield y,
                           const std::string& oid, const std::string& marker,
			   uint32_t max_entries,
			   std::vector<LCEntry>& entries) = 0;
  /** Remove an entry from the backing store */
  virtual int rm_entry(const DoutPrefixProvider* dpp, optional_yield y,
                       const std::string& oid, const LCEntry& entry) = 0;
  /** Get a head */
  virtual int get_head(const DoutPrefixProvider* dpp, optional_yield y,
                       const std::string& oid, LCHead& head) = 0;
  /** Store a modified head to the backing store */
  virtual int put_head(const DoutPrefixProvider* dpp, optional_yield y,
                       const std::string& oid, const LCHead& head) = 0;

  /** Get a serializer for lifecycle */
  virtual std::unique_ptr<LCSerializer> get_serializer(const std::string& lock_name,
						       const std::string& oid,
						       const std::string& cookie) = 0;
};

/** @brief Abstraction of a serializer for Restore
 */
class RestoreSerializer : public Serializer {
public:
  RestoreSerializer() {}
  virtual ~RestoreSerializer() = default;
};

/**
 * @brief Abstraction for restore processing
 *
 * The Restore class is designed to manage the restoration of objects
 * from cloud tier storage back into the Ceph cluster. This is particularly used
 * for objects stored in cold storage solutions like AWS Glacier or Tape-based systems,
 * where retrieval operations are asynchronous and can take a significant amount of time.
 */
class Restore {

public:
  Restore() = default;
  virtual ~Restore() = default;
  virtual int initialize(const DoutPrefixProvider* dpp, optional_yield y,
		  int n_objs, std::vector<std::string>& obj_names) = 0;  
  /** Add list of restore entries */
  virtual int add_entries(const DoutPrefixProvider* dpp, optional_yield y,
	       int index, const std::vector<rgw::restore::RestoreEntry>& restore_entries) = 0;
  /** List all known entries given a marker */
  virtual int list(const DoutPrefixProvider *dpp, optional_yield y,
	       	   int index,
	           const std::string& marker, std::string* out_marker,
		   uint32_t max_entries, std::vector<rgw::restore::RestoreEntry>& entries,
		   bool* truncated) = 0;

  /** Trim restore entries upto the marker */
  virtual int trim_entries(const DoutPrefixProvider *dpp, optional_yield y,
		 	  int index, const std::string_view& marker) = 0;

  /** Get a serializer for restore processing */
  virtual std::unique_ptr<RestoreSerializer> get_serializer(
		  				const std::string& lock_name,
						const std::string& oid,
						const std::string& cookie) = 0;
};
  
/**
 * @brief Abstraction for a Notification event
 *
 * RGW can generate notifications for various events, such as object creation or
 * deletion.
 */
class Notification {
protected:
  public:
    Notification() {}

    virtual ~Notification() = default;

    /** Indicate the start of the event associated with this notification */
    virtual int publish_reserve(const DoutPrefixProvider *dpp, RGWObjTags* obj_tags = nullptr) = 0;
    /** Indicate the successful completion of the event associated with this notification */
    virtual int publish_commit(const DoutPrefixProvider* dpp, uint64_t size,
			       const ceph::real_time& mtime, const std::string& etag, const std::string& version) = 0;
};

/**
 * @brief Abstraction for an asynchronous writer
 *
 * Writing is done through a set of filters.  This allows chaining filters to do things
 * like compression and encryption on async writes.  This is the base abstraction for
 * those filters.
 */
class Writer : public ObjectProcessor {
public:
  Writer() {}
  virtual ~Writer() = default;

  /** prepare to start processing object data */
  virtual int prepare(optional_yield y) = 0;

  /**
   * Process a buffer. Called multiple times to write different buffers.
   * data.length() == 0 indicates the last call and may be used to flush
   * the data buffers.
   */
  virtual int process(bufferlist&& data, uint64_t offset) = 0;

  /** complete the operation and make its result visible to clients */
  virtual int complete(size_t accounted_size, const std::string& etag,
                       ceph::real_time *mtime, ceph::real_time set_mtime,
                       std::map<std::string, bufferlist>& attrs,
		       const std::optional<rgw::cksum::Cksum>& cksum,
                       ceph::real_time delete_at,
                       const char *if_match, const char *if_nomatch,
                       const std::string *user_data,
                       rgw_zone_set *zones_trace, bool *canceled,
                       const req_context& rctx,
                       uint32_t flags) = 0;
};


/**
 * @brief Abstraction of a placement tier
 *
 * This abstraction allows access to information about placement tiers,
 * including storage class.
 */
class PlacementTier {
public:
  virtual ~PlacementTier() = default;

  /** Get the type of this tier */
  virtual const std::string& get_tier_type() = 0;
  /** Is the type of this tier cloud-s3/cloud-s3-glacier */
  virtual bool is_tier_type_s3() = 0;
  /** Get the storage class of this tier */
  virtual const std::string& get_storage_class() = 0;
  /** Should we retain the head object when transitioning */
  virtual bool retain_head_object() = 0;
  /** Should we retain versioned objects without creating a delete marker */
  virtual bool retain_current_version() = 0;
  /** Is read_through allowed */
  virtual bool allow_read_through() = 0;
  /** Get read_through restore_days */
  virtual uint64_t get_read_through_restore_days() = 0;
  /** Get the placement rule associated with this tier */
};

/**
 * @brief Abstraction of a zone group
 *
 * This class allows access to information about a zonegroup.  It may be the
 * group containing the current zone, or another group.
 */
class ZoneGroup {
public:
  virtual ~ZoneGroup() = default;
  /** Get the ID of this zonegroup */
  virtual const std::string& get_id() const = 0;
  /** Get the name of this zonegroup */
  virtual const std::string& get_name() const = 0;
  /** Determine if two zonegroups are the same */
  virtual int equals(const std::string& other_zonegroup) const = 0;
  /** Check if a placement target (by name) exists in this zonegroup */
  virtual bool placement_target_exists(std::string& target) const = 0;
  /** Check if this is the master zonegroup */
  virtual bool is_master_zonegroup() const = 0;
  /** Get the API name of this zonegroup */
  virtual const std::string& get_api_name() const = 0;
  /** Get the list of placement target names for this zone */
  virtual void get_placement_target_names(std::set<std::string>& names) const = 0;
  /** Get the name of the default placement target for this zone */
  virtual const std::string& get_default_placement_name() const = 0;
  /** Get the list of hostnames from this zone */
  virtual int get_hostnames(std::list<std::string>& names) const = 0;
  /** Get the list of hostnames that host s3 websites from this zone */
  virtual int get_s3website_hostnames(std::list<std::string>& names) const = 0;
  /** Get the number of zones in this zonegroup */
  virtual int get_zone_count() const = 0;
  /** Get the placement tier associated with the rule */
  virtual int get_placement_tier(const rgw_placement_rule& rule, std::unique_ptr<PlacementTier>* tier) = 0;
  /** Get a zone by ID */
  virtual int get_zone_by_id(const std::string& id, std::unique_ptr<Zone>* zone) = 0;
  /** Get a zone by Name */
  virtual int get_zone_by_name(const std::string& name, std::unique_ptr<Zone>* zone) = 0;
  /** List zones in zone group by ID */
  virtual int list_zones(std::list<std::string>& zone_ids) = 0;
  /** Clone a copy of this zonegroup. */
  virtual std::unique_ptr<ZoneGroup> clone() = 0;
};

/**
 * @brief Abstraction of a Zone
 *
 * This abstraction allows access to information about zones.  This can be the zone
 * containing the RGW, or another zone.
 */
class Zone {
  public:
    virtual ~Zone() = default;

    /** Clone a copy of this zone. */
    virtual std::unique_ptr<Zone> clone() = 0;
    /** Get info about the zonegroup containing this zone */
    virtual ZoneGroup& get_zonegroup() = 0;
    /** Get the ID of this zone */
    virtual const std::string& get_id() = 0;
    /** Get the name of this zone */
    virtual const std::string& get_name() const = 0;
    /** True if this zone is writable */
    virtual bool is_writeable() = 0;
    /** Get the URL for the endpoint for redirecting to this zone */
    virtual bool get_redirect_endpoint(std::string* endpoint) = 0;
    /** Get the current period ID for this zone */
    virtual const std::string& get_current_period_id() = 0;
    /** Get thes system access key for this zone */
    virtual const RGWAccessKey& get_system_key() = 0;
    /** Get the name of the realm containing this zone */
    virtual const std::string& get_realm_name() = 0;
    /** Get the ID of the realm containing this zone */
    virtual const std::string& get_realm_id() = 0;
    /** Get the tier type for the zone */
    virtual const std::string_view get_tier_type() = 0;
    /** Get a handler for zone sync policy. */
    virtual RGWBucketSyncPolicyHandlerRef get_sync_policy_handler() = 0;
};

/**
 * @brief Abstraction of a manager for Lua scripts and packages
 *
 * RGW can load and process Lua scripts.  This will handle loading/storing scripts; adding, deleting, and listing packages
 */
class LuaManager {
public:
  virtual ~LuaManager() = default;

  /** Get a script named with the given key from the backing store */
  virtual int get_script(const DoutPrefixProvider* dpp, optional_yield y, const std::string& key, std::string& script) = 0;
  /** Get a copy of the lua bytecode if it exists, else the script named with the given key from the backing store */
  virtual std::tuple<rgw::lua::LuaCodeType, int> get_script_or_bytecode(const DoutPrefixProvider* dpp, optional_yield y, const std::string& key) = 0;
  /** Put a script named with the given key to the backing store */
  virtual int put_script(const DoutPrefixProvider* dpp, optional_yield y, const std::string& key, const std::string& script) = 0;
  /** Delete a script named with the given key from the backing store */
  virtual int del_script(const DoutPrefixProvider* dpp, optional_yield y, const std::string& key) = 0;
  /** Add a lua package */
  virtual int add_package(const DoutPrefixProvider* dpp, optional_yield y, const std::string& package_name) = 0;
  /** Remove a lua package */
  virtual int remove_package(const DoutPrefixProvider* dpp, optional_yield y, const std::string& package_name) = 0;
  /** List lua packages */
  virtual int list_packages(const DoutPrefixProvider* dpp, optional_yield y, rgw::lua::packages_t& packages) = 0;
  /** Reload lua packages */
  virtual int reload_packages(const DoutPrefixProvider* dpp, optional_yield y) = 0;
  /** Get the path to the loarocks install location **/
  virtual const std::string& luarocks_path() const = 0;
  /** Set the path to the loarocks install location **/
  virtual void set_luarocks_path(const std::string& path) = 0;

  virtual void set_lua_background(rgw::lua::Background* background) = 0;
};

/* FSIO_RADOS_DESIGN.md §3.5, E1:  a publish's ETag, the MD5 of [0, size)
 * as the FSIO handle reads it (holes as zeros), in lowercase hex;  every
 * FSIO driver's publish computes it this way */
int fsio_content_md5(const DoutPrefixProvider* dpp,
		     Object::FSIOObject& h, uint64_t size, std::string* hex);

// VectorBucket aliases Bucket (rgw_sal_fwd.h). Use Driver::load_vector_bucket()
// to resolve its entrypoint before using the common object interface.

/** @} namespace rgw::sal in group RGWSAL */
} } // namespace rgw::sal

/**
 * @brief A manager for Drivers
 *
 * This will manage the singleton instances of the various drivers.  Drivers come in two
 * varieties: Full and Raw.  A full driver is suitable for use in a radosgw daemon.  It
 * has full access to the cluster, if any.  A raw driver is a stripped down driver, used
 * for admin commands.
 */
class DriverManager {
public:
  struct Config {
    /** Name of store to create */
    std::string store_name;
    /** Name of filter to create or "none" */
    std::string filter_name;
  };

  DriverManager() {}
  /** Get a full driver by service name */
  static rgw::sal::Driver* get_storage(const DoutPrefixProvider* dpp,
				      CephContext* cct,
				      const Config& cfg,
				      boost::asio::io_context& io_context,
				      const rgw::SiteConfig& site_config,
				      bool use_gc_thread,
				      bool use_lc_thread,
				      bool use_restore_thread,
				      bool quota_threads,
				      bool run_sync_thread,
				      bool run_reshard_thread,
				      bool run_notification_thread,
				      bool run_bucket_logging_thread,
				      bool background_tasks,
				      optional_yield y,
              rgw::sal::ConfigStore* cfgstore,
				      bool use_cache = true,
				      bool use_gc = true,
                                      bool admin = false) {
    rgw::sal::Driver* driver = init_storage_provider(dpp, cct, cfg, io_context,
						   site_config,
						   use_gc_thread,
						   use_lc_thread,
						   use_restore_thread,
						   quota_threads,
						   run_sync_thread,
						   run_reshard_thread,
               run_notification_thread,
				                   run_bucket_logging_thread,
						   use_cache, use_gc,
						   background_tasks, y, cfgstore, admin);
    return driver;
  }
  /** Get a stripped down driver by service name */
  static rgw::sal::Driver* get_raw_storage(const DoutPrefixProvider* dpp,
					  CephContext* cct, const Config& cfg,
					  boost::asio::io_context& io_context,
					  const rgw::SiteConfig& site_config,
            rgw::sal::ConfigStore* cfgstore) {
    rgw::sal::Driver* driver = init_raw_storage_provider(dpp, cct, cfg,
							 io_context,
							 site_config,
               cfgstore);
    return driver;
  }
  /** Initialize a new full Driver */
  static rgw::sal::Driver* init_storage_provider(const DoutPrefixProvider* dpp,
						CephContext* cct,
						const Config& cfg,
						boost::asio::io_context& io_context,
						const rgw::SiteConfig& site_config,
						bool use_gc_thread,
						bool use_lc_thread,
						bool use_restore_thread,
						bool quota_threads,
						bool run_sync_thread,
						bool run_reshard_thread,
                                                bool run_notification_thread,
                                                bool run_bucket_logging_thread,
						bool use_metadata_cache,
						bool use_gc, bool background_tasks,
						optional_yield y, rgw::sal::ConfigStore* cfgstore, bool admin);
  /** Initialize a new raw Driver */
  static rgw::sal::Driver* init_raw_storage_provider(const DoutPrefixProvider* dpp,
						    CephContext* cct,
						    const Config& cfg,
						    boost::asio::io_context& io_context,
						    const rgw::SiteConfig& site_config,
                rgw::sal::ConfigStore* cfgstore);
  /** Close a Driver when it's no longer needed */
  static void close_storage(rgw::sal::Driver* driver);

  /** Get the config for Drivers */
  static Config get_config(bool admin, CephContext* cct);

  /** Create a ConfigStore */
  static auto create_config_store(const DoutPrefixProvider* dpp,
                                  std::string_view type)
      -> std::unique_ptr<rgw::sal::ConfigStore>;

};

#ifdef WITH_RADOSGW_RADOS
std::optional<neorados::RADOS>
make_neorados(
    CephContext* cct,
    boost::asio::io_context& io_context,
    std::optional<std::string> objecter_admin_socket_name = std::nullopt);
#endif

/** @} */
