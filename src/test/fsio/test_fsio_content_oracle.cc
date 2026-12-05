// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* The content oracle against the design's rules, one test per rule
 * (fsio_content_oracle.h) */

#include "fsio_content_oracle.h"

#include <gtest/gtest.h>

using namespace fsio::oracle::content;

namespace {

/* handles:  two working mounts and an observer */
constexpr HandleId A = 1, B = 2, OBS = 3;

struct Key {
  State s;
  void ok(const Event& e) { ASSERT_TRUE(apply(s, e)); }
  bool reads(HandleId h, OpenId o, std::string_view got) const {
    auto e = read(s, h, o);
    return e && admits(*e, got);
  }
  Range size(HandleId h) const { return *getattr(s, h); }
};

Open wopen(HandleId h, OpenId o) { return Open{h, o, true}; }
Open ropen(HandleId h, OpenId o) { return Open{h, o, false}; }

} // anonymous namespace

TEST(ContentOracle, AnOpenOfAnAbsentKeyNeedsCreate)
{
  Key k;
  EXPECT_FALSE(exists(k.s));
  EXPECT_FALSE(apply(k.s, ropen(A, 1)));
  EXPECT_FALSE(apply(k.s, wopen(A, 1)));
  EXPECT_EQ(k.s, State{});
  EXPECT_FALSE(getattr(k.s, OBS));
  k.ok(Open{A, 1, true, true});
  EXPECT_TRUE(exists(k.s));		// a creation exists from its create
  EXPECT_EQ(k.size(OBS), (Range{0, 0}));
  k.ok(ropen(B, 1));			// bound to the creation's shadow
  EXPECT_FALSE(s3_get(k.s));		// S3 sees nothing yet
}

TEST(ContentOracle, ACreationClosedWithNothingWrittenPublishesEmpty)
{
  Key k;
  k.ok(Open{A, 1, true, true});
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "");
  EXPECT_EQ(k.size(OBS), (Range{0, 0}));
}

TEST(ContentOracle, ASessionWithNothingWrittenPublishesNothing)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(A, 1));
  k.ok(S3Put{"zz"});
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "zz");
  /* nor does a deferred creation's */
  Key c;
  c.ok(Open{A, 1, true, true});
  c.ok(S3Put{"p"});
  c.ok(Close{A, 1});
  EXPECT_EQ(s3_get(c.s), "p");
}

TEST(ContentOracle, OneHandleIsExactAmongItsOpens)
{
  Key k;
  k.ok(S3Put{"abcd"});
  k.ok(ropen(A, 1));			// on published content
  k.ok(wopen(A, 2));			// follows to the shadow
  k.ok(Write{A, 2, "XY"});
  k.ok(ropen(A, 3));
  for (OpenId o : {1, 2, 3}) {
    auto e = read(k.s, A, o);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->size, (Range{4, 4}));
    EXPECT_TRUE(admits(*e, "abXY")) << o;
    EXPECT_FALSE(admits(*e, "abcd")) << o;
  }
  EXPECT_EQ(k.size(A), (Range{4, 4}));
}

TEST(ContentOracle, AReaderKeepsWhatItOpened)
{
  Key k;
  k.ok(S3Put{"old"});
  k.ok(ropen(B, 1));
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "new!"});
  k.ok(Close{A, 1});			// published
  EXPECT_EQ(s3_get(k.s), "new!");
  EXPECT_TRUE(k.reads(B, 1, "old"));
  EXPECT_FALSE(k.reads(B, 1, "new!"));
  EXPECT_EQ(k.size(B), (Range{4, 4}));	// GETATTR reads the head
  k.ok(ropen(B, 2));			// close-to-open
  EXPECT_TRUE(k.reads(B, 2, "new!"));
  EXPECT_TRUE(k.reads(B, 1, "new!"));	// one binding:  W12, R6
}

TEST(ContentOracle, AnotherHandlesWritesAreAllowedNotRequired)
{
  Key k;
  k.ok(S3Put{"abcd"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "a"});		// built:  the session both share
  k.ok(wopen(B, 1));
  k.ok(Write{B, 2, "XYZ"});		// extends to 5
  auto e = read(k.s, A, 1);
  ASSERT_TRUE(e);
  EXPECT_EQ(e->size, (Range{4, 5}));
  EXPECT_TRUE(admits(*e, "abcd"));
  EXPECT_TRUE(admits(*e, "abXYZ"));
  EXPECT_TRUE(admits(*e, "abXd"));	// byte by byte, old or new
  EXPECT_FALSE(admits(*e, "abc"));	// shorter than it must see
  EXPECT_FALSE(admits(*e, "abQd"));
  EXPECT_TRUE(k.reads(B, 1, "abXYZ"));	// exact for the writer
  EXPECT_FALSE(k.reads(B, 1, "abcd"));
}

