// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

/* FSIO_RADOS_WORK_PLAN.md, the driver's step 4, element 1:  FSIOGeometry
 * against RGW's own manifest iterator and generator, with no cluster */

#include <chrono>
#include <functional>

#include <gtest/gtest.h>

#include "common/ceph_argparse.h"
#include "global/global_init.h"
#include "rgw_fsio_geometry.h"
#include "test_rgw_common.h"

using rgw::sal::FSIOChunk;
using rgw::sal::FSIOGeometry;

namespace {

const DoutPrefix* dpp() {
  static const DoutPrefix dp(g_ceph_context, 1, "test rgw fsio geometry: ");
  return &dp;
}

constexpr uint64_t MiB = 1 << 20;

/* an atomic object as the put processor writes it */
RGWObjManifest atomic(test_rgw_env& env, uint64_t size, uint64_t head_max,
		      uint64_t stripe, const std::string& prefix = {})
{
  RGWObjManifest m;
  RGWObjManifest::generator gen;
  rgw_bucket bucket;
  test_rgw_init_bucket(&bucket, "buck");
  m.set_trivial_rule(head_max, stripe);
  const rgw_obj head(bucket, "obj");
  EXPECT_EQ(0, gen.create_begin(g_ceph_context, &m,
				env.zonegroup.default_placement, nullptr,
				bucket, head));
  for (uint64_t ofs = 0; ofs < size; ) {
    ofs = std::min(ofs + gen.cur_stripe_max_size(), size);
    gen.create_next(ofs);
  }
  if (!prefix.empty()) {
    m.set_prefix(prefix);
  }
  return m;
}

/* a multipart object of the given part sizes, as completion appends them */
RGWObjManifest multipart(test_rgw_env& env, const std::vector<uint64_t>& parts,
			 uint64_t stripe)
{
  rgw_bucket bucket;
  test_rgw_init_bucket(&bucket, "buck");
  RGWObjManifest all;
  for (size_t i = 0; i < parts.size(); ++i) {
    RGWObjManifest pm;
    RGWObjManifest::generator gen;
    pm.set_prefix("upload");
    pm.set_multipart_part_rule(stripe, i + 1);
    rgw_obj head;
    const rgw_placement_rule rule(env.zonegroup.default_placement.name,
				  RGW_STORAGE_CLASS_STANDARD);
    EXPECT_EQ(0, gen.create_begin(g_ceph_context, &pm, rule, nullptr, bucket,
				  head));
    for (uint64_t ofs = stripe; ofs < parts[i]; ofs += stripe) {
      gen.create_next(ofs);
    }
    gen.create_next(parts[i]);
    EXPECT_EQ(0, all.append(dpp(), pm, env.zonegroup, env.zone_params));
  }
  return all;
}

FSIOGeometry geometry(test_rgw_env& env, const RGWObjManifest& m)
{
  ceph::buffer::list bl;
  encode(m, bl);
  FSIOGeometry g;
  EXPECT_EQ(0, FSIOGeometry::make(dpp(), bl, env.zonegroup, env.zone_params,
				  &g));
  return g;
}

/* every chunk of m in range, located at its first, middle and last byte,
 * is the iterator's:  its index its position, its offset, its name;  its
 * capacity the stripe's, the last one's at least what it holds */
void matches_the_iterator(test_rgw_env& env, const RGWObjManifest& m)
{
  const auto g = geometry(env, m);
  uint64_t i = 0;
  for (auto it = m.obj_begin(dpp()); it != m.obj_end(dpp()); ++it, ++i) {
    const uint64_t ofs = it.get_stripe_ofs(), len = it.get_stripe_size();
    const bool last = ofs + len >= m.get_obj_size();
    for (const uint64_t at : {ofs, ofs + len / 2, ofs + len - 1}) {
      const FSIOChunk c = g.locate(dpp(), at);
      SCOPED_TRACE(fmt::format("chunk {} at {}", i, at));
      EXPECT_EQ(i, c.index);
      EXPECT_EQ(ofs, c.ofs);
      EXPECT_EQ(env.get_raw(it.get_location()), c.anchor);
      if (last) {
	EXPECT_GE(c.capacity, len);
      } else {
	EXPECT_EQ(len, c.capacity);
      }
    }
  }
  ASSERT_GT(i, 1u);
}

/* past the end of short, every chunk is the one long, generated at the
 * longer size by RGW's own generator, has */
void continues_as(test_rgw_env& env, const RGWObjManifest& short_m,
		  const RGWObjManifest& long_m)
{
  const auto g = geometry(env, short_m);
  uint64_t i = 0, past = 0;
  for (auto it = long_m.obj_begin(dpp()); it != long_m.obj_end(dpp());
       ++it, ++i) {
    const uint64_t ofs = it.get_stripe_ofs();
    const FSIOChunk c = g.locate(dpp(), ofs);
    SCOPED_TRACE(fmt::format("chunk {} at {}", i, ofs));
    EXPECT_EQ(i, c.index);
    EXPECT_EQ(ofs, c.ofs);
    EXPECT_EQ(env.get_raw(it.get_location()), c.anchor);
    if (ofs + it.get_stripe_size() < long_m.get_obj_size()) {
      EXPECT_EQ(it.get_stripe_size(), c.capacity);
    }
    past += ofs >= short_m.get_obj_size();
  }
  ASSERT_GE(past, 2u) << "the long manifest reaches no chunk past the end";
}

} // anonymous namespace

