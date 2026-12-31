// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* Regression tests for the FSIO head transitions (cls_rgw_fsio.cc), one
 * per settled finding of docs/FSIO_RADOS_ADVERSARIAL_REVIEW.md;  each
 * drives the finding's sequence and asserts what its fix guarantees. */

#include "cls/rgw/cls_rgw_fsio.h"
#include "cls/rgw/cls_rgw_fsio_ops.h"

#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

namespace fsio = cls_rgw_fsio;
using state = cls_rgw_fsio_cs_state;

namespace {

/* incarnations, and their handles (design §2.7, Z4):  each gateway's
 * handle 1;  the expirer's handle 0 */
constexpr uint64_t I1 = 1, I2 = 2, I3 = 3, IX = 100;
constexpr cls_rgw_fsio_handle GW1{I1, 1}, GW2{I2, 1}, GW3{I3, 1},
  EXPIRER{IX, 0};

/* each sequenced call's sequence number (Z22):  increasing across the
 * file, so increasing for every handle */
uint64_t next_seq()
{
  static uint64_t seq = 0;
  return ++seq;
}

cls_rgw_fsio_head head(const std::string& manifest)
{
  cls_rgw_fsio_head h;
  h.exists = true;
  h.id_tag = "t0";
  h.lineage_tag = "l0";			// as load_head() reads RGW's tail tag
  h.manifest.append(manifest);
  return h;
}

/* §4.1:  a writer's join, then its first data write's fsio_construct when
 * the join bound it to no shadow;  `out` as the join gave it before the
 * split, the shadow and whether this call built it.  For the tests
 * written for construction at the join */
int join_and_construct(cls_rgw_fsio_head& h, fsio::join_in in,
		       fsio::join_out& out, cls_rgw_fsio_effects& fx)
{
  int r = fsio::join(h, in, out, fx);
  if (r < 0 || !in.writer || out.already_applied) {
    return r;
  }
  const auto* e = h.hdr ? h.hdr->find(out.bound) : nullptr;
  if (e && e->is_shadow()) {
    return r;
  }
  fsio::construct_out co;
  r = fsio::construct(h, {in.caller, next_seq(), out.bound, in.expired,
			  in.head_data}, co, fx);
  if (r < 0) {
    return r;
  }
  out.bound = co.bound;
  out.construct = co.construct;
  out.state = co.state;
  out.others = co.others;
  out.last_run = co.last_run;
  return 0;
}

/* a writer's join and first data write, which construct a shadow, then
 * fsio_ready */
cls_rgw_fsio_id construct(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc)
{
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, join_and_construct(h, {inc, next_seq(), true, 1, 10, {}}, out,
				  fx));
  EXPECT_TRUE(out.construct);
  EXPECT_EQ(0, fsio::ready(h, inc, out.bound, {{0, 0}}));
  return out.bound;
}

/* joining as reader, bound to the published chunk set */
cls_rgw_fsio_id join_reader(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc,
			    const std::string& instance = {})
{
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::join(h, {inc, next_seq(), false, 1, 10, {}, instance}, out, fx));
  return out.bound;
}

/* the last writer gives up its write open:  the shadow goes publishing */
void leave_writer(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc,
		  const cls_rgw_fsio_id& cs)
{
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::leave(h, inc, next_seq(), cs, true, {}, out, fx));
  EXPECT_TRUE(out.publishing);
}

int publish(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc, const cls_rgw_fsio_id& cs,
	    uint64_t r = 1000,
	    std::optional<std::string> expected = std::nullopt)
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.r = cls_rgw_fsio_id{r, 0};
  in.caller = inc;
  in.shadow = cs;
  if (expected) {
    in.expected_tags.emplace().append(*expected);
  }
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  return fsio::replace_head(h, in, out, fx);
}

/* a writer's join and first data write construct a new shadow:
 * cur_shadow is clear */
cls_rgw_fsio_id join_writer_constructs(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc)
{
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, join_and_construct(h, {inc, next_seq(), true, 1, 10, {}}, out,
				  fx));
  EXPECT_TRUE(out.construct);
  return out.bound;
}

/* an S3 DELETE, the head left tracking-only as the op leaves it */
int remove(cls_rgw_fsio_head& h, uint64_t r = 3000)
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::DELETE;
  in.r = cls_rgw_fsio_id{r, 0};
  in.expected_id_tag = h.id_tag;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  const int rc = fsio::replace_head(h, in, out, fx);
  h.id_tag.clear();
  return rc;
}

/* an NFS unlink:  the same removal, which also hides the name (D6
 * amended) */
int nfs_unlink(cls_rgw_fsio_head& h, uint64_t r = 3000)
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::UNLINK;
  in.r = cls_rgw_fsio_id{r, 0};
  in.expected_id_tag = h.id_tag;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  const int rc = fsio::replace_head(h, in, out, fx);
  h.id_tag.clear();
  return rc;
}

int supersede(cls_rgw_fsio_head& h, uint64_t r = 2000)
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::SUPERSEDE;
  in.r = cls_rgw_fsio_id{r, 0};
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  return fsio::replace_head(h, in, out, fx);
}

} // anonymous namespace

/* W4:  after a deferred generation's publish, the published chunk set is
 * the entry at HEAD, whatever its history:  a new reader binds to it,
 * not to a second entry, and its readers can follow the next current
 * shadow (design §2.2).  No check id:  the fix removed generation ids,
 * the structure the defect needed, so there is no guard to skip. */
TEST(cls_rgw_fsio, W4_deferred_publish_keeps_one_published_entry)
{
  auto h = head("C0");
  auto s1 = construct(h, GW1);
  auto c0 = join_reader(h, GW1);
  ASSERT_EQ(0, fsio::rebind(h, GW1, next_seq(), c0, s1, 1));   // GW1's reader follows
  leave_writer(h, GW1, s1);                        // s1 publishing
  ASSERT_EQ(0, supersede(h));                      // an S3 PUT:  s1 deferred
  ASSERT_EQ(0, publish(h, GW1, s1));               // deferred publish
  EXPECT_EQ(s1, join_reader(h, GW2));              // binds to s1 at HEAD
  int at_head = 0;
  for (const auto& e : h.hdr->chunk_sets) {
    at_head += e.manifest_at == cls_rgw_fsio_manifest_at::HEAD;
  }
  EXPECT_EQ(1, at_head);
  /* the next current shadow is followable from s1 (rebind's half) */
  auto s2 = construct(h, GW2);
  EXPECT_EQ(0, fsio::rebind(h, GW1, next_seq(), s1, s2, 1));
}

/* §3.5, C1, A.1:  an unversioned publish keeps the head's tags when the
 * session's content is unreplaced, else the parent object's as of the
 * replacement:  after a DELETE the deleted object's, after a racing PUT
 * not the racer's;  with expected tags that differ from those it returns
 * ECANCELED and changes nothing */
TEST(cls_rgw_fsio, C1_publish_keeps_the_tags_it_was_given_to_expect)
{
  {
    auto h = head("C0");
    h.tags.append("tagA");
    auto s = construct(h, GW1);
    leave_writer(h, GW1, s);
    const auto before = h;
    EXPECT_EQ(-ECANCELED, publish(h, GW1, s, 1000, "tagB"));
    ceph::buffer::list a, b;
    encode(before, a);
    encode(h, b);
    EXPECT_TRUE(a.contents_equal(b)) << "a canceled publish changed the head";
    ASSERT_EQ(0, publish(h, GW1, s, 1000, "tagA"));
    EXPECT_EQ("tagA", h.tags.to_str());
  }
  {
    auto h = head("C0");             // no tags:  absent matches empty
    auto s = construct(h, GW1);
    leave_writer(h, GW1, s);
    ASSERT_EQ(0, publish(h, GW1, s, 1000, ""));
    EXPECT_EQ(0u, h.tags.length());
  }
  {
    auto h = head("C0");             // deleted:  the deleted object's
    h.tags.append("tagA");
    auto s = construct(h, GW1);
    fsio::replace_in in;
    in.mode = fsio::replace_mode::DELETE;
    in.r = cls_rgw_fsio_id{3000, 0};
    in.expected_id_tag = h.id_tag;
    fsio::replace_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
    h.id_tag.clear();
    EXPECT_EQ(0u, h.tags.length());
    leave_writer(h, GW1, s);
    EXPECT_EQ(-ECANCELED, publish(h, GW1, s, 1000, ""))
      << "the tracking-only head's none are not the deleted object's";
    ASSERT_EQ(0, publish(h, GW1, s, 1000, "tagA"));
    EXPECT_EQ("tagA", h.tags.to_str());
  }
  {
    auto h = head("C0");             // a racing PUT:  not the racer's
    h.tags.append("tagA");
    auto s = construct(h, GW1);
    ASSERT_EQ(0, supersede(h));
    h.id_tag = "t1";
    h.lineage_tag = "l1";
    h.tags.append("tagR");
    leave_writer(h, GW1, s);
    EXPECT_EQ(-ECANCELED, publish(h, GW1, s, 1000, "tagR"));
    ASSERT_EQ(0, publish(h, GW1, s, 1000, "tagA"));
    EXPECT_EQ("tagA", h.tags.to_str());
  }
  {
    auto h = head("C0");             // no expected tags:  no check
    h.tags.append("tagA");
    auto s = construct(h, GW1);
    leave_writer(h, GW1, s);
    ASSERT_EQ(0, publish(h, GW1, s, 1000));
    EXPECT_EQ("tagA", h.tags.to_str());
  }
}

/* §3.4, §4.2, 8j:  the hand-off of a released shadow:  the last writer's
 * open goes without freezing, uncompleted_publish set, the shadow ready
 * as cur_shadow;  a writer's join clears it;  with another writer
 * remaining, nothing is set */
TEST(cls_rgw_fsio, J8_handoff_leaves_an_uncompleted_publish)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  leave_writer(h, GW1, s);                       // publishing
  ASSERT_EQ(0, fsio::publish_release(h, GW1, s));
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, out, fx, nullptr,
			   true));
  EXPECT_FALSE(out.publishing);
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::READY, e->state);
  EXPECT_TRUE(e->uncompleted_publish);
  EXPECT_EQ(0u, h.bound(s).writers);
  EXPECT_EQ(std::optional(s), h.hdr->cur_shadow);
  /* a writer joining binds it and clears the field:  its close publishes */
  fsio::join_out jo;
  cls_rgw_fsio_effects jfx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo, jfx));
  EXPECT_EQ(s, jo.bound);
  EXPECT_FALSE(h.hdr->find(s)->uncompleted_publish);
  leave_writer(h, GW2, s);
  ASSERT_EQ(0, publish(h, GW2, s));
}

TEST(cls_rgw_fsio, J8_handoff_with_another_writer_sets_nothing)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  fsio::join_out jo;
  cls_rgw_fsio_effects jfx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo, jfx));
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, out, fx, nullptr,
			   true));
  EXPECT_FALSE(h.hdr->find(s)->uncompleted_publish);
  EXPECT_EQ(1u, h.bound(s).writers);
}

/* §4.3a 1.6a, rule 4:  a hand-off waits while a finalize moves its
 * writer, as a close does;  then the shadow it passes is not the one its writer
 * is on:  CONFLICT, and again with that one, its hint added (2026-12-29) */
TEST(cls_rgw_fsio, J8_handoff_of_a_writer_a_finalize_moved)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo, fx));
  fsio::expired_t dead;
  dead.add_declared(I2);
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, dead, to));
  auto handoff = [&](const cls_rgw_fsio_id& cs) {
    fsio::leave_out out;
    return fsio::leave(h, GW1, next_seq(), cs, true, {}, out, fx, nullptr, true);
  };
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, handoff(s));
  bool publish = false;
  std::optional<cls_rgw_fsio_id> drained;
  ASSERT_EQ(0, fsio::finalize_done(h, EXPIRER, to, publish, drained, fx));
  ASSERT_FALSE(publish);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, handoff(s));
  EXPECT_FALSE(h.hdr->find(to)->uncompleted_publish);
  ASSERT_EQ(0, handoff(to));
  EXPECT_TRUE(h.hdr->find(to)->uncompleted_publish);
}

/* §4.1, C8 (b):  a kept leave whose count went with the publish settles what
 * its lazy expiry of a dead gateway's reader left, and reports the drain
 * (2026-12-29) */
TEST(cls_rgw_fsio, kept_leave_settles_what_it_expires)
{
  auto h = head("C0");
  const auto old = join_reader(h, GW3);
  const auto s = construct(h, GW1);
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo, fx));
  join_reader(h, GW1);			// its record outlives the publish
  fsio::leave_out l1;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, l1, fx));
  ASSERT_TRUE(l1.kept);
  leave_writer(h, GW2, s);
  ASSERT_EQ(0, publish(h, GW2, s));
  ASSERT_EQ(state::RETIRED, h.hdr->find(old)->state);
  fsio::expired_t dead;
  dead.add_declared(I3);
  fsio::leave_out out;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, false, dead, out, fx, nullptr,
			   false, false, true));
  EXPECT_EQ(std::optional(old), out.drained);
}

/* §3.4, §3.5 item 4, 8h:  a discard leave, a close refused by policy */
fsio::leave_out discard(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc,
			const cls_rgw_fsio_id& cs, int expect = 0,
			uint64_t seq = 0)
{
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(expect, fsio::leave(h, inc, seq ? seq : next_seq(), cs, true, {},
				out, fx, nullptr, false, true));
  return out;
}

/* the last writer's, nothing else bound:  retired and drained at once,
 * gone at fsio_forget;  the next writer constructs from the published */
TEST(cls_rgw_fsio, H8_discard_retires_and_drains)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  const auto out = discard(h, GW1, s);
  EXPECT_FALSE(out.publishing);
  EXPECT_EQ(std::optional(s), out.drained);
  ASSERT_TRUE(h.hdr);
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::RETIRED, e->state);
  EXPECT_TRUE(e->drained);
  EXPECT_FALSE(h.hdr->cur_shadow);
  cls_rgw_fsio_effects fx;
  std::optional<cls_rgw_fsio_id> next;
  ASSERT_EQ(0, fsio::forget(h, s, fx, &next));
  EXPECT_TRUE(!h.hdr || !h.hdr->find(s));
  /* the header went with the entry, so the join's own nonce names the
   * new shadow:  a gateway's is random (§6.8) */
  fsio::join_out jo;
  cls_rgw_fsio_effects jfx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 2, 10, {}}, jo, jfx));
  EXPECT_TRUE(jo.construct);
  EXPECT_NE(s, jo.bound);
}

/* a follower bound:  retired, not drained, until the follower leaves */
TEST(cls_rgw_fsio, H8_discard_with_a_follower)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  auto c0 = join_reader(h, GW2);
  ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, s, 1));
  const auto out = discard(h, GW1, s);
  EXPECT_FALSE(out.drained);
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::RETIRED, e->state);
  EXPECT_FALSE(e->drained);
  EXPECT_FALSE(h.hdr->cur_shadow);
  fsio::leave_out lo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), s, false, {}, lo, fx));
  EXPECT_EQ(std::optional(s), lo.drained);
}

/* another writer bound:  an ordinary leave;  the shadow stays theirs,
 * and their leave freezes it */
TEST(cls_rgw_fsio, H8_discard_with_another_writer)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  fsio::join_out jo;
  cls_rgw_fsio_effects jfx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo, jfx));
  ASSERT_EQ(s, jo.bound);
  const auto out = discard(h, GW1, s);
  EXPECT_FALSE(out.drained);
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::READY, e->state);
  EXPECT_EQ(std::optional(s), h.hdr->cur_shadow);
  EXPECT_EQ(1u, h.bound(s).writers);
  leave_writer(h, GW2, s);
  EXPECT_EQ(0, publish(h, GW2, s));
}

/* a publishing shadow is not discarded:  what publishes it publishes what
 * was checked;  a resend of an applied discard is already applied */
TEST(cls_rgw_fsio, H8_discard_of_publishing_fails_and_resend_applies_once)
{
  {
    auto h = head("C0");
    auto s = construct(h, GW1);
    leave_writer(h, GW1, s);
    discard(h, GW1, s, -EINVAL);
    EXPECT_EQ(state::PUBLISHING, h.hdr->find(s)->state);
  }
  {
    /* GW1's reader keeps its handle record, and with it the sequence
     * number a resend is answered from (§3) */
    auto h = head("C0");
    auto s = construct(h, GW1);
    join_reader(h, GW1);
    auto c0 = join_reader(h, GW2);
    ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, s, 1));
    const auto seq = next_seq();
    discard(h, GW1, s, 0, seq);
    const auto again = discard(h, GW1, s, 0, seq);
    EXPECT_TRUE(again.already_applied);
    EXPECT_EQ(state::RETIRED, h.hdr->find(s)->state);
  }
}

/* §3.8, 8j:  the expirer takes an uncompleted publish, which it then
 * publishes;  not while a writer is bound */
TEST(cls_rgw_fsio, J8_expirer_takes_an_uncompleted_publish)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, fsio::publish_release(h, GW1, s));
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, out, fx, nullptr,
			   true));
  auto busy = h;
  fsio::join_out jo;
  cls_rgw_fsio_effects jfx;
  ASSERT_EQ(0, join_and_construct(busy, {GW2, next_seq(), true, 1, 10, {}}, jo, jfx));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::take_uncompleted(busy, EXPIRER, s));
  ASSERT_EQ(0, fsio::take_uncompleted(h, EXPIRER, s));
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e && e->publishing);
  EXPECT_EQ(state::PUBLISHING, e->state);
  EXPECT_EQ(EXPIRER, e->publishing->publisher);
  ASSERT_EQ(0, publish(h, EXPIRER, s));
  EXPECT_FALSE(h.hdr && h.hdr->find(s) && h.hdr->find(s)->uncompleted_publish);
}

/* §3.1 step 0, Z24:  a writer's create-open of an absent name */
int create_join(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc,
		fsio::create_mode mode, fsio::join_out& out,
		cls_rgw_fsio_effects& fx, bool writer = true)
{
  fsio::join_in in{inc, next_seq(), writer, 1, 10, {}};
  in.create = mode;
  return fsio::join(h, in, out, fx);
}

/* §3.1 steps 0 and 1, Z24:  only a writer's create makes a head;  it is
 * a tracking-only head marked created, whose shadow is constructed with
 * nothing cloned;  the name exists from its create (2026-11-25):  any
 * open joins it, a reader bound to its shadow, but an exclusive create */
TEST(cls_rgw_fsio, Z24_create_makes_a_created_head)
{
  cls_rgw_fsio_head h;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-ENOENT, create_join(h, GW1, fsio::create_mode::NONE, out, fx));
  EXPECT_EQ(-ENOENT, create_join(h, GW1, fsio::create_mode::UNCHECKED, out,
				 fx, false));               // a reader never creates
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
  EXPECT_TRUE(h.exists);
  EXPECT_TRUE(h.tracking_only());
  ASSERT_TRUE(h.hdr);
  EXPECT_TRUE(h.hdr->created);
  EXPECT_TRUE(out.construct);
  EXPECT_TRUE(fx.clones.empty()) << "a created head has nothing to clone";
  EXPECT_FALSE(fx.remove_head) << "the head it made, removed";
  const auto s = out.bound;
  /* while it is constructing, a second writer waits, and a reader */
  fsio::join_out o2;
  cls_rgw_fsio_effects fx2;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    create_join(h, GW2, fsio::create_mode::UNCHECKED, o2, fx2));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    create_join(h, GW2, fsio::create_mode::NONE, o2, fx2, false));
  ASSERT_EQ(0, fsio::ready(h, GW1, s, {}));
  EXPECT_EQ(-EEXIST, create_join(h, GW2, fsio::create_mode::EXCLUSIVE, o2, fx2));
  {
    fsio::join_out r;
    cls_rgw_fsio_effects rfx;
    ASSERT_EQ(0, create_join(h, GW3, fsio::create_mode::NONE, r, rfx, false));
    EXPECT_EQ(s, r.bound) << "a reader of a name being created binds its shadow";
    EXPECT_FALSE(r.construct);
    EXPECT_EQ(1u, h.counts(GW3, s).readers);
  }
  {
    fsio::join_out w;
    cls_rgw_fsio_effects wfx;
    ASSERT_EQ(0, create_join(h, GW3, fsio::create_mode::NONE, w, wfx));
    EXPECT_EQ(s, w.bound) << "a plain write open joins the creation";
    EXPECT_FALSE(w.construct);
  }
  ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::UNCHECKED, o2, fx2));
  EXPECT_EQ(s, o2.bound) << "two creators meet on one file";
  EXPECT_FALSE(o2.construct);
}

/* §3.1 step 0:  an S3 object fails an exclusive create;  an unchecked
 * one joins it as an ordinary writer, whose first data write clones its
 * head (§4.1) */
TEST(cls_rgw_fsio, Z24_create_of_an_s3_object)
{
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-EEXIST, create_join(h, GW1, fsio::create_mode::EXCLUSIVE, out, fx));
  EXPECT_FALSE(h.hdr && h.hdr->created);
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
  EXPECT_FALSE(h.hdr->created);
  EXPECT_FALSE(out.construct);
  EXPECT_TRUE(fx.clones.empty());
  fsio::construct_out co;
  ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), out.bound, {}}, co, fx));
  EXPECT_TRUE(co.construct);
  EXPECT_EQ(1u, fx.clones.size());
}

/* 2026-11-25:  a reader of a name being created stays bound across its
 * publish, as any follower does, and a reader after an S3 PUT over it
 * binds the PUT's content, never the superseded shadow (§3.1, §3.6) */
TEST(cls_rgw_fsio, Z24_reader_of_a_created_name)
{
  {
    cls_rgw_fsio_head h;
    fsio::join_out out, r;
    cls_rgw_fsio_effects fx, rfx;
    ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
    const auto s = out.bound;
    ASSERT_EQ(0, fsio::ready(h, GW1, s, {}));
    ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::NONE, r, rfx, false));
    ASSERT_EQ(s, r.bound);
    leave_writer(h, GW1, s);
    ASSERT_EQ(0, publish(h, GW1, s));
    EXPECT_FALSE(h.hdr->created);
    const auto* e = h.hdr->find(s);
    ASSERT_TRUE(e);
    EXPECT_EQ(state::PUBLISHED, e->state);
    EXPECT_EQ(1u, h.counts(GW2, s).readers) << "the follower stays bound";
  }
  {
    cls_rgw_fsio_head h;
    fsio::join_out out, r;
    cls_rgw_fsio_effects fx, rfx;
    ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
    const auto s = out.bound;
    ASSERT_EQ(0, fsio::ready(h, GW1, s, {}));
    ASSERT_EQ(0, supersede(h));
    h.id_tag = "s3-put";		// the PUT's head write, which RGW makes
    ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::NONE, r, rfx, false));
    EXPECT_NE(s, r.bound) << "a reader after an S3 PUT joined the old shadow";
  }
}

/* Z24:  a publish makes the created name an S3 object, as an S3 PUT
 * onto its head does */
TEST(cls_rgw_fsio, Z24_publish_and_supersede_clear_created)
{
  {
    cls_rgw_fsio_head h;
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
    ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {}));
    leave_writer(h, GW1, out.bound);
    ASSERT_EQ(0, publish(h, GW1, out.bound));
    EXPECT_FALSE(h.hdr && h.hdr->created);
  }
  {
    cls_rgw_fsio_head h;
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
    ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {}));
    ASSERT_EQ(0, supersede(h));
    ASSERT_TRUE(h.hdr);
    EXPECT_FALSE(h.hdr->created);
  }
}

/* §3.1 step 1:  a created head whose constructor abandons its shadow,
 * holding no opens, is removed */
TEST(cls_rgw_fsio, Z24_abandoned_create_removes_the_head)
{
  cls_rgw_fsio_head h;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx));
  EXPECT_TRUE(lout.abandoned);
  EXPECT_TRUE(lfx.remove_head);
}

/* 2026-11-25, found by the model (quick-v-wr-create-marker,
 * quick-v-wr-create-none):  a reader naming no version of a head with an
 * OLH, a delete marker, joins only a name being created;  once the
 * creation is abandoned or completed it fails, and makes no published
 * chunk set for content the name does not have */
TEST(cls_rgw_fsio, Z24_reader_of_a_delete_marker)
{
  auto reader = [] (cls_rgw_fsio_head& h, fsio::join_out& out) {
    cls_rgw_fsio_effects fx;
    fsio::join_in in{GW2, next_seq(), false, 1, 10, {}};
    return fsio::join(h, in, out, fx);
  };
  {
    cls_rgw_fsio_head h;		// a delete marker, no FSIO state
    h.exists = true;
    h.olh = true;
    fsio::join_out out;
    EXPECT_EQ(-ENOENT, reader(h, out));
    EXPECT_FALSE(h.hdr) << "a failed join made a header";
  }
  {
    cls_rgw_fsio_head h;		// its creation completed or abandoned
    h.exists = true;
    h.olh = true;
    h.hdr.emplace();
    fsio::join_out out;
    EXPECT_EQ(-ENOENT, reader(h, out));
    EXPECT_TRUE(h.hdr->chunk_sets.empty());
  }
  {
    cls_rgw_fsio_head h;		// the null version's content under the OLH
    h.exists = true;
    h.olh = true;
    h.id_tag = "t0";
    h.manifest.append("C0");
    fsio::join_out out;
    ASSERT_EQ(0, reader(h, out)) << "a reader of the head's content (§2.5a)";
    const auto* e = h.hdr->find(out.bound);
    ASSERT_TRUE(e);
    EXPECT_EQ(state::PUBLISHED, e->state);
  }
  {
    cls_rgw_fsio_head h;		// being created over the marker
    h.exists = true;
    h.olh = true;
    fsio::join_out w;
    cls_rgw_fsio_effects fx;
    fsio::join_in in{GW1, next_seq(), true, 1, 10, {}};
    in.create = fsio::create_mode::UNCHECKED;
    in.absent = true;
    ASSERT_EQ(0, fsio::join(h, in, w, fx));
    ASSERT_EQ(0, fsio::ready(h, GW1, w.bound, {}));
    fsio::join_out out;
    ASSERT_EQ(0, reader(h, out));
    EXPECT_EQ(w.bound, out.bound) << "a reader of the creation binds its shadow";
  }
}

/* the head's content replaced:  its tags go with it */
TEST(cls_rgw_fsio, C1_supersede_and_delete_clear_the_tags)
{
  auto h = head("C0");
  h.tags.append("tagA");
  ASSERT_EQ(0, supersede(h));
  EXPECT_EQ(0u, h.tags.length());
  h.tags.append("tagB");
  fsio::replace_in in;
  in.mode = fsio::replace_mode::DELETE;
  in.r = cls_rgw_fsio_id{3000, 0};
  in.expected_id_tag = h.id_tag;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
  EXPECT_EQ(0u, h.tags.length());
}

/* W5:  the expirer decided a fenced finalize from an earlier read;  the
 * publisher, presumed dead, published since.  The call re-checks and
 * leaves the published shadow alone (design §3.7 step 1). */
TEST(cls_rgw_fsio, W5_finalize_after_zombie_publish_conflicts)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, publish(h, GW1, s));
  cls_rgw_fsio_id to;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  /* a published shadow with nothing bound has no entry (§2.2);  the
   * finalize must not have created one, nor a record */
  EXPECT_FALSE(h.hdr && h.hdr->find(s));
  EXPECT_FALSE(h.hdr && !h.hdr->fenced_finalizes.empty());
}

/* W5, the published entry kept alive by a reader following the shadow:
 * the call finds it published and leaves it so */
void w5_finalize_of_published_shadow_with_follower()
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  auto c0 = join_reader(h, GW2);
  ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, s, 1));
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, publish(h, GW1, s));
  ASSERT_TRUE(h.hdr && h.hdr->find(s));
  ASSERT_EQ(state::PUBLISHED, h.hdr->find(s)->state);
  cls_rgw_fsio_id to;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::PUBLISHED, e->state);
  EXPECT_FALSE(e->publishing);
  EXPECT_TRUE(h.hdr->fenced_finalizes.empty());
}

TEST(cls_rgw_fsio, W5_finalize_of_published_shadow_with_follower_conflicts)
{
  w5_finalize_of_published_shadow_with_follower();
}

/* W6:  a writer's publish is in flight when it is presumed dead;  the
 * expirer's fsio_expire takes the publish over, so the zombie's publish
 * fails and the expirer may drop its hint, then finalize (design §3.8,
 * §4.3) */
void w6_expire_takes_over_zombie_publish()
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  leave_writer(h, GW1, s);               // publishing under GW1
  {
    fsio::expire_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, out, fx));
  }
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e && e->publishing);
  EXPECT_EQ(state::PUBLISHING, e->state);          // still frozen
  EXPECT_EQ(EXPIRER, e->publishing->publisher);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, publish(h, GW1, s));
  cls_rgw_fsio_id to;
  EXPECT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
}

TEST(cls_rgw_fsio, W6_expire_takes_over_zombie_publish)
{
  w6_expire_takes_over_zombie_publish();
}

/* A29, §3.8:  a clear names an abandoned construction;  a live
 * constructor's shadow is not cleared, and nothing else changes */
void a29_clear_rechecks_constructor()
{
  auto h = head("C0");
  join_reader(h, GW2);
  fsio::join_out jout;
  cls_rgw_fsio_effects jfx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, jout, jfx));
  ASSERT_TRUE(jout.construct);
  fsio::expire_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::expire(h, EXPIRER, {I3}, jout.bound, out, fx));
  ASSERT_TRUE(h.hdr);
  EXPECT_TRUE(h.hdr->find(jout.bound));
  EXPECT_EQ(1u, h.bound(jout.bound).writers);
}

TEST(cls_rgw_fsio, A29_clear_rechecks_constructor)
{
  a29_clear_rechecks_constructor();
}

/* A28, §3.8:  the finalize flag counts the publishes the call took over,
 * and a ready shadow whose writers are all presumed dead */
TEST(cls_rgw_fsio, A28_expire_reports_finalize)
{
  {
    auto h = head("C0");
    const auto s = construct(h, GW1);
    leave_writer(h, GW1, s);             // publishing under GW1
    fsio::expire_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, out, fx));
    EXPECT_EQ(EXPIRER, h.hdr->find(s)->publishing->publisher);
    EXPECT_TRUE(out.finalize);
  }
  {
    auto h = head("C0");
    construct(h, GW1);                   // ready, GW1's writer bound
    fsio::expire_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, out, fx));
    EXPECT_TRUE(out.finalize);
    fsio::expire_out live;
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I2}, std::nullopt, live, fx));
    EXPECT_FALSE(live.finalize);         // GW1 is live
  }
}

/* W3:  a fenced finalize of a shadow whose writer is presumed dead:  to is
 * created publishing under the finalizer, so its publish succeeds, and
 * publishing it retires from (design §3.7) */
void w3_finalize_publishes_to()
{
  auto h = head("C0");
  auto s = construct(h, GW1);            // ready, GW1's writer bound
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  const auto* t = h.hdr->find(to);
  ASSERT_TRUE(t);
  EXPECT_EQ(state::PUBLISHING, t->state);
  EXPECT_EQ(0, publish(h, EXPIRER, to));
  const auto* f = h.hdr ? h.hdr->find(s) : nullptr;
  ASSERT_TRUE(f);                        // retired:  kept until collected
  EXPECT_EQ(state::RETIRED, f->state);
  EXPECT_TRUE(h.hdr->fenced_finalizes.empty());
}

TEST(cls_rgw_fsio, W3_finalize_publishes_to)
{
  w3_finalize_publishes_to();
}

/* W3:  the finalizer dies;  the next one takes the finalize over, the
 * dead one's publish fails, and a live one's call returns BUSY */
void w3_resumed_finalize_takes_over()
{
  constexpr cls_rgw_fsio_handle EXPIRER2{101, 0}, EXPIRER3{102, 0};
  auto h = head("C0");
  auto s = construct(h, GW1);
  cls_rgw_fsio_id to, to2, to3;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER2, s, {I1, IX}, to2));
  EXPECT_EQ(to, to2);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,                 // EXPIRER2 is alive
	    fsio::fenced_finalize(h, EXPIRER3, s, {I1}, to3));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, publish(h, EXPIRER, to));
  EXPECT_EQ(0, publish(h, EXPIRER2, to));
}

TEST(cls_rgw_fsio, W3_resumed_finalize_takes_over)
{
  w3_resumed_finalize_takes_over();
}

/* W1:  a shadow's pseudo-manifest is written with its shadow head, at
 * construction, so it does not depend on its base's record:  a supersede
 * with only writers bound makes no record clone, and the shadow still
 * publishes (design §2.2, §2.4) */
void w1_shadow_carries_its_pseudo_manifest()
{
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, out, fx));
  ASSERT_TRUE(out.construct);
  ASSERT_EQ(1u, fx.clones.size());
  EXPECT_EQ('a', fx.clones[0].role);
  EXPECT_EQ(out.bound, fx.clones[0].r);
  EXPECT_TRUE(fx.clones[0].pm.contents_equal(h.manifest));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  leave_writer(h, GW1, out.bound);
  /* the S3 PUT finds only a writer bound:  no record of C0 is kept */
  fsio::replace_in in;
  in.mode = fsio::replace_mode::SUPERSEDE;
  in.r = cls_rgw_fsio_id{2000, 0};
  fsio::replace_out sout;
  cls_rgw_fsio_effects sfx;
  ASSERT_EQ(0, fsio::replace_head(h, in, sout, sfx));
  EXPECT_TRUE(sfx.clones.empty());
  EXPECT_FALSE(sout.keep_tail);
  /* the shadow publishes over the PUT's content all the same */
  EXPECT_EQ(0, publish(h, GW1, out.bound));
}

TEST(cls_rgw_fsio, W1_shadow_carries_its_pseudo_manifest)
{
  w1_shadow_carries_its_pseudo_manifest();
}

/* cur_shadow:  after an S3 PUT, a new writer joins new content, not the
 * superseded shadow, when it has no data written -- a creation not yet
 * written (design §2.2;  D6 keeps one with data written, below) */
void cur_shadow_supersede_starts_a_generation()
{
  cls_rgw_fsio_head h;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
  const auto s1 = out.bound;
  ASSERT_EQ(0, fsio::ready(h, GW1, s1, {{0, 0}}));
  ASSERT_EQ(0, supersede(h));            // an S3 PUT makes the name
  h.id_tag = "t1";
  h.manifest.append("M1");
  EXPECT_NE(s1, join_writer_constructs(h, GW2));
}

TEST(cls_rgw_fsio, cur_shadow_supersede_starts_a_generation)
{
  cur_shadow_supersede_starts_a_generation();
}

/* D6:  an S3 PUT does not end a session with data written, NFS's one
 * mutable view:  it stays current, and a new writer and a new reader join
 * it */
TEST(cls_rgw_fsio, D6_supersede_keeps_a_live_session)
{
  auto h = head("C0");
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, supersede(h));
  h.id_tag = "t1";
  ASSERT_EQ(std::optional(s1), h.hdr->cur_shadow);
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, w,
				  fx));
  EXPECT_EQ(s1, w.bound);
  EXPECT_FALSE(w.construct);
  fsio::join_out r;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {}}, r, fx));
  EXPECT_EQ(s1, r.bound) << "a new open joins the session (D4)";
}

/* D6, G9:  nor does a DELETE:  the session is the removed name's content,
 * a creation under way:  opens join it, an exclusive create fails */
TEST(cls_rgw_fsio, D6_delete_keeps_a_live_session)
{
  auto h = head("C0");
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, remove(h));
  ASSERT_TRUE(h.tracking_only());
  ASSERT_EQ(std::optional(s1), h.hdr->cur_shadow);
  fsio::join_out r;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}}, r, fx));
  EXPECT_EQ(s1, r.bound);
  fsio::join_out x;
  EXPECT_EQ(-EEXIST, create_join(h, GW3, fsio::create_mode::EXCLUSIVE, x, fx));
  fsio::join_out w;
  ASSERT_EQ(0, create_join(h, GW3, fsio::create_mode::UNCHECKED, w, fx));
  EXPECT_EQ(s1, w.bound);
  /* with no session, the removed name has nothing to join */
  auto g = head("C0");
  const auto p = join_reader(g, GW1);
  ASSERT_EQ(0, remove(g));
  fsio::join_out n;
  EXPECT_EQ(-ENOENT, fsio::join(g, {GW2, next_seq(), false, 1, 10, {}}, n,
				fx));
  (void)p;
}

/* cur_shadow:  after a publish, the next writer constructs from the
 * published content;  a follower keeps the published entry */
void cur_shadow_publish_clears_it()
{
  auto h = head("C0");
  auto s1 = construct(h, GW1);
  auto c0 = join_reader(h, GW2);
  ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, s1, 1));
  leave_writer(h, GW1, s1);
  ASSERT_EQ(0, publish(h, GW1, s1));
  EXPECT_NE(s1, join_writer_constructs(h, GW1));
}

TEST(cls_rgw_fsio, cur_shadow_publish_clears_it)
{
  cur_shadow_publish_clears_it();
}

/* cur_shadow:  an abandoned construction, cleared by the expirer, leaves
 * cur_shadow clear;  a reader keeps the header (design §3.8) */
void cur_shadow_abandon_clears_it()
{
  auto h = head("C0");
  join_reader(h, GW2);
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, out, fx));  // GW1 dies
  fsio::expire_out eout;
  cls_rgw_fsio_effects efx;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, out.bound, eout, efx));
  ASSERT_TRUE(h.hdr);
  EXPECT_FALSE(h.hdr->cur_shadow);
}

TEST(cls_rgw_fsio, cur_shadow_abandon_clears_it)
{
  cur_shadow_abandon_clears_it();
}

/* W15:  a constructor that gives up abandons its shadow with its leave,
 * its GC entry already sent (design §3.4) */
void w15_constructor_abandons()
{
  auto h = head("C0");
  auto s = join_writer_constructs(h, GW1);
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, out, fx));
  EXPECT_TRUE(out.abandoned);
  EXPECT_FALSE(out.publishing);
  EXPECT_TRUE(!h.hdr || !h.hdr->find(s));
  EXPECT_TRUE(!h.hdr || !h.hdr->cur_shadow);
  EXPECT_TRUE(h.opens.empty());
}

TEST(cls_rgw_fsio, W15_constructor_abandons)
{
  w15_constructor_abandons();
}

/* Z4:  two handles of one incarnation are two holders:  one's last leave
 * does not freeze the shadow while the other still writes (design §2.7) */
TEST(cls_rgw_fsio, two_handles_one_incarnation)
{
  constexpr cls_rgw_fsio_handle GW1B{I1, 2};
  auto h = head("C0");
  auto s = construct(h, GW1);
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1B, next_seq(), true, 1, 10, {}}, out, fx));
  ASSERT_EQ(s, out.bound);
  ASSERT_EQ(1u, h.opens.size());                   // one record, two handles
  EXPECT_EQ(2u, h.opens[I1].handles.size());
  fsio::leave_out lout;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, lout, fx));
  EXPECT_FALSE(lout.publishing);
  EXPECT_EQ(state::READY, h.hdr->find(s)->state);
  leave_writer(h, GW1B, s);                        // the last writer
  EXPECT_EQ(state::PUBLISHING, h.hdr->find(s)->state);
  EXPECT_EQ(GW1B, h.hdr->find(s)->publishing->publisher);
}

/* Z22:  a sequenced call resent past the PG log's dup window changes
 * nothing and returns already applied;  a leave whose record is gone
 * returns EINVAL to its resend (design §3) */
void z22_resend_is_already_applied()
{
  auto h = head("C0");
  auto s = construct(h, GW1);                      // GW1's write open
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  const auto j = next_seq();
  ASSERT_EQ(0, fsio::join(h, {GW2, j, false, 1, 10, {}}, out, fx));
  const auto c = out.bound;
  fsio::join_out again;
  ASSERT_EQ(0, fsio::join(h, {GW2, j, false, 1, 10, {}}, again, fx));
  EXPECT_TRUE(again.already_applied);
  EXPECT_EQ(1u, h.counts(GW2, c).readers);         // counted once
  const auto l = next_seq();
  fsio::leave_out lout;
  ASSERT_EQ(0, fsio::leave(h, GW1, l, s, true, {}, lout, fx));
  EXPECT_TRUE(lout.publishing);
  fsio::leave_out lagain;
  ASSERT_EQ(0, fsio::leave(h, GW1, l, s, true, {}, lagain, fx));
  EXPECT_TRUE(lagain.already_applied);
  EXPECT_EQ(state::PUBLISHING, h.hdr->find(s)->state);
  const auto r = next_seq();
  fsio::leave_out rout;
  ASSERT_EQ(0, fsio::leave(h, GW2, r, c, false, {}, rout, fx));
  EXPECT_EQ(nullptr, h.find(GW2));                 // its last state, gone
  EXPECT_EQ(-EINVAL, fsio::leave(h, GW2, r, c, false, {}, rout, fx));
}

TEST(cls_rgw_fsio, Z22_resend_is_already_applied)
{
  z22_resend_is_already_applied();
}

namespace {
/* a body about what an expired handle's call finds beside its fence
 * (recovery core 1.6, P7), which refuses it first:  the fence is
 * expiry_fences_the_cleared_handles()'s */
struct WithoutExpiryFence {
  WithoutExpiryFence() {
    fsio::also_skipped_check = cls_rgw_fsio_check::EXPIRY_FENCES;
  }
  ~WithoutExpiryFence() {
    fsio::also_skipped_check = cls_rgw_fsio_check::NONE;
  }
};
} // anonymous namespace

/* Z22:  expiry removes a presumed-dead handle's counts but keeps its
 * last_seq until grace, so a resend still in flight changes nothing,
 * even with the header gone (design §3) */
void z22_expiry_keeps_the_seq()
{
  WithoutExpiryFence nofence;
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  const auto j = next_seq();
  ASSERT_EQ(0, fsio::join(h, {GW1, j, false, 1, 10, {}}, out, fx));
  fsio::expire_out eout;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
  EXPECT_EQ(nullptr, h.find(GW1));                 // its counts, gone
  EXPECT_FALSE(h.hdr);                             // and the header
  fsio::join_out again;
  ASSERT_EQ(0, fsio::join(h, {GW1, j, false, 1, 10, {}}, again, fx));
  EXPECT_TRUE(again.already_applied);
  EXPECT_FALSE(h.hdr);                             // not recreated
  ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx));        // after grace
  ASSERT_EQ(1u, h.opens.size());                   // its access held
  EXPECT_EQ(1u, h.opens.at(I1).held_readers);
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx, true));
  EXPECT_TRUE(h.opens.empty());                    // its window's end
}

TEST(cls_rgw_fsio, Z22_expiry_keeps_the_seq)
{
  z22_expiry_keeps_the_seq();
}

/* a gateway rearms under the same incarnation:  an expiry that names the
 * last handle its caller saw takes nothing past it, in each call that
 * expires:  a reader's open, a writer's shadow and its finalize, a kept
 * sequence number, an instance head's count */
void expiry_names_handles()
{
  const cls_rgw_fsio_handle OLD{I1, 1}, NEW{I1, 2};
  fsio::expired_t seen;
  seen.add(I1, OLD.handle);
  cls_rgw_fsio_effects fx;
  fsio::expire_out eout;
  {
    auto h = head("C0");
    join_reader(h, OLD);
    join_reader(h, NEW);
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, seen, std::nullopt, eout, fx));
    EXPECT_EQ(nullptr, h.find(OLD));
    EXPECT_NE(nullptr, h.find(NEW)) << "expired by fsio_expire";
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
    ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx, OLD.handle));
    const auto i = h.opens.find(I1);
    EXPECT_TRUE(i != h.opens.end() && i->second.seqs.contains(NEW.handle))
      << "its sequence number dropped";
    EXPECT_FALSE(i != h.opens.end() && i->second.seqs.contains(OLD.handle));
  }
  {
    auto h = head("C0");
    join_reader(h, OLD);
    join_reader(h, NEW);
    fsio::join_out out;
    ASSERT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10, seen}, out,
			    fx));
    EXPECT_EQ(nullptr, h.find(OLD));
    EXPECT_NE(nullptr, h.find(NEW)) << "expired by a join";
  }
  {
    auto h = head("C0");
    const auto s = construct(h, NEW);
    cls_rgw_fsio_id to;
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	      fsio::fenced_finalize(h, EXPIRER, s, seen, to))
      << "its shadow finalized";
    EXPECT_EQ(1u, h.bound(s).writers);
  }
  {
    cls_rgw_fsio_instance_head ih;
    ih.exists = true;
    ih.id_tag = "i0";
    ASSERT_EQ(0, fsio::ocnt_add(ih, OLD));
    ASSERT_EQ(0, fsio::ocnt_add(ih, NEW));
    fsio::ocnt_drain d;
    ASSERT_EQ(0, fsio::ocnt_expire(ih, seen, d));
    ASSERT_TRUE(ih.ocnt);
    EXPECT_FALSE(ih.ocnt->holders.contains(OLD));
    EXPECT_TRUE(ih.ocnt->holders.contains(NEW)) << "its count removed";
  }
}

TEST(cls_rgw_fsio, expiry_names_handles)
{
  expiry_names_handles();
}

/* Z22, Z4:  records are per handle, so a sibling handle's call is
 * another's:  a record it finds emptied keeps its last sequence number */
void settle_keeps_sibling_seq()
{
  auto h = head("C0");
  const cls_rgw_fsio_handle A{I1, 1}, B{I1, 2};
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  const auto ja = next_seq();
  ASSERT_EQ(0, fsio::join(h, {A, ja, false, 1, 10, {}}, out, fx));
  const auto p = out.bound;
  ASSERT_EQ(0, fsio::join(h, {B, next_seq(), false, 1, 10, {}}, out, fx));
  /* emptied by another's call, not yet settled:  as a fenced finalize
   * leaves a presumed-dead writer's record */
  h.find(A)->chunk_sets[p].readers = 0;
  fsio::leave_out l;
  ASSERT_EQ(0, fsio::leave(h, B, next_seq(), p, false, {}, l, fx));
  auto i = h.opens.find(I1);
  ASSERT_NE(h.opens.end(), i);
  EXPECT_FALSE(i->second.handles.count(B.handle));  // B's own:  gone
  ASSERT_TRUE(i->second.seqs.count(A.handle));      // A's:  kept
  EXPECT_EQ(ja, i->second.seqs.at(A.handle));
  fsio::join_out again;
  ASSERT_EQ(0, fsio::join(h, {A, ja, false, 1, 10, {}}, again, fx));
  EXPECT_TRUE(again.already_applied);
}

TEST(cls_rgw_fsio, Z22_settle_keeps_a_sibling_seq)
{
  settle_keeps_sibling_seq();
}

/* Z22, §2.2:  a removed name's head stays while an expired handle's last
 * sequence number is kept, so its resend still in flight, arriving after
 * an S3 PUT made the name again, is answered already applied, never a
 * first join of the new content.  And (R6's grace, (g-a)) while the
 * expired open's access is held, to its reclaim window's end */
void removed_head_keeps_expired_seqs()
{
  WithoutExpiryFence nofence;
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  const auto j = next_seq();
  ASSERT_EQ(0, fsio::join(h, {GW1, j, true, 1, 10, {}}, out, fx));
  const auto p = out.bound;
  ASSERT_EQ(0, remove(h));
  ASSERT_TRUE(h.tracking_only());
  fsio::expire_out eout;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
  EXPECT_EQ(nullptr, h.find(GW1));
  ASSERT_TRUE(h.hdr && h.hdr->find(p));		// retired, drained
  cls_rgw_fsio_effects ffx;
  ASSERT_EQ(0, fsio::forget(h, p, ffx));
  EXPECT_FALSE(ffx.remove_head) << "GW1's last sequence number is kept";
  ASSERT_FALSE(h.hdr);
  {
    auto c = h;				// after grace
    cls_rgw_fsio_effects dfx;
    ASSERT_EQ(0, fsio::drop_seqs(c, I1, dfx));
    EXPECT_FALSE(dfx.remove_head) << "its open access held";
    fsio::expire_out efo;
    cls_rgw_fsio_effects efx;		// its window's end:  then it goes
    ASSERT_EQ(0, fsio::expire(c, EXPIRER, {I1}, std::nullopt, efo, efx, true));
    EXPECT_TRUE(efx.remove_head);
  }
  ASSERT_EQ(0, supersede(h));
  h.id_tag = "t1";
  fsio::join_out again;
  ASSERT_EQ(0, fsio::join(h, {GW1, j, true, 1, 10, {}}, again, fx));
  EXPECT_TRUE(again.already_applied);
  EXPECT_EQ(nullptr, h.find(GW1));
  EXPECT_FALSE(h.hdr);
}

TEST(cls_rgw_fsio, Z22_removed_head_keeps_expired_seqs)
{
  removed_head_keeps_expired_seqs();
}

/* §3.4:  a writer's call naming a chunk set of a header since removed
 * finds no binding:  never the one its handle's later join made in the
 * header made since.  Its construct returns EINVAL, its leave leaves the
 * new binding alone */
void writer_binding_stays_in_its_header()
{
  WithoutExpiryFence nofence;
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}}, out, fx));
  const auto p = out.bound;
  fsio::expire_out eout;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
  ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx));
  ASSERT_FALSE(h.hdr);
  ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 2, 10, {}}, out, fx));
  const auto q = out.bound;
  ASSERT_NE(p.nonce, q.nonce);
  fsio::construct_out co;
  EXPECT_EQ(-EINVAL, fsio::construct(h, {GW1, next_seq(), p, {}}, co, fx));
  fsio::leave_out l;
  fsio::leave(h, GW1, next_seq(), p, true, {}, l, fx);
  const auto* o = h.find(GW1);
  ASSERT_NE(nullptr, o);
  ASSERT_TRUE(o->chunk_sets.count(q));
  EXPECT_EQ(1u, o->chunk_sets.at(q).writers);
}

TEST(cls_rgw_fsio, writer_binding_stays_in_its_header)
{
  writer_binding_stays_in_its_header();
}

/* recovery core 1.6, P7:  an expiry fences the handles whose opens it
 * clears, so a call of one still in flight is refused, never a new open
 * nobody owns.  Of an incarnation not named declared dead, not a handle
 * past them, nor one whose writer open on a shadow stays, which may still
 * call;  of one declared dead, the whole incarnation.  The window's end
 * clears it */
void expiry_fences_the_cleared_handles()
{
  auto h = head("C0");
  join_reader(h, GW1);
  fsio::expire_out eout;
  cls_rgw_fsio_effects fx;
  fsio::expired_t past;
  past.add(I1, GW1.handle);
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, past, std::nullopt, eout, fx));
  ASSERT_TRUE(h.opens.contains(I1));
  EXPECT_EQ(GW1.handle, h.opens.at(I1).fenced);
  fsio::join_out out;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    fsio::join(h, {GW1, next_seq(), false, 1, 10, {}}, out, fx));
  EXPECT_EQ(nullptr, h.find(GW1));
  constexpr cls_rgw_fsio_handle later{I1, GW1.handle + 1};
  EXPECT_EQ(0, fsio::join(h, {later, next_seq(), false, 1, 10, {}}, out, fx))
    << "a handle past them";
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, past, std::nullopt, eout, fx, true));
  ASSERT_TRUE(h.opens.contains(I1));
  EXPECT_EQ(0u, h.opens.at(I1).fenced) << "its window's end";

  auto s = head("C0");
  construct(s, GW1);			// its writer open on a ready shadow
  join_reader(s, later);
  fsio::expired_t both;
  both.add(I1, later.handle);
  ASSERT_EQ(0, fsio::expire(s, EXPIRER, both, std::nullopt, eout, fx));
  EXPECT_EQ(nullptr, s.find(later));
  ASSERT_NE(nullptr, s.find(GW1)) << "its writer open stays";
  EXPECT_EQ(0u, s.opens.at(I1).fenced) << "nothing below the writer";

  /* declared dead (DECISIONS 2026-12-26):  the whole incarnation, the
   * writer whose open stays and a handle it opens later too, since it
   * never serves again;  the window's end clears it */
  auto d = head("C0");
  construct(d, GW1);
  join_reader(d, later);
  fsio::expired_t declared;
  declared.add_declared(I1, later.handle);
  ASSERT_EQ(0, fsio::expire(d, EXPIRER, declared, std::nullopt, eout, fx));
  EXPECT_EQ(nullptr, d.find(later));
  ASSERT_NE(nullptr, d.find(GW1)) << "its writer open stays, for the finalize";
  EXPECT_EQ(fsio::expired_t::EVERY, d.opens.at(I1).fenced);
  constexpr cls_rgw_fsio_handle newer{I1, GW1.handle + 2};
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    fsio::join(d, {newer, next_seq(), false, 1, 10, {}}, out, fx))
    << "a handle it opens later";
  EXPECT_EQ(nullptr, d.find(newer));
  ASSERT_EQ(0, fsio::expire(d, EXPIRER, declared, std::nullopt, eout, fx,
			    true));
  EXPECT_EQ(0u, d.opens.at(I1).fenced) << "its window's end";
}

TEST(cls_rgw_fsio, expiry_fences_the_cleared_handles)
{
  expiry_fences_the_cleared_handles();
}

using runs = std::vector<cls_rgw_fsio_run>;

/* Z11:  runs that overlap or touch merge;  one far write is one more
 * run, not a range the size of the file */
TEST(cls_rgw_fsio, Z11_runs_merge)
{
  runs e;
  fsio::add_run(e, {0, 3}, 64);
  fsio::add_run(e, {10, 12}, 64);
  EXPECT_EQ((runs{{0, 3}, {10, 12}}), e);
  fsio::add_run(e, {4, 9}, 64);                    // touches both
  EXPECT_EQ((runs{{0, 12}}), e);
  fsio::add_run(e, {1'000'000'000, 1'000'000'000}, 64);
  EXPECT_EQ((runs{{0, 12}, {1'000'000'000, 1'000'000'000}}), e);
  fsio::add_run(e, {5, 6}, 64);                    // inside one
  EXPECT_EQ(2u, e.size());
}

/* Z11:  past the cap the adjacent pair with the smallest gap merges */
void z11_extent_caps_runs()
{
  runs e;
  fsio::add_run(e, {0, 0}, 2);
  fsio::add_run(e, {10, 10}, 2);
  fsio::add_run(e, {100, 100}, 2);
  EXPECT_EQ((runs{{0, 10}, {100, 100}}), e);
}

TEST(cls_rgw_fsio, Z11_extent_caps_runs)
{
  z11_extent_caps_runs();
}

/* §4.6, D-13:  a shadow a fenced finalize made says so, whoever resumes the
 * finalize:  its publish has no alias.  A writer's own does not */
TEST(cls_rgw_fsio, a_finalizes_shadow_says_so)
{
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, out, fx));
  const auto s = out.bound;
  ASSERT_EQ(0, fsio::ready(h, GW1, s, runs{{0, 3}}));
  EXPECT_FALSE(h.hdr->find(s)->shadow->finalized);
  const cls_rgw_fsio_handle another{IX + 1, 1};
  cls_rgw_fsio_id to, again;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  EXPECT_TRUE(h.hdr->find(to)->shadow->finalized);
  EXPECT_FALSE(h.hdr->find(s)->shadow->finalized);
  ASSERT_EQ(0, fsio::fenced_finalize(h, another, s, {I1, IX}, again));
  EXPECT_EQ(to, again);
  EXPECT_TRUE(h.hdr->find(to)->shadow->finalized);
}

/* §3.7:  and it goes on with the session of the shadow it was made of:  every
 * member of its entry is that one's, but for who built it (2026-12-30).  With no
 * `base` its clones were looked for beside the wrong object, and never
 * collected;  with no overwrite_identity the overwrite was no longer known */
TEST(cls_rgw_fsio, a_finalizes_shadow_keeps_the_sessions_entry)
{
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, out, fx));
  const auto s = out.bound;
  ASSERT_EQ(0, fsio::ready(h, GW1, s, runs{{0, 3}}));
  auto& a = *h.hdr->find(s)->shadow;
  a.base = "v1";
  a.parent = cls_rgw_fsio_id{7, 8};
  a.parent_lineage_tag = "l1";
  a.data_written = true;
  a.parent_size = 4096;
  cls_rgw_fsio_identity id;
  id.present = cls_rgw_fsio_identity::UID | cls_rgw_fsio_identity::MODE;
  id.uid = 11;
  id.mode = 0640;
  a.overwrite_identity = id;
  id.uid = 12;
  a.tracked_identity = id;
  a.tracked_mtimes["uid"] = ceph::real_time(std::chrono::seconds(5));
  auto want = a;
  want.constructor = {};
  want.finalized = true;
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  /* encoded, so that a member added later is compared too */
  auto encoded = [](const cls_rgw_fsio_shadow& x) {
    ceph::buffer::list bl;
    encode(x, bl);
    return bl;
  };
  EXPECT_TRUE(encoded(want).contents_equal(encoded(*h.hdr->find(to)->shadow)));
}

/* Z11:  fsio_ready records the constructor's runs, fsio_extend adds
 * one, and a fenced finalize carries them to `to` (design §2.7, §3.7) */
TEST(cls_rgw_fsio, Z11_runs_carried_to_the_finalize)
{
  auto h = head("C0");
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, out, fx));
  const auto s = out.bound;
  ASSERT_EQ(0, fsio::ready(h, GW1, s, runs{{0, 3}, {8, 9}}));
  EXPECT_EQ((runs{{0, 3}, {8, 9}}), h.hdr->find(s)->shadow->extent);
  ASSERT_EQ(0, fsio::extend(h, GW1, s, {50, 57}));
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  EXPECT_EQ((runs{{0, 3}, {8, 9}, {50, 57}}), h.hdr->find(to)->shadow->extent);
  /* its handle fenced with its open (recovery core 1.6, P7);  beside the
   * fence, `from` is frozen */
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED, fsio::extend(h, GW1, s, {60, 60}));
  {
    WithoutExpiryFence nofence;
    auto u = head("C0");
    ASSERT_EQ(0, join_and_construct(u, {GW1, next_seq(), true, 1, 10, {}}, out, fx));
    const auto t = out.bound;
    ASSERT_EQ(0, fsio::ready(u, GW1, t, runs{{0, 3}}));
    ASSERT_EQ(0, fsio::fenced_finalize(u, EXPIRER, t, {I1}, to));
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::extend(u, GW1, t, {60, 60}));
  }
}

/* §2.7 rule 4, W18:  every reply fits osd_max_write_op_reply_len, which
 * FSIO requires at 128 bytes, at its largest:  every optional set, every
 * string at its bound.  A field whose size grows with the head's state
 * does not belong in a reply (the join's incarnations, 2026-12-26):  it
 * goes in an ordinary read, or behind an overflow flag as fsio_lockf's
 * opens and waiting set do, left empty here as the class leaves them past
 * the cap.  A reply that gains a field gains it here too */
TEST(cls_rgw_fsio, replies_fit_the_reply_cap)
{
  constexpr size_t cap = 128;
  const cls_rgw_fsio_id big{UINT64_MAX, UINT64_MAX};
  auto size = [](const auto& r) {
    ceph::buffer::list bl;
    encode(r, bl);
    return bl.length();
  };
  cls_rgw_fsio_join_ret j{big, true, true, 0xff, true,
			  cls_rgw_fsio_run{UINT64_MAX, UINT64_MAX}, true};
  EXPECT_LE(size(j), cap);
  cls_rgw_fsio_leave_ret l{true, true, true, UINT64_MAX,
			   std::string(32, 'i'), big};   // OBJ_INSTANCE_LEN
  EXPECT_LE(size(l), cap);
  EXPECT_LE(size(cls_rgw_fsio_flags_ret{true, true, true, true}), cap);
  EXPECT_LE(size(cls_rgw_fsio_rebind_ret{true, big}), cap);
  EXPECT_LE(size(cls_rgw_fsio_finalize_ret{big}), cap);
  EXPECT_LE(size(cls_rgw_fsio_expire_ret{true, true}), cap);
  EXPECT_LE(size(cls_rgw_fsio_remove_version_ret{true}), cap);
  EXPECT_LE(size(cls_rgw_fsio_overwrite_ret{true, UINT64_MAX}), cap);
  l.left = big;
  EXPECT_LE(size(l), cap);
  cls_rgw_fsio_construct_ret c{big, true, true, big, 0xff, true,
			       cls_rgw_fsio_run{UINT64_MAX, UINT64_MAX}, big};
  c.view_switched = c.overwriting = true;
  c.parent_size = UINT64_MAX;
  EXPECT_LE(size(c), cap);
  cls_rgw_fsio_rejoin_ret rj{big, true, 0xff, true,
			     cls_rgw_fsio_run{UINT64_MAX, UINT64_MAX}, big};
  EXPECT_LE(size(rj), cap);
  /* a tail tag:  32 random characters and the xattr's NUL */
  cls_rgw_fsio_replace_ret rp{true, true, big,
			      cls_rgw_fsio_view_token{
				cls_rgw_fsio_view_token::kind::published,
				std::string(33, 't'), big}};
  EXPECT_LE(size(rp), cap);
  cls_rgw_fsio_s3_setattrs_ret s3{
    ceph::real_time(std::chrono::seconds(UINT32_MAX)), true,
    cls_rgw_fsio_view_token{cls_rgw_fsio_view_token::kind::published,
			    std::string(33, 't'), big}};
  EXPECT_LE(size(s3), cap);
  EXPECT_LE(size(cls_rgw_fsio_inc_ret{
		   UINT32_MAX, UINT64_MAX,
		   cls_rgw_fsio_declared_by{UINT64_MAX, UINT32_MAX}, true}), cap);
  const auto max_time = ceph::real_time(std::chrono::seconds(UINT32_MAX));
  cls_rgw_fsio_setattrs_ret sa;
  sa.mtime = max_time;
  sa.token = cls_rgw_fsio_view_token{cls_rgw_fsio_view_token::kind::published,
				     std::string(33, 't'), big};
  EXPECT_LE(size(sa), cap);
  cls_rgw_fsio_ready_ret rd;
  rd.drained = big;
  EXPECT_LE(size(rd), cap);
  cls_rgw_fsio_record_ret rec;
  rec.result = cls_rgw_fsio_record_ret::INTENT;
  rec.record.size = rec.record.tc = UINT64_MAX;
  rec.record.mtime = max_time;
  rec.record.intent = cls_rgw_fsio_trunc_intent{UINT64_MAX, UINT64_MAX};
  rec.record.recorder = cls_rgw_fsio_handle{UINT64_MAX, UINT64_MAX};
  rec.record.other_recorders = true;
  EXPECT_LE(size(rec), cap);
  EXPECT_LE(size(cls_rgw_fsio_truncate_ret{true, true}), cap);
  cls_rgw_fsio_forget_ret fg;
  fg.drained = big;
  EXPECT_LE(size(fg), cap);
  EXPECT_LE(size(cls_rgw_fsio_ocnt_add_ret{true, true}), cap);
  cls_rgw_fsio_inc_add_ret ia;
  ia.incarnation = UINT64_MAX;
  EXPECT_LE(size(ia), cap);
  cls_rgw_fsio_lockf_ret lk;
  lk.present = lk.already_applied = lk.refused = lk.waiting_overflow =
    lk.opens_overflow = lk.finalizing = true;
  lk.version = {UINT64_MAX, UINT64_MAX};
  lk.conflict = rgw::fsio::lock_conflict{{UINT64_MAX, UINT64_MAX},
					 rgw::fsio::lock_type::WRITE,
					 {UINT64_MAX, UINT64_MAX, true}};
  EXPECT_LE(size(lk), cap);
  EXPECT_LE(size(cls_rgw_fsio_olh_clear_ret{true}), cap);
}

/* R6's end protocol (inflight/fsio-r6-close.md §4.2):  the changes to a
 * key of fsio.incarnations.  P, Q live gateways, S the successor */
namespace {

using win = cls_rgw_fsio_window_state;
constexpr uint64_t P = 101, Q = 102, S = 111;

fsio::inc_key inc_new()
{
  return cls_rgw_fsio_incarnation{ceph::real_time(std::chrono::seconds(7)),
				  "node1"};
}

/* `who`, with the key as it is now */
fsio::inc_in as_read(const fsio::inc_key& k, uint64_t who)
{
  return {who, k ? k->rearms : 0, k ? k->window_ver : 0, 0};
}

/* a change returns `want` and leaves the key alone */
template <typename F>
void unchanged(int want, fsio::inc_key& k, F&& f)
{
  const auto was = k;
  EXPECT_EQ(want, f(k));
  EXPECT_TRUE(was == k) << "changed all the same";
}

} // anonymous namespace

TEST(cls_rgw_fsio, inc_open)
{
  auto k = inc_new();
  const auto read = as_read(k, P);
  auto with_gen = read;
  with_gen.max_gen = 4;
  ASSERT_EQ(0, fsio::inc_open(k, with_gen));
  ASSERT_TRUE(k->window);
  EXPECT_EQ((cls_rgw_fsio_window{win::OPEN, P, 4}), *k->window);
  /* declared dead first, by whoever takes over (2026-12-29) */
  ASSERT_TRUE(k->declared_by);
  EXPECT_EQ((cls_rgw_fsio_declared_by{P, 4}), *k->declared_by);
  unchanged(0, k, [&](auto& k) { return fsio::inc_open(k, with_gen); });
  unchanged(-EEXIST, k, [&](auto& k) {
    return fsio::inc_open(k, as_read(k, Q));
  });
  /* read before it rearmed;  or before the key went, the late peer */
  auto r = inc_new();
  ASSERT_EQ(0, fsio::inc_rearm(r));
  unchanged(-ECANCELED, r, [&](auto& k) { return fsio::inc_open(k, read); });
  fsio::inc_key none;
  unchanged(-ENOENT, none, [&](auto& k) { return fsio::inc_open(k, read); });
}

TEST(cls_rgw_fsio, inc_succeed)
{
  /* with no window, and over a peer's */
  for (const bool opened : {false, true}) {
    SCOPED_TRACE(opened);
    auto k = inc_new();
    if (opened) {
      ASSERT_EQ(0, fsio::inc_open(k, as_read(k, P)));
    }
    const auto peer = as_read(k, P);
    ASSERT_EQ(0, fsio::inc_succeed(k, as_read(k, S)));
    ASSERT_TRUE(k->window && k->declared_by);
    EXPECT_EQ(win::OPEN, k->window->state);
    EXPECT_EQ(S, k->window->runner);
    EXPECT_EQ(S, k->successor);
    EXPECT_EQ((cls_rgw_fsio_declared_by{S, cls_rgw_fsio_declared_by::EVERY}),
	      *k->declared_by);
    unchanged(0, k, [&](auto& k) {
      return fsio::inc_succeed(k, as_read(k, S));
    });
    /* the peer's end, decided before */
    unchanged(-ECANCELED, k, [&](auto& k) { return fsio::inc_end(k, peer); });
    unchanged(-EEXIST, k, [&](auto& k) {
      return fsio::inc_open(k, as_read(k, P));
    });
    /* it died:  adopted, and its predecessor is still told */
    ASSERT_EQ(0, fsio::inc_adopt(k, as_read(k, Q)));
    EXPECT_EQ(win::OPEN, k->window->state);
    ASSERT_EQ(0, fsio::inc_rearm(k));
    ASSERT_TRUE(k->declared_by) << "its successor forgotten";
    EXPECT_EQ(S, k->declared_by->writer);
    /* a later successor leaves the window to its runner (2026-12-29) */
    const auto w = *k->window;
    ASSERT_EQ(0, fsio::inc_succeed(k, as_read(k, S + 10)));
    EXPECT_EQ(w, *k->window);
    EXPECT_EQ(S, k->successor);
    EXPECT_EQ(S + 10, k->declared_by->writer);
  }
  auto k = inc_new();
  ASSERT_EQ(0, fsio::inc_open(k, as_read(k, P)));
  ASSERT_EQ(0, fsio::inc_end(k, as_read(k, P)));
  unchanged(-ESTALE, k, [&](auto& k) {
    return fsio::inc_succeed(k, as_read(k, S));
  });
  fsio::inc_key none;
  unchanged(-ENOENT, none, [&](auto& k) {
    return fsio::inc_succeed(k, as_read(k, S));
  });
}

TEST(cls_rgw_fsio, inc_adopt)
{
  auto k = inc_new();
  unchanged(-ECANCELED, k, [&](auto& k) {
    return fsio::inc_adopt(k, as_read(k, Q));
  });
  ASSERT_EQ(0, fsio::inc_open(k, as_read(k, P)));
  const auto by_q = as_read(k, Q), by_s = as_read(k, S);
  ASSERT_EQ(0, fsio::inc_adopt(k, by_q));
  EXPECT_EQ(win::OPEN, k->window->state);
  EXPECT_EQ(Q, k->window->runner);
  unchanged(0, k, [&](auto& k) { return fsio::inc_adopt(k, by_q); });
  unchanged(-ECANCELED, k, [&](auto& k) { return fsio::inc_adopt(k, by_s); });
  /* Q ends it and dies:  its end is finished, not begun again */
  ASSERT_EQ(0, fsio::inc_end(k, as_read(k, Q)));
  const auto by_p = as_read(k, P);
  ASSERT_EQ(0, fsio::inc_adopt(k, by_p));
  EXPECT_EQ(win::ENDED, k->window->state);
  EXPECT_EQ(P, k->window->runner);
  ASSERT_TRUE(k->declared_by);
  unchanged(0, k, [&](auto& k) { return fsio::inc_adopt(k, by_p); });
  ASSERT_EQ(0, fsio::inc_remove(k, as_read(k, P)));
  EXPECT_FALSE(k);
  unchanged(-ENOENT, k, [&](auto& k) { return fsio::inc_adopt(k, by_p); });
}

TEST(cls_rgw_fsio, inc_end)
{
  auto k = inc_new();
  unchanged(-ECANCELED, k, [&](auto& k) {
    return fsio::inc_end(k, as_read(k, P));
  });
  auto open = as_read(k, P);
  open.max_gen = 2;
  ASSERT_EQ(0, fsio::inc_open(k, open));
  unchanged(-ECANCELED, k, [&](auto& k) {
    return fsio::inc_end(k, as_read(k, Q));	// not its runner
  });
  auto rearmed = as_read(k, P);
  ++rearmed.rearms;
  unchanged(-ECANCELED, k, [&](auto& k) { return fsio::inc_end(k, rearmed); });
  const auto read = as_read(k, P);
  ASSERT_EQ(0, fsio::inc_end(k, read));
  EXPECT_EQ((cls_rgw_fsio_window{win::ENDED, P, 2}), *k->window);
  EXPECT_EQ((cls_rgw_fsio_declared_by{P, 2}), *k->declared_by);
  unchanged(0, k, [&](auto& k) { return fsio::inc_end(k, read); });
  /* a successor's, at its grace's end */
  auto s = inc_new();
  ASSERT_EQ(0, fsio::inc_succeed(s, as_read(s, S)));
  ASSERT_EQ(0, fsio::inc_end(s, as_read(s, S)));
  EXPECT_EQ(win::ENDED, s->window->state);
  EXPECT_EQ(S, s->declared_by->writer);
}

TEST(cls_rgw_fsio, inc_remove)
{
  auto k = inc_new();
  ASSERT_EQ(0, fsio::inc_open(k, as_read(k, P)));
  unchanged(-EINVAL, k, [&](auto& k) {
    return fsio::inc_remove(k, as_read(k, P));	// not ended
  });
  ASSERT_EQ(0, fsio::inc_end(k, as_read(k, P)));
  unchanged(-ECANCELED, k, [&](auto& k) {
    return fsio::inc_remove(k, as_read(k, Q));
  });
  const auto read = as_read(k, P);
  auto gone = k;
  ASSERT_EQ(0, fsio::inc_remove(gone, read));
  EXPECT_FALSE(gone);
  unchanged(0, gone, [&](auto& k) { return fsio::inc_remove(k, read); });
  /* it rearmed during the drops, and stopped:  the window alone */
  ASSERT_EQ(0, fsio::inc_rearm(k));
  ASSERT_TRUE(k->window) << "an ENDED window is its runner's";
  ASSERT_EQ(0, fsio::inc_remove(k, read));
  ASSERT_TRUE(k);
  EXPECT_FALSE(k->window);
  EXPECT_TRUE(k->declared_by) << "it may yet read it";
  unchanged(0, k, [&](auto& k) { return fsio::inc_remove(k, read); });
  /* and a later window is not taken for the one removed */
  ASSERT_EQ(0, fsio::inc_open(k, as_read(k, P)));
  ASSERT_EQ(0, fsio::inc_end(k, as_read(k, P)));
  unchanged(-ECANCELED, k, [&](auto& k) { return fsio::inc_remove(k, read); });
  ASSERT_EQ(0, fsio::inc_remove(k, as_read(k, P)));
  EXPECT_FALSE(k);
}

TEST(cls_rgw_fsio, inc_rearm)
{
  /* before a window opens, it carries on, and an opening decided before
   * fails */
  auto k = inc_new();
  const auto before = as_read(k, P);
  ASSERT_EQ(0, fsio::inc_rearm(k));
  EXPECT_EQ(1u, k->rearms);
  EXPECT_FALSE(k->declared_by);
  unchanged(-ECANCELED, k, [&](auto& k) { return fsio::inc_open(k, before); });
  /* it lapses again, and a window opens:  it is told it was declared dead, and
   * the window stays its runner's */
  ASSERT_EQ(0, fsio::inc_open(k, as_read(k, P)));
  const auto read = as_read(k, P);
  ASSERT_EQ(0, fsio::inc_rearm(k));
  EXPECT_TRUE(k->declared_by);
  EXPECT_TRUE(k->window);
  /* the runner reads the key again, and ends it */
  unchanged(-ECANCELED, k, [&](auto& k) { return fsio::inc_end(k, read); });
  ASSERT_EQ(0, fsio::inc_end(k, as_read(k, P)));
  ASSERT_EQ(0, fsio::inc_rearm(k));
  EXPECT_TRUE(k->window);
  fsio::inc_key none;
  unchanged(-ENOENT, none, [&](auto& k) { return fsio::inc_rearm(k); });
}

/* W20:  only the recorded publisher may release a publishing shadow
 * (design §3) */
void w20_release_requires_the_publisher()
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  leave_writer(h, GW1, s);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::publish_release(h, GW2, s));
  EXPECT_EQ(state::PUBLISHING, h.hdr->find(s)->state);
  EXPECT_EQ(0, fsio::publish_release(h, GW1, s));
  EXPECT_EQ(state::READY, h.hdr->find(s)->state);
}

TEST(cls_rgw_fsio, W20_release_requires_the_publisher)
{
  w20_release_requires_the_publisher();
}

/* versioned transitions (design §2.5, §3.1, §3.4, §3.5, §4.2):  each one's
 * basic behaviour */

namespace {

cls_rgw_fsio_instance_head instance_head(const std::string& manifest)
{
  cls_rgw_fsio_instance_head ih;
  ih.exists = true;
  ih.id_tag = "i0";
  ih.manifest.append(manifest);
  return ih;
}

cls_rgw_fsio_head olh()
{
  cls_rgw_fsio_head h;
  h.exists = true;
  h.olh = true;                          // no ID tag:  not tracking-only
  return h;
}

} // anonymous namespace

/* §3.4, §3.8, 8j:  a written versioned publish handed off:  still
 * publishing, its writer's open gone;  the complete form admits it with
 * no expired publisher */
TEST(cls_rgw_fsio, J8_handoff_of_a_written_version)
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx,
			   &intent));
  ASSERT_TRUE(lout.publishing);
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx,
			   nullptr, true));
  const auto* e = h.hdr->find(out.bound);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::PUBLISHING, e->state);
  EXPECT_TRUE(e->uncompleted_publish);
  EXPECT_EQ(0u, h.bound(out.bound).writers);
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.versioned = true;
  in.complete = true;
  in.caller = EXPIRER;
  in.shadow = out.bound;
  fsio::replace_out rout;
  cls_rgw_fsio_effects rfx;
  ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
}

/* §3.1 step 0, 8i:  a create over a delete marker, on an OLH with an ID
 * tag:  the gateway's absent */
fsio::join_in absent_create(const cls_rgw_fsio_handle& inc,
			    fsio::create_mode mode, uint64_t nonce = 2)
{
  fsio::join_in in{inc, next_seq(), true, nonce, 10, {}};
  in.create = mode;
  in.absent = true;
  return in;
}

/* a new generation:  nothing cloned, created, cur_instance cleared;  a
 * writer of the deleted version keeps its shadow, deferred */
TEST(cls_rgw_fsio, I8_absent_create_begins_a_new_generation)
{
  auto h = olh();
  h.id_tag = "t0";
  fsio::join_out o1;
  cls_rgw_fsio_effects fx1;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, o1, fx1));
  ASSERT_EQ(0, fsio::ready(h, GW1, o1.bound, {{0, 0}}));
  fsio::join_out o2;
  cls_rgw_fsio_effects fx2;
  ASSERT_EQ(0, fsio::join(h, absent_create(GW2, fsio::create_mode::EXCLUSIVE),
			  o2, fx2));
  EXPECT_TRUE(o2.construct);
  EXPECT_NE(o1.bound, o2.bound);
  EXPECT_TRUE(fx2.clones.empty()) << "a created shadow clones nothing";
  EXPECT_TRUE(h.hdr->created);
  EXPECT_TRUE(h.hdr->cur_instance.empty());
  EXPECT_EQ(std::optional(o2.bound), h.hdr->cur_shadow);
  const auto* d = h.hdr->find(o1.bound);
  ASSERT_TRUE(d);
  EXPECT_EQ(state::READY, d->state);
  EXPECT_EQ(1u, h.bound(o1.bound).writers);
}

/* a creation under way:  joined unchecked, refused exclusive;  absent
 * without create is invalid */
TEST(cls_rgw_fsio, I8_absent_creators_meet)
{
  auto h = olh();
  h.id_tag = "t0";
  fsio::join_out o1;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, absent_create(GW1, fsio::create_mode::UNCHECKED),
			  o1, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, o1.bound, {}));
  fsio::join_out o2;
  EXPECT_EQ(-EEXIST, fsio::join(h, absent_create(GW2,
						 fsio::create_mode::EXCLUSIVE),
				o2, fx));
  fsio::join_out o3;
  ASSERT_EQ(0, fsio::join(h, absent_create(GW2, fsio::create_mode::UNCHECKED),
			  o3, fx));
  EXPECT_FALSE(o3.construct);
  EXPECT_EQ(o1.bound, o3.bound);
  fsio::join_in bad{GW3, next_seq(), true, 3, 10, {}};
  bad.absent = true;
  fsio::join_out o4;
  EXPECT_EQ(-EINVAL, fsio::join(h, bad, o4, fx));
}

/* created is cleared by a join naming a version, and by the versioned
 * publish (§3.4, 8i) */
TEST(cls_rgw_fsio, I8_created_cleared_by_a_version)
{
  {
    auto h = olh();
    h.id_tag = "t0";
    fsio::join_out o1;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(h, absent_create(GW1,
					     fsio::create_mode::UNCHECKED),
			    o1, fx));
    ASSERT_TRUE(h.hdr->created);
    fsio::join_out o2;
    ASSERT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}, "I2"},
			    o2, fx));
    EXPECT_FALSE(h.hdr->created);
  }
  {
    auto h = olh();
    h.id_tag = "t0";
    fsio::join_out o1;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(h, absent_create(GW1,
					     fsio::create_mode::UNCHECKED),
			    o1, fx));
    ASSERT_EQ(0, fsio::ready(h, GW1, o1.bound, {}));
    fsio::publish_intent intent{"I2", "tok", 77};
    fsio::leave_out lout;
    cls_rgw_fsio_effects lfx;
    ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), o1.bound, true, {}, lout,
			     lfx, &intent));
    ASSERT_TRUE(lout.publishing);
    fsio::replace_in in;
    in.mode = fsio::replace_mode::PUBLISH;
    in.versioned = true;
    in.caller = GW1;
    in.shadow = o1.bound;
    fsio::replace_out rout;
    cls_rgw_fsio_effects rfx;
    ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
    /* nothing bound to it, the published entry went, and the empty
     * header with it */
    EXPECT_TRUE(!h.hdr || !h.hdr->created);
  }
}

/* §3.7 V1, §3.3 W7, 8i:  a created name's publish claims an instance
 * though its header names no version:  it is versioned, so a fenced
 * finalize needs its claim aborted, and no follower arrives while it
 * publishes */
TEST(cls_rgw_fsio, I8_created_publish_is_versioned)
{
  auto h = olh();
  h.id_tag = "t0";
  h.manifest.append("C0");	// the null version's content under the OLH
  const auto c0 = join_reader(h, GW2);
  fsio::join_out o1;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, absent_create(GW1, fsio::create_mode::UNCHECKED),
			  o1, fx));
  ASSERT_TRUE(o1.construct);
  ASSERT_EQ(0, fsio::ready(h, GW1, o1.bound, {}));
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), o1.bound, true, {}, lout, lfx,
			   &intent));
  ASSERT_TRUE(lout.publishing);
  ASSERT_TRUE(h.hdr->cur_instance.empty());
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::rebind(h, GW2, next_seq(), c0, o1.bound, 1));
  fsio::publish_intent to_intent{"I3", "tok3", 78};
  cls_rgw_fsio_id to;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::fenced_finalize(h, EXPIRER, o1.bound, {I1}, to,
				  &to_intent));            // not aborted
  EXPECT_EQ(0, fsio::fenced_finalize(h, EXPIRER, o1.bound, {I1}, to,
				     &to_intent, "I2"));
}

TEST(cls_rgw_fsio_versioned, ocnt_add_and_remove)
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));           // idempotent
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW2));
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  EXPECT_FALSE(d.drained);
  ASSERT_TRUE(ih.ocnt);
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW2, d));
  EXPECT_FALSE(d.drained);                         // nothing deferred
  EXPECT_FALSE(ih.ocnt);                           // removed on empty (§2.2)
}

/* §3, §4.3:  a version that is gone adds nothing and returns gone, with
 * held telling the caller whether to keep its open hint */
TEST(cls_rgw_fsio_versioned, ocnt_add_to_a_removed_version_returns_gone)
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::remove_version(ih, cls_rgw_fsio_id{3000, 0}, ro, fx));
  fsio::ocnt_add_out o;
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW2, &o));
  EXPECT_TRUE(o.gone);
  EXPECT_FALSE(o.held);
  EXPECT_FALSE(ih.ocnt->holders.count(GW2));      // nothing added
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1, &o));
  EXPECT_TRUE(o.gone);
  EXPECT_TRUE(o.held);                             // counted before removal
  cls_rgw_fsio_instance_head absent;
  ASSERT_EQ(0, fsio::ocnt_add(absent, GW2, &o));
  EXPECT_TRUE(o.gone);
  EXPECT_FALSE(o.held);
  EXPECT_FALSE(absent.ocnt);
}

/* a count drained but not yet forgotten, its rewrite's old content
 * deferred:  a removal before the drainer's send keeps the count and its
 * deferred entries for that send (fsio_vectors/v-remove-drained-count.txt) */
TEST(cls_rgw_fsio_versioned, remove_version_keeps_a_drained_count)
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3000, 0}, false, ro, fx));
  ASSERT_TRUE(ro.keep_tail);
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  ASSERT_TRUE(d.drained);                          // the send is owed
  ASSERT_EQ(1u, ih.ocnt->deferred.size());
  fx = {};
  ASSERT_EQ(0, fsio::remove_version(ih, cls_rgw_fsio_id{3001, 0}, ro, fx));
  EXPECT_FALSE(ro.keep_tail);                      // nobody holds the content
  EXPECT_TRUE(fx.clones.empty());
  EXPECT_TRUE(ih.exists);
  EXPECT_TRUE(ih.id_tag.empty());
  ASSERT_TRUE(ih.ocnt);
  EXPECT_TRUE(ih.ocnt->removed);
  ASSERT_EQ(1u, ih.ocnt->deferred.size());        // still there to send
  fx = {};
  ASSERT_EQ(0, fsio::ocnt_forget(ih, {cls_rgw_fsio_id{3000, 0}}, fx));
  EXPECT_TRUE(fx.remove_head);
}

TEST(cls_rgw_fsio_versioned, remove_version_with_open_count_defers)
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::remove_version(ih, cls_rgw_fsio_id{3000, 0}, ro, fx));
  EXPECT_TRUE(ro.keep_tail);
  ASSERT_EQ(1u, fx.clones.size());                 // the sibling
  ASSERT_TRUE(ih.ocnt);
  EXPECT_TRUE(ih.ocnt->removed);
  ASSERT_EQ(1u, ih.ocnt->deferred.size());
  EXPECT_TRUE(ih.id_tag.empty());                  // tracking-only now
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  EXPECT_TRUE(d.drained);
  EXPECT_TRUE(d.removed);
  EXPECT_EQ(1u, d.deferred.size());
  ASSERT_TRUE(ih.ocnt);                            // kept until sent
  cls_rgw_fsio_effects ffx;
  ASSERT_EQ(0, fsio::ocnt_forget(ih, {cls_rgw_fsio_id{3000, 0}}, ffx));
  EXPECT_TRUE(ffx.remove_head);                    // goes whole
}

TEST(cls_rgw_fsio_versioned, remove_version_without_open_count_collects)
{
  auto ih = instance_head("C1");
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::remove_version(ih, cls_rgw_fsio_id{3000, 0}, ro, fx));
  EXPECT_FALSE(ro.keep_tail);
  EXPECT_TRUE(fx.clones.empty());
  EXPECT_FALSE(ih.exists);
}

/* A13, §2.5, Y6:  a version rewritten in place under its open count:
 * the old content to a sibling, recorded in deferred, the tail kept, the
 * version not removed;  its drain collects the sibling and its tail, and
 * leaves the instance head */
void a13_rewrite_version_defers()
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3100, 0}, false,
				     ro, fx));
  EXPECT_TRUE(ro.keep_tail);
  ASSERT_EQ(1u, fx.clones.size());                 // the sibling
  EXPECT_EQ(2u, fx.clones[0].record.manifest.length());
  ASSERT_TRUE(ih.ocnt);
  EXPECT_FALSE(ih.ocnt->removed);
  ASSERT_EQ(1u, ih.ocnt->deferred.size());
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  EXPECT_TRUE(d.drained);
  EXPECT_FALSE(d.removed);
  EXPECT_EQ(1u, d.deferred.size());
  cls_rgw_fsio_effects ffx;
  ASSERT_EQ(0, fsio::ocnt_forget(ih, {cls_rgw_fsio_id{3100, 0}}, ffx));
  EXPECT_FALSE(ffx.remove_head);                   // the version lives
}

/* §2.5:  a reader joins a drained count before its drainer's send, and a
 * rewrite defers more:  the forget removes only what was sent, keeping
 * the count, its holder and the later entry for the next drain, which
 * sends that entry alone */
void ocnt_forget_names_what_it_sent()
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3100, 0}, false,
				     ro, fx));
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  ASSERT_TRUE(d.drained);
  ASSERT_EQ(1u, d.deferred.size());
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW2));		// before the send
  fx = {};
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3200, 0}, false,
				     ro, fx));
  cls_rgw_fsio_effects ffx;
  ASSERT_EQ(0, fsio::ocnt_forget(ih, {d.deferred[0].clone}, ffx));
  ASSERT_TRUE(ih.ocnt);
  EXPECT_TRUE(ih.ocnt->holders.count(GW2));
  ASSERT_EQ(1u, ih.ocnt->deferred.size());
  EXPECT_EQ((cls_rgw_fsio_id{3200, 0}), ih.ocnt->deferred[0].clone);
  fsio::ocnt_drain d2;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW2, d2));
  ASSERT_TRUE(d2.drained);
  ASSERT_EQ(1u, d2.deferred.size()) << "a sent entry sent again";
  ffx = {};
  ASSERT_EQ(0, fsio::ocnt_forget(ih, {d2.deferred[0].clone}, ffx));
  EXPECT_FALSE(ih.ocnt);
}

TEST(cls_rgw_fsio_versioned, ocnt_forget_names_what_it_sent)
{
  ocnt_forget_names_what_it_sent();
}

TEST(cls_rgw_fsio_versioned, A13_rewrite_version_defers)
{
  a13_rewrite_version_defers();
}

/* …a rewrite that reuses its tail records no manifest (§3.6, Y2) */
TEST(cls_rgw_fsio_versioned, rewrite_version_keep_tail_records_no_manifest)
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3101, 0}, true,
				     ro, fx));
  EXPECT_TRUE(ro.keep_tail);
  ASSERT_EQ(1u, fx.clones.size());
  EXPECT_EQ(0u, fx.clones[0].record.manifest.length());
  ASSERT_EQ(1u, ih.ocnt->deferred.size());
  EXPECT_EQ(0u, ih.ocnt->deferred[0].manifest.length());
}

/* …with no open count, the rewrite collects as it always has */
TEST(cls_rgw_fsio_versioned, rewrite_version_without_open_count_collects)
{
  auto ih = instance_head("C1");
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3102, 0}, false,
				     ro, fx));
  EXPECT_FALSE(ro.keep_tail);
  EXPECT_TRUE(fx.clones.empty());
  EXPECT_TRUE(ih.exists);
}

TEST(cls_rgw_fsio_versioned, ocnt_expire_removes_only_the_dead)
{
  auto ih = instance_head("C1");
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW2));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::remove_version(ih, cls_rgw_fsio_id{3000, 0}, ro, fx));
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_expire(ih, {I1}, d));
  EXPECT_FALSE(d.drained);
  EXPECT_TRUE(d.left) << "its content, for the other";
  ASSERT_EQ(0, fsio::ocnt_expire(ih, {I2}, d));
  EXPECT_TRUE(d.drained);
  EXPECT_FALSE(d.left);
}

/* §4.3a, 1.2:  a reader that leaves is told of content the version keeps for
 * those that remain, and only of that */
TEST(cls_rgw_fsio_versioned, a_leaving_reader_is_told_what_it_leaves)
{
  auto ih = instance_head("C1");
  for (const auto& h : {GW1, GW2}) {
    ASSERT_EQ(0, fsio::ocnt_add(ih, h));
  }
  fsio::ocnt_drain d;
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  EXPECT_FALSE(d.left) << "nothing deferred";
  ASSERT_EQ(0, fsio::ocnt_add(ih, GW1));
  fsio::remove_out ro;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::rewrite_version(ih, cls_rgw_fsio_id{3000, 0}, false, ro,
				     fx));
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW1, d));
  EXPECT_TRUE(d.left);
  EXPECT_FALSE(d.drained);
  ASSERT_EQ(0, fsio::ocnt_remove(ih, GW2, d));
  EXPECT_FALSE(d.left);
  EXPECT_TRUE(d.drained);
}

TEST(cls_rgw_fsio_versioned, join_binds_to_the_named_instance)
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  fsio::join_in in{GW1, next_seq(), false, 1, 10, {}, "I1"};
  ASSERT_EQ(0, fsio::join(h, in, out, fx));
  const auto* e = h.hdr->find(out.bound);
  ASSERT_TRUE(e);
  EXPECT_EQ(cls_rgw_fsio_manifest_at::INSTANCE, e->manifest_at);
  EXPECT_EQ("I1", e->instance);
  /* a writer allocates the shadow;  the gateway clones the instance */
  fsio::join_out wout;
  cls_rgw_fsio_effects wfx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, wout, wfx));
  EXPECT_TRUE(wout.construct);
  EXPECT_TRUE(wfx.clones.empty());
  /* the OLH now names I2:  a new current generation */
  fsio::join_out rout;
  cls_rgw_fsio_effects rfx;
  ASSERT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}, "I2"}, rout, rfx));
  EXPECT_EQ("I2", h.hdr->cur_instance);
  EXPECT_FALSE(h.hdr->cur_shadow);
  EXPECT_NE(out.bound, rout.bound);
}

TEST(cls_rgw_fsio_versioned, leave_records_the_publish_intent)
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  EXPECT_TRUE(lout.publishing);
  EXPECT_EQ(77u, lout.olh_epoch);
  const auto* e = h.hdr->find(out.bound);
  ASSERT_TRUE(e && e->publishing);
  EXPECT_EQ("I2", e->publishing->instance);
  EXPECT_EQ("tok", e->publishing->token);
}

TEST(cls_rgw_fsio_versioned, publish_sets_the_shadow_published_at_its_instance)
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  join_reader(h, GW2, "I1");                       // binds I1's entry
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.versioned = true;
  in.caller = GW2;                            // not the publisher
  in.shadow = out.bound;
  fsio::replace_out rout;
  cls_rgw_fsio_effects rfx;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::replace_head(h, in, rout, rfx));
  in.caller = GW1;
  ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
  EXPECT_TRUE(rfx.clones.empty());                 // nothing superseded
  EXPECT_FALSE(h.hdr->cur_shadow);
}

TEST(cls_rgw_fsio_versioned, complete_admits_only_a_dead_publisher)
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  auto c0 = join_reader(h, GW2, "I1");
  ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, out.bound, 1));  // keeps the entry
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.versioned = true;
  in.complete = true;
  in.caller = EXPIRER;
  in.shadow = out.bound;
  fsio::replace_out rout;
  cls_rgw_fsio_effects rfx;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::replace_head(h, in, rout, rfx));    // GW1 is alive
  in.expired = {I1};
  ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
  const auto* e = h.hdr->find(out.bound);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::PUBLISHED, e->state);
  EXPECT_EQ("I2", e->instance);
  EXPECT_EQ(0u, h.bound(out.bound).writers);       // the dead writer's open
}

/* P7 (2026-12-27):  a completion removing the writer open of an
 * incarnation it names declared dead fences it whole, so its zombie does
 * not open again;  one only presumed dead is left unfenced */
void complete_fences_writers()
{
  for (const bool declared : {false, true}) {
    auto h = olh();
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {},
					"I1"}, out, fx));
    ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
    auto c0 = join_reader(h, GW2, "I1");
    ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, out.bound, 1));
    fsio::publish_intent intent{"I2", "tok", 77};
    fsio::leave_out lout;
    cls_rgw_fsio_effects lfx;
    ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout,
			     lfx, &intent));
    fsio::replace_in in;
    in.mode = fsio::replace_mode::PUBLISH;
    in.versioned = true;
    in.complete = true;
    in.caller = EXPIRER;
    in.shadow = out.bound;
    if (declared) {
      in.expired.add_declared(I1);
    } else {
      in.expired = {I1};
    }
    fsio::replace_out rout;
    cls_rgw_fsio_effects rfx;
    ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
    const uint64_t fenced = h.opens.contains(I1) ? h.opens.at(I1).fenced : 0;
    EXPECT_EQ(declared ? fsio::expired_t::EVERY : 0u, fenced)
      << "declared " << declared;
  }
}

TEST(cls_rgw_fsio_versioned, complete_fences_writers)
{
  complete_fences_writers();
}

/* W6 (2026-12-27):  a pass that took a dead publisher's versioned publish
 * over completes it, naming only the dead publisher in `expired`:  the
 * publisher is now the pass itself, and its completion is accepted */
void complete_takes_own_takeover()
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"},
				  out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  auto c0 = join_reader(h, GW2, "I1");
  ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, out.bound, 1));  // keeps the entry
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx,
			   &intent));
  {
    fsio::expire_out eout;
    cls_rgw_fsio_effects efx;
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, efx));
  }
  const auto* e = h.hdr->find(out.bound);
  ASSERT_TRUE(e && e->publishing);
  ASSERT_EQ(EXPIRER, e->publishing->publisher);
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.versioned = true;
  in.complete = true;
  in.caller = EXPIRER;
  in.shadow = out.bound;
  in.expired = {I1};
  fsio::replace_out rout;
  cls_rgw_fsio_effects rfx;
  ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
  e = h.hdr->find(out.bound);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::PUBLISHED, e->state);
  EXPECT_EQ("I2", e->instance);
}

TEST(cls_rgw_fsio_versioned, complete_takes_own_takeover)
{
  complete_takes_own_takeover();
}

/* W7:  every versioned leave returns the version of the content the open
 * read, so a gateway removes itself from a version a publisher counted
 * it in (design §2.5, §3.4) */
void w7_leave_returns_the_version_read()
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  auto c0 = join_reader(h, GW2, "I1");
  auto c1 = join_reader(h, GW3, "I1");
  ASSERT_EQ(0, fsio::rebind(h, GW2, next_seq(), c0, out.bound, 1));   // follows
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  EXPECT_EQ("I2", lout.instance);
  fsio::leave_out f;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), out.bound, false, {}, f, lfx));
  EXPECT_EQ("I2", f.instance);                     // a publishing shadow's
  fsio::leave_out r;
  ASSERT_EQ(0, fsio::leave(h, GW3, next_seq(), c1, false, {}, r, lfx));
  EXPECT_EQ("I1", r.instance);                     // its entry's version
}

TEST(cls_rgw_fsio_versioned, W7_leave_returns_the_version_read)
{
  w7_leave_returns_the_version_read();
}

/* W7:  no follower arrives between the publisher's read of the readers
 * and the publish (design §3) */
void w7_rebind_into_publishing_waits()
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  auto c0 = join_reader(h, GW2, "I1");
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::rebind(h, GW2, next_seq(), c0, out.bound, 1));
}

TEST(cls_rgw_fsio_versioned, W7_rebind_into_publishing_waits)
{
  w7_rebind_into_publishing_waits();
}

/* V1:  a versioned finalize of a publishing shadow proceeds only after
 * the publisher's claim, the recorded one, is aborted (design §3.7) */
void v1_finalize_requires_the_aborted_claim()
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  fsio::publish_intent to_intent{"I3", "tok3", 78};
  cls_rgw_fsio_id to;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::fenced_finalize(h, EXPIRER, out.bound, {I1}, to,
				  &to_intent));            // not aborted
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::fenced_finalize(h, EXPIRER, out.bound, {I1}, to,
				  &to_intent, "I9"));      // another claim
  EXPECT_EQ(0, fsio::fenced_finalize(h, EXPIRER, out.bound, {I1}, to,
				     &to_intent, "I2"));
}

TEST(cls_rgw_fsio_versioned, V1_finalize_requires_the_aborted_claim)
{
  v1_finalize_requires_the_aborted_claim();
}

/* §3.7 step 4:  a resumed versioned finalize whose `to` was never
 * written publishes under a fresh claim:  the takeover with an intent
 * replaces `to`'s, once the recorded one is aborted */
void resume_replaces_the_claim()
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  fsio::publish_intent i3{"I3", "tok3", 78};
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, out.bound, {I1}, to,
				     &i3, "I2"));
  constexpr cls_rgw_fsio_handle EXPIRER2{101, 0};
  fsio::publish_intent i4{"I4", "tok4", 79};
  cls_rgw_fsio_id to2;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::fenced_finalize(h, EXPIRER2, out.bound, {I1, IX}, to2,
				  &i4, "I9"));             // another claim
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER2, out.bound, {I1, IX}, to2,
				     &i4, "I3"));
  EXPECT_EQ(to, to2);
  const auto* t = h.hdr->find(to);
  ASSERT_TRUE(t && t->publishing);
  EXPECT_EQ("I4", t->publishing->instance);
  EXPECT_EQ("tok4", t->publishing->token);
  EXPECT_EQ(79u, t->publishing->olh_epoch);
}

TEST(cls_rgw_fsio_versioned, resume_replaces_the_claim)
{
  resume_replaces_the_claim();
}

/* V2:  completing a publish the expirer took over removes the dead
 * writer's open (design §4.2) */
void v2_complete_after_takeover_removes_the_dead_writer()
{
  auto h = olh();
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"}, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  join_reader(h, GW2, "I1");                       // keeps the header
  fsio::publish_intent intent{"I2", "tok", 77};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx, &intent));
  {
    fsio::expire_out eout;
    cls_rgw_fsio_effects efx;
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, efx));
  }
  fsio::replace_in in;
  in.mode = fsio::replace_mode::PUBLISH;
  in.versioned = true;
  in.complete = true;
  in.caller = EXPIRER;
  in.shadow = out.bound;
  in.expired = {I1, IX};
  fsio::replace_out rout;
  cls_rgw_fsio_effects rfx;
  ASSERT_EQ(0, fsio::replace_head(h, in, rout, rfx));
  EXPECT_EQ(0u, h.bound(out.bound).writers);
  EXPECT_EQ(nullptr, h.find(GW1));    // its last_seq kept until grace (Z22)
}

TEST(cls_rgw_fsio_versioned, V2_complete_after_takeover_removes_the_dead_writer)
{
  v2_complete_after_takeover_removes_the_dead_writer();
}

/* §2.5a:  versioning enabled over content FSIO has open makes it the null
 * version in place:  an fsio_join naming null binds to the same chunk-set entry
 * at HEAD and starts no generation */
void null_is_the_heads_content()
{
  auto h = head("C0");
  h.olh = true;
  auto s = construct(h, GW1);                      // unversioned:  no instance
  auto c0 = join_reader(h, GW1);
  auto c0n = join_reader(h, GW2, "null");          // versioning now enabled
  EXPECT_EQ(c0, c0n);
  ASSERT_TRUE(h.hdr->cur_shadow);
  EXPECT_EQ(s, *h.hdr->cur_shadow);                // no new generation
  int published = 0;
  for (const auto& e : h.hdr->chunk_sets) {
    published += e.state == state::PUBLISHED;
  }
  EXPECT_EQ(1, published);
}

TEST(cls_rgw_fsio_versioned, null_is_the_heads_content)
{
  null_is_the_heads_content();
}

/* §2.5a:  removing the null version with readers bound retires the HEAD
 * chunk-set entry with a leaf clone and keeps the tail */
void null_removal_retires_the_head_chunk_set()
{
  auto h = head("C0");
  h.olh = true;
  auto c0 = join_reader(h, GW1, "null");
  fsio::replace_in in;
  in.mode = fsio::replace_mode::REMOVE_NULL;
  in.r = cls_rgw_fsio_id{3000, 0};
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
  EXPECT_TRUE(out.keep_tail);
  EXPECT_EQ(1u, fx.clones.size());                 // the leaf clone
  const auto* e = h.hdr->find(c0);
  ASSERT_TRUE(e);
  EXPECT_EQ(state::RETIRED, e->state);
  EXPECT_EQ(cls_rgw_fsio_manifest_at::CLONE, e->manifest_at);
}

TEST(cls_rgw_fsio_versioned, null_removal_retires_the_head_chunk_set)
{
  null_removal_retires_the_head_chunk_set();
}

/* W42 (§3.5):  the null version removed, or replaced by a suspended
 * bucket's PUT, under a writer, one that has written or not:  its
 * attributes as it went are in the record its session publishes from */
void null_version_gone_keeps_its_attributes()
{
  for (const auto mode : {fsio::replace_mode::REMOVE_NULL,
			  fsio::replace_mode::SUPERSEDE}) {
    for (const bool written : {false, true}) {
      auto h = head("C0");
      h.olh = true;
      h.lineage_tag = "L0";
      fsio::join_out jo;
      cls_rgw_fsio_effects fx;
      fsio::join_in ji{GW1, next_seq(), true, 1, 10, {}};
      ji.instance = "null";
      ASSERT_EQ(0, fsio::join(h, ji, jo, fx));
      if (written) {
	fsio::construct_out co;
	ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), jo.bound, {}, true},
				     co, fx));
	h.hdr->find(co.bound)->shadow->parent_lineage_tag = "L0";
      }
      h.attrs.identity = cls_rgw_fsio_identity{1000, 1001, 0100604};
      h.attrs.user_meta["user.rgw.x-amz-meta-k"] = "v";
      fsio::replace_in in;
      in.mode = mode;
      in.r = cls_rgw_fsio_id{3000, 0};
      fsio::replace_out out;
      ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
      const auto r = h.replaced.find("L0");
      ASSERT_NE(h.replaced.end(), r) << int(mode) << written;
      ASSERT_TRUE(r->second.parent_attrs) << int(mode) << written;
      const auto& pa = *r->second.parent_attrs;
      EXPECT_EQ(0100604u, pa.identity.mode);
      EXPECT_EQ(1000u, pa.identity.uid);
      EXPECT_EQ(1u, pa.user_meta.count("user.rgw.x-amz-meta-k"));
    }
  }
}

TEST(cls_rgw_fsio_versioned, null_version_gone_keeps_its_attributes)
{
  null_version_gone_keeps_its_attributes();
}

/* every check's tests fail without it */
/* a time n seconds after the epoch */
ceph::real_time secs(uint64_t n)
{
  return ceph::real_time(std::chrono::seconds(n));
}

/* DECISIONS 2026-12-22, W4 row 4:  a writer's first data write records
 * the session written, at the construct;  a creation's shadow, built at
 * its join, is written once its writer's first write constructs nothing */
TEST(cls_rgw_fsio_size, a_first_write_records_the_session_written)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  EXPECT_TRUE(h.hdr->find(s)->shadow->data_written);
  cls_rgw_fsio_head c;			// a create's shadow, not yet written
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(c, GW1, fsio::create_mode::UNCHECKED, out, fx));
  ASSERT_EQ(0, fsio::ready(c, GW1, out.bound, {{0, 0}}));
  ASSERT_FALSE(c.hdr->find(out.bound)->shadow->data_written);
  fsio::construct_out co;			// its first data write
  ASSERT_EQ(0, fsio::construct(c, {GW1, next_seq(), out.bound, {}, true}, co,
			       fx));
  EXPECT_FALSE(co.construct) << "built already, at the join";
  EXPECT_TRUE(c.hdr->find(out.bound)->shadow->data_written);
}

/* §4.1:  a truncate is a data write;  its size and
 * time are the record's (the recovery core 2.3), not the head's */
TEST(cls_rgw_fsio_size, truncate_is_a_data_write)
{
  cls_rgw_fsio_head h;			// a create's shadow, not yet written
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  const auto s = out.bound;
  ASSERT_FALSE(h.hdr->find(s)->shadow->data_written);
  fsio::truncate_out tout;
  ASSERT_EQ(0, fsio::truncate(h, GW1, next_seq(), s, 60, tout));
  EXPECT_TRUE(h.hdr->find(s)->shadow->data_written);
}

/* A1, §2.2:  a sequenced call:  a resend of the same number changes
 * nothing and returns already applied */
TEST(cls_rgw_fsio_size, truncate_is_sequenced)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  const auto seq = next_seq();
  fsio::truncate_out tout;
  ASSERT_EQ(0, fsio::truncate(h, GW1, seq, s, 60, tout));
  EXPECT_FALSE(tout.already_applied);
  ceph::buffer::list before;
  encode(h, before);
  ASSERT_EQ(0, fsio::truncate(h, GW1, seq, s, 60, tout));
  EXPECT_TRUE(tout.already_applied);
  ceph::buffer::list after;
  encode(h, after);
  EXPECT_TRUE(before.contents_equal(after)) << "a resend changed the head";
}

/* §4.4 (2026-12-05):  a truncate of the session that is the name's view
 * says so, a resend included, for the gateway's invalidation;  an
 * unlinked generation's session is never the view (§3.6) */
TEST(cls_rgw_fsio_size, truncate_says_whether_it_is_the_view)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  const auto seq = next_seq();
  fsio::truncate_out tout;
  ASSERT_EQ(0, fsio::truncate(h, GW1, seq, s, 60, tout));
  EXPECT_TRUE(tout.view);
  ASSERT_EQ(0, fsio::truncate(h, GW1, seq, s, 60, tout));
  EXPECT_TRUE(tout.already_applied);
  EXPECT_TRUE(tout.view);

  auto h2 = head("C0");
  const auto s2 = construct(h2, GW1);
  ASSERT_EQ(0, nfs_unlink(h2));
  ASSERT_EQ(0, fsio::truncate(h2, GW1, next_seq(), s2, 10, tout));
  EXPECT_FALSE(tout.view);
}

/* W14:  a publishing shadow's size is final:  a truncate returns
 * ERR_FSIO_BUSY and changes nothing */
TEST(cls_rgw_fsio_size, publishing_refuses_a_truncate)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  leave_writer(h, GW1, s);             // the open stays, the shadow publishing
  ceph::buffer::list before;
  encode(h, before);
  fsio::truncate_out tout;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::truncate(h, GW1, next_seq(), s, 10, tout));
  ceph::buffer::list after;
  encode(h, after);
  EXPECT_TRUE(before.contents_equal(after));
}

/* only a handle with a writer open on the shadow truncates it */
TEST(cls_rgw_fsio_size, only_a_writer_truncates)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  join_reader(h, GW2);
  fsio::truncate_out tout;
  EXPECT_EQ(-EINVAL, fsio::truncate(h, GW2, next_seq(), s, 10, tout));
  EXPECT_EQ(-EINVAL, fsio::truncate(h, GW1, next_seq(),
				    cls_rgw_fsio_id{999, 9}, 10, tout));
}

/* A2, §2.2:  fsio_ready is idempotent by its effect:  a repeat finds the
 * shadow ready, succeeds and changes nothing, extent included */
TEST(cls_rgw_fsio_repeat, ready_repeat_changes_nothing)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  ASSERT_EQ(0, fsio::extend(h, GW1, s, {5, 7}));
  const auto extent = h.hdr->find(s)->shadow->extent;
  EXPECT_EQ(0, fsio::ready(h, GW1, s, {{0, 0}}));
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, h.hdr->find(s)->state);
  EXPECT_EQ(extent, h.hdr->find(s)->shadow->extent);
}

/* …but a shadow that has moved on is a stale view:  EINVAL */
TEST(cls_rgw_fsio_repeat, ready_after_freezing_is_einval)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  leave_writer(h, GW1, s);             // publishing
  EXPECT_EQ(-EINVAL, fsio::ready(h, GW1, s, {{0, 0}}));
}

/* A3, §2.2:  fsio_publish_release is idempotent by its effect:  a repeat
 * finds the shadow ready with no publish recorded */
TEST(cls_rgw_fsio_repeat, release_repeat_changes_nothing)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, fsio::publish_release(h, GW1, s));
  EXPECT_EQ(0, fsio::publish_release(h, GW1, s));
  const auto* e = h.hdr->find(s);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, e->state);
  EXPECT_FALSE(e->publishing);
}

/* …but after the shadow has published, the publish is no longer the
 * caller's:  CONFLICT, every publisher call's one answer (2026-12-27) */
TEST(cls_rgw_fsio_repeat, release_after_publish_conflicts)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  join_reader(h, GW2);                 // keeps the published entry
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, publish(h, GW1, s));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::publish_release(h, GW1, s));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::retarget(h, GW1, s, "I3"));
}

/* §3.6, Y2:  a tail-keeping supersede (an append, a copy onto itself)
 * still retires the bound chunk set, but its record names no manifest,
 * so its drain collects the clone and never the live object's tail;  the
 * GC tag is kept */
void a26_keep_tail_records_no_manifest()
{
  for (bool keep : {false, true}) {
    auto h = head("C0");
    const auto p = join_reader(h, GW1);
    fsio::replace_in in;
    in.mode = fsio::replace_mode::SUPERSEDE;
    in.r = cls_rgw_fsio_id{2000, 0};
    in.keep_tail = keep;
    fsio::replace_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
    EXPECT_TRUE(out.keep_tail);
    EXPECT_EQ(cls_rgw_fsio_cs_state::RETIRED, h.hdr->find(p)->state);
    ASSERT_EQ(1u, fx.clones.size());
    const auto& rec = fx.clones[0].record;
    EXPECT_EQ(keep ? 0u : 2u, rec.manifest.length()) << "keep_tail " << keep;
    EXPECT_EQ("t0", rec.gc_tag);
  }
}

TEST(cls_rgw_fsio_supersede, keep_tail_records_no_manifest)
{
  a26_keep_tail_records_no_manifest();
}

/* §3.6:  a tail shared by a run of tail-keeping writes is collected after
 * its last reader:  the next replacement keeps it in a chunk set that
 * drains once every sharer is gone, reported by the last one's forget */
void shared_tail_after_last_reader()
{
  auto h = head("C0");
  auto keep = [&](uint64_t r) {
    fsio::replace_in in;
    in.mode = fsio::replace_mode::SUPERSEDE;
    in.r = cls_rgw_fsio_id{r, 0};
    in.keep_tail = true;
    fsio::replace_out out;
    cls_rgw_fsio_effects fx;
    EXPECT_EQ(0, fsio::replace_head(h, in, out, fx));
  };
  const auto p0 = join_reader(h, GW1);
  keep(2000);                          // a copy onto itself:  p0 shares
  const auto p1 = join_reader(h, GW2);
  keep(2001);                          // again:  p1 shares
  ASSERT_TRUE(h.hdr->find(p0)->shares_tail);
  ASSERT_TRUE(h.hdr->find(p1)->shares_tail);
  /* a PUT:  nothing bound to the head, but the sharers hold the tail */
  fsio::replace_in in;
  in.mode = fsio::replace_mode::SUPERSEDE;
  in.r = cls_rgw_fsio_id{2002, 0};
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
  ASSERT_TRUE(out.keep_tail);
  ASSERT_EQ(1u, fx.clones.size());
  EXPECT_EQ(2u, fx.clones[0].record.manifest.length());   // the full record
  const cls_rgw_fsio_chunk_set* t = nullptr;
  for (const auto& e : h.hdr->chunk_sets) {
    if (e.clone && *e.clone == cls_rgw_fsio_id{2002, 0}) {
      t = &e;
    }
  }
  ASSERT_TRUE(t);
  const auto tid = t->id;
  EXPECT_FALSE(h.hdr->find(p0)->shares_tail);
  /* the sharers drain;  the holder waits until both are forgotten */
  fsio::leave_out l;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), p0, false, {}, l, fx));
  ASSERT_EQ(std::optional{p0}, l.drained);
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), p1, false, {}, l, fx));
  ASSERT_EQ(std::optional{p1}, l.drained);
  EXPECT_FALSE(h.hdr->find(tid)->drained);
  std::optional<cls_rgw_fsio_id> next;
  ASSERT_EQ(0, fsio::forget(h, p0, fx, &next));
  EXPECT_FALSE(next);
  ASSERT_EQ(0, fsio::forget(h, p1, fx, &next));
  ASSERT_EQ(std::optional{tid}, next);  // the last sharer's forget
  EXPECT_TRUE(h.hdr->find(tid)->drained);
}

TEST(cls_rgw_fsio_supersede, shared_tail_after_last_reader)
{
  shared_tail_after_last_reader();
}

/* A18, §3.3:  W12's revalidate in a versioned bucket:  a reader left on
 * an old version rebinds to the current version's published chunk set,
 * which is at INSTANCE */
TEST(cls_rgw_fsio_rebind, versioned_to_published)
{
  auto h = head("C0");
  const auto p1 = join_reader(h, GW1, "v1");
  const auto p2 = join_reader(h, GW2, "v2");   // the OLH relinked to v2
  ASSERT_NE(p1, p2);
  fsio::rebind_out out;
  ASSERT_EQ(0, fsio::rebind(h, GW1, next_seq(), p1, p2, 1, &out));
  EXPECT_EQ(2u, h.bound(p2).readers);
  EXPECT_FALSE(h.hdr->find(p1));        // published, nothing bound:  gone
  EXPECT_FALSE(out.drained);
}

/* W7 with a null current version:  the header cannot tell versioning
 * suspended from enabled, and enabled, the publish makes a new version
 * whose open count holds the readers the publisher reads;  so a rebind
 * into the publishing shadow waits (found by the model's
 * skip-H3_TRACKING_ONLY_IS_REMOVED, 2026-11-19) */
TEST(cls_rgw_fsio_rebind, null_into_publishing_waits)
{
  auto h = head("C0");
  const auto p = join_reader(h, GW2, "null");
  fsio::join_out jout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "null"},
			  jout, fx));
  ASSERT_TRUE(jout.construct);
  ASSERT_EQ(0, fsio::ready(h, GW1, jout.bound, {{0, 0}}));
  leave_writer(h, GW1, jout.bound);     // publishing
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::rebind(h, GW2, next_seq(), p, jout.bound, 1));
}

/* A19, §3.4:  a rebind that empties a retired chunk set returns its
 * drain, as fsio_leave does;  the caller sends its GC entry */
TEST(cls_rgw_fsio_rebind, from_retired_drains)
{
  auto h = head("C0");
  const auto old = join_reader(h, GW1);
  ASSERT_EQ(0, supersede(h));           // an S3 PUT:  old retired
  ASSERT_EQ(cls_rgw_fsio_cs_state::RETIRED, h.hdr->find(old)->state);
  const auto cur = join_reader(h, GW2);
  fsio::rebind_out out;
  ASSERT_EQ(0, fsio::rebind(h, GW1, next_seq(), old, cur, 1, &out));
  ASSERT_TRUE(out.drained);
  EXPECT_EQ(old, *out.drained);
  EXPECT_TRUE(h.hdr->find(old)->drained);
}

/* round 26 (2026-12-02):  a handle that writes binds its readers to its
 * own shadow, a deferred generation's too;  another handle cannot, nor
 * can the writer once it has left */
void rebind_to_own_binding()
{
  auto h = head("C0");
  h.olh = true;		// versioned:  a deferred own shadow (D6 is stage 3's there)
  auto s1 = construct(h, GW1);
  ASSERT_EQ(0, supersede(h));           // an S3 PUT:  s1 deferred
  ASSERT_NE(h.hdr->cur_shadow, std::optional<cls_rgw_fsio_id>{s1});
  const auto cur = join_reader(h, GW1);	// the reader joined while writing
  const auto other = join_reader(h, GW2);
  EXPECT_EQ(-EINVAL, fsio::rebind(h, GW2, next_seq(), other, s1, 1));
  EXPECT_EQ(0, fsio::rebind(h, GW1, next_seq(), cur, s1, 1));
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[s1].readers);
}

TEST(cls_rgw_fsio_rebind, to_own_deferred_shadow)
{
  rebind_to_own_binding();
}

/* and a writer not yet constructed:  the content it joined, retired by an
 * S3 PUT, is where its handle's reader binds (§4.1, round 26) */
TEST(cls_rgw_fsio_rebind, to_own_unconstructed_writers_content)
{
  auto h = head("C0");
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}, {}}, w, fx));
  ASSERT_EQ(0, supersede(h));           // an S3 PUT:  w.bound retired
  ASSERT_NE(cls_rgw_fsio_cs_state::PUBLISHED, h.hdr->find(w.bound)->state);
  const auto cur = join_reader(h, GW1);	// the reader joined while writing
  ASSERT_NE(w.bound, cur);
  const auto other = join_reader(h, GW2);
  EXPECT_EQ(-EINVAL, fsio::rebind(h, GW2, next_seq(), other, w.bound, 1));
  EXPECT_EQ(0, fsio::rebind(h, GW1, next_seq(), cur, w.bound, 1));
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[w.bound].readers);
}

/* §4.7 rule 6 (2026-12-05):  fsio_rejoin.  An unwritten writer's join,
 * bound to the published content with no shadow */
cls_rgw_fsio_id unwritten_writer(cls_rgw_fsio_head& h,
				 const cls_rgw_fsio_handle& inc,
				 const std::string& instance = {})
{
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::join(h, {inc, next_seq(), true, 1, 10, {}, instance}, w,
			  fx));
  EXPECT_FALSE(w.construct);
  return w.bound;
}

int rejoin(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc,
	   const cls_rgw_fsio_id& cs, const cls_rgw_fsio_id& rcs,
	   uint32_t readers, fsio::rejoin_out& out, uint64_t seq = 0,
	   const std::string& instance = {})
{
  cls_rgw_fsio_effects fx;
  return fsio::rejoin(h, {inc, seq ? seq : next_seq(), cs, rcs, readers, {},
			  instance}, out, fx);
}

/* a write open before its first write follows an S3 overwrite as a new
 * open would, its reader with it;  what it left, bound by nothing,
 * drains */
TEST(cls_rgw_fsio_rejoin, follows_an_overwrite_with_its_reader)
{
  auto h = head("C0");
  const auto c0 = unwritten_writer(h, GW1);
  ASSERT_EQ(c0, join_reader(h, GW1));
  ASSERT_EQ(0, supersede(h));		// an S3 PUT:  c0 retired
  h.id_tag = "t1";
  fsio::rejoin_out out;
  ASSERT_EQ(0, rejoin(h, GW1, c0, c0, 1, out));
  EXPECT_NE(c0, out.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED, out.state);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[out.bound].writers);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[out.bound].readers);
  EXPECT_EQ(std::optional(c0), out.drained) << "the overwritten content";
  /* its first write builds from what it now reads */
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), out.bound, {}}, co, fx));
  EXPECT_TRUE(co.construct);
}

/* moved into another gateway's session by its construction (S1), the
 * writer is where a join binds:  its reader follows it there */
TEST(cls_rgw_fsio_rejoin, follows_another_gateways_session)
{
  auto h = head("C0");
  const auto c0 = unwritten_writer(h, GW2);
  ASSERT_EQ(c0, join_reader(h, GW2));
  const auto s1 = construct(h, GW1);	// GW2's writer moved with it
  ASSERT_EQ(1u, h.find(GW2)->chunk_sets[s1].writers);
  fsio::rejoin_out out;
  ASSERT_EQ(0, rejoin(h, GW2, c0, c0, 1, out));
  EXPECT_EQ(s1, out.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, out.state);
  EXPECT_TRUE(out.others);
  const auto& o = *h.find(GW2);
  EXPECT_EQ(1u, o.chunk_sets.at(s1).writers);
  EXPECT_EQ(1u, o.chunk_sets.at(s1).readers);
  EXPECT_FALSE(o.moved_from) << "its gateway reads there now";
  EXPECT_FALSE(o.chunk_sets.count(c0) && o.chunk_sets.at(c0).readers);
}

/* a writer that has written never moves:  on its session, a no-op;  on
 * one no longer current (after an NFS unlink), EINVAL */
TEST(cls_rgw_fsio_rejoin, a_written_writer_stays)
{
  auto h = head("C0");
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, supersede(h));		// D6:  the session carries
  h.id_tag = "t1";
  fsio::rejoin_out out;
  ASSERT_EQ(0, rejoin(h, GW1, s1, s1, 0, out));
  EXPECT_EQ(s1, out.bound);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[s1].writers);
  auto g = head("C0");
  const auto t1 = construct(g, GW1);
  ASSERT_EQ(0, nfs_unlink(g));
  fsio::rejoin_out x;
  EXPECT_EQ(-EINVAL, rejoin(g, GW1, t1, t1, 0, x));
}

/* a removed name with no session has nothing to follow:  the writer
 * keeps what it joined (rule 8) */
TEST(cls_rgw_fsio_rejoin, a_removed_name_keeps_it)
{
  auto h = head("C0");
  const auto c0 = unwritten_writer(h, GW1);
  ASSERT_EQ(0, remove(h));
  fsio::rejoin_out out;
  EXPECT_EQ(-ENOENT, rejoin(h, GW1, c0, c0, 0, out));
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[c0].writers);
}

/* versioned:  the OLH names a new version;  the writer and its reader
 * move to it, as a join naming it binds (§4.1, step 4) */
TEST(cls_rgw_fsio_rejoin, versioned_follows_a_new_version)
{
  auto h = olh();
  const auto c1 = unwritten_writer(h, GW1, "I1");
  ASSERT_EQ(c1, join_reader(h, GW1, "I1"));
  fsio::rejoin_out out;
  ASSERT_EQ(0, rejoin(h, GW1, c1, c1, 1, out, 0, "I2"));
  EXPECT_NE(c1, out.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED, out.state);
  const auto* e = h.hdr->find(out.bound);
  ASSERT_TRUE(e);
  EXPECT_EQ(std::optional<std::string>("I2"), e->instance);
  EXPECT_EQ("I2", h.hdr->cur_instance);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[out.bound].writers);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[out.bound].readers);
}

/* versioned:  another writer's session on the new version is where a
 * writer's join binds */
TEST(cls_rgw_fsio_rejoin, versioned_follows_a_session_on_the_new_version)
{
  auto h = olh();
  const auto c1 = unwritten_writer(h, GW1, "I1");
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}, "I2"},
				  w, fx));
  ASSERT_TRUE(w.construct);
  ASSERT_EQ(0, fsio::ready(h, GW2, w.bound, {{0, 0}}));
  fsio::rejoin_out out;
  ASSERT_EQ(0, rejoin(h, GW1, c1, c1, 0, out, 0, "I2"));
  EXPECT_EQ(w.bound, out.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, out.state);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[w.bound].writers);
}

/* versioned, rule 6 (2026-12-05):  moved into another gateway's session
 * by its construction (S1 (a)), then its last writer once that one
 * closed:  a rejoin naming a new version would strand the session's
 * written data;  it applies nothing and asks the gateway to publish it
 * first.  While the session has another writer it moves */
void rejoin_publishes_first()
{
  auto build = [](cls_rgw_fsio_head& h, cls_rgw_fsio_id& c1,
		  cls_rgw_fsio_id& s1) {
    c1 = unwritten_writer(h, GW2, "I1");
    fsio::join_out w;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"},
				    w, fx));
    s1 = w.bound;
    ASSERT_EQ(0, fsio::ready(h, GW1, s1, {{0, 0}}));
    fsio::truncate_out tout;
    ASSERT_EQ(0, fsio::truncate(h, GW1, next_seq(), s1, 5, tout));
    ASSERT_EQ(1u, h.find(GW2)->chunk_sets[s1].writers) << "S1 (a)";
  };
  auto h = olh();
  cls_rgw_fsio_id c1, s1;
  build(h, c1, s1);
  fsio::leave_out lout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s1, true, {}, lout, fx));
  ASSERT_FALSE(lout.publishing) << "GW2 is still its writer";
  ceph::buffer::list before;
  encode(h, before);
  fsio::rejoin_out out;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_PUBLISH_FIRST,
	    rejoin(h, GW2, c1, c1, 0, out, 0, "I2"));
  ceph::buffer::list after;
  encode(h, after);
  EXPECT_TRUE(before.contents_equal(after)) << "a refused rejoin changed the head";
  /* its close, as the gateway's publish first:  the session publishes */
  fsio::leave_out pout;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), c1, true, {}, pout, fx));
  EXPECT_TRUE(pout.publishing);
  EXPECT_EQ(s1, pout.left);

  auto g = olh();
  build(g, c1, s1);
  fsio::rejoin_out moved;
  ASSERT_EQ(0, rejoin(g, GW2, c1, c1, 0, moved, 0, "I2"));
  EXPECT_NE(s1, moved.bound);
  EXPECT_EQ(1u, g.bound(s1).writers) << "GW1 still publishes it";
}

TEST(cls_rgw_fsio_rejoin, publishes_first_rather_than_strand)
{
  rejoin_publishes_first();
}

/* Z22:  a resend applies nothing again */
TEST(cls_rgw_fsio_rejoin, resend_is_already_applied)
{
  auto h = head("C0");
  const auto c0 = unwritten_writer(h, GW1);
  ASSERT_EQ(0, supersede(h));
  h.id_tag = "t1";
  const auto seq = next_seq();
  fsio::rejoin_out out;
  ASSERT_EQ(0, rejoin(h, GW1, c0, c0, 0, out, seq));
  fsio::rejoin_out again;
  ASSERT_EQ(0, rejoin(h, GW1, c0, c0, 0, again, seq));
  EXPECT_TRUE(again.already_applied);
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[out.bound].writers);
}

/* §3.6:  a writer from before an NFS unlink never rejoins the file a
 * create made since */
void rejoin_keeps_unlinked()
{
  auto h = head("C0");
  const auto c0 = unwritten_writer(h, GW1);
  ASSERT_EQ(0, nfs_unlink(h));
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::UNCHECKED, w, fx));
  ASSERT_EQ(0, fsio::ready(h, GW2, w.bound, {{0, 0}}));
  fsio::rejoin_out out;
  EXPECT_EQ(-EINVAL, rejoin(h, GW1, c0, c0, 0, out));
  EXPECT_EQ(1u, h.find(GW1)->chunk_sets[c0].writers);
}

TEST(cls_rgw_fsio_rejoin, keeps_an_unlinked_files_writer)
{
  rejoin_keeps_unlinked();
}

/* A23, §3.5, Y16, Z14:  a writer's join records its identity and the
 * order it joined in;  the freeze records the publisher's identity */
TEST(cls_rgw_fsio_identity, join_and_freeze_record_it)
{
  auto h = head("C0");
  fsio::join_out j1, j2;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, {}, "alice"},
			  j1, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, j1.bound, {{0, 0}}));
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}, {}, "bob"},
			  j2, fx));
  const auto& a = h.find(GW1)->chunk_sets[j1.bound];
  const auto& b = h.find(GW2)->chunk_sets[j2.bound];
  EXPECT_EQ("alice", a.writer_identity);
  EXPECT_EQ("bob", b.writer_identity);
  EXPECT_LT(a.joined_seq, b.joined_seq);           // bob joined later

  /* alice leaves, bob is the last writer:  his freeze names him */
  fsio::leave_out lo;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), j1.bound, true, {}, lo, fx));
  EXPECT_FALSE(lo.publishing);
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), j2.bound, true, {}, lo, fx));
  ASSERT_TRUE(lo.publishing);
  EXPECT_EQ("bob", h.hdr->find(j2.bound)->publishing->identity);
}

/* …a fenced finalize publishes under the dead writer that joined last,
 * recorded in both publishing records, so a finalizer that takes over
 * has it though the writers' records are gone */
TEST(cls_rgw_fsio_identity, finalize_records_the_last_joined)
{
  constexpr cls_rgw_fsio_handle EXPIRER2{101, 0};
  auto h = head("C0");
  fsio::join_out j1, j2;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, {}, "alice"},
			  j1, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, j1.bound, {{0, 0}}));
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}, {}, "bob"},
			  j2, fx));
  cls_rgw_fsio_id to, to2;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, j1.bound, {I1, I2}, to));
  EXPECT_EQ("bob", h.hdr->find(to)->publishing->identity);
  EXPECT_EQ("bob", h.hdr->find(j1.bound)->publishing->identity);
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER2, j1.bound, {I1, I2, IX},
				     to2));
  EXPECT_EQ(to, to2);
  EXPECT_EQ("bob", h.hdr->find(to)->publishing->identity);
}

/* …a later write open with another identity updates the writer's count;
 * a handle with no writer there gets EINVAL */
TEST(cls_rgw_fsio_identity, writer_identity_updates_a_writer)
{
  auto h = head("C0");
  fsio::join_out j;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, {}, "alice"},
			  j, fx));
  ASSERT_EQ(0, fsio::writer_identity(h, GW1, j.bound, "carol"));
  EXPECT_EQ("carol", h.find(GW1)->chunk_sets[j.bound].writer_identity);
  EXPECT_EQ(0, fsio::writer_identity(h, GW1, j.bound, "carol"));   // a repeat
  const auto r = join_reader(h, GW2);
  EXPECT_EQ(-EINVAL, fsio::writer_identity(h, GW2, r, "dave"));
}

/* A11, §3.1:  the join's reply carries what the joining gateway needs,
 * as the join saw it:  the bound chunk set's state, whether another
 * handle is bound, and a shadow's highest run */
TEST(cls_rgw_fsio_join_reply, carries_what_the_gateway_needs)
{
  auto h = head("C0");
  fsio::join_out w1;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}}, w1, fx));
  ASSERT_TRUE(w1.construct);
  EXPECT_EQ(cls_rgw_fsio_cs_state::CONSTRUCTING, w1.state);
  EXPECT_FALSE(w1.others);                         // alone
  EXPECT_FALSE(w1.last_run);                       // nothing reserved yet
  ASSERT_EQ(0, fsio::ready(h, GW1, w1.bound, {{0, 3}}));
  ASSERT_EQ(0, fsio::extend(h, GW1, w1.bound, {8, 9}));

  fsio::join_out w2;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, w2, fx));
  EXPECT_EQ(w1.bound, w2.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, w2.state);
  EXPECT_TRUE(w2.others);                          // GW1's writer
  ASSERT_TRUE(w2.last_run);
  EXPECT_EQ((cls_rgw_fsio_run{8, 9}), *w2.last_run);

  /* D4:  a reader joins the session with data written */
  fsio::join_out r;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {}}, r, fx));
  EXPECT_EQ(w1.bound, r.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::READY, r.state);
  /* a reader with no session:  the published chunk set, no shadow record */
  auto g = head("C0");
  fsio::join_out p;
  ASSERT_EQ(0, fsio::join(g, {GW3, next_seq(), false, 1, 10, {}}, p, fx));
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED, p.state);
  EXPECT_FALSE(p.last_run);
}

/* §3.1 step 4:  a reader joining with the instance a publish in flight
 * has linked binds to the publishing shadow, counted by its own ocnt_add;
 * a new generation there gave the instance two published entries */
void join_binds_linked_publish()
{
  auto h = head("C0");
  const auto p1 = join_reader(h, GW2, "v1");
  fsio::join_out jout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "v1"},
			  jout, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, jout.bound, {{0, 0}}));
  fsio::publish_intent pi{"v2", "t1"};
  fsio::leave_out lout;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), jout.bound, true, {}, lout,
			   fx, &pi));
  ASSERT_TRUE(lout.publishing);
  /* the OLH now names v2:  a new open joins with it, no wait */
  fsio::join_out rout;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {}, "v2"},
			  rout, fx));
  EXPECT_EQ(jout.bound, rout.bound);
  EXPECT_EQ(std::optional{jout.bound}, h.hdr->cur_shadow);
  EXPECT_EQ("v1", h.hdr->cur_instance);
  /* a reader of v1 still waits (W7) */
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::join(h, {GW2, next_seq(), false, 1, 10, {}, "v1"}, rout, fx));
  (void)p1;
}

TEST(cls_rgw_fsio_join, linked_publish_binds_its_shadow)
{
  join_binds_linked_publish();
}

/* …but not a publish onto the null version (a suspended bucket's), which
 * has no link:  the OLH names the null version before it lands, and a
 * reader joining with it binds the published content (found by the
 * cluster tier, cluster-v-wr-2 walk 140) */
TEST(cls_rgw_fsio_join, publish_onto_null_is_not_linked)
{
  auto h = head("C0");
  fsio::join_out jout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "v1"},
			  jout, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, jout.bound, {{0, 0}}));
  leave_writer(h, GW1, jout.bound);     // publishing, onto the head
  fsio::join_out rout;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {}, "null"},
			  rout, fx));
  EXPECT_NE(jout.bound, rout.bound);
  EXPECT_EQ(cls_rgw_fsio_cs_state::PUBLISHED,
	    h.hdr->find(rout.bound)->state);
}

/* …a deferred generation's shadow too:  an S3 delete of the version the
 * writer opened lands between the reader's count and its join */
TEST(cls_rgw_fsio_join, linked_publish_of_a_deferred_generation)
{
  auto h = head("C0");
  h.olh = true;				// a versioned bucket's:  no live session (D6)
  fsio::join_out jout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "v1"},
			  jout, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, jout.bound, {{0, 0}}));
  fsio::publish_intent pi{"v2", "t1"};
  fsio::leave_out lout;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), jout.bound, true, {}, lout,
			   fx, &pi));
  ASSERT_TRUE(lout.publishing);
  ASSERT_EQ(0, supersede(h));           // the generation deferred
  ASSERT_FALSE(h.hdr->cur_shadow);
  fsio::join_out rout;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {}, "v2"},
			  rout, fx));
  EXPECT_EQ(jout.bound, rout.bound);
  int published_at_v2 = 0;
  for (const auto& e : h.hdr->chunk_sets) {
    published_at_v2 += e.state == cls_rgw_fsio_cs_state::PUBLISHED &&
      e.instance && *e.instance == "v2";
  }
  EXPECT_EQ(0, published_at_v2);
}

/* §4.1, S1 (a):  a writer moved before its first write holds a reader
 * count on the chunk set it joined, which its gateway still reads:  an S3
 * PUT retires it with its content, not collected;  the writer's own
 * construct gives the count up */
void moved_writer_reads_what_it_joined()
{
  auto h = head("C0");
  fsio::join_out j1, j2;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}}, j1, fx));
  ASSERT_EQ(0, fsio::join(h, {GW2, next_seq(), true, 1, 10, {}}, j2, fx));
  const auto p = j1.bound;
  fsio::construct_out co;
  ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), p, {}}, co, fx));
  EXPECT_EQ(1u, h.bound(p).readers);
  ASSERT_TRUE(h.hdr->find(p));
  ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  ASSERT_EQ(0, supersede(h, 2000));
  const auto* rp = h.hdr->find(p);
  ASSERT_TRUE(rp);
  EXPECT_EQ(cls_rgw_fsio_cs_state::RETIRED, rp->state);
  EXPECT_FALSE(rp->drained);
  fsio::construct_out c2;
  ASSERT_EQ(0, fsio::construct(h, {GW2, next_seq(), p, {}}, c2, fx));
  EXPECT_EQ(co.bound, c2.bound);
  EXPECT_EQ(0u, h.bound(p).readers);
  EXPECT_EQ(std::optional(p), c2.drained);
}

TEST(cls_rgw_fsio_construct, moved_writer_reads_what_it_joined)
{
  moved_writer_reads_what_it_joined();
}

/* §4.1, C8 (b):  a writer that closes while its session continues stays
 * bound to the shadow as a reader, which no read leave of its own can give
 * up;  the publish removes that count, or a discard does */
void closing_writer_stays_bound_until_the_publish()
{
  for (const bool discard : {false, true}) {
    auto h = head("C0");
    const auto s = construct(h, GW1);
    fsio::join_out jo;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo,
				    fx));
    ASSERT_EQ(s, jo.bound);
    fsio::leave_out l1;
    ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, l1, fx));
    EXPECT_FALSE(l1.publishing);
    EXPECT_TRUE(l1.kept);
    EXPECT_EQ(1u, h.bound(s).readers);
    EXPECT_EQ(1u, h.bound(s).writers);
    fsio::leave_out lr;
    EXPECT_EQ(-EINVAL, fsio::leave(h, GW1, next_seq(), s, false, {}, lr, fx))
      << "a read leave took the kept count";
    fsio::leave_out l2;
    ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), s, true, {}, l2, fx, nullptr,
			     false, discard));
    EXPECT_FALSE(l2.kept) << "the last writer is not kept";
    if (!discard) {
      ASSERT_TRUE(l2.publishing);
      ASSERT_EQ(0, publish(h, GW2, s));
    }
    EXPECT_EQ(0u, h.bound(s).readers) << "discard " << discard;
  }
}

TEST(cls_rgw_fsio_construct, closing_writer_stays_bound_until_the_publish)
{
  closing_writer_stays_bound_until_the_publish();
}

/* P7 (DECISIONS 2026-12-27):  a publish or a discard dropping the kept
 * reader of an incarnation it names declared dead fences it whole, so its
 * zombie does not open again;  one not so named is left unfenced, its
 * gateway's next call free to open */
void drop_fences_the_kept_reader_it_drops()
{
  for (const bool discard : {false, true}) {
    for (const bool declared : {false, true}) {
      auto h = head("C0");
      const auto s = construct(h, GW1);
      fsio::join_out jo;
      cls_rgw_fsio_effects fx;
      ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}},
				      jo, fx));
      fsio::leave_out l1;
      ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, l1, fx));
      ASSERT_TRUE(l1.kept);
      fsio::expired_t named;
      if (declared) {
	named.add_declared(I1);
      }
      if (discard) {
	fsio::leave_out ld;
	ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), s, true, named, ld, fx,
				 nullptr, false, true));
      } else {
	leave_writer(h, GW2, s);
	fsio::replace_in in;
	in.mode = fsio::replace_mode::PUBLISH;
	in.r = cls_rgw_fsio_id{1000, 0};
	in.caller = GW2;
	in.shadow = s;
	in.expired = named;
	fsio::replace_out out;
	ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
      }
      EXPECT_EQ(0u, h.bound(s).readers) << "the kept count stays";
      const uint64_t fenced =
	h.opens.contains(I1) ? h.opens.at(I1).fenced : 0;
      EXPECT_EQ(declared ? fsio::expired_t::EVERY : 0u, fenced)
	<< "discard " << discard << " declared " << declared;
      fsio::join_out out2;
      EXPECT_EQ(declared ? -CLS_RGW_ERR_FSIO_FENCED : 0,
		fsio::join(h, {GW1, next_seq(), false, 1, 10, {}}, out2, fx))
	<< "discard " << discard << " declared " << declared;
    }
  }
}

TEST(cls_rgw_fsio_construct, drop_fences_the_kept_reader_it_drops)
{
  drop_fences_the_kept_reader_it_drops();
}

/* §4.1, C8 (b):  the gateway's kept leave:  after the publish emptied its
 * record into its last sequence number, the kept leave ends that number;
 * with nothing of the handle's left, it returns EINVAL;  a writer's
 * kept leave fails */
TEST(cls_rgw_fsio_construct, kept_leave_ends_what_the_publish_left)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, join_and_construct(h, {GW2, next_seq(), true, 1, 10, {}}, jo,
				  fx));
  fsio::leave_out l1;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, true, {}, l1, fx));
  ASSERT_TRUE(l1.kept);
  fsio::leave_out lw;
  EXPECT_EQ(-EINVAL, fsio::leave(h, GW1, next_seq(), s, true, {}, lw, fx,
				 nullptr, false, false, true));
  leave_writer(h, GW2, s);
  ASSERT_EQ(0, publish(h, GW2, s));
  ASSERT_TRUE(h.opens.count(I1));
  EXPECT_TRUE(h.opens.at(I1).seqs.count(GW1.handle))
    << "the publish kept no sequence number";
  fsio::leave_out lk;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), s, false, {}, lk, fx, nullptr,
			   false, false, true));
  EXPECT_FALSE(h.opens.count(I1) && h.opens.at(I1).seqs.count(GW1.handle));
  fsio::leave_out lk2;
  EXPECT_EQ(-EINVAL, fsio::leave(h, GW1, next_seq(), s, false, {}, lk2, fx,
				 nullptr, false, false, true));
}

namespace {
void lockf_grant_under_open();		// below, with the lock record's tests
} // anonymous namespace

TEST(cls_rgw_fsio, each_check_is_detected)
{
  const std::pair<cls_rgw_fsio_check, void (*)()> table[] = {
    {cls_rgw_fsio_check::W5_FINALIZE_RECHECKS_STATE,
     w5_finalize_of_published_shadow_with_follower},
    {cls_rgw_fsio_check::W6_EXPIRE_TAKES_OVER_PUBLISH, w6_expire_takes_over_zombie_publish},
    {cls_rgw_fsio_check::A29_CLEAR_RECHECKS_CONSTRUCTOR, a29_clear_rechecks_constructor},
    {cls_rgw_fsio_check::A13_REWRITE_DEFERS, a13_rewrite_version_defers},
    {cls_rgw_fsio_check::JOIN_BINDS_LINKED_PUBLISH, join_binds_linked_publish},
    {cls_rgw_fsio_check::A26_KEEP_TAIL_RECORDS_NO_MANIFEST,
     a26_keep_tail_records_no_manifest},
    {cls_rgw_fsio_check::SHARED_TAIL_AFTER_LAST_READER,
     shared_tail_after_last_reader},
    {cls_rgw_fsio_check::W3_FINALIZE_CREATES_TO_PUBLISHING, w3_finalize_publishes_to},
    {cls_rgw_fsio_check::W3_PUBLISHING_TO_RETIRES_FROM, w3_finalize_publishes_to},
    {cls_rgw_fsio_check::W3_RESUMED_FINALIZE_TAKES_OVER, w3_resumed_finalize_takes_over},
    {cls_rgw_fsio_check::W1_SHADOW_STORES_PSEUDO_MANIFEST, w1_shadow_carries_its_pseudo_manifest},
    {cls_rgw_fsio_check::CUR_SHADOW_SUPERSEDE,
     cur_shadow_supersede_starts_a_generation},
    {cls_rgw_fsio_check::CUR_SHADOW_PUBLISH, cur_shadow_publish_clears_it},
    {cls_rgw_fsio_check::CUR_SHADOW_ABANDON, cur_shadow_abandon_clears_it},
    {cls_rgw_fsio_check::W7_LEAVE_RETURNS_VERSION_READ, w7_leave_returns_the_version_read},
    {cls_rgw_fsio_check::W7_REBIND_WAITS_ON_PUBLISHING, w7_rebind_into_publishing_waits},
    {cls_rgw_fsio_check::V1_FINALIZE_REQUIRES_ABORTED_CLAIM,
     v1_finalize_requires_the_aborted_claim},
    {cls_rgw_fsio_check::V2_COMPLETE_REMOVES_DEAD_WRITERS,
     v2_complete_after_takeover_removes_the_dead_writer},
    {cls_rgw_fsio_check::NULL_IS_HEAD, null_is_the_heads_content},
    {cls_rgw_fsio_check::NULL_REMOVAL_RETIRES,
     null_removal_retires_the_head_chunk_set},
    {cls_rgw_fsio_check::NULL_REPLACED_KEEPS_ATTRS,
     null_version_gone_keeps_its_attributes},
    {cls_rgw_fsio_check::W15_CONSTRUCTOR_MAY_ABANDON, w15_constructor_abandons},
    {cls_rgw_fsio_check::MOVED_WRITER_READS_JOINED,
     moved_writer_reads_what_it_joined},
    {cls_rgw_fsio_check::OCNT_FORGET_NAMES_SENT,
     ocnt_forget_names_what_it_sent},
    {cls_rgw_fsio_check::LEAVE_KEEPS_CLOSING_WRITER,
     closing_writer_stays_bound_until_the_publish},
    {cls_rgw_fsio_check::PUBLISH_DROPS_KEPT_READERS,
     closing_writer_stays_bound_until_the_publish},
    {cls_rgw_fsio_check::REBIND_TO_OWN_BINDING, rebind_to_own_binding},
    {cls_rgw_fsio_check::REJOIN_KEEPS_UNLINKED, rejoin_keeps_unlinked},
    {cls_rgw_fsio_check::REJOIN_PUBLISHES_FIRST, rejoin_publishes_first},
    {cls_rgw_fsio_check::W20_RELEASE_CHECKS_PUBLISHER,
     w20_release_requires_the_publisher},
    {cls_rgw_fsio_check::RESUME_REPLACES_CLAIM, resume_replaces_the_claim},
    {cls_rgw_fsio_check::Z22_COUNTED_CALL_CHECKS_SEQ,
     z22_resend_is_already_applied},
    {cls_rgw_fsio_check::Z22_EXPIRY_KEEPS_SEQ, z22_expiry_keeps_the_seq},
    {cls_rgw_fsio_check::SETTLE_KEEPS_SIBLING_SEQ, settle_keeps_sibling_seq},
    {cls_rgw_fsio_check::EXPIRE_NAMES_HANDLES, expiry_names_handles},
    {cls_rgw_fsio_check::HEAD_KEEPS_EXPIRED_SEQS, removed_head_keeps_expired_seqs},
    {cls_rgw_fsio_check::WRITER_BINDING_STAYS_IN_HEADER,
     writer_binding_stays_in_its_header},
    {cls_rgw_fsio_check::Z11_EXTENT_CAPS_RUNS, z11_extent_caps_runs},
    {cls_rgw_fsio_check::EXPIRY_FENCES, expiry_fences_the_cleared_handles},
    {cls_rgw_fsio_check::DROP_FENCES_KEPT_READERS,
     drop_fences_the_kept_reader_it_drops},
    {cls_rgw_fsio_check::COMPLETE_TAKES_OWN_TAKEOVER,
     complete_takes_own_takeover},
    {cls_rgw_fsio_check::COMPLETE_FENCES_WRITERS, complete_fences_writers},
    {cls_rgw_fsio_check::R4_GRANT_UNDER_OPEN, lockf_grant_under_open},
  };
  for (const auto& [check, body] : table) {
    fsio::skipped_check = check;
    ::testing::TestPartResultArray results;
    {
      ::testing::ScopedFakeTestPartResultReporter intercept(
	::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
	&results);
      body();
    }
    fsio::skipped_check = cls_rgw_fsio_check::NONE;
    EXPECT_GT(results.size(), 0) << "check " << int(check)
				 << " not detected";
  }
}

/* --- the join/construct split (§3.1 step 7, §4.1) --- */

namespace {

/* a writer's join alone:  bound as a reader would be */
cls_rgw_fsio_id join_writer(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc)
{
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::join(h, {inc, next_seq(), true, 1, 10, {}}, out, fx));
  EXPECT_FALSE(out.construct);
  return out.bound;
}

int construct_call(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& inc,
		   const cls_rgw_fsio_id& cs, fsio::construct_out& out,
		   cls_rgw_fsio_effects& fx, const fsio::expired_t& expired = {})
{
  return fsio::construct(h, {inc, next_seq(), cs, expired}, out, fx);
}

} // anonymous namespace

/* §4.4 (2026-12-04):  the view an invalidation carries -- the published
 * content's tail tag, a live session's shadow, none for a removed name --
 * and a first write's construct reporting that its session became the
 * view in place of another, never when it already was */
TEST(cls_rgw_fsio_construct, view_token_and_view_switched)
{
  using kind = cls_rgw_fsio_view_token::kind;
  auto h = head("C0");
  h.tail_tag = "tail0";
  auto t = fsio::view_token(h);
  ASSERT_TRUE(t);
  EXPECT_EQ(kind::published, t->k);
  EXPECT_EQ("tail0", t->tail_tag);

  /* the first writer's first write:  its session becomes the view */
  const auto p = join_writer(h, GW1);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  EXPECT_TRUE(co.view_switched);
  if (co.construct) {
    ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {}));
  }
  t = fsio::view_token(h);
  ASSERT_TRUE(t);
  EXPECT_EQ(kind::session, t->k);
  EXPECT_EQ(co.bound, t->shadow);

  /* a second writer's first write joins that session:  no switch */
  const auto q = join_writer(h, GW2);
  fsio::construct_out co2;
  ASSERT_EQ(0, construct_call(h, GW2, q, co2, fx));
  EXPECT_EQ(co.bound, co2.bound);
  EXPECT_FALSE(co2.view_switched);

  /* an S3 DELETE does not end it (D6):  still the session */
  ASSERT_EQ(0, remove(h));
  t = fsio::view_token(h);
  ASSERT_TRUE(t);
  EXPECT_EQ(kind::session, t->k);

  /* a removal with no session:  none */
  auto g = head("C0");
  join_reader(g, GW1);
  ASSERT_EQ(0, remove(g));
  t = fsio::view_token(g);
  ASSERT_TRUE(t);
  EXPECT_EQ(kind::none, t->k);
}

/* a creation's view is its session from the create on:  its first write
 * switches nothing */
TEST(cls_rgw_fsio_construct, creation_first_write_switches_nothing)
{
  cls_rgw_fsio_head h;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, out, fx));
  const auto before = fsio::view_token(h);
  ASSERT_TRUE(before);
  EXPECT_EQ(cls_rgw_fsio_view_token::kind::session, before->k);
  if (!out.construct) {
    fsio::construct_out co;
    ASSERT_EQ(0, construct_call(h, GW1, out.bound, co, fx));
    EXPECT_FALSE(co.view_switched);
  }
  EXPECT_EQ(before, fsio::view_token(h));
}

/* §4.1 step 1:  a writer's join draws nothing;  its first data write's
 * fsio_construct builds the current shadow from the head, its parent
 * lineage tag the head's */
TEST(cls_rgw_fsio_construct, join_binds_and_construct_builds)
{
  auto h = head("C0");
  h.lineage_tag = "L0";
  const auto p = join_writer(h, GW1);
  ASSERT_EQ(state::PUBLISHED, h.hdr->find(p)->state);
  EXPECT_FALSE(h.hdr->cur_shadow);
  fsio::construct_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, out, fx));
  EXPECT_TRUE(out.construct);
  EXPECT_FALSE(out.clone_from);
  EXPECT_EQ(std::optional(out.bound), h.hdr->cur_shadow);
  ASSERT_EQ(1u, fx.clones.size());          // the head, in the op
  EXPECT_EQ(out.bound, fx.clones.front().r);
  const auto& sh = *h.hdr->find(out.bound)->shadow;
  EXPECT_EQ(std::optional<std::string>("L0"), sh.parent_lineage_tag);
  EXPECT_EQ(GW1, sh.constructor);
  EXPECT_EQ(1u, h.bound(out.bound).writers);
}

/* S1 (a):  construction moves every writer of the generation;  one moved
 * into a shadow still constructing waits, then rebinds */
TEST(cls_rgw_fsio_construct, S1a_moves_every_writer)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  ASSERT_EQ(p, join_writer(h, GW2));
  fsio::construct_out o1;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, o1, fx));
  EXPECT_EQ(2u, h.bound(o1.bound).writers);
  fsio::construct_out o2;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, construct_call(h, GW2, p, o2, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, o1.bound, {{0, 0}}));
  ASSERT_EQ(0, construct_call(h, GW2, p, o2, fx));
  EXPECT_FALSE(o2.construct);
  EXPECT_EQ(o1.bound, o2.bound);
}

/* §4.1:  bound to a retired chunk set:  a deferred generation's shadow,
 * not current, its parent and parent lineage tag the retired entry's,
 * the leaf clone to clone from, every writer moved;  the parent does not
 * drain while it is being built */
TEST(cls_rgw_fsio_construct, deferred_generation)
{
  /* after a removal with no session (D6:  current, a creation under way) */
  auto h = head("C0");
  h.lineage_tag = "L0";
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  ASSERT_EQ(0, remove(h, 2000));             // an S3 DELETE
  const auto* rp = h.hdr->find(p);
  ASSERT_EQ(state::RETIRED, rp->state);
  EXPECT_EQ(std::optional<std::string>("L0"), rp->lineage_tag);
  EXPECT_FALSE(h.lineage_tag);
  fsio::construct_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, out, fx));
  EXPECT_TRUE(out.construct);
  EXPECT_EQ(std::optional(cls_rgw_fsio_id{2000, 0}), out.clone_from);
  EXPECT_TRUE(fx.clones.empty());            // the gateway clones (F5)
  EXPECT_EQ(std::optional(out.bound), h.hdr->cur_shadow);
  const auto& sh = *h.hdr->find(out.bound)->shadow;
  EXPECT_EQ(std::optional(p), sh.parent);
  EXPECT_EQ(std::optional<std::string>("L0"), sh.parent_lineage_tag);
  EXPECT_EQ(2u, h.bound(out.bound).writers);
  ASSERT_TRUE(h.hdr->find(p));
  EXPECT_FALSE(h.hdr->find(p)->drained);
}

/* §3.1 step 2, §3.8:  a dead writer that never constructed is expired as
 * a reader is;  one on a shadow is not */
TEST(cls_rgw_fsio_construct, expiry_removes_an_unconstructed_writer)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_reader(h, GW3);
  fsio::expire_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, out, fx));
  EXPECT_EQ(0u, h.bound(p).writers);
  auto h2 = head("C0");
  const auto s = construct(h2, GW1);
  ASSERT_EQ(0, fsio::expire(h2, EXPIRER, {I1}, std::nullopt, out, fx));
  EXPECT_EQ(1u, h2.bound(s).writers);
}

/* §4.1:  fsio_construct expires first, so a dead writer is not moved */
TEST(cls_rgw_fsio_construct, construct_moves_only_live_writers)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, out, fx, {I2}));
  EXPECT_EQ(1u, h.bound(out.bound).writers);
}

/* §3.4 (a):  a moved writer's leave names the chunk set it joined and
 * applies to the shadow;  the last of them publishes it */
TEST(cls_rgw_fsio_construct, moved_writer_leave_finds_its_shadow)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  fsio::leave_out l1;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), co.bound, true, {}, l1, fx));
  EXPECT_FALSE(l1.publishing);
  fsio::leave_out l2;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), p, true, {}, l2, fx));
  EXPECT_TRUE(l2.publishing);
  EXPECT_EQ(co.bound, l2.left);
  EXPECT_EQ(0, publish(h, GW2, co.bound));
}

/* §4.1:  a moved writer's leave that freezes the shadow still gives up
 * its move's reader count, and reports the retired entry that drains */
TEST(cls_rgw_fsio_construct, publishing_leave_reports_the_moved_drain)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  ASSERT_EQ(0, supersede(h, 2000));
  ASSERT_EQ(state::RETIRED, h.hdr->find(p)->state);
  fsio::leave_out l1;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), co.bound, true, {}, l1, fx));
  fsio::leave_out l2;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), p, true, {}, l2, fx));
  EXPECT_TRUE(l2.publishing);
  EXPECT_EQ(co.bound, l2.left);
  EXPECT_EQ(std::optional(p), l2.drained);
}

/* §4.1:  a handle's own read open and its move's count on one chunk set:
 * its read leave gives up only the first, and a second fails (H1), as
 * does a rebind of the move's count (the model's sample-fff-2) */
TEST(cls_rgw_fsio_construct, read_leave_keeps_the_moved_count)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  ASSERT_EQ(p, join_reader(h, GW2));
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  EXPECT_EQ(2u, h.bound(p).readers);
  fsio::leave_out lo;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), p, false, {}, lo, fx));
  EXPECT_EQ(1u, h.bound(p).readers);
  EXPECT_EQ(-EINVAL, fsio::rebind(h, GW2, next_seq(), p, co.bound, 1));
  EXPECT_EQ(-EINVAL, fsio::leave(h, GW2, next_seq(), p, false, {}, lo, fx));
  EXPECT_EQ(1u, h.bound(p).readers);
}

/* §4.1:  a move's reader count goes with its writer open:  lazy expiry
 * keeps it while that open is on a shadow;  the fenced finalize that
 * takes the open takes it too, and the entry it held is marked drained
 * for the expirer (the model's sample-fff-2) */
TEST(cls_rgw_fsio_construct, moved_count_goes_with_the_writer_open)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  ASSERT_EQ(0, supersede(h, 2000));
  fsio::join_out jo;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {I1, I2}}, jo, fx));
  EXPECT_EQ(1u, h.bound(p).readers);
  EXPECT_FALSE(h.hdr->find(p)->drained);
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, co.bound, {I1, I2}, to));
  EXPECT_EQ(0u, h.bound(p).readers);
  ASSERT_TRUE(h.hdr->find(p));
  EXPECT_TRUE(h.hdr->find(p)->drained);
}

/* D1, D4:  after an S3 PUT, a writer that has not written moves to the
 * new content:  its construction is the current generation's, built from
 * the head, every writer moved */
TEST(cls_rgw_fsio_construct, after_a_supersede_moves_to_the_current_generation)
{
  auto h = head("C0");
  h.lineage_tag = "L0";
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  ASSERT_EQ(0, supersede(h, 2000));
  h.id_tag = "t1";
  h.lineage_tag = "L1";                      // the PUT's
  fsio::construct_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, out, fx));
  EXPECT_TRUE(out.construct);
  EXPECT_FALSE(out.clone_from);
  EXPECT_EQ(std::optional(out.bound), h.hdr->cur_shadow);
  EXPECT_EQ(std::optional<std::string>("L1"),
	    h.hdr->find(out.bound)->shadow->parent_lineage_tag);
  EXPECT_EQ(2u, h.bound(out.bound).writers);
}

/* FSIO_LOCKING_DESIGN.md §6.3 (2026-12-09):  a writer holding a write
 * delegation is a forward proposal against what it joined:  after an S3
 * PUT it builds from that generation's leaf clone, its parent lineage
 * tag the joined content's, not the PUT's -- where an undelegated one
 * moves to the current generation (above) */
TEST(cls_rgw_fsio_construct, delegated_writer_keeps_its_generation)
{
  auto h = head("C0");
  h.lineage_tag = "L0";
  const auto p = join_writer(h, GW1);
  ASSERT_EQ(0, supersede(h, 2000));
  h.id_tag = "t1";
  h.lineage_tag = "L1";                      // the PUT's
  ASSERT_EQ(state::RETIRED, h.hdr->find(p)->state);
  fsio::construct_in in{GW1, next_seq(), p, {}};
  in.delegated = true;
  fsio::construct_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::construct(h, in, out, fx));
  EXPECT_TRUE(out.construct);
  EXPECT_EQ(std::optional(cls_rgw_fsio_id{2000, 0}), out.clone_from)
    << "built from the content it joined, kept as the leaf clone";
  const auto& sh = *h.hdr->find(out.bound)->shadow;
  EXPECT_EQ(std::optional(p), sh.parent);
  EXPECT_EQ(std::optional<std::string>("L0"), sh.parent_lineage_tag);
  EXPECT_EQ(1u, h.bound(out.bound).writers);
}

/* §3.8 (b):  the constructor's death abandons the shadow, whatever moved
 * writers are bound;  they go back to the published chunk set while the
 * shadow is current, and construct afresh */
TEST(cls_rgw_fsio_construct, abandon_sends_moved_writers_back)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  fsio::expire_out eo;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::expire(h, EXPIRER, {I2}, co.bound, eo, fx))
    << "a moved writer's death does not abandon it";
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, co.bound, eo, fx));
  EXPECT_FALSE(h.hdr->find(co.bound));
  EXPECT_FALSE(h.hdr->cur_shadow);
  fsio::construct_out again;
  ASSERT_EQ(0, construct_call(h, GW2, p, again, fx));
  EXPECT_TRUE(again.construct);
  EXPECT_NE(co.bound, again.bound);
}

/* §3.8 (b):  after a supersede the generation is gone:  the moved writers'
 * opens are removed, and their next construct fails -- versioned (D6 is
 * stage 3's there);  unversioned, the session carried and abandoned, they
 * go to the current content (below) */
TEST(cls_rgw_fsio_construct, abandon_after_a_supersede_removes_moved_writers)
{
  auto h = head("C0");
  h.olh = true;
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, supersede(h, 2000));
  fsio::expire_out eo;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, co.bound, eo, fx));
  fsio::construct_out again;
  EXPECT_EQ(-EINVAL, construct_call(h, GW2, p, again, fx));
  /* its close ends the last sequence number kept for it */
  fsio::leave_out lo;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), p, true, {}, lo, fx));
  EXPECT_FALSE(h.opens.count(I2));
  EXPECT_TRUE(!h.hdr || h.hdr->released.empty());
}

/* D6, D4:  a session carried past an S3 PUT and abandoned (its constructor
 * died before it was ready):  the moved writers, who never wrote, go to the
 * current content and construct there */
TEST(cls_rgw_fsio_construct, abandon_of_a_carried_session_sends_writers_on)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, supersede(h, 2000));
  h.id_tag = "t1";
  ASSERT_EQ(std::optional(co.bound), h.hdr->cur_shadow);
  fsio::expire_out eo;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, co.bound, eo, fx));
  EXPECT_FALSE(h.hdr->cur_shadow);
  EXPECT_TRUE(h.hdr->released.empty());
  fsio::construct_out again;
  ASSERT_EQ(0, construct_call(h, GW2, p, again, fx));
  EXPECT_TRUE(again.construct);
  EXPECT_NE(co.bound, again.bound);
}

/* §3.8:  a released writer presumed dead sends no close:  its released
 * entry goes at the abandon that expires it, or with its last sequence
 * numbers when it dies later */
TEST(cls_rgw_fsio_construct, dead_released_writer_is_forgotten)
{
  for (const bool dead_at_abandon : {true, false}) {
    auto h = head("C0");
    h.olh = true;		// versioned:  D6 is stage 3's there
    const auto p = join_writer(h, GW1);
    join_writer(h, GW2);
    fsio::construct_out co;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
    ASSERT_EQ(0, supersede(h, 2000));
    fsio::expire_out eo;
    if (dead_at_abandon) {
      ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1, I2}, co.bound, eo, fx));
    } else {
      ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, co.bound, eo, fx));
      ASSERT_TRUE(h.hdr && !h.hdr->released.empty());
      ASSERT_EQ(0, fsio::drop_seqs(h, I2, fx));
    }
    EXPECT_TRUE(!h.hdr || h.hdr->released.empty()) << dead_at_abandon;
  }
  /* its record already gone (the model's sample-fff-2):  dropping its
   * sequence numbers still forgets it, and the empty header goes */
  auto h = head("C0");
  h.olh = true;
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  ASSERT_EQ(0, supersede(h, 2000));
  fsio::expire_out eo;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, co.bound, eo, fx));
  ASSERT_TRUE(h.hdr && !h.hdr->released.empty());
  h.opens.erase(I2);
  ASSERT_EQ(0, fsio::drop_seqs(h, I2, fx));
  EXPECT_TRUE(!h.hdr || h.hdr->released.empty());
}

/* §2.5a:  a writer of the null version, no longer current when it
 * constructs:  the null version's content is still the head's, cloned */
TEST(cls_rgw_fsio_construct, noncurrent_null_clones_the_head)
{
  auto h = head("C0");
  h.olh = true;
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}, "null"}, jo, fx));
  ASSERT_FALSE(jo.construct);
  join_reader(h, GW2, "I2");                 // a versioned PUT made I2 current
  ASSERT_EQ("I2", h.hdr->cur_instance);
  ASSERT_EQ(cls_rgw_fsio_manifest_at::HEAD, h.hdr->find(jo.bound)->manifest_at);
  fsio::construct_out out;
  ASSERT_EQ(0, construct_call(h, GW1, jo.bound, out, fx));
  EXPECT_TRUE(out.construct);
  EXPECT_FALSE(out.clone_from);
  ASSERT_EQ(1u, fx.clones.size());
  EXPECT_EQ(out.bound, fx.clones.front().r);
  EXPECT_EQ(std::optional(jo.bound), h.hdr->find(out.bound)->shadow->parent);
}

/* §3.8, H1:  a writer whose open a fenced finalize took, not released:
 * its leave still fails, so its hint stays for the expirer;  refused as
 * fenced (recovery core 1.6, P7), and beside the fence by its open gone */
TEST(cls_rgw_fsio_construct, finalized_writer_leave_still_fails)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  fsio::leave_out lo;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    fsio::leave(h, GW1, next_seq(), s, true, {}, lo, fx));
  WithoutExpiryFence nofence;
  auto u = head("C0");
  const auto t = construct(u, GW1);
  ASSERT_EQ(0, fsio::fenced_finalize(u, EXPIRER, t, {I1}, to));
  EXPECT_EQ(-EINVAL, fsio::leave(u, GW1, next_seq(), t, true, {}, lo, fx));
}

/* W15, (b):  a constructor that gives up abandons the shadow with moved
 * writers bound, and sends them back */
TEST(cls_rgw_fsio_construct, constructor_gives_up_with_moved_writers)
{
  auto h = head("C0");
  const auto p = join_writer(h, GW1);
  join_writer(h, GW2);
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
  fsio::leave_out lo;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), co.bound, true, {}, lo, fx));
  EXPECT_TRUE(lo.abandoned);
  EXPECT_FALSE(h.hdr->find(co.bound));
  fsio::construct_out again;
  ASSERT_EQ(0, construct_call(h, GW2, p, again, fx));
  EXPECT_TRUE(again.construct);
}

/* §3.1 step 0:  a create constructs at its join and gives the created head
 * a lineage tag, the shadow's parent lineage tag */
TEST(cls_rgw_fsio_construct, create_gives_a_lineage_tag)
{
  cls_rgw_fsio_head h;
  fsio::join_in in{GW1, next_seq(), true, 1, 10, {}};
  in.create = fsio::create_mode::UNCHECKED;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, in, out, fx));
  EXPECT_TRUE(out.construct);
  ASSERT_TRUE(h.lineage_tag);
  EXPECT_EQ(h.lineage_tag, h.hdr->find(out.bound)->shadow->parent_lineage_tag);
}

namespace {

fsio::setattrs_in chmod_in(const cls_rgw_fsio_head& h, uint32_t mode)
{
  fsio::setattrs_in in;
  in.expected_id_tag = h.id_tag;
  in.id_tag = h.id_tag.empty() ? "" : "t9";
  in.change.mode = mode;
  in.now = secs(100);
  in.head_mtime = secs(50);
  return in;
}

} // anonymous namespace

/* §3.9 steps 1, 2, 4:  a rename's hold BUSY, the handle's stale tag
 * ECANCELED, no head ENOENT;  each changes nothing */
TEST(cls_rgw_fsio, setattrs_refuses_before_any_change)
{
  auto h = head("C0");
  auto in = chmod_in(h, 0600);
  h.hdr.emplace();
  h.hdr->rename_hold = GW1;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::setattrs(h, in));
  h.hdr.reset();
  in.expected_id_tag = "t-stale";
  const auto before = h;
  EXPECT_EQ(-ECANCELED, fsio::setattrs(h, in));
  ceph::buffer::list a, b;
  encode(before, a);
  encode(h, b);
  EXPECT_TRUE(a.contents_equal(b));
  cls_rgw_fsio_head none;
  EXPECT_EQ(-ENOENT, fsio::setattrs(none, chmod_in(none, 0600)));
}

/* the recovery core 2.2:  a record update grows the size, never shrinks
 * it, and moves the time forward by at least its steps;  under a moved
 * truncate count it is stale, under a truncate's intent it waits [P9];
 * neither changes anything */
TEST(cls_rgw_fsio, record_update)
{
  using R = cls_rgw_fsio_record_ret;
  cls_rgw_fsio_record r;
  EXPECT_EQ(R::DONE, fsio::record_update(r, 0, 100, secs(10), 1));
  EXPECT_EQ(100u, r.size);
  EXPECT_EQ(secs(10), r.mtime);
  EXPECT_EQ(R::DONE, fsio::record_update(r, 0, 50, secs(5), 3));
  EXPECT_EQ(100u, r.size) << "a record never shrinks the size";
  EXPECT_EQ(secs(10) + std::chrono::nanoseconds(3), r.mtime)
    << "forward by its steps, though its time is older";
  const auto before = r;
  EXPECT_EQ(R::STALE, fsio::record_update(r, 1, 200, secs(20), 1));
  EXPECT_EQ(before, r);
  r.intent = cls_rgw_fsio_trunc_intent{0, 1};
  const auto pending = r;
  EXPECT_EQ(R::INTENT, fsio::record_update(r, 0, 200, secs(20), 1));
  EXPECT_EQ(pending, r);
}

/* the recovery core 2.3:  a truncate's intent, then its finish, which sets
 * the size and raises the count;  a second intent waits for the first;
 * finished twice is harmless;  a number never begun is stale.  [P10]:  an
 * object cut by a truncate ignores it again, and older ones */
TEST(cls_rgw_fsio, truncate_in_steps)
{
  using R = cls_rgw_fsio_record_ret;
  cls_rgw_fsio_record r;
  r.size = 100;
  r.mtime = secs(10);
  ASSERT_EQ(R::DONE, fsio::trunc_begin(r, 10));
  ASSERT_TRUE(r.intent);
  EXPECT_EQ((cls_rgw_fsio_trunc_intent{10, 1}), *r.intent);
  EXPECT_EQ(100u, r.size) << "the size moves only at the finish";
  EXPECT_EQ(R::INTENT, fsio::trunc_begin(r, 0));
  EXPECT_EQ(10u, r.intent->size);
  EXPECT_EQ(0, fsio::trunc_done(r, 1, secs(5)));
  EXPECT_FALSE(r.intent);
  EXPECT_EQ(10u, r.size);
  EXPECT_EQ(1u, r.tc);
  EXPECT_EQ(secs(10) + std::chrono::nanoseconds(1), r.mtime);
  const auto done = r;
  EXPECT_EQ(0, fsio::trunc_done(r, 1, secs(30))) << "finished twice";
  EXPECT_EQ(done, r);
  EXPECT_EQ(-ESTALE, fsio::trunc_done(r, 2, secs(30)));
  EXPECT_EQ(R::STALE, fsio::record_update(r, 0, 100, secs(30), 1))
    << "data sent before the truncate";
  EXPECT_EQ(R::DONE, fsio::record_update(r, 1, 20, secs(30), 1));
  EXPECT_EQ(20u, r.size);

  EXPECT_TRUE(fsio::cut_applies(0, 1));
  EXPECT_FALSE(fsio::cut_applies(1, 1)) << "the same truncate again";
  EXPECT_FALSE(fsio::cut_applies(2, 1)) << "an older one, late";
}

/* A.8:  a locked object's user metadata and identity stay:  a change
 * returns EPERM, a value equal to the stored one is no change, and the
 * times still move */
TEST(cls_rgw_fsio, setattrs_keeps_a_locked_objects_metadata)
{
  auto h = head("C0");
  ASSERT_EQ(0, fsio::setattrs(h, chmod_in(h, 0100640)));
  {
    auto in = chmod_in(h, 0640);
    in.change.user_meta["user.rgw.x-amz-meta-a"] = "1";
    ASSERT_EQ(0, fsio::setattrs(h, in));
  }
  auto locked = [&](fsio::setattrs_in in) {
    in.locked = true;
    in.expected_id_tag = h.id_tag;
    return fsio::setattrs(h, in);
  };
  EXPECT_EQ(-EPERM, locked(chmod_in(h, 0600)));
  EXPECT_EQ(0640u, h.attrs.identity.mode & 07777);
  EXPECT_EQ(0, locked(chmod_in(h, 0640))) << "the same mode";
  {
    auto in = chmod_in(h, 0640);
    in.change.mode.reset();
    in.change.uid = 7;
    EXPECT_EQ(-EPERM, locked(in));
    in.change.uid.reset();
    in.change.user_meta["user.rgw.x-amz-meta-a"] = "2";
    EXPECT_EQ(-EPERM, locked(in));
    in.change.user_meta["user.rgw.x-amz-meta-a"] = "1";
    EXPECT_EQ(0, locked(in)) << "the same value";
    in.change.user_meta["user.rgw.x-amz-meta-a"] = std::nullopt;
    EXPECT_EQ(-EPERM, locked(in)) << "a removal";
    in.change.user_meta.clear();
    in.change.user_meta["user.rgw.x-amz-meta-b"] = "new";
    EXPECT_EQ(-EPERM, locked(in)) << "an addition";
  }
  EXPECT_EQ("1", h.attrs.user_meta.at("user.rgw.x-amz-meta-a"));
  {
    auto in = chmod_in(h, 0640);
    in.change.mode.reset();
    in.change.mtime = secs(200);
    in.change.mtime_set = secs(100);
    EXPECT_EQ(0, locked(in)) << "a time";
  }
}

/* the recovery core 2.4:  an attribute change waits while the current
 * shadow is constructing:  BUSY, nothing changed;  once it is ready, it
 * lands */
TEST(cls_rgw_fsio, setattrs_busy_while_constructing)
{
  auto h = head("C0");
  h.hdr.emplace();
  cls_rgw_fsio_chunk_set cs;
  cs.id = h.hdr->draw();
  cs.state = cls_rgw_fsio_cs_state::CONSTRUCTING;
  cs.manifest_at = cls_rgw_fsio_manifest_at::SHADOW;
  cs.shadow.emplace();
  h.hdr->chunk_sets.push_back(cs);
  h.hdr->cur_shadow = cs.id;
  const auto before = h;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::setattrs(h, chmod_in(h, 0600)));
  ceph::buffer::list a, b;
  encode(before, a);
  encode(h, b);
  EXPECT_TRUE(a.contents_equal(b));
  h.hdr->find(cs.id)->state = cls_rgw_fsio_cs_state::READY;
  EXPECT_EQ(0, fsio::setattrs(h, chmod_in(h, 0600)));
}

/* §3.9 steps 5, 6:  a new ID tag, the prepare's;  none on a tracking-only
 * head, its fields set all the same */
TEST(cls_rgw_fsio, setattrs_sets_the_id_tag_but_on_a_tracking_only_head)
{
  auto h = head("C0");
  ASSERT_EQ(0, fsio::setattrs(h, chmod_in(h, 0100600)));
  EXPECT_EQ("t9", h.id_tag);
  EXPECT_EQ(0100600u, h.attrs.identity.mode);
  auto t = head("C0");
  t.id_tag.clear();
  ASSERT_EQ(0, fsio::setattrs(t, chmod_in(t, 0100600)));
  EXPECT_TRUE(t.id_tag.empty());
  EXPECT_EQ(0100600u, t.attrs.identity.mode);
  auto in = chmod_in(t, 0600);
  in.id_tag = "t9";			// a prepare for a tracking-only head
  EXPECT_EQ(-EINVAL, fsio::setattrs(t, in));
}

/* §4.6, A.4:  the first-setattr wtime, the head's RADOS mtime, only in the
 * third last-write state;  ctime advanced;  a mode without a type keeps
 * the stored one */
TEST(cls_rgw_fsio, setattrs_first_wtime_ctime_and_type)
{
  auto h = head("C0");
  h.attrs.identity = cls_rgw_fsio_identity{0, 0, 0100644};
  ASSERT_EQ(0, fsio::setattrs(h, chmod_in(h, 0600)));
  EXPECT_EQ(std::optional(secs(50)), h.attrs.wtime);
  EXPECT_EQ(std::optional(secs(100)), h.attrs.ctime);
  EXPECT_EQ(0100600u, h.attrs.identity.mode) << "the stored S_IFREG kept";
  auto n = head("C0");			// a new file never written
  n.attrs.mtime_set = secs(10);
  ASSERT_EQ(0, fsio::setattrs(n, chmod_in(n, 0600)));
  EXPECT_FALSE(n.attrs.wtime) << "its explicit times keep showing";
}

/* §4.6:  converting an object that predates the fields:  mtime_set
 * UNIX1's ctime, at least wtime */
TEST(cls_rgw_fsio, setattrs_unix1_conversion_keeps_the_displayed_mtime)
{
  auto h = head("C0");
  auto in = chmod_in(h, 0100600);
  in.unix1_ctime = secs(40);
  ASSERT_EQ(0, fsio::setattrs(h, in));
  EXPECT_EQ(std::optional(secs(50)), h.attrs.wtime);
  EXPECT_EQ(std::optional(secs(50)), h.attrs.mtime_set) << "at least wtime";
  auto g = head("C0");
  in = chmod_in(g, 0100600);
  in.unix1_ctime = secs(70);
  ASSERT_EQ(0, fsio::setattrs(g, in));
  EXPECT_EQ(std::optional(secs(70)), g.attrs.mtime_set) << "UNIX1's ctime";
}

/* §3.5, A.1:  a write session whose content a DELETE replaced gets the
 * change in its record's `changes`, and its publish applies it to the
 * deleted object's attributes */
TEST(cls_rgw_fsio, setattrs_reaches_a_replaced_session)
{
  auto h = head("C0");
  h.attrs.identity = cls_rgw_fsio_identity{0, 0, 0100644};
  auto s = construct(h, GW1);
  fsio::replace_in in;
  in.mode = fsio::replace_mode::DELETE;
  in.r = cls_rgw_fsio_id{3000, 0};
  in.expected_id_tag = h.id_tag;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
  h.id_tag.clear();			// tracking-only
  ASSERT_EQ(0, fsio::setattrs(h, chmod_in(h, 0100600)));
  ASSERT_TRUE(h.replaced.count("l0"));
  EXPECT_EQ(std::optional<uint32_t>(0100600), h.replaced.at("l0").changes.mode);
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, publish(h, GW1, s));
  EXPECT_EQ(0100600u, h.attrs.identity.mode);
}

/* §4.6:  a write clears no setid bit:  the first write's construct leaves the
 * head's mode, and the publish keeps it */
TEST(cls_rgw_fsio, a_write_keeps_setid_bits)
{
  auto h = head("C0");
  h.attrs.identity = cls_rgw_fsio_identity{0, 0, 0106755};
  const auto s = construct(h, GW1);
  EXPECT_EQ(0106755u, h.attrs.identity.mode);
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, publish(h, GW1, s));
  EXPECT_EQ(0106755u, h.attrs.identity.mode);
}

namespace {

/* stage 3:  an OLH head naming i2, with GW1's write session whose parent
 * is the content under lineage tag l0 */
cls_rgw_fsio_head olh_with_session(cls_rgw_fsio_id* cs = nullptr)
{
  auto h = head("C0");
  auto s = construct(h, GW1);
  if (cs) {
    *cs = s;
  }
  h.olh = true;
  h.olh_instance = "i2";
  return h;
}

fsio::setattrs_olh_in olh_in(cls_rgw_fsio_change c, ceph::real_time t,
			     const std::string& instance = "i2",
			     const std::string& current = "l9")
{
  fsio::setattrs_olh_in in;
  in.change = std::move(c);
  in.instance = instance;
  in.instance_mtime = t;
  in.current_lineage_tag = current;
  return in;
}

cls_rgw_fsio_change chmod_c(uint32_t mode)
{
  cls_rgw_fsio_change c;
  c.mode = mode;
  return c;
}

cls_rgw_fsio_change chown_c(uint32_t uid)
{
  cls_rgw_fsio_change c;
  c.uid = uid;
  return c;
}

} // anonymous namespace

/* §3.9 (stage 3), the OLH form:  a live session whose content another
 * version replaced takes the change, keyed;  one whose parent is the
 * current version's content does not, and the reply says no session
 * took it */
TEST(cls_rgw_fsio, setattrs_olh_reaches_a_replaced_session)
{
  auto h = olh_with_session();
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10)), out));
  EXPECT_TRUE(out.found);
  ASSERT_TRUE(h.replaced.count("l0"));
  const auto& ra = h.replaced.at("l0");
  EXPECT_EQ(std::optional<uint32_t>(0100600), ra.changes.mode);
  EXPECT_TRUE(ra.replaced);
  ASSERT_TRUE(ra.keys.count("mode"));
  EXPECT_EQ("i2", ra.keys.at("mode").instance);
  EXPECT_EQ(secs(10), ra.keys.at("mode").instance_mtime);

  auto u = olh_with_session();
  fsio::setattrs_olh_out uo;
  ASSERT_EQ(0, fsio::setattrs_olh(u, olh_in(chmod_c(0100600), secs(10),
					     "i2", "l0"), uo));
  EXPECT_FALSE(uo.found) << "the parent is the current version's content";
  EXPECT_FALSE(u.replaced.count("l0"));
}

/* the OLH form checks what the OLH names (DECISIONS 2026-12-06):
 * another version or a delete marker ECANCELED, the gateway reads again;
 * the null version, or no OLH, EINVAL (the head form's);  nothing changed */
TEST(cls_rgw_fsio, setattrs_olh_checks_what_the_olh_names)
{
  auto h = olh_with_session();
  fsio::setattrs_olh_out out;
  EXPECT_EQ(-ECANCELED,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0600), secs(10), "i1"), out));
  h.olh_removed = true;
  EXPECT_EQ(-ECANCELED,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0600), secs(10)), out));
  h.olh_removed = false;
  h.olh_instance = "null";
  EXPECT_EQ(-EINVAL,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0600), secs(10), "null"), out));
  h.olh = false;
  EXPECT_EQ(-EINVAL,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0600), secs(10)), out));
  EXPECT_TRUE(h.replaced.empty());
}

/* the order key (A.1):  on one instance an older op's value never
 * replaces a newer one's, whatever order the OLH ops land in */
TEST(cls_rgw_fsio, setattrs_olh_order_key_on_one_instance)
{
  for (bool newer_first : {false, true}) {
    auto h = olh_with_session();
    fsio::setattrs_olh_out out;
    const auto a = olh_in(chmod_c(0100600), secs(10));
    const auto b = olh_in(chmod_c(0100640), secs(20));
    ASSERT_EQ(0, fsio::setattrs_olh(h, newer_first ? b : a, out));
    ASSERT_EQ(0, fsio::setattrs_olh(h, newer_first ? a : b, out));
    EXPECT_EQ(std::optional<uint32_t>(0100640), h.replaced.at("l0").changes.mode)
      << (newer_first ? "newer first" : "older first");
  }
}

/* DECISIONS 2026-12-06:  a chmod 4755 then a chown on the instance leave
 * 0755 there;  whichever OLH op lands first, the effective mode is 0755.
 * A chmod after the chown keeps its bits */
TEST(cls_rgw_fsio, setattrs_olh_chown_clear_converges)
{
  for (bool chown_first : {false, true}) {
    auto h = olh_with_session();
    fsio::setattrs_olh_out out;
    const auto m = olh_in(chmod_c(0104755), secs(10));
    const auto o = olh_in(chown_c(1000), secs(20));
    ASSERT_EQ(0, fsio::setattrs_olh(h, chown_first ? o : m, out));
    ASSERT_EQ(0, fsio::setattrs_olh(h, chown_first ? m : o, out));
    const auto c = fsio::effective_changes(h.replaced.at("l0"));
    EXPECT_EQ(std::optional<uint32_t>(0100755), c.mode)
      << (chown_first ? "chown first" : "chmod first");
    EXPECT_FALSE(c.clear_setid);
    EXPECT_EQ(std::optional<uint32_t>(1000), c.uid);
  }
  auto h = olh_with_session();
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chown_c(1000), secs(10)), out));
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0104755), secs(20)), out));
  EXPECT_EQ(std::optional<uint32_t>(0104755),
	    fsio::effective_changes(h.replaced.at("l0")).mode)
    << "a chmod after the chown keeps its setuid";
}

/* across instances mtimes cannot compare (A->B->A:  a version made
 * current again carries older ones);  the record's sequence orders the
 * clear against the mode */
TEST(cls_rgw_fsio, setattrs_olh_clear_across_instances_by_sequence)
{
  auto h = olh_with_session();
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0104755), secs(50)), out));
  h.olh_instance = "i3";		// B current, its mtimes older
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chown_c(1000), secs(5), "i3"),
				  out));
  EXPECT_EQ(std::optional<uint32_t>(0100755),
	    fsio::effective_changes(h.replaced.at("l0")).mode)
    << "the later clear by sequence";
}

/* stage 3's checks, each detected when skipped:  the order key on one
 * instance (an older op's value written over a newer one's) and the clear
 * ordered by its key (a chmod landing after a chown undoing its clear) */
TEST(cls_rgw_fsio, stage3_checks_are_detected)
{
  const std::pair<cls_rgw_fsio_check, void (*)()> table[] = {
    {cls_rgw_fsio_check::V_ORDER_KEY_ON_ONE_INSTANCE, [] {
      auto h = olh_with_session();
      fsio::setattrs_olh_out out;
      ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100640), secs(20)),
				      out));
      ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10)),
				      out));
      EXPECT_EQ(std::optional<uint32_t>(0100640),
		h.replaced.at("l0").changes.mode);
    }},
    {cls_rgw_fsio_check::V_NO_TARGET_TO_SESSIONS, [] {
      auto h = olh_with_session();
      h.olh_instance.clear();
      h.olh_removed = true;
      fsio::setattrs_olh_out out;
      ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10),
						""), out));
      EXPECT_TRUE(h.replaced.count("l0"));
    }},
    {cls_rgw_fsio_check::V_SETID_CLEAR_BY_KEYS, [] {
      auto h = olh_with_session();
      fsio::setattrs_olh_out out;
      ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chown_c(1000), secs(20)), out));
      ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0104755), secs(10)),
				      out));
      EXPECT_EQ(std::optional<uint32_t>(0100755),
		fsio::effective_changes(h.replaced.at("l0")).mode);
    }},
  };
  for (const auto& [check, body] : table) {
    fsio::skipped_check = check;
    ::testing::TestPartResultArray results;
    {
      ::testing::ScopedFakeTestPartResultReporter intercept(
	::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
	&results);
      body();
    }
    fsio::skipped_check = cls_rgw_fsio_check::NONE;
    EXPECT_GT(results.size(), 0) << "check " << int(check)
				 << " not detected";
  }
}

/* a chown with no mode set keeps its clear for the parent's mode, as the
 * head form does;  an unversioned record comes back as stored */
TEST(cls_rgw_fsio, effective_changes_keeps_a_clear_without_a_mode)
{
  auto h = olh_with_session();
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chown_c(1000), secs(10)), out));
  const auto c = fsio::effective_changes(h.replaced.at("l0"));
  EXPECT_TRUE(c.clear_setid);
  EXPECT_FALSE(c.mode);
  cls_rgw_fsio_replaced_attrs unv;
  unv.changes.mode = 0100755;
  unv.changes.clear_setid = false;
  EXPECT_EQ(std::optional<uint32_t>(0100755), fsio::effective_changes(unv).mode);
}

/* §3.9 step 5a (stage 3):  a delete marker current, nothing to write the
 * change to.  Rule 1:  a live write session keeps it, `no_target` set;  a
 * reader alone, success applied nowhere;  else ENOENT.  Rule 3:  gone
 * with the session */
TEST(cls_rgw_fsio, setattrs_olh_no_target)
{
  cls_rgw_fsio_id cs;
  auto h = olh_with_session(&cs);
  h.olh_instance.clear();
  h.olh_removed = true;
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10), ""),
				  out));
  EXPECT_TRUE(out.found);
  ASSERT_TRUE(h.replaced.count("l0"));
  const auto& ra = h.replaced.at("l0");
  EXPECT_EQ(std::optional<uint32_t>(0100600), ra.changes.mode);
  ASSERT_TRUE(ra.keys.count("mode"));
  EXPECT_TRUE(ra.keys.at("mode").no_target);
  EXPECT_FALSE(ra.replaced) << "the publish decides replaced";
  EXPECT_EQ("t0", h.id_tag) << "no ID tag change";
  /* a version current:  the instance form's */
  h.olh_removed = false;
  h.olh_instance = "i2";
  EXPECT_EQ(-EINVAL, fsio::setattrs_olh(h, olh_in(chmod_c(0600), secs(11), ""),
					out));
  /* rule 3:  the session discarded, its record goes */
  h.olh_removed = true;
  h.olh_instance.clear();
  auto v = fsio::attr_view(h);
  fsio::attrs_discard(v, cs);
  EXPECT_FALSE(v.replaced.count("l0"));

  /* a reader alone */
  auto r = head("C0");
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(r, {GW1, next_seq(), false, 1, 10, {}}, jo, fx));
  r.olh = true;
  r.olh_removed = true;
  fsio::setattrs_olh_out ro;
  EXPECT_EQ(0, fsio::setattrs_olh(r, olh_in(chmod_c(0600), secs(10), ""), ro));
  EXPECT_FALSE(ro.found);
  EXPECT_TRUE(r.replaced.empty()) << "applied nowhere";

  /* nobody */
  auto n = head("C0");
  n.olh = true;
  n.olh_removed = true;
  fsio::setattrs_olh_out no;
  EXPECT_EQ(-ENOENT, fsio::setattrs_olh(n, olh_in(chmod_c(0600), secs(10), ""),
					no));
}

/* stage 3, increment 1b (§3.5):  a versioned writer's construct records
 * the joined instance's lineage tag, which the gateway passes, as its
 * session's parent;  the OLH head carries none of its own */
TEST(cls_rgw_fsio, versioned_construct_records_the_joined_lineage)
{
  cls_rgw_fsio_head h;
  h.exists = true;
  h.olh = true;
  h.olh_instance = "i1";
  fsio::join_in jin{GW1, next_seq(), true, 1, 10, {}};
  jin.instance = "i1";
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, jin, jo, fx));
  fsio::construct_in ci{GW1, next_seq(), jo.bound, {}};
  ci.parent_lineage_tag = "L1";
  fsio::construct_out co;
  ASSERT_EQ(0, fsio::construct(h, ci, co, fx));
  ASSERT_TRUE(co.construct);
  const auto* e = h.hdr->find(co.bound);
  ASSERT_TRUE(e && e->is_shadow());
  EXPECT_EQ(std::optional<std::string>("L1"), e->shadow->parent_lineage_tag);
  ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  /* so the OLH form finds it once another version is current */
  h.olh_instance = "i2";
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10),
					     "i2", "L2"), out));
  EXPECT_TRUE(out.found);
  EXPECT_TRUE(h.replaced.count("L1"));
}

namespace {

/* stage 3:  GW1's versioned session over I1 publishing as I2, its leave
 * recording I1 as the version it displaces */
cls_rgw_fsio_head publishing_over_i1(cls_rgw_fsio_id* cs)
{
  auto h = olh();
  h.olh_instance = "I1";
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"},
				  out, fx));
  EXPECT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
  fsio::publish_intent intent{"I2", "tok", 77, "I1"};
  fsio::leave_out lout;
  cls_rgw_fsio_effects lfx;
  EXPECT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, lfx,
			   &intent));
  EXPECT_TRUE(lout.publishing);
  *cs = out.bound;
  return h;
}

} // anonymous namespace

/* stage 3 (§4.2 step 2, F2):  the leave records the version the publish
 * displaces;  fsio_retarget replaces it, the recorded publisher alone */
TEST(cls_rgw_fsio_versioned, retarget_records_the_displaced_version)
{
  cls_rgw_fsio_id cs;
  auto h = publishing_over_i1(&cs);
  ASSERT_EQ(std::optional<std::string>("I1"), h.hdr->find(cs)->publishing->displaced);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::retarget(h, GW2, cs, "I3"));
  EXPECT_EQ(std::optional<std::string>("I1"), h.hdr->find(cs)->publishing->displaced);
  ASSERT_EQ(0, fsio::retarget(h, GW1, cs, "I3"));
  EXPECT_EQ(std::optional<std::string>("I3"), h.hdr->find(cs)->publishing->displaced);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::retarget(h, GW1, cls_rgw_fsio_id{999, 9}, "I4"));
}

/* step 5a rule 2:  while a publish records the version it displaces, an
 * OLH call returns BUSY, nothing written;  a no-target one too */
void v_busy_while_displacing()
{
  cls_rgw_fsio_id cs;
  auto h = publishing_over_i1(&cs);
  fsio::setattrs_olh_out out;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10), "I1",
					  "l9"), out));
  EXPECT_TRUE(h.replaced.empty());
  h.olh_instance.clear();
  h.olh_removed = true;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(11), ""), out));
  /* a publish displacing no version (a lost epoch's link, none current):
   * its window open all the same (DECISIONS 2026-12-06) */
  h.hdr->find(cs)->publishing->displaced = "";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(12), ""), out));
  EXPECT_TRUE(h.replaced.empty()) << "a no-target change kept in the window";
}

TEST(cls_rgw_fsio_versioned, setattrs_olh_busy_while_displacing)
{
  v_busy_while_displacing();
}

TEST(cls_rgw_fsio, v_busy_while_displacing_is_detected)
{
  fsio::skipped_check = cls_rgw_fsio_check::V_BUSY_WHILE_DISPLACING;
  ::testing::TestPartResultArray results;
  {
    ::testing::ScopedFakeTestPartResultReporter intercept(
      ::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
      &results);
    v_busy_while_displacing();
  }
  fsio::skipped_check = cls_rgw_fsio_check::NONE;
  EXPECT_GT(results.size(), 0) << "V_BUSY_WHILE_DISPLACING not detected";
}

/* §4.2 step 3a:  an unreplaced publish applies only the no-target
 * entries;  a chown's no-target clear on a no-target mode resolved by
 * their keys */
TEST(cls_rgw_fsio, no_target_changes_keeps_only_no_target_entries)
{
  auto h = olh_with_session();
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chown_c(1000), secs(10)), out));
  h.olh_instance.clear();
  h.olh_removed = true;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0104755), secs(20), ""),
				  out));
  const auto& ra = h.replaced.at("l0");
  const auto nt = fsio::no_target_changes(ra);
  EXPECT_EQ(std::optional<uint32_t>(0104755), nt.mode)
    << "the no-target chmod, after the targeted chown";
  EXPECT_FALSE(nt.uid) << "the targeted chown is not a no-target entry";
  EXPECT_FALSE(nt.clear_setid);
  EXPECT_EQ(std::optional<uint32_t>(0104755),
	    fsio::effective_changes(ra).mode);
}

/* §3.5:  a replaced session with no parent object (a versioned creation,
 * no version current) publishes its record's changes on nothing:  a
 * no-target chmod is not dropped for want of parent attributes */
TEST(cls_rgw_fsio_versioned, replaced_without_a_parent_keeps_its_changes)
{
  auto h = olh_with_session();
  h.olh_instance.clear();
  h.olh_removed = true;
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100640), secs(20), ""),
				  out));
  auto v = fsio::attr_view(h);
  ASSERT_FALSE(v.replaced.at("l0").parent_attrs);
  v.object = false;			// no version current
  v.lineage_tag.reset();
  ASSERT_EQ(1u, v.sessions.size());
  const auto cs = v.sessions.begin()->first;
  const auto live = fsio::attrs_live(v, cs);
  EXPECT_TRUE(live.replaced);
  ASSERT_TRUE(live.attrs.identity.has(cls_rgw_fsio_identity::MODE));
  EXPECT_EQ(0640u, live.attrs.identity.mode & 07777);
}

/* fsio_s3_setattrs (§3.9, DECISIONS 2026-12-05):  an S3 or Swift in-place
 * attribute writer on a file head in an FSIO bucket */

namespace {

ceph::buffer::list bl_of(std::string_view s)
{
  ceph::buffer::list bl;
  bl.append(s);
  return bl;
}

using xattrs_t = std::map<std::string, ceph::buffer::list>;

/* a PutObjectTagging's request:  it read the ACL and the tags */
fsio::s3_setattrs_in tagging_in(const xattrs_t& read)
{
  fsio::s3_setattrs_in in;
  for (const char* n : {"user.rgw.acl", "user.rgw.x-amz-tagging"}) {
    auto i = read.find(n);
    in.expected[n] = i == read.end() ? ceph::buffer::list{} : i->second;
  }
  in.set["user.rgw.x-amz-tagging"] = bl_of("new-tags");
  in.id_tag = "t9";
  return in;
}

} // anonymous namespace

namespace {

/* stage 3:  a version's instance head, as an S3 PUT wrote it */
cls_rgw_fsio_instance_head instance(const std::string& id_tag = "i0")
{
  cls_rgw_fsio_instance_head ih;
  ih.exists = true;
  ih.id_tag = id_tag;
  ih.attrs.identity = cls_rgw_fsio_identity{0, 0, 0100644};
  return ih;
}

fsio::setattrs_in ichmod_in(const cls_rgw_fsio_instance_head& ih,
			    uint32_t mode)
{
  fsio::setattrs_in in;
  in.expected_id_tag = ih.id_tag;
  in.id_tag = "t9";
  in.change.mode = mode;
  in.now = secs(100);
  in.head_mtime = secs(50);
  return in;
}

bool same(const cls_rgw_fsio_instance_head& a,
	  const cls_rgw_fsio_instance_head& b)
{
  ceph::buffer::list x, y;
  encode(a, x);
  encode(b, y);
  return x.contents_equal(y);
}

} // anonymous namespace

/* stage 3 (DECISIONS 2026-12-06):  a displacement tag the gateway found
 * dead is removed by the change, which applies;  one it did not name, or
 * names wrongly, holds the change off (BUSY), nothing changed */
void v_stale_tag_cleared()
{
  auto ih = instance();
  ih.displaced_by = "k5";
  const auto before = ih;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::setattrs_instance(ih, ichmod_in(ih, 0600)));
  auto wrong = ichmod_in(ih, 0600);
  wrong.stale_tag = "k6";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::setattrs_instance(ih, wrong));
  EXPECT_TRUE(same(before, ih));
  auto in = ichmod_in(ih, 0600);
  in.stale_tag = "k5";
  ASSERT_EQ(0, fsio::setattrs_instance(ih, in));
  EXPECT_FALSE(ih.displaced_by) << "the dead tag kept";
  EXPECT_EQ(0100600u, ih.attrs.identity.mode);
  /* the null version, on the head */
  auto h = head("C0");
  h.olh = true;
  h.olh_instance = "null";
  h.displaced_by = "k5";
  auto hin = chmod_in(h, 0600);
  hin.stale_tag = "k5";
  ASSERT_EQ(0, fsio::setattrs(h, hin));
  EXPECT_FALSE(h.displaced_by);
}

TEST(cls_rgw_fsio_versioned, stale_tag_cleared_by_a_change)
{
  v_stale_tag_cleared();
}

TEST(cls_rgw_fsio, v_stale_tag_cleared_is_detected)
{
  fsio::skipped_check = cls_rgw_fsio_check::V_STALE_TAG_CLEARED;
  ::testing::TestPartResultArray results;
  {
    ::testing::ScopedFakeTestPartResultReporter intercept(
      ::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
      &results);
    v_stale_tag_cleared();
  }
  fsio::skipped_check = cls_rgw_fsio_check::NONE;
  EXPECT_GT(results.size(), 0) << "V_STALE_TAG_CLEARED not detected";
}

/* §3.9 (stage 3), the instance form:  the version's fields as the head
 * form sets a head's -- the first-setattr wtime, ctime, the stored type
 * kept -- and a new ID tag, the prepare's */
TEST(cls_rgw_fsio, setattrs_instance_sets_the_fields_and_the_id_tag)
{
  auto ih = instance();
  ASSERT_EQ(0, fsio::setattrs_instance(ih, ichmod_in(ih, 0600)));
  EXPECT_EQ("t9", ih.id_tag);
  EXPECT_EQ(0100600u, ih.attrs.identity.mode) << "the stored S_IFREG kept";
  EXPECT_EQ(std::optional(secs(50)), ih.attrs.wtime);
  EXPECT_EQ(std::optional(secs(100)), ih.attrs.ctime);
}

/* §3.9 steps 1, 2, 4 on an instance head:  a displacing publish BUSY, the
 * handle's stale tag ECANCELED;  no head, a removed version's
 * tracking-only head and a publish's placeholder ENOENT, never created or
 * revealed;  a prepare missing EINVAL, and the setid clear, a session's,
 * EINVAL;  each changes nothing */
TEST(cls_rgw_fsio, setattrs_instance_refuses_before_any_change)
{
  auto ih = instance();
  ih.displaced_by = "token";
  auto before = ih;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::setattrs_instance(ih, ichmod_in(ih, 0600)));
  EXPECT_TRUE(same(before, ih));
  ih.displaced_by.reset();
  before = ih;
  auto in = ichmod_in(ih, 0600);
  in.expected_id_tag = "t-stale";
  EXPECT_EQ(-ECANCELED, fsio::setattrs_instance(ih, in));
  EXPECT_TRUE(same(before, ih));
  in = ichmod_in(ih, 0600);
  in.id_tag.clear();
  EXPECT_EQ(-EINVAL, fsio::setattrs_instance(ih, in));

  cls_rgw_fsio_instance_head none;
  EXPECT_EQ(-ENOENT, fsio::setattrs_instance(none, ichmod_in(none, 0600)));
  EXPECT_FALSE(none.exists) << "created";
  auto removed = instance("");
  before = removed;
  EXPECT_EQ(-ENOENT,
	    fsio::setattrs_instance(removed, ichmod_in(removed, 0600)));
  EXPECT_TRUE(same(before, removed)) << "a removed version revealed";
  auto placeholder = instance("");
  placeholder.claim = true;
  before = placeholder;
  EXPECT_EQ(-ENOENT, fsio::setattrs_instance(placeholder,
					     ichmod_in(placeholder, 0600)));
  EXPECT_TRUE(same(before, placeholder)) << "a placeholder revealed";
}

/* RFC 8276's flags on an instance head as on a head (§7) */
TEST(cls_rgw_fsio, setattrs_instance_xattr_flags)
{
  auto ih = instance();
  ih.attrs.user_meta["user.rgw.x-amz-meta-a"] = "1";
  auto in = ichmod_in(ih, 0600);
  in.change.mode.reset();
  in.change.user_meta["user.rgw.x-amz-meta-a"] = "2";
  in.xattr_flags = fsio::setattrs_in::XATTR_CREATE;
  EXPECT_EQ(-EEXIST, fsio::setattrs_instance(ih, in));
  in.change.user_meta.clear();
  in.change.user_meta["user.rgw.x-amz-meta-b"] = std::nullopt;
  in.xattr_flags = 0;
  EXPECT_EQ(-ENODATA, fsio::setattrs_instance(ih, in));
  EXPECT_EQ("i0", ih.id_tag);
}

/* §3.9 steps 1 and 4, shared with fsio_setattrs:  a rename's hold BUSY, no
 * head ENOENT;  an OLH head naming a real version or a delete marker
 * EINVAL (the instance form's or the OLH form's), one naming the null
 * version written as a head (§2.5a, DECISIONS 2026-12-06);  each refusal
 * changes nothing */
TEST(cls_rgw_fsio_s3_setattrs, refuses_before_any_change)
{
  const xattrs_t x{{"user.rgw.acl", bl_of("acl")}};
  fsio::s3_setattrs_out out;
  cls_rgw_fsio_head none;
  EXPECT_EQ(-ENOENT, fsio::s3_setattrs(none, {}, tagging_in({}), out));
  auto v = head("C0");
  v.olh = true;
  v.olh_instance = "i1";
  EXPECT_EQ(-EINVAL, fsio::s3_setattrs(v, x, tagging_in(x), out));
  EXPECT_EQ("t0", v.id_tag);
  v.olh_instance.clear();
  v.olh_removed = true;
  EXPECT_EQ(-EINVAL, fsio::s3_setattrs(v, x, tagging_in(x), out));
  v.olh_removed = false;
  v.olh_instance = "null";
  EXPECT_EQ(0, fsio::s3_setattrs(v, x, tagging_in(x), out));
}

/* the per-object rule on the rgw_file form too:  an OLH head is a head
 * while it names the null version */
TEST(cls_rgw_fsio, setattrs_on_an_olh_head_by_what_it_names)
{
  auto h = head("C0");
  h.olh = true;
  h.olh_instance = "i1";
  EXPECT_EQ(-EINVAL, fsio::setattrs(h, chmod_in(h, 0600)));
  h.olh_instance = "null";
  ASSERT_EQ(0, fsio::setattrs(h, chmod_in(h, 0100600)));
  EXPECT_EQ(0100600u, h.attrs.identity.mode);
}

/* stage 3 (§4.2 step 3a):  a publish displacing the null version tags the
 * OLH head, the null version's own;  NFS's change returns BUSY, nothing
 * changed;  an S3 change lands on the displaced version, the tag kept
 * (invariants 9, 14;  DECISIONS 2026-12-22) */
void v_null_displaced_busy()
{
  auto h = head("C0");
  h.olh = true;
  h.olh_instance = "null";
  h.displaced_by = "tok";
  const auto before = h;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::setattrs(h, chmod_in(h, 0600)));
  ceph::buffer::list a, b;
  encode(before, a);
  encode(h, b);
  EXPECT_TRUE(a.contents_equal(b));
  const xattrs_t x{{"user.rgw.acl", bl_of("acl")}};
  fsio::s3_setattrs_out out;
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, tagging_in(x), out));
  EXPECT_FALSE(out.tracking_only);
  EXPECT_TRUE(out.set.count("user.rgw.x-amz-tagging"));
  EXPECT_EQ(std::optional<std::string>("tok"), h.displaced_by);
}

TEST(cls_rgw_fsio_versioned, null_displaced_head_is_busy_to_nfs)
{
  v_null_displaced_busy();
}

/* a real version's instance head, as fsio_s3_setattrs loads it:  the S3
 * change applies, the tag kept */
TEST(cls_rgw_fsio_versioned, displaced_instance_takes_an_s3_change)
{
  auto h = head("C0");
  h.displaced_by = "tok";
  const xattrs_t x{{"user.rgw.acl", bl_of("acl")}};
  fsio::s3_setattrs_out out;
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, tagging_in(x), out));
  EXPECT_TRUE(out.set.count("user.rgw.x-amz-tagging"));
  EXPECT_EQ(std::optional<std::string>("tok"), h.displaced_by);
}

TEST(cls_rgw_fsio, v_null_displaced_busy_is_detected)
{
  fsio::skipped_check = cls_rgw_fsio_check::V_NULL_DISPLACED_BUSY;
  ::testing::TestPartResultArray results;
  {
    ::testing::ScopedFakeTestPartResultReporter intercept(
      ::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
      &results);
    v_null_displaced_busy();
  }
  fsio::skipped_check = cls_rgw_fsio_check::NONE;
  EXPECT_GT(results.size(), 0) << "V_NULL_DISPLACED_BUSY not detected";
}

/* step 5, a routed writer (A.1):  a tracking-only head -- an object an S3
 * DELETE removed during a session -- is reported and nothing written, so
 * the change cannot survive into a later publish */
TEST(cls_rgw_fsio_s3_setattrs, tracking_only_writes_nothing)
{
  auto h = head("C0");
  h.id_tag.clear();
  fsio::s3_setattrs_out out;
  ASSERT_EQ(0, fsio::s3_setattrs(h, {}, tagging_in({}), out));
  EXPECT_TRUE(out.tracking_only);
  EXPECT_TRUE(out.set.empty());
  EXPECT_TRUE(out.remove.empty());
  EXPECT_TRUE(h.id_tag.empty());
}

/* the guard set (A.1, A.2):  each input the write was computed from,
 * compared byte for byte, an absent one as empty;  a change to any one
 * returns ECANCELED */
TEST(cls_rgw_fsio_s3_setattrs, guard_set_each_input)
{
  const xattrs_t read{{"user.rgw.acl", bl_of("acl")},
		      {"user.rgw.x-amz-tagging", bl_of("tags")}};
  for (const char* n : {"user.rgw.acl", "user.rgw.x-amz-tagging"}) {
    auto now = read;
    now[n] = bl_of("changed");
    auto h = head("C0");
    fsio::s3_setattrs_out out;
    EXPECT_EQ(-ECANCELED, fsio::s3_setattrs(h, now, tagging_in(read), out)) << n;
    EXPECT_EQ("t0", h.id_tag) << n;
    now.erase(n);			// removed since the read
    EXPECT_EQ(-ECANCELED, fsio::s3_setattrs(h, now, tagging_in(read), out)) << n;
  }
  /* absent when read, and still absent:  the guard holds;  set since:  it
   * fails */
  const xattrs_t untagged{{"user.rgw.acl", bl_of("acl")}};
  auto h = head("C0");
  fsio::s3_setattrs_out out;
  ASSERT_EQ(0, fsio::s3_setattrs(h, untagged, tagging_in(untagged), out));
  auto tagged = untagged;
  tagged["user.rgw.x-amz-tagging"] = bl_of("tags");
  auto g = head("C0");
  EXPECT_EQ(-ECANCELED, fsio::s3_setattrs(g, tagged, tagging_in(untagged), out));
}

/* the reason for the guard set (V3, W1, W4):  an NFS chmod, a publish or a
 * setid clear moves the ID tag and no guarded input, so it does not cancel
 * an S3 tagging call made across it */
TEST(cls_rgw_fsio_s3_setattrs, an_nfs_chmod_between_does_not_conflict)
{
  xattrs_t x{{"user.rgw.acl", bl_of("acl")},
	     {"user.rgw.x-amz-tagging", bl_of("tags")}};
  auto in = tagging_in(x);		// the S3 op's read
  auto h = head("C0");
  ASSERT_EQ(0, fsio::setattrs(h, chmod_in(h, 0100600)));	// NFS, between
  ASSERT_EQ("t9", h.id_tag);
  x["user.rgw.x-amz-meta-file-permissions"] = bl_of("0100600");
  in.id_tag = "t10";
  fsio::s3_setattrs_out out;
  ASSERT_EQ(0, fsio::s3_setattrs(h, x, in, out));
  EXPECT_FALSE(out.tracking_only);
  ASSERT_EQ(1u, out.set.size());
  EXPECT_TRUE(out.set.at("user.rgw.x-amz-tagging").contents_equal(bl_of("new-tags")));
  EXPECT_EQ("t10", h.id_tag) << "step 6:  the prepare's new ID tag";
}

/* a removal of an absent name is dropped, not an error;  a name both set
 * and removed, and FSIO's, the unix fields' and the ID tag's names, are
 * not an S3 writer's (EINVAL) */
TEST(cls_rgw_fsio_s3_setattrs, removes_and_reserved_names)
{
  const xattrs_t x{{"user.rgw.x-amz-tagging", bl_of("tags")}};
  fsio::s3_setattrs_in in;
  in.id_tag = "t9";
  in.remove = {"user.rgw.x-amz-tagging", "user.rgw.absent"};
  auto h = head("C0");
  fsio::s3_setattrs_out out;
  ASSERT_EQ(0, fsio::s3_setattrs(h, x, in, out));
  EXPECT_EQ(std::set<std::string>{"user.rgw.x-amz-tagging"}, out.remove);
  for (const char* n : {"user.rgw.fsio.hdr", "user.rgw.unix.mtime",
			"user.rgw.unix1", "user.rgw.idtag"}) {
    fsio::s3_setattrs_in s;
    s.id_tag = "t9";
    s.set[n] = bl_of("x");
    auto g = head("C0");
    EXPECT_EQ(-EINVAL, fsio::s3_setattrs(g, x, s, out)) << "set " << n;
    fsio::s3_setattrs_in r;
    r.id_tag = "t9";
    r.remove.insert(n);
    EXPECT_EQ(-EINVAL, fsio::s3_setattrs(g, x, r, out)) << "remove " << n;
  }
  fsio::s3_setattrs_in both;
  both.id_tag = "t9";
  both.set["user.rgw.x-amz-tagging"] = bl_of("x");
  both.remove.insert("user.rgw.x-amz-tagging");
  auto g = head("C0");
  EXPECT_EQ(-EINVAL, fsio::s3_setattrs(g, x, both, out));
  fsio::s3_setattrs_in no_tag = tagging_in(x);
  no_tag.id_tag.clear();		// no prepare for an existing head
  EXPECT_EQ(-EINVAL, fsio::s3_setattrs(g, x, no_tag, out));
}

/* Swift POST's prefix-replace (A.2, A.8):  the request's user metadata
 * replaces the head's;  the S3 Files POSIX metadata is neither removed nor
 * set by it;  other attributes stay */
TEST(cls_rgw_fsio_s3_setattrs, prefix_replace_exempts_the_posix_keys)
{
  const xattrs_t x{{"user.rgw.x-amz-meta-old", bl_of("1")},
		   {"user.rgw.x-amz-meta-kept", bl_of("2")},
		   {"user.rgw.x-amz-meta-file-owner", bl_of("1000")},
		   {"user.rgw.x-amz-meta-file-group", bl_of("1000")},
		   {"user.rgw.x-amz-meta-file-permissions", bl_of("0100644")},
		   {"user.rgw.content_type", bl_of("text/plain")}};
  fsio::s3_setattrs_in in;
  in.id_tag = "t9";
  in.prefix_replace = true;
  in.set["user.rgw.x-amz-meta-kept"] = bl_of("3");
  in.set["user.rgw.x-amz-meta-new"] = bl_of("4");
  auto h = head("C0");
  fsio::s3_setattrs_out out;
  ASSERT_EQ(0, fsio::s3_setattrs(h, x, in, out));
  EXPECT_EQ(std::set<std::string>{"user.rgw.x-amz-meta-old"}, out.remove);
  EXPECT_EQ(2u, out.set.size());
  auto p = in;
  p.set["user.rgw.x-amz-meta-file-owner"] = bl_of("0");
  auto g = head("C0");
  EXPECT_EQ(-EINVAL, fsio::s3_setattrs(g, x, p, out))
    << "Swift POST sets no NFS identity";
}

/* A.8:  on a version with a retention or a legal hold, in force or not,
 * a routed write of user metadata -- Swift POST's -- returns EACCES:  a
 * new value, a new name, or a removal.  The same value is no change, and
 * other attributes stay changeable */
TEST(cls_rgw_fsio_s3_setattrs, a_locked_versions_user_metadata_stays)
{
  const xattrs_t x{{"user.rgw.x-amz-meta-color", bl_of("blue")},
		   {"user.rgw.object-legal-hold", bl_of("ON")}};
  auto locked = [] {
    fsio::s3_setattrs_in in;
    in.id_tag = "t9";
    in.locked = true;
    return in;
  };
  fsio::s3_setattrs_out out;

  auto in = locked();
  in.set["user.rgw.x-amz-meta-color"] = bl_of("red");
  auto h = head("C0");
  EXPECT_EQ(-EACCES, fsio::s3_setattrs(h, x, in, out)) << "a new value";
  EXPECT_EQ("t0", h.id_tag) << "nothing applied";

  in = locked();
  in.set["user.rgw.x-amz-meta-color"] = bl_of("blue");
  in.set["user.rgw.x-amz-meta-size"] = bl_of("L");
  h = head("C0");
  EXPECT_EQ(-EACCES, fsio::s3_setattrs(h, x, in, out)) << "a new name";

  in = locked();
  in.remove.insert("user.rgw.x-amz-meta-color");
  h = head("C0");
  EXPECT_EQ(-EACCES, fsio::s3_setattrs(h, x, in, out)) << "a removal";

  in = locked();
  in.set["user.rgw.x-amz-meta-color"] = bl_of("blue");
  in.remove.insert("user.rgw.x-amz-meta-absent");
  h = head("C0");
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, in, out))
    << "the same value, and removing a name it lacks, change nothing";

  in = locked();
  in.set["user.rgw.x-amz-tagging"] = bl_of("tags");
  in.set["user.rgw.acl"] = bl_of("acl");
  h = head("C0");
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, in, out)) << "tags and the ACL";

  in = locked();
  in.prefix_replace = true;
  in.set["user.rgw.x-amz-meta-color"] = bl_of("blue");
  h = head("C0");
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, in, out))
    << "a prefix-replace with the metadata it has";
  in = locked();
  in.prefix_replace = true;
  h = head("C0");
  EXPECT_EQ(-EACCES, fsio::s3_setattrs(h, x, in, out))
    << "a prefix-replace that would remove a name";

  in = locked();
  in.locked = false;
  in.set["user.rgw.x-amz-meta-color"] = bl_of("red");
  h = head("C0");
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, in, out)) << "unlocked";
}

/* §4.1:  fsio_construct sets the session's parent lineage tag from what
 * its shadow is built from:  a deferred shadow keeps the joined content's,
 * so its publish takes the attributes the supersede kept;  a tail-keeping
 * supersede's record is re-keyed to the head's lineage tag */
TEST(cls_rgw_fsio, construct_sets_the_parent_from_what_it_builds)
{
  {
    auto h = head("C0");
    h.attrs.identity = cls_rgw_fsio_identity{1, 1, 0100644};
    fsio::join_out jo;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}}, jo, fx));
    ASSERT_EQ(0, remove(h));		// an S3 DELETE, before the first write
    ASSERT_TRUE(h.replaced.count("l0")) << "the bound writer's parent kept";
    fsio::construct_out co;
    ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), jo.bound, {}}, co, fx));
    ASSERT_TRUE(co.clone_from) << "built from the removed content it read";
    EXPECT_EQ(std::optional(co.bound), h.hdr->cur_shadow)
      << "its data written makes it the one view (D6)";
    EXPECT_EQ(std::optional<std::string>("l0"),
	      h.hdr->find(co.bound)->shadow->parent_lineage_tag);
    ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
    leave_writer(h, GW1, co.bound);
    ASSERT_EQ(0, publish(h, GW1, co.bound));
    EXPECT_EQ((cls_rgw_fsio_identity{1, 1, 0100644}), h.attrs.identity)
      << "the replaced content's";
  }
  {
    /* D1, D4:  an S3 PUT before the first write:  a writer that has not
     * written is a reader, and moves to the new content, built from it */
    auto h = head("C0");
    h.attrs.identity = cls_rgw_fsio_identity{1, 1, 0100644};
    fsio::join_out jo;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}}, jo, fx));
    ASSERT_EQ(0, supersede(h));
    h.id_tag = "t1";
    h.lineage_tag = "l1";
    h.attrs.identity = cls_rgw_fsio_identity{2, 2, 0100600};
    fsio::construct_out co;
    ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), jo.bound, {}}, co, fx));
    EXPECT_FALSE(co.clone_from) << "built from the head";
    EXPECT_EQ(std::optional(co.bound), h.hdr->cur_shadow);
    EXPECT_EQ(std::optional<std::string>("l1"),
	      h.hdr->find(co.bound)->shadow->parent_lineage_tag);
    ASSERT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
    leave_writer(h, GW1, co.bound);
    ASSERT_EQ(0, publish(h, GW1, co.bound));
    EXPECT_EQ((cls_rgw_fsio_identity{2, 2, 0100600}), h.attrs.identity)
      << "the content it was built from:  unreplaced";
  }
  {
    auto h = head("C0");
    fsio::join_out jo;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}}, jo, fx));
    fsio::replace_in in;
    in.mode = fsio::replace_mode::SUPERSEDE;
    in.r = cls_rgw_fsio_id{2000, 0};
    in.keep_tail = true;			// a copy onto itself
    fsio::replace_out out;
    ASSERT_EQ(0, fsio::replace_head(h, in, out, fx));
    h.id_tag = "t1";
    h.lineage_tag = "l1";			// the tail kept, a new tag
    ASSERT_TRUE(h.replaced.count("l0"));
    fsio::construct_out co;
    ASSERT_EQ(0, fsio::construct(h, {GW1, next_seq(), jo.bound, {}}, co, fx));
    EXPECT_TRUE(h.replaced.count("l1")) << "re-keyed to the head's";
    EXPECT_FALSE(h.replaced.count("l0"));
  }
}

/* A.1, §7:  the creating join applies the creation's attributes in the op
 * that creates the name, a creation (no chown clear, no first-setattr
 * wtime:  a new file never written shows its explicit time) */
TEST(cls_rgw_fsio, create_join_carries_the_creation)
{
  cls_rgw_fsio_head h;
  fsio::join_in in{GW1, next_seq(), true, 1, 10, {}};
  in.create = fsio::create_mode::UNCHECKED;
  cls_rgw_fsio_change c;
  c.uid = 1000;
  c.mode = 0104755;
  c.mtime = secs(77);
  c.mtime_set = secs(90);
  in.creation = c;
  in.now = secs(90);
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, in, out, fx));
  EXPECT_EQ(1000u, h.attrs.identity.uid);
  EXPECT_EQ(0104755u, h.attrs.identity.mode) << "a creation's setid kept";
  EXPECT_EQ(std::optional(secs(77)), h.attrs.mtime);
  EXPECT_FALSE(h.attrs.wtime);
  EXPECT_EQ(std::optional(secs(90)), h.attrs.ctime);
}

/* D6 amended:  an NFS unlink hides the name, as after rm:  a session
 * with data written goes on, but is not the view;  opens without create
 * fail, and the session publishes at its close, making the name again */
TEST(cls_rgw_fsio, D6_unlink_hides_a_live_session)
{
  auto h = head("C0");
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, nfs_unlink(h));
  ASSERT_TRUE(h.tracking_only());
  EXPECT_FALSE(h.hdr->cur_shadow);
  ASSERT_TRUE(h.hdr->find(s1)) << "the session goes on";
  fsio::join_out r;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-ENOENT, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}}, r,
				fx));
  fsio::join_out w;
  EXPECT_EQ(-ENOENT, fsio::join(h, {GW3, next_seq(), true, 1, 10, {}}, w,
				fx));
  leave_writer(h, GW1, s1);
  ASSERT_EQ(0, publish(h, GW1, s1));		// the name made again
}

/* D6 amended:  a writer that had not written builds after the unlink from
 * what it read, but its session does not become the name's view, as it
 * does after an S3 DELETE */
TEST(cls_rgw_fsio, D6_unlinked_build_is_not_current)
{
  auto h = head("C0");
  const auto c0 = join_writer(h, GW1);
  ASSERT_EQ(0, nfs_unlink(h));
  fsio::construct_out co;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, construct_call(h, GW1, c0, co, fx));
  EXPECT_TRUE(co.construct);
  EXPECT_FALSE(h.hdr->cur_shadow) << "built, not the name's view";
  fsio::join_out r;
  EXPECT_EQ(-ENOENT, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}}, r,
				fx));
  auto g = head("C0");
  const auto g0 = join_writer(g, GW1);
  ASSERT_EQ(0, remove(g));
  fsio::construct_out go;
  ASSERT_EQ(0, construct_call(g, GW1, g0, go, fx));
  EXPECT_EQ(std::optional(go.bound), g.hdr->cur_shadow)
    << "after an S3 DELETE, the view (D6)";
}

/* D4:  a create of a removed name with no session begins a creation,
 * while its readers keep the removed content (rule 8);  an exclusive
 * create too, the name not existing;  then it is a creation under way */
TEST(cls_rgw_fsio, D4_create_over_a_removed_name)
{
  auto h = head("C0");
  const auto c0 = join_reader(h, GW1);
  ASSERT_EQ(0, remove(h));
  ASSERT_TRUE(h.tracking_only());
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::EXCLUSIVE, w, fx));
  EXPECT_TRUE(w.construct);
  EXPECT_TRUE(h.hdr->created);
  EXPECT_EQ(std::optional(w.bound), h.hdr->cur_shadow);
  EXPECT_NE(c0, w.bound);
  EXPECT_EQ(1u, h.bound(c0).readers) << "the reader keeps its content";
  fsio::join_out x;
  EXPECT_EQ(-EEXIST, create_join(h, GW3, fsio::create_mode::EXCLUSIVE, x,
				 fx));
}

/* §3.6 (2026-12-04):  a create beside the session an NFS unlink left is a
 * new file, the name's view;  the unlinked file's session goes on,
 * never joinable, and each publishes at its own close, the later one
 * winning */
TEST(cls_rgw_fsio, D6_create_beside_an_unlinked_session_is_a_new_file)
{
  auto h = head("C0");
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, nfs_unlink(h));
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::EXCLUSIVE, w, fx));
  EXPECT_TRUE(w.construct);
  EXPECT_NE(s1, w.bound);
  EXPECT_EQ(std::optional(w.bound), h.hdr->cur_shadow);
  ASSERT_EQ(0, fsio::ready(h, GW2, w.bound, {{0, 0}}));
  fsio::join_out r;
  ASSERT_EQ(0, fsio::join(h, {GW3, next_seq(), false, 1, 10, {}}, r, fx));
  EXPECT_EQ(w.bound, r.bound) << "a new open joins the new file";
  ASSERT_TRUE(h.hdr->find(s1)) << "the unlinked file's session goes on";
}

/* §3.6 (2026-12-04):  a writer from before an NFS unlink that had not
 * written builds the unlinked file's session at its first write, deferred,
 * not the new file a create made since */
TEST(cls_rgw_fsio, D6_unlinked_writer_builds_beside_a_recreation)
{
  auto h = head("C0");
  const auto c0 = join_writer(h, GW1);
  ASSERT_EQ(0, nfs_unlink(h));
  fsio::join_out w;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW2, fsio::create_mode::UNCHECKED, w, fx));
  fsio::construct_out co;
  ASSERT_EQ(0, construct_call(h, GW1, c0, co, fx));
  EXPECT_TRUE(co.construct);
  EXPECT_NE(w.bound, co.bound) << "not the new file";
  EXPECT_EQ(std::optional(w.bound), h.hdr->cur_shadow) << "still the view";
}

/* §3.6 (2026-12-04):  an NFS unlink of a creation not yet published:
 * the name gone, the creation's session the unlinked file's, deferred,
 * publishing at its close;  a create beside it is a new file */
TEST(cls_rgw_fsio, D6_unlink_of_a_creation)
{
  cls_rgw_fsio_head h;
  fsio::join_out c;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::UNCHECKED, c, fx));
  const auto s1 = c.bound;
  ASSERT_EQ(0, fsio::ready(h, GW1, s1, {{0, 0}}));
  ASSERT_EQ(0, nfs_unlink(h));
  EXPECT_FALSE(h.hdr->created);
  EXPECT_FALSE(h.hdr->cur_shadow);
  fsio::join_out r;
  EXPECT_EQ(-ENOENT, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}}, r,
				fx)) << "the name gone";
  fsio::join_out w;
  ASSERT_EQ(0, create_join(h, GW3, fsio::create_mode::EXCLUSIVE, w, fx));
  EXPECT_NE(s1, w.bound) << "a new file";
  leave_writer(h, GW1, s1);
  ASSERT_EQ(0, publish(h, GW1, s1)) << "the unlinked creation publishes";
}

/* §3.6:  an NFS unlink of a name FSIO does not hold (removed, no session)
 * returns ENOENT, as rm of a missing name does */
TEST(cls_rgw_fsio, D6_unlink_of_a_name_not_held)
{
  auto h = head("C0");
  join_reader(h, GW1);
  ASSERT_EQ(0, remove(h));
  EXPECT_EQ(-ENOENT, nfs_unlink(h));
}

namespace {
/* a head whose content has attributes NFS shows */
cls_rgw_fsio_head head_with_attrs()
{
  auto h = head("C0");
  h.attrs.identity = cls_rgw_fsio_identity{1000, 100, 0100640};
  h.attrs.user_meta["user.rgw.x-amz-meta-color"] = "blue";
  return h;
}

/* an S3 PUT replacing the head:  the supersede, then the PUT's own
 * object, tag and attributes */
int put_over(cls_rgw_fsio_head& h)
{
  const int r = supersede(h);
  h.id_tag = "t1";
  h.lineage_tag = "l1";
  h.attrs = {};
  h.attrs.identity = cls_rgw_fsio_identity{0, 0, 0100666};
  h.attrs.user_meta["user.rgw.x-amz-meta-color"] = "red";
  return r;
}
} // anonymous namespace

/* §4.7 rule 15, D6 rule 11, Z3 (2026-12-04):  after an S3 DELETE a live
 * session survives, the name's view is that session, with the deleted
 * object's attributes (`parent_attrs`) -- what its publish then writes */
TEST(cls_rgw_fsio, stat_a_removed_names_session_shows_its_parents_attributes)
{
  auto h = head_with_attrs();
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, remove(h));
  h.attrs = {};				// the DELETE left none on the head
  fsio::stat_out out;
  fsio::stat(h, {}, out);
  EXPECT_EQ(fsio::stat_view_kind::SESSION, out.view);
  EXPECT_EQ(std::optional(s1), out.cs);
  EXPECT_TRUE(out.recorded);
  EXPECT_EQ(1000u, out.attrs.identity.uid);
  EXPECT_EQ(0100640u, out.attrs.identity.mode);
  EXPECT_EQ("blue", out.attrs.user_meta["user.rgw.x-amz-meta-color"]);
  leave_writer(h, GW1, s1);
  ASSERT_EQ(0, publish(h, GW1, s1));
  EXPECT_EQ(out.attrs.identity.uid, h.attrs.identity.uid);
  EXPECT_EQ(out.attrs.identity.mode, h.attrs.identity.mode);
  EXPECT_EQ(out.attrs.user_meta, h.attrs.user_meta) << "the publish agrees";
}

/* D6, Z3:  a session with data written stays the name's view over an S3
 * PUT, for every caller:  the parent's attributes, as its publish will
 * keep */
TEST(cls_rgw_fsio, stat_session_after_a_put_shows_its_parents_attributes)
{
  auto h = head_with_attrs();
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, put_over(h));
  fsio::stat_out any;
  fsio::stat(h, {}, any);
  ASSERT_EQ(fsio::stat_view_kind::SESSION, any.view) << "the name's view";
  EXPECT_EQ(std::optional(s1), any.cs);
  EXPECT_EQ("blue", any.attrs.user_meta["user.rgw.x-amz-meta-color"]);
  fsio::stat_out out;
  fsio::stat(h, {s1}, out);
  ASSERT_EQ(fsio::stat_view_kind::SESSION, out.view);
  EXPECT_EQ(1000u, out.attrs.identity.uid);
  EXPECT_EQ("blue", out.attrs.user_meta["user.rgw.x-amz-meta-color"]);
  leave_writer(h, GW1, s1);
  ASSERT_EQ(0, publish(h, GW1, s1));
  EXPECT_EQ(out.attrs.identity.uid, h.attrs.identity.uid);
  EXPECT_EQ(out.attrs.user_meta, h.attrs.user_meta) << "the publish agrees";
}

/* D6:  a session with data written on unreplaced content:  the head's
 * attributes, its hints, for every caller */
TEST(cls_rgw_fsio, stat_unreplaced_session_shows_the_heads_attributes)
{
  auto h = head_with_attrs();
  const auto s1 = construct(h, GW1);
  h.attrs.user_meta["user.rgw.x-amz-meta-shape"] = "round";	// a setattr
  fsio::stat_out out;
  fsio::stat(h, {s1}, out);
  ASSERT_EQ(fsio::stat_view_kind::SESSION, out.view);
  EXPECT_EQ("round", out.attrs.user_meta["user.rgw.x-amz-meta-shape"]);
  fsio::stat_out any;
  fsio::stat(h, {}, any);
  EXPECT_EQ(fsio::stat_view_kind::SESSION, any.view);
  EXPECT_EQ("round", any.attrs.user_meta["user.rgw.x-amz-meta-shape"]);
  EXPECT_TRUE(any.recorded);
  EXPECT_TRUE(any.live);
}

/* §3.6:  the session of a file an NFS unlink removed is not the name's
 * view:  only its own writer's */
TEST(cls_rgw_fsio, stat_unlinked_session_only_to_its_writer)
{
  auto h = head_with_attrs();
  const auto s1 = construct(h, GW1);
  ASSERT_EQ(0, nfs_unlink(h));
  h.attrs = {};
  fsio::stat_out any;
  fsio::stat(h, {}, any);
  EXPECT_EQ(fsio::stat_view_kind::NONE, any.view) << "gone for new opens";
  fsio::stat_out own;
  fsio::stat(h, {s1}, own);
  ASSERT_EQ(fsio::stat_view_kind::SESSION, own.view);
  EXPECT_EQ("blue", own.attrs.user_meta["user.rgw.x-amz-meta-color"]);
}

/* §4.7 rule 13, Z3:  a creation under way that an S3 PUT replaces:  its
 * writer's view is the creation's attributes, which its publish keeps
 * (found by live-1k-2m-create-s3, 2026-12-04) */
TEST(cls_rgw_fsio, stat_own_creation_after_a_put_shows_the_creations_attributes)
{
  auto h = head("C0");
  ASSERT_EQ(0, remove(h));
  h.attrs = {};
  fsio::join_out c;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, create_join(h, GW1, fsio::create_mode::EXCLUSIVE, c, fx));
  const auto s1 = c.bound;
  ASSERT_EQ(0, fsio::ready(h, GW1, s1, {{0, 0}}));
  /* written, not yet reported:  a creation's data_written comes with its
   * first size report */
  ASSERT_FALSE(h.hdr->find(s1)->shadow->data_written);
  h.attrs.user_meta["user.rgw.x-amz-meta-color"] = "v28";	// a setxattr
  {
    const auto v = fsio::attr_view(h);
    ASSERT_TRUE(v.sessions.count(s1));
    EXPECT_TRUE(v.sessions.at(s1).parent_lineage_tag)
      << "the creation's session has a parent lineage tag";
  }
  ASSERT_EQ(0, put_over(h));
  fsio::stat_out out;
  fsio::stat(h, {s1}, out);
  ASSERT_EQ(fsio::stat_view_kind::SESSION, out.view);
  EXPECT_TRUE(out.replaced);
  EXPECT_TRUE(out.parent_record) << "the supersede recorded the creation's";
  EXPECT_EQ("v28", out.attrs.user_meta["user.rgw.x-amz-meta-color"]);
}

/* --- stage 4 (§4.6):  the overwrite and its identity --- */

namespace {

/* a writer's join and first data write at `offset`, of a published object
 * of `size`, building the session;  the head's identity mode 0600 */
cls_rgw_fsio_id overwrite_session(cls_rgw_fsio_head& h,
			     std::optional<uint64_t> offset, uint64_t size,
			     fsio::construct_out* out = nullptr)
{
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::join(h, {GW1, next_seq(), true, 1, 10, {}}, jo, fx));
  fsio::construct_in ci{GW1, next_seq(), jo.bound, {}, true};
  ci.offset = offset;
  ci.parent_size = size;
  fsio::construct_out co;
  EXPECT_EQ(0, fsio::construct(h, ci, co, fx));
  EXPECT_TRUE(co.construct);
  EXPECT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
  if (out) {
    *out = co;
  }
  return co.bound;
}

cls_rgw_fsio_head overwrite_head()
{
  auto h = head("m");
  h.attrs.identity = cls_rgw_fsio_identity{1000, 1000, 0600};
  return h;
}

} // anonymous namespace

/* a first write below the published size overwrites:  the head's
 * identity is the overwrite's, and the reply says so */
TEST(cls_rgw_fsio, overwrite_by_a_first_write_below_the_size)
{
  auto h = overwrite_head();
  fsio::construct_out co;
  overwrite_session(h, 0, 10, &co);
  EXPECT_TRUE(co.overwriting);
  EXPECT_EQ(10u, co.parent_size);	// the core's;  the reply carries none
  auto g = fsio::current_overwrite(h);
  ASSERT_TRUE(g);
  EXPECT_EQ((cls_rgw_fsio_identity{1000, 1000, 0600}), g->identity);
  EXPECT_EQ(co.bound, g->session);
}

/* an append overwrites nothing;  a later write below the size does,
 * fsio_overwrite taking the identity in force then */
TEST(cls_rgw_fsio, overwrite_after_an_append)
{
  auto h = overwrite_head();
  fsio::construct_out co;
  const auto s = overwrite_session(h, 10, 10, &co);
  EXPECT_FALSE(co.overwriting);
  EXPECT_FALSE(fsio::current_overwrite(h));
  ASSERT_EQ(0, fsio::overwrite(h, GW1, s, 12));
  EXPECT_FALSE(fsio::current_overwrite(h)) << "past the size";
  h.attrs.identity.set_mode(0644);	// a chmod before the overwrite
  ASSERT_EQ(0, fsio::overwrite(h, GW1, s, 3));
  auto g = fsio::current_overwrite(h);
  ASSERT_TRUE(g);
  EXPECT_EQ(0644u, g->identity.mode);
}

/* set once:  a resend, or a later overwrite, after a chmod keeps the
 * first identity */
TEST(cls_rgw_fsio, overwrite_identity_is_set_once)
{
  auto h = overwrite_head();
  const auto s = overwrite_session(h, 0, 10);
  h.attrs.identity.set_mode(0644);
  ASSERT_EQ(0, fsio::overwrite(h, GW1, s, 0));
  auto g = fsio::current_overwrite(h);
  ASSERT_TRUE(g);
  EXPECT_EQ(0600u, g->identity.mode);
}

/* a truncate below the size overwrites */
TEST(cls_rgw_fsio, overwrite_by_a_truncate_below_the_size)
{
  auto h = overwrite_head();
  const auto s = overwrite_session(h, 10, 10);
  fsio::truncate_out tout;
  ASSERT_EQ(0, fsio::truncate(h, GW1, next_seq(), s, 10, tout));
  EXPECT_FALSE(fsio::current_overwrite(h)) << "to the size";
  ASSERT_EQ(0, fsio::truncate(h, GW1, next_seq(), s, 4, tout));
  EXPECT_TRUE(fsio::current_overwrite(h));
}

/* a session built from content the head no longer shows overwrites nothing */
TEST(cls_rgw_fsio, overwrite_needs_the_heads_lineage)
{
  auto h = overwrite_head();
  const auto s = overwrite_session(h, 10, 10);
  h.lineage_tag = "l1";			// an S3 write replaced the content
  ASSERT_EQ(0, fsio::overwrite(h, GW1, s, 0));
  EXPECT_FALSE(fsio::current_overwrite(h));
}

/* a new file's writes overwrite nothing */
TEST(cls_rgw_fsio, overwrite_none_of_new_content)
{
  auto h = overwrite_head();
  fsio::construct_out co;
  overwrite_session(h, 0, 0, &co);
  EXPECT_FALSE(co.overwriting);
  EXPECT_FALSE(fsio::current_overwrite(h));
}

/* only a writer of the session sets it */
TEST(cls_rgw_fsio, overwrite_call_needs_a_writer_open)
{
  auto h = overwrite_head();
  const auto s = overwrite_session(h, 10, 10);
  EXPECT_EQ(-EINVAL, fsio::overwrite(h, GW2, s, 0));
  EXPECT_FALSE(fsio::current_overwrite(h));
}

/* the publish lifts it */
TEST(cls_rgw_fsio, overwrite_ends_at_the_publish)
{
  auto h = overwrite_head();
  const auto s = overwrite_session(h, 0, 10);
  ASSERT_TRUE(fsio::current_overwrite(h));
  leave_writer(h, GW1, s);
  ASSERT_EQ(0, publish(h, GW1, s));
  EXPECT_FALSE(fsio::current_overwrite(h));
}

/* --- stage 4, increment 6:  a versioned overwrite's identity --- */

namespace {

/* a versioned writer joined to i1 and built its session from i1:  its
 * read of i1's identity (owner 1000, mode `mode`) under identity_seq
 * `seq`;  `rc` what the construct returned */
cls_rgw_fsio_head versioned_session(uint32_t mode, uint64_t seq, int* rc,
				    cls_rgw_fsio_id* cs = nullptr,
				    std::optional<uint64_t> offset = 0)
{
  cls_rgw_fsio_head h;
  h.exists = true;
  h.olh = true;
  h.olh_instance = "i1";
  fsio::join_in jin{GW1, next_seq(), true, 1, 10, {}};
  jin.instance = "i1";
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::join(h, jin, jo, fx));
  fsio::construct_in ci{GW1, next_seq(), jo.bound, {}};
  ci.parent_lineage_tag = "L1";
  ci.parent_size = 10;
  ci.start_identity = cls_rgw_fsio_identity{1000, 1000, mode};
  ci.identity_seq = seq;
  ci.offset = offset;
  ci.start_mtime = secs(5);
  fsio::construct_out co;
  *rc = fsio::construct(h, ci, co, fx);
  if (*rc == 0) {
    EXPECT_EQ(0, fsio::ready(h, GW1, co.bound, {{0, 0}}));
    if (cs) {
      *cs = co.bound;
    }
  }
  return h;
}

} // anonymous namespace

/* the first write below the size overwrites:  the version's identity as
 * read is the overwrite's, the current overwrite while i1 is current */
TEST(cls_rgw_fsio, versioned_overwrite_takes_the_read_identity)
{
  int rc = -1;
  auto h = versioned_session(0100600, 0, &rc);
  ASSERT_EQ(0, rc);
  auto o = fsio::current_overwrite(h);
  ASSERT_TRUE(o);
  EXPECT_EQ(0100600u, o->identity.mode);
  h.olh_instance = "i2";			// another version current
  EXPECT_FALSE(fsio::current_overwrite(h));
}

/* §2.5a:  a null version current, its content and identity the head's:
 * overwritten as an unversioned object is, set once;  not once another
 * version, a delete marker or another null version is current, nor for a
 * session built from a version */
TEST(cls_rgw_fsio, null_version_overwrite_identity)
{
  for (const std::string null : {"", "null"}) {
    SCOPED_TRACE(null);
    auto h = overwrite_head();
    h.olh = true;
    h.olh_instance = null;
    fsio::construct_out co;
    const auto s = overwrite_session(h, 0, 10, &co);
    EXPECT_TRUE(co.overwriting);
    h.attrs.identity.set_mode(0644);	// the widening
    ASSERT_EQ(0, fsio::overwrite(h, GW1, s, 0));
    auto o = fsio::current_overwrite(h);
    ASSERT_TRUE(o);
    EXPECT_EQ(s, o->session);
    EXPECT_EQ(0600u, o->identity.mode) << "set when the overwrite began";
    auto g = h;
    g.olh_instance = "i2";
    EXPECT_FALSE(fsio::current_overwrite(g)) << "a version current";
    g = h;
    g.olh_removed = true;
    EXPECT_FALSE(fsio::current_overwrite(g)) << "a delete marker current";
    g = h;
    g.lineage_tag = "another";
    EXPECT_FALSE(fsio::current_overwrite(g)) << "another null version";
  }
  int rc = -1;
  auto v = versioned_session(0100600, 0, &rc);
  ASSERT_EQ(0, rc);
  v.olh_instance = "null";
  v.lineage_tag = "L1";			// even of the same lineage
  EXPECT_FALSE(fsio::current_overwrite(v)) << "built from a version";
}

/* a read the sequence has moved past is stale:  ECANCELED, nothing built */
TEST(cls_rgw_fsio, versioned_construct_refuses_a_stale_read)
{
  cls_rgw_fsio_head h;
  h.exists = true;
  h.olh = true;
  h.olh_instance = "i1";
  fsio::join_in jin{GW1, next_seq(), true, 1, 10, {}};
  jin.instance = "i1";
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, jin, jo, fx));
  h.hdr->identity_seq = 3;		// three identity changes since the read
  fsio::construct_in ci{GW1, next_seq(), jo.bound, {}};
  ci.start_identity = cls_rgw_fsio_identity{1000, 1000, 0644};
  ci.identity_seq = 0;
  fsio::construct_out co;
  EXPECT_EQ(-ECANCELED, fsio::construct(h, ci, co, fx));
  ci.seq = next_seq();
  ci.identity_seq = 3;
  EXPECT_EQ(0, fsio::construct(h, ci, co, fx));
  EXPECT_TRUE(co.construct);
}

/* an identity change to i1 before the overwrite reaches the session's
 * tracked identity and moves the sequence;  after it, the overwrite's
 * identity stays as it was set */
TEST(cls_rgw_fsio, versioned_identity_changes_are_tracked)
{
  int rc = -1;
  cls_rgw_fsio_id cs;
  auto h = versioned_session(0100644, 0, &rc, &cs, 10);	// an append
  ASSERT_EQ(0, rc);
  EXPECT_FALSE(fsio::current_overwrite(h));
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(10),
					     "i1", "L1"), out));
  EXPECT_EQ(1u, h.hdr->identity_seq);
  ASSERT_EQ(0, fsio::overwrite(h, GW1, cs, 0));
  auto o = fsio::current_overwrite(h);
  ASSERT_TRUE(o);
  EXPECT_EQ(0100600u, o->identity.mode) << "the change before the overwrite";
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100644), secs(11),
					     "i1", "L1"), out));
  o = fsio::current_overwrite(h);
  ASSERT_TRUE(o);
  EXPECT_EQ(0100600u, o->identity.mode) << "set once";
}

/* two changes to i1 whose OLH calls land out of their instance calls'
 * order:  the later instance change's mode stands;  one older than the
 * read is in the start identity already */
TEST(cls_rgw_fsio, versioned_identity_tracked_in_instance_order)
{
  int rc = -1;
  cls_rgw_fsio_id cs;
  auto h = versioned_session(0100644, 0, &rc, &cs, 10);
  ASSERT_EQ(0, rc);
  fsio::setattrs_olh_out out;
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100600), secs(12),
					     "i1", "L1"), out));
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chmod_c(0100666), secs(11),
					     "i1", "L1"), out));
  ASSERT_EQ(0, fsio::setattrs_olh(h, olh_in(chown_c(7), secs(11),
					     "i1", "L1"), out));
  ASSERT_EQ(0, fsio::overwrite(h, GW1, cs, 0));
  auto o = fsio::current_overwrite(h);
  ASSERT_TRUE(o);
  EXPECT_EQ(0100600u, o->identity.mode) << "the later instance change";
  EXPECT_EQ(7u, o->identity.uid) << "another attribute's own order";
}

/* --- the lock record (FSIO_LOCKING_DESIGN.md §3, §4;  the plan's D0) --- */

namespace {

using deleg = rgw::fsio::lock_deleg;
using deny = rgw::fsio::lock_deny;

rgw::fsio::lock_client nfs4_client(uint64_t inc, uint64_t id)
{
  rgw::fsio::lock_client c;
  c.owner_type =
    static_cast<uint32_t>(rgw::fsio::lock_owner_type::NFS4_CLIENT);
  c.incarnation = inc;
  c.client_id = id;
  c.client_owner = fmt::format("host{}", id);
  return c;
}

/* a gateway's write:  `inc`'s delta, with no version condition (semantic
 * writes);  a waiting write with `queue`;  a sequenced call, numbered
 * afresh unless `seq` is given */
uint64_t lockf_seq = 0;
int lockf(cls_rgw_fsio_head& h, uint64_t inc,
	  const cls_rgw_fsio_lockf_delta& d, fsio::lockf_out* out = nullptr,
	  cls_rgw_fsio_effects* fx = nullptr, uint64_t seq = 0,
	  std::vector<cls_rgw_fsio_lockf_queue> queue = {},
	  int8_t waiting = 0, boost::container::flat_set<uint64_t> expired = {},
	  boost::container::flat_set<uint64_t> reclaims_from = {},
	  boost::container::flat_set<uint64_t> handles = {})
{
  fsio::lockf_out o;
  cls_rgw_fsio_effects f;
  /* (g3):  every lock comes under an open:  a test naming no handle writes
   * through its incarnation's handle 1, opened for reading if it is not */
  if (handles.empty()) {
    handles.insert(1);
    if (!h.find({inc, 1})) {
      fsio::join_out jo;
      cls_rgw_fsio_effects jfx;
      if (fsio::join(h, {{inc, 1}, next_seq(), false, 1, 10, {}, {}}, jo,
		     jfx) < 0) {
	/* a head no reader may join now (a shadow being built or
	 * published):  the open stands in */
	h.opens[inc].handles[1].chunk_sets[cls_rgw_fsio_id{}].readers = 1;
      }
    }
  }
  return fsio::lockf_apply(h, {inc, d, waiting, std::move(queue),
			       seq ? seq : ++lockf_seq, std::move(expired), {},
			       std::move(reclaims_from), std::move(handles)},
			   out ? *out : o, fx ? *fx : f);
}

/* a delegation to a new client row of `inc`'s */
cls_rgw_fsio_lockf_delta grant(uint64_t row, uint64_t inc, uint8_t type)
{
  cls_rgw_fsio_lockf_delta d;
  d.add_clients[{inc, row}] = nfs4_client(inc, row);
  d.add_delegs.push_back({{inc, row}, type});
  return d;
}

/* §4 (L5):  the waiting set:  a write enters or leaves its own
 * incarnation;  it goes with the record */
void lockf_waiting()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, grant(1, I1, deleg::READ)));
  ASSERT_EQ(0, lockf(h, I2, {}, nullptr, nullptr, 0, {}, 1));
  EXPECT_EQ((rgw::fsio::lock_set<uint64_t>{I2}), h.lockf->waiting);
  ASSERT_EQ(0, lockf(h, I3, {}, nullptr, nullptr, 0, {}, 1));
  ASSERT_EQ(0, lockf(h, I2, {}, nullptr, nullptr, 0, {}, -1));
  EXPECT_EQ((rgw::fsio::lock_set<uint64_t>{I3}), h.lockf->waiting);
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients = {{I1, 1}};
  ASSERT_EQ(0, lockf(h, I1, rm));
  EXPECT_FALSE(h.lockf) << "emptied, the record goes, the set with it";
}

/* §4, §6:  the re-check, always on:  delegations of different clients
 * conflict unless both read;  a delegation conflicts with another
 * incarnation's opens;  a deny with another incarnation's access */
void lockf_recheck()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, grant(1, I1, deleg::READ)));
  EXPECT_EQ(0, lockf(h, I1, grant(2, I1, deleg::READ)));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, lockf(h, I1, grant(3, I1, deleg::WRITE)))
    << "a write delegation against read ones";
  /* another incarnation's reader:  no write delegation, read still */
  auto g = head("C0");
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(g, {GW2, next_seq(), false, 1, 10}, jo, fx));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, lockf(g, I1, grant(1, I1, deleg::WRITE)));
  EXPECT_EQ(0, lockf(g, I1, grant(1, I1, deleg::READ)));
  /* a deny write passes another's reader;  a deny read does not */
  cls_rgw_fsio_lockf_delta dw;
  dw.add_denies.push_back({{I1, 1}, 7, deny::WRITE_MAND});
  EXPECT_EQ(0, lockf(g, I1, dw));
  cls_rgw_fsio_lockf_delta dr;
  dr.add_denies.push_back({{I1, 1}, 8, deny::READ});
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, lockf(g, I1, dr));
}

/* locking design §4.2, (g3) (proposal 2026-12-27):  a write adding lock
 * state applies only under a named handle open on the head;  a removal
 * needs none */
void lockf_grant_under_open()
{
  auto h = head("C0");
  const auto c0 = join_reader(h, GW1);
  const auto add = grant(1, I1, deleg::READ);
  EXPECT_EQ(-EBADF, lockf(h, I1, add, nullptr, nullptr, 0, {}, 0, {}, {}, {7}))
    << "a handle not open here";
  fsio::lockf_out out;
  ASSERT_EQ(0, lockf(h, I1, add, &out, nullptr, 0, {}, 0, {}, {}, {1}));
  fsio::leave_out lo;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), c0, false, {}, lo, lfx));
  auto late = grant(2, I1, deleg::READ);
  EXPECT_EQ(-EBADF, lockf(h, I1, late, nullptr, nullptr, 0, {}, 0, {}, {},
			  {1})) << "a late grant after its handle's close";
}

TEST(cls_rgw_fsio, lockf_grant_under_open) { lockf_grant_under_open(); }

/* §3, §4.2:  an emptied record goes;  on a
 * tracking-only head nothing else holds, the head goes with it;  while
 * present the record keeps that head (settle()) */
void lockf_keeps_head()
{
  auto h = head("C0");
  /* a reader joins;  the object is then deleted (tracking-only, as an S3
   * DELETE leaves it under an open), and the reader leaves:  its leave's
   * settle() must keep the head for another gateway's lock record */
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10}, jo, fx));
  ASSERT_EQ(0, lockf(h, I1, grant(1, I1, deleg::READ)));
  h.opens.erase(I1);			// I1 dead, its opens expired (§9)
  h.id_tag.clear();
  ASSERT_TRUE(h.tracking_only());
  fsio::leave_out lo;
  cls_rgw_fsio_effects lfx;
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), jo.bound, false, {}, lo, lfx));
  EXPECT_FALSE(lfx.remove_head) << "the lock record keeps the head";
  ASSERT_TRUE(h.lockf);
  /* a pass's removal of the dead's rows:  not a grant, so under no open */
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients.push_back({I1, 1});
  fsio::lockf_out out;
  cls_rgw_fsio_effects rfx;
  ASSERT_EQ(0, lockf(h, I2, rm, &out, &rfx, 0, {}, 0, {I1}, {}, {0}));
  EXPECT_FALSE(out.present);
  EXPECT_FALSE(h.lockf);
  EXPECT_TRUE(rfx.remove_head) << "the last of it takes the head";
}

/* FSIO_LOCKING_DESIGN.md §6 (D1b):  a join conflicting with another
 * gateway's delegation is refused, nothing changed:  any open against a
 * write delegation, a writer against a read one.  The holder's own
 * gateway's opens pass (it checks its own clients);  a join that presumes
 * the holder dead does not:  its state ends only by its removal from the
 * record (§9, DECISIONS 2026-12-11) */
void join_refuses_delegation()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, grant(1, I1, deleg::WRITE)));
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::join(h, {GW2, next_seq(), false, 1, 10}, jo, fx))
    << "another gateway's reader against a write delegation";
  EXPECT_FALSE(h.find(GW2)) << "the refused join changed nothing";
  EXPECT_EQ(0, fsio::join(h, {GW1, next_seq(), false, 1, 10}, jo, fx))
    << "the holder's own gateway";
  fsio::join_in dead{GW2, next_seq(), false, 1, 10};
  dead.expired = {I1};
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::join(h, dead, jo, fx))
    << "the holder presumed dead, its delegation still in the record";
  auto g = head("C0");
  ASSERT_EQ(0, lockf(g, I1, grant(1, I1, deleg::READ)));
  EXPECT_EQ(0, fsio::join(g, {GW2, next_seq(), false, 1, 10}, jo, fx))
    << "a reader against a read delegation";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    fsio::join(g, {GW3, next_seq(), true, 1, 10}, jo, fx))
    << "a writer against a read delegation";
}

/* FSIO_LOCKING_DESIGN.md §6.3 (C3, C9):  another gateway's NFS client, while a
 * client has a delegation, read or write:  its attribute change, its remove, a
 * rename of the file and one over it are refused, nothing changed, its gateway
 * dead or not;  the holder's own gateway's are not, and once it is returned
 * none is */
void delegation_refuses_nfs_changes()
{
  for (const auto type : {deleg::READ, deleg::WRITE}) {
    SCOPED_TRACE(int(type));
    auto h = head("C0");
    ASSERT_EQ(0, lockf(h, I1, grant(1, I1, type)));
    auto call = [&h](fsio::replace_mode mode, const cls_rgw_fsio_handle& by) {
      auto t = h;			// each against the same head
      fsio::replace_in in;
      in.mode = mode;
      in.r = cls_rgw_fsio_id{2000, 0};
      in.expected_id_tag = h.id_tag;
      in.caller = by;
      in.nfs = true;
      fsio::replace_out out;
      cls_rgw_fsio_effects fx;
      return fsio::replace_head(t, in, out, fx);
    };
    auto change = [&h](uint64_t by) {
      auto t = h;
      auto in = chmod_in(h, 0600);
      in.gateway = by;
      return fsio::setattrs(t, in);
    };
    using mode = fsio::replace_mode;
    for (const auto m : {mode::UNLINK, mode::RENAME_HOLD, mode::SUPERSEDE}) {
      EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, call(m, GW2)) << int(m);
      EXPECT_EQ(0, call(m, GW1)) << int(m) << ", the holder's own gateway";
    }
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, change(GW2.incarnation));
    EXPECT_EQ(0, change(I1)) << "the holder's own gateway";
    cls_rgw_fsio_lockf_delta back;
    back.remove_delegs = h.lockf->table.delegs;
    ASSERT_EQ(0, lockf(h, I1, back));
    for (const auto m : {mode::UNLINK, mode::RENAME_HOLD, mode::SUPERSEDE}) {
      EXPECT_EQ(0, call(m, GW2)) << int(m) << ", the delegation returned";
    }
    EXPECT_EQ(0, change(GW2.incarnation));
  }
}

/* RADOS design §1.1, "held for reclaim" (2026-12-29):  what a gateway holds for a
 * client that left it counts against its own other clients:  a delegation against
 * a change, a remove, a rename and a writer's open, a share deny against an open,
 * and no delegation is granted beside an open held.  Its client's own reclaim is
 * let through */
void held_for_reclaim_counts_at_its_own()
{
  auto h = head("C0");
  join_reader(h, GW1);
  auto d = grant(1, I1, deleg::READ);
  d.add_clients.begin()->second.client_owner = "moved";
  ASSERT_EQ(0, lockf(h, I1, d));
  auto writes = [&h](const std::string& reclaims) {
    auto t = h;
    fsio::join_in in{{I1, GW1.handle + 1}, next_seq(), true, 1, 10};
    in.reclaim_client = reclaims;
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    return fsio::join(t, in, out, fx);
  };
  auto change = [&h] {
    auto t = h;
    auto in = chmod_in(h, 0600);
    in.gateway = I1;
    return fsio::setattrs(t, in);
  };
  auto remove = [&h](fsio::replace_mode mode) {
    auto t = h;
    fsio::replace_in in;
    in.mode = mode;
    in.r = cls_rgw_fsio_id{2000, 0};
    in.expected_id_tag = h.id_tag;
    in.caller = GW1;
    fsio::replace_out out;
    cls_rgw_fsio_effects fx;
    return fsio::replace_head(t, in, out, fx);
  };
  using mode = fsio::replace_mode;
  EXPECT_EQ(0, writes({})) << "its own, ganesha's to check";
  EXPECT_EQ(0, change());
  EXPECT_EQ(0, remove(mode::UNLINK));
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::hold_for_reclaim(h, GW1, "moved", "A", true, fx));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, writes({}));
  EXPECT_EQ(0, writes("moved")) << "its client's own";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, change());
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, remove(mode::UNLINK));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, remove(mode::RENAME_HOLD));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	    lockf(h, I1, grant(5, I1, deleg::READ)));
  {
    /* a rename whose hold came first finishes */
    auto t = h;
    t.hdr->rename_hold = GW1;
    fsio::replace_in in;
    in.mode = mode::UNLINK;
    in.r = cls_rgw_fsio_id{2000, 0};
    in.expected_id_tag = h.id_tag;
    in.caller = GW1;
    in.renamer = GW1;
    fsio::replace_out out;
    EXPECT_EQ(0, fsio::replace_head(t, in, out, fx));
  }
  /* its open reclaimed, or its gateway's last open closed:  the delegation is
   * held till its own row goes */
  ASSERT_EQ(1u, h.opens.at(I1).held_delegs.size());
  h.opens.at(I1).held_for_reclaim.clear();
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, change());
  fsio::leave_out lout;
  const auto cs = h.find(GW1)->chunk_sets.begin()->first;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), cs, false, {}, lout, fx));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, change());
  cls_rgw_fsio_lockf_delta back;
  back.remove_delegs = h.lockf->table.delegs;
  ASSERT_EQ(0, lockf(h, I1, back, nullptr, nullptr, 0, {}, 0, {}, {},
		     {GW1.handle}));	// closed, and not opened again for it
  EXPECT_EQ(0, change());
  EXPECT_FALSE(h.opens.contains(I1)) << "its opens record is left";
}

/* (C3), versioned:  an attribute change is recorded on the OLH head while it is
 * written on the version's object:  not begun under another gateway's delegation,
 * none granted till it ends, by itself or in the session's call, or its gateway is
 * declared dead;  two at once hold off neither (2026-12-29) */
TEST(cls_rgw_fsio, a_versioned_attribute_change_holds_off_delegations)
{
  using mode = fsio::replace_mode;
  auto call = [](cls_rgw_fsio_head& h, mode m, const cls_rgw_fsio_handle& c) {
    fsio::replace_in in;
    in.mode = m;
    in.caller = c;
    fsio::replace_out out;
    cls_rgw_fsio_effects fx;
    return fsio::replace_head(h, in, out, fx);
  };
  auto read = [](uint64_t row) { return grant(row, I1, deleg::READ); };
  auto h = olh();
  h.olh_instance = "v1";
  ASSERT_EQ(0, call(h, mode::ATTR_CHANGE_BEGIN, GW2));
  ASSERT_EQ(0, call(h, mode::ATTR_CHANGE_BEGIN, GW3)) << "beside another's";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, lockf(h, I1, read(1)));
  EXPECT_FALSE(h.lockf);
  ASSERT_EQ(0, call(h, mode::ATTR_CHANGE_END, GW2));
  ASSERT_EQ(0, call(h, mode::ATTR_CHANGE_END, GW2)) << "a resend's";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, lockf(h, I1, read(1)));
  {
    /* ended in the session's call */
    auto t = h;
    fsio::setattrs_olh_in in;
    in.change.mode = 0600;
    in.instance = t.olh_instance;
    in.gateway = I3;
    in.changer = GW3;
    fsio::setattrs_olh_out out;
    ASSERT_EQ(0, fsio::setattrs_olh(t, in, out));
    EXPECT_EQ(0, lockf(t, I1, read(1)));
  }
  {
    /* its gateway dead */
    fsio::expired_t dead;
    dead.add_declared(I3);
    fsio::expire_out out;
    cls_rgw_fsio_effects fx;
    auto t = h;
    ASSERT_EQ(0, fsio::expire(t, EXPIRER, dead, std::nullopt, out, fx));
    EXPECT_EQ(0, lockf(t, I1, read(1)));
  }
  ASSERT_EQ(0, call(h, mode::ATTR_CHANGE_END, GW3));
  ASSERT_EQ(0, lockf(h, I1, read(1)));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, call(h, mode::ATTR_CHANGE_BEGIN, GW2));
  EXPECT_EQ(0, call(h, mode::ATTR_CHANGE_BEGIN, GW1)) << "its own, ganesha's to check";
}

/* (C9), versioned:  a delete marker's write begins on the OLH head:  refused there
 * under another gateway's delegation, and none is granted while it is pending
 * (2026-12-29) */
TEST(cls_rgw_fsio, a_pending_olh_change_holds_off_delegations)
{
  auto h = olh();
  EXPECT_EQ(0, fsio::remove_check(h, I2));
  h.olh_pending = true;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, lockf(h, I1, grant(1, I1, deleg::READ)));
  h.olh_pending = false;
  ASSERT_EQ(0, lockf(h, I1, grant(1, I1, deleg::READ)));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_DELEGATED, fsio::remove_check(h, I2));
  EXPECT_EQ(0, fsio::remove_check(h, I1)) << "its own, ganesha's to check";
}

/* (C8):  the write delegation's client, for the stat's reply;  none for a read
 * one */
void stat_names_the_write_delegation()
{
  auto h = head("C0");
  EXPECT_FALSE(fsio::write_deleg_holder(h));
  ASSERT_EQ(0, lockf(h, I1, grant(1, I1, deleg::READ)));
  EXPECT_FALSE(fsio::write_deleg_holder(h));
  auto g = head("C0");
  ASSERT_EQ(0, lockf(g, I1, grant(1, I1, deleg::WRITE)));
  const auto d = fsio::write_deleg_holder(g);
  ASSERT_TRUE(d);
  EXPECT_EQ(I1, d->incarnation);
  EXPECT_EQ(g.lockf->table.clients.begin()->second.client_id, d->client_id);
  EXPECT_FALSE(d->held);
  /* its client gone, its gateway holding it for reclaim */
  join_reader(g, GW1);
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::hold_for_reclaim(
    g, GW1, g.lockf->table.clients.begin()->second.client_owner, "A", true, fx));
  EXPECT_TRUE(fsio::write_deleg_holder(g)->held);
}

/* FSIO_LOCKING_DESIGN.md §6.3 (DECISIONS 2026-12-19):  an S3 PUT's
 * supersede passes a delegation, read or write, at once, and leaves it in
 * the lock record */
void supersede_passes_delegations()
{
  for (const auto type : {deleg::READ, deleg::WRITE}) {
    auto h = head("C0");
    ASSERT_EQ(0, lockf(h, I1, grant(1, I1, type)));
    fsio::replace_in in;
    in.mode = fsio::replace_mode::SUPERSEDE;
    in.r = cls_rgw_fsio_id{2000, 0};
    fsio::replace_out out;
    cls_rgw_fsio_effects fx;
    EXPECT_EQ(0, fsio::replace_head(h, in, out, fx)) << "type " << int(type);
    ASSERT_TRUE(h.lockf) << "the lock record outlives the supersede";
    ASSERT_EQ(1u, h.lockf->table.delegs.size());
    EXPECT_EQ(type, h.lockf->table.delegs.begin()->type);
  }
}

/* FSIO_LOCKING_DESIGN.md §6, §7.5 (D2):  another gateway's share deny
 * refuses a join, nothing changed:  deny read any open, deny write a
 * writer;  DENY_WRITE not a global open's write, DENY_WRITE_MAND that
 * too;  the denying gateway's own opens pass, and so does a join that
 * presumes it dead */
void join_refuses_share_deny()
{
  using deny = rgw::fsio::lock_deny;
  auto with = [](uint8_t d) {
    auto h = head("C0");
    cls_rgw_fsio_lockf_delta dl;
    dl.add_clients[{I1, 1}] = nfs4_client(I1, 1);
    dl.add_denies.push_back({{I1, 1}, 7, d});
    EXPECT_EQ(0, lockf(h, I1, dl));
    return h;
  };
  fsio::join_out jo;
  cls_rgw_fsio_effects fx;
  {
    auto h = with(deny::READ);
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_SHARE_DENIED,
	      fsio::join(h, {GW2, next_seq(), false, 1, 10}, jo, fx))
      << "deny read refuses a reader";
    EXPECT_FALSE(h.find(GW2)) << "the refused join changed nothing";
    EXPECT_EQ(0, fsio::join(h, {GW1, next_seq(), false, 1, 10}, jo, fx))
      << "the denying gateway's own";
    fsio::join_in dead{GW2, next_seq(), false, 1, 10};
    dead.expired = {I1};
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_SHARE_DENIED, fsio::join(h, dead, jo, fx))
      << "the denier presumed dead, its deny still in the record";
  }
  {
    auto h = with(deny::WRITE);
    EXPECT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10}, jo, fx))
      << "deny write passes a reader";
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_SHARE_DENIED,
	      fsio::join(h, {GW3, next_seq(), true, 1, 10}, jo, fx))
      << "deny write refuses a writer";
    fsio::join_in g{GW3, next_seq(), true, 1, 10};
    g.bypass_deny_write = true;
    EXPECT_EQ(0, fsio::join(h, g, jo, fx)) << "a global open's write passes";
  }
  {
    auto h = with(deny::WRITE_MAND);
    fsio::join_in g{GW3, next_seq(), true, 1, 10};
    g.bypass_deny_write = true;
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_SHARE_DENIED, fsio::join(h, g, jo, fx))
      << "DENY_WRITE_MAND refuses even a global open's write";
  }
}

using lock_op = rgw::fsio::lock_op;
using lock_owner = rgw::fsio::lock_owner;
using lock_range = rgw::fsio::lock_range;
constexpr auto LR = rgw::fsio::lock_type::READ;
constexpr auto LW = rgw::fsio::lock_type::WRITE;

/* a client at `row` and an owner of it at `orow`, with `ops` */
cls_rgw_fsio_lockf_delta owner_ops(uint64_t row, uint64_t orow, bool windows,
				   std::vector<lock_op> ops, uint64_t inc = I1)
{
  cls_rgw_fsio_lockf_delta d;
  d.add_clients[{inc, row}] = nfs4_client(inc, row);
  d.add_owners[{inc, orow}] = lock_owner{{inc, row}, 1, 0,
					 fmt::format("o{}", orow), windows};
  d.lock_ops = std::move(ops);
  return d;
}

/* (C9):  no delegation of a file while a rename holds it;  a lock is granted */
void no_delegation_while_held()
{
  auto h = head("C0");
  join_reader(h, GW1);
  h.hdr->rename_hold = GW2;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, lockf(h, I1, grant(1, I1, deleg::READ)));
  EXPECT_FALSE(h.lockf) << "the refused grant changed the record";
  EXPECT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				      {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  h.hdr->rename_hold.reset();
  EXPECT_EQ(0, lockf(h, I1, grant(3, I1, deleg::READ)));
}

const rgw::fsio::owner_locks& owner_at(const cls_rgw_fsio_head& h,
				       uint64_t row, uint64_t inc = I1)
{
  return h.lockf->table.owners().at({inc, row});
}

/* §4 (semantic writes, DECISIONS 2026-12-10):  no version condition:
 * gateways write their own rows whatever was written since;  the version
 * says who wrote last.  A grant conflicting with another owner's lock is
 * refused:  0, nothing applied, the call not counted (its resend judged
 * again), one conflicting lock in the reply */
void lockf_semantic()
{
  auto h = head("C0");
  fsio::lockf_out out;
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}}),
		     &out));
  EXPECT_EQ(I1, out.version.incarnation);
  ASSERT_EQ(0, lockf(h, I2, grant(1, I2, deleg::READ), &out))
    << "another gateway writes its own rows";
  EXPECT_EQ(I2, out.version.incarnation);
  ASSERT_EQ(0, lockf(h, I1, grant(3, I1, deleg::READ), &out))
    << "and the first, after it, with no version to match";
  const auto before = *h.lockf;
  const uint64_t seq = ++lockf_seq;
  ASSERT_EQ(0, lockf(h, I2, owner_ops(2, 3, false,
				       {{lock_op::LOCK, {I2, 3}, LR, {5, 10}}},
				       I2), &out, nullptr, seq));
  EXPECT_TRUE(out.refused) << "a grant over another owner's lock";
  EXPECT_FALSE(out.already_applied);
  ASSERT_TRUE(out.conflict);
  EXPECT_EQ((rgw::fsio::lock_row{I1, 2}), out.conflict->owner);
  EXPECT_EQ(LW, out.conflict->type);
  EXPECT_EQ((lock_range{0, 10, false}), out.conflict->range);
  EXPECT_EQ(before, *h.lockf) << "a refused grant changes nothing";
  ASSERT_EQ(0, lockf(h, I2, owner_ops(2, 3, false,
				       {{lock_op::LOCK, {I2, 3}, LR, {10, 10}}},
				       I2), &out, nullptr, seq));
  EXPECT_FALSE(out.refused);
  EXPECT_FALSE(out.already_applied) << "the refused call was not counted";
}

/* (k1), R4:  a caller's unapplied releases go first in its write, in
 * order, each against the table the ones before left, the call's own
 * delta judged against what they leave;  a refused grant applies none of
 * them and is not counted ((f1));  each is the caller's own rows */
void lockf_earlier()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LR, {0, 2}}})));
  /* the punch list's case (2026-12-13):  a failed unlock kept, the same
   * owner's lock again planned against the copy it leaves:  one write */
  cls_rgw_fsio_lockf_delta unlock;
  unlock.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 2}}};
  /* planned as the coordinator plans it:  against the copy the kept
   * unlock leaves */
  auto planned_on = h.lockf->table;
  ASSERT_EQ(0, unlock.apply_to(planned_on));
  const rgw::fsio::lock_request q{0, lock_owner{{I1, 1}, 1, 0, "o2", false},
				  LR, {0, 2}, {}, nfs4_client(I1, 1), false};
  const auto p = rgw::fsio::plan_lock(planned_on, {}, q);
  ASSERT_EQ(0, p.result);
  ASSERT_TRUE(p.changes);
  const cls_rgw_fsio_lockf_delta relock{*p.changes};
  fsio::lockf_out out;
  fsio::lockf_out o;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::lockf_apply(h, {I1, relock, 0, {}, ++lockf_seq,
				     {}, {unlock}, {}, {1}}, out, fx));
  EXPECT_FALSE(out.refused);
  ASSERT_TRUE(h.lockf);
  ASSERT_EQ(1u, h.lockf->table.owners().size());
  const auto held = h.lockf->table.owners().begin()->first;
  EXPECT_FALSE(owner_at(h, held.n).read.empty())
    << "the kept unlock applied first, then the later grant, held";

  /* in order:  a second kept delta judged against what the first left */
  cls_rgw_fsio_lockf_delta un3;
  un3.lock_ops = {{lock_op::UNLOCK, held, LR, {0, 2}}};
  cls_rgw_fsio_lockf_delta rm1;
  rm1.remove_clients = {{I1, 1}};
  ASSERT_EQ(0, fsio::lockf_apply(h, {I1, {}, 0, {}, ++lockf_seq,
				     {}, {un3, rm1}, {}, {1}}, out, fx))
    << "no call of its own:  the re-check's";
  EXPECT_FALSE(h.lockf) << "both applied, the record emptied";

  /* (f1):  a refused grant applies none, and is not counted:  planned from
   * a copy that lacks another incarnation's lock */
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  cls_rgw_fsio_lockf_delta unw;
  unw.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LW, {0, 10}}};
  auto stale = h.lockf->table;
  ASSERT_EQ(0, unw.apply_to(stale));
  const rgw::fsio::lock_request w{0, lock_owner{{I1, 1}, 1, 0, "o2", false},
				  LW, {20, 5}, {}, nfs4_client(I1, 1), false};
  const auto pw = rgw::fsio::plan_lock(stale, {}, w);
  ASSERT_EQ(0, pw.result);
  ASSERT_TRUE(pw.changes);
  const cls_rgw_fsio_lockf_delta over{*pw.changes};
  ASSERT_EQ(0, lockf(h, I2, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I2, 2}, LR, {20, 10}}},
				       I2)));
  const auto before = *h.lockf;
  const uint64_t seq = ++lockf_seq;
  ASSERT_EQ(0, fsio::lockf_apply(h, {I1, over, 0, {}, seq, {},
				     {unw}, {}, {1}}, out, fx));
  EXPECT_TRUE(out.refused) << "over another incarnation's lock";
  ASSERT_TRUE(out.conflict);
  EXPECT_EQ((rgw::fsio::lock_row{I2, 2}), out.conflict->owner);
  EXPECT_EQ(before, *h.lockf) << "the kept unlock not applied either";
  ASSERT_EQ(0, fsio::lockf_apply(h, {I1, over, 0, {}, seq, {},
				     {unw}, {}, {1}}, o, fx));
  EXPECT_FALSE(o.already_applied)
    << "a resend judged again, not answered applied";
  EXPECT_TRUE(o.refused);

  /* each kept delta is its caller's own rows */
  cls_rgw_fsio_lockf_delta theirs;
  theirs.remove_clients = {{I2, 1}};
  EXPECT_EQ(-EPERM, fsio::lockf_apply(h, {I1, {}, 0, {},
					  ++lockf_seq, {}, {theirs}, {}, {1}}, out, fx));
}

/* §4.3 (semantic writes):  a waiting write lists its caller only while
 * another incarnation's lock blocks its request:  else ESTALE, nothing
 * changed;  its own locks never count.  The reply carries the waiting set
 * as the write found it */
void lockf_queue_blocked()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  cls_rgw_fsio_lockf_queue q{lock_owner{{}, 1, 0, "w", false}, LW, {5, 10}};
  fsio::lockf_out out;
  ASSERT_EQ(0, lockf(h, I2, {}, &out, nullptr, 0, {q}, 1));
  EXPECT_TRUE(out.waiting.empty()) << "as the write found it";
  EXPECT_EQ((rgw::fsio::lock_set<uint64_t>{I2}), h.lockf->waiting);
  ASSERT_EQ(0, lockf(h, I3, {}, &out, nullptr, 0, {q}, 1));
  EXPECT_EQ((rgw::fsio::lock_set<uint64_t>{I2}), out.waiting);
  const auto before = *h.lockf;
  cls_rgw_fsio_lockf_queue clear{lock_owner{{}, 1, 0, "w", false}, LW,
				 {20, 10}};
  EXPECT_EQ(-ESTALE, lockf(h, I3, {}, nullptr, nullptr, 0, {clear}, 1))
    << "nothing blocks it";
  EXPECT_EQ(before, *h.lockf);
  cls_rgw_fsio_lockf_queue own{lock_owner{{I1, 1}, 1, 0, "o2", false}, LW,
			       {5, 10}};
  EXPECT_EQ(-ESTALE, lockf(h, I1, {}, nullptr, nullptr, 0, {own}, 1))
    << "only its own incarnation's lock in the way";
  /* every request it carries is checked (2026-12-20):  one freed among
   * those still blocked, and it plans again */
  EXPECT_EQ(-ESTALE, lockf(h, I3, {}, nullptr, nullptr, 0, {q, clear}, 1))
    << "one of two no longer blocked";
  EXPECT_EQ(before, *h.lockf);
  cls_rgw_fsio_lockf_queue q2{lock_owner{{}, 2, 0, "w2", false}, LR, {0, 3}};
  ASSERT_EQ(0, lockf(h, I3, {}, &out, nullptr, 0, {q, q2}, 1))
    << "both still blocked";
  cls_rgw_fsio_lockf_delta un;
  un.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 10}}};
  ASSERT_EQ(0, lockf(h, I1, un, &out));
  EXPECT_EQ((rgw::fsio::lock_set<uint64_t>{I2, I3}), out.waiting)
    << "whom the unlock wakes";
}

/* §4 (L5):  a gateway adds, changes and removes only its own clients'
 * rows:  their owners, locks and delegations, and its own denies */
void lockf_own_rows()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LR, {0, 10}}})));
  ASSERT_EQ(0, lockf(h, I1, grant(3, I1, deleg::READ)));
  const auto before = *h.lockf;
  std::vector<std::pair<std::string, cls_rgw_fsio_lockf_delta>> bad;
  bad.emplace_back("another's client", grant(4, I1, deleg::READ));
  {
    cls_rgw_fsio_lockf_delta d;
    d.add_owners[{I1, 4}] = lock_owner{{I1, 1}, 2, 0, "x", false};
    bad.emplace_back("an owner of another's client", d);
  }
  {
    cls_rgw_fsio_lockf_delta d;
    d.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 10}}};
    bad.emplace_back("another's owner's lock", d);
  }
  {
    cls_rgw_fsio_lockf_delta d;
    d.remove_owners = {{I1, 2}};
    bad.emplace_back("another's owner removed", d);
  }
  {
    cls_rgw_fsio_lockf_delta d;
    d.remove_clients = {{I1, 3}};
    bad.emplace_back("another's client removed", d);
  }
  {
    cls_rgw_fsio_lockf_delta d;
    d.remove_delegs = {{{I1, 3}, deleg::READ}};
    bad.emplace_back("another's delegation returned", d);
  }
  {
    cls_rgw_fsio_lockf_delta d;
    d.add_denies = {{{I1, 1}, 1, rgw::fsio::lock_deny::WRITE}};
    bad.emplace_back("another's deny", d);
  }
  for (const auto& [what, d] : bad) {
    EXPECT_EQ(-EPERM, lockf(h, I2, d)) << what;
    EXPECT_EQ(before, *h.lockf) << what;
  }
  cls_rgw_fsio_lockf_delta gone;
  gone.remove_owners = {{I2, 7}};
  EXPECT_EQ(0, lockf(h, I2, gone)) << "its own row, gone already";
}

/* §9 (R1, DECISIONS 2026-12-11):  a write may remove rows of the
 * incarnations it presumes dead;  every add stays its own.  Those
 * incarnations leave the waiting set, and their counters go once they
 * hold no row */
void lockf_removes_dead_rows()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  ASSERT_EQ(0, lockf(h, I1, grant(3, I1, deleg::READ)));
  ASSERT_EQ(0, lockf(h, I1, {}, nullptr, nullptr, 0, {}, 1));
  ASSERT_TRUE(h.lockf->waiting.contains(I1));
  const boost::container::flat_set<uint64_t> dead{I1};
  h.opens.erase(I1);			// expired:  its opens before its rows (§9)
  /* the rebind:  I1's lock, reclaimed into I2's own rows, in one write */
  auto rebind = owner_ops(1, 2, false, {{lock_op::LOCK, {I2, 2}, LW, {0, 10}}},
			  I2);
  rebind.remove_owners = {{I1, 2}};
  EXPECT_EQ(-EPERM, lockf(h, I2, rebind)) << "I1 not presumed dead";
  ASSERT_EQ(0, lockf(h, I2, rebind, nullptr, nullptr, 0, {}, 0,
		     dead));
  EXPECT_FALSE(h.lockf->table.owners().contains({I1, 2}));
  EXPECT_FALSE(h.lockf->table.clients.contains({I1, 1}))
    << "its client, with no owner or delegation left";
  EXPECT_EQ(1u, owner_at(h, 2, I2).write.num_intervals());
  EXPECT_FALSE(h.lockf->waiting.contains(I1)) << "the dead wait on nothing";
  EXPECT_TRUE(h.lockf->table.next_rows.contains(I1)) << "it still holds a row";
  /* an add of the dead's is still another's */
  cls_rgw_fsio_lockf_delta add;
  add.add_delegs.push_back({{I1, 3}, deleg::WRITE});
  EXPECT_EQ(-EPERM, lockf(h, I2, add, nullptr, nullptr, 0, {}, 0,
			  dead));
  /* the drop:  its last row, and its counter with it */
  cls_rgw_fsio_lockf_delta drop;
  drop.remove_clients = {{I1, 3}};
  ASSERT_EQ(0, lockf(h, I2, drop, nullptr, nullptr, 0, {}, 0, dead));
  EXPECT_TRUE(h.lockf->table.delegs.empty());
  EXPECT_FALSE(h.lockf->table.next_rows.contains(I1));
  EXPECT_EQ(-EINVAL, lockf(h, I2, {}, nullptr, nullptr, 0, {}, 0,
			   {I2})) << "no caller presumes itself dead";
}

/* a gateway rearms under the same incarnation, so a drop naming it, sent
 * before and landing after, leaves its place in the waiting set while it
 * has an open here;  the op that takes its last open takes its place */
void lockf_waiting_follows_opens()
{
  auto h = head("C0");
  const auto p = join_reader(h, GW1);
  ASSERT_EQ(0, lockf(h, I2, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I2, 2}, LW, {0, 10}}},
				       I2)));
  ASSERT_EQ(0, lockf(h, I1, {}, nullptr, nullptr, 0, {}, 1));
  ASSERT_EQ(0, lockf(h, I2, {}, nullptr, nullptr, 0, {}, 0, {I1}));
  EXPECT_TRUE(h.lockf->waiting.contains(I1)) << "erased by name alone";
  auto left = h;
  fsio::leave_out lout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(left, GW1, next_seq(), p, false, {}, lout, fx));
  EXPECT_FALSE(left.lockf->waiting.contains(I1)) << "kept with no open";
  fsio::expire_out eout;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
  ASSERT_TRUE(h.lockf);
  EXPECT_FALSE(h.lockf->waiting.contains(I1)) << "kept past its expiry";
}

TEST(cls_rgw_fsio, lockf_waiting_follows_opens)
{
  lockf_waiting_follows_opens();
}

/* R6's grace, (g-a) (DECISIONS 2026-12-17):  another's expiry of a
 * presumed-dead incarnation's opens holds their access to its reclaim
 * window's end:  no new share deny or delegation conflicting with it, but
 * for one reclaimed from that incarnation;  its window's end clears it.  A gateway's own expiry (its rearm) holds nothing */
void lockf_held_access()
{
  auto h = head("C0");
  join_reader(h, GW1);
  fsio::expire_out eout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
  ASSERT_TRUE(h.opens.contains(I1)) << "the record kept for what it holds";
  EXPECT_TRUE(h.opens.at(I1).handles.empty());
  EXPECT_EQ(1u, h.opens.at(I1).held_readers);
  EXPECT_EQ(0u, h.opens.at(I1).held_writers);
  EXPECT_FALSE(fx.remove_head);

  cls_rgw_fsio_lockf_delta deny_read;
  deny_read.add_clients[{I2, 1}] = nfs4_client(I2, 1);
  deny_read.add_denies.push_back({{I2, 1}, 9, deny::READ});
  auto deny_write = deny_read;
  deny_write.add_denies = {{{I2, 1}, 9, deny::WRITE}};
  {
    auto c = h;
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, lockf(c, I2, deny_read))
      << "a deny of reads against a held reader";
    EXPECT_FALSE(c.lockf);
  }
  {
    auto c = h;
    EXPECT_EQ(0, lockf(c, I2, deny_write)) << "no writer held";
  }
  {
    auto c = h;
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	      lockf(c, I2, grant(1, I2, deleg::WRITE)))
      << "a write delegation against a held reader";
  }
  {
    auto c = h;
    EXPECT_EQ(0, lockf(c, I2, grant(1, I2, deleg::READ))) << "no writer held";
  }
  {
    auto c = h;
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	      lockf(c, I2, deny_read, nullptr, nullptr, 0, {}, 0,
		    {I1}))
      << "any write may name it dead";
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
	      lockf(c, I2, deny_read, nullptr, nullptr, 0, {}, 0,
		    {}, {I3})) << "reclaimed from another";
    EXPECT_EQ(0, lockf(c, I2, deny_read, nullptr, nullptr, 0, {}, 0,
		       {}, {I1}))
      << "reclaimed from it:  held there beside its opens";
  }
  /* its window's end:  nothing held;  its last sequence number kept to
   * grace, then the record goes */
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx, true));
  ASSERT_TRUE(h.opens.contains(I1));
  EXPECT_EQ(0u, h.opens.at(I1).held_readers);
  EXPECT_EQ(0, lockf(h, I2, deny_read));
  ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx));
  EXPECT_FALSE(h.opens.contains(I1)) << "nothing left in the record";

  /* a gateway that rearmed since, its new open on the head:  its window's
   * end clears what was held and leaves the open */
  auto r = head("C0");
  join_reader(r, GW1);
  fsio::expired_t before;		// a pass names the last handle hinted
  before.add(I1, GW1.handle);
  ASSERT_EQ(0, fsio::expire(r, EXPIRER, before, std::nullopt, eout, fx));
  constexpr cls_rgw_fsio_handle rearmed{I1, 2};
  join_reader(r, rearmed);
  ASSERT_EQ(0, fsio::expire(r, EXPIRER, {I1}, std::nullopt, eout, fx, true));
  EXPECT_EQ(0u, r.opens.at(I1).held_readers);
  ASSERT_NE(nullptr, r.find(rearmed)) << "a live open taken by the end";

  /* a late open of the dead gateway's, and its close:  the reply says its
   * access is held, so it keeps the hint the window's end needs */
  auto l = head("C0");
  join_reader(l, GW1);
  ASSERT_EQ(0, fsio::expire(l, EXPIRER, before, std::nullopt, eout, fx));
  const auto late = join_reader(l, rearmed);
  fsio::leave_out lout;
  ASSERT_EQ(0, fsio::leave(l, rearmed, next_seq(), late, false, {}, lout, fx));
  EXPECT_TRUE(lout.held);
  auto n = head("C0");
  const auto only = join_reader(n, GW1);
  fsio::leave_out nout;
  ASSERT_EQ(0, fsio::leave(n, GW1, next_seq(), only, false, {}, nout, fx));
  EXPECT_FALSE(nout.held);

  /* that gateway's own expiry, at its rearm, ends what another's held */
  auto b = head("C0");
  join_reader(b, GW1);
  ASSERT_EQ(0, fsio::expire(b, EXPIRER, {I1}, std::nullopt, eout, fx));
  ASSERT_EQ(1u, b.opens.at(I1).held_readers);
  ASSERT_EQ(0, fsio::expire(b, {I1, 0}, {I1}, std::nullopt, eout, fx));
  EXPECT_TRUE(!b.opens.contains(I1) || !b.opens.at(I1).held_readers);

  /* a moved writer keeps one reader count, which every pass puts back:
   * no open, so never held, however many passes */
  auto m = head("C0");
  fsio::join_out j1, j2;
  ASSERT_EQ(0, fsio::join(m, {GW1, next_seq(), true, 1, 10, {}}, j1, fx));
  ASSERT_EQ(0, fsio::join(m, {GW2, next_seq(), true, 2, 10, {}}, j2, fx));
  fsio::construct_out co;
  ASSERT_EQ(0, fsio::construct(m, {GW2, next_seq(), j2.bound, {}}, co, fx));
  ASSERT_NE(nullptr, m.find(GW1));
  ASSERT_TRUE(m.find(GW1)->moved_from);
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(0, fsio::expire(m, EXPIRER, {I1}, std::nullopt, eout, fx));
  }
  EXPECT_EQ(0u, m.opens.at(I1).held_readers);

  /* its own expiry, at a rearm */
  auto s = head("C0");
  join_reader(s, GW1);
  ASSERT_EQ(0, fsio::expire(s, {I1, 2}, {I1}, std::nullopt, eout, fx));
  ASSERT_TRUE(!s.opens.contains(I1) || (!s.opens.at(I1).held_readers &&
					!s.opens.at(I1).held_writers))
    << "a gateway's own expiry holds nothing";
}

TEST(cls_rgw_fsio, lockf_held_access)
{
  lockf_held_access();
}

/* (g-a), a dead incarnation's writers on a shadow, whose counts expiry
 * leaves:  held once the fenced finalize, the completed publish or the
 * abandon removes them, each once */
void lockf_held_writers()
{
  constexpr cls_rgw_fsio_handle EXPIRER2{101, 0};
  cls_rgw_fsio_lockf_delta deny_read;
  deny_read.add_clients[{I3, 1}] = nfs4_client(I3, 1);
  deny_read.add_denies.push_back({{I3, 1}, 9, deny::READ});
  auto deny_write = deny_read;
  deny_write.add_denies = {{{I3, 1}, 9, deny::WRITE}};
  auto held = [](const cls_rgw_fsio_head& h, uint64_t inc) {
    const auto i = h.opens.find(inc);
    return i == h.opens.end() ? 0u : i->second.held_writers;
  };
  auto denied = [&](const cls_rgw_fsio_head& h) {
    for (const auto& d : {deny_read, deny_write}) {
      auto c = h;
      EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, lockf(c, I3, d));
    }
  };
  fsio::expire_out eout;
  cls_rgw_fsio_effects fx;

  /* the fenced finalize (§3.7) */
  {
    auto h = head("C0");
    const auto s = construct(h, GW1);
    ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx));
    EXPECT_TRUE(eout.finalize);
    EXPECT_EQ(0u, held(h, I1)) << "its count still there";
    denied(h);
    auto own = h;
    cls_rgw_fsio_id to;
    ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
    EXPECT_EQ(1u, held(h, I1));
    denied(h);
    /* taken over, and passed again:  held once */
    ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER2, s, {I1, IX}, to));
    ASSERT_EQ(0, fsio::expire(h, EXPIRER2, {I1, IX}, std::nullopt, eout, fx));
    EXPECT_EQ(1u, held(h, I1));
    ASSERT_EQ(0, publish(h, EXPIRER2, to));
    EXPECT_EQ(1u, held(h, I1)) << "gone with the finalize's publish";
    denied(h);
    ASSERT_EQ(0, fsio::expire(h, EXPIRER2, {I1}, std::nullopt, eout, fx,
			      true));
    EXPECT_EQ(0u, held(h, I1));
    EXPECT_EQ(0, lockf(h, I3, deny_read));
    /* its own, at its rearm */
    ASSERT_EQ(0, fsio::fenced_finalize(own, {I1, 0}, s, {I1}, to));
    EXPECT_EQ(0u, held(own, I1)) << "a gateway's own finalize holds nothing";
  }

  /* a dead publisher's versioned publish, completed (§4.2) */
  {
    auto h = olh();
    fsio::join_out out;
    ASSERT_EQ(0, join_and_construct(h, {GW1, next_seq(), true, 1, 10, {}, "I1"},
				    out, fx));
    ASSERT_EQ(0, fsio::ready(h, GW1, out.bound, {{0, 0}}));
    fsio::publish_intent intent{"I2", "tok", 77};
    fsio::leave_out lout;
    ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), out.bound, true, {}, lout, fx,
			     &intent));
    fsio::replace_in in;
    in.mode = fsio::replace_mode::PUBLISH;
    in.versioned = true;
    in.complete = true;
    in.caller = EXPIRER;
    in.shadow = out.bound;
    in.expired = {I1};
    fsio::replace_out rout;
    auto own = h;
    ASSERT_EQ(0, fsio::replace_head(h, in, rout, fx));
    EXPECT_EQ(1u, held(h, I1));
    denied(h);
    in.caller = {I1, 0};
    ASSERT_EQ(0, fsio::replace_head(own, in, rout, fx));
    EXPECT_EQ(0u, held(own, I1)) << "a gateway's own";
  }

  /* an abandoned construction (§3.8):  its constructor's open, and a moved
   * writer's:  sent back, expired there;  with nowhere to go, released */
  for (const bool released : {false, true}) {
    SCOPED_TRACE(released);
    auto h = head("C0");
    h.olh = released;
    const auto p = join_writer(h, GW1);
    join_writer(h, GW2);
    fsio::construct_out co;
    ASSERT_EQ(0, construct_call(h, GW1, p, co, fx));
    if (released) {
      ASSERT_EQ(0, supersede(h, 2000));
    }
    auto live = h;
    for (int i = 0; i < 3; ++i) {
      ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1, I2}, i ? std::nullopt :
				std::optional(co.bound), eout, fx));
    }
    EXPECT_EQ(1u, held(h, I1)) << "the constructor's";
    EXPECT_EQ(1u, held(h, I2)) << "the moved writer's";
    denied(h);
    /* the moved writer's gateway alive:  nothing of its held */
    ASSERT_EQ(0, fsio::expire(live, EXPIRER, {I1}, co.bound, eout, fx));
    EXPECT_EQ(1u, held(live, I1));
    EXPECT_EQ(0u, held(live, I2));
  }
}

TEST(cls_rgw_fsio, lockf_held_writers)
{
  lockf_held_writers();
}

/* recovery core 1.3, step 3a (DECISIONS 2026-12-24):  a writer's open
 * reclaim from a presumed-dead gateway (its window open) fences that
 * gateway's handles on the head it names:  their writer opens on the
 * shadow go, held, the shadow stays unpublished and the reclaiming writer
 * joins it;  every call naming one of them is refused from then on, one
 * past them is not, and its window's end clears the fence */
TEST(cls_rgw_fsio, reclaim_fences_the_dead_writer)
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  const auto* e = h.hdr->find(s);
  ASSERT_TRUE(e && e->state == cls_rgw_fsio_cs_state::READY);
  /* a reader's reclaim fences too (C5, 2026-12-28), and leaves the writer's
   * open on the shadow, for the window's end to publish */
  {
    auto r = h;
    fsio::join_in in{GW2, next_seq(), false, 1, 10, {}};
    in.expired.last[I1] = GW1.handle;
    in.reclaim_client = "c";
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(r, in, out, fx));
    EXPECT_EQ(GW1.handle, r.opens.at(I1).fenced);
    EXPECT_NE(nullptr, r.find(GW1)) << "its writer open taken";
  }
  fsio::join_in in{GW2, next_seq(), true, 1, 10, {}};
  in.expired.last[I1] = GW1.handle;
  in.reclaim_client = "c";
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::join(h, in, out, fx));
  EXPECT_EQ(s, out.bound) << "the reclaiming writer joins the shadow";
  e = h.hdr->find(s);
  EXPECT_TRUE(e && e->state == cls_rgw_fsio_cs_state::READY)
    << "left unpublished";
  EXPECT_EQ(GW1.handle, h.opens.at(I1).fenced);
  EXPECT_EQ(1u, h.opens.at(I1).held_writers) << "its access held";
  /* the fenced handle's calls */
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED, fsio::ready(h, GW1, s, {{0, 1}}));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    fsio::extend(h, GW1, s, {0, 2}, 10));
  fsio::leave_out lout;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    fsio::leave(h, GW1, next_seq(), s, true, {}, lout, fx));
  fsio::join_out jout;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    fsio::join(h, {GW1, next_seq(), false, 1, 10, {}}, jout, fx));
  /* B6:  a lock write carrying a fenced handle, alone or merged with one
   * past the fence;  the setid clear of a fenced handle's session */
  const auto lk = owner_ops(1, 2, false,
			    {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}});
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    lockf(h, I1, lk, nullptr, nullptr, 0, {}, 0, {}, {}, {GW1.handle}));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	    lockf(h, I1, lk, nullptr, nullptr, 0, {}, 0, {}, {},
		  {GW1.handle, GW1.handle + 1}));
  EXPECT_FALSE(h.lockf) << "a lock write the fence prevents applied";
  /* one that only removes is not prevented (DECISIONS 2026-12-28):  a lock
   * taken before the fence, unlocked with the fenced handle;  a downgrade
   * adds, and is */
  {
    auto r = h;
    r.opens.at(I1).fenced = 0;
    r.opens.at(I1).handles[GW1.handle].chunk_sets[s].readers = 1;
    ASSERT_EQ(0, lockf(r, I1, lk, nullptr, nullptr, 0, {}, 0, {}, {},
		       {GW1.handle}));
    r.opens.at(I1).handles.erase(GW1.handle);
    r.opens.at(I1).fenced = GW1.handle;
    ASSERT_TRUE(r.lockf);
    cls_rgw_fsio_lockf_delta down, off;
    down.lock_ops = {{lock_op::LOCK, {I1, 2}, LR, {0, 10}}};
    off.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LW, {0, 10}}};
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_FENCED,
	      lockf(r, I1, down, nullptr, nullptr, 0, {}, 0, {}, {},
		    {GW1.handle}));
    EXPECT_EQ(0, lockf(r, I1, off, nullptr, nullptr, 0, {}, 0, {}, {},
		       {GW1.handle}));
    EXPECT_FALSE(r.lockf) << "the lock left with nothing to end it";
  }
  /* a handle of its after the fence, as after a rearm */
  EXPECT_EQ(0, fsio::join(h, {{I1, GW1.handle + 1}, next_seq(), false, 1, 10,
			      {}}, jout, fx));
  EXPECT_EQ(0, lockf(h, I1, lk, nullptr, nullptr, 0, {}, 0, {}, {},
		     {GW1.handle + 1}));
  /* its window's end */
  fsio::expire_out eout;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, {I1}, std::nullopt, eout, fx, true));
  EXPECT_EQ(0u, h.opens.at(I1).fenced);
}

/* §9 (R6, C2, DECISIONS 2026-12-12):  a reclaim rebinds one range of a
 * dead owner:  an UNLOCK of it beside the reclaimer's LOCK, the dead
 * incarnation named;  once the dead owner is gone (its window ended), the
 * same write is stale, never a fresh grant */
void lockf_rebind_finds_dead()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  const boost::container::flat_set<uint64_t> dead{I1};
  auto first = owner_ops(1, 2, false,
			 {{lock_op::UNLOCK, {I1, 2}, LW, {0, 5}},
			  {lock_op::LOCK, {I2, 2}, LW, {0, 5}}}, I2);
  EXPECT_EQ(-EPERM, lockf(h, I2, first)) << "I1 not presumed dead";
  ASSERT_EQ(0, lockf(h, I2, first, nullptr, nullptr, 0, {}, 0,
		     dead));
  EXPECT_EQ(1u, owner_at(h, 2, I1).write.num_intervals())
    << "the dead owner keeps what was not rebound";
  EXPECT_EQ(1u, owner_at(h, 2, I2).write.num_intervals());
  /* its window's end:  the dead rows dropped */
  cls_rgw_fsio_lockf_delta drop;
  drop.remove_clients = {{I1, 1}};
  ASSERT_EQ(0, lockf(h, I2, drop, nullptr, nullptr, 0, {}, 0, dead));
  cls_rgw_fsio_lockf_delta stale;
  stale.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LW, {5, 5}},
		    {lock_op::LOCK, {I2, 2}, LW, {5, 5}}};
  EXPECT_EQ(-ESTALE, lockf(h, I2, stale, nullptr, nullptr, 0, {},
			   0, dead)) << "the dead owner gone";
  EXPECT_EQ(1u, owner_at(h, 2, I2).write.num_intervals())
    << "no fresh grant of the rest";
  /* a deny's rebind likewise:  the dead deny gone, the same write stale */
  auto d = head("C0");
  cls_rgw_fsio_lockf_delta held;
  held.add_clients[{I1, 1}] = nfs4_client(I1, 1);
  held.add_denies.push_back({{I1, 1}, 7, deny::READ});
  ASSERT_EQ(0, lockf(d, I1, held));
  cls_rgw_fsio_lockf_delta rebind;
  rebind.add_clients[{I2, 1}] = nfs4_client(I2, 1);
  rebind.remove_denies.push_back({{I1, 1}, 7, deny::READ});
  rebind.add_denies.push_back({{I2, 1}, 9, deny::READ});
  cls_rgw_fsio_lockf_delta gone;
  gone.remove_clients = {{I1, 1}};
  ASSERT_EQ(0, lockf(d, I2, gone, nullptr, nullptr, 0, {}, 0, dead));
  EXPECT_EQ(-ESTALE, lockf(d, I2, rebind, nullptr, nullptr, 0, {},
			   0, dead)) << "the dead deny gone";
  EXPECT_FALSE(d.lockf) << "no fresh deny";
}

/* §7.5 (DECISIONS 2026-12-11):  a share deny is kept under its client's
 * row:  it needs one, keeps it, and goes with it;  a reclaim rebinds it
 * from a dead incarnation's client into the reclaimer's */
void lockf_deny_is_its_clients()
{
  auto h = head("C0");
  cls_rgw_fsio_lockf_delta bare;
  bare.add_denies.push_back({{I1, 1}, 7, deny::WRITE});
  EXPECT_EQ(-ESTALE, lockf(h, I1, bare)) << "a deny with no client row";
  EXPECT_FALSE(h.lockf);
  auto with = bare;
  with.add_clients[{I1, 1}] = nfs4_client(I1, 1);
  ASSERT_EQ(0, lockf(h, I1, with));
  EXPECT_TRUE(h.lockf->table.clients.contains({I1, 1}))
    << "the deny keeps its client";
  /* the reclaim:  the dead client's deny, under the reclaimer's client,
   * its new open */
  cls_rgw_fsio_lockf_delta rebind;
  rebind.add_clients[{I2, 1}] = nfs4_client(I2, 1);
  rebind.add_denies.push_back({{I2, 1}, 9, deny::WRITE});
  rebind.remove_denies.push_back({{I1, 1}, 7, deny::WRITE});
  EXPECT_EQ(-EPERM, lockf(h, I2, rebind)) << "I1 not presumed dead";
  ASSERT_EQ(0, lockf(h, I2, rebind, nullptr, nullptr, 0, {}, 0,
		     {I1}));
  EXPECT_EQ((std::vector<rgw::fsio::lock_deny>{{{I2, 1}, 9, deny::WRITE}}),
	    h.lockf->table.denies);
  EXPECT_FALSE(h.lockf->table.clients.contains({I1, 1}))
    << "the dead client, with nothing left";
  EXPECT_FALSE(h.lockf->table.next_rows.contains(I1));
  /* the client's removal takes its deny */
  cls_rgw_fsio_lockf_delta gone;
  gone.remove_clients = {{I2, 1}};
  ASSERT_EQ(0, lockf(h, I2, gone));
  EXPECT_FALSE(h.lockf) << "nothing left";
}

/* §4:  the lock write is a sequenced call:  a resend (no newer than the
 * caller's last write) changes nothing, though an [MS-FSA] lock would
 * stack;  each gateway numbers its own */
void lockf_sequenced()
{
  auto h = head("C0");
  const auto d = owner_ops(1, 2, true, {{lock_op::LOCK, {I1, 2}, LR, {0, 10}}});
  fsio::lockf_out out;
  ASSERT_EQ(0, lockf(h, I1, d, &out, nullptr, 10));
  EXPECT_EQ((cls_rgw_fsio_lockf_version{I1, 10}), out.version);
  ASSERT_EQ(0, lockf(h, I1, d, &out, nullptr, 10));
  EXPECT_TRUE(out.already_applied);
  EXPECT_EQ(1u, owner_at(h, 2).records.size()) << "a resend stacks nothing";
  cls_rgw_fsio_lockf_delta again;
  again.lock_ops = {{lock_op::LOCK, {I1, 2}, LR, {0, 10}}};
  ASSERT_EQ(0, lockf(h, I1, again, &out, nullptr, 11));
  EXPECT_FALSE(out.already_applied);
  EXPECT_EQ(2u, owner_at(h, 2).records.size()) << "a new call stacks";
  /* another gateway's first call, whatever this one's number */
  ASSERT_EQ(0, lockf(h, I2, owner_ops(3, 4, true,
				       {{lock_op::LOCK, {I2, 4}, LR, {20, 10}}}, I2),
		     &out, nullptr, 1));
  EXPECT_FALSE(out.already_applied);
  EXPECT_EQ(1u, owner_at(h, 4, I2).records.size());
  EXPECT_EQ((cls_rgw_fsio_lockf_version{I2, 1}), out.version);
}

/* §4:  a resend is answered already applied whatever became of the record
 * since:  emptied, made again by another gateway, or written by one */
void lockf_resend_after_others_wrote()
{
  const auto lock = [](uint64_t row, uint64_t inc = I1) {
    return owner_ops(row, row + 1, true,
		     {{lock_op::LOCK, {inc, row + 1}, LR, {0, 10}}}, inc);
  };
  cls_rgw_fsio_lockf_delta un;
  un.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 10}}};
  auto opened = [] {
    auto h = head("C0");
    fsio::join_out jo;
    cls_rgw_fsio_effects fx;
    EXPECT_EQ(0, fsio::join(h, {GW1, next_seq(), false, 1, 10}, jo, fx));
    EXPECT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 2, 10}, jo, fx));
    return h;
  };
  fsio::lockf_out out;
  /* the unlock empties the record;  its resend alone, then with another
   * gateway's record there */
  auto h = opened();
  ASSERT_EQ(0, lockf(h, I1, lock(1)));
  const auto seq = ++lockf_seq;
  ASSERT_EQ(0, lockf(h, I1, un, &out, nullptr, seq));
  ASSERT_FALSE(h.lockf);
  ASSERT_EQ(0, lockf(h, I1, un, &out, nullptr, seq));
  EXPECT_TRUE(out.already_applied);
  EXPECT_FALSE(out.present);
  ASSERT_EQ(0, lockf(h, I2, lock(1, I2)));
  const auto taken = *h.lockf;
  ASSERT_EQ(0, lockf(h, I1, un, &out, nullptr, seq));
  EXPECT_TRUE(out.already_applied);
  EXPECT_EQ(taken, *h.lockf) << "the other's record untouched";
  EXPECT_EQ(0, lockf(h, I1, un)) << "a new call:  an unlock of nothing";
  EXPECT_EQ(taken.table, h.lockf->table) << "the other's rows untouched";
  /* a lock, then another gateway's write:  not stacked twice */
  auto g = opened();
  const auto first = ++lockf_seq;
  ASSERT_EQ(0, lockf(g, I1, lock(1), &out, nullptr, first));
  ASSERT_EQ(0, lockf(g, I2, lock(3, I2), &out));
  const auto written = *g.lockf;
  ASSERT_EQ(0, lockf(g, I1, lock(1), &out, nullptr, first));
  EXPECT_TRUE(out.already_applied);
  EXPECT_EQ(written, *g.lockf);
}

/* §3, §5:  owners at fresh rows of known clients;  an unlock of nothing
 * is a no-op;  an owner left holding nothing is dropped, with it its
 * client, and with them the record;  a removed client takes its owners */
void lockf_owners()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1,
		     owner_ops(1, 2, false,
			       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  cls_rgw_fsio_lockf_delta bad;
  bad.add_owners[{I1, 1}] = lock_owner{{I1, 1}, 1, 0, "x", false};
  EXPECT_EQ(-ESTALE, lockf(h, I1, bad)) << "below next_row:  planned again (H-1)";
  bad.add_owners.clear();
  bad.add_owners[{I1, 9}] = lock_owner{{I1, 7}, 1, 0, "x", false};
  EXPECT_EQ(-ESTALE, lockf(h, I1, bad)) << "no such client";
  bad.add_owners.clear();
  bad.add_owners[{I1, 2}] = lock_owner{{I1, 1}, 1, 0, "other", false};
  EXPECT_EQ(-EEXIST, lockf(h, I1, bad)) << "a held row, another owner";
  cls_rgw_fsio_lockf_delta un;
  un.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {2, 3}}};
  ASSERT_EQ(0, lockf(h, I1, un));
  EXPECT_EQ(2u, owner_at(h, 2).write.num_intervals()) << "an unlock splits";
  un.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 10}}};
  /* another client's lock keeps the record, not the emptied owner */
  ASSERT_EQ(0, lockf(h, I1,
		     owner_ops(3, 4, false,
			       {{lock_op::LOCK, {I1, 4}, LR, {20, 10}}})));
  ASSERT_EQ(0, lockf(h, I1, un));
  ASSERT_TRUE(h.lockf);
  EXPECT_FALSE(h.lockf->table.owners().contains(rgw::fsio::lock_row{I1, 2})) << "emptied, dropped";
  EXPECT_FALSE(h.lockf->table.clients.contains(rgw::fsio::lock_row{I1, 1})) << "its client with it";
  EXPECT_TRUE(h.lockf->table.clients.contains(rgw::fsio::lock_row{I1, 3}));
  EXPECT_EQ(5u, h.lockf->table.next_row(I1).n) << "a dropped row is not reused";
  cls_rgw_fsio_lockf_delta last;
  last.lock_ops = {{lock_op::UNLOCK, {I1, 4}, LR, {20, 10}}};
  ASSERT_EQ(0, lockf(h, I1, last));
  EXPECT_FALSE(h.lockf) << "the last lock's unlock takes the record";
  /* the resend of that last unlock, after the record went */
  un.add_clients[{I1, 1}] = nfs4_client(I1, 1);
  EXPECT_EQ(0, lockf(h, I1, un)) << "an unlock of nothing";
  EXPECT_FALSE(h.lockf) << "and it makes no record";
  /* a removed client takes its owners */
  auto g = head("C0");
  ASSERT_EQ(0, lockf(g, I1,
		     owner_ops(1, 2, false,
			       {{lock_op::LOCK, {I1, 2}, LR, {0, 10}}})));
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients.push_back({I1, 1});
  ASSERT_EQ(0, lockf(g, I1, rm));
  EXPECT_FALSE(g.lockf);
}

/* locking design §9, the open move:  a reclaimed open brings its deny and its
 * locks, whole and in their order, from a dead gateway, or from one alive that
 * gave it up, which is not fenced and keeps its counts;  another open-owner's
 * stay.  More than the rows reserved, or rows below the next, ESTALE, nothing
 * done (H-1) */
/* one client's reclaims at two gateways (locking design §9, 2026-12-29):  the
 * second, planned before the first landed, waits where the first took a lock or
 * a deny, and not for what its client took there itself */
void a_second_reclaim_waits()
{
  using type = rgw::fsio::lock_owner_type;
  auto client = [](uint64_t inc) {
    rgw::fsio::lock_client c;
    c.owner_type = static_cast<uint32_t>(type::NFS4_OPEN);
    c.incarnation = inc;
    c.client_id = inc;
    c.client_owner = "host";
    return c;
  };
  for (const bool with_deny : {false, true}) {
    SCOPED_TRACE(with_deny);
    auto h = head("C0");
    join_reader(h, GW1);
    cls_rgw_fsio_lockf_delta d;
    d.add_clients[{I1, 1}] = client(I1);
    if (with_deny) {
      d.add_denies.push_back({{I1, 1}, 1, deny::WRITE, "A"});
    } else {
      lock_owner a{{I1, 1}, 1, 5, "", false};
      a.open_owner = "A";
      d.add_owners[{I1, 2}] = a;
      d.lock_ops = {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}};
    }
    ASSERT_EQ(0, lockf(h, I1, d, nullptr, nullptr, 0, {}, 0, {}, {},
		       {GW1.handle}));
    auto reclaim = [&](const cls_rgw_fsio_handle& by) {
      fsio::join_in in{by, next_seq(), false, 1, 10, {}};
      in.reclaim_client = "host";
      in.move = cls_rgw_fsio_open_move{client(by.incarnation), 77, "A", 1, 2};
      in.expired.last[I1] = GW1.handle;
      return in;
    };
    const auto first = reclaim(GW2), second = reclaim(GW3);
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    ASSERT_EQ(0, fsio::join(h, first, out, fx));
    ASSERT_EQ(1u, out.moved);
    if (with_deny) {
      EXPECT_EQ(I1, h.lockf->table.denies.front().reclaimed_from);
    } else {
      EXPECT_EQ(I1, h.lockf->table.owners().begin()->second.reclaimed_from);
    }
    const auto had = h.lockf->table;
    out = {};
    EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::join(h, second, out, fx));
    EXPECT_TRUE(had == h.lockf->table);
    EXPECT_EQ(nullptr, h.find(GW3));
    /* its client gone from the first, which holds its open for reclaim */
    ASSERT_EQ(0, fsio::hold_for_reclaim(h, GW2, "host", "A", true, fx));
    out = {};
    ASSERT_EQ(0, fsio::join(h, second, out, fx));
    EXPECT_EQ(1u, out.moved);
    EXPECT_TRUE(out.took_held);
  }
  /* a lock its client took at a gateway itself holds off nothing */
  auto h = head("C0");
  join_reader(h, GW1);
  join_reader(h, GW2);
  cls_rgw_fsio_lockf_delta d;
  d.add_clients[{I2, 1}] = client(I2);
  lock_owner a{{I2, 1}, 1, 5, "", false};
  a.open_owner = "A";
  d.add_owners[{I2, 2}] = a;
  d.lock_ops = {{lock_op::LOCK, {I2, 2}, LW, {0, 10}}};
  ASSERT_EQ(0, lockf(h, I2, d, nullptr, nullptr, 0, {}, 0, {}, {},
		     {GW2.handle}));
  fsio::join_in in{GW3, next_seq(), false, 1, 10, {}};
  in.reclaim_client = "host";
  in.move = cls_rgw_fsio_open_move{client(I3), 77, "A", 1, 1};
  in.expired.last[I1] = GW1.handle;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, fsio::join(h, in, out, fx));
}

/* recovery core 1.4a, step 6:  a gateway's window over, what it held for reclaim
 * before it died is held no more (2026-12-29) */
TEST(cls_rgw_fsio, a_windows_end_clears_what_was_held)
{
  auto h = head("C0");
  join_reader(h, GW1);
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::hold_for_reclaim(h, GW1, "host", "A", true, fx));
  fsio::expired_t dead;
  dead.add_declared(I1);
  fsio::expire_out out;
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, dead, std::nullopt, out, fx));
  EXPECT_FALSE(h.opens.at(I1).held_for_reclaim.empty())
    << "its client may reclaim until then";
  ASSERT_EQ(0, fsio::expire(h, EXPIRER, dead, std::nullopt, out, fx, true));
  ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx));
  EXPECT_FALSE(h.opens.contains(I1));
}

/* a dead gateway's record left for its sequence numbers alone does not show its
 * reclaim window open (2026-12-29) */
void a_record_of_numbers_ends_no_wait()
{
  auto h = head("C0");
  join_reader(h, GW2);
  h.opens[I1].kept_seqs[GW1.handle] = 3;
  fsio::join_in in{{I2, GW2.handle + 1}, next_seq(), false, 1, 10, {}};
  in.reclaim_client = "host";
  rgw::fsio::lock_client c;
  c.incarnation = I2;
  c.client_owner = "host";
  in.move = cls_rgw_fsio_open_move{c, 77, "A", 1, 1};
  in.expired.last[I1] = GW1.handle;
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-ESRCH, fsio::join(h, in, out, fx));
  h.opens[I1].held_readers = 1;		// before its end
  EXPECT_EQ(0, fsio::join(h, in, out, fx));
}

void locks_move_with_the_open()
{
  using type = rgw::fsio::lock_owner_type;
  for (const bool given : {false, true}) {
    SCOPED_TRACE(given ? "given up by a gateway alive" : "its gateway dead");
    auto h = head("C0");
    join_reader(h, GW1);
    auto smb = [](uint64_t inc, uint64_t id) {
      rgw::fsio::lock_client c;
      c.owner_type = static_cast<uint32_t>(type::SMB);
      c.incarnation = inc;
      c.client_id = id;
      c.client_owner = "durable";
      return c;
    };
    /* two shared locks and one not, stacked, in this order;  a deny;  another
     * open-owner's lock */
    cls_rgw_fsio_lockf_delta d;
    d.add_clients[{I1, 1}] = smb(I1, 7);
    lock_owner a{{I1, 1}, 1, 5, "", true}, b{{I1, 1}, 2, 6, "", true};
    a.open_owner = "A";
    b.open_owner = "B";
    d.add_owners[{I1, 2}] = a;
    d.add_owners[{I1, 3}] = b;
    d.lock_ops = {{lock_op::LOCK, {I1, 2}, LR, {0, 10}},
		  {lock_op::LOCK, {I1, 2}, LR, {0, 10}},
		  {lock_op::LOCK, {I1, 2}, LW, {20, 5}},
		  {lock_op::LOCK, {I1, 3}, LW, {40, 5}}};
    d.add_denies.push_back({{I1, 1}, 1, deny::WRITE, "A"});
    ASSERT_EQ(0, lockf(h, I1, d, nullptr, nullptr, 0, {}, 0, {}, {},
		       {GW1.handle}));
    const auto was = h.lockf->table.owners().at({I1, 2}).records;
    ASSERT_EQ(3u, was.size());
    cls_rgw_fsio_effects fx;
    fsio::join_in in{GW2, next_seq(), true, 1, 10, {}};
    in.reclaim_client = "durable";
    in.move = cls_rgw_fsio_open_move{smb(I2, 9), 77, "A", 1, 2};
    fsio::join_out out;
    if (given) {
      /* alive, and nothing given up:  not its to take */
      auto r = h;
      EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::join(r, in, out, fx));
      ASSERT_EQ(0, fsio::hold_for_reclaim(h, GW1, "durable", "A", true, fx));
    } else {
      in.expired.last[I1] = GW1.handle;
      /* the join decides (2026-12-28):  its window ended since the caller
       * read, its record gone;  or it is back, a newer handle there */
      auto r = h;
      r.opens.erase(I1);
      EXPECT_EQ(-ESRCH, fsio::join(r, in, out, fx));
      r = h;
      join_reader(r, {I1, GW1.handle + 1});
      const auto had = r.lockf->table.owners();
      EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, fsio::join(r, in, out, fx));
      EXPECT_EQ(had, r.lockf->table.owners()) << "taken from a gateway alive";
      EXPECT_EQ(0u, r.opens.at(I1).fenced);
    }
    for (const auto& [first, rows] :
	   std::vector<std::pair<uint64_t, uint32_t>>{{1, 1}, {0, 2}}) {
      auto r = h;
      r.lockf->table.next_rows[I2] = 1;
      in.move->first_row = first;
      in.move->rows = rows;
      out = {};
      EXPECT_EQ(-ESTALE, fsio::join(r, in, out, fx));
      EXPECT_EQ(h.lockf->table.owners(), r.lockf->table.owners());
      EXPECT_EQ(nullptr, r.find(GW2));
    }
    in.move->first_row = 1;
    in.move->rows = 2;
    out = {};
    ASSERT_EQ(0, fsio::join(h, in, out, fx));
    EXPECT_EQ(2u, out.moved);
    EXPECT_EQ(given, out.took_held);
    const auto& t = h.lockf->table;
    ASSERT_TRUE(t.owners().contains({I2, 2}));
    const auto& o = t.owners().at({I2, 2});
    EXPECT_EQ(was, o.records) << "not whole, or not in their order";
    EXPECT_EQ(77u, o.key.open_id);
    EXPECT_EQ((rgw::fsio::lock_row{I2, 1}), o.key.row);
    EXPECT_FALSE(t.owners().contains({I1, 2}));
    EXPECT_TRUE(t.owners().contains({I1, 3})) << "another open-owner's moved";
    ASSERT_EQ(1u, t.denies.size());
    EXPECT_EQ(I2, t.denies.front().incarnation());
    EXPECT_EQ(77u, t.denies.front().open_id);
    EXPECT_TRUE(t.consistent());
    if (given) {
      /* the deny now stands beside that gateway's open, as it did there:
       * nobody's unlock fails for it, and a new deny is judged still */
      cls_rgw_fsio_lockf_delta off, more;
      off.lock_ops = {{lock_op::UNLOCK, {I1, 3}, LW, {40, 5}}};
      auto r = h;
      EXPECT_EQ(0, lockf(r, I1, off, nullptr, nullptr, 0, {}, 0, {}, {},
			 {GW1.handle}));
      more.add_denies.push_back({{I2, 1}, 78, deny::READ, "A"});
      EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT,
		lockf(r, I2, more, nullptr, nullptr, 0, {}, 0, {}, {},
		      {GW2.handle}));
      EXPECT_EQ(0u, h.opens.at(I1).fenced) << "a gateway alive fenced";
      EXPECT_NE(nullptr, h.find(GW1)) << "its count taken";
      EXPECT_TRUE(h.opens.at(I1).held_for_reclaim.empty());
    } else {
      EXPECT_EQ(GW1.handle, h.opens.at(I1).fenced);
    }
  }
}

/* the delegation a moved open left, by its own reclaim later (C1), stands
 * beside the locks that came:  they are one client's.  A lock write is refused
 * for a lock beside another client's write delegation only where it adds one of
 * the two */
void moved_locks_beside_own_delegation()
{
  auto h = head("C0");
  join_reader(h, GW1);
  auto cl = [](uint64_t inc, const std::string& who) {
    rgw::fsio::lock_client c;
    c.incarnation = inc;
    c.client_id = 7;
    c.client_owner = who;
    return c;
  };
  cls_rgw_fsio_lockf_delta d;
  d.add_clients[{I1, 1}] = cl(I1, "A");
  lock_owner a{{I1, 1}, 1, 5, ""};
  a.open_owner = "A";
  d.add_owners[{I1, 2}] = a;
  d.lock_ops = {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}};
  d.add_delegs.push_back({{I1, 1}, rgw::fsio::lock_deleg::WRITE});
  ASSERT_EQ(0, lockf(h, I1, d, nullptr, nullptr, 0, {}, 0, {}, {},
		     {GW1.handle}));
  cls_rgw_fsio_effects fx;
  fsio::join_in in{GW2, next_seq(), false, 1, 10, {}};
  in.reclaim_client = "A";
  in.move = cls_rgw_fsio_open_move{cl(I2, "A"), 77, "A", 1, 2};
  in.expired.last[I1] = GW1.handle;
  fsio::join_out out;
  ASSERT_EQ(0, fsio::join(h, in, out, fx));
  ASSERT_EQ(1u, h.lockf->table.delegs.size());
  auto call = [&h](const cls_rgw_fsio_lockf_delta& d, bool& refused) {
    auto r = h;
    fsio::lockf_in li;
    li.incarnation = I2;
    li.handles = {GW2.handle};
    li.seq = ++lockf_seq;
    li.delta = d;
    fsio::lockf_out lo;
    cls_rgw_fsio_effects fx;
    const int e = fsio::lockf_apply(r, li, lo, fx);
    refused = lo.refused;
    return e;
  };
  bool refused = false;
  cls_rgw_fsio_lockf_delta off, more, other;
  off.lock_ops = {{lock_op::UNLOCK, {I2, 2}, LW, {0, 5}}};
  EXPECT_EQ(0, call(off, refused));
  EXPECT_FALSE(refused) << "an unlock refused for the delegation left";
  more.lock_ops = {{lock_op::LOCK, {I2, 2}, LW, {20, 5}}};
  EXPECT_EQ(0, call(more, refused));
  EXPECT_FALSE(refused) << "its own delegation taken for another client's";
  other.add_clients[{I2, 3}] = cl(I2, "B");
  other.add_owners[{I2, 4}] = lock_owner{{I2, 3}, 2, 6, ""};
  other.lock_ops = {{lock_op::LOCK, {I2, 4}, LR, {40, 5}}};
  EXPECT_EQ(0, call(other, refused));
  EXPECT_TRUE(refused) << "a lock beside another client's write delegation";
}

/* D-15:  a client's open reclaimed at a second gateway, which died before its
 * delegation was:  the open's next reclaim names that one alone, and the
 * delegation, still under the first, does not refuse it.  Another client's does */
void own_delegation_left_behind()
{
  auto h = head("C0");
  join_reader(h, GW1);
  auto cl = [](uint64_t inc, const std::string& who) {
    rgw::fsio::lock_client c;
    c.incarnation = inc;
    c.client_id = 7;
    c.client_owner = who;
    return c;
  };
  cls_rgw_fsio_lockf_delta d;
  d.add_clients[{I1, 1}] = cl(I1, "A");
  d.add_delegs.push_back({{I1, 1}, rgw::fsio::lock_deleg::WRITE});
  ASSERT_EQ(0, lockf(h, I1, d, nullptr, nullptr, 0, {}, 0, {}, {},
		     {GW1.handle}));
  auto reclaim = [&h, &cl](const cls_rgw_fsio_handle& to, uint64_t from,
			   uint64_t last, const std::string& who) {
    cls_rgw_fsio_effects fx;
    fsio::join_in in{to, next_seq(), false, 1, 10, {}};
    in.reclaim_client = who;
    in.move = cls_rgw_fsio_open_move{cl(to.incarnation, who), 77, who, 1, 1};
    in.expired.last[from] = last;
    fsio::join_out out;
    return fsio::join(h, in, out, fx);
  };
  ASSERT_EQ(0, reclaim(GW2, I1, GW1.handle, "A"));
  ASSERT_EQ(1u, h.lockf->table.delegs.size());
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, reclaim(GW3, I2, GW2.handle, "B"));
  EXPECT_EQ(0, reclaim(GW3, I2, GW2.handle, "A"))
    << "refused for its own delegation";
  EXPECT_EQ(1u, h.lockf->table.delegs.size());	// its own reclaim's to take
}

/* locking design §4.5 (N1):  an NLM lock belongs to no open:  its gateway's
 * last leave takes the NFSv4 lock beside it and leaves it, with the
 * gateway's record, whose sequence number answers a resend.  Unlocked with
 * nothing open, by a call with no handle, the record goes, and a deleted
 * object's head */
void nlm_outlives_open()
{
  auto h = head("C0");
  const auto a = join_reader(h, GW1);
  auto nlm = owner_ops(1, 2, false, {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}});
  auto& c = nlm.add_clients.at({I1, 1});
  c.owner_type = static_cast<uint32_t>(rgw::fsio::lock_owner_type::NLM);
  c.client = "caller";
  c.client_owner.clear();
  ASSERT_EQ(0, lockf(h, I1, nlm, nullptr, nullptr, 0, {}, 0, {}, {},
		     {GW1.handle}));
  ASSERT_EQ(0, lockf(h, I1, owner_ops(3, 4, false,
				      {{lock_op::LOCK, {I1, 4}, LW, {20, 5}}}),
		     nullptr, nullptr, 0, {}, 0, {}, {}, {GW1.handle}));
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), a, false, {}, out, fx));
  EXPECT_TRUE(out.held) << "its hint would go with the lock still there";
  EXPECT_FALSE(fx.remove_head);
  ASSERT_TRUE(h.lockf);
  EXPECT_TRUE(h.lockf->table.clients.contains({I1, 1})) << "the NLM lock gone";
  EXPECT_FALSE(h.lockf->table.clients.contains({I1, 3}))
    << "the NFSv4 lock left with its last open";
  ASSERT_TRUE(h.opens.contains(I1)) << "its record gone";
  /* a new lock needs the open again */
  cls_rgw_fsio_lockf_delta more, off;
  more.lock_ops = {{lock_op::LOCK, {I1, 2}, LW, {40, 5}}};
  EXPECT_EQ(-EBADF, lockf(h, I1, more, nullptr, nullptr, 0, {}, 0, {}, {},
			  {GW1.handle}));
  /* unlocked with nothing open;  a resend changes nothing */
  h.id_tag.clear();
  off.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LW, {0, 10}}};
  const auto seq = ++lockf_seq;
  cls_rgw_fsio_effects last;
  EXPECT_EQ(0, lockf(h, I1, off, nullptr, &last, seq, {}, 0, {}, {}, {0}));
  EXPECT_FALSE(h.lockf);
  EXPECT_FALSE(h.opens.contains(I1)) << "its record left";
  EXPECT_TRUE(last.remove_head) << "a deleted object's head left";
  EXPECT_EQ(0, lockf(h, I1, off, nullptr, &last, seq, {}, 0, {}, {}, {0}));
  EXPECT_FALSE(h.lockf);
}

/* the same when that open is a writer's:  its leave starts the publish, and
 * the publish gives it up.  A reader still open here keeps them */
void locks_end_with_publish()
{
  for (const bool reads : {false, true}) {
    SCOPED_TRACE(reads);
    auto h = head("C0");
    const auto cs = construct(h, GW1);
    if (reads) {
      join_reader(h, {I1, GW1.handle + 1});
    }
    ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, false,
					{{lock_op::LOCK, {I1, 2}, LW,
					  {0, 10}}})));
    leave_writer(h, GW1, cs);
    ASSERT_TRUE(h.lockf) << "its open is here till the publish";
    ASSERT_EQ(0, publish(h, GW1, cs));
    EXPECT_EQ(reads, h.lockf.has_value());
  }
}

/* locking design §9 (H-2):  a reclaiming join never answered:  not applied,
 * it never is once its gateway has asked, whatever the handle does since, and
 * until its incarnation's window ends;  applied, the answer says so, and
 * nothing is kept */
void lost_join_never_lands()
{
  auto h = head("C0");
  const auto lost = next_seq();
  bool was = true;
  ASSERT_EQ(0, fsio::keep_seq(h, GW1, lost, was));
  EXPECT_FALSE(was);
  ASSERT_EQ(0, fsio::keep_seq(h, GW1, lost, was));
  EXPECT_FALSE(was) << "a second send takes the first for the join";
  auto lands = [&h, lost] {
    auto r = h;
    fsio::join_out out;
    cls_rgw_fsio_effects fx;
    EXPECT_EQ(0, fsio::join(r, {GW1, lost, false, 1, 10, {}}, out, fx));
    return !out.already_applied;
  };
  EXPECT_FALSE(lands());
  /* the handle opens and closes again, its record emptied by its own call;
   * and its gateway's pass over its own state */
  const auto cs = join_reader(h, GW1);
  EXPECT_FALSE(lands());
  fsio::leave_out lout;
  cls_rgw_fsio_effects fx;
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), cs, false, {}, lout, fx));
  EXPECT_FALSE(lands()) << "dropped with the handle's record";
  ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx, GW1.handle));
  EXPECT_FALSE(lands()) << "dropped by its gateway's own pass";
  ASSERT_EQ(0, fsio::drop_seqs(h, I1, fx));
  EXPECT_FALSE(h.opens.contains(I1)) << "left past its window";
  /* applied */
  fsio::join_out out;
  const auto made = next_seq();
  ASSERT_EQ(0, fsio::join(h, {GW2, made, false, 1, 10, {}}, out, fx));
  ASSERT_EQ(0, fsio::keep_seq(h, GW2, made, was));
  EXPECT_TRUE(was);
  EXPECT_TRUE(h.opens.at(I2).kept_seqs.empty());
}

/* §4:  what rows a gateway still has when its own leave gives up its last
 * open here go with it, however they were left;  not while it has another
 * open, not another gateway's, and not by an expiry, whose incarnation's
 * clients may yet reclaim them */
void locks_end_with_last_open()
{
  auto h = head("C0");
  const cls_rgw_fsio_handle again{I1, GW1.handle + 1};
  const auto a = join_reader(h, GW1);
  const auto b = join_reader(h, again);
  const auto c = join_reader(h, GW2);
  auto mine = owner_ops(1, 2, false, {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}});
  mine.add_denies.push_back({{I1, 1}, 7, deny::WRITE_MAND});
  ASSERT_EQ(0, lockf(h, I1, mine));
  ASSERT_EQ(0, lockf(h, I1, grant(3, I1, deleg::READ)));
  ASSERT_EQ(0, lockf(h, I2, owner_ops(1, 2, false,
				       {{lock_op::LOCK, {I2, 2}, LR, {20, 5}}},
				       I2)));
  const auto all = h.lockf->table;
  auto its = [](const cls_rgw_fsio_head& x, uint64_t inc) {
    return x.lockf && std::any_of(
      x.lockf->table.clients.begin(), x.lockf->table.clients.end(),
      [inc](const auto& r) { return r.first.incarnation == inc; });
  };
  fsio::leave_out out;
  cls_rgw_fsio_effects fx;
  /* presumed dead:  kept for its clients, its late leave taking nothing */
  auto dead = h;
  fsio::expire_out eout;
  ASSERT_EQ(0, fsio::expire(dead, EXPIRER, {I1}, std::nullopt, eout, fx));
  EXPECT_EQ(all, dead.lockf->table) << "taken by an expiry";
  (void)fsio::leave(dead, GW1, next_seq(), a, false, {}, out, fx);
  EXPECT_EQ(all, dead.lockf->table) << "taken by a leave of nothing";
  /* one of two opens, then the last */
  out = {};
  ASSERT_EQ(0, fsio::leave(h, GW1, next_seq(), a, false, {}, out, fx));
  EXPECT_EQ(all, h.lockf->table) << "another open of its own is here";
  const auto seq = next_seq();
  ASSERT_EQ(0, fsio::leave(h, again, seq, b, false, {}, out, fx));
  EXPECT_FALSE(its(h, I1)) << "left with its last open";
  ASSERT_TRUE(its(h, I2)) << "another gateway's taken";
  EXPECT_EQ(1u, h.lockf->table.owners().size());
  EXPECT_TRUE(h.lockf->table.denies.empty());
  EXPECT_TRUE(h.lockf->table.delegs.empty());
  /* the last rows take the record, and a deleted object's head */
  h.id_tag.clear();
  cls_rgw_fsio_effects last;
  out = {};
  ASSERT_EQ(0, fsio::leave(h, GW2, next_seq(), c, false, {}, out, last));
  EXPECT_FALSE(h.lockf);
  EXPECT_TRUE(last.remove_head);
}

/* §4.3:  a write planned from a copy whose rows have gone since (the
 * gateway presumed dead, its rows dropped, and rearmed):  ESTALE, nothing
 * applied, for the caller to read and plan again;  ENOENT is the head's */
void lockf_rows_held()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1,
		     owner_ops(1, 2, false,
			       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  const auto held = h.lockf->table;
  cls_rgw_fsio_lockf_delta d;
  d.lock_ops = {{lock_op::LOCK, {I1, 9}, LW, {20, 10}}};
  EXPECT_EQ(-ESTALE, lockf(h, I1, d)) << "no such owner";
  /* a release beside it is not lost:  planned again with it */
  d.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 10}},
		{lock_op::LOCK, {I1, 9}, LW, {0, 10}}};
  EXPECT_EQ(-ESTALE, lockf(h, I1, d)) << "an unlock granting it";
  d = {};
  d.add_owners[{I1, 9}] = lock_owner{{I1, 7}, 1, 0, "x", false};
  d.lock_ops = {{lock_op::LOCK, {I1, 9}, LW, {20, 10}}};
  EXPECT_EQ(-ESTALE, lockf(h, I1, d)) << "a new owner, no such client";
  d = {};
  d.add_delegs.push_back({{I1, 7}, deleg::READ});
  EXPECT_EQ(-ESTALE, lockf(h, I1, d)) << "a delegation, no such client";
  d = {};
  d.add_denies.push_back({{I1, 7}, 7, deny::WRITE});
  EXPECT_EQ(-ESTALE, lockf(h, I1, d)) << "a deny, no such client";
  EXPECT_EQ(held, h.lockf->table) << "nothing applied";
  /* a removal of what has gone stays a no-op */
  d = {};
  d.lock_ops = {{lock_op::UNLOCK, {I1, 9}, LR, {0, 10}}};
  d.remove_owners = {{I1, 9}};
  d.remove_clients = {{I1, 7}};
  EXPECT_EQ(0, lockf(h, I1, d));
  EXPECT_EQ(held, h.lockf->table);
}

/* §6.2, §3.7:  a fenced finalize removes the dead writers' opens before
 * their chunks are fenced:  a mandatory lock granted meanwhile says so, its
 * list of opens not naming them */
void mandatory_grant_during_a_finalize()
{
  auto h = head("C0");
  const auto s = construct(h, GW1);
  auto take = [&](uint64_t row, bool mandatory) {
    auto d = owner_ops(row, row + 1, false,
		       {{lock_op::LOCK, {I2, row + 1}, LW, {0, 10}}}, I2);
    d.add_owners.begin()->second.mandatory = mandatory;
    fsio::lockf_out out;
    EXPECT_EQ(0, lockf(h, I2, d, &out));
    EXPECT_FALSE(out.refused);
    cls_rgw_fsio_lockf_delta rm;
    rm.remove_clients = {{I2, row}};
    EXPECT_EQ(0, lockf(h, I2, rm));
    return out;
  };
  auto out = take(1, true);
  EXPECT_EQ(CLS_RGW_FSIO_OPEN_WRITER, out.opens[I1] & CLS_RGW_FSIO_OPEN_WRITER);
  EXPECT_FALSE(out.finalizing) << "its writer is listed";
  cls_rgw_fsio_id to;
  ASSERT_EQ(0, fsio::fenced_finalize(h, EXPIRER, s, {I1}, to));
  out = take(3, true);
  EXPECT_FALSE(out.opens.contains(I1));
  EXPECT_TRUE(out.finalizing);
  EXPECT_FALSE(take(5, false).finalizing) << "an advisory lock blocks no I/O";
  ASSERT_EQ(0, publish(h, EXPIRER, to));
  EXPECT_FALSE(take(7, true).finalizing) << "every chunk fenced";
}

/* §5, (a):  one write releases a lock and grants to two new clients, each
 * client's row followed by its owner's, as the plan numbers them */
void lockf_grants_two_new_clients()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1,
		     owner_ops(1, 2, false,
			       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  rgw::fsio::lock_waits w;
  for (uint64_t id : {3, 4}) {
    auto p = rgw::fsio::plan_lock(
      h.lockf->table, w,
      {id, lock_owner{{}, id, 0, "w", false}, LR, {0, 10}, {},
       nfs4_client(I1, id)});
    ASSERT_EQ(-EINPROGRESS, p.result);
    w = std::move(*p.waits);
  }
  const auto p = rgw::fsio::plan_release(h.lockf->table, w, I1, 1);
  ASSERT_EQ((std::vector<uint64_t>{3, 4}), p.woken);
  ASSERT_TRUE(p.changes);
  ASSERT_EQ(0, lockf(h, I1, cls_rgw_fsio_lockf_delta{*p.changes}));
  ASSERT_TRUE(h.lockf);
  const auto& t = h.lockf->table;
  EXPECT_EQ(2u, t.clients.size());
  ASSERT_EQ(2u, t.owners().size());
  for (const auto& [row, o] : t.owners()) {
    EXPECT_FALSE(o.read.empty());
    EXPECT_TRUE(t.clients.contains(o.key.row));
    EXPECT_LT(row, t.next_row(I1));
  }
  /* one row for a client and an owner:  still EINVAL */
  auto same = owner_ops(20, 20, false, {{lock_op::LOCK, {I1, 20}, LR, {50, 1}}});
  EXPECT_EQ(-EINVAL, lockf(h, I1, same));
}

/* §3:  a client's locks and its delegation share its row:  either goes
 * without the other, and the row with the last */
void lockf_client_row_shared()
{
  for (const bool deleg_first : {true, false}) {
    auto h = head("C0");
    auto d = owner_ops(1, 2, false, {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}});
    d.add_delegs.push_back({{I1, 1}, deleg::READ});
    ASSERT_EQ(0, lockf(h, I1, d));
    cls_rgw_fsio_lockf_delta ret, un;
    ret.remove_delegs.push_back({{I1, 1}, deleg::READ});
    un.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 10}}};
    ASSERT_EQ(0, lockf(h, I1, deleg_first ? ret : un));
    ASSERT_TRUE(h.lockf);
    EXPECT_TRUE(h.lockf->table.clients.contains(rgw::fsio::lock_row{I1, 1}));
    EXPECT_EQ(deleg_first, h.lockf->table.owners().contains(rgw::fsio::lock_row{I1, 2}));
    EXPECT_EQ(deleg_first, h.lockf->table.delegs.empty());
    ASSERT_EQ(0, lockf(h, I1, deleg_first ? un : ret));
    EXPECT_FALSE(h.lockf);
  }
}

/* §5, §6:  the re-check of ranges:  two owners' conflicting locks, and a
 * lock beside another client's write delegation, are refused;  the
 * delegation's own client may lock */
void lockf_range_recheck()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1,
		     owner_ops(1, 2, false,
			       {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}})));
  fsio::lockf_out out;
  ASSERT_EQ(0, lockf(h, I1, owner_ops(3, 4, false,
				      {{lock_op::LOCK, {I1, 4}, LR, {5, 10}}}),
		     &out));
  EXPECT_TRUE(out.refused);
  EXPECT_EQ(0, lockf(h, I1, owner_ops(3, 4, false,
					  {{lock_op::LOCK, {I1, 4}, LR, {10, 10}}})))
    << "adjacent";
  auto g = head("C0");
  ASSERT_EQ(0, lockf(g, I1, grant(1, I1, deleg::WRITE)));
  cls_rgw_fsio_lockf_delta own;
  own.add_owners[{I1, 2}] = lock_owner{{I1, 1}, 1, 0, "o", false};
  own.lock_ops = {{lock_op::LOCK, {I1, 2}, LW, {0, 10}}};
  EXPECT_EQ(0, lockf(g, I1, own)) << "the delegation's own client";
  ASSERT_EQ(0, lockf(g, I1, owner_ops(3, 4, false,
				      {{lock_op::LOCK, {I1, 4}, LR, {20, 1}}}),
		     &out));
  EXPECT_TRUE(out.refused) << "beside another client's write delegation";
}

/* §3:  a write growing the record past the cap returns -ENOLCK;  one
 * shrinking it is never refused */
void lockf_cap()
{
  auto h = head("C0");
  ASSERT_EQ(0, lockf(h, I1, owner_ops(1, 2, true,
					  {{lock_op::LOCK, {I1, 2}, LR, {0, 1}}})));
  std::vector<lock_op> many;
  for (uint64_t i = 1; i <= 4000; ++i) {
    many.push_back({lock_op::LOCK, {I1, 2}, LR, {i * 2, 1}});
  }
  cls_rgw_fsio_lockf_delta d;
  d.lock_ops = many;
  EXPECT_EQ(-ENOLCK, lockf(h, I1, d));
  /* past the cap by a skipped check, then shrunk:  accepted */
  fsio::skipped_check = cls_rgw_fsio_check::LOCKF_CAP;
  const int grew = lockf(h, I1, d);
  fsio::skipped_check = cls_rgw_fsio_check::NONE;
  ASSERT_EQ(0, grew);
  cls_rgw_fsio_lockf_delta un;
  un.lock_ops = {{lock_op::UNLOCK, {I1, 2}, LR, {0, 1}}};
  EXPECT_EQ(0, lockf(h, I1, un)) << "a shrinking write";
}

} // anonymous namespace

TEST(cls_rgw_fsio, lockf_sequenced) { lockf_sequenced(); }
TEST(cls_rgw_fsio, lockf_owners) { lockf_owners(); }
TEST(cls_rgw_fsio, lockf_rows_held) { lockf_rows_held(); }
TEST(cls_rgw_fsio, mandatory_grant_during_a_finalize) {
  mandatory_grant_during_a_finalize();
}
TEST(cls_rgw_fsio, locks_end_with_last_open) { locks_end_with_last_open(); }
TEST(cls_rgw_fsio, locks_end_with_publish) { locks_end_with_publish(); }
TEST(cls_rgw_fsio, lost_join_never_lands) { lost_join_never_lands(); }
TEST(cls_rgw_fsio, nlm_outlives_open) { nlm_outlives_open(); }
TEST(cls_rgw_fsio, locks_move_with_the_open) { locks_move_with_the_open(); }
TEST(cls_rgw_fsio, a_second_reclaim_waits) { a_second_reclaim_waits(); }
TEST(cls_rgw_fsio, a_record_of_numbers_ends_no_wait)
{
  a_record_of_numbers_ends_no_wait();
}
TEST(cls_rgw_fsio, moved_locks_beside_own_delegation) { moved_locks_beside_own_delegation(); }
TEST(cls_rgw_fsio, own_delegation_left_behind) { own_delegation_left_behind(); }
TEST(cls_rgw_fsio, lockf_grants_two_new_clients) {
  lockf_grants_two_new_clients();
}
TEST(cls_rgw_fsio, lockf_client_row_shared) { lockf_client_row_shared(); }
TEST(cls_rgw_fsio, lockf_range_recheck) { lockf_range_recheck(); }
TEST(cls_rgw_fsio, lockf_cap) { lockf_cap(); }
TEST(cls_rgw_fsio, join_refuses_share_deny) { join_refuses_share_deny(); }
TEST(cls_rgw_fsio, supersede_passes_delegations) {
  supersede_passes_delegations();
}
TEST(cls_rgw_fsio, join_refuses_delegation) { join_refuses_delegation(); }
TEST(cls_rgw_fsio, delegation_refuses_nfs_changes) { delegation_refuses_nfs_changes(); }
TEST(cls_rgw_fsio, held_for_reclaim_counts_at_its_own) { held_for_reclaim_counts_at_its_own(); }
TEST(cls_rgw_fsio, no_delegation_while_held) { no_delegation_while_held(); }
TEST(cls_rgw_fsio, stat_names_the_write_delegation) { stat_names_the_write_delegation(); }
TEST(cls_rgw_fsio, lockf_semantic) { lockf_semantic(); }
TEST(cls_rgw_fsio, lockf_earlier) { lockf_earlier(); }
TEST(cls_rgw_fsio, lockf_queue_blocked) { lockf_queue_blocked(); }
TEST(cls_rgw_fsio, lockf_own_rows) { lockf_own_rows(); }
TEST(cls_rgw_fsio, lockf_removes_dead_rows) { lockf_removes_dead_rows(); }
TEST(cls_rgw_fsio, lockf_deny_is_its_clients) { lockf_deny_is_its_clients(); }
TEST(cls_rgw_fsio, lockf_waiting) { lockf_waiting(); }
TEST(cls_rgw_fsio, lockf_resend_after_others_wrote) {
  lockf_resend_after_others_wrote();
}
TEST(cls_rgw_fsio, lockf_recheck) { lockf_recheck(); }
TEST(cls_rgw_fsio, lockf_keeps_head) { lockf_keeps_head(); }

/* §4.1, row ids:  adds and removes are idempotent, a different value at
 * a held row or deny is EEXIST, and a row below next_row is never reused */
TEST(cls_rgw_fsio, lockf_delta_idempotent)
{
  auto h = head("C0");
  const auto d = grant(1, I1, deleg::READ);
  const uint64_t seq = ++lockf_seq;
  ASSERT_EQ(0, lockf(h, I1, d, nullptr, nullptr, seq));
  const auto once = *h.lockf;
  ASSERT_EQ(0, lockf(h, I1, d, nullptr, nullptr, seq));
  EXPECT_EQ(once, *h.lockf) << "a resend applies nothing twice";
  ASSERT_EQ(0, lockf(h, I1, d));
  EXPECT_EQ(once.table, h.lockf->table)
    << "and the adds, sent again in a new call, change nothing";
  cls_rgw_fsio_lockf_delta other;
  other.add_clients[{I1, 1}] = nfs4_client(I1, 99);
  EXPECT_EQ(-EEXIST, lockf(h, I1, other));
  cls_rgw_fsio_lockf_delta rm;
  rm.remove_clients.push_back({I1, 1});
  ASSERT_EQ(0, lockf(h, I1, rm));
  ASSERT_FALSE(h.lockf);
  ASSERT_EQ(0, lockf(h, I1, grant(5, I1, deleg::READ)));
  EXPECT_EQ(-ESTALE, lockf(h, I1, grant(3, I1, deleg::READ)))
    << "below next_row:  planned again (H-1)";
}

/* each named check guards something a test sees:  skipped, a test fails */
TEST(cls_rgw_fsio, lockf_checks_are_load_bearing)
{
  const std::vector<std::pair<cls_rgw_fsio_check, void (*)()>> table = {
    {cls_rgw_fsio_check::LOCKF_QUEUE_BLOCKED, lockf_queue_blocked},
    {cls_rgw_fsio_check::LOCKF_OWN_ROWS, lockf_own_rows},
    {cls_rgw_fsio_check::LOCKF_OWN_ROWS, lockf_removes_dead_rows},
    {cls_rgw_fsio_check::LOCKF_WAITING_FOLLOWS_OPENS,
     lockf_waiting_follows_opens},
    {cls_rgw_fsio_check::LOCKF_REBIND_FINDS_DEAD, lockf_rebind_finds_dead},
    {cls_rgw_fsio_check::LOCKF_ROWS_HELD, lockf_rows_held},
    {cls_rgw_fsio_check::LOCKS_END_WITH_LAST_OPEN, locks_end_with_last_open},
    {cls_rgw_fsio_check::LOCKS_END_WITH_PUBLISH, locks_end_with_publish},
    {cls_rgw_fsio_check::MOVE_NUMBER_KEPT, lost_join_never_lands},
    {cls_rgw_fsio_check::LOCKF_DELEG_JUDGES_ADDED,
     moved_locks_beside_own_delegation},
    {cls_rgw_fsio_check::RECLAIM_OWN_DELEGATION, own_delegation_left_behind},
    {cls_rgw_fsio_check::NLM_OUTLIVES_OPEN, nlm_outlives_open},
    {cls_rgw_fsio_check::MOVE_WITH_OPEN, locks_move_with_the_open},
    {cls_rgw_fsio_check::MOVE_COUNTS_ROWS, locks_move_with_the_open},
    {cls_rgw_fsio_check::MOVE_TAKEN_ELSEWHERE, a_second_reclaim_waits},
    {cls_rgw_fsio_check::MOVE_RECORD_HOLDS_ACCESS,
     a_record_of_numbers_ends_no_wait},
    {cls_rgw_fsio_check::MOVE_JOIN_DECIDES, locks_move_with_the_open},
    {cls_rgw_fsio_check::MANDATORY_WAITS_FOR_FENCE,
     mandatory_grant_during_a_finalize},
    {cls_rgw_fsio_check::LOCKF_RECHECK, lockf_recheck},
    {cls_rgw_fsio_check::LOCKF_KEEPS_HEAD, lockf_keeps_head},
    {cls_rgw_fsio_check::LOCKF_SEQ, lockf_sequenced},
    {cls_rgw_fsio_check::LOCKF_SEQ, lockf_resend_after_others_wrote},
    {cls_rgw_fsio_check::LOCKF_RANGE_RECHECK, lockf_range_recheck},
    {cls_rgw_fsio_check::LOCKF_CAP, lockf_cap},
  };
  for (const auto& [check, body] : table) {
    fsio::skipped_check = check;
    ::testing::TestPartResultArray results;
    {
      ::testing::ScopedFakeTestPartResultReporter intercept(
	::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
	&results);
      body();
    }
    fsio::skipped_check = cls_rgw_fsio_check::NONE;
    EXPECT_GT(results.size(), 0) << "check " << int(check)
				 << " not detected";
  }
}

/* inflight/fsio-rename.md P-5:  a rename's hold refuses NFS's attribute
 * change, never S3's, which waits for no NFS state (invariant 14);  the
 * hold stays */
TEST(cls_rgw_fsio_s3_setattrs, passes_a_rename_hold)
{
  const xattrs_t x{{"user.rgw.acl", bl_of("acl")}};
  auto h = head("C0");
  h.hdr.emplace();
  h.hdr->rename_hold = GW1;
  fsio::s3_setattrs_out out;
  EXPECT_EQ(0, fsio::s3_setattrs(h, x, tagging_in(x), out));
  ASSERT_TRUE(h.hdr);
  EXPECT_EQ(GW1, h.hdr->rename_hold);
}

namespace {

int hold_call(cls_rgw_fsio_head& h, fsio::replace_mode mode,
	      const cls_rgw_fsio_handle& renamer,
	      cls_rgw_fsio_effects* fx_out = nullptr)
{
  fsio::replace_in in;
  in.mode = mode;
  in.caller = renamer;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  int r = fsio::replace_head(h, in, out, fx);
  if (fx_out) {
    *fx_out = fx;
  }
  return r;
}

int rename_hold(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& renamer)
{
  return hold_call(h, fsio::replace_mode::RENAME_HOLD, renamer);
}

int rename_release(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& renamer,
		   cls_rgw_fsio_effects* fx = nullptr)
{
  return hold_call(h, fsio::replace_mode::RELEASE_HOLD, renamer, fx);
}

/* a rename's unlink of its source, the ID tag its copy read */
int rename_unlink(cls_rgw_fsio_head& h, const cls_rgw_fsio_handle& renamer,
		  const std::string& id_tag = "t0")
{
  fsio::replace_in in;
  in.mode = fsio::replace_mode::UNLINK;
  in.r = cls_rgw_fsio_id{900, 9};
  in.expected_id_tag = id_tag;
  in.renamer = renamer;
  fsio::replace_out out;
  cls_rgw_fsio_effects fx;
  const int rc = fsio::replace_head(h, in, out, fx);
  if (rc == 0) {
    h.id_tag.clear();			// the method's recreated head has none
  }
  return rc;
}

/* §6.3 step 1 (Z27):  a reader does not block the hold;  a writer does,
 * and the head is left without one.  A second renamer's hold is BUSY, the
 * same renamer's a resend's */
void rename_hold_refuses_writers()
{
  auto h = head("C0");
  join_reader(h, GW2);
  EXPECT_EQ(0, rename_hold(h, GW1)) << "a reader blocked the hold";
  EXPECT_EQ(0, rename_hold(h, GW1)) << "the renamer's resend";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, rename_hold(h, GW3));
  EXPECT_EQ(0, rename_release(h, GW1));
  auto w = head("C0");
  construct(w, GW2);
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY, rename_hold(w, GW1));
  EXPECT_FALSE(w.hdr && w.hdr->rename_hold) << "a writer's head held";
}

/* §6.3 step 2:  no open joins a held head;  after the release one does,
 * and the head is left as it was */
void join_refused_by_hold()
{
  auto h = head("C0");
  ASSERT_EQ(0, rename_hold(h, GW1));
  fsio::join_out out;
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_BUSY,
	    fsio::join(h, {GW2, next_seq(), false, 1, 10, {}}, out, fx));
  EXPECT_FALSE(h.find(GW2)) << "an open joined a held head";
  EXPECT_EQ(0, rename_release(h, GW1));
  EXPECT_FALSE(h.hdr) << "the release left a header";
  EXPECT_EQ(0, fsio::join(h, {GW2, next_seq(), false, 1, 10, {}}, out, fx));
}

/* P-7:  a rename's unlink requires its hold, still its own:  released,
 * or another renamer's, it fails and the source stays;  its own, it
 * removes the source, the hold staying until the release, which then
 * removes the head */
void rename_unlink_requires_hold()
{
  auto h = head("C0");
  ASSERT_EQ(0, rename_hold(h, GW1));
  ASSERT_EQ(0, rename_release(h, GW1));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, rename_unlink(h, GW1))
    << "the unlink of a released hold";
  EXPECT_EQ("t0", h.id_tag) << "the source removed";
  ASSERT_EQ(0, rename_hold(h, GW2));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, rename_unlink(h, GW1))
    << "the unlink under another renamer's hold";
  EXPECT_EQ("t0", h.id_tag) << "the source removed";
  ASSERT_EQ(0, rename_release(h, GW2));
  ASSERT_EQ(0, rename_hold(h, GW1));
  EXPECT_EQ(0, rename_unlink(h, GW1));
  EXPECT_TRUE(h.tracking_only());
  ASSERT_TRUE(h.hdr);
  EXPECT_EQ(GW1, h.hdr->rename_hold);
  cls_rgw_fsio_effects fx;
  EXPECT_EQ(0, rename_release(h, GW1, &fx));
  EXPECT_TRUE(fx.remove_head);
}

/* P-3.7:  the expirer releases a declared-dead renamer's hold, and only
 * a dead one's */
void expire_releases_rename_hold()
{
  auto h = head("C0");
  ASSERT_EQ(0, rename_hold(h, GW1));
  fsio::expire_out out;
  cls_rgw_fsio_effects fx;
  fsio::expired_t alive;
  alive.add(I2);
  EXPECT_EQ(0, fsio::expire(h, EXPIRER, alive, std::nullopt, out, fx, false));
  ASSERT_TRUE(h.hdr);
  EXPECT_EQ(GW1, h.hdr->rename_hold) << "a live renamer's hold released";
  fsio::expired_t dead;
  dead.add(I1);
  EXPECT_EQ(0, fsio::expire(h, EXPIRER, dead, std::nullopt, out, fx, false));
  EXPECT_FALSE(h.hdr && h.hdr->rename_hold) << "a dead renamer's hold kept";
}

/* V-1:  an OLH naming a delete marker has no current version to rename;
 * one naming a version is held */
void versioned_hold_needs_a_version()
{
  auto h = head("C0");
  h.olh = true;
  h.olh_removed = true;
  EXPECT_EQ(-ENOENT, rename_hold(h, GW1));
  EXPECT_FALSE(h.hdr && h.hdr->rename_hold) << "a delete marker held";
  h.olh_removed = false;
  h.olh_instance = "i1";
  EXPECT_EQ(0, rename_hold(h, GW1));
}

/* V-3:  a versioned rename's delete marker requires the OLH head's hold to
 * name its renamer:  none, or another's, CONFLICT */
void rename_check_requires_hold()
{
  auto h = head("C0");
  h.olh = true;
  h.olh_instance = "i1";
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::rename_check(h, GW1))
    << "no hold";
  ASSERT_EQ(0, rename_hold(h, GW2));
  EXPECT_EQ(-CLS_RGW_ERR_FSIO_CONFLICT, fsio::rename_check(h, GW1))
    << "another renamer's hold";
  EXPECT_EQ(0, fsio::rename_check(h, GW2));
}

} // anonymous namespace

TEST(cls_rgw_fsio_rename, versioned_hold_needs_a_version)
{
  versioned_hold_needs_a_version();
}

TEST(cls_rgw_fsio_rename, rename_check_requires_hold)
{
  rename_check_requires_hold();
}

TEST(cls_rgw_fsio_rename, hold_refuses_writers)
{
  rename_hold_refuses_writers();
}

TEST(cls_rgw_fsio_rename, join_refused_by_hold)
{
  join_refused_by_hold();
}

TEST(cls_rgw_fsio_rename, unlink_requires_hold)
{
  rename_unlink_requires_hold();
}

TEST(cls_rgw_fsio_rename, expire_releases_hold)
{
  expire_releases_rename_hold();
}

/* each check above, skipped, and its test fails */
TEST(cls_rgw_fsio_rename, checks_are_detected)
{
  const std::vector<std::pair<cls_rgw_fsio_check, void (*)()>> table = {
    {cls_rgw_fsio_check::RENAME_HOLD_REFUSES_WRITERS,
     rename_hold_refuses_writers},
    {cls_rgw_fsio_check::JOIN_REFUSED_BY_HOLD, join_refused_by_hold},
    {cls_rgw_fsio_check::RENAME_UNLINK_REQUIRES_HOLD,
     rename_unlink_requires_hold},
    {cls_rgw_fsio_check::EXPIRE_RELEASES_RENAME_HOLD,
     expire_releases_rename_hold},
    {cls_rgw_fsio_check::V_RENAME_HOLD_NEEDS_A_VERSION,
     versioned_hold_needs_a_version},
    {cls_rgw_fsio_check::V_RENAME_CHECK_REQUIRES_HOLD,
     rename_check_requires_hold},
  };
  for (const auto& [check, body] : table) {
    fsio::skipped_check = check;
    ::testing::TestPartResultArray results;
    {
      ::testing::ScopedFakeTestPartResultReporter intercept(
	::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ALL_THREADS,
	&results);
      body();
    }
    fsio::skipped_check = cls_rgw_fsio_check::NONE;
    EXPECT_GT(results.size(), 0) << "check " << int(check)
				 << " not detected";
  }
}
