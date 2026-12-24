// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Shared test helpers: status assertions, random data, and key generators
// named after the shape of data they produce (so a test shows what it
// covers). The fault-injecting file systems are in fault_env.h.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/comparator.h"
#include "lsm/env.h"
#include "lsm/iterator.h"
#include "lsm/status.h"
#include "util/random.h"

namespace lsm::test {

inline ::testing::AssertionResult StatusIsOk(const char* expr_text,
                                             const Status& s) {
  if (s.ok()) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << expr_text << " returned " << s.to_string();
}

// Status assertions; more context can be streamed: ASSERT_OK(s) << "k=" << k.
#define ASSERT_OK(expr) ASSERT_PRED_FORMAT1(::lsm::test::StatusIsOk, expr)
#define EXPECT_OK(expr) EXPECT_PRED_FORMAT1(::lsm::test::StatusIsOk, expr)

// The same for an expected error: EXPECT_CORRUPTION(db->Put(k, v)). A failure
// prints the status that came instead.
inline ::testing::AssertionResult StatusHasCode(const char* expr_text,
                                                const char* /*code_text*/,
                                                const Status& s,
                                                StatusCode code) {
  if (s.code() == code) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << expr_text << " returned " << s.to_string() << ", expected "
         << StatusCodeName(code);
}
#define LSM_EXPECT_CODE(expr, code) \
  EXPECT_PRED_FORMAT2(::lsm::test::StatusHasCode, expr, ::lsm::StatusCode::code)
#define LSM_ASSERT_CODE(expr, code) \
  ASSERT_PRED_FORMAT2(::lsm::test::StatusHasCode, expr, ::lsm::StatusCode::code)
#define EXPECT_NOT_FOUND(expr) LSM_EXPECT_CODE(expr, kNotFound)
#define EXPECT_CORRUPTION(expr) LSM_EXPECT_CODE(expr, kCorruption)
#define EXPECT_IO_ERROR(expr) LSM_EXPECT_CODE(expr, kIOError)
#define EXPECT_INVALID_ARGUMENT(expr) LSM_EXPECT_CODE(expr, kInvalidArgument)
#define EXPECT_NOT_SUPPORTED(expr) LSM_EXPECT_CODE(expr, kNotSupported)
#define EXPECT_ALREADY_EXISTS(expr) LSM_EXPECT_CODE(expr, kAlreadyExists)
#define EXPECT_FENCED(expr) LSM_EXPECT_CODE(expr, kFenced)
#define ASSERT_CORRUPTION(expr) LSM_ASSERT_CODE(expr, kCorruption)
#define ASSERT_IO_ERROR(expr) LSM_ASSERT_CODE(expr, kIOError)

inline std::string RandomString(Random* rnd, size_t len) {
  std::string s(len, '\0');
  for (auto& c : s) {
    c = static_cast<char>(' ' + rnd->Uniform(95));
  }
  return s;
}

inline std::string RandomBytes(Random* rnd, size_t len) {
  std::string s(len, '\0');
  for (auto& c : s) {
    c = static_cast<char>(rnd->Uniform(256));
  }
  return s;
}

// Zero-padded decimal key, so lexicographic order == numeric order.
inline std::string NumberKey(uint64_t n, int width = 8) {
  std::string s = std::to_string(n);
  if (static_cast<int>(s.size()) < width) {
    s.insert(0, static_cast<size_t>(width) - s.size(), '0');
  }
  return "key" + s;
}

// Sorted, distinct keys that share a long common prefix with their
// neighbours (exercises prefix compression with prefixes of many bytes).
inline std::vector<std::string> KeysWithLongSharedPrefixes(int n) {
  std::vector<std::string> keys;
  for (int i = 0; i < n; ++i) {
    keys.push_back("common/prefix/for/all/keys/" + NumberKey(i, 6));
  }
  return keys;
}

// Every string over {a, b} of length 0..max_len, sorted: many keys are
// prefixes and suffixes of each other (e.g. "ab" then "b").
inline std::vector<std::string> SmallAlphabetKeys(int max_len) {
  std::vector<std::string> keys = {""};
  std::vector<std::string> layer = {""};
  for (int len = 1; len <= max_len; ++len) {
    std::vector<std::string> next;
    for (const auto& k : layer) {
      next.push_back(k + "a");
      next.push_back(k + "b");
    }
    keys.insert(keys.end(), next.begin(), next.end());
    layer = std::move(next);
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

// A key of every shape that some part of the code treats specially: no key is
// missing from the list because it is unusual. Sorted bytewise.
//  * numbered keys, and all short strings over {a, b}, the empty one included;
//  * long shared prefixes (prefix compression);
//  * the bytes 0x00 and 0xFF at either end;
//  * lengths of 127..130 and 300 bytes (two-byte length varints).
inline std::vector<std::string> KeysOfEveryShape(int numbered) {
  std::vector<std::string> keys = SmallAlphabetKeys(4);
  for (int i = 0; i < numbered; ++i) {
    keys.push_back(NumberKey(static_cast<uint64_t>(i)));
  }
  const auto prefixed = KeysWithLongSharedPrefixes(60);
  keys.insert(keys.end(), prefixed.begin(), prefixed.end());
  for (const std::string& k :
       {std::string(1, '\0'), std::string("\0\0", 2), std::string("a\0", 2),
        std::string("a\0b", 3), std::string("\xff"), std::string("\xff\xff"),
        std::string("a\xff")}) {
    keys.push_back(k);
  }
  for (const size_t length : {127, 128, 129, 130, 300}) {
    keys.push_back(std::string(length, 'k'));
    keys.push_back(std::string(length - 1, 'k') + "l");
  }
  std::sort(keys.begin(), keys.end());
  keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
  return keys;
}

// The reverse of the bytewise order.
class ReverseComparator final : public Comparator {
 public:
  int Compare(std::string_view a, std::string_view b) const override {
    return BytewiseComparator()->Compare(b, a);
  }
  const char* Name() const override { return "test.ReverseComparator"; }
  bool EqualKeysHaveEqualBytes() const override { return true; }
};

// Ignores the case of ASCII letters: different bytes can be equal keys.
class CaseFoldComparator final : public Comparator {
 public:
  int Compare(std::string_view a, std::string_view b) const override {
    return BytewiseComparator()->Compare(Fold(a), Fold(b));
  }
  const char* Name() const override { return "test.CaseFoldComparator"; }

 private:
  static std::string Fold(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
      c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return out;
  }
};

// Lengths around the one-byte varint boundary, and one long entry: the
// decoders have a fast path for lengths below 128.
inline std::vector<size_t> LengthsAroundVarintBoundary() {
  return {0, 1, 127, 128, 200, 255, 16384};
}

// An iterator over a fixed list of (key, value) pairs in the given order,
// ending with final_status once it runs past the last entry. Feeds inputs
// the production iterators never produce (malformed keys, late errors).
class VectorIterator final : public Iterator {
 public:
  using Entries = std::vector<std::pair<std::string, std::string>>;
  explicit VectorIterator(Entries entries, Status final_status = Status::OK(),
                          const Comparator* cmp = BytewiseComparator())
      : entries_(std::move(entries)),
        final_status_(std::move(final_status)),
        cmp_(cmp) {}

  bool Valid() const override { return pos_ < entries_.size(); }
  void SeekToFirst() override { pos_ = 0; }
  void Seek(std::string_view target) override {
    pos_ = 0;
    while (pos_ < entries_.size() &&
           cmp_->Compare(entries_[pos_].first, target) < 0) {
      ++pos_;
    }
  }
  void Next() override { ++pos_; }
  std::string_view key() const override { return entries_[pos_].first; }
  std::string_view value() const override { return entries_[pos_].second; }
  Status status() const override {
    return pos_ >= entries_.size() ? final_status_ : Status::OK();
  }

 private:
  Entries entries_;
  Status final_status_;
  const Comparator* cmp_;
  size_t pos_ = 0;
};

// Names in dir, sorted (empty if the directory cannot be listed).
inline std::vector<std::string> ListDir(Env* env, const std::string& dir) {
  std::vector<std::string> names;
  if (!env->GetChildren(dir, &names).ok()) {
    names.clear();
  }
  std::sort(names.begin(), names.end());
  return names;
}

}  // namespace lsm::test
