// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

#include "rgw_fsio_notify.h"

#include "common/Formatter.h"
#include "common/versioned_variant.h"
#include "rgw_cache.h"

void rgw_fsio_change::dump(ceph::Formatter* f) const
{
  f->dump_unsigned("bucket_hash", bucket_hash);
  f->dump_unsigned("object_hash", object_hash);
  f->dump_unsigned("key_version", key_version);
  if (token) {
    f->open_object_section("token");
    token->dump(f);
    f->close_section();
  }
  f->dump_bool("nfs", nfs);
}

std::list<rgw_fsio_change> rgw_fsio_change::generate_test_instances()
{
  std::list<rgw_fsio_change> o;
  o.emplace_back();
  rgw_fsio_change c;
  c.bucket_hash = 1;
  c.object_hash = 2;
  c.key_version = 3;
  c.token = cls_rgw_fsio_view_token{};
  c.nfs = true;
  o.push_back(c);
  return o;
}

void rgw_fsio_notify::dump(ceph::Formatter* f) const
{
  f->dump_unsigned("origin", origin);
  f->dump_bool("reliable", reliable);
  f->dump_bool("present", present);
  f->dump_bool("counted", counted);
  f->open_array_section("changes");
  for (const auto& c : changes) {
    f->open_object_section("change");
    c.dump(f);
    f->close_section();
  }
  f->close_section();
}

std::list<rgw_fsio_notify> rgw_fsio_notify::generate_test_instances()
{
  std::list<rgw_fsio_notify> o;
  o.emplace_back();
  rgw_fsio_notify p;
  p.origin = 4100;
  p.present = true;
  p.counted = true;
  o.push_back(p);
  rgw_fsio_notify n;
  n.origin = 4100;
  for (auto& c : rgw_fsio_change::generate_test_instances()) {
    n.changes.push_back(c);
  }
  o.push_back(n);
  return o;
}

void rgw_fsio_lock_msg::dump(ceph::Formatter* f) const
{
  f->dump_unsigned("type", type);
  f->dump_unsigned("origin", origin);
  f->dump_string("bucket", bucket);
  f->dump_string("key", key);
  f->dump_unsigned("client_id", client_id);
}

std::list<rgw_fsio_lock_msg> rgw_fsio_lock_msg::generate_test_instances()
{
  std::list<rgw_fsio_lock_msg> o;
  rgw_fsio_lock_msg m;
  m.type = rgw_fsio_lock_msg::RECALL;
  m.origin = 1;
  m.bucket = "tenant/bucket";
  m.key = "dir/file";
  m.client_id = 2;
  o.push_back(std::move(m));
  o.emplace_back();
  return o;
}

void rgw_fsio_lock_reply::dump(ceph::Formatter* f) const
{
  f->dump_int("result", result);
}

std::list<rgw_fsio_lock_reply> rgw_fsio_lock_reply::generate_test_instances()
{
  std::list<rgw_fsio_lock_reply> o;
  o.push_back(rgw_fsio_lock_reply{-ENOENT});
  o.emplace_back();
  return o;
}

void rgw_fsio_present_ack::dump(ceph::Formatter* f) const
{
  f->dump_unsigned("instance", instance);
}

std::list<rgw_fsio_present_ack> rgw_fsio_present_ack::generate_test_instances()
{
  std::list<rgw_fsio_present_ack> o;
  o.emplace_back();
  rgw_fsio_present_ack a;
  a.instance = 4100;
  o.push_back(a);
  return o;
}

namespace rgw::fsio {

ceph::buffer::list encode_notify(const rgw_fsio_notify& n)
{
  ceph::buffer::list bl;
  const notify_msg m{std::in_place_index<1>, n};
  ceph::converted_variant::encode(m, bl);
  return bl;
}

bool is_fsio_message(const ceph::buffer::list& bl)
{
  if (bl.length() == 0) {
    return false;
  }
  auto p = bl.cbegin();
  uint8_t struct_v;
  p.copy(1, reinterpret_cast<char*>(&struct_v));
  return struct_v > ceph::converted_variant::converted_max_version;
}

rgw_fsio_notify decode_notify(const ceph::buffer::list& bl)
{
  notify_msg m;
  auto p = bl.cbegin();
  ceph::converted_variant::decode(m, p);
  if (m.index() != 1) {
    throw ceph::buffer::malformed_input("not an FSIO message");
  }
  return std::get<1>(std::move(m));
}

} // namespace rgw::fsio
