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

TEST(ContentOracle, AnS3WriteEndsTheGenerationAndTheLastPublishWins)
{
  Key k;
  k.ok(S3Put{"one"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "AAA"});
  k.ok(S3Put{"two"});
  k.ok(wopen(B, 1));			// the new generation's shadow
  EXPECT_TRUE(k.reads(B, 1, "two"));
  EXPECT_FALSE(k.reads(B, 1, "AAA"));
  k.ok(Write{B, 0, "B"});
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "Bwo");
  k.ok(Close{A, 1});			// the deferred one, last
  EXPECT_EQ(s3_get(k.s), "AAA");
}

TEST(ContentOracle, ADeletedKeysWriterStillPublishes)
{
  Key k;
  k.ok(S3Put{"x"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 1, "y"});
  k.ok(S3Delete{});
  EXPECT_FALSE(exists(k.s));
  EXPECT_FALSE(apply(k.s, ropen(B, 1)));
  k.ok(Close{A, 1});
  EXPECT_EQ(s3_get(k.s), "xy");
}

TEST(ContentOracle, ASelfCopyEndsTheGenerationKeepingTheContent)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(A, 1));
  k.ok(Write{A, 0, "Z"});
  k.ok(S3CopySelf{});
  k.ok(wopen(B, 1));
  EXPECT_TRUE(k.reads(B, 1, "abc"));	// not A's unpublished write
  EXPECT_FALSE(k.reads(B, 1, "Zbc"));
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

TEST(ContentOracle, ANewOpenOfADeletedNameFailsWhileItsSessionGoesOn)
{
  Key k;
  k.ok(S3Put{"abc"});
  k.ok(wopen(B, 1));
  k.ok(Write{B, 0, "X"});
  k.ok(S3Delete{});
  EXPECT_FALSE(apply(k.s, ropen(A, 2)));	// ENOENT
  EXPECT_FALSE(apply(k.s, wopen(B, 3)));	// on the writer's handle too
  k.ok(Write{B, 1, "Y"});			// the open in progress goes on
  k.ok(Close{B, 1});
  EXPECT_EQ(s3_get(k.s), "XYc");		// and publishes, last wins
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

/* §4.7 rule 8:  after a removal a reader keeps its content until its
 * handle's last open ends, a re-creation by S3 notwithstanding */
TEST(ContentOracle, RemovalPinsReadersUntilTheirLastOpen)
{
  State s;
  ASSERT_TRUE(apply(s, S3Put{"old"}));
  ASSERT_TRUE(apply(s, Open{1, 1, false}));
  ASSERT_TRUE(apply(s, S3Delete{}));
  ASSERT_TRUE(apply(s, Getattr{1}));
  ASSERT_TRUE(apply(s, S3Put{"new"}));
  ASSERT_TRUE(apply(s, Getattr{1}));
  auto e = read(s, 1, 1);
  ASSERT_TRUE(e);
  EXPECT_TRUE(admits(*e, "old"));
  /* its last open ended:  the next open reads the new object */
  ASSERT_TRUE(apply(s, Close{1, 1}));
  ASSERT_TRUE(apply(s, Open{1, 2, false}));
  e = read(s, 1, 2);
  ASSERT_TRUE(e);
  EXPECT_TRUE(admits(*e, "new"));
}

