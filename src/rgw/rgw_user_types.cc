// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

/* N.B., this file defines functions of fundamental serialized types and
 * is compiled into cls_rgw.  Do not include files which can only be
 * compiled in radosgw contexts (e.g., rgw_sal.h, rgw_common.h)
 */

#include <algorithm>
#include <cctype>
#include <ostream>
#include <string>

#include <fmt/format.h>

#include "common/ceph_json.h"
#include "common/Formatter.h"

#include "rgw_account.h"
#include "rgw_basic_types.h" // operator<< for rgw_user

namespace rgw::account {

bool validate_id(std::string_view id, std::string* err_msg)
{
  if (id.size() != id_len) {
    if (err_msg) {
      *err_msg = fmt::format("account id must be {} bytes long", id_len);
    }
    return false;
  }
  if (id.compare(0, id_prefix.size(), id_prefix) != 0) {
    if (err_msg) {
      *err_msg = fmt::format("account id must start with {}", id_prefix);
    }
    return false;
  }
  auto suffix = id.substr(id_prefix.size());
  // all remaining bytes must be digits
  constexpr auto digit = [] (int c) { return std::isdigit(c); };
  if (!std::all_of(suffix.begin(), suffix.end(), digit)) {
    if (err_msg) {
      *err_msg = "account id must end with numeric digits";
    }
    return false;
  }
  return true;
}

} // namespace rgw::account

// rgw_account_id
void encode_json_impl(const char* name, const rgw_account_id& id, Formatter* f)
{
  f->dump_string(name, id);
}

void decode_json_obj(rgw_account_id& id, JSONObj* obj)
{
  decode_json_obj(static_cast<std::string&>(id), obj);
}

// rgw_owner variant
rgw_owner parse_owner(const std::string& str)
{
  if (rgw::account::validate_id(str)) {
    return rgw_account_id{str};
  } else {
    return rgw_user{str};
  }
}

std::string to_string(const rgw_owner& o)
{
  struct visitor {
    std::string operator()(const rgw_account_id& a) { return a; }
    std::string operator()(const rgw_user& u) { return u.to_str(); }
  };
  return std::visit(visitor{}, o);
}

std::ostream& operator<<(std::ostream& out, const rgw_owner& o)
{
  struct visitor {
    std::ostream& out;
    std::ostream& operator()(const rgw_account_id& a) { return out << a; }
    std::ostream& operator()(const rgw_user& u) { return out << u; }
  };
  return std::visit(visitor{out}, o);
}

void encode_json_impl(const char *name, const rgw_owner& o, ceph::Formatter *f)
{
  encode_json(name, to_string(o), f);
}

void decode_json_obj(rgw_owner& o, JSONObj *obj)
{
  std::string str;
  decode_json_obj(str, obj);
  o = parse_owner(str);
}
