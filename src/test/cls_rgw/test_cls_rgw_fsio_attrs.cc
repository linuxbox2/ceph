// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO on RADOS's attribute core (cls_rgw_fsio_attrs.h) against the
 * attribute oracle (src/test/fsio/fsio_attr_oracle.h), on fixed
 * histories:  each event is applied to the core's state as the op layer
 * and the gateway would, and after every event the head's attributes,
 * and at every publish what it produced and whether it counted as
 * replaced, must equal the oracle's.
 *
 * The core implements the FSIO calls (join, data write, rgw_file
 * change, replace, publish, discard);  what the other writers leave at
 * the head is the oracle's "What the other writers do", so for those
 * events the head is taken from oracle::object(), and the core sees only
 * attrs_replace() before a write that replaces or removes the content. */

#include "cls/rgw/cls_rgw_fsio_attrs.h"
#include "fsio_attr_oracle.h"

#include <sys/stat.h>

#include <gtest/gtest.h>

namespace o = fsio::oracle;
using namespace cls_rgw_fsio;

namespace {

ceph::real_time rt(o::Time t)
{
  return ceph::real_time(std::chrono::nanoseconds(t));
}

std::optional<ceph::real_time> rt(const std::optional<o::Time>& t)
{
  if (!t) {
    return std::nullopt;
  }
  return rt(*t);
}

std::optional<o::Time> ot(const std::optional<ceph::real_time>& t)
{
  if (!t) {
    return std::nullopt;
  }
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    t->time_since_epoch()).count();
}

cls_rgw_fsio_attrs to_core(const o::Attrs& a)
{
  cls_rgw_fsio_attrs c;
  if (a.identity) {
    c.identity = cls_rgw_fsio_identity{a.identity->uid, a.identity->gid,
				       a.identity->mode};
  }
  c.mtime = rt(a.mtime);
  c.mtime_set = rt(a.mtime_set);
  c.mtime_server = a.mtime_server;
  c.wtime = rt(a.wtime);
  c.publish_time = rt(a.publish_time);
  c.ctime = rt(a.ctime);
  c.atime = rt(a.atime);
  c.user_meta = a.user_meta;
  c.sys_meta = a.sys_meta;
  c.acl = cls_rgw_fsio_acl{a.acl.owner, a.acl.grants};
  c.tags.append(a.tags);
  c.delete_at = rt(a.delete_at);
  c.delete_at_temporary = a.delete_at_temporary;
  return c;
}

o::Attrs to_oracle(const cls_rgw_fsio_attrs& c)
{
  o::Attrs a;
  if (c.identity) {
    a.identity = o::Identity{c.identity->uid, c.identity->gid,
			     c.identity->mode};
  }
  a.mtime = ot(c.mtime);
  a.mtime_set = ot(c.mtime_set);
  a.mtime_server = c.mtime_server;
  a.wtime = ot(c.wtime);
  a.publish_time = ot(c.publish_time);
  a.ctime = ot(c.ctime);
  a.atime = ot(c.atime);
  a.user_meta = c.user_meta;
  a.sys_meta = c.sys_meta;
  a.acl = o::Acl{c.acl.owner, c.acl.grants};
  a.tags = c.tags.to_str();
  a.delete_at = ot(c.delete_at);
  a.delete_at_temporary = c.delete_at_temporary;
  return a;
}

cls_rgw_fsio_id sid(o::SessionId s)
{
  return cls_rgw_fsio_id{s, 0};
}

cls_rgw_fsio_change to_core(const o::RgwFileChange& c)
{
  cls_rgw_fsio_change x;
  x.uid = c.uid;
  x.gid = c.gid;
  x.mode = c.mode;
  if (c.mtime_set) {
    x.mtime = rt(*c.mtime_set);
    x.mtime_set = rt(c.now);
    x.mtime_server = c.server_time;
  }
  x.atime = rt(c.atime);
  x.user_meta = c.user_meta;
  return x;
}

std::string show(const o::Attrs& a)
{
  std::string s;
  if (a.identity) {
    s += fmt::format("uid={} gid={} mode={:o} ", a.identity->uid,
		     a.identity->gid, a.identity->mode);
  }
  s += fmt::format("acl.owner={} tags={} ctime={} wtime={} delete_at={}",
		   a.acl.owner, a.tags, a.ctime.value_or(-1),
		   a.wtime.value_or(-1), a.delete_at.value_or(-1));
  return s;
}

/* the history applied to the core, compared with the oracle event by
 * event;  returns the core's publishes, in order */
