// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The head's attributes decoded for the attribute core and encoded back
 * (FSIO design §3.5, §4.6 Fields) */

#include <gtest/gtest.h>

#include "cls/rgw/cls_rgw_fsio_head_attrs.h"

using namespace cls_rgw_fsio;
namespace uf = rgw::unix_fields;

namespace {

ceph::buffer::list text(std::string_view s, bool nul = false)
{
  ceph::buffer::list bl;
  bl.append(s);
  if (nul) {
    bl.append('\0');
  }
  return bl;
}

ceph::real_time at(int64_t sec, uint32_t nsec = 0)
{
  return uf::utime{sec, nsec}.to_real_time();
}

ceph::buffer::list policy_bl(const std::string& owner,
			     const std::string& name,
			     const std::map<std::string, uint32_t>& grants)
{
  RGWAccessControlPolicy p;
  ACLOwner o;
  o.id = parse_owner(owner);
  o.display_name = name;
  p.set_owner(o);
  for (const auto& [g, perm] : grants) {
    ACLGrant ng;
    ng.set_canon(parse_owner(g), g == owner ? name : "", perm);
    p.get_acl().add_grant(ng);
  }
  ceph::buffer::list bl;
  p.encode(bl);
  return bl;
}

} // anonymous namespace

/* each key on its own:  a valid file-permissions alone is an identity
 * with only its mode;  a malformed key is absent */
TEST(FSIOHeadAttrs, IdentityPerKey)
{
  xattrs_t x;
  x[std::string(uf::FILE_PERMISSIONS)] = text("0600", true);
  x[std::string(uf::FILE_OWNER)] = text("-1");
  auto a = load_head_attrs(x).fields;
  EXPECT_EQ(cls_rgw_fsio_identity::MODE, a.identity.present);
  EXPECT_EQ(0600u, a.identity.mode);
  EXPECT_TRUE(a.user_meta.empty()) << "identity keys are not user metadata";
}

/* a chmod writes file-permissions alone once a key exists;  the first
 * identity write on an object without keys writes all three */
TEST(FSIOHeadAttrs, IdentityWritesWhatChanged)
{
  xattrs_t x;
  x[std::string(uf::FILE_OWNER)] = text("1000");
  x[std::string(uf::FILE_GROUP)] = text("100");
  x[std::string(uf::FILE_PERMISSIONS)] = text("0100644");
  const auto head = load_head_attrs(x);
  const auto& before = head.fields;
  auto after = before;
  after.identity.set_mode(0100600);
  auto w = store_head_attrs(head, after);
  ASSERT_EQ(1u, w.size());
  ASSERT_TRUE(w.count(std::string(uf::FILE_PERMISSIONS)));
  EXPECT_EQ("0100600", w[std::string(uf::FILE_PERMISSIONS)]->to_str());

  const auto none = load_head_attrs({});
  const auto& empty = none.fields;
  auto first = empty;
  first.identity = cls_rgw_fsio_identity{0, 0, 0100644};
  w = store_head_attrs(none, first);
  EXPECT_EQ(3u, w.size()) << "all three, canonically";
  EXPECT_EQ("0", w[std::string(uf::FILE_OWNER)]->to_str());
}

/* an object that predates the fields:  UNIX1's identity and times, and
 * a field write converts it whole, UNIX1 removed */
TEST(FSIOHeadAttrs, Unix1ReadAndConverted)
{
  uf::unix1 u;
  u.uid = 1000;
  u.gid = 100;
  u.mode = 0100644;
  u.mtime = uf::utime{1700000001, 0};
  u.ctime = uf::utime{1700000002, 0};
  u.atime = uf::utime{1700000003, 0};
  ceph::buffer::list ub;
  u.encode(ub);
  xattrs_t x;
  x[std::string(uf::ATTR_UNIX1)] = ub;
  x[std::string(uf::FILE_OWNER)] = text("7");	// beside UNIX1:  UNIX1 wins
  const auto head = load_head_attrs(x);
  const auto& before = head.fields;
  ASSERT_TRUE(head.unix1);
  EXPECT_EQ((cls_rgw_fsio_identity{1000, 100, 0100644}), before.identity);
  EXPECT_EQ(std::optional(at(1700000001)), before.mtime);
  auto after = before;
  after.identity.set_mode(0100600);
  const auto w = store_head_attrs(head, after);
  EXPECT_TRUE(w.count(std::string(uf::ATTR_UNIX1)) &&
	      !w.at(std::string(uf::ATTR_UNIX1))) << "UNIX1 removed";
  for (auto k : {uf::FILE_OWNER, uf::FILE_GROUP, uf::FILE_PERMISSIONS,
		 uf::ATTR_MTIME, uf::ATTR_CTIME, uf::ATTR_ATIME}) {
    EXPECT_TRUE(w.count(std::string(k)) && w.at(std::string(k)))
      << k << " not written by the conversion";
  }
  EXPECT_EQ("1000", w.at(std::string(uf::FILE_OWNER))->to_str())
    << "the conversion writes UNIX1's, over the key beside it";
}

