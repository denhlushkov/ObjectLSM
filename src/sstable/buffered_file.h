// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Fewer, larger reads of a table: what makes a table in an object store
// cheap to read, where every read is a request (docs/OBJECT_STORE.md 3.3).
//
// A BufferedFile reads through another file and keeps one range of it in a
// buffer:
//  * Prefetch reads a range that later reads will want, e.g. the filter and
//    the index block of a table, which lie next to each other;
//  * with readahead, a read that goes on where the reads before it ended
//    (or a little further) fetches more than it was asked for: first
//    kInitialReadahead bytes, then twice as many at each such read, up to
//    max_readahead. A scan of a whole table thus makes a few large reads
//    instead of one per block, and a short scan reads little more than it
//    uses.
// A read inside the buffer is served from it; any other read goes to the
// file.
//
// Unlike a RandomAccessFile in general, a BufferedFile is for one thread at
// a time: an iterator owns one. The file below it is shared.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "lsm/env.h"
#include "lsm/status.h"

namespace lsm {

class BufferedFile final : public RandomAccessFile {
 public:
  // The first readahead, unless max_readahead is smaller.
  static constexpr size_t kInitialReadahead = 16 * 1024;

  // file must outlive this object. max_readahead 0: no readahead, only what
  // Prefetch reads is buffered.
  BufferedFile(const RandomAccessFile* file, size_t max_readahead)
      : file_(file), max_readahead_(max_readahead) {}

  // Reads up to n bytes from offset into the buffer, replacing it.
  Status Prefetch(uint64_t offset, size_t n);

  // Makes the buffer begin at offset, if it begins later: reads the bytes
  // between, and keeps the ones it has. Corruption if the file ends before
  // them. On an error the buffer is empty.
  Status ExtendBack(uint64_t offset);

  // Where the buffered range ends.
  uint64_t buffer_end() const { return buffer_offset_ + buffer_.size(); }

  // *result points into the buffer or into scratch.
  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override;

  // Reads of the file below, Prefetch included.
  uint64_t file_reads() const { return file_reads_; }

 private:
  Status Fill(uint64_t offset, size_t n) const;

  const RandomAccessFile* const file_;
  const size_t max_readahead_;
  mutable std::string buffer_;
  mutable uint64_t buffer_offset_ = 0;
  mutable uint64_t next_offset_ = 0;  // where the last read ended
  mutable size_t readahead_ = 0;      // of the last fill; 0 after a jump
  mutable uint64_t file_reads_ = 0;
};

}  // namespace lsm
