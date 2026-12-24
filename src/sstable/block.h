// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Read side of a block produced by BlockBuilder. All parsing is bounds
// checked: malformed contents yield Status::Corruption, never out-of-bounds
// reads (design doc, test F-01).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/comparator.h"
#include "lsm/iterator.h"

namespace lsm {

class Block {
 public:
  // Validates the restart array and returns a block, or Corruption. A Block
  // is therefore always valid. Checks: at least one restart point, the
  // array fits, restart[0] == 0 and the offsets are strictly increasing and
  // inside the entry region.
  static Status Create(std::string contents,
                       std::shared_ptr<const Block>* block);

  Block(const Block&) = delete;
  Block& operator=(const Block&) = delete;

  size_t size() const { return data_.size(); }
  std::string_view contents() const { return data_; }
  uint32_t num_restarts() const { return num_restarts_; }

 private:
  friend class BlockIterator;

  Block(std::string contents, uint32_t restart_offset, uint32_t num_restarts)
      : data_(std::move(contents)),
        restart_offset_(restart_offset),
        num_restarts_(num_restarts) {}

  std::string data_;
  uint32_t restart_offset_;  // offset of the restart array in data_
  uint32_t num_restarts_;
};

// The iterator shares ownership of the block, so it stays valid even if the
// block is evicted from the cache meanwhile. Every decoded key is checked
// with comparator->IsWellFormed before it is compared; a malformed key is
// reported as Corruption.
std::unique_ptr<Iterator> NewBlockIterator(std::shared_ptr<const Block> block,
                                           const Comparator* comparator);

}  // namespace lsm