TEST(ContentOracle, ASiblingsTruncateLetsZerosAndAShorterLengthThrough)
{
  Key k;
  k.ok(S3Put{"abcdef"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "a"});		// built:  the session both share
  k.ok(wopen(B, 1));
  k.ok(Truncate{B, 2});
  EXPECT_TRUE(k.reads(A, 1, "abcdef"));
  EXPECT_TRUE(k.reads(A, 1, "ab"));
  EXPECT_TRUE(k.reads(A, 1, std::string("ab\0\0\0\0", 6)));
  EXPECT_TRUE(k.reads(B, 1, "ab"));
  EXPECT_FALSE(k.reads(B, 1, "abcdef"));
  EXPECT_EQ(k.size(OBS), (Range{2, 2}));	// fsio_truncate's exact size
}

TEST(ContentOracle, ThePublishIsEveryWriteInOrder)
{
  Key k;
  k.ok(S3Put{"........"});
  k.ok(wopen(A, 1));
  k.ok(wopen(B, 1));
  k.ok(Write{A, 0, "AAAA"});
  k.ok(Write{B, 2, "BBBB"});
  k.ok(Write{A, 7, "A"});
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "........");	// B still writes
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "AABBBB.A");
}

TEST(ContentOracle, AClosedWritersHandleKeepsItsWritesUntilThePublish)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(A, 1));
  k.ok(wopen(B, 1));
  k.ok(Write{A, 0, "ABCDEF"});
  k.ok(Close{A, 1});			// C8 (b)
  EXPECT_EQ(k.size(A), (Range{6, 6}));
  k.ok(ropen(A, 2));
  EXPECT_TRUE(k.reads(A, 2, "ABCDEF"));
  EXPECT_FALSE(k.reads(A, 2, "abc"));
  /* the head has A's report */
  EXPECT_EQ(k.size(OBS), (Range{6, 6}));
  k.ok(Close{A, 2});
  EXPECT_EQ(k.size(A), (Range{6, 6}));	// still kept, holding no open
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "ABCDEF");
  EXPECT_FALSE(k.s.handles.count(A));	// the publish ended it
}

TEST(ContentOracle, ALookupSeesAWritersSizeAtItsLeave)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(B, 1));
  k.ok(wopen(A, 1));
  k.ok(Write{A, 3, "def"});
  EXPECT_EQ(k.size(OBS), (Range{3, 3}));	// not reported yet
  k.ok(Close{A, 1});
  EXPECT_EQ(k.size(OBS), (Range{6, 6}));
}

/* D6:  an S3 write does not end a session with data written, NFS's one
 * mutable view:  a new open joins it, and its publish replaces the S3
 * write, last writer wins */
TEST(ContentOracle, AnS3WriteDoesNotEndASessionWithDataWritten)
{
  Key k;
  k.ok(S3Put{"one"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "AAA"});
  k.ok(S3Put{"two"});
  EXPECT_EQ(s3_get(k.s), "two");
  k.ok(wopen(B, 1));			// the session, not the new content
  EXPECT_TRUE(k.reads(B, 1, "AAA"));
  EXPECT_FALSE(k.reads(B, 1, "two"));
  k.ok(Write{B, 0, "B"});
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "two");	// A still writes
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "BAA");
}

/* D1, D4:  a writer that has not written moves:  its first write builds
 * from the content then current (live-1k-2m-s3, 2026-12-03) */
TEST(ContentOracle, AnUnwrittenWriterMovesToTheCurrentContent)
{
  Key k;
  k.ok(S3Put{"abcd"});
  k.ok(wopen(A, 1));
  EXPECT_TRUE(k.reads(A, 1, "abcd"));	// what a reader would read
  k.ok(S3Put{"s4"});
  k.ok(Write{A, 2, "wxy"});
  EXPECT_TRUE(k.reads(A, 1, "s4wxy"));
  EXPECT_FALSE(k.reads(A, 1, "abwxy"));
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "s4wxy");
}

/* rule 13:  a write open that has not written reports what it reads,
 * not the head, until its first write moves it (D4;  live-1k-2m-s3,
 * 2026-12-04) */
