// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The attribute oracle against FSIO on RADOS's attribute tables (design
 * §3.5):  one test per cell of "At the publish" and "What the other
 * writers do", RADOS, unversioned, the setid rules of §4.6, and the times
 * GETATTR shows (§4.6 Times).  Each test names its cell or rule.
 *
 * Versioned (stage 3):  the same cells where a versioned key decides them
 * differently -- the replaced test by the current version's lineage, the
 * parent version read at the publish, a delete marker, a version removed,
 * no-target changes, the null version.
 *
 * Not yet covered:  atime and system metadata on replaced content, system
 * metadata per copy directive, the time fields on a self-copy (the oracle
 * computes them;  no test yet);  retention and legal hold (versioned);
 * librgw rename (an event at another key);  the nsfs rows. */

#include "fsio_attr_oracle.h"

#include <sys/stat.h>

#include <gtest/gtest.h>

using namespace fsio::oracle;

namespace {

Attrs obj(uint32_t uid, uint32_t gid, uint32_t mode, const std::string& tags,
	  const std::string& owner)
{
  Attrs a;
  a.identity = Identity{uid, gid, mode};
  a.user_meta = {{"color", "red"}};
  a.sys_meta = {{"content-type", "text/plain"}};
  a.acl = put_default_acl(owner);
  a.acl.grants["carol"] = "READ";
  a.tags = tags;
  return a;
}

/* alice's object, joined by session 1, a writer on handle 1 */
Log begin()
{
  return Log{S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	     Join{1, 1, true}};
}

Published publish_last(Log& log, const std::string& by = "alice", Time now = 900)
{
  log.push_back(Publish{1, by, now});
  return publish(log, log.size() - 1);
}

RgwFileChange chmod(uint32_t mode, Time now, bool privileged = false)
{
  RgwFileChange c;
  c.mode = mode;
  c.now = now;
  c.privileged = privileged;
  return c;
}

} // anonymous namespace

/* --- At the publish, Unreplaced --- */

/* mode, uid, gid:  the head's, an rgw_file change during the session
 * included */
TEST(FSIOAttrOracle, UnreplacedIdentityIsTheHeads)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(chmod(0600, 30));
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  ASSERT_FALSE(p.attrs.identity.empty());
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(1000u, p.attrs.identity.uid);
}

/* user metadata, NFS xattrs:  the head's, an S3 change during the
 * session included */
TEST(FSIOAttrOracle, UnreplacedUserMetadataIsTheHeads)
{
  auto log = begin();
  RgwFileChange x;
  x.user_meta = {{"color", std::string("blue")}, {"shape", std::nullopt}};
  x.now = 25;
  log.push_back(x);
  log.push_back(SwiftPost{{{"color", "green"}}, {{"content-type", "a/b"}}, {}});
  auto p = publish_last(log);
  EXPECT_EQ((std::map<std::string, std::string>{{"color", "green"}}),
	    p.attrs.user_meta);
  EXPECT_EQ((std::map<std::string, std::string>{{"content-type", "a/b"}}),
	    p.attrs.sys_meta);
}

/* ACL:  the head's current, when the publisher owns it */
TEST(FSIOAttrOracle, UnreplacedAclIsTheHeads)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  auto p = publish_last(log, "alice");
  EXPECT_EQ("alice", p.attrs.acl.owner);
  EXPECT_EQ("READ", p.attrs.acl.grants.at("carol"));
}

/* ACL:  on an owner change, the publisher's default plus the head's
 * grants but the previous owner's */
TEST(FSIOAttrOracle, UnreplacedAclOnAnOwnerChange)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  auto p = publish_last(log, "bob");
  EXPECT_EQ("bob", p.attrs.acl.owner);
  EXPECT_EQ("FULL_CONTROL", p.attrs.acl.grants.at("bob"));
  EXPECT_EQ("READ", p.attrs.acl.grants.at("carol"));
  EXPECT_FALSE(p.attrs.acl.grants.count("alice"));
}

/* S3 tags:  the head's current */
TEST(FSIOAttrOracle, UnreplacedTagsAreTheHeads)
{
  auto log = begin();
  log.push_back(S3Tagging{"t1"});
  auto p = publish_last(log);
  EXPECT_EQ("t1", p.attrs.tags);
}