std::vector<attrs_published> run(const o::Log& log)
{
  attr_state s;
  std::vector<attrs_published> out;
  uint64_t tags = 0;
  auto fresh = [&] { return fmt::format("lt{}", ++tags); };

  for (size_t i = 0; i < log.size(); ++i) {
    SCOPED_TRACE(fmt::format("event {}", i));
    const auto& e = log[i];
    if (const auto* j = std::get_if<o::Join>(&e)) {
      if (j->writer) {
	attrs_join(s, sid(j->session));
      }
    } else if (const auto* w = std::get_if<o::DataWrite>(&e)) {
      attrs_data_write(s, sid(w->session), w->privileged, rt(w->now));
    } else if (const auto* c = std::get_if<o::RgwFileChange>(&e)) {
      attrs_setattrs(s, to_core(*c), c->creation, rt(c->now));
    } else if (const auto* p = std::get_if<o::Publish>(&e)) {
      auto got = attrs_publish(s, sid(p->session), p->publisher, rt(p->now),
			       fresh());
      const auto want = o::publish(log, i);
      EXPECT_EQ(want.replaced, got.replaced);
      EXPECT_EQ(want.attrs, to_oracle(got.attrs))
	<< "want " << show(want.attrs) << "\n got  "
	<< show(to_oracle(got.attrs));
      out.push_back(got);
    } else if (const auto* d = std::get_if<o::Discard>(&e)) {
      attrs_discard(s, sid(d->session));
    } else if (std::get_if<o::S3Delete>(&e)) {
      attrs_replace(s, true);
    } else {
      /* another writer:  a supersede first when it replaces the content
       * (§3.6), then the head as it leaves it */
      const auto* cp = std::get_if<o::S3Copy>(&e);
      const bool supersede = std::get_if<o::S3Put>(&e) || cp ||
	std::get_if<o::Rewrite>(&e);
      const bool new_content = std::get_if<o::S3Put>(&e) || (cp && !cp->self);
      if (supersede) {
	attrs_replace(s, false);
      }
      auto now = o::object(log, i + 1);
      if (!now) {
	ADD_FAILURE() << "another writer left no object";
	continue;
      }
      s.head = to_core(*now);
      s.object = true;
      if (new_content) {
	s.lineage_tag = fresh();
      }
    }
    if (auto want = o::object(log, i + 1)) {
      EXPECT_EQ(*want, to_oracle(s.head))
	<< "head:  want " << show(*want) << "\n got  "
	<< show(to_oracle(s.head));
    }
  }
  return out;
}

o::Attrs obj(uint32_t uid, uint32_t gid, uint32_t mode, const std::string& tags,
	     const std::string& owner)
{
  o::Attrs a;
  a.identity = o::Identity{uid, gid, mode};
  a.user_meta = {{"color", "red"}};
  a.sys_meta = {{"content-type", "text/plain"}};
  a.acl = o::put_default_acl(owner);
  a.acl.grants["carol"] = "READ";
  a.tags = tags;
  return a;
}

o::RgwFileChange chmod(uint32_t mode, o::Time now, bool privileged = false)
{
  o::RgwFileChange c;
  c.mode = mode;
  c.now = now;
  c.privileged = privileged;
  return c;
}

o::RgwFileChange chown(uint32_t uid, o::Time now)
{
  o::RgwFileChange c;
  c.uid = uid;
  c.now = now;
  c.privileged = true;
  return c;
}

o::Log begin(uint32_t mode = 0644)
{
  return o::Log{o::S3Put{"alice", obj(1000, 1000, mode, "t0", "alice"), 10},
		o::Join{1, 1, true}};
}

} // anonymous namespace

/* --- the oracle's cells, through the core --- */

TEST(FSIOAttrCore, Unreplaced)
{
  auto log = begin();
  log.push_back(o::DataWrite{1, 1, true, 20});
  log.push_back(chmod(0600, 30));
  o::RgwFileChange x;
  x.user_meta = {{"color", std::string("blue")}, {"shape", std::nullopt}};
  x.now = 35;
  log.push_back(x);
  log.push_back(o::S3Tagging{"t1"});
  log.push_back(o::DataWrite{1, 1, true, 40});
  log.push_back(o::Publish{1, "alice", 900});
  ASSERT_EQ(1u, run(log).size());
}

TEST(FSIOAttrCore, UnreplacedOwnerChange)
{
  auto log = begin();
  log.push_back(o::DataWrite{1, 1, true, 20});
  log.push_back(o::Publish{1, "bob", 900});
  run(log);
}

TEST(FSIOAttrCore, UnreplacedExpiry)
{
  auto log = begin();
  log.push_back(o::SwiftPost{{{"color", "red"}}, {}, o::Time{5000}});
  log.push_back(o::Rewrite{o::Time{7000}});
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}

TEST(FSIOAttrCore, CtimeAheadOfThePublish)
{
  auto log = begin();
  log.push_back(chmod(0640, 950));
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}