TEST(ContentOracle, AnUnwrittenWritersGetattrIsWhatItReads)
{
  Key k;
  k.ok(S3Put{"abcd"});
  k.ok(wopen(A, 1));
  k.ok(S3Put{"s4"});
  EXPECT_EQ(k.size(A), (Range{4, 4}));
  EXPECT_EQ(k.size(OBS), (Range{2, 2}));
  k.ok(Write{A, 2, "x"});
  EXPECT_EQ(k.size(A), (Range{3, 3}));
}

/* rule 6 (2026-12-05):  a read open beside a write open that has not
 * written moves the handle's one binding, the writer's included, to the
 * view a new open joins;  so does a GETATTR's re-read of the head;  a
 * second write open shares it, and the first write builds from it.
 * Overturns W12's "a read open beside an unwritten writer shares its
 * binding" (live-1k-2m-s3, 2026-12-04) */
TEST(ContentOracle, AReadOpenBesideAnUnwrittenWriterMovesItToTheView)
{
  Key k;
  k.ok(S3Put{"abcde"});
  k.ok(wopen(A, 1));
  k.ok(S3Put{"s1"});
  EXPECT_TRUE(k.reads(A, 1, "abcde"));	// the gateway has not learned
  k.ok(ropen(A, 2));
  EXPECT_TRUE(k.reads(A, 2, "s1"));
  EXPECT_TRUE(k.reads(A, 1, "s1"));
  EXPECT_EQ(k.size(A), (Range{2, 2}));
  k.ok(S3Put{"t22"});
  k.ok(Getattr{A});			// rule 7, its writer not written
  EXPECT_TRUE(k.reads(A, 2, "t22"));
  EXPECT_TRUE(k.reads(A, 1, "t22"));
  k.ok(wopen(A, 3));			// a second write open shares it
  EXPECT_TRUE(k.reads(A, 3, "t22"));
  k.ok(Write{A, 0, "X"});		// the first write builds from it
  EXPECT_TRUE(k.reads(A, 2, "X22"));
  k.ok(Close{A, 1});
  k.ok(Close{A, 3});
  EXPECT_EQ(s3_get(k.s), "X22");
}

/* rule 6:  a write open that has written never moves:  its handle reads
 * its session whatever a GETATTR's re-read shows (D6) */
TEST(ContentOracle, AWrittenWriterStaysAtAGetattr)
{
  Key k;
  k.ok(S3Put{"abcd"});
  k.ok(wopen(A, 1));
  k.ok(ropen(A, 2));
  k.ok(Write{A, 0, "X"});
  k.ok(S3Put{"zz"});
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "Xbcd"));
  EXPECT_TRUE(k.reads(A, 2, "Xbcd"));
}

/* D4:  a new read open joins the session with data written */
TEST(ContentOracle, ANewReadOpenJoinsASessionWithDataWritten)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "X"});
  k.ok(ropen(B, 1));
  EXPECT_TRUE(k.reads(B, 1, "Xbc"));
  EXPECT_FALSE(k.reads(B, 1, "abc"));
}

/* D6, G9:  nor does a DELETE:  the session is the removed name's content,
 * which a new open joins */
TEST(ContentOracle, ADeleteDoesNotEndASessionWithDataWritten)
{
  Key k;
  k.ok(S3Put{"x"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 1, "y"});
  k.ok(S3Delete{});
  EXPECT_FALSE(s3_get(k.s));
  EXPECT_TRUE(exists(k.s));
  k.ok(ropen(B, 1));
  EXPECT_TRUE(k.reads(B, 1, "xy"));
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "xy");
}

/* D6:  after a removal with no session, a writer's first write builds
 * from what it read, and its session becomes the name's view */
TEST(ContentOracle, AWriterAfterARemovalBuildsFromWhatItRead)
{
  Key k;
  k.ok(S3Put{"x"});
  k.ok(wopen(A, 1));
  k.ok(S3Delete{});
  EXPECT_FALSE(exists(k.s));
  k.ok(Write{A, 1, "y"});
  EXPECT_TRUE(k.reads(A, 1, "xy"));
  EXPECT_TRUE(exists(k.s));
  k.ok(ropen(B, 1));
  EXPECT_TRUE(k.reads(B, 1, "xy"));
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "xy");
}

/* a copy onto itself ends the generation keeping the content;  a writer
 * that has not written moves to it, a session with data written carries
 * (D6) */