/* expiry:  kept */
TEST(FSIOAttrOracle, UnreplacedExpiryKept)
{
  auto log = begin();
  log.push_back(SwiftPost{{{"color", "red"}}, {}, Time{5000}});
  auto p = publish_last(log);
  EXPECT_EQ(std::optional<Time>(5000), p.attrs.delete_at);
}

/* expiry:  a temporary restore's dropped */
TEST(FSIOAttrOracle, UnreplacedTemporaryRestoreExpiryDropped)
{
  auto log = begin();
  log.push_back(Rewrite{Time{7000}});
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced) << "a rewrite keeps the lineage";
  EXPECT_FALSE(p.attrs.delete_at);
}

/* NFS mtime:  wtime the session's last data write;  ctime max(now, head
 * ctime + 1 ns);  publish_time the publish's */
TEST(FSIOAttrOracle, UnreplacedTimes)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(chmod(0640, 950));	// a ctime ahead of the publish's now
  log.push_back(DataWrite{1, 1, true, 40});
  auto p = publish_last(log, "alice", 900);
  EXPECT_EQ(std::optional<Time>(40), p.attrs.wtime);
  EXPECT_EQ(std::optional<Time>(900), p.attrs.publish_time);
  EXPECT_EQ(std::optional<Time>(951), p.attrs.ctime);
}

/* --- At the publish, Replaced --- */

/* every content-describing class the parent's as of the replacement, plus
 * the rgw_file changes since;  S3 changes after the replacement stay with
 * the replacing object;  the ACL the S3 PUT default */
TEST(FSIOAttrOracle, ReplacedTakesTheParentAndChanges)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(S3Tagging{"t-before"});
  log.push_back(S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(S3Tagging{"t-after"});
  log.push_back(chmod(0640, 40));
  auto p = publish_last(log, "alice");
  EXPECT_TRUE(p.replaced);
  ASSERT_FALSE(p.attrs.identity.empty());
  EXPECT_EQ(1000u, p.attrs.identity.uid) << "the parent's owner";
  EXPECT_EQ(0640u, p.attrs.identity.mode) << "the change since";
  EXPECT_EQ("t-before", p.attrs.tags);
  EXPECT_EQ(put_default_acl("alice"), p.attrs.acl);
}

/* expiry, replaced:  the parent's, never the replacing write's */
TEST(FSIOAttrOracle, ReplacedExpiryIsTheParents)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(SwiftPost{{{"color", "red"}}, {}, Time{5000}});
  Attrs d = obj(2000, 2000, 0600, "t-dave", "dave");
  d.delete_at = 9000;
  log.push_back(S3Put{"dave", d, 30});
  auto p = publish_last(log);
  EXPECT_EQ(std::optional<Time>(5000), p.attrs.delete_at);
}

/* a removal counts as replaced */
TEST(FSIOAttrOracle, DeleteCountsAsReplaced)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(S3Delete{30});
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ("t0", p.attrs.tags) << "the deleted object's, as of the removal";
}

/* sticky:  replaced once, replaced at the publish */
TEST(FSIOAttrOracle, ReplacedIsSticky)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(S3Copy{true, false, false, "dave", {}, {}, 35});
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
}

/* --- the setuid mask, §4.6 --- */

/* on the published mode whenever unpriv_written, a mode from the head
 * included */
TEST(FSIOAttrOracle, SetuidMaskedAfterAnUnprivilegedWrite)
{
  Log log{S3Put{"alice", obj(0, 0, 04755, "t0", "alice"), 10},
	  Join{1, 1, true}, DataWrite{1, 1, false, 20}};
  auto p = publish_last(log);
  EXPECT_EQ(0755u, p.attrs.identity.mode);
}

/* a deliberate setid set after the last unprivileged write is kept */
TEST(FSIOAttrOracle, DeliberateSetidAfterTheWriteKept)
{
  Log log{S3Put{"alice", obj(0, 0, 0755, "t0", "alice"), 10},
	  Join{1, 1, true}, DataWrite{1, 1, false, 20}};
  log.push_back(chmod(04755, 30, true));
  auto p = publish_last(log);
  EXPECT_EQ(04755u, p.attrs.identity.mode);
}

/* ... and masked again by a later unprivileged write, whose conditional
 * clear also strips the head */
