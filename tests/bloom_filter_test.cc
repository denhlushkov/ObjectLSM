// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for the Bloom filter (design doc: 4.2.1, U-02).
#include "filter/bloom_filter.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "lsm/options.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/hash.h"

namespace lsm {
namespace {

std::string IntKey(uint32_t i) {
  std::string s;
  PutFixed32(&s, i);
  return s;
}

BloomFilterPolicy Policy(int bits_per_key) {
  auto policy = BloomFilterPolicy::Create(bits_per_key);
  EXPECT_TRUE(policy.has_value());
  return *policy;
}

std::string BuildFilter(const BloomFilterPolicy& policy,
                        const std::vector<std::string>& keys) {
  std::vector<std::string_view> views(keys.begin(), keys.end());
  std::string filter;
  policy.CreateFilter(views, &filter);
  return filter;
}

// The filter format of design doc 4.2.1, computed independently of the
// filter code: probe i of key x sets bit (h1 + i*h2) mod m, where h1, h2
// are the halves of MurmurHash3_x64_128(x, 0xbc9f1d34); the k byte follows.
std::string ExpectedFilterBytes(const std::vector<std::string>& keys,
                                int bits_per_key, int k) {
  size_t m = std::max<size_t>(keys.size() * bits_per_key, 64);
  m = (m + 7) / 8 * 8;
  std::string bytes(m / 8, '\0');
  for (const auto& key : keys) {
    const Hash128 h = MurmurHash3_x64_128(key, 0xbc9f1d34u);
    for (uint64_t i = 0; i < static_cast<uint64_t>(k); ++i) {
      const uint64_t bit = (h.h1 + i * h.h2) % m;
      bytes[bit / 8] = static_cast<char>(bytes[bit / 8] | (1 << (bit % 8)));
    }
  }
  bytes.push_back(static_cast<char>(k));
  return bytes;
}

TEST(BloomFilterTest, ParametersFollowTheFormulas) {
  // m/n = -ln(0.01) / ln(2)^2 ~ 9.59 -> 10 bits per key.
  EXPECT_NEAR(BloomFilterPolicy::OptimalBitsPerKey(0.01), 9.585, 0.01);
  // k = 10 * ln 2 ~ 6.93 -> 7 probes.
  EXPECT_EQ(BloomFilterPolicy::OptimalNumProbes(10), 7);
  EXPECT_EQ(Policy(10).num_probes(), 7);
  EXPECT_EQ(BloomFilterPolicy::OptimalNumProbes(1), 1);
  EXPECT_EQ(BloomFilterPolicy::OptimalNumProbes(1000),
            BloomFilterPolicy::kMaxProbes);
  EXPECT_LT(BloomFilterPolicy::ExpectedFalsePositiveRate(10, 7), 0.01);
}

TEST(BloomFilterTest, PolicyTakesBitsPerKeyWithinTheBounds) {
  EXPECT_FALSE(BloomFilterPolicy::Create(0).has_value());
  EXPECT_FALSE(BloomFilterPolicy::Create(-4).has_value());
  EXPECT_TRUE(BloomFilterPolicy::Create(1).has_value());
  EXPECT_TRUE(BloomFilterPolicy::Create(kMaxBloomBitsPerKey).has_value());
  EXPECT_FALSE(BloomFilterPolicy::Create(kMaxBloomBitsPerKey + 1).has_value());
}

// The bit pattern is part of the file format.
TEST(BloomFilterTest, FilterBitsKnownAnswer) {
  const std::vector<std::string> keys = {
      "alpha", "beta", "gamma", "delta", "epsilon", "", "zeta-long-key-123"};
  for (int bits_per_key : {4, 10, 13}) {
    const BloomFilterPolicy policy = Policy(bits_per_key);
    EXPECT_EQ(BuildFilter(policy, keys),
              ExpectedFilterBytes(keys, bits_per_key, policy.num_probes()))
        << "bits_per_key " << bits_per_key;
  }
}

TEST(BloomFilterTest, CreateFilterAppendsToNonEmptyBuffer) {
  const BloomFilterPolicy policy = Policy(10);
  const std::vector<std::string> keys = {"a", "b"};
  const std::vector<std::string_view> views(keys.begin(), keys.end());
  std::string buffer = "head";
  policy.CreateFilter(views, &buffer);
  EXPECT_EQ(buffer, "head" + BuildFilter(policy, keys));
}

TEST(BloomFilterTest, EmptyFilterMatchesNothing) {
  const std::string filter = BuildFilter(Policy(10), {});
  EXPECT_EQ(filter.size(), BloomFilterPolicy::kMinBits / 8 + 1);
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("hello", filter));
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("", filter));
}

TEST(BloomFilterTest, FilterWithoutBitsMatchesNothing) {
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("x", ""));
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("x", std::string(1, '\x07')));
}

TEST(BloomFilterTest, SmallFilterAcceptsItsKeysOnly) {
  const std::string filter = BuildFilter(Policy(10), {"hello", "world"});
  EXPECT_TRUE(BloomFilterPolicy::KeyMayMatch("hello", filter));
  EXPECT_TRUE(BloomFilterPolicy::KeyMayMatch("world", filter));
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("x", filter));
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("foo", filter));
}

