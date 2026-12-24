// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// LRU block cache (design doc, section 2.1.3): a hash table for O(1)
// lookup combined with an intrusive doubly linked list ordered by recency.
//
// Capacity is measured in "charge" units; the block cache charges bytes.
// The cache is split into 2^num_shard_bits independently locked shards to
// reduce contention. The shard capacities add up exactly to Capacity() (the
// remainder of the division goes to the first shards), so TotalCharge()
// never exceeds Capacity().
//
// Values are shared_ptr: an entry evicted while a reader still uses it stays
// alive until the reader drops its reference. Each entry remembers the type
// it was inserted with; LookupAs<T> returns nullptr for any other T.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <vector>

#include "lsm/options.h"

namespace lsm {

struct CacheStats {
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t inserts = 0;
  uint64_t evictions = 0;
  size_t usage = 0;  // total charge
  size_t entries = 0;
};

class LRUCache {
 public:
  static constexpr int kMaxShardBits = kMaxCacheShardBits;

  // REQUIRES: 0 <= num_shard_bits <= kMaxShardBits.
  explicit LRUCache(size_t capacity, int num_shard_bits = 4);
  ~LRUCache();
  LRUCache(const LRUCache&) = delete;
  LRUCache& operator=(const LRUCache&) = delete;

  // Inserts or replaces the mapping for key, then evicts least recently
  // used entries of its shard until the shard is within its capacity. An
  // entry larger than its shard's capacity is not cached (an existing
  // mapping for the key is removed) and the other entries stay.
  template <typename T>
  void Insert(std::string_view key, std::shared_ptr<T> value, size_t charge) {
    using U = std::remove_const_t<T>;
    InsertRaw(key, std::const_pointer_cast<U>(std::move(value)), typeid(U),
              charge);
  }

  // Returns the cached value (marking it most recently used), or nullptr if
  // there is none or it was inserted with another type (const ignored).
  template <typename T>
  std::shared_ptr<T> LookupAs(std::string_view key) {
    std::shared_ptr<void> v = LookupRaw(key, typeid(std::remove_const_t<T>));
    return std::static_pointer_cast<T>(std::move(v));  // type checked above
  }

  // Returns true if an entry was removed.
  bool Erase(std::string_view key);
  void Clear();

  size_t Capacity() const { return capacity_; }
  size_t NumShards() const { return shards_.size(); }
  // Capacity of shard i; the capacities add up to Capacity().
  size_t ShardCapacity(size_t i) const;
  size_t TotalCharge() const;
  size_t EntryCount() const;
  CacheStats GetStats() const;
  // Statistics of shard i.
  CacheStats GetShardStats(size_t i) const;

  // A new id for partitioning the key space (one per SSTable; see
  // TableBlockCache).
  uint64_t NewId() { return next_id_.fetch_add(1, std::memory_order_relaxed); }

 private:
  class Shard;
  Shard& ShardFor(std::string_view key);

  void InsertRaw(std::string_view key, std::shared_ptr<void> value,
                 const std::type_info& type, size_t charge);
  std::shared_ptr<void> LookupRaw(std::string_view key,
                                  const std::type_info& type);

  size_t capacity_;
  int shard_bits_;
  std::vector<std::unique_ptr<Shard>> shards_;
  std::atomic<uint64_t> next_id_{1};
};

}  // namespace lsm