TEST(FSIOAttrOracle, LaterUnprivilegedWriteMasksAgain)
{
  Log log{S3Put{"alice", obj(0, 0, 0755, "t0", "alice"), 10},
	  Join{1, 1, true}, DataWrite{1, 1, false, 20}};
  log.push_back(chmod(04755, 30, true));
  log.push_back(DataWrite{1, 1, false, 40});
  auto p = publish_last(log);
  EXPECT_EQ(0755u, p.attrs.identity.mode);
}

/* the chown clear:  on the mode the request leaves, creations exempt */
TEST(FSIOAttrOracle, ChownClearsSetid)
{
  Log log{S3Put{"alice", obj(1000, 1000, 04755, "t0", "alice"), 10}};
  RgwFileChange c;
  c.uid = 0;
  c.privileged = true;
  c.now = 20;
  log.push_back(c);
  auto o = object(log, log.size());
  ASSERT_TRUE(o && !o->identity.empty());
  EXPECT_EQ(0755u, o->identity.mode);
  EXPECT_EQ(0u, o->identity.uid);
}

TEST(FSIOAttrOracle, CreationKeepsSetid)
{
  Log log{Join{1, 1, true}};
  RgwFileChange c;
  c.uid = 0;
  c.gid = 0;
  c.mode = 04755;
  c.creation = true;
  c.privileged = true;
  c.now = 20;
  log.push_back(c);
  auto p = publish_last(log, "root");
  EXPECT_EQ(04755u, p.attrs.identity.mode);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(put_default_acl("root"), p.attrs.acl) << "a created head has none";
}

/* --- What the other writers do --- */

/* S3 PUT:  the request's identity, no time fields, new content */
TEST(FSIOAttrOracle, PutTakesTheRequestsIdentity)
{
  Log log{S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	  chmod(0600, 20)};
  log.push_back(S3Put{"dave", obj(2000, 2000, 0640, "t1", "dave"), 30});
  auto o = object(log, log.size());
  ASSERT_TRUE(o);
  EXPECT_EQ((Identity{2000, 2000, 0640}), o->identity);
  EXPECT_FALSE(o->ctime);
  EXPECT_FALSE(o->mtime_set);
}

/* copy to another key, COPY:  carried, time fields dropped */
TEST(FSIOAttrOracle, CopyFromAnotherKeyCarriesIdentity)
{
  Attrs src = obj(3000, 3000, 04755, "ts", "erin");
  src.ctime = 5;
  Log log{S3Copy{false, false, false, "erin", src, {}, 10}};
  auto o = object(log, 1);
  EXPECT_EQ((Identity{3000, 3000, 04755}), o->identity)
    << "RADOS:  no setid clear on a copy";
  EXPECT_FALSE(o->ctime);
  EXPECT_EQ("ts", o->tags);
}

/* copy, REPLACE naming none of the identity:  carried;  naming it:  the
 * request's */
TEST(FSIOAttrOracle, ReplaceCarriesIdentityUnlessNamed)
{
  Attrs src = obj(3000, 3000, 0644, "ts", "erin");
  Attrs req;
  req.identity = Identity{4000, 4000, 0600};
  req.user_meta = {{"k", "v"}};
  Log a{S3Copy{false, true, false, "erin", src, req, 10}};
  EXPECT_EQ((Identity{3000, 3000, 0644}), object(a, 1)->identity);
  EXPECT_EQ(req.user_meta, object(a, 1)->user_meta);
  Log b{S3Copy{false, true, true, "erin", src, req, 10}};
  EXPECT_EQ((Identity{4000, 4000, 0600}), object(b, 1)->identity);
}

/* self-copy:  the lineage carried (a session reads unreplaced), ctime
 * advanced, the ACL the request's */
TEST(FSIOAttrOracle, SelfCopyKeepsTheLineage)
{
  auto log = begin();
  log.push_back(S3Copy{true, true, false, "alice", {}, {}, 30});
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ((Identity{1000, 1000, 0644}), p.attrs.identity);
}

/* another session's publish replaces the content */
TEST(FSIOAttrOracle, AnotherPublishReplaces)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 15});
  log.push_back(Join{2, 2, true});
  log.push_back(DataWrite{2, 2, true, 20});
  log.push_back(Publish{2, "alice", 30});
  log.push_back(DataWrite{1, 1, true, 40});
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
}

/* D1, D4:  a session with no data written when new content replaces its
 * parent is rebased:  it moves to that content and builds from it, so its
 * publish is unreplaced, the new content's attributes */
