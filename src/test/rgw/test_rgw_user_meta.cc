// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#include <string>
#include <gtest/gtest.h>

#include "rgw_common.h"

using ceph::buffer::list;

static list bl(const std::string& s)
{
  list b;
  b.append(s);
  return b;
}

TEST(UserMetaHttpSafe, Plain)
{
  EXPECT_TRUE(rgw_user_meta_is_http_safe("x-amz-meta-colour", bl("blue")));
  EXPECT_TRUE(rgw_user_meta_is_http_safe("x-amz-meta-a.b_c~d", bl("")));
}

TEST(UserMetaHttpSafe, StoredTerminator)
{
  /* S3 stores a trailing NUL, which is not part of the value */
  EXPECT_TRUE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                         bl(std::string("v\0", 2))));
  EXPECT_TRUE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                         bl(std::string("\0", 1))));
}

TEST(UserMetaHttpSafe, NulLeftAfterTerminator)
{
  /* emission drops one trailing NUL only;  any left would reach the
   * header, so the value is left out */
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                          bl(std::string("v\0\0", 3))));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                          bl(std::string("\0\0", 2))));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                          bl(std::string("a\0b\0", 4))));
}

TEST(UserMetaHttpSafe, NonAsciiUtf8Value)
{
  EXPECT_TRUE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                         bl("\xc3\x84M\xc3\x84Z")));
}

TEST(UserMetaHttpSafe, ValueControlCharacters)
{
  EXPECT_FALSE(rgw_user_meta_is_http_safe(
                 "x-amz-meta-k", bl("a\r\nSet-Cookie: x=y")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k", bl("a\nb")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k", bl("a\tb")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k", bl("a\x7f")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-k",
                                          bl(std::string("a\0b", 3))));
}

TEST(UserMetaHttpSafe, NameNotAToken)
{
  EXPECT_FALSE(rgw_user_meta_is_http_safe("", bl("v")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-a:b", bl("v")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-a b", bl("v")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-a\r\nb", bl("v")));
  EXPECT_FALSE(rgw_user_meta_is_http_safe("x-amz-meta-\xc3\x84", bl("v")));
}
