// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Total order over keys.
#pragma once

#include <string_view>

namespace lsm {

class Comparator {
 public:
  virtual ~Comparator() = default;
  // <0 if a < b, 0 if a == b, >0 if a > b.
  // REQUIRES: IsWellFormed(a) && IsWellFormed(b).
  virtual int Compare(std::string_view a, std::string_view b) const = 0;
  // True if Compare(a, b) == 0 only for the same bytes. A Bloom filter hashes
  // the bytes of a key, so under any other order it could reject a key that is
  // stored with another spelling. The engine therefore builds and uses filters
  // only if this is true. The default is the safe answer: it costs lookups of
  // absent keys a block read, never a wrong result.
  virtual bool EqualKeysHaveEqualBytes() const { return false; }
  // Name of the ordering. SSTables record a fingerprint of it, and a table
  // opened with a comparator of another name is rejected (InvalidArgument).
  virtual const char* Name() const = 0;
  // False for a key this order is not defined on. Readers of on-disk data
  // check every decoded key with it before comparing it, so corrupted input
  // is reported as Corruption instead of breaking the order.
  virtual bool IsWellFormed(std::string_view /*key*/) const { return true; }
};

// Lexicographic order over unsigned bytes (memcmp order). Never deleted.
const Comparator* BytewiseComparator();

}  // namespace lsm