TEST(FSIOAttrOracle, UnwrittenSessionIsRebased)
{
  auto log = begin();
  log.push_back(S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(DataWrite{1, 1, true, 40});
  auto p = publish_last(log, "dave");
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(2000u, p.attrs.identity.uid) << "the new content's owner";
}

/* after a removal it builds from the removed content:  replaced */
TEST(FSIOAttrOracle, UnwrittenSessionAfterARemovalIsReplaced)
{
  auto log = begin();
  log.push_back(S3Delete{30});
  log.push_back(DataWrite{1, 1, true, 40});
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(1000u, p.attrs.identity.uid) << "the removed content's owner";
}

/* an abandoned shadow's writers sent to the current content move with
 * it:  a removal after leaves them the content they were sent to, not
 * the content they joined (2026-12-04) */
TEST(FSIOAttrOracle, AbandonedSessionMovesToTheCurrentContent)
{
  auto log = begin();
  log.push_back(Build{1});
  log.push_back(S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(Abandon{1, true});
  log.push_back(S3Delete{40});
  log.push_back(DataWrite{1, 1, true, 50});
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(2000u, p.attrs.identity.uid) << "the content it was sent to";
}

/* not sent to the current content (its open failed), it keeps what it
 * holds, and moves only at its next build */
TEST(FSIOAttrOracle, AbandonedSessionNotSentKeepsItsView)
{
  auto log = begin();
  log.push_back(Build{1});
  log.push_back(S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  log.push_back(Abandon{1, false});
  log.push_back(S3Delete{40});
  log.push_back(DataWrite{1, 1, true, 50});
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(1000u, p.attrs.identity.uid) << "the content it joined";
}

/* --- the times GETATTR shows (§4.6 Times) --- */

State fold(const Log& log)
{
  State s;
  for (const auto& e : log) {
    apply(s, e);
  }
  return s;
}

RgwFileChange set_mtime(Time value, Time now)
{
  RgwFileChange c;
  c.mtime_set = value;
  c.now = now;
  c.privileged = true;
  return c;
}

/* the third last-write state:  the object's own time, for all three */
TEST(FSIOAttrOracle, NeverTouchedShowsTheObjectsTime)
{
  State s = fold({S3Put{"alice", {}, 10}});
  EXPECT_EQ(shown(s), (Shown{10, 10, 10}));
}

/* the first-setattr wtime:  a chmod moves ctime, not the mtime shown;
 * nor the atime, the head's own time, which an in-place change moves by
 * 1 ns only (§2.2) */
TEST(FSIOAttrOracle, FirstChangeKeepsTheShownMtime)
{
  RgwFileChange c = chmod(0600, 20);
  c.head_time = 10;
  State s = fold({S3Put{"alice", {}, 10}, c});
  EXPECT_EQ(s.head.wtime, 10);
  EXPECT_EQ(shown(s), (Shown{10, 20, 10}));
  EXPECT_EQ(s.own, 10);
}

/* the write wins:  max(the last write, the publish time) */
TEST(FSIOAttrOracle, WriteShowsAtLeastThePublishTime)
{
  Log log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(Publish{1, "alice", 30});
  EXPECT_EQ(shown(fold(log)).mtime, 30);
}

/* an explicit set after the last write shows its value */
TEST(FSIOAttrOracle, ExplicitSetAfterTheWriteShows)
{
  Log log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(Publish{1, "alice", 30});
  log.push_back(set_mtime(5, 40));
  const Shown sh = shown(fold(log));
  EXPECT_EQ(sh.mtime, 5);
  EXPECT_EQ(sh.ctime, 40);
}

/* a write after the set:  the write's time, at least the publish's */
TEST(FSIOAttrOracle, WriteAfterTheSetShows)
{
  Log log = begin();
  log.push_back(set_mtime(5, 20));
  log.push_back(DataWrite{1, 1, true, 30});
  log.push_back(Publish{1, "alice", 40});
  EXPECT_EQ(shown(fold(log)).mtime, 40);
}

/* a tie between the set and the last write goes to the explicit time */
TEST(FSIOAttrOracle, TieGoesToTheExplicitTime)
{
  Log log = begin();
  log.push_back(DataWrite{1, 1, true, 30});
  log.push_back(Publish{1, "alice", 30});
  RgwFileChange c = set_mtime(5, 30);
  log.push_back(c);
  EXPECT_EQ(shown(fold(log)).mtime, 5);
}

/* a server-time set gives way to the publish that makes content visible */
TEST(FSIOAttrOracle, ServerTimeSetGivesWayToThePublish)
{
  Log log = begin();
  RgwFileChange c = set_mtime(20, 20);
  c.server_time = true;
  log.push_back(c);
  log.push_back(Publish{1, "alice", 40});
  EXPECT_EQ(shown(fold(log)).mtime, 40);
}

/* a new file never written shows its explicit times past its publish,
 * which writes no wtime */
TEST(FSIOAttrOracle, NeverWrittenNewFileShowsItsTimes)
{
  RgwFileChange c;
  c.creation = true;
  c.mtime_set = 15;
  c.atime = 15;
  c.now = 15;
  State s = fold({c, Join{1, 1, true}, Publish{1, "alice", 30}});
  EXPECT_FALSE(s.head.wtime);
  const Shown sh = shown(s);
  EXPECT_EQ(sh.mtime, 15);
  EXPECT_EQ(sh.atime, 15);
  EXPECT_EQ(sh.ctime, 30);
}

/* a creating join moves no head time:  a created head has none to show
 * until a write or change gives it one */
TEST(FSIOAttrOracle, CreatedHeadHasNoOwnTime)
{
  RgwFileChange c;
  c.creation = true;
  c.uid = 0;
  c.now = 15;
  State s = fold({c, Join{1, 1, true}});
  EXPECT_FALSE(s.own);
  EXPECT_FALSE(shown(s).mtime);
  EXPECT_FALSE(shown(s).atime);
}

/* --- Z3 (2026-12-04):  an open session's live attributes --- */

/* after an S3 PUT replaced the content:  the session's view, the
 * replaced object's, which its publish then keeps */
TEST(FSIOAttrOracle, LiveAfterAPutIsThePublishs)
{
  auto log = begin();
  log.push_back(DataWrite{1, 1, true, 20});
  log.push_back(S3Put{"dave", obj(2000, 2000, 0600, "t-dave", "dave"), 30});
  State s;
  for (const auto& e : log) {
    apply(s, e);
  }
  const Attrs l = live(s, 1);
  EXPECT_EQ(1000u, l.identity.uid);
  EXPECT_EQ(2000u, s.head.identity.uid) << "the head is the PUT's";
  auto p = publish_last(log);
  EXPECT_EQ(p.attrs.identity, l.identity);
  EXPECT_EQ(p.attrs.user_meta, l.user_meta);
}

/* unreplaced:  the head's, with the setid mask after an unprivileged
 * write */
TEST(FSIOAttrOracle, LiveUnreplacedIsTheHeadsMasked)
{
  Log log{S3Put{"alice", obj(1000, 1000, 04755, "t0", "alice"), 10},
	  Join{1, 1, true}, DataWrite{1, 1, false, 20}};
  State s;
  for (const auto& e : log) {
    apply(s, e);
  }
  const Attrs l = live(s, 1);
  EXPECT_EQ(0755u, l.identity.mode & 07777);
  auto p = publish_last(log);
  EXPECT_EQ(p.attrs.identity.mode, l.identity.mode);
}

/* --- versioned (stage 3, §3.5, §3.9 steps 5-5a) --- */

namespace {

/* a versioned key:  alice's object linked as v1, joined by session 1 */
Log vbegin()
{
  return Log{Versioning{}, S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	     Join{1, 1, true}, DataWrite{1, 1, true, 20}};
}

/* bob's PUT of new content, linked as the next version */
S3Put bob_put(Time now)
{
  Attrs a = obj(2000, 2000, 0640, "tb", "bob");
  a.user_meta = {{"color", "blue"}};
  return S3Put{"bob", a, now};
}

} // anonymous namespace

/* unreplaced:  a chmod goes to the current version at once, and the
 * publish carries it on the new version */
TEST(FSIOAttrOracleVersioned, ChmodToTheCurrentVersionPublished)
{
  auto log = vbegin();
  log.push_back(chmod(0600, 30));
  ASSERT_EQ(0600u, object(log, log.size())->identity.mode)
    << "not on the current version at once";
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(1000u, p.attrs.identity.uid);
  EXPECT_EQ(put_default_acl("alice").grants.size() + 1,
	    p.attrs.acl.grants.size()) << "the head's grants kept";
  const auto s = fold(log);
  ASSERT_EQ(2u, s.versions.size());
  EXPECT_EQ(p.attrs, s.versions.back().attrs);
}

/* replaced by a PUT's new version (the lineage test):  the parent
 * version's attributes with the chmod;  the chmod went to the PUT's
 * version too;  the ACL the S3 PUT default */
TEST(FSIOAttrOracleVersioned, PutReplacesTheParentAndChanges)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  log.push_back(chmod(0600, 40));
  const auto cur = object(log, log.size());
  ASSERT_TRUE(cur);
  EXPECT_EQ(2000u, cur->identity.uid);
  EXPECT_EQ(0600u, cur->identity.mode) << "the chmod not on the current version";
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(1000u, p.attrs.identity.uid);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ("red", p.attrs.user_meta.at("color"));
  EXPECT_EQ("t0", p.attrs.tags);
  EXPECT_EQ(put_default_acl("alice"), p.attrs.acl);
}

/* "as of the replacement", versioned:  the parent version as read at the
 * publish, an S3 ?versionId= change to it after the replacement
 * included */
TEST(FSIOAttrOracleVersioned, ParentReadAtThePublish)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  log.push_back(S3Tagging{"t9", "v1"});
  log.push_back(chmod(0600, 40));
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ("t9", p.attrs.tags);
}

/* sticky:  "A PUT then its DELETE ?versionId=, with no rgw_file change
 * between, leaves it unset:  the displaced version is the parent again" */
TEST(FSIOAttrOracleVersioned, PutThenItsRemovalLeavesUnreplaced)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  log.push_back(RemoveVersion{"v2"});
  log.push_back(chmod(0600, 40));
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(1000u, p.attrs.identity.uid);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
}

