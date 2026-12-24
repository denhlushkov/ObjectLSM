// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// One table's view of the shared block cache.
//
// The view draws a fresh id from the cache when it is constructed and keeps
// it private; cache keys are built here and nowhere else
// (fixed64 table id | fixed64 block offset). Two tables on one cache can
// therefore never read each other's blocks, and only this class knows how
// the cache's key space is divided.
#pragma once

#include <cstdint>
#include <memory>

#include "cache/lru_cache.h"
#include "sstable/block.h"

namespace lsm {

class TableBlockCache {
 public:
  // cache may be nullptr: then nothing is cached.
  explicit TableBlockCache(LRUCache* cache)
      : cache_(cache), id_(cache != nullptr ? cache->NewId() : 0) {}

  bool enabled() const { return cache_ != nullptr; }

  std::shared_ptr<const Block> Lookup(uint64_t block_offset) const {
    if (cache_ == nullptr) {
      return nullptr;
    }
    char key[kKeySize];
    MakeKey(block_offset, key);
    return cache_->LookupAs<const Block>(std::string_view(key, kKeySize));
  }

  void Insert(uint64_t block_offset, std::shared_ptr<const Block> block) const {
    if (cache_ == nullptr) {
      return;
    }
    char key[kKeySize];
    MakeKey(block_offset, key);
    const size_t charge = block->size();
    cache_->Insert(std::string_view(key, kKeySize), std::move(block), charge);
  }

 private:
  static constexpr size_t kKeySize = 16;
  void MakeKey(uint64_t block_offset, char* key) const;

  LRUCache* const cache_;
  const uint64_t id_;
};

}  // namespace lsm
