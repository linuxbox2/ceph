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

#include "fsio_attr_convert.h"

#include <sys/stat.h>

#include <set>

#include <gtest/gtest.h>

using namespace cls_rgw_fsio;
using namespace fsio_attr;

namespace {

cls_rgw_fsio_id sid(o::SessionId s)
{
  return cls_rgw_fsio_id{s, 0};
}

/* a writer's session as the op layer derives it from the head (§4.1):
 * its parent lineage tag the head's;  joined if it began */
void begin_session(attr_state& s, const cls_rgw_fsio_id& cs)
{
  auto [i, added] = s.sessions.try_emplace(cs);
  if (added) {
    i->second.parent_lineage_tag = s.lineage_tag;
  }
}

/* the history applied to the core, compared with the oracle event by
 * event;  returns the core's publishes, in order */
std::vector<attrs_published> run(const o::Log& log)
{
  attr_state s;
  std::vector<attrs_published> out;
  uint64_t tags = 0;
  auto fresh = [&] { return fmt::format("lt{}", ++tags); };
  std::set<o::SessionId> written;	// the sessions with a data write

  for (size_t i = 0; i < log.size(); ++i) {
    SCOPED_TRACE(fmt::format("event {}", i));
    const auto& e = log[i];
    if (const auto* j = std::get_if<o::Join>(&e)) {
      /* a writer's join of a name with no object creates it:  the
       * created head's lineage tag (§3.1 step 0) */
      if (j->writer && !s.object && !s.lineage_tag) {
	s.lineage_tag = fresh();
      }
      if (j->writer) {
	begin_session(s, sid(j->session));
      }
    } else if (const auto* w = std::get_if<o::DataWrite>(&e)) {
      /* D1, D4:  a writer's first data write constructs from the current
       * content, if the name has any, whatever it joined (fsio_construct) */
      if (written.insert(w->session).second && s.object) {
	s.sessions.at(sid(w->session)).parent_lineage_tag = s.lineage_tag;
	attrs_prune(s);
      }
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

/* a created head, an S3 PUT, then a DELETE:  the removal leaves no
 * lineage tag, which is never the created head's, so the content is
 * replaced (fsio_vectors/attrs-created-put-delete.txt) */
TEST(FSIOAttrCore, CreatedThenPutThenDelete)
{
  o::Log log{o::Join{1, 1, true}};
  o::RgwFileChange c;
  c.uid = 0;
  c.gid = 0;
  c.mode = 04755;
  c.creation = true;
  c.privileged = true;
  c.now = 10;
  log.push_back(c);
  log.push_back(o::DataWrite{1, 1, true, 20});
  log.push_back(o::S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(o::S3Delete{40});
  log.push_back(o::Publish{1, "nfs", 900});
  auto p = run(log);
  ASSERT_EQ(1u, p.size());
  EXPECT_TRUE(p[0].replaced);
  ASSERT_FALSE(p[0].attrs.identity.empty());
  EXPECT_EQ(04755u, p[0].attrs.identity.mode);
}

/* --- several sessions --- */

/* another session's publish replaces the content:  the first session's
 * record must hold the head as it was before that publish */
TEST(FSIOAttrCore, AnotherPublishReplaces)
{
  auto log = begin();
  log.push_back(o::DataWrite{1, 1, true, 12});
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

/* D1, D4:  a session with no data written when another publishes moves to
 * that content at its first write, so its publish replaces nothing */
TEST(FSIOAttrCore, UnwrittenSessionMovesToAnotherPublish)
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
  EXPECT_FALSE(p[1].replaced);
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

/* --- the core alone --- */

/* a fenced finalize's `to` continues the session of `from`:  its
 * unpriv_written and last write carry to the publish */
TEST(FSIOAttrCore, FinalizeCarriesTheSession)
{
  attr_state s;
  s.head.identity = cls_rgw_fsio_identity{0, 0, 04755};
  s.object = true;
  s.lineage_tag = "lt0";
  const cls_rgw_fsio_id from{1, 0}, to{2, 0};
  begin_session(s, from);
  attrs_data_write(s, from, false, rt(20));
  attrs_finalize(s, from, to);
  EXPECT_FALSE(s.sessions.count(from));
  auto p = attrs_publish(s, to, "nfs", rt(30), "lt1");
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(0755u, p.attrs.identity.mode);
  EXPECT_EQ(rt(20), *p.attrs.wtime);
}

/* §4.6 Fields:  each identity key on its own;  encoded as the presence
 * mask and the members present */
TEST(FSIOAttrCore, IdentityEncodesWhatIsPresent)
{
  for (uint8_t mask = 0; mask < 8; ++mask) {
    cls_rgw_fsio_identity id;
    if (mask & cls_rgw_fsio_identity::UID) id.set_uid(1000);
    if (mask & cls_rgw_fsio_identity::GID) id.set_gid(100);
    if (mask & cls_rgw_fsio_identity::MODE) id.set_mode(0100644);
    ceph::buffer::list bl;
    encode(id, bl);
    const unsigned fields = __builtin_popcount(mask);
    EXPECT_EQ(6u + 1u + 4u * fields, bl.length()) << int(mask);
    cls_rgw_fsio_identity back;
    auto it = bl.cbegin();
    decode(back, it);
    EXPECT_EQ(id, back) << int(mask);
  }
  EXPECT_TRUE(cls_rgw_fsio_identity{}.empty());
  EXPECT_EQ((cls_rgw_fsio_identity{1, 2, 3}).present, 7);
}