TEST(FSIOGeometry, AtomicMatchesTheIterator)
{
  test_rgw_env env;
  matches_the_iterator(env, atomic(env, 9 * MiB, 4 * MiB, 4 * MiB));
  matches_the_iterator(env, atomic(env, 21 * MiB + 1000, 512 * 1024, 4 * MiB));
}

TEST(FSIOGeometry, MultipartMatchesTheIterator)
{
  test_rgw_env env;
  matches_the_iterator(env, multipart(env, {10 * MiB, 10 * MiB, 6 * MiB},
				      4 * MiB));
}

TEST(FSIOGeometry, PastTheEndContinuesTheLastRule)
{
  test_rgw_env env;
  const auto short_a = atomic(env, 9 * MiB, 4 * MiB, 4 * MiB);
  continues_as(env, short_a, atomic(env, 21 * MiB, 4 * MiB, 4 * MiB,
				    short_a.get_prefix()));
  /* the last part's rule continues with its part size (plan §6.4) */
  continues_as(env, multipart(env, {10 * MiB, 10 * MiB, 6 * MiB}, 4 * MiB),
	       multipart(env, {10 * MiB, 10 * MiB, 6 * MiB, 6 * MiB, 6 * MiB},
			 4 * MiB));
}

TEST(FSIOGeometry, SmallHeadHoldsItsMaxHeadSize)
{
  test_rgw_env env;
  const auto m = atomic(env, 100, 4 * MiB, 4 * MiB);
  const auto g = geometry(env, m);
  const auto head = env.get_raw(m.get_obj());
  for (const uint64_t at : {uint64_t(0), uint64_t(100), MiB, 4 * MiB - 1}) {
    const FSIOChunk c = g.locate(dpp(), at);
    EXPECT_EQ(0u, c.index) << at;
    EXPECT_EQ(0u, c.ofs) << at;
    EXPECT_EQ(4 * MiB, c.capacity) << at;
    EXPECT_EQ(head, c.anchor) << at;
  }
  const FSIOChunk c = g.locate(dpp(), 4 * MiB);
  EXPECT_EQ(1u, c.index);
  EXPECT_EQ(4 * MiB, c.ofs);
  EXPECT_NE(head, c.anchor);
  EXPECT_EQ(100u, g.size());
}

TEST(FSIOGeometry, ExplicitManifestIsDeclined)
{
  test_rgw_env env;
  rgw_bucket bucket;
  test_rgw_init_bucket(&bucket, "buck");
  std::map<uint64_t, RGWObjManifestPart> objs;
  objs[0].loc = rgw_obj(bucket, "obj");
  objs[0].size = MiB;
  RGWObjManifest m;
  m.set_explicit(MiB, objs);
  ceph::buffer::list bl;
  encode(m, bl);
  FSIOGeometry g;
  EXPECT_EQ(-ENXIO, FSIOGeometry::make(dpp(), bl, env.zonegroup,
				       env.zone_params, &g));
  EXPECT_EQ(-ENXIO, FSIOGeometry::make(dpp(), {}, env.zonegroup,
				       env.zone_params, &g));
}