TEST(FSIOAttrCore, ReplacedByAPut)
{
  auto log = begin();
  log.push_back(o::DataWrite{1, 1, true, 20});
  log.push_back(o::S3Tagging{"t-before"});
  log.push_back(o::S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(o::S3Tagging{"t-after"});
  log.push_back(chmod(0640, 40));
  log.push_back(o::Publish{1, "alice", 900});
  auto p = run(log);
  ASSERT_EQ(1u, p.size());
  EXPECT_TRUE(p[0].replaced);
}

/* a chown after the replacement:  its clear applies to the parent's mode,
 * not the replacing object's */
TEST(FSIOAttrCore, ChownAfterTheReplacement)
{
  auto log = begin(04755);
  log.push_back(o::S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(chown(0, 40));
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}

/* ... and a chmod after the chown sets the mode outright */
TEST(FSIOAttrCore, ChmodAfterAChownAfterTheReplacement)
{
  auto log = begin(04755);
  log.push_back(o::S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(chown(0, 40));
  log.push_back(chmod(02755, 50, true));
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}

TEST(FSIOAttrCore, ReplacedExpiryIsTheParents)
{
  auto log = begin();
  log.push_back(o::SwiftPost{{{"color", "red"}}, {}, o::Time{5000}});
  auto d = obj(2000, 2000, 0600, "t-dave", "dave");
  d.delete_at = 9000;
  log.push_back(o::S3Put{"dave", d, 30});
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}

TEST(FSIOAttrCore, ReplacedByADelete)
{
  auto log = begin();
  log.push_back(o::DataWrite{1, 1, true, 20});
  log.push_back(o::S3Delete{30});
  log.push_back(chmod(0600, 40));
  log.push_back(o::Publish{1, "alice", 900});
  auto p = run(log);
  ASSERT_EQ(1u, p.size());
  EXPECT_TRUE(p[0].replaced);
}

/* a self-copy keeps the lineage, so the record it leaves must be
 * refreshed by the PUT that later replaces the content */
TEST(FSIOAttrCore, SelfCopyThenPut)
{
  auto log = begin();
  o::Attrs req;
  req.user_meta = {{"k", "v"}};
  req.tags = "t-copy";
  log.push_back(o::S3Copy{true, true, false, "alice", {}, req, 20});
  log.push_back(chmod(0600, 25));
  log.push_back(o::S3Put{"dave", obj(2000, 2000, 0640, "t-dave", "dave"), 30});
  log.push_back(o::Publish{1, "alice", 900});
  auto p = run(log);
  ASSERT_EQ(1u, p.size());
  EXPECT_TRUE(p[0].replaced);
}

TEST(FSIOAttrCore, SelfCopyAlone)
{
  auto log = begin();
  log.push_back(o::S3Copy{true, true, false, "alice", {}, {}, 20});
  log.push_back(o::Publish{1, "alice", 900});
  auto p = run(log);
  ASSERT_EQ(1u, p.size());
  EXPECT_FALSE(p[0].replaced);
}

/* --- the setid rules --- */

TEST(FSIOAttrCore, SetuidMask)
{
  auto log = begin(04755);
  log.push_back(o::DataWrite{1, 1, false, 20});
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}

TEST(FSIOAttrCore, DeliberateSetidKeptThenMaskedAgain)
{
  auto log = begin(0755);
  log.push_back(o::DataWrite{1, 1, false, 20});
  log.push_back(chmod(04755, 30, true));
  log.push_back(o::Publish{1, "alice", 900});
  log.push_back(o::Join{2, 2, true});
  log.push_back(o::DataWrite{2, 2, false, 950});
  log.push_back(o::Publish{2, "alice", 960});
  run(log);
}

TEST(FSIOAttrCore, ChownAndCreation)
{
  o::Log log{o::Join{1, 1, true}};
  o::RgwFileChange c;
  c.uid = 0;
  c.gid = 0;
  c.mode = 04755;
  c.creation = true;
  c.privileged = true;
  c.now = 20;
  log.push_back(c);
  log.push_back(o::Publish{1, "root", 30});
  log.push_back(chown(1000, 40));
  run(log);
}

/* --- several sessions --- */

/* another session's publish replaces the content:  the first session's
 * record must hold the head as it was before that publish */
TEST(FSIOAttrCore, AnotherPublishReplaces)
{
  auto log = begin();
  log.push_back(o::Join{2, 2, true});
  log.push_back(chmod(0600, 15));
  log.push_back(o::DataWrite{2, 2, true, 20});
  log.push_back(o::Publish{2, "alice", 30});
  log.push_back(chmod(0640, 35));
  log.push_back(o::DataWrite{1, 1, true, 40});
  log.push_back(o::Publish{1, "alice", 900});
  auto p = run(log);
  ASSERT_EQ(2u, p.size());
  EXPECT_FALSE(p[0].replaced);
  EXPECT_TRUE(p[1].replaced);
}

TEST(FSIOAttrCore, DiscardThenPublish)
{
  auto log = begin();
  log.push_back(o::Join{2, 2, true});
  log.push_back(o::S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(o::Discard{2});
  log.push_back(o::Publish{1, "alice", 900});
  run(log);
}
