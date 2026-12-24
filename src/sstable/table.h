// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Read side of an SSTable (design doc, section 3.2, step 3):
//   1. probe the Bloom filter (skip the file on a negative answer);
//   2. binary search the in-memory index block for the data block;
//   3. fetch the block from the LRU block cache or from disk;
//   4. search inside the data block.
//
// A Table is immutable and safe for concurrent use. Tables are always owned
// by a shared_ptr; iterators share that ownership, so a table (and its file)
// outlives any iterator reading it (design doc, section 5.2).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "cache/lru_cache.h"
#include "lsm/env.h"
#include "lsm/iterator.h"
#include "lsm/status.h"
#include "sstable/table_block_cache.h"
#include "sstable/table_options.h"

namespace lsm {

class Block;

struct TableReadStats {
  uint64_t block_reads = 0;       // data blocks read from the file
  uint64_t cache_hits = 0;        // data blocks served by the block cache
  uint64_t filter_negatives = 0;  // point lookups rejected by the filter
};

// What a Table keeps in memory of its file: the index block and the filter.
// Whoever has checked a new table can hand them to the Table that reads its
// published copy (Table::FromIndex). Shares the memory; holds no file.
struct TableIndex {
  uint32_t format_version = 0;  // of the table (sstable/format.h)
  std::shared_ptr<const Block> index_block;
  std::shared_ptr<const std::string> filter;  // empty: no filter
};

class Table : public std::enable_shared_from_this<Table> {
 public:
  // Opens the table stored in file (file_size bytes long). block_cache may
  // be nullptr. Returns Corruption for anything that is not a valid table,
  // NotSupported for another format version or blocks of a codec that this
  // build lacks, and InvalidArgument if the
  // table was written with another comparator or filter mode than options.
  //
  // tail_read > 0 is for a file where every read is costly, and whose size
  // nobody has checked: the first read gets the last tail_read bytes at
  // once, and one byte more, so it also finds a file that is longer or
  // shorter than file_size (Corruption). If the filter and the index begin
  // before them, one more read gets the rest.
  static Status Open(const TableOptions& options,
                     std::unique_ptr<RandomAccessFile> file, uint64_t file_size,
                     LRUCache* block_cache, std::shared_ptr<Table>* table,
                     size_t tail_read = 0);

  // The table stored in file, whose index and filter are known: reads
  // nothing. index must come from a table with the same bytes, opened with
  // options that differ in no more than the comparator object.
  static std::shared_ptr<Table> FromIndex(
      const TableOptions& options, std::unique_ptr<RandomAccessFile> file,
      uint64_t file_size, LRUCache* block_cache, TableIndex index);

  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;
  ~Table();

  // Iterator over all entries, in key order. prefetch_window > 0: for a read
  // of the whole table, it reads windows of this many bytes, and each while
  // the one before it is used (sstable/prefetching_file.h), in place of the
  // readahead of the options.
  std::unique_ptr<Iterator> NewIterator(size_t prefetch_window = 0) const;

  // Finds the first entry with key >= `key` in the data block that may
  // contain `key` and passes it to handler. The handler is not called if
  // the filter excludes the key or no such entry exists.
  Status InternalGet(
      std::string_view key,
      const std::function<void(std::string_view, std::string_view)>& handler)
      const;

  // Exact-match lookup of a key. *found tells whether it is present; the
  // status is non-OK only for an error (I/O, corruption).
  Status Get(std::string_view key, std::string* value, bool* found) const;

  // False if the Bloom filter proves that no entry has this key.
  bool KeyMayMatch(std::string_view key) const;
  bool has_filter() const { return !index_.filter->empty(); }
  const TableIndex& index() const { return index_; }

  uint64_t file_size() const { return file_size_; }
  const TableOptions& options() const { return options_; }
  TableReadStats GetStats() const;

 private:
  Table(const TableOptions& options, std::unique_ptr<RandomAccessFile> file,
        uint64_t file_size, LRUCache* cache, TableIndex index);

  friend class TableIterator;

  // Reads (through the cache) the data block whose encoded handle is given,
  // from file: file_, or an iterator's BufferedFile over it.
  Status ReadDataBlock(const RandomAccessFile* file,
                       std::string_view encoded_handle,
                       std::shared_ptr<const Block>* block) const;
  std::unique_ptr<Iterator> NewDataBlockIterator(
      const RandomAccessFile* file, std::string_view encoded_handle) const;
  std::string_view FilterKey(std::string_view key) const;

  const TableOptions options_;
  const std::unique_ptr<RandomAccessFile> file_;
  const uint64_t file_size_;
  const TableBlockCache cache_;
  const TableIndex index_;

  mutable std::atomic<uint64_t> block_reads_{0};
  mutable std::atomic<uint64_t> cache_hits_{0};
  mutable std::atomic<uint64_t> filter_negatives_{0};
};

}  // namespace lsm