/* sticky:  a change while the content is replaced sets it, and it stays
 * when the parent is current again;  the change, written to the version
 * then current, is applied to the parent's at the publish */
TEST(FSIOAttrOracleVersioned, ChangeWhileReplacedIsSticky)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  log.push_back(chmod(0600, 40));
  log.push_back(RemoveVersion{"v2"});
  EXPECT_EQ(0644u, object(log, log.size())->identity.mode)
    << "the chmod reached a version that was not current";
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(put_default_acl("alice"), p.attrs.acl);
}

/* a delete marker current:  the chmod is no-target, kept in the session;
 * the publish counts the content replaced (2026-11-30) */
TEST(FSIOAttrOracleVersioned, MarkerCurrentCountsAsReplaced)
{
  auto log = vbegin();
  log.push_back(S3Delete{30});
  EXPECT_FALSE(object(log, log.size()));
  log.push_back(chmod(0600, 40));
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(1000u, p.attrs.identity.uid);
  EXPECT_EQ(put_default_acl("alice"), p.attrs.acl);
}

/* the marker removed before the publish:  unreplaced (a no-target change
 * sets nothing sticky), the current version's attributes with the
 * no-target change applied */
TEST(FSIOAttrOracleVersioned, NoTargetChangeOnUnreplacedContent)
{
  auto log = vbegin();
  log.push_back(S3Delete{30});
  log.push_back(chmod(0600, 40));
  log.push_back(RemoveVersion{"v2"});
  EXPECT_EQ(0644u, object(log, log.size())->identity.mode);
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(2u, p.attrs.acl.grants.size()) << "the head's ACL, carol's grant";
}

