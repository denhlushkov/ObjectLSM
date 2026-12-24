// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Bump-pointer allocator owning the memory of a MemTable. Memory is freed all
// at once when the arena is destroyed; BytesUsed() drives the flush policy.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

namespace lsm {

class Arena {
 public:
  static constexpr size_t kBlockSize = 4096;

  Arena() = default;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  // Returns a pointer to a newly allocated block of `bytes` bytes (> 0).
  char* Allocate(size_t bytes);
  // Same, aligned to alignof(std::max_align_t).
  char* AllocateAligned(size_t bytes);

  // Total memory allocated by the arena, including bookkeeping overhead.
  // Safe to call concurrently with allocations.
  size_t MemoryUsage() const {
    return memory_usage_.load(std::memory_order_relaxed);
  }

  // The same without the free rest of the current block, so an arena that
  // holds little does not look kBlockSize large. Only for the thread that
  // allocates.
  size_t BytesUsed() const { return MemoryUsage() - alloc_bytes_remaining_; }

 private:
  char* AllocateFallback(size_t bytes);
  char* AllocateNewBlock(size_t block_bytes);

  char* alloc_ptr_ = nullptr;
  size_t alloc_bytes_remaining_ = 0;
  std::vector<std::unique_ptr<char[]>> blocks_;
  std::atomic<size_t> memory_usage_{0};
};

}  // namespace lsm
