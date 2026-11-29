// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#include <cstring>
#include <string>
#include <gtest/gtest.h>

#include "driver/rados/rgw_dedup_store.h"

using namespace rgw::dedup;

static disk_record_t make_rec(const std::string& ref_tag)
{
  disk_record_t rec;
  std::memset(&rec.s, 0, sizeof(rec.s));
  rec.obj_name = "obj";
  rec.s.obj_name_len = rec.obj_name.length();
  rec.bucket_name = "bucket";
  rec.s.bucket_name_len = rec.bucket_name.length();
  rec.bucket_id = "bid";
  rec.s.bucket_id_len = rec.bucket_id.length();
  rec.stor_class = "STANDARD";
  rec.s.stor_class_len = rec.stor_class.length();
  rec.s.flags.set_ref_tag_from_tail();
  rec.ref_tag = ref_tag;
  rec.s.ref_tag_len = rec.ref_tag.length();
  return rec;
}

TEST(DedupRecord, IdTagDistinctRoundTrips)
{
  disk_record_t rec = make_rec("tail-tag");
  rec.s.flags.set_id_tag();
  rec.id_tag = "id-tag-after-setattrs";
  rec.s.id_tag_len = rec.id_tag.length();

  char buf[DISK_BLOCK_SIZE] = {};
  size_t n = rec.serialize(buf);
  EXPECT_EQ(n, rec.length());

  disk_record_t out(buf);
  EXPECT_EQ(out.s.rec_version, 0);
  EXPECT_TRUE(out.s.flags.has_id_tag());
  EXPECT_EQ(out.ref_tag, "tail-tag");
  EXPECT_EQ(out.get_id_tag(), "id-tag-after-setattrs");
  EXPECT_EQ(out.length(), n);
}

TEST(DedupRecord, IdTagEqualToRefTagCostsNothing)
{
  disk_record_t plain = make_rec("same-tag");
  char pbuf[DISK_BLOCK_SIZE] = {};
  size_t plain_len = plain.serialize(pbuf);

  disk_record_t rec = make_rec("same-tag");
  rec.s.flags.set_id_tag();  // id_tag left empty:  equal to ref_tag
  char buf[DISK_BLOCK_SIZE] = {};
  size_t n = rec.serialize(buf);
  EXPECT_EQ(n, plain_len);

  disk_record_t out(buf);
  EXPECT_TRUE(out.s.flags.has_id_tag());
  EXPECT_EQ(out.s.id_tag_len, 0);
  EXPECT_EQ(out.get_id_tag(), "same-tag");
}

TEST(DedupRecord, RecordWithoutFlagIgnoresPadBytes)
{
  /* a record from a writer that does not know the flag:  its pad bytes,
   * where id_tag_len now lives, are whatever the buffer held */
  disk_record_t rec = make_rec("tail-tag");
  char buf[DISK_BLOCK_SIZE] = {};
  size_t n = rec.serialize(buf);
  reinterpret_cast<disk_record_t*>(buf)->s.id_tag_len = 0xffff;

  disk_record_t out(buf);
  EXPECT_EQ(out.s.rec_version, 0);
  EXPECT_FALSE(out.s.flags.has_id_tag());
  EXPECT_EQ(out.s.id_tag_len, 0);
  EXPECT_EQ(out.length(), n);
  EXPECT_EQ(out.ref_tag, "tail-tag");
}

TEST(DedupRecord, FieldsBeforeTheIdTagAreUnchanged)
{
  /* a reader that does not know the flag parses the same prefix and stops
   * before the ID tag's bytes;  check that prefix is what it was */
  disk_record_t rec = make_rec("tail-tag");
  rec.manifest_bl.append("manifest");
  rec.s.manifest_len = rec.manifest_bl.length();
  rec.s.flags.set_id_tag();
  rec.id_tag = "id";
  rec.s.id_tag_len = rec.id_tag.length();

  char buf[DISK_BLOCK_SIZE] = {};
  size_t n = rec.serialize(buf);

  disk_record_t out(buf);
  EXPECT_EQ(out.obj_name, "obj");
  EXPECT_EQ(out.bucket_name, "bucket");
  EXPECT_EQ(out.ref_tag, "tail-tag");
  EXPECT_EQ(out.manifest_bl.to_str(), "manifest");
  EXPECT_EQ(std::string(buf + n - 2, 2), "id");
}
