// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#pragma once

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

#include "include/buffer.h"
#include "include/encoding.h"

/* The stripes of a published FSIO file that were never written, which read
 * as zeros and have no object (inflight/fsio-published-holes.md).  By byte
 * offset, each on stripe boundaries;  in order, none touching the next.
 *
 * Encoded as run lengths, how far to a hole and how long it is, in turn,
 * each divided by the largest unit that divides them all, as variable-length
 * integers after the unit:  a few bytes a hole. */
struct RGWObjHoles {
  struct hole {
    uint64_t ofs = 0;
    uint64_t len = 0;
    uint64_t end() const { return ofs + len; }
    bool operator==(const hole&) const = default;
  };
  std::vector<hole> holes;

  bool empty() const { return holes.empty(); }
  bool operator==(const RGWObjHoles&) const = default;

  /* the next one, at or past the last's end */
  void add(uint64_t ofs, uint64_t len) {
    if (!len) {
      return;
    }
    if (!holes.empty() && holes.back().end() == ofs) {
      holes.back().len += len;
    } else {
      holes.push_back({ofs, len});
    }
  }

  /* [0, end) is data now */
  void fill_front(uint64_t end) {
    std::erase_if(holes, [end](const auto& h) { return h.end() <= end; });
    if (!holes.empty() && holes.front().ofs < end) {
      auto& h = holes.front();
      h.len = h.end() - end;
      h.ofs = end;
    }
  }

  /* the first hole that ends past ofs, as an index;  `hint`, the last
   * answer:  a walk finds it there or next */
  size_t find(uint64_t ofs, size_t hint = 0) const {
    for (size_t i = hint; i < std::min(hint + 2, holes.size()); ++i) {
      if (ofs < holes[i].end() && (!i || holes[i - 1].end() <= ofs)) {
        return i;
      }
    }
    return std::partition_point(holes.begin(), holes.end(),
                                [ofs](const auto& h) { return h.end() <= ofs; })
      - holes.begin();
  }

  std::string encoded() const {
    if (holes.empty()) {
      return {};
    }
    uint64_t unit = 0;
    for (const auto& h : holes) {
      unit = std::gcd(std::gcd(unit, h.ofs), h.len);
    }
    std::string s;
    auto put = [&s](uint64_t v) {
      for (; v >= 0x80; v >>= 7) {
        s.push_back(static_cast<char>(v | 0x80));
      }
      s.push_back(static_cast<char>(v));
    };
    put(unit);
    uint64_t at = 0;
    for (const auto& h : holes) {
      put((h.ofs - at) / unit);
      put(h.len / unit);
      at = h.end();
    }
    return s;
  }

  void encode(ceph::buffer::list& bl) const {
    using ceph::encode;
    encode(encoded(), bl);
  }
  void decode(ceph::buffer::list::const_iterator& bl) {
    using ceph::decode;
    std::string s;
    decode(s, bl);
    holes.clear();
    auto p = s.begin();
    auto bad = [] {
      throw ceph::buffer::malformed_input("RGWObjHoles");
    };
    auto get = [&]() -> uint64_t {
      uint64_t v = 0;
      for (int shift = 0; ; shift += 7) {
        if (p == s.end() || shift > 63) {
          bad();
        }
        const auto b = static_cast<uint8_t>(*p++);
        if (shift == 63 && b > 1) {
          bad();
        }
        v |= static_cast<uint64_t>(b & 0x7f) << shift;
        if (!(b & 0x80)) {
          return v;
        }
      }
    };
    if (s.empty()) {
      return;
    }
    const uint64_t unit = get();
    uint64_t at = 0;
    while (p != s.end()) {
      hole h;
      uint64_t gap = get(), end = 0;
      if (__builtin_mul_overflow(gap, unit, &gap) ||
          __builtin_mul_overflow(get(), unit, &h.len) ||
          __builtin_add_overflow(at, gap, &h.ofs) ||
          __builtin_add_overflow(h.ofs, h.len, &end) ||
          !h.len || (!gap && !holes.empty())) {
        bad();
      }
      holes.push_back(h);
      at = end;
    }
    if (holes.empty()) {
      bad();
    }
  }
};
WRITE_CLASS_ENCODER(RGWObjHoles)
