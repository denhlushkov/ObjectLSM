// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Iterator interface (design doc, section 5).
//
// Contract of every implementation (block, table, level, MemTable, merging,
// compaction and engine iterators). tests/iterator_test.cc checks the errors
// with a read that fails once:
//  * An iterator is either positioned at an entry (Valid()) or not.
//  * Errors are sticky: once status() is non-OK it stays non-OK for the
//    lifetime of the iterator, Valid() is false, and further Seek*/Next
//    calls do nothing. A scan can therefore check status() once, at the end.
//  * key() and value() REQUIRE Valid(). The returned views stay valid until
//    the iterator is moved or destroyed.
#pragma once

#include <memory>
#include <string_view>

#include "lsm/status.h"

namespace lsm {

class Iterator {
 public:
  Iterator() = default;
  Iterator(const Iterator&) = delete;
  Iterator& operator=(const Iterator&) = delete;
  virtual ~Iterator() = default;

  virtual bool Valid() const = 0;
  // Position at the first entry of the source.
  virtual void SeekToFirst() = 0;
  // Position at the first entry with key >= target.
  virtual void Seek(std::string_view target) = 0;
  // Advance to the next entry. REQUIRES: Valid().
  virtual void Next() = 0;
  // REQUIRES: Valid().
  virtual std::string_view key() const = 0;
  // REQUIRES: Valid().
  virtual std::string_view value() const = 0;
  // The first error met by this iterator, or OK (see the contract above).
  virtual Status status() const = 0;
};

// An iterator over nothing that reports the given status.
std::unique_ptr<Iterator> NewErrorIterator(const Status& status);

}  // namespace lsm
