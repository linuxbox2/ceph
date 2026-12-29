// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO's records, ops and replies:  dump() and generate_test_instances(),
 * for ceph-dencoder (FSIO_RADOS_DESIGN.md §2.7);  and the lock delta's
 * application, the object class's and the gateway's alike */

#include <algorithm>
#include <limits>

#include "common/ceph_json.h"
#include "cls/rgw/cls_rgw_types.h"
#include "cls/rgw/cls_rgw_ops.h"

void cls_rgw_fsio_id::dump(ceph::Formatter *f) const
{
  encode_json("counter", counter, f);
  encode_json("nonce", nonce, f);
}

std::list<cls_rgw_fsio_id> cls_rgw_fsio_id::generate_test_instances()
{
  std::list<cls_rgw_fsio_id> o;
  cls_rgw_fsio_id i;
  i.counter = 1;
  i.nonce = 2;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_run::dump(ceph::Formatter *f) const
{
  encode_json("first", first, f);
  encode_json("last", last, f);
}

void cls_rgw_fsio_view_token::dump(ceph::Formatter *f) const
{
  encode_json("kind", static_cast<unsigned>(k), f);
  encode_json("tail_tag", tail_tag, f);
  encode_json("shadow", shadow.to_str(), f);
}

std::list<cls_rgw_fsio_view_token>
cls_rgw_fsio_view_token::generate_test_instances()
{
  std::list<cls_rgw_fsio_view_token> o;
  o.emplace_back();
  cls_rgw_fsio_view_token p;
  p.k = kind::published;
  p.tail_tag = "tail.1";
  o.push_back(p);
  cls_rgw_fsio_view_token s;
  s.k = kind::session;
  s.shadow = cls_rgw_fsio_id{10, 7};
  o.push_back(s);
  return o;
}

std::list<cls_rgw_fsio_run> cls_rgw_fsio_run::generate_test_instances()
{
  std::list<cls_rgw_fsio_run> o;
  cls_rgw_fsio_run i;
  i.first = 1;
  i.last = 2;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_shadow::dump(ceph::Formatter *f) const
{
  encode_json("extent", extent, f);
  encode_json("base", base, f);
  encode_json("parent", parent, f);
  encode_json("parent_lineage_tag", parent_lineage_tag, f);
  encode_json("constructor", constructor, f);
  encode_json("data_written", data_written, f);
  encode_json("unpriv_written", unpriv_written, f);
  encode_json("parent_size", parent_size, f);
  if (overwrite_identity) {
    f->open_object_section("overwrite_identity");
    encode_json("present", static_cast<int>(overwrite_identity->present), f);
    encode_json("uid", overwrite_identity->uid, f);
    encode_json("gid", overwrite_identity->gid, f);
    encode_json("mode", overwrite_identity->mode, f);
    f->close_section();
  }
  if (tracked_identity) {
    f->open_object_section("tracked_identity");
    encode_json("present", static_cast<int>(tracked_identity->present), f);
    encode_json("uid", tracked_identity->uid, f);
    encode_json("gid", tracked_identity->gid, f);
    encode_json("mode", tracked_identity->mode, f);
    f->close_section();
    encode_json("tracked_mtimes", tracked_mtimes, f);
  }
}

std::list<cls_rgw_fsio_shadow> cls_rgw_fsio_shadow::generate_test_instances()
{
  std::list<cls_rgw_fsio_shadow> o;
  cls_rgw_fsio_shadow i;
  i.extent.push_back(cls_rgw_fsio_run{5, 7});
  i.base = "v1";
  i.parent = cls_rgw_fsio_id{8, 7};
  i.parent_lineage_tag = "lt9";
  i.constructor = cls_rgw_fsio_handle{10, 1};
  i.data_written = true;
  i.unpriv_written = true;
  i.parent_size = 11;
  i.overwrite_identity = cls_rgw_fsio_identity{12, 13, 0644};
  i.tracked_identity = cls_rgw_fsio_identity{14, 15, 0600};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_handle::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
  encode_json("handle", handle, f);
}

std::list<cls_rgw_fsio_handle> cls_rgw_fsio_handle::generate_test_instances()
{
  std::list<cls_rgw_fsio_handle> o;
  cls_rgw_fsio_handle i;
  i.incarnation = 1;
  i.handle = 2;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_publishing::dump(ceph::Formatter *f) const
{
  encode_json("publisher", publisher, f);
  encode_json("instance", instance, f);
  encode_json("token", token, f);
  encode_json("olh_epoch", olh_epoch, f);
  encode_json("identity", identity, f);
  if (displaced) {
    encode_json("displaced", *displaced, f);
  }
}

std::list<cls_rgw_fsio_publishing> cls_rgw_fsio_publishing::generate_test_instances()
{
  std::list<cls_rgw_fsio_publishing> o;
  cls_rgw_fsio_publishing i;
  i.publisher = cls_rgw_fsio_handle{1, 1};
  i.instance = "v2";
  i.token = "v3";
  i.olh_epoch = 4;
  i.identity = "v5";
  i.displaced = "v6";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_chunk_set::dump(ceph::Formatter *f) const
{
  encode_json("id", id, f);
  encode_json("state", static_cast<int>(state), f);
  encode_json("manifest_at", static_cast<int>(manifest_at), f);
  encode_json("clone", clone, f);
  encode_json("instance", instance, f);
  encode_json("shadow", shadow, f);
  encode_json("publishing", publishing, f);
  encode_json("drained", drained, f);
  encode_json("shares_tail", shares_tail, f);
  encode_json("unlinked", unlinked, f);
  encode_json("uncompleted_publish", uncompleted_publish, f);
  encode_json("lineage_tag", lineage_tag, f);
  f->open_array_section("after");
  for (const auto& a : after) {
    encode_json("id", a, f);
  }
  f->close_section();
}

std::list<cls_rgw_fsio_chunk_set> cls_rgw_fsio_chunk_set::generate_test_instances()
{
  std::list<cls_rgw_fsio_chunk_set> o;
  cls_rgw_fsio_chunk_set i;
  i.id = cls_rgw_fsio_id{1, 7};
  i.clone = cls_rgw_fsio_id{4, 7};
  i.instance = "v5";
  i.shadow = cls_rgw_fsio_shadow::generate_test_instances().front();
  i.publishing = cls_rgw_fsio_publishing::generate_test_instances().front();
  i.drained = true;
  i.shares_tail = true;
  i.unlinked = true;
  i.after = {cls_rgw_fsio_id{2, 7}, cls_rgw_fsio_id{3, 7}};
  i.uncompleted_publish = "v8";
  i.lineage_tag = "lt10";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_fenced_finalize::dump(ceph::Formatter *f) const
{
  encode_json("from", from, f);
  encode_json("to", to, f);
  encode_json("timed_out", timed_out, f);
}

std::list<cls_rgw_fsio_fenced_finalize> cls_rgw_fsio_fenced_finalize::generate_test_instances()
{
  std::list<cls_rgw_fsio_fenced_finalize> o;
  cls_rgw_fsio_fenced_finalize i;
  i.from = cls_rgw_fsio_id{1, 7};
  i.to = cls_rgw_fsio_id{2, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_hdr::dump(ceph::Formatter *f) const
{
  encode_json("nonce", nonce, f);
  encode_json("next_counter", next_counter, f);
  encode_json("cur_shadow", cur_shadow, f);
  encode_json("cur_instance", cur_instance, f);
  encode_json("chunk_sets", chunk_sets, f);
  encode_json("fenced_finalizes", fenced_finalizes, f);
  encode_json("rename_hold", rename_hold, f);
  encode_json("created", created, f);
  encode_json("released", released, f);
  encode_json("identity_seq", identity_seq, f);
  encode_json("attr_changes", attr_changes, f);
}

std::list<cls_rgw_fsio_hdr> cls_rgw_fsio_hdr::generate_test_instances()
{
  std::list<cls_rgw_fsio_hdr> o;
  cls_rgw_fsio_hdr i;
  i.nonce = 1;
  i.next_counter = 2;
  i.cur_shadow = cls_rgw_fsio_id{3, 7};
  i.cur_instance = "v4";
  i.chunk_sets.push_back(cls_rgw_fsio_chunk_set::generate_test_instances().front());
  i.fenced_finalizes.push_back(cls_rgw_fsio_fenced_finalize::generate_test_instances().front());
  i.rename_hold = cls_rgw_fsio_handle{7, 1};
  i.created = true;
  i.released.insert(cls_rgw_fsio_handle{8, 1});
  i.attr_changes.insert(cls_rgw_fsio_handle{9, 3});
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_counts::dump(ceph::Formatter *f) const
{
  encode_json("readers", readers, f);
  encode_json("writers", writers, f);
  encode_json("writer_identity", writer_identity, f);
  encode_json("joined_seq", joined_seq, f);
}

std::list<cls_rgw_fsio_counts> cls_rgw_fsio_counts::generate_test_instances()
{
  std::list<cls_rgw_fsio_counts> o;
  cls_rgw_fsio_counts i;
  i.readers = 1;
  i.writers = 2;
  i.writer_identity = "v3";
  i.joined_seq = 4;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_handle_opens::dump(ceph::Formatter *f) const
{
  encode_json("last_seq", last_seq, f);
  encode_json("chunk_sets", chunk_sets, f);
  if (moved_from) {
    encode_json("moved_from", *moved_from, f);
  }
  if (kept_reader) {
    encode_json("kept_reader", *kept_reader, f);
  }
}

std::list<cls_rgw_fsio_handle_opens> cls_rgw_fsio_handle_opens::generate_test_instances()
{
  std::list<cls_rgw_fsio_handle_opens> o;
  cls_rgw_fsio_handle_opens i;
  i.last_seq = 1;
  i.chunk_sets[cls_rgw_fsio_id{2, 7}] = cls_rgw_fsio_counts::generate_test_instances().front();
  i.moved_from = cls_rgw_fsio_id{2, 6};
  i.kept_reader = cls_rgw_fsio_id{2, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_opens::dump(ceph::Formatter *f) const
{
  encode_json("handles", handles, f);
  encode_json("seqs", seqs, f);
  encode_json("lockf_seq", lockf_seq, f);
  encode_json("held_readers", held_readers, f);
  encode_json("held_writers", held_writers, f);
  encode_json("fenced", fenced, f);
  f->open_array_section("held_for_reclaim");
  for (const auto& [client, owner] : held_for_reclaim) {
    f->open_object_section("open");
    encode_json("client", client, f);
    encode_json("owner", owner, f);
    f->close_section();
  }
  f->close_section();
  encode_json("held_delegs", held_delegs, f);
  encode_json("kept_seqs", kept_seqs, f);
}

std::list<cls_rgw_fsio_opens> cls_rgw_fsio_opens::generate_test_instances()
{
  std::list<cls_rgw_fsio_opens> o;
  cls_rgw_fsio_opens i;
  i.handles[1] = cls_rgw_fsio_handle_opens::generate_test_instances().front();
  i.seqs[2] = 3;
  i.lockf_seq = 4;
  i.held_readers = 5;
  i.held_writers = 6;
  i.fenced = 7;
  i.held_for_reclaim.emplace("client", "open-owner");
  i.held_delegs.emplace("client");
  i.kept_seqs[1] = 8;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_gen::dump(ceph::Formatter *f) const
{
  encode_json("manifest", manifest, f);
  encode_json("gc_tag", gc_tag, f);
}

std::list<cls_rgw_fsio_gen> cls_rgw_fsio_gen::generate_test_instances()
{
  std::list<cls_rgw_fsio_gen> o;
  cls_rgw_fsio_gen i;
  i.manifest.append("C1");
  i.gc_tag = "v2";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_replaced::dump(ceph::Formatter *f) const
{
  encode_json("manifest", manifest, f);
  encode_json("gc_tag", gc_tag, f);
  encode_json("clone", clone, f);
}

std::list<cls_rgw_fsio_replaced> cls_rgw_fsio_replaced::generate_test_instances()
{
  std::list<cls_rgw_fsio_replaced> o;
  cls_rgw_fsio_replaced i;
  i.manifest.append("C1");
  i.gc_tag = "v2";
  i.clone = cls_rgw_fsio_id{3, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_ocnt::dump(ceph::Formatter *f) const
{
  encode_json("holders", holders, f);
  encode_json("deferred", deferred, f);
  encode_json("removed", removed, f);
}

std::list<cls_rgw_fsio_ocnt> cls_rgw_fsio_ocnt::generate_test_instances()
{
  std::list<cls_rgw_fsio_ocnt> o;
  cls_rgw_fsio_ocnt i;
  i.holders.insert(cls_rgw_fsio_handle{1, 1});
  i.deferred.push_back(cls_rgw_fsio_replaced::generate_test_instances().front());
  i.removed = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_hint::dump(ceph::Formatter *f) const
{
  encode_json("kind", static_cast<int>(kind), f);
  encode_json("target", static_cast<int>(target), f);
  /* their fields, not rgw_bucket::dump() and rgw_obj_key::dump(), which
   * are RGW's and not in the class's library */
  f->open_object_section("bucket");
  encode_json("tenant", bucket.tenant, f);
  encode_json("name", bucket.name, f);
  encode_json("marker", bucket.marker, f);
  encode_json("bucket_id", bucket.bucket_id, f);
  f->close_section();
  f->open_object_section("key");
  encode_json("name", key.name, f);
  encode_json("instance", key.instance, f);
  encode_json("ns", key.ns, f);
  f->close_section();
  encode_json("incarnation", incarnation, f);
  encode_json("handle", handle, f);
  encode_json("r", r, f);
  if (kind == cls_rgw_fsio_hint_kind::CLIENT_OPEN) {
    encode_json("client", client, f);
    encode_json("owner", owner, f);
  }
}

std::list<cls_rgw_fsio_hint> cls_rgw_fsio_hint::generate_test_instances()
{
  std::list<cls_rgw_fsio_hint> o;
  cls_rgw_fsio_hint i;
  i.bucket = rgw_bucket(rgw_bucket_key("", "b3", "m3"));
  i.key = rgw_obj_key("k4");
  i.incarnation = 5;
  i.handle = 6;
  i.r = cls_rgw_fsio_id{7, 7};
  o.push_back(std::move(i));
  cls_rgw_fsio_hint c;
  c.kind = cls_rgw_fsio_hint_kind::CLIENT_OPEN;
  c.bucket = rgw_bucket(rgw_bucket_key("", "b8", "m8"));
  c.key = rgw_obj_key("k9");
  c.incarnation = 10;
  c.client = "127.0.0.1-(4:ab12)";
  c.owner = std::string("\x00\x01oo", 4);
  o.push_back(std::move(c));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_expired::dump(ceph::Formatter *f) const
{
  encode_json("last", last, f);
  encode_json("declared", declared, f);
}

std::list<cls_rgw_fsio_expired> cls_rgw_fsio_expired::generate_test_instances()
{
  std::list<cls_rgw_fsio_expired> o;
  cls_rgw_fsio_expired i{3};
  i.add(4, 12);
  i.declared.insert(3);
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_intent::dump(ceph::Formatter *f) const
{
  encode_json("instance", instance, f);
  encode_json("token", token, f);
  encode_json("now_epoch", now_epoch, f);
}

std::list<cls_rgw_fsio_intent> cls_rgw_fsio_intent::generate_test_instances()
{
  std::list<cls_rgw_fsio_intent> o;
  cls_rgw_fsio_intent i;
  i.instance = "v1";
  i.token = "v2";
  i.now_epoch = 3;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_join_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
  encode_json("writer", writer, f);
  encode_json("nonce", nonce, f);
  encode_json("counter_seed", counter_seed, f);
  encode_json("expired", expired, f);
  encode_json("instance", instance, f);
  encode_json("marker", marker, f);
  encode_json("identity", identity, f);
  encode_json("create", static_cast<uint32_t>(create), f);
  encode_json("absent", absent, f);
  encode_json("move", move, f);
}

std::list<cls_rgw_fsio_join_op> cls_rgw_fsio_join_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_join_op> o;
  cls_rgw_fsio_join_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  i.writer = true;
  i.nonce = 4;
  i.counter_seed = 5;
  i.expired.add(6, 12);
  i.instance = "v7";
  i.marker = "v8";
  i.identity = "v9";
  i.create = 2;
  i.absent = true;
  i.lineage_tag = "v10";
  i.reclaim_client = "v11";
  i.move = cls_rgw_fsio_open_move::generate_test_instances().front();
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_construct_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
  encode_json("cs", cs, f);
  encode_json("expired", expired, f);
  encode_json("marker", marker, f);
  encode_json("privileged", privileged, f);
  encode_json("offset", offset, f);
  encode_json("parent_size", parent_size, f);
  encode_json("identity_seq", identity_seq, f);
}

std::list<cls_rgw_fsio_construct_op> cls_rgw_fsio_construct_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_construct_op> o;
  cls_rgw_fsio_construct_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  i.cs = cls_rgw_fsio_id{3, 7};
  i.expired.add(4, 12);
  i.marker = "v5";
  i.privileged = false;
  i.offset = 6;
  i.parent_size = 8;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_construct_ret::dump(ceph::Formatter *f) const
{
  encode_json("bound", bound, f);
  encode_json("construct", construct, f);
  encode_json("already_applied", already_applied, f);
  encode_json("clone_from", clone_from, f);
  encode_json("drained", drained, f);
  encode_json("setid", setid, f);
  encode_json("state", static_cast<int>(state), f);
  encode_json("others", others, f);
  encode_json("last_run", last_run, f);
  encode_json("parent_size", parent_size, f);
  encode_json("overwriting", overwriting, f);
}

std::list<cls_rgw_fsio_construct_ret> cls_rgw_fsio_construct_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_construct_ret> o;
  cls_rgw_fsio_construct_ret i;
  i.bound = cls_rgw_fsio_id{1, 7};
  i.construct = true;
  i.already_applied = true;
  i.clone_from = cls_rgw_fsio_id{2, 7};
  i.drained = cls_rgw_fsio_id{3, 7};
  i.state = 2;
  i.others = true;
  i.last_run = cls_rgw_fsio_run{7, 9};
  i.parent_size = 8;
  i.setid = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_setattrs_op::dump(ceph::Formatter *f) const
{
  encode_json("expected_id_tag", expected_id_tag, f);
  encode_json("id_tag", id_tag, f);
  if (change.mode) {
    encode_json("mode", *change.mode, f);
  }
  if (change.uid) {
    encode_json("uid", *change.uid, f);
  }
  if (change.gid) {
    encode_json("gid", *change.gid, f);
  }
  encode_json("creation", creation, f);
  encode_json("mtime", mtime, f);
  encode_json("now", now, f);
  encode_json("target", static_cast<uint32_t>(target), f);
  if (caller) {
    encode_json("caller", *caller, f);
  }
  encode_json("gateway", gateway, f);
}

std::list<cls_rgw_fsio_setattrs_op> cls_rgw_fsio_setattrs_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_setattrs_op> o;
  cls_rgw_fsio_setattrs_op i;
  i.expected_id_tag = "t0";
  i.id_tag = "t1";
  i.change.mode = 0600;
  i.change.uid = 1000;
  i.creation = true;
  i.mtime = ceph::real_time(std::chrono::seconds(6));
  i.now = ceph::real_time(std::chrono::seconds(7));
  o.push_back(i);
  i.target = cls_rgw_fsio_setattrs_target::INSTANCE_HEAD;
  i.caller = cls_rgw_fsio_handle{3, 4};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_setattrs_ret::dump(ceph::Formatter *f) const
{
  encode_json("mtime", mtime, f);
}

std::list<cls_rgw_fsio_setattrs_ret> cls_rgw_fsio_setattrs_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_setattrs_ret> o;
  cls_rgw_fsio_setattrs_ret i;
  i.mtime = ceph::real_time(std::chrono::seconds(6));
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_s3_setattrs_op::dump(ceph::Formatter *f) const
{
  encode_json("expected", expected, f);
  encode_json("set", set, f);
  encode_json("remove", remove, f);
  encode_json("prefix_replace", prefix_replace, f);
  encode_json("id_tag", id_tag, f);
  encode_json("log_op", log_op, f);
  encode_json("mtime", mtime, f);
  if (expected_mtime) {
    encode_json("expected_mtime", *expected_mtime, f);
  }
}

std::list<cls_rgw_fsio_s3_setattrs_op> cls_rgw_fsio_s3_setattrs_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_s3_setattrs_op> o;
  cls_rgw_fsio_s3_setattrs_op i;
  i.expected["user.rgw.acl"].append("acl");
  i.set["user.rgw.x-amz-tagging"].append("tags");
  i.remove.insert("user.rgw.x-amz-meta-old");
  i.prefix_replace = true;
  i.id_tag = "t1";
  i.log_op = false;
  i.mtime = ceph::real_time(std::chrono::seconds(6));
  i.expected_mtime = ceph::real_time(std::chrono::seconds(5));
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_s3_setattrs_ret::dump(ceph::Formatter *f) const
{
  encode_json("mtime", mtime, f);
  encode_json("tracking_only", tracking_only, f);
}

std::list<cls_rgw_fsio_s3_setattrs_ret> cls_rgw_fsio_s3_setattrs_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_s3_setattrs_ret> o;
  cls_rgw_fsio_s3_setattrs_ret i;
  i.mtime = ceph::real_time(std::chrono::seconds(6));
  i.tracking_only = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_ready_ret::dump(ceph::Formatter *f) const
{
  encode_json("drained", drained, f);
}

std::list<cls_rgw_fsio_ready_ret> cls_rgw_fsio_ready_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_ready_ret> o;
  cls_rgw_fsio_ready_ret i;
  i.drained = cls_rgw_fsio_id{1, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_overwrite_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("cs", cs, f);
  encode_json("offset", offset, f);
}

std::list<cls_rgw_fsio_overwrite_op> cls_rgw_fsio_overwrite_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_overwrite_op> o;
  cls_rgw_fsio_overwrite_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.cs = cls_rgw_fsio_id{2, 7};
  i.offset = 3;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_overwrite_ret::dump(ceph::Formatter *f) const
{
  encode_json("overwriting", overwriting, f);
  encode_json("parent_size", parent_size, f);
}

std::list<cls_rgw_fsio_overwrite_ret> cls_rgw_fsio_overwrite_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_overwrite_ret> o;
  cls_rgw_fsio_overwrite_ret i;
  i.overwriting = true;
  i.parent_size = 1;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_identity_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("cs", cs, f);
  encode_json("identity", identity, f);
}

std::list<cls_rgw_fsio_identity_op> cls_rgw_fsio_identity_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_identity_op> o;
  cls_rgw_fsio_identity_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.cs = cls_rgw_fsio_id{2, 7};
  i.identity = "v3";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_join_ret::dump(ceph::Formatter *f) const
{
  encode_json("bound", bound, f);
  encode_json("construct", construct, f);
  encode_json("already_applied", already_applied, f);
  encode_json("state", static_cast<int>(state), f);
  encode_json("others", others, f);
  encode_json("last_run", last_run, f);
  encode_json("lockf", lockf, f);
}

std::list<cls_rgw_fsio_join_ret> cls_rgw_fsio_join_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_join_ret> o;
  cls_rgw_fsio_join_ret i;
  i.bound = cls_rgw_fsio_id{1, 7};
  i.construct = true;
  i.already_applied = true;
  i.state = 2;
  i.others = true;
  i.last_run = cls_rgw_fsio_run{7, 9};
  i.lockf = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_runs_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("cs", cs, f);
  encode_json("runs", runs, f);
}

std::list<cls_rgw_fsio_runs_op> cls_rgw_fsio_runs_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_runs_op> o;
  cls_rgw_fsio_runs_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.cs = cls_rgw_fsio_id{2, 7};
  i.runs.push_back(cls_rgw_fsio_run{3, 5});
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_leave_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
  encode_json("cs", cs, f);
  encode_json("writer", writer, f);
  encode_json("expired", expired, f);
  encode_json("intent", intent, f);
  encode_json("handoff", handoff, f);
  encode_json("discard", discard, f);
  encode_json("kept", kept, f);
}

std::list<cls_rgw_fsio_leave_op> cls_rgw_fsio_leave_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_leave_op> o;
  cls_rgw_fsio_leave_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  i.cs = cls_rgw_fsio_id{3, 7};
  i.writer = true;
  i.expired.add(5, 12);
  i.intent = cls_rgw_fsio_intent::generate_test_instances().front();
  i.handoff = true;
  i.discard = true;
  i.kept = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_leave_ret::dump(ceph::Formatter *f) const
{
  encode_json("already_applied", already_applied, f);
  encode_json("publishing", publishing, f);
  encode_json("abandoned", abandoned, f);
  encode_json("olh_epoch", olh_epoch, f);
  encode_json("instance", instance, f);
  encode_json("drained", drained, f);
  encode_json("left", left, f);
  encode_json("kept", kept, f);
  encode_json("held", held, f);
}

std::list<cls_rgw_fsio_leave_ret> cls_rgw_fsio_leave_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_leave_ret> o;
  cls_rgw_fsio_leave_ret i;
  i.already_applied = true;
  i.publishing = true;
  i.abandoned = true;
  i.olh_epoch = 4;
  i.instance = "v5";
  i.drained = cls_rgw_fsio_id{6, 7};
  i.left = cls_rgw_fsio_id{8, 7};
  i.kept = true;
  i.held = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_truncate_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
  encode_json("cs", cs, f);
  encode_json("size", size, f);
}

std::list<cls_rgw_fsio_truncate_op> cls_rgw_fsio_truncate_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_truncate_op> o;
  cls_rgw_fsio_truncate_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  i.cs = cls_rgw_fsio_id{3, 7};
  i.size = 4;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_truncate_ret::dump(ceph::Formatter *f) const
{
  encode_json("already_applied", already_applied, f);
  encode_json("view", view, f);
}

std::list<cls_rgw_fsio_truncate_ret> cls_rgw_fsio_truncate_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_truncate_ret> o;
  cls_rgw_fsio_truncate_ret i;
  i.already_applied = true;
  i.view = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_rebind_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
  encode_json("from", from, f);
  encode_json("to", to, f);
  encode_json("readers", readers, f);
}

std::list<cls_rgw_fsio_rebind_op> cls_rgw_fsio_rebind_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_rebind_op> o;
  cls_rgw_fsio_rebind_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  i.from = cls_rgw_fsio_id{3, 7};
  i.to = cls_rgw_fsio_id{4, 7};
  i.readers = 5;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_forget_ret::dump(ceph::Formatter *f) const
{
  encode_json("drained", drained, f);
}

std::list<cls_rgw_fsio_forget_ret> cls_rgw_fsio_forget_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_forget_ret> o;
  cls_rgw_fsio_forget_ret i;
  i.drained = cls_rgw_fsio_id{9, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_ocnt_add_ret::dump(ceph::Formatter *f) const
{
  encode_json("gone", gone, f);
  encode_json("held", held, f);
}

std::list<cls_rgw_fsio_ocnt_add_ret> cls_rgw_fsio_ocnt_add_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_ocnt_add_ret> o;
  cls_rgw_fsio_ocnt_add_ret i;
  i.gone = true;
  i.held = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_flags_ret::dump(ceph::Formatter *f) const
{
  encode_json("already_applied", already_applied, f);
  encode_json("drained", drained, f);
  encode_json("removed", removed, f);
}

std::list<cls_rgw_fsio_flags_ret> cls_rgw_fsio_flags_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_flags_ret> o;
  cls_rgw_fsio_flags_ret i;
  i.already_applied = true;
  i.drained = true;
  i.removed = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_rebind_ret::dump(ceph::Formatter *f) const
{
  encode_json("already_applied", already_applied, f);
  encode_json("drained", drained, f);
}

std::list<cls_rgw_fsio_rebind_ret> cls_rgw_fsio_rebind_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_rebind_ret> o;
  cls_rgw_fsio_rebind_ret i;
  i.already_applied = true;
  i.drained = cls_rgw_fsio_id{2, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_rejoin_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
  encode_json("cs", cs, f);
  encode_json("rcs", rcs, f);
  encode_json("readers", readers, f);
  encode_json("expired", expired, f);
  encode_json("instance", instance, f);
}

std::list<cls_rgw_fsio_rejoin_op> cls_rgw_fsio_rejoin_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_rejoin_op> o;
  cls_rgw_fsio_rejoin_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  i.cs = cls_rgw_fsio_id{3, 7};
  i.rcs = cls_rgw_fsio_id{4, 7};
  i.readers = 1;
  i.expired = {5};
  i.instance = "I2";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_rejoin_ret::dump(ceph::Formatter *f) const
{
  encode_json("bound", bound, f);
  encode_json("already_applied", already_applied, f);
  encode_json("state", static_cast<int>(state), f);
  encode_json("others", others, f);
  encode_json("last_run", last_run, f);
  encode_json("drained", drained, f);
}

std::list<cls_rgw_fsio_rejoin_ret> cls_rgw_fsio_rejoin_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_rejoin_ret> o;
  cls_rgw_fsio_rejoin_ret i;
  i.bound = cls_rgw_fsio_id{1, 7};
  i.already_applied = true;
  i.state = 2;
  i.others = true;
  i.last_run = cls_rgw_fsio_run{7, 9};
  i.drained = cls_rgw_fsio_id{2, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_cs_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("cs", cs, f);
}

std::list<cls_rgw_fsio_cs_op> cls_rgw_fsio_cs_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_cs_op> o;
  cls_rgw_fsio_cs_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.cs = cls_rgw_fsio_id{2, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_retarget_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("cs", cs, f);
  encode_json("displaced", displaced, f);
}

std::list<cls_rgw_fsio_retarget_op> cls_rgw_fsio_retarget_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_retarget_op> o;
  cls_rgw_fsio_retarget_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.cs = cls_rgw_fsio_id{2, 7};
  i.displaced = "i3";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_finalize_op::dump(ceph::Formatter *f) const
{
  encode_json("finalizer", finalizer, f);
  encode_json("from", from, f);
  encode_json("expired", expired, f);
  encode_json("intent", intent, f);
  encode_json("aborted", aborted, f);
}

std::list<cls_rgw_fsio_finalize_op> cls_rgw_fsio_finalize_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_finalize_op> o;
  cls_rgw_fsio_finalize_op i;
  i.finalizer = cls_rgw_fsio_handle{1, 1};
  i.from = cls_rgw_fsio_id{2, 7};
  i.expired.add(3, 12);
  i.intent = cls_rgw_fsio_intent::generate_test_instances().front();
  i.aborted = "v5";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_finalize_ret::dump(ceph::Formatter *f) const
{
  encode_json("to", to, f);
  encode_json("carried", carried, f);
}

std::list<cls_rgw_fsio_finalize_ret> cls_rgw_fsio_finalize_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_finalize_ret> o;
  cls_rgw_fsio_finalize_ret i;
  i.to = cls_rgw_fsio_id{1, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_expire_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("expired", expired, f);
  encode_json("clear", clear, f);
  encode_json("uncompleted", uncompleted, f);
  encode_json("intent", intent, f);
  encode_json("end", end, f);
}

std::list<cls_rgw_fsio_expire_op> cls_rgw_fsio_expire_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_expire_op> o;
  cls_rgw_fsio_expire_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.expired.add(2, 12);
  i.clear = cls_rgw_fsio_id{3, 7};
  i.uncompleted = cls_rgw_fsio_id{4, 7};
  i.intent = cls_rgw_fsio_intent::generate_test_instances().front();
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_expire_ret::dump(ceph::Formatter *f) const
{
  encode_json("drained", drained, f);
  encode_json("finalize", finalize, f);
}

std::list<cls_rgw_fsio_expire_ret> cls_rgw_fsio_expire_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_expire_ret> o;
  cls_rgw_fsio_expire_ret i;
  i.drained = true;
  i.finalize = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_window::dump(ceph::Formatter *f) const
{
  encode_json("state", static_cast<unsigned>(state), f);
  encode_json("runner", runner, f);
  encode_json("max_gen", max_gen, f);
}

std::list<cls_rgw_fsio_window> cls_rgw_fsio_window::generate_test_instances()
{
  std::list<cls_rgw_fsio_window> o;
  o.push_back({cls_rgw_fsio_window_state::ENDED, 4125, 2});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_declared_by::dump(ceph::Formatter *f) const
{
  encode_json("writer", writer, f);
  encode_json("max_gen", max_gen, f);
}

std::list<cls_rgw_fsio_declared_by> cls_rgw_fsio_declared_by::generate_test_instances()
{
  std::list<cls_rgw_fsio_declared_by> o;
  o.push_back({4125, EVERY});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_incarnation::dump(ceph::Formatter *f) const
{
  encode_json("started", started, f);
  encode_json("node", node, f);
  encode_json("rearms", rearms, f);
  encode_json("declared_by", declared_by, f);
  encode_json("window", window, f);
  encode_json("window_ver", window_ver, f);
  encode_json("client", client, f);
  encode_json("successor", successor, f);
}

std::list<cls_rgw_fsio_incarnation> cls_rgw_fsio_incarnation::generate_test_instances()
{
  std::list<cls_rgw_fsio_incarnation> o;
  cls_rgw_fsio_incarnation i;
  i.started = ceph::real_time(std::chrono::seconds(7));
  i.node = "node1";
  i.rearms = 2;
  i.declared_by = {4125, 1};
  i.window = {cls_rgw_fsio_window_state::ENDED, 4125, 1};
  i.window_ver = 3;
  i.client = 4242;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_inc_add_op::dump(ceph::Formatter *f) const
{
  encode_json("rec", rec, f);
  encode_json("seed", seed, f);
}

std::list<cls_rgw_fsio_inc_add_op> cls_rgw_fsio_inc_add_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_inc_add_op> o;
  cls_rgw_fsio_inc_add_op i;
  i.rec.node = "node1";
  i.rec.client = 4242;
  i.seed = 0x9e3779b97f4a7c15ULL;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_inc_add_ret::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
}

std::list<cls_rgw_fsio_inc_add_ret> cls_rgw_fsio_inc_add_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_inc_add_ret> o;
  o.push_back({0x9e3779b97f4a7c15ULL});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_inc_op::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
  encode_json("generation", generation, f);
  encode_json("actor", actor, f);
  encode_json("rearms", rearms, f);
  encode_json("window_ver", window_ver, f);
  encode_json("max_gen", max_gen, f);
}

std::list<cls_rgw_fsio_inc_op> cls_rgw_fsio_inc_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_inc_op> o;
  o.push_back({4125, 1, 4130, 2, 3, 1});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_inc_ret::dump(ceph::Formatter *f) const
{
  encode_json("rearms", rearms, f);
  encode_json("window_ver", window_ver, f);
  encode_json("declared_by", declared_by, f);
  encode_json("key_removed", key_removed, f);
}

std::list<cls_rgw_fsio_inc_ret> cls_rgw_fsio_inc_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_inc_ret> o;
  o.push_back({2, 3, cls_rgw_fsio_declared_by{4125, 1}, true});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_open_move::dump(ceph::Formatter *f) const
{
  encode_json("client", client, f);
  encode_json("open_id", open_id, f);
  encode_json("open_owner", open_owner, f);
  encode_json("first_row", first_row, f);
  encode_json("rows", rows, f);
}

std::list<cls_rgw_fsio_open_move> cls_rgw_fsio_open_move::generate_test_instances()
{
  std::list<cls_rgw_fsio_open_move> o;
  cls_rgw_fsio_open_move i;
  i.client = rgw::fsio::lock_client::generate_test_instances().front();
  i.open_id = 2;
  i.open_owner = "open-owner";
  i.first_row = 3;
  i.rows = 4;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_finalize_done_op::dump(ceph::Formatter *f) const
{
  encode_json("finalizer", finalizer, f);
  encode_json("to", to, f);
  encode_json("timed_out", timed_out, f);
}

std::list<cls_rgw_fsio_finalize_done_op> cls_rgw_fsio_finalize_done_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_finalize_done_op> o;
  cls_rgw_fsio_finalize_done_op i;
  i.finalizer = cls_rgw_fsio_handle{1, 1};
  i.to = cls_rgw_fsio_id{1, 2};
  i.timed_out = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_finalize_done_ret::dump(ceph::Formatter *f) const
{
  encode_json("publish", publish, f);
  encode_json("drained", drained, f);
}

std::list<cls_rgw_fsio_finalize_done_ret> cls_rgw_fsio_finalize_done_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_finalize_done_ret> o;
  cls_rgw_fsio_finalize_done_ret i;
  i.publish = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_keep_seq_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("seq", seq, f);
}

std::list<cls_rgw_fsio_keep_seq_op> cls_rgw_fsio_keep_seq_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_keep_seq_op> o;
  cls_rgw_fsio_keep_seq_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.seq = 2;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_hold_for_reclaim_op::dump(ceph::Formatter *f) const
{
  encode_json("caller", caller, f);
  encode_json("client", client, f);
  encode_json("owner", owner, f);
  encode_json("add", add, f);
}

std::list<cls_rgw_fsio_hold_for_reclaim_op> cls_rgw_fsio_hold_for_reclaim_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_hold_for_reclaim_op> o;
  cls_rgw_fsio_hold_for_reclaim_op i;
  i.caller = cls_rgw_fsio_handle{1, 1};
  i.client = "client";
  i.owner = "open-owner";
  i.add = false;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_drop_seqs_op::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
}

std::list<cls_rgw_fsio_drop_seqs_op> cls_rgw_fsio_drop_seqs_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_drop_seqs_op> o;
  cls_rgw_fsio_drop_seqs_op i;
  i.incarnation = 1;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_ocnt_op::dump(ceph::Formatter *f) const
{
  encode_json("holder", holder, f);
  encode_json("expired", expired, f);
  encode_json("sent", sent, f);
}

std::list<cls_rgw_fsio_ocnt_op> cls_rgw_fsio_ocnt_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_ocnt_op> o;
  cls_rgw_fsio_ocnt_op i;
  i.holder = cls_rgw_fsio_handle{1, 1};
  i.expired.add(2, 12);
  i.sent.push_back(cls_rgw_fsio_id{3, 7});
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_remove_version_op::dump(ceph::Formatter *f) const
{
  encode_json("r", r, f);
  encode_json("marker", marker, f);
}

std::list<cls_rgw_fsio_remove_version_op> cls_rgw_fsio_remove_version_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_remove_version_op> o;
  cls_rgw_fsio_remove_version_op i;
  i.r = cls_rgw_fsio_id{1, 7};
  i.marker = "v2";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_remove_version_ret::dump(ceph::Formatter *f) const
{
  encode_json("keep_tail", keep_tail, f);
}

std::list<cls_rgw_fsio_remove_version_ret> cls_rgw_fsio_remove_version_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_remove_version_ret> o;
  cls_rgw_fsio_remove_version_ret i;
  i.keep_tail = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_replace_op::dump(ceph::Formatter *f) const
{
  encode_json("mode", static_cast<int>(mode), f);
  encode_json("r", r, f);
  encode_json("expected_id_tag", expected_id_tag, f);
  encode_json("caller", caller, f);
  encode_json("shadow", shadow, f);
  encode_json("versioned", versioned, f);
  encode_json("complete", complete, f);
  encode_json("expired", expired, f);
  encode_json("keep_attr_prefixes", keep_attr_prefixes, f);
  encode_json("marker", marker, f);
  encode_json("keep_tail", keep_tail, f);
  encode_json("tags", tags, f);
  if (expected_tags) {
    encode_json("expected_tags", *expected_tags, f);
  }
  encode_json("owner", owner, f);
  encode_json("now", now, f);
  encode_json("last_write", last_write, f);
  if (renamer) {
    encode_json("renamer", *renamer, f);
  }
  encode_json("nfs", nfs, f);
}

std::list<cls_rgw_fsio_replace_op> cls_rgw_fsio_replace_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_replace_op> o;
  cls_rgw_fsio_replace_op i;
  i.mode = 1;
  i.r = cls_rgw_fsio_id{2, 7};
  i.expected_id_tag = "v3";
  i.caller = cls_rgw_fsio_handle{4, 1};
  i.shadow = cls_rgw_fsio_id{5, 7};
  i.versioned = true;
  i.complete = true;
  i.expired.add(8, 12);
  i.keep_attr_prefixes.push_back("v9");
  i.marker = "v10";
  i.keep_tail = true;
  i.tags.append("C12");
  i.expected_tags.emplace().append("v13");
  i.owner = "alice";
  i.last_write = ceph::real_time(std::chrono::seconds(9));
  i.renamer = cls_rgw_fsio_handle{4, 2};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_replace_ret::dump(ceph::Formatter *f) const
{
  encode_json("keep_tail", keep_tail, f);
  encode_json("born_drained", born_drained, f);
  encode_json("drained", drained, f);
  encode_json("prior_mtime", prior_mtime, f);
}

std::list<cls_rgw_fsio_replace_ret> cls_rgw_fsio_replace_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_replace_ret> o;
  cls_rgw_fsio_replace_ret i;
  i.keep_tail = true;
  i.born_drained = true;
  i.drained = cls_rgw_fsio_id{3, 7};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_hint_op::dump(ceph::Formatter *f) const
{
  encode_json("hint", hint, f);
  encode_json("oid", oid, f);
  encode_json("must_exist", must_exist, f);
}

std::list<cls_rgw_fsio_hint_op> cls_rgw_fsio_hint_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_hint_op> o;
  cls_rgw_fsio_hint_op i;
  i.hint = cls_rgw_fsio_hint::generate_test_instances().front();
  i.oid = "v2";
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_hint_list_op::dump(ceph::Formatter *f) const
{
  encode_json("marker", marker, f);
  encode_json("max", max, f);
  if (bucket) {                        // its fields, as the hint's
    f->open_object_section("bucket");
    encode_json("tenant", bucket->tenant, f);
    encode_json("name", bucket->name, f);
    encode_json("marker", bucket->marker, f);
    encode_json("bucket_id", bucket->bucket_id, f);
    f->close_section();
  }
  encode_json("incarnation", incarnation, f);
  encode_json("uncompleted", uncompleted, f);
}

std::list<cls_rgw_fsio_hint_list_op> cls_rgw_fsio_hint_list_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_hint_list_op> o;
  cls_rgw_fsio_hint_list_op i;
  i.marker = "v1";
  i.max = 2;
  i.bucket = rgw_bucket(rgw_bucket_key("", "b3", "m3"));
  i.incarnation = 4;
  i.uncompleted = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_hint_list_ret::dump(ceph::Formatter *f) const
{
  encode_json("hints", hints, f);
  encode_json("marker", marker, f);
  encode_json("truncated", truncated, f);
}

std::list<cls_rgw_fsio_hint_list_ret> cls_rgw_fsio_hint_list_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_hint_list_ret> o;
  cls_rgw_fsio_hint_list_ret i;
  i.hints.push_back(cls_rgw_fsio_hint::generate_test_instances().front());
  i.marker = "v2";
  i.truncated = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_stat_op::dump(ceph::Formatter *f) const
{
  if (session) {
    encode_json("session", *session, f);
  }
  encode_json("versioned", versioned, f);
  encode_json("xattrs", xattrs, f);
}

std::list<cls_rgw_fsio_stat_op> cls_rgw_fsio_stat_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_stat_op> o;
  cls_rgw_fsio_stat_op i;
  i.session = cls_rgw_fsio_id{2, 7};
  i.versioned = true;
  i.xattrs = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_stat_ret::dump(ceph::Formatter *f) const
{
  encode_json("view", static_cast<int>(view), f);
  encode_json("data_written", data_written, f);
  encode_json("live", live, f);
  encode_json("head_mtime", head_mtime, f);
  encode_json("id_tag", id_tag, f);
  encode_json("tail_tag", tail_tag, f);
  if (cs) {
    encode_json("cs", *cs, f);
  }
  encode_json("base", base, f);
  encode_json("deleg_incarnation", deleg_incarnation, f);
  encode_json("deleg_client", deleg_client, f);
  encode_json("deleg_held", deleg_held, f);
  f->open_array_section("xattrs");
  for (const auto& [k, v] : xattrs) {
    f->dump_string("name", k);
  }
  f->close_section();
}

std::list<cls_rgw_fsio_stat_ret> cls_rgw_fsio_stat_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_stat_ret> o;
  cls_rgw_fsio_stat_ret i;
  i.view = 2;
  i.data_written = true;
  i.live = true;
  i.head_mtime = ceph::real_clock::from_time_t(900);
  i.id_tag = "t1";
  i.tail_tag = "tt1";
  i.cs = cls_rgw_fsio_id{2, 7};
  i.base = "v1";
  i.xattrs["user.rgw.x-amz-meta-color"].append("blue");
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

/* FSIO_LOCKING_DESIGN.md §3:  the lock record and fsio_lockf */

void cls_rgw_fsio_lockf_version::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
  encode_json("seq", seq, f);
}

std::list<cls_rgw_fsio_lockf_version> cls_rgw_fsio_lockf_version::generate_test_instances()
{
  std::list<cls_rgw_fsio_lockf_version> o;
  o.push_back(cls_rgw_fsio_lockf_version{1, 2});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_lockf::dump(ceph::Formatter *f) const
{
  encode_json("version", version, f);
  encode_json("waiting", waiting, f);
  encode_json("table", table, f);
}

std::list<cls_rgw_fsio_lockf> cls_rgw_fsio_lockf::generate_test_instances()
{
  std::list<cls_rgw_fsio_lockf> o;
  cls_rgw_fsio_lockf i;
  i.version = {1, 2};
  i.waiting = {3};
  i.table = rgw::fsio::lock_table::generate_test_instances().front();
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

int cls_rgw_fsio_lockf_delta::apply_to(rgw::fsio::lock_table& t) const
{
  const auto& d = *this;
  /* §3, §5:  clients and owners, in the order of their rows:  one write
   * may grant to several new clients, each client's row followed by its
   * owner's */
  auto owner = d.add_owners.begin();
  auto add_owners_to = [&](const rgw::fsio::lock_row& end) {
    for (; owner != d.add_owners.end() && owner->first < end; ++owner) {
      const auto& [row, key] = *owner;
      if (auto i = t.owners().find(row); i != t.owners().end()) {
	if (i->second.key != key) {
	  return -EEXIST;
	}
	continue;
      }
      /* below its incarnation's next row, no such client, or the owner
       * at another row */
      if (int r = t.add_owner(row, key); r < 0) {
	return r;
      }
    }
    return 0;
  };
  for (const auto& [row, c] : d.add_clients) {
    if (int r = add_owners_to(row); r < 0) {
      return r;
    }
    if (auto i = t.clients.find(row); i != t.clients.end()) {
      if (i->second != c) {
	return -EEXIST;
      }
      continue;
    }
    /* a row id is never reused;  a client's row is its incarnation's */
    if (int r = t.add_client(row, c); r < 0) {
      return r;
    }
  }
  if (int r = add_owners_to({std::numeric_limits<uint64_t>::max(),
			      std::numeric_limits<uint64_t>::max()}); r < 0) {
    return r;
  }
  /* then the lock ops in order, then removals;  an owner left holding
   * nothing is dropped */
  for (const auto& op : d.lock_ops) {
    /* an unlock of nothing is a no-op:  so is the resend of a write that
     * emptied the record, by a caller with no open to keep its number */
    if (int r = t.apply(op);
	r < 0 && !(r == -ENOENT && op.op != rgw::fsio::lock_op::LOCK)) {
      return r;
    }
  }
  for (auto row : d.remove_owners) {
    (void)t.remove_owner(row);		// gone already:  nothing to do
  }
  for (auto row : d.remove_clients) {
    t.remove_client(row);
  }
  for (const auto& e : d.remove_delegs) {
    std::erase(t.delegs, e);
  }
  for (const auto& e : d.add_delegs) {
    if (std::find(t.delegs.begin(), t.delegs.end(), e) == t.delegs.end()) {
      t.delegs.push_back(e);
    }
  }
  for (const auto& e : d.remove_denies) {
    std::erase(t.denies, e);
  }
  for (const auto& e : d.add_denies) {
    if (!t.clients.contains(e.row)) {
      return -EINVAL;			// a deny is its client's
    }
    auto i = std::find_if(t.denies.begin(), t.denies.end(), [&](const auto& n) {
      return n.row == e.row && n.open_id == e.open_id;
    });
    if (i == t.denies.end()) {
      t.denies.push_back(e);
    } else if (*i != e) {
      return -EEXIST;
    }
  }
  /* §3:  a client's row serves its owners and its delegation alike:  it
   * goes with the last of them */
  t.drop_unused();
  return 0;
}

bool cls_rgw_fsio_lockf_delta::shrinks() const
{
  return !remove_owners.empty() || !remove_clients.empty() ||
    std::any_of(lock_ops.begin(), lock_ops.end(), [](const auto& op) {
      return op.op != rgw::fsio::lock_op::LOCK ||
	op.type == rgw::fsio::lock_type::READ;
    });
}

void cls_rgw_fsio_lockf_delta::dump(ceph::Formatter *f) const
{
  f->open_array_section("add_clients");
  for (const auto& [row, c] : add_clients) {
    f->open_object_section("client");
    encode_json("row", row, f);
    encode_json("client", c, f);
    f->close_section();
  }
  f->close_section();
  encode_json("remove_clients", remove_clients, f);
  encode_json("add_delegs", add_delegs, f);
  encode_json("remove_delegs", remove_delegs, f);
  encode_json("add_denies", add_denies, f);
  encode_json("remove_denies", remove_denies, f);
  encode_json("rebind", rebind, f);
  f->open_array_section("add_owners");
  for (const auto& [row, o] : add_owners) {
    f->open_object_section("owner");
    encode_json("row", row, f);
    encode_json("owner", o, f);
    f->close_section();
  }
  f->close_section();
  encode_json("lock_ops", lock_ops, f);
  encode_json("remove_owners", remove_owners, f);
}

std::list<cls_rgw_fsio_lockf_delta> cls_rgw_fsio_lockf_delta::generate_test_instances()
{
  std::list<cls_rgw_fsio_lockf_delta> o;
  cls_rgw_fsio_lockf_delta i;
  i.add_clients[{1, 1}] =
    rgw::fsio::lock_client::generate_test_instances().front();
  i.remove_clients.push_back({1, 2});
  i.add_delegs.push_back({{1, 1}, rgw::fsio::lock_deleg::READ});
  i.remove_delegs.push_back({{1, 2}, rgw::fsio::lock_deleg::WRITE});
  i.add_denies.push_back({{1, 1}, 3, rgw::fsio::lock_deny::READ});
  i.remove_denies.push_back({{1, 1}, 4, rgw::fsio::lock_deny::WRITE});
  i.add_owners[{1, 3}] = rgw::fsio::lock_owner::generate_test_instances().front();
  i.lock_ops = {rgw::fsio::lock_op::generate_test_instances().front()};
  i.remove_owners.push_back({1, 4});
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_lockf_op::dump(ceph::Formatter *f) const
{
  encode_json("incarnation", incarnation, f);
  encode_json("delta", delta, f);
  encode_json("waiting", static_cast<int>(waiting), f);
  encode_json("queue", queue, f);
  encode_json("marker", marker, f);
  encode_json("seq", seq, f);
  encode_json("expired", expired, f);
  encode_json("earlier", earlier, f);
  encode_json("reclaims_from", reclaims_from, f);
  encode_json("handles", handles, f);
  encode_json("held_from", held_from, f);
}

std::list<cls_rgw_fsio_lockf_op> cls_rgw_fsio_lockf_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_lockf_op> o;
  cls_rgw_fsio_lockf_op i;
  i.incarnation = 1;
  i.waiting = 1;
  i.queue.push_back(cls_rgw_fsio_lockf_queue::generate_test_instances().front());
  i.delta = cls_rgw_fsio_lockf_delta::generate_test_instances().front();
  i.marker = "zone.4125.1";
  i.seq = 5;
  i.expired = {7};
  i.earlier.push_back(cls_rgw_fsio_lockf_delta::generate_test_instances().front());
  i.handles = {3, 4};
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_lockf_ret::dump(ceph::Formatter *f) const
{
  encode_json("present", present, f);
  encode_json("version", version, f);
  encode_json("already_applied", already_applied, f);
  encode_json("refused", refused, f);
  encode_json("conflict", conflict, f);
  encode_json("waiting", waiting, f);
  encode_json("waiting_overflow", waiting_overflow, f);
  f->open_array_section("opens");
  for (const auto& [inc, bits] : opens) {
    f->open_object_section("open");
    encode_json("incarnation", inc, f);
    encode_json("how", static_cast<int>(bits), f);
    f->close_section();
  }
  f->close_section();
  encode_json("opens_overflow", opens_overflow, f);
  encode_json("held", held, f);
  encode_json("finalizing", finalizing, f);
}

void cls_rgw_fsio_lockf_queue::dump(ceph::Formatter *f) const
{
  encode_json("key", key, f);
  encode_json("type", static_cast<int>(type), f);
  encode_json("range", range, f);
}

std::list<cls_rgw_fsio_lockf_queue> cls_rgw_fsio_lockf_queue::generate_test_instances()
{
  std::list<cls_rgw_fsio_lockf_queue> o;
  o.push_back(cls_rgw_fsio_lockf_queue{
    rgw::fsio::lock_owner::generate_test_instances().front(),
    rgw::fsio::lock_type::WRITE, {0, 10, false}});
  o.emplace_back();
  return o;
}

std::list<cls_rgw_fsio_lockf_ret> cls_rgw_fsio_lockf_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_lockf_ret> o;
  cls_rgw_fsio_lockf_ret i;
  i.present = true;
  i.version = {1, 2};
  i.already_applied = true;
  i.refused = true;
  i.conflict = rgw::fsio::lock_conflict::generate_test_instances().front();
  i.waiting = {3};
  i.opens = {{4, cls_rgw_fsio_lockf_ret::OPEN_WRITER}};
  i.finalizing = true;
  i.held = true;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

/* design §2.2:  fsio_olh_clear */
void cls_rgw_fsio_rename_check_op::dump(ceph::Formatter *f) const
{
  encode_json("renamer", renamer, f);
  encode_json("gateway", gateway, f);
}

std::list<cls_rgw_fsio_rename_check_op>
cls_rgw_fsio_rename_check_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_rename_check_op> o;
  cls_rgw_fsio_rename_check_op i;
  i.renamer = cls_rgw_fsio_handle{4, 2};
  o.push_back(i);
  i.renamer = {};
  i.gateway = 4;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_olh_clear_op::dump(ceph::Formatter *f) const
{
  f->dump_string("olh_tag", olh_tag);
  if (olh_ver) {
    f->dump_unsigned("olh_ver", *olh_ver);
  }
}

std::list<cls_rgw_fsio_olh_clear_op> cls_rgw_fsio_olh_clear_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_olh_clear_op> o;
  o.push_back(cls_rgw_fsio_olh_clear_op{"tag", 3});
  o.push_back(cls_rgw_fsio_olh_clear_op{"tag", std::nullopt});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_olh_clear_ret::dump(ceph::Formatter *f) const
{
  f->dump_bool("stripped", stripped);
}

std::list<cls_rgw_fsio_olh_clear_ret> cls_rgw_fsio_olh_clear_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_olh_clear_ret> o;
  o.push_back(cls_rgw_fsio_olh_clear_ret{true});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_trunc_intent::dump(ceph::Formatter *f) const
{
  encode_json("size", size, f);
  encode_json("n", n, f);
}

std::list<cls_rgw_fsio_trunc_intent> cls_rgw_fsio_trunc_intent::generate_test_instances()
{
  std::list<cls_rgw_fsio_trunc_intent> o;
  o.push_back(cls_rgw_fsio_trunc_intent{4096, 2});
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_record::dump(ceph::Formatter *f) const
{
  encode_json("size", size, f);
  encode_json("mtime", mtime, f);
  encode_json("tc", tc, f);
  if (intent) {
    encode_json("intent", *intent, f);
  }
  if (recorder) {
    encode_json("recorder", *recorder, f);
  }
  encode_json("other_recorders", other_recorders, f);
}

std::list<cls_rgw_fsio_record> cls_rgw_fsio_record::generate_test_instances()
{
  std::list<cls_rgw_fsio_record> o;
  cls_rgw_fsio_record r;
  r.size = 8192;
  r.mtime = ceph::real_time(std::chrono::seconds(5));
  r.tc = 1;
  r.intent = cls_rgw_fsio_trunc_intent{0, 2};
  o.push_back(std::move(r));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_record_op::dump(ceph::Formatter *f) const
{
  encode_json("tc", tc, f);
  encode_json("size", size, f);
  encode_json("mtime", mtime, f);
  encode_json("steps", steps, f);
  encode_json("n", n, f);
  if (caller) {
    encode_json("caller", *caller, f);
  }
}

std::list<cls_rgw_fsio_record_op> cls_rgw_fsio_record_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_record_op> o;
  cls_rgw_fsio_record_op i;
  i.tc = 1;
  i.size = 4096;
  i.mtime = ceph::real_time(std::chrono::seconds(5));
  i.steps = 3;
  i.n = 2;
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_record_ret::dump(ceph::Formatter *f) const
{
  encode_json("result", static_cast<int>(result), f);
  encode_json("record", record, f);
}

std::list<cls_rgw_fsio_record_ret> cls_rgw_fsio_record_ret::generate_test_instances()
{
  std::list<cls_rgw_fsio_record_ret> o;
  cls_rgw_fsio_record_ret i;
  i.result = cls_rgw_fsio_record_ret::INTENT;
  i.record = cls_rgw_fsio_record::generate_test_instances().front();
  o.push_back(std::move(i));
  o.emplace_back();
  return o;
}

void cls_rgw_fsio_cut_op::dump(ceph::Formatter *f) const
{
  encode_json("n", n, f);
  encode_json("length", length, f);
}

std::list<cls_rgw_fsio_cut_op> cls_rgw_fsio_cut_op::generate_test_instances()
{
  std::list<cls_rgw_fsio_cut_op> o;
  o.push_back(cls_rgw_fsio_cut_op{2, 4096});
  o.emplace_back();
  return o;
}