TEST(FSIOHeadAttrs, TimeFields)
{
  xattrs_t x;
  x[std::string(uf::ATTR_MTIME)] = uf::encode_time({-100, 5});
  x[std::string(uf::ATTR_WTIME)] = uf::encode_time({4400000000, 1});
  x[std::string(uf::ATTR_MTIME_SERVER)] = ceph::buffer::list{};
  const auto head = load_head_attrs(x);
  const auto& before = head.fields;
  EXPECT_EQ(std::optional(at(-100, 5)), before.mtime);
  EXPECT_EQ(std::optional(at(4400000000, 1)), before.wtime);
  EXPECT_TRUE(before.mtime_server);
  EXPECT_FALSE(before.ctime);
  auto after = before;
  after.mtime_server = false;
  after.ctime = at(10);
  after.wtime.reset();
  auto w = store_head_attrs(head, after);
  EXPECT_EQ(3u, w.size());
  EXPECT_FALSE(w.at(std::string(uf::ATTR_MTIME_SERVER)));
  EXPECT_FALSE(w.at(std::string(uf::ATTR_WTIME)));
  EXPECT_EQ(std::optional(uf::utime{10, 0}),
	    uf::decode_time(*w.at(std::string(uf::ATTR_CTIME))));
  EXPECT_TRUE(store_head_attrs(head, before).empty());
}

TEST(FSIOHeadAttrs, MetadataExpiryAndTags)
{
  xattrs_t x;
  x["user.rgw.x-amz-meta-color"] = text("blue");
  x["user.rgw.content_type"] = text("text/plain");
  x["user.rgw.x-amz-tagging"] = text("tagbytes");
  ceph::buffer::list da;
  encode(at(2000000000), da);
  x["user.rgw.delete_at"] = da;
  ceph::buffer::list rt;
  rt.append(char(1));
  x["user.rgw.restore-type"] = rt;
  x["user.rgw.etag"] = text("e");		// not an attribute the core reads
  const auto head = load_head_attrs(x);
  const auto& a = head.fields;
  EXPECT_EQ("blue", a.user_meta.at("user.rgw.x-amz-meta-color"));
  EXPECT_EQ("text/plain", a.sys_meta.at("user.rgw.content_type"));
  EXPECT_FALSE(a.sys_meta.count("user.rgw.etag"));
  EXPECT_EQ("tagbytes", a.tags.to_str());
  EXPECT_EQ(std::optional(at(2000000000)), a.delete_at);
  EXPECT_TRUE(a.delete_at_temporary);
  auto b = a;
  b.user_meta.erase("user.rgw.x-amz-meta-color");
  b.sys_meta["user.rgw.content_type"] = "application/x";
  const auto w = store_head_attrs(head, b);
  EXPECT_EQ(2u, w.size());
  EXPECT_FALSE(w.at("user.rgw.x-amz-meta-color"));
  EXPECT_EQ("application/x", w.at("user.rgw.content_type")->to_str());
}

/* the ACL:  decoded to owner and grants;  a changed owner rewritten onto
 * the stored policy, a grant the core keeps carried */