TEST(ContentOracle, ASelfCopyEndsTheGenerationKeepingTheContent)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(A, 1));
  k.ok(S3CopySelf{});
  k.ok(wopen(B, 1));
  EXPECT_TRUE(k.reads(B, 1, "abc"));
  k.ok(Write{A, 0, "Z"});
  EXPECT_TRUE(k.reads(A, 1, "Zbc"));
  k.ok(S3CopySelf{});
  k.ok(ropen(OBS, 1));
  EXPECT_TRUE(k.reads(OBS, 1, "Zbc"));	// the session carried
}

TEST(ContentOracle, ATruncateWithNoOpenPublishes)
{
  Key k;
  k.ok(S3Put{"abcdef"});
  k.ok(Truncate{A, 3});
  EXPECT_EQ(s3_get(k.s), "abc");
  k.ok(Truncate{A, 5});
  EXPECT_EQ(s3_get(k.s), std::string("abc\0\0", 5));
  EXPECT_FALSE(k.s.handles.count(A));
  /* while another writes, it joins that session and leaves it */
  k.ok(wopen(B, 1));
  k.ok(Write{B, 0, "a"});
  k.ok(Truncate{A, 1});
  EXPECT_EQ(s3_get(k.s), std::string("abc\0\0", 5));
  EXPECT_EQ(k.size(A), (Range{1, 1}));	// kept
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "a");
}

TEST(ContentOracle, AnOTruncOpenTruncates)
{
  Key k;
  k.ok(S3Put{"abcdef"});
  k.ok(Open{A, 1, true, false, true});
  EXPECT_TRUE(k.reads(A, 1, ""));
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "");
}

TEST(ContentOracle, AWriteOrCloseWithNoOpenCannotHappen)
{
  Key k;
  k.ok(S3Put{"a"});
  EXPECT_FALSE(apply(k.s, Write{A, 0, "x"}));
  EXPECT_FALSE(apply(k.s, Close{A, 1}));
  k.ok(ropen(A, 1));
  EXPECT_FALSE(apply(k.s, Write{A, 0, "x"}));
  EXPECT_FALSE(apply(k.s, ropen(A, 1)));	// an open id in use
}

TEST(ContentOracle, ExplainNamesTheFirstDisagreement)
{
  Expect e{{3, 3}, "abc", {}};
  EXPECT_EQ(explain(e, "abc"), "admitted");
  EXPECT_EQ(explain(e, "ab"), "length 2, expected 3..3");
  EXPECT_EQ(explain(e, "aXc"), "byte 1 is 88, expected 98");
}

TEST(ContentOracle, AHandlesReadersFollowEachNewSession)
{
  Key k;
  k.ok(S3Put{"abcdefgh"});
  k.ok(ropen(A, 1));
  k.ok(Truncate{A, 4});			// a session:  the reader follows
  EXPECT_TRUE(k.reads(A, 1, "abcd"));
  k.ok(Truncate{A, 2});			// another:  it follows again
  EXPECT_TRUE(k.reads(A, 1, "ab"));
  EXPECT_FALSE(k.reads(A, 1, "abcd"));
}

TEST(ContentOracle, AReaderOfADeletedNameReportsWhatItReads)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(ropen(A, 1));
  k.ok(S3Delete{});
  EXPECT_FALSE(exists(k.s));		// a new open fails, a lookup too
  EXPECT_FALSE(apply(k.s, ropen(B, 2)));	// §3.1 step 1:  ENOENT
  EXPECT_EQ(k.size(A), (Range{3, 3}));	// its open still reads it
  EXPECT_TRUE(k.reads(A, 1, "abc"));
  k.ok(Close{A, 1});
  EXPECT_FALSE(getattr(k.s, A));	// the last open gone:  so is it
}

/* a removal with only an unwritten writer:  the name is gone for new
 * opens (§3.1 step 1);  the writer's open goes on, and its first write
 * makes the name again (D6) */
TEST(ContentOracle, ANewOpenOfADeletedNameFailsWhileAWriterHasNotWritten)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(B, 1));
  k.ok(S3Delete{});
  EXPECT_FALSE(apply(k.s, ropen(A, 2)));	// ENOENT
  EXPECT_FALSE(apply(k.s, wopen(B, 3)));	// on the writer's handle too
  k.ok(Write{B, 0, "X"});			// the open in progress goes on
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "Xbc");
}

TEST(ContentOracle, AGetattrMovesAReaderToReplacedContent)
{
  Key k;
  k.ok(S3Put{"old"});
  k.ok(ropen(A, 1));
  k.ok(S3Put{"newer"});
  EXPECT_TRUE(k.reads(A, 1, "old"));		// not yet learned
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "newer"));	// rebound at its next READ
  k.ok(S3Delete{});
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "newer"));	// a removal:  it keeps its own
}

