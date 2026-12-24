// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Bloom filter (design doc, sections 2.1.3 and 4.2.1).
//
//   bits per key  m/n = -ln(p) / ln(2)^2      (p = 1% -> 9.59 -> 10)
//   hash count    k   = (m/n) * ln(2)         (10 bits/key -> 7)
//   probes        g_i(x) = h1(x) + i * h2(x)  (mod m), i in [0, k)
//
// h1 and h2 are the two 64-bit halves of the 128-bit MurmurHash3_x64_128
// value of the key with seed kBloomSeed (Kirsch-Mitzenmacher double
// hashing).
//
// Serialized filter: bit array (multiple of 8 bits, at least kMinBits)
// followed by one byte holding k, so a reader needs no configuration to
// evaluate a filter. Bit b is bit (b % 8) of byte (b / 8).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lsm {

class BloomFilterPolicy {
 public:
  static constexpr int kMaxProbes = 30;
  static constexpr size_t kMinBits = 64;
  static constexpr uint32_t kBloomSeed = 0xbc9f1d34;

  // A policy for 1 <= bits_per_key <= kMaxBloomBitsPerKey; nullopt otherwise
  // ("no filter" is a state of its own, not a policy with zero bits).
  static std::optional<BloomFilterPolicy> Create(int bits_per_key);

  int bits_per_key() const { return bits_per_key_; }
  int num_probes() const { return num_probes_; }

  // Appends a filter summarizing keys to *dst (dst may be non-empty).
  void CreateFilter(std::span<const std::string_view> keys,
                    std::string* dst) const;

  // False means the key is definitely absent. True means "maybe present".
  // Never returns false for a key that was passed to CreateFilter.
  static bool KeyMayMatch(std::string_view key, std::string_view filter);

  // Bit index of probe i: (h1 + i * h2) mod bits.
  static uint64_t ProbeBit(uint64_t h1, uint64_t h2, int i, uint64_t bits) {
    return (h1 + static_cast<uint64_t>(i) * h2) % bits;
  }

  // k = round(bits_per_key * ln 2), clamped to [1, kMaxProbes].
  static int OptimalNumProbes(int bits_per_key);
  // m/n = -ln(p) / ln(2)^2.
  static double OptimalBitsPerKey(double false_positive_rate);
  // Theoretical false positive rate (1 - e^(-k / (m/n)))^k.
  static double ExpectedFalsePositiveRate(double bits_per_key, int num_probes);

 private:
  explicit BloomFilterPolicy(int bits_per_key);

  int bits_per_key_;
  int num_probes_;
};

// Accumulates the keys of one SSTable and produces its filter block.
class FilterBlockBuilder {
 public:
  explicit FilterBlockBuilder(BloomFilterPolicy policy);

  // A key equal to the previously added key is added only once.
  void AddKey(std::string_view key);
  size_t num_keys() const { return starts_.size(); }
  std::string Finish();

 private:
  BloomFilterPolicy policy_;
  std::string keys_;            // flattened key contents
  std::vector<size_t> starts_;  // offset of each key in keys_
};

}  // namespace lsm