TEST(FSIOHeadAttrs, Acl)
{
  xattrs_t x;
  x["user.rgw.acl"] = policy_bl("alice", "Alice",
				{{"alice", RGW_PERM_FULL_CONTROL},
				 {"carol", RGW_PERM_READ}});
  const auto head = load_head_attrs(x);
  const auto& a = head.fields;
  EXPECT_EQ("alice", a.acl.owner);
  EXPECT_EQ("FULL_CONTROL", a.acl.grants.at("alice"));
  EXPECT_EQ("READ", a.acl.grants.at("carol"));
  EXPECT_TRUE(store_head_attrs(head, a).empty());
  auto b = a;
  b.acl = cls_rgw_fsio_acl{"bob", {{"bob", "FULL_CONTROL"},
				   {"carol", "READ"}}};
  const auto w = store_head_attrs(head, b);
  ASSERT_TRUE(w.count("user.rgw.acl") && w.at("user.rgw.acl"));
  xattrs_t y;
  y["user.rgw.acl"] = *w.at("user.rgw.acl");
  const auto c = load_head_attrs(y).fields;
  EXPECT_EQ(b.acl, c.acl);
}

/* §4.6, A.4:  the displayed mtime by the last-write states, each state
 * shown:  present (the last write, or an explicit set at or after it),
 * a new file never written (its explicit time), never touched (the head's
 * own time);  a server-time set gives way to the publish;  ctime and
 * atime fall back to the head's own time */
TEST(FSIOHeadAttrs, NfsStatLastWriteStates)
{
  auto shown = [](const head_attrs& h, int64_t head) {
    struct stat st{};
    uint8_t present = 0;
    nfs_stat(h, false, at(head), &st, &present);
    return st.st_mtim.tv_sec;
  };
  head_attrs h;
  EXPECT_EQ(50, shown(h, 50)) << "never touched:  the head's own time";
  h.fields.wtime = at(60);
  h.fields.publish_time = at(70);
  EXPECT_EQ(70, shown(h, 80)) << "present:  max(last write, publish)";
  h.fields.mtime = at(10);
  h.fields.mtime_set = at(60);
  EXPECT_EQ(10, shown(h, 80)) << "a set at the last write:  explicit";
  h.fields.mtime_set = at(59);
  EXPECT_EQ(70, shown(h, 80)) << "a set before the last write gives way";
  h.fields.mtime_set = at(65);
  h.fields.mtime_server = true;
  EXPECT_EQ(70, shown(h, 80)) << "a server-time set gives way to the publish";
  head_attrs n;
  n.fields.mtime = at(5);
  n.fields.mtime_set = at(40);
  EXPECT_EQ(5, shown(n, 90)) << "a new file never written:  explicit";
  struct stat st{};
  uint8_t present = 0;
  nfs_stat(n, false, at(90), &st, &present);
  EXPECT_EQ(90, st.st_ctim.tv_sec);
  EXPECT_EQ(90, st.st_atim.tv_sec);
  EXPECT_EQ(0, present);
}

/* an object that predates the fields shows UNIX1's identity and mtime, as
 * its conversion will;  a symlink keeps its type, a mode its bits */
TEST(FSIOHeadAttrs, NfsStatUnix1AndType)
{
  uf::unix1 u;
  u.uid = 1000;
  u.gid = 100;
  u.mode = 0100640;
  u.mtime = uf::utime{20, 0};
  u.ctime = uf::utime{30, 0};
  u.atime = uf::utime{25, 0};
  ceph::buffer::list ub;
  u.encode(ub);
  xattrs_t x;
  x[std::string(uf::ATTR_UNIX1)] = ub;
  const auto h = load_head_attrs(x);
  struct stat st{};
  uint8_t present = 0;
  nfs_stat(h, false, at(10), &st, &present);
  EXPECT_EQ(20, st.st_mtim.tv_sec) << "UNIX1's mtime, as before";
  EXPECT_EQ(30, st.st_ctim.tv_sec);
  EXPECT_EQ(1000u, st.st_uid);
  EXPECT_EQ(mode_t(0100640), st.st_mode);
  EXPECT_EQ(cls_rgw_fsio_identity::UID | cls_rgw_fsio_identity::GID |
	    cls_rgw_fsio_identity::MODE, present);
  nfs_stat(h, true, at(10), &st, &present);
  EXPECT_EQ(mode_t(S_IFLNK | 0640), st.st_mode);
}