/* the parent version removed (§2.5):  replaced, sticky, its attributes
 * as they were */
TEST(FSIOAttrOracleVersioned, RemovedParentAsItWas)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  log.push_back(RemoveVersion{"v1"});
  log.push_back(RemoveVersion{"v2"});
  EXPECT_FALSE(object(log, log.size()));
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ("red", p.attrs.user_meta.at("color"));
  EXPECT_EQ(1000u, p.attrs.identity.uid);
}

/* the null version:  an object before versioning is enabled is the
 * parent;  a chmod goes to it, and the publish links a new version */
TEST(FSIOAttrOracleVersioned, NullVersionIsTheParent)
{
  Log log{S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	  Join{1, 1, true}, Versioning{}, DataWrite{1, 1, true, 20},
	  chmod(0600, 30)};
  {
    const auto s = fold(log);
    ASSERT_EQ(1u, s.versions.size());
    EXPECT_EQ("null", s.versions[0].id);
    EXPECT_EQ(0600u, s.versions[0].attrs.identity.mode);
  }
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(2u, fold(log).versions.size());
}

/* §4.1, §4.7 rule 6:  a session not yet written builds on the version
 * its writer joined, which a later version replaced;  a writer that
 * rejoins first (a new join) builds on the version current then */
TEST(FSIOAttrOracleVersioned, UnwrittenSessionBuildsOnItsJoinedVersion)
{
  Log log{Versioning{}, S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	  Join{1, 1, true}, bob_put(20), DataWrite{1, 1, true, 30}};
  auto p = publish_last(log, "bob");
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(1000u, p.attrs.identity.uid);
  EXPECT_EQ("red", p.attrs.user_meta.at("color"));
  Log rj{Versioning{}, S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	 Join{1, 1, true}, bob_put(20), Join{2, 1, true},
	 DataWrite{2, 1, true, 30}};
  rj.push_back(Publish{2, "bob", 900});
  auto q = publish(rj, rj.size() - 1);
  EXPECT_FALSE(q.replaced);
  EXPECT_EQ(2000u, q.attrs.identity.uid);
  /* the same writer, its gateway having learned of bob's version before
   * its first write (a GETATTR):  rule 6's rejoin */
  Log rl{Versioning{}, S3Put{"alice", obj(1000, 1000, 0644, "t0", "alice"), 10},
	 Join{1, 1, true}, bob_put(20), Rejoin{1}, DataWrite{1, 1, true, 30}};
  auto r = publish_last(rl, "bob");
  EXPECT_FALSE(r.replaced);
  EXPECT_EQ(2000u, r.attrs.identity.uid);
}