// U-02: 0% false negatives and an empirical false positive rate <= 1.2% at
// 10 bits/key, for a range of filter sizes.
TEST(BloomFilterTest, NoFalseNegativesAndLowFalsePositiveRate) {
  const BloomFilterPolicy policy = Policy(10);
  for (uint32_t n : {1u, 10u, 100u, 1000u, 10000u, 100000u}) {
    std::vector<std::string> keys;
    keys.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      keys.push_back(IntKey(i));
    }
    const std::string filter = BuildFilter(policy, keys);
    EXPECT_LE(filter.size(), (n * 10 + 7) / 8 + 40) << "n=" << n;

    for (const auto& key : keys) {
      ASSERT_TRUE(BloomFilterPolicy::KeyMayMatch(key, filter))
          << "false negative, n=" << n;
    }

    if (n >= 1000) {
      int false_positives = 0;
      constexpr int kProbes = 100000;
      for (uint32_t i = 0; i < kProbes; ++i) {
        if (BloomFilterPolicy::KeyMayMatch(IntKey(i + 1000000000u), filter)) {
          ++false_positives;
        }
      }
      const double rate = static_cast<double>(false_positives) / kProbes;
      EXPECT_LE(rate, 0.012) << "n=" << n;
    }
  }
}

TEST(BloomFilterTest, FewerBitsPerKeyMeansMoreFalsePositives) {
  std::vector<std::string> keys;
  for (uint32_t i = 0; i < 10000; ++i) {
    keys.push_back("key" + std::to_string(i));
  }
  auto fp_rate = [&](int bits) {
    const std::string filter = BuildFilter(Policy(bits), keys);
    int fp = 0;
    for (uint32_t i = 0; i < 20000; ++i) {
      fp +=
          BloomFilterPolicy::KeyMayMatch("absent" + std::to_string(i), filter);
    }
    return fp / 20000.0;
  };
  const double r4 = fp_rate(4);
  const double r10 = fp_rate(10);
  const double r20 = fp_rate(20);
  EXPECT_GT(r4, r10);
  EXPECT_GT(r10, r20);
  EXPECT_NEAR(r4, BloomFilterPolicy::ExpectedFalsePositiveRate(4, 3), 0.05);
}

TEST(BloomFilterTest, UnknownProbeCountIsTreatedAsMatch) {
  std::string filter = BuildFilter(Policy(10), {"a"});
  filter.back() = static_cast<char>(BloomFilterPolicy::kMaxProbes + 1);
  EXPECT_TRUE(BloomFilterPolicy::KeyMayMatch("anything", filter));
  filter.back() = 0;
  EXPECT_TRUE(BloomFilterPolicy::KeyMayMatch("anything", filter));
}

// The limits of the encoding: one byte of bits, and kMaxProbes probes.
TEST(BloomFilterTest, SmallestBitArrayAndLargestProbeCountAreUsed) {
  EXPECT_TRUE(
      BloomFilterPolicy::KeyMayMatch("key", std::string("\xff\x01", 2)));
  std::string no_bits(8, '\0');
  no_bits.push_back(static_cast<char>(BloomFilterPolicy::kMaxProbes));
  EXPECT_FALSE(BloomFilterPolicy::KeyMayMatch("key", no_bits));
}

TEST(FilterBlockBuilderTest, ConsecutiveDuplicatesAreAddedOnce) {
  FilterBlockBuilder builder(Policy(10));
  builder.AddKey("a");
  builder.AddKey("a");
  builder.AddKey("b");
  builder.AddKey("b");
  builder.AddKey("c");
  EXPECT_EQ(builder.num_keys(), 3u);
}

// "b" is a suffix of the previous key "ab", not a duplicate.
TEST(FilterBlockBuilderTest, KeyThatIsSuffixOfPreviousKeyIsAdded) {
  FilterBlockBuilder builder(Policy(10));
  builder.AddKey("ab");
  builder.AddKey("b");
  EXPECT_EQ(builder.num_keys(), 2u);
  const std::string filter = builder.Finish();
  EXPECT_TRUE(BloomFilterPolicy::KeyMayMatch("ab", filter));
  EXPECT_TRUE(BloomFilterPolicy::KeyMayMatch("b", filter));
}

TEST(FilterBlockBuilderTest, PrefixesAndEmptyKeyAreAdded) {
  FilterBlockBuilder builder(Policy(10));
  const std::vector<std::string> keys = test::SmallAlphabetKeys(3);
  for (const auto& k : keys) {
    builder.AddKey(k);
  }
  EXPECT_EQ(builder.num_keys(), keys.size());
  const std::string filter = builder.Finish();
  EXPECT_EQ(filter, BuildFilter(Policy(10), keys));
}

TEST(FilterBlockBuilderTest, FinishResetsTheBuilder) {
  FilterBlockBuilder builder(Policy(10));
  builder.AddKey("a");
  (void)builder.Finish();
  EXPECT_EQ(builder.num_keys(), 0u);
  EXPECT_EQ(builder.Finish(), BuildFilter(Policy(10), {}));
}

}  // namespace
}  // namespace lsm
