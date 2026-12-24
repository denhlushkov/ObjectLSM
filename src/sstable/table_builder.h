// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Writes an immutable SSTable file from keys added in increasing order.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "filter/bloom_filter.h"
#include "lsm/env.h"
#include "lsm/status.h"
#include "sstable/block_builder.h"
#include "sstable/format.h"
#include "sstable/table_options.h"

namespace lsm {

class TableBuilder {
 public:
  // file must outlive the builder. The builder appends and flushes; it does
  // not Sync or Close the file (the caller does, see WriteFileAtomically).
  // REQUIRES: options.block_size > 0, options.block_restart_interval >= 1.
  TableBuilder(const TableOptions& options, WritableFile* file);
  TableBuilder(const TableBuilder&) = delete;
  TableBuilder& operator=(const TableBuilder&) = delete;
  // REQUIRES: Finish() or Abandon() was called.
  ~TableBuilder();

  // Keys must be strictly increasing w.r.t. options.comparator; an equal or
  // smaller key, a key longer than kMaxKeySize + kTagSize bytes or a value
  // longer than kMaxValueSize bytes makes the builder fail with
  // InvalidArgument (status() and Finish() report it).
  void Add(std::string_view key, std::string_view value);

  // Writes the remaining data block, the filter and index blocks and the
  // footer, and flushes the file. No more Add() calls are allowed.
  Status Finish();
  // Stops building; the partially written file should be deleted.
  void Abandon();

  Status status() const { return status_; }
  uint64_t NumEntries() const { return num_entries_; }
  uint64_t NumDataBlocks() const { return num_data_blocks_; }
  // Bytes written so far (the final file size after Finish()).
  uint64_t FileSize() const { return offset_; }

 private:
  bool ok() const { return status_.ok(); }
  void FlushDataBlock();
  void WriteBlock(BlockBuilder* block, Compression compression,
                  BlockHandle* handle);
  // Writes contents, compressed if that is worth it, and the trailer.
  void WriteRawBlock(std::string_view contents, Compression compression,
                     BlockHandle* handle);

  TableOptions options_;
  const uint32_t format_version_;
  uint32_t codec_flags_ = 0;  // of the footer: the codecs of the blocks so far
  std::string compressed_;    // reused by each block
  WritableFile* file_;
  uint64_t offset_ = 0;
  Status status_;
  BlockBuilder data_block_;
  BlockBuilder index_block_;
  std::string last_key_;
  uint64_t num_entries_ = 0;
  uint64_t num_data_blocks_ = 0;
  bool closed_ = false;
  std::optional<FilterBlockBuilder> filter_builder_;
};

}  // namespace lsm