TEST(FSIOGeometry, ShadowNames)
{
  test_rgw_env env;
  const auto g = geometry(env, atomic(env, 9 * MiB, 4 * MiB, 4 * MiB));
  const cls_rgw_fsio_id id{7, 0xabc};
  for (const uint64_t at : {uint64_t(0), 5 * MiB}) {
    const FSIOChunk c = g.locate(dpp(), at);
    EXPECT_EQ(c.anchor, FSIOGeometry::named(c, "marker", std::nullopt));
    const auto s = FSIOGeometry::named(c, "marker", id);
    EXPECT_EQ(c.anchor.pool, s.pool);
    EXPECT_EQ(cls_rgw_fsio_clone_name("marker", 'd', id, c.anchor.oid), s.oid);
    EXPECT_EQ(c.anchor.loc.empty() ? c.anchor.oid : c.anchor.loc, s.loc);
  }
}

/* plan §6.4, the driver's step 8a:  a published FSIO object's manifest
 * carries the shadow id on its rules */

TEST(FSIOGeometry, RuleCarriesItsId)
{
  RGWObjManifestRule r(0, 4 * MiB, 0, 4 * MiB);
  r.fsio = cls_rgw_fsio_id{7, 0xabc};
  ceph::buffer::list bl;
  encode(r, bl);
  RGWObjManifestRule d;
  auto it = bl.cbegin();
  decode(d, it);
  ASSERT_TRUE(d.fsio);
  EXPECT_EQ(*r.fsio, *d.fsio);
  EXPECT_FALSE(d.fsio_head);
  r.fsio_head = true;
  ceph::buffer::list hb;
  encode(r, hb);
  RGWObjManifestRule dh;
  auto hi = hb.cbegin();
  decode(dh, hi);
  EXPECT_TRUE(dh.fsio_head);
  /* a version 2 rule, as written before:  no id */
  ceph::buffer::list v2;
  ENCODE_START(2, 1, v2);
  encode(uint32_t(0), v2);
  encode(uint64_t(4 * MiB), v2);
  encode(uint64_t(0), v2);
  encode(uint64_t(4 * MiB), v2);
  encode(std::string("p"), v2);
  ENCODE_FINISH(v2);
  RGWObjManifestRule o;
  auto oi = v2.cbegin();
  decode(o, oi);
  EXPECT_FALSE(o.fsio);
  EXPECT_EQ("p", o.override_prefix);
}

/* the published manifest:  the source's, its rules carrying the id;  its
 * head size is kept, the head segment being chunk 0, f(head, id) (zeroing
 * it would renumber the stripes) */
RGWObjManifest published(const RGWObjManifest& source, const cls_rgw_fsio_id& id)
{
  RGWObjManifest m = source;
  m.set_fsio(id);
  return m;
}

/* every location resolves to f(name, id), its locator the name, so every
 * manifest reader follows a published object's chunks unchanged */
/* RGWObjManifestRule as an RGW older than FSIO reads it, version 2 */
struct RuleV2 {
  uint32_t start_part_num = 0;
  uint64_t start_ofs = 0, part_size = 0, stripe_max_size = 0;
  std::string override_prefix;
  void decode(ceph::buffer::list::const_iterator& bl) {
    DECODE_START(2, bl);
    ceph::decode(start_part_num, bl);
    ceph::decode(start_ofs, bl);
    ceph::decode(part_size, bl);
    ceph::decode(stripe_max_size, bl);
    if (struct_v >= 2) {
      ceph::decode(override_prefix, bl);
    }
    DECODE_FINISH(bl);
  }
};

/* an older RGW reads a rule with no FSIO id as before, and fails to decode
 * one with an id, whose chunks it would misname (DECISIONS 2026-11-16) */