TEST(ContentOracle, AGetattrFollowsAnotherGatewaysLiveSession)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(ropen(A, 1));
  k.ok(wopen(B, 1));
  k.ok(Write{B, 3, "def"});
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "abc"));		// nothing reported yet
  k.ok(wopen(B, 2));
  k.ok(Close{B, 2});
  k.ok(Truncate{B, 6});			// reported:  the head shows it
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "abcdef"));	// followed
  k.ok(Close{B, 1});			// published
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "abcdef"));
}

/* §4.7 rule 8, D2:  after a removal a reader keeps its content until the
 * name is re-created, when it moves to the new object at its next READ
 * once the gateway learns of it */
TEST(ContentOracle, RemovalPinsReadersUntilARecreation)
{
  State s;
  ASSERT_TRUE(apply(s, S3Put{"old"}));
  ASSERT_TRUE(apply(s, Open{1, 1, false}));
  ASSERT_TRUE(apply(s, S3Delete{}));
  ASSERT_TRUE(apply(s, Getattr{1}));
  auto e = read(s, 1, 1);
  ASSERT_TRUE(e);
  EXPECT_TRUE(admits(*e, "old"));		// pinned
  ASSERT_TRUE(apply(s, S3Put{"new"}));
  e = read(s, 1, 1);
  ASSERT_TRUE(e);
  EXPECT_TRUE(admits(*e, "old"));		// not yet learned
  ASSERT_TRUE(apply(s, Getattr{1}));
  e = read(s, 1, 1);
  ASSERT_TRUE(e);
  EXPECT_TRUE(admits(*e, "new"));		// moved
  EXPECT_FALSE(admits(*e, "old"));
}

/* G9 (D3, D4):  a create of a removed name while the handle reads the
 * removed content:  the readers keep it, the writer writes the new file;
 * once it is published the readers move at their next READ (D2) */
TEST(ContentOracle, ACreationBesideReadersOfARemovedName)
{
  Key k;
  k.ok(S3Put{"AAAA"});
  k.ok(ropen(A, 1));
  k.ok(S3Delete{});
  k.ok(Open{A, 2, true, true});		// a create
  k.ok(Write{A, 0, "BB"});
  EXPECT_TRUE(k.reads(A, 1, "AAAA"));
  EXPECT_TRUE(k.reads(A, 2, "BB"));
  k.ok(Close{A, 2});
  EXPECT_EQ(s3_get(k.s), "BB");
  EXPECT_TRUE(k.reads(A, 1, "AAAA"));		// not yet learned
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "BB"));		// moved
}

/* D2 refined:  readers of removed content also move when a session with
 * data written becomes the view */
TEST(ContentOracle, RemovedReadersFollowASessionThatBecomesTheView)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(ropen(A, 1));
  k.ok(wopen(B, 1));
  k.ok(S3Delete{});
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "abc"));		// pinned
  k.ok(Write{B, 0, "X"});			// builds from what it read
  k.ok(Truncate{B, 3});			// reported:  the head shows it
  k.ok(Getattr{A});
  EXPECT_TRUE(k.reads(A, 1, "Xbc"));		// followed
}


/* S1 (a):  constructing a shadow binds every writer of the generation;
 * another gateway's write open that has not written moves to it, and the
 * publish waits for its close */
TEST(ContentOracle, AConstructionBindsAnotherHandlesUnwrittenWriter)
{
  Key k;
  k.ok(S3Put{"seed1"});
  k.ok(wopen(B, 1));
  k.ok(Truncate{A, 7});
  EXPECT_EQ(s3_get(k.s), "seed1");		// B is still a writer
  EXPECT_TRUE(k.reads(B, 1, std::string("seed1\0\0", 7)));
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), std::string("seed1\0\0", 7));
}

/* a write open joins the current shadow as a writer (§3.1) */
TEST(ContentOracle, AWriteOpenJoinsTheCurrentSession)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "X"});
  k.ok(wopen(B, 1));
  EXPECT_TRUE(k.reads(B, 1, "Xbc"));
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "abc");		// B is still a writer
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "Xbc");
}

/* S1 (a) binds the generation's writers only:  one on content an S3 PUT
 * replaced stays there (until its GETATTR, rule 6) */
TEST(ContentOracle, AConstructionLeavesAnEarlierGenerationsWriter)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(B, 1));
  k.ok(S3Put{"def"});
  k.ok(Truncate{A, 1});
  EXPECT_EQ(s3_get(k.s), "d");
  EXPECT_TRUE(k.reads(B, 1, "abc"));
}
