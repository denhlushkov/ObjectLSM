// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "lsm/comparator.h"

#include <algorithm>
#include <cstring>

namespace lsm {

namespace {

class BytewiseComparatorImpl final : public Comparator {
 public:
  int Compare(std::string_view a, std::string_view b) const override {
    const size_t min_len = std::min(a.size(), b.size());
    int r = min_len == 0 ? 0 : std::memcmp(a.data(), b.data(), min_len);
    if (r == 0) {
      if (a.size() < b.size()) {
        r = -1;
      } else if (a.size() > b.size()) {
        r = +1;
      }
    }
    return r;
  }

  bool EqualKeysHaveEqualBytes() const override { return true; }
  const char* Name() const override { return "lsm.BytewiseComparator"; }
};

}  // namespace

const Comparator* BytewiseComparator() {
  static const BytewiseComparatorImpl kInstance;
  return &kInstance;
}

}  // namespace lsm