/* another session's publish links a version of another lineage:  the
 * first is replaced, and keeps its parent's attributes */
TEST(FSIOAttrOracleVersioned, AnotherPublishReplaces)
{
  auto log = vbegin();
  log.push_back(Join{2, 2, true});
  log.push_back(DataWrite{2, 2, true, 25});
  log.push_back(Publish{2, "alice", 30});
  log.push_back(chmod(0600, 40));
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
  EXPECT_EQ(3u, fold(log).versions.size());
}

/* another session's publish is a supersede to this one, which never sets
 * the sticky flag (DECISIONS 2026-12-06):  its version removed with no
 * rgw_file change between, the parent is current again, and the publish
 * keeps the ACL S3 shows, carol's grant included */
TEST(FSIOAttrOracleVersioned, AnotherPublishRemovedLeavesUnreplaced)
{
  auto log = vbegin();
  log.push_back(Join{2, 2, true});
  log.push_back(DataWrite{2, 2, true, 25});
  log.push_back(Publish{2, "alice", 30});
  log.push_back(RemoveVersion{"v2"});
  auto p = publish_last(log);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ("READ", p.attrs.acl.grants.at("carol"));
}

/* §4.2:  a publish that lost its epoch to a later link links below the
 * current version, which stays current;  removed, the publish's version
 * is current */
TEST(FSIOAttrOracleVersioned, PublishBelowALaterLink)
{
  auto log = vbegin();		// v1 at epoch 1
  log.push_back(S3Put{"bob", obj(2000, 2000, 0640, "tb", "bob"), 30, 3});
  log.push_back(Publish{1, "alice", 40, 2});
  EXPECT_EQ(2000u, object(log, log.size())->identity.uid)
    << "the later link not current";
  log.push_back(RemoveVersion{"v2"});
  EXPECT_EQ(1000u, object(log, log.size())->identity.uid)
    << "the publish's version not current after the later one's removal";
}

/* §4.2 step 3a:  the attributes computed before the link;  a publish
 * that then loses its epoch links them as computed, a later version's
 * change notwithstanding */
TEST(FSIOAttrOracleVersioned, PublishLinksWhatStep3aComputed)
{
  auto log = vbegin();
  log.push_back(PublishAttrs{1, "alice", 30});
  log.push_back(S3Put{"bob", obj(2000, 2000, 0640, "tb", "bob"), 40, 3});
  log.push_back(chmod(0600, 50));
  log.push_back(Publish{1, "alice", 60, 2});
  auto p = publish(log, log.size() - 1);
  EXPECT_FALSE(p.replaced);
  EXPECT_EQ(0644u, p.attrs.identity.mode);
  EXPECT_EQ(30, *p.attrs.publish_time);
}

/* §3.9:  a versioned change's two calls:  its instance call changes the
 * version, its OLH call the sessions;  one whose OLH call has not landed
 * is not in a publish computed meanwhile */
