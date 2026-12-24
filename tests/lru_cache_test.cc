// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for the LRU block cache (design doc, U-03) and a table's view of it.
#include "cache/lru_cache.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "sstable/block.h"
#include "sstable/block_builder.h"
#include "sstable/table_block_cache.h"
#include "test_util.h"

namespace lsm {
namespace {

std::shared_ptr<int> Value(int v) { return std::make_shared<int>(v); }

int Get(LRUCache& cache, const std::string& key) {
  auto v = cache.LookupAs<int>(key);
  return v ? *v : -1;
}

TEST(LRUCacheTest, InsertThenLookupFindsValues) {
  LRUCache cache(1000, 0);
  cache.Insert("a", Value(1), 1);
  cache.Insert("b", Value(2), 1);
  EXPECT_EQ(Get(cache, "a"), 1);
  EXPECT_EQ(Get(cache, "b"), 2);
  EXPECT_EQ(cache.EntryCount(), 2u);
  EXPECT_EQ(cache.TotalCharge(), 2u);
}

TEST(LRUCacheTest, DestroyedCacheReleasesItsValues) {
  auto value = std::make_shared<int>(7);
  const std::weak_ptr<int> weak = value;
  {
    LRUCache cache(1000, 2);
    cache.Insert("k", std::move(value), 1);
  }
  EXPECT_TRUE(weak.expired());
}

TEST(LRUCacheTest, StatsCountHitsMissesAndInserts) {
  LRUCache cache(1000, 0);
  EXPECT_EQ(Get(cache, "a"), -1);
  cache.Insert("a", Value(1), 1);
  cache.Insert("b", Value(2), 1);
  EXPECT_EQ(Get(cache, "a"), 1);
  EXPECT_EQ(Get(cache, "b"), 2);
  const CacheStats stats = cache.GetStats();
  EXPECT_EQ(stats.hits, 2u);
  EXPECT_EQ(stats.misses, 1u);
  EXPECT_EQ(stats.inserts, 2u);
  EXPECT_EQ(stats.evictions, 0u);
}

TEST(LRUCacheTest, LookupWithOtherTypeMisses) {
  LRUCache cache(1000, 0);
  cache.Insert("a", Value(1), 1);
  EXPECT_EQ(cache.LookupAs<std::string>("a"), nullptr);
  EXPECT_EQ(Get(cache, "a"), 1);
}

TEST(LRUCacheTest, InsertReplacesExistingEntry) {
  LRUCache cache(1000, 0);
  cache.Insert("k", Value(1), 10);
  cache.Insert("k", Value(2), 30);
  EXPECT_EQ(Get(cache, "k"), 2);
  EXPECT_EQ(cache.EntryCount(), 1u);
  EXPECT_EQ(cache.TotalCharge(), 30u);  // old charge released
}

// U-03: least recently used entries are evicted when over capacity.
TEST(LRUCacheTest, EvictsLeastRecentlyUsed) {
  LRUCache cache(3, 0);
  cache.Insert("a", Value(1), 1);
  cache.Insert("b", Value(2), 1);
  cache.Insert("c", Value(3), 1);
  cache.Insert("d", Value(4), 1);  // evicts "a"
  EXPECT_EQ(Get(cache, "a"), -1);
  EXPECT_EQ(Get(cache, "b"), 2);
  EXPECT_EQ(Get(cache, "c"), 3);
  EXPECT_EQ(Get(cache, "d"), 4);
  EXPECT_EQ(cache.GetStats().evictions, 1u);
}

// U-03: repeated access refreshes an entry's position.
TEST(LRUCacheTest, LookupRefreshesRecency) {
  LRUCache cache(3, 0);
  cache.Insert("a", Value(1), 1);
  cache.Insert("b", Value(2), 1);
  cache.Insert("c", Value(3), 1);
  EXPECT_EQ(Get(cache, "a"), 1);   // "a" becomes most recent
  cache.Insert("d", Value(4), 1);  // evicts "b", the least recent
  EXPECT_EQ(Get(cache, "a"), 1);
  EXPECT_EQ(Get(cache, "b"), -1);
  EXPECT_EQ(Get(cache, "c"), 3);
  EXPECT_EQ(Get(cache, "d"), 4);
}

TEST(LRUCacheTest, EvictionIsByCharge) {
  LRUCache cache(100, 0);
  cache.Insert("small1", Value(1), 10);
  cache.Insert("small2", Value(2), 10);
  cache.Insert("big", Value(3), 85);  // 105 > 100: evicts small1 only
  EXPECT_EQ(Get(cache, "small1"), -1);
  EXPECT_EQ(Get(cache, "small2"), 2);
  EXPECT_EQ(Get(cache, "big"), 3);
  EXPECT_EQ(cache.TotalCharge(), 95u);
}

// Decision (design doc 9.2): an entry larger than its shard is not cached,
// and the entries already cached stay.
TEST(LRUCacheTest, OversizedEntryIsRejectedAndOthersStay) {
  LRUCache cache(100, 0);
  cache.Insert("a", Value(1), 40);
  cache.Insert("b", Value(2), 40);
  cache.Insert("huge", Value(3), 101);
  EXPECT_EQ(Get(cache, "huge"), -1);
  EXPECT_EQ(Get(cache, "a"), 1);
  EXPECT_EQ(Get(cache, "b"), 2);
  EXPECT_EQ(cache.TotalCharge(), 80u);
}

TEST(LRUCacheTest, OversizedReplacementRemovesOldMapping) {
  LRUCache cache(100, 0);
  cache.Insert("k", Value(1), 10);
  cache.Insert("k", Value(2), 500);
  EXPECT_EQ(Get(cache, "k"), -1);
  EXPECT_EQ(cache.TotalCharge(), 0u);
}

TEST(LRUCacheTest, EraseRemovesOneEntry) {
  LRUCache cache(100, 0);
  cache.Insert("a", Value(1), 5);
  cache.Insert("b", Value(2), 5);
  EXPECT_TRUE(cache.Erase("a"));
  EXPECT_FALSE(cache.Erase("a"));
  EXPECT_EQ(Get(cache, "a"), -1);
  EXPECT_EQ(Get(cache, "b"), 2);
  EXPECT_EQ(cache.TotalCharge(), 5u);
}

TEST(LRUCacheTest, ClearRemovesEverything) {
  LRUCache cache(100, 2);
  cache.Insert("a", Value(1), 5);
  cache.Insert("b", Value(2), 5);
  cache.Clear();
  EXPECT_EQ(cache.EntryCount(), 0u);
  EXPECT_EQ(cache.TotalCharge(), 0u);
  EXPECT_EQ(Get(cache, "b"), -1);
}

TEST(LRUCacheTest, ZeroCapacityCachesNothing) {
  LRUCache cache(0, 0);
  cache.Insert("a", Value(1), 1);
  EXPECT_EQ(Get(cache, "a"), -1);
  EXPECT_EQ(cache.EntryCount(), 0u);
}

TEST(LRUCacheTest, EvictedValueStaysAliveWhileReferenced) {
  LRUCache cache(1, 0);
  auto value = std::make_shared<std::string>("block contents");
  std::weak_ptr<std::string> weak = value;
  cache.Insert("a", value, 1);
  auto held = cache.LookupAs<std::string>("a");
  value.reset();
  cache.Insert("b", Value(2), 1);  // evicts "a"
  EXPECT_EQ(cache.LookupAs<std::string>("a"), nullptr);
  ASSERT_FALSE(weak.expired());  // still referenced by `held`
  EXPECT_EQ(*held, "block contents");
  held.reset();
  EXPECT_TRUE(weak.expired());  // freed with the last reference
}

TEST(LRUCacheTest, NewIdIsUnique) {
  LRUCache cache(10);
  EXPECT_NE(cache.NewId(), cache.NewId());
}

// --------------------------------------------------------------- sharding

// The shares of the shards add up to the capacity, never to more.
TEST(LRUCacheTest, ShardedCacheStaysWithinTotalCapacity) {
  LRUCache cache(100, 4);
  for (int k = 0; k < 1000; ++k) {
    cache.Insert("key" + std::to_string(k), Value(k), 7);
  }
  EXPECT_LE(cache.TotalCharge(), cache.Capacity());
}

TEST(LRUCacheTest, ShardCapacitiesAddUpToCapacity) {
  for (size_t capacity : {0u, 1u, 7u, 15u, 16u, 17u, 100u, 1001u}) {
    for (int bits = 0; bits <= 4; ++bits) {
      LRUCache cache(capacity, bits);
      ASSERT_EQ(cache.NumShards(), size_t{1} << bits);
      size_t sum = 0;
      size_t smallest = capacity;
      size_t largest = 0;
      for (size_t i = 0; i < cache.NumShards(); ++i) {
        sum += cache.ShardCapacity(i);
        smallest = std::min(smallest, cache.ShardCapacity(i));
        largest = std::max(largest, cache.ShardCapacity(i));
      }
      EXPECT_EQ(sum, capacity) << capacity << "/" << bits;
      EXPECT_LE(largest - smallest, 1u) << capacity << "/" << bits;
    }
  }
}

// Global invariant: usage never exceeds capacity, after every insert, for
// every combination of a small capacity and a shard count.
TEST(LRUCacheTest, UsageNeverExceedsCapacityAfterAnyInsert) {
  for (size_t capacity = 1; capacity <= 60; ++capacity) {
    for (int bits = 0; bits <= 4; ++bits) {
      LRUCache cache(capacity, bits);
      for (int k = 0; k < 200; ++k) {
        cache.Insert("k" + std::to_string(k), Value(k), 1 + k % 3);
        ASSERT_LE(cache.TotalCharge(), capacity) << capacity << "/" << bits;
      }
    }
  }
}

// Keys spread over every shard, so the cache can fill up.
TEST(LRUCacheTest, EveryShardIsUsed) {
  LRUCache cache(4000, 2);
  for (int k = 0; k < 20000; ++k) {
    cache.Insert("key" + std::to_string(k), Value(k), 1);
  }
  for (size_t i = 0; i < cache.NumShards(); ++i) {
    EXPECT_EQ(cache.GetShardStats(i).usage, cache.ShardCapacity(i))
        << "shard " << i;
  }
  EXPECT_EQ(cache.TotalCharge(), 4000u);
}

TEST(LRUCacheTest, ShardedCacheUnderConcurrentAccess) {
  constexpr int kThreads = 8;
  LRUCache cache(4096, 4);
  std::vector<std::thread> threads;
  std::atomic<int> wrong_values{0};
  std::latch start(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      Random rnd(static_cast<uint64_t>(t) + 1);
      start.arrive_and_wait();
      for (int i = 0; i < 20000; ++i) {
        const int k = static_cast<int>(rnd.Uniform(1000));
        const std::string key = "key" + std::to_string(k);
        if (rnd.OneIn(3)) {
          cache.Insert(key, Value(k), 8);
        } else if (auto v = cache.LookupAs<int>(key)) {
          if (*v != k) {
            ++wrong_values;
          }
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(wrong_values.load(), 0);
  EXPECT_LE(cache.TotalCharge(), 4096u);
  const CacheStats stats = cache.GetStats();
  EXPECT_GT(stats.hits, 0u);
  EXPECT_GT(stats.evictions, 0u);
}

// ----------------------------------------------------------- TableBlockCache

std::shared_ptr<const Block> OneEntryBlock(const std::string& value) {
  BlockBuilder builder(16);
  builder.Add("key", value);
  std::shared_ptr<const Block> block;
  EXPECT_OK(Block::Create(std::string(builder.Finish()), &block));
  return block;
}

TEST(TableBlockCacheTest, TwoViewsOnOneCacheSeeOnlyTheirOwnBlocks) {
  LRUCache cache(1 << 20, 2);
  TableBlockCache a(&cache);
  TableBlockCache b(&cache);
  a.Insert(0, OneEntryBlock("from-a"));
  b.Insert(0, OneEntryBlock("from-b"));
  auto from_a = a.Lookup(0);
  auto from_b = b.Lookup(0);
  ASSERT_NE(from_a, nullptr);
  ASSERT_NE(from_b, nullptr);
  EXPECT_NE(from_a->contents(), from_b->contents());
  EXPECT_NE(from_a->contents().find("from-a"), std::string_view::npos);
  EXPECT_NE(from_b->contents().find("from-b"), std::string_view::npos);
}

TEST(TableBlockCacheTest, OffsetsAreDistinctKeys) {
  LRUCache cache(1 << 20, 0);
  TableBlockCache view(&cache);
  view.Insert(0, OneEntryBlock("zero"));
  view.Insert(4096, OneEntryBlock("other"));
  ASSERT_NE(view.Lookup(0), nullptr);
  EXPECT_NE(view.Lookup(0)->contents().find("zero"), std::string_view::npos);
  EXPECT_EQ(view.Lookup(1), nullptr);
}

TEST(TableBlockCacheTest, BlocksAreChargedTheirSize) {
  LRUCache cache(1 << 20, 0);
  TableBlockCache view(&cache);
  auto block = OneEntryBlock(std::string(100, 'v'));
  const size_t size = block->size();
  view.Insert(0, std::move(block));
  EXPECT_EQ(cache.TotalCharge(), size);
}

TEST(TableBlockCacheTest, ViewWithoutCacheCachesNothing) {
  TableBlockCache view(nullptr);
  EXPECT_FALSE(view.enabled());
  view.Insert(0, OneEntryBlock("x"));
  EXPECT_EQ(view.Lookup(0), nullptr);
}

}  // namespace
}  // namespace lsm
