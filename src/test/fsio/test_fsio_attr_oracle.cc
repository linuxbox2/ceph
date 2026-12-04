// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The attribute oracle against FSIO on RADOS's attribute tables (design
 * §3.5):  one test per cell of "At the publish" and "What the other
 * writers do", RADOS, unversioned, the setid rules of §4.6, and the times
 * GETATTR shows (§4.6 Times).  Each test names its cell or rule.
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
