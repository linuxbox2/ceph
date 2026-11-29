// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

/* N.B., this file defines functions of fundamental serialized types and
 * is compiled into cls_rgw.  Do not include files which can only be
 * compiled in radosgw contexts (e.g., rgw_sal.h, rgw_common.h)
 */

#include <string>

#include "include/function2.hpp"

#include "rgw_acl.h"

void RGWAccessControlList::register_grant(const ACLGrant& grant)
{
  ACLPermission perm = grant.get_permission();

  if (const auto* user = grant.get_user(); user) {
    acl_user_map[to_string(user->id)] |= perm.get_permissions();
  } else if (const auto* email = grant.get_email(); email) {
    acl_user_map[email->address] |= perm.get_permissions();
  } else if (const auto* group = grant.get_group(); group) {
    acl_group_map[group->type] |= perm.get_permissions();
  } else if (const auto* referer = grant.get_referer(); referer) {
    referer_list.emplace_back(referer->url_spec, perm.get_permissions());

    /* We're specially handling the Swift's .r:* as the S3 API has a similar
     * concept and thus we can have a small portion of compatibility here. */
     if (referer->url_spec == RGW_REFERER_WILDCARD) {
       acl_group_map[ACL_GROUP_ALL_USERS] |= perm.get_permissions();
     }
  }
}

void RGWAccessControlList::add_grant(const ACLGrant& grant)
{
  std::string id;
  if (const auto* user = grant.get_user(); user) {
    id = to_string(user->id);
  } else if (const auto* email = grant.get_email(); email) {
    id = email->address;
  } // other types share the empty key in the grant multimap
  grant_map.emplace(id, grant);
  register_grant(grant);
}

void RGWAccessControlList::remove_canon_user_grant(const rgw_owner& owner)
{
  const std::string& id = to_string(owner);
  grant_map.erase(id);
  acl_user_map.erase(id);
}

bool ACLOwner::empty() const
{
  return std::visit(fu2::overload(
      [] (const rgw_user& uid) { return uid.empty(); },
      [] (const rgw_account_id& aid) { return aid.empty(); }
      ), id);
}