TEST(FSIOAttrOracleVersioned, ChangeReachesSessionsByItsOlhCall)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  RgwFileChange c = chmod(0600, 40);
  c.apart = true;
  log.push_back(c);
  EXPECT_EQ(0600u, object(log, log.size())->identity.mode);
  {
    auto l = log;
    auto p = publish_last(l);
    EXPECT_TRUE(p.replaced);
    EXPECT_EQ(0644u, p.attrs.identity.mode) << "an OLH call not yet landed";
  }
  log.push_back(SessionsChange{c, "v2"});
  auto p = publish_last(log);
  EXPECT_EQ(0600u, p.attrs.identity.mode);
}

/* §4.2, the link's expectation:  a publish whose step 3a read one
 * version and whose link makes it current over another (that one removed
 * meanwhile) has its attributes computed against the one it displaces */
TEST(FSIOAttrOracleVersioned, LinkCurrentOverAnotherComputesAgain)
{
  auto log = vbegin();				// v1, alice's
  log.push_back(bob_put(20));			// v2, bob's:  current
  log.push_back(Join{2, 2, true});		// joins v2
  log.push_back(DataWrite{2, 2, true, 25});
  PublishAttrs pa{2, "alice", 30};
  pa.named = true;
  pa.displaced = "v2";
  log.push_back(pa);
  log.push_back(RemoveVersion{"v2"});		// v1 current again
  log.push_back(Publish{2, "alice", 40});
  auto p = publish(log, log.size() - 1);
  EXPECT_TRUE(p.replaced) << "v1 is not session 2's parent";
  EXPECT_EQ(put_default_acl("alice"), p.attrs.acl);
}

/* §3.9:  two gateways' changes whose OLH calls land in the other order
 * than their instance calls:  the session's changes end as the version
 * did */
TEST(FSIOAttrOracleVersioned, SessionChangesInInstanceOrder)
{
  auto log = vbegin();
  log.push_back(bob_put(30));
  RgwFileChange chown;
  chown.uid = 0;
  chown.now = 40;
  chown.privileged = true;
  chown.apart = true;
  RgwFileChange m = chmod(04711, 42, true);
  m.apart = true;
  log.push_back(chown);
  log.push_back(m);
  log.push_back(SessionsChange{m, "v2"});
  log.push_back(SessionsChange{chown, "v2"});
  EXPECT_EQ(04711u, object(log, log.size())->identity.mode);
  auto p = publish_last(log);
  EXPECT_EQ(04711u, p.attrs.identity.mode);
}

/* Z3:  a replaced session's live view is the parent version's with its
 * changes, the current version's otherwise */
TEST(FSIOAttrOracleVersioned, LiveView)
{
  auto log = vbegin();
  log.push_back(chmod(0640, 25));
  EXPECT_EQ(0640u, live(fold(log), 1).identity.mode);
  log.push_back(bob_put(30));
  log.push_back(chmod(0600, 40));
  const auto l = live(fold(log), 1);
  EXPECT_EQ(1000u, l.identity.uid);
  EXPECT_EQ(0600u, l.identity.mode);
}

/* a creation at a key with no current version:  its changes no-target,
 * the publish the changes on nothing, the PUT default ACL */
TEST(FSIOAttrOracleVersioned, CreationWithNoVersion)
{
  Log log{Versioning{}, Join{1, 1, true}, DataWrite{1, 1, true, 10}};
  RgwFileChange c = chmod(0600, 20);
  c.uid = 1000;
  c.gid = 1000;
  c.creation = true;
  log.push_back(c);
  auto p = publish_last(log);
  EXPECT_TRUE(p.replaced);
  EXPECT_EQ(Identity(1000, 1000, 0600), p.attrs.identity);
  EXPECT_EQ(put_default_acl("alice"), p.attrs.acl);
}

/* the setuid mask on a versioned publish, as unversioned */
TEST(FSIOAttrOracleVersioned, SetuidMasked)
{
  Log log{Versioning{}, S3Put{"alice", obj(1000, 1000, 04755, "t0", "alice"), 10},
	  Join{1, 1, true}, DataWrite{1, 1, false, 20}};
  EXPECT_EQ(0755u, object(log, log.size())->identity.mode)
    << "the unprivileged write's clear not on the current version";
  auto p = publish_last(log);
  EXPECT_EQ(0755u, p.attrs.identity.mode);
}
