// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// RapidCheck generators shared by the property tests (design doc, level L2).
//
// RapidCheck grows a size parameter from 0 to 100 during a run, and
// gen::inRange draws from only the first (size / 100) part of its range.
// Parameters that must take values from their whole range from the first
// case on are drawn with Full(), which resizes the generator to the full
// size (it still shrinks towards the minimum).
#pragma once

#include <rapidcheck.h>

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "lsm/compression.h"
#include "test_util.h"

namespace lsm::test {

template <typename T>
rc::Gen<T> Full(rc::Gen<T> g) {
  return rc::gen::resize(100, std::move(g));
}

// Every string over {a, b} up to length 4: keys are often prefixes and
// suffixes of each other, and a history of operations often meets a key again.
inline const std::vector<std::string>& AlphabetKeys() {
  static const std::vector<std::string> keys = SmallAlphabetKeys(4);
  return keys;
}
inline rc::Gen<std::string> AlphabetKey() {
  return rc::gen::elementOf(AlphabetKeys());
}

// Arbitrary bytes of one of the lengths around the one-byte varint boundary,
// or long.
inline rc::Gen<std::string> BoundaryLengthString() {
  return rc::gen::mapcat(
      rc::gen::elementOf(LengthsAroundVarintBoundary()), [](size_t n) {
        return rc::gen::container<std::string>(n, rc::gen::arbitrary<char>());
      });
}

// One value in eight has a length around the varint boundary.
inline rc::Gen<std::string> Value() {
  return rc::gen::weightedOneOf<std::string>(
      {{7, rc::gen::arbitrary<std::string>()}, {1, BoundaryLengthString()}});
}

// Keys of every shape: small alphabet, arbitrary bytes, long shared prefixes,
// and lengths around the varint boundary.
inline rc::Gen<std::string> AnyKey() {
  return rc::gen::weightedOneOf<std::string>(
      {{6, AlphabetKey()},
       {4, rc::gen::arbitrary<std::string>()},
       {2, rc::gen::map(
               rc::gen::inRange(0, 1000),
               [](int i) { return KeysWithLongSharedPrefixes(i + 1).back(); })},
       {1, BoundaryLengthString()}});
}

inline rc::Gen<std::map<std::string, std::string>> AnyMap() {
  return rc::gen::container<std::map<std::string, std::string>>(AnyKey(),
                                                                Value());
}

// Any codec of this build, or none.
inline rc::Gen<Compression> AnyCompression() {
  std::vector<Compression> all;
  for (const Compression c :
       {Compression::kNone, Compression::kLz4, Compression::kZstd}) {
    if (CompressionSupported(c)) {
      all.push_back(c);
    }
  }
  return rc::gen::elementOf(all);
}

// One put or delete. Keys come from the small alphabet.
struct Op {
  bool is_delete = false;
  std::string key;
  std::string value;
};

}  // namespace lsm::test

namespace rc {
template <>
struct Arbitrary<lsm::test::Op> {
  static Gen<lsm::test::Op> arbitrary() {
    using lsm::test::Op;
    return gen::build<Op>(
        // Deletes are 1 in 4 operations.
        gen::set(&Op::is_delete, gen::element(true, false, false, false)),
        gen::set(&Op::key, lsm::test::AlphabetKey()),
        gen::set(&Op::value, lsm::test::Value()));
  }
};
}  // namespace rc
