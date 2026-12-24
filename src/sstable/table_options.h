// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Options for building and reading a single SSTable.
//
// There is no default constructor: the comparator and the filter mode decide
// how the bytes of a table are read, so every caller states them. The table
// records both (footer flags and comparator id) and Table::Open rejects a
// mismatch.
#pragma once

#include <cstddef>

#include "lsm/comparator.h"
#include "lsm/compression.h"
#include "lsm/options.h"

namespace lsm {

// Readahead of the engine's tables in an object store.
inline constexpr size_t kObjectReadahead = size_t{1} << 20;  // 1 MiB

// Options::block_size and Options::target_file_size, or their defaults for
// where the tables are.
inline size_t BlockSize(const Options& options) {
  return options.block_size.value_or(options.object_store != nullptr
                                         ? kDefaultObjectBlockSize
                                         : kDefaultBlockSize);
}
inline size_t TargetFileSize(const Options& options) {
  return options.target_file_size.value_or(options.object_store != nullptr
                                               ? kDefaultObjectTargetFileSize
                                               : kDefaultTargetFileSize);
}

struct TableOptions {
  TableOptions(const Comparator* key_comparator, bool filter_over_user_keys)
      : comparator(key_comparator), filter_on_user_key(filter_over_user_keys) {}

  // Order of the keys stored in the table.
  const Comparator* comparator;
  // When the table stores internal keys (user key + 8-byte tag) the filter
  // is built over, and probed with, the user key part.
  bool filter_on_user_key;
  size_t block_size = 4 * 1024;     // target size; > 0
  int block_restart_interval = 16;  // >= 1
  // Of the data blocks that a TableBuilder writes. A reader ignores it.
  Compression compression = Compression::kNone;
  // Bits per key; 0 means no filter block. A comparator under which equal keys
  // can have different bytes gets no filter either: TableBuilder builds none
  // and Table ignores one that is in the file.
  int bloom_bits_per_key = 10;
  // Verify the CRC of data blocks (meta blocks are always verified).
  bool verify_checksums = true;
  // Iterators read the data blocks that follow one another in reads of up to
  // this many bytes (sstable/buffered_file.h); 0: one read per block. Worth
  // it where every read has a high fixed cost, as a request to an object
  // store has.
  size_t readahead_size = 0;
  // Test builds: compare every block cache hit with a fresh read of the
  // block from the file and report Corruption on a difference.
  bool paranoid_cache_checks = false;

  // Options of the engine's tables: internal keys, filter over user keys.
  static TableOptions ForEngine(const Options& options,
                                const Comparator* internal_comparator) {
    TableOptions t(internal_comparator, /*filter_over_user_keys=*/true);
    t.block_size = BlockSize(options);
    t.block_restart_interval = options.block_restart_interval;
    t.compression = options.compression;
    t.bloom_bits_per_key = options.bloom_bits_per_key;
    t.verify_checksums = options.verify_checksums;
    // The OS reads ahead in local files; in an object store a read is a
    // request, which costs about as much for 1 MiB as for 4 KiB.
    t.readahead_size = options.object_store != nullptr ? kObjectReadahead : 0;
    return t;
  }
};

}  // namespace lsm