TEST(FSIOGeometry, AnOlderReaderFailsOnAnFsioRule)
{
  RGWObjManifestRule r(1, 4 * MiB, 8 * MiB, 4 * MiB);
  r.override_prefix = "p";
  {
    ceph::buffer::list bl;
    encode(r, bl);
    encode(uint32_t(77), bl);
    auto it = bl.cbegin();
    RuleV2 old;
    ASSERT_NO_THROW(old.decode(it));
    EXPECT_EQ(1u, old.start_part_num);
    EXPECT_EQ(4 * MiB, old.start_ofs);
    EXPECT_EQ(8 * MiB, old.part_size);
    EXPECT_EQ(4 * MiB, old.stripe_max_size);
    EXPECT_EQ("p", old.override_prefix);
    uint32_t next = 0;
    decode(next, it);
    EXPECT_EQ(77u, next) << "what follows the rule, read at its place";
  }
  r.fsio = cls_rgw_fsio_id{7, 0xabc};
  ceph::buffer::list bl;
  encode(r, bl);
  auto it = bl.cbegin();
  RuleV2 old;
  EXPECT_THROW(old.decode(it), ceph::buffer::malformed_input);
  /* one that knows it reads it */
  auto now = bl.cbegin();
  RGWObjManifestRule d;
  ASSERT_NO_THROW(decode(d, now));
  EXPECT_EQ(r.fsio, d.fsio);
}

TEST(FSIOGeometry, IteratorNamesPublishedChunks)
{
  test_rgw_env env;
  const auto src = atomic(env, 9 * MiB, 4 * MiB, 4 * MiB);
  const cls_rgw_fsio_id id{7, 0xabc};
  const auto pub = published(src, id);
  const auto marker = src.get_obj().bucket.marker;
  auto a = src.obj_begin(dpp());
  auto b = pub.obj_begin(dpp());
  size_t n = 0;
  for (; a != src.obj_end(dpp()) && b != pub.obj_end(dpp()); ++a, ++b, ++n) {
    const auto plain = env.get_raw(a.get_location());
    const auto pubraw = env.get_raw(b.get_location());
    EXPECT_EQ(cls_rgw_fsio_clone_name(marker, 'd', id, plain.oid), pubraw.oid);
    EXPECT_EQ(plain.loc.empty() ? plain.oid : plain.loc, pubraw.loc);
    EXPECT_EQ(plain.pool, pubraw.pool);
  }
  EXPECT_EQ(3u, n);
  /* a seek resolves the same names as a walk:  RGW's read() seeks */
  n = 0;
  for (auto w = pub.obj_begin(dpp()); w != pub.obj_end(dpp()); ++w, ++n) {
    auto f = pub.obj_find(dpp(), w.get_stripe_ofs() + 1);
    EXPECT_EQ(env.get_raw(w.get_location()), env.get_raw(f.get_location()))
      << "chunk " << n;
  }
}

/* the head segment is f(head, id) only as a publish leaves it;  once a
 * copy or dedup puts its data in the head object, the head segment is
 * the head object and only the tail stays the shadow's */
TEST(FSIOGeometry, HeadSegmentFollowsFsioHead)
{
  test_rgw_env env;
  const auto src = atomic(env, 9 * MiB, 4 * MiB, 4 * MiB);
  const cls_rgw_fsio_id id{7, 0xabc};
  auto copy = published(src, id);
  EXPECT_TRUE(copy.fsio_head_separate());
  copy.clear_fsio_head();
  EXPECT_FALSE(copy.fsio_head_separate());
  const auto marker = src.get_obj().bucket.marker;
  auto a = src.obj_begin(dpp());
  auto b = copy.obj_begin(dpp());
  size_t n = 0;
  for (; a != src.obj_end(dpp()) && b != copy.obj_end(dpp()); ++a, ++b, ++n) {
    const auto plain = env.get_raw(a.get_location());
    const auto got = env.get_raw(b.get_location());
    if (n == 0) {
      EXPECT_EQ(plain, got) << "the head segment is the head object's";
    } else {
      EXPECT_EQ(cls_rgw_fsio_clone_name(marker, 'd', id, plain.oid), got.oid);
    }
    /* a seek agrees with the walk */
    EXPECT_EQ(got, env.get_raw(copy.obj_find(dpp(), a.get_stripe_ofs() + 1)
				 .get_location()));
  }
  EXPECT_EQ(3u, n);
  const auto g = geometry(env, copy);
  const FSIOChunk c0 = g.locate(dpp(), 0), c1 = g.locate(dpp(), 5 * MiB);
  EXPECT_EQ(c0.anchor, FSIOGeometry::named(c0, marker, std::nullopt));
  EXPECT_EQ(cls_rgw_fsio_clone_name(marker, 'd', id, c1.anchor.oid),
	    FSIOGeometry::named(c1, marker, std::nullopt).oid);
}

/* the geometry's anchors are plain, so a later shadow's names do not
 * grow;  the content is named with the published id */
TEST(FSIOGeometry, GeometryAnchorsArePlain)
{
  test_rgw_env env;
  const auto src = atomic(env, 9 * MiB, 4 * MiB, 4 * MiB);
  const cls_rgw_fsio_id id{7, 0xabc}, next{8, 0xdef};
  const auto g = geometry(env, published(src, id));
  const auto plain = geometry(env, src);
  const auto marker = src.get_obj().bucket.marker;
  for (const uint64_t at : {uint64_t(0), 5 * MiB, 8 * MiB}) {
    const FSIOChunk c = g.locate(dpp(), at), p = plain.locate(dpp(), at);
    EXPECT_EQ(p.anchor, c.anchor) << at;
    ASSERT_TRUE(c.content) << at;
    EXPECT_EQ(cls_rgw_fsio_clone_name(marker, 'd', id, c.anchor.oid),
	      FSIOGeometry::named(c, marker, std::nullopt).oid);
    EXPECT_EQ(cls_rgw_fsio_clone_name(marker, 'd', next, c.anchor.oid),
	      FSIOGeometry::named(c, marker, next).oid);
    EXPECT_EQ(p.anchor, FSIOGeometry::named(p, marker, std::nullopt));
  }
}

/* §6.8:  a new shadow's counter starts past the published one's */
TEST(FSIOGeometry, CounterSeedFollowsTheManifest)
{
  test_rgw_env env;
  const auto src = atomic(env, 9 * MiB, 4 * MiB, 4 * MiB);
  EXPECT_EQ(0u, geometry(env, src).max_counter());
  EXPECT_EQ(7u, geometry(env, published(src, {7, 0xabc})).max_counter());
}

int main(int argc, char** argv)
{
  auto args = argv_to_vec(argc, argv);
  auto cct = global_init(nullptr, args, CEPH_ENTITY_TYPE_CLIENT,
			 CODE_ENVIRONMENT_UTILITY,
			 CINIT_FLAG_NO_DEFAULT_CONFIG_FILE);
  common_init_finish(g_ceph_context);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

/* a manifest's holes, through its encoding */
RGWObjManifest recoded(const RGWObjManifest& m)
{
  ceph::buffer::list bl;
  encode(m, bl);
  RGWObjManifest d;
  auto it = bl.cbegin();
  decode(d, it);
  EXPECT_TRUE(it.end());
  return d;
}

/* every stripe is a hole where `missing` says so, by its position, however
 * the iterator came to it;  the end is none */
void holes_match(const RGWObjManifest& m,
		 const std::function<bool(uint64_t)>& missing)
{
  uint64_t i = 0;
  for (auto it = m.obj_begin(dpp()); it != m.obj_end(dpp()); ++it, ++i) {
    SCOPED_TRACE(fmt::format("stripe {} at {}", i, it.get_stripe_ofs()));
    ASSERT_EQ(missing(i), it.is_hole());
    if (it.is_hole()) {
      /* where it ends, the next stripe written begins */
      const auto next = m.obj_find(dpp(), it.hole_end());
      EXPECT_FALSE(next.is_hole());
      EXPECT_EQ(it.hole_end(), next.get_ofs());
    }
    for (const uint64_t at : {uint64_t{0}, it.get_stripe_size() / 2,
			      it.get_stripe_size() - 1}) {
      ASSERT_EQ(missing(i),
		m.obj_find(dpp(), it.get_stripe_ofs() + at).is_hole());
    }
  }
  EXPECT_FALSE(m.obj_end(dpp()).is_hole());
}

/* m published, its stripes `missing` holes */
RGWObjManifest with_holes(RGWObjManifest m,
			  const std::function<bool(uint64_t)>& missing)
{
  RGWObjHoles h;
  uint64_t i = 0;
  for (auto it = m.obj_begin(dpp()); it != m.obj_end(dpp()); ++it, ++i) {
    if (missing(i)) {
      h.add(it.get_stripe_ofs(), it.get_stripe_size());
    }
  }
  m.set_fsio(cls_rgw_fsio_id{7, 0xabc}, std::move(h));
  return m;
}

TEST(FSIOHoles, IteratorFindsThem)
{
  test_rgw_env env;
  const RGWObjManifest layouts[] = {
    atomic(env, 41 * MiB, 4 * MiB, 4 * MiB),
    atomic(env, 41 * MiB + 1000, 512 * 1024, 4 * MiB),
    multipart(env, {10 * MiB, 10 * MiB, 6 * MiB}, 4 * MiB),
    multipart(env, {5 * MiB, 5 * MiB, 5 * MiB, 3 * MiB}, 4 * MiB),
    multipart(env, {10 * MiB + 1, 10 * MiB + 1, 7 * MiB}, 4 * MiB),
    multipart(env, {10 * MiB, 7 * MiB + 3, 6 * MiB}, 4 * MiB)};
  const std::function<bool(uint64_t)> patterns[] = {
    [](uint64_t) { return false; },
    [](uint64_t i) { return i == 0; },
    [](uint64_t i) { return i == 1 || i == 2; },
    [](uint64_t i) { return i % 2 == 0; },
    [](uint64_t i) { return i % 2 == 1; },
    [](uint64_t i) { return i >= 2 && i <= 5; }};
  int n = 0;
  for (const auto& l : layouts) {
    uint64_t stripes = 0;
    for (auto it = l.obj_begin(dpp()); it != l.obj_end(dpp()); ++it) {
      ++stripes;
    }
    for (const auto& p : patterns) {
      SCOPED_TRACE(n++);
      /* the last stripe ends the file, so it was written */
      const auto missing = [&](uint64_t i) { return i + 1 < stripes && p(i); };
      const auto m = with_holes(l, missing);
      holes_match(m, missing);
      holes_match(recoded(m), missing);
      EXPECT_EQ(m.fsio_holes(), recoded(m).fsio_holes());
    }
  }
}

/* a copy that shares the tail keeps them;  the first stripe's data put in
 * its head, that stripe is data.  A new publish's replace them */
TEST(FSIOHoles, FollowTheManifest)
{
  test_rgw_env env;
  const auto m = with_holes(atomic(env, 41 * MiB, 4 * MiB, 4 * MiB),
			    [](uint64_t i) { return i <= 1 || i == 5; });
  RGWObjManifest copy;
  copy = m;
  copy.clear_fsio_head();
  holes_match(recoded(copy), [](uint64_t i) { return i == 1 || i == 5; });
  auto whole = m;
  whole.set_fsio(cls_rgw_fsio_id{8, 0xabc});
  EXPECT_TRUE(recoded(whole).fsio_holes().empty());
  auto plain = m;
  plain.clear_fsio();
  EXPECT_TRUE(plain.fsio_holes().empty());
}

/* an object with no published id:  the bytes version 3 had */
TEST(FSIOHoles, NothingForOtherObjects)
{
  RGWObjManifestRule r(0, 0, 0, 4 * MiB);
  ceph::buffer::list bl;
  encode(r, bl);
  r.fsio = cls_rgw_fsio_id{7, 0xabc};
  r.fsio_holes.add(4 * MiB, 4 * MiB);
  ceph::buffer::list with;
  encode(r, with);
  ceph::buffer::list id;
  encode(*r.fsio, id);
  EXPECT_EQ(bl.length() + id.length() + 4 + r.fsio_holes.encoded().size(),
	    with.length());
}

TEST(FSIOHoles, SizesAsDesigned)
{
  constexpr uint64_t stripe = 4 * MiB, TiB = 1ull << 40;
  RGWObjHoles one;
  one.add(stripe, TiB - 2 * stripe);
  EXPECT_LT(one.encoded().size(), 10u);
  /* n writes of a stripe, evenly over 1 TiB */
  auto spread = [&](uint64_t n, uint64_t at) {
    RGWObjHoles h;
    const uint64_t step = TiB / stripe / n;
    for (uint64_t i = 0; i < n; ++i) {
      h.add(i * step * stripe + at, (step - 1) * stripe);
    }
    return h;
  };
  EXPECT_LE(spread(1000, stripe).encoded().size(), 3100u);
  EXPECT_LE(spread(5000, stripe).encoded().size(), 16384u);
  /* stripes of 5 MiB parts:  4 MiB, then 1 */
  RGWObjHoles parts;
  for (uint64_t i = 0; i < 1000; ++i) {
    parts.add(i * 1005 * MiB + 4 * MiB, 1000 * MiB);
  }
  EXPECT_LE(parts.encoded().size(), 4100u);
  /* one byte off:  longer, and whole */
  const auto odd = spread(1000, stripe + 1);
  ceph::buffer::list bl;
  encode(odd, bl);
  RGWObjHoles d;
  auto it = bl.cbegin();
  decode(d, it);
  EXPECT_EQ(odd, d);
  fmt::print("[ holes ] 1000 spread {}, 5000 {}, 5 MiB parts {}, odd {}\n",
	     spread(1000, stripe).encoded().size(),
	     spread(5000, stripe).encoded().size(), parts.encoded().size(),
	     odd.encoded().size());
}

/* what no encoder makes is refused, never read past */
TEST(FSIOHoles, MalformedIsRefused)
{
  auto bad = [](const std::string& s) {
    ceph::buffer::list bl;
    encode(s, bl);
    RGWObjHoles h;
    auto it = bl.cbegin();
    EXPECT_THROW(decode(h, it), ceph::buffer::error) << s.size();
  };
  bad(std::string("\x01", 1));			// a unit, no hole
  bad(std::string("\x01\x01", 2));		// a gap, no length
  bad(std::string("\x01\x01\x00", 3));		// a hole of nothing
  bad(std::string("\x00\x01\x01", 3));		// no unit
  bad(std::string("\x01\x01\x80", 3));		// cut short
  bad(std::string("\x01\x01\x01\x00\x01", 5));	// two that touch
  bad(std::string(1, '\x01') + std::string(11, '\xff'));	// too long
  bad(std::string("\x80\x80\x80\x80\x80\x80\x80\x80\x80\x01\x01\x02", 12));
}

/* 1 TiB, as holed as the cap allows, walked as RGW's loops walk it */
TEST(FSIOHoles, AWalkIsCheap)
{
  test_rgw_env env;
  constexpr uint64_t stripe = 4 * MiB, stripes = 1ull << 18;
  RGWObjManifest m = atomic(env, 9 * MiB, stripe, stripe);
  m.set_obj_size(stripes * stripe);
  auto walk = [&](const RGWObjManifest& x) {
    uint64_t holes = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (auto it = x.obj_begin(dpp()); it != x.obj_end(dpp()); ++it) {
      holes += it.is_hole();
    }
    return std::make_pair(holes, std::chrono::duration<double, std::milli>(
				   std::chrono::steady_clock::now() - t0).count());
  };
  const auto none = walk(m);
  RGWObjHoles h;
  for (uint64_t i = 0; i < 5000; ++i) {
    h.add((i * 52 + 1) * stripe, 51 * stripe);
  }
  m.set_fsio(cls_rgw_fsio_id{7, 0xabc}, std::move(h));
  const auto some = walk(m);
  EXPECT_EQ(0u, none.first);
  EXPECT_EQ(5000u * 51, some.first);
  fmt::print("[ holes ] a walk of 1 TiB:  {:.0f} ms with none, {:.0f} ms with "
	     "5000\n", none.second, some.second);
}
