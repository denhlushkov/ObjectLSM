// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/table_builder.h"

#include <cassert>

#include "format/dbformat.h"
#include "sstable/compression.h"
#include "util/coding.h"
#include "util/crc32.h"

namespace lsm {

TableBuilder::TableBuilder(const TableOptions& options, WritableFile* file)
    : options_(options),
      format_version_(options.compression == Compression::kNone
                          ? Footer::kPlainVersion
                          : Footer::kCompressedVersion),
      file_(file),
      data_block_(options.block_restart_interval),
      // Index entries are looked up by binary search over every entry.
      index_block_(1) {
  assert(options.block_size > 0);
  const auto policy = BloomFilterPolicy::Create(options_.bloom_bits_per_key);
  if (policy && options_.comparator->EqualKeysHaveEqualBytes()) {
    filter_builder_.emplace(*policy);
  }
}

TableBuilder::~TableBuilder() {
  // Either Finish() or Abandon() must have been called.
  assert(closed_);
}

void TableBuilder::Add(std::string_view key, std::string_view value) {
  assert(!closed_);
  if (!ok()) {
    return;
  }
  if (key.size() > kMaxKeySize + kTagSize || value.size() > kMaxValueSize) {
    status_ = Status::InvalidArgument("sstable entry exceeds the size limit");
    return;
  }
  if (!options_.comparator->IsWellFormed(key)) {
    status_ = Status::InvalidArgument("malformed key for this comparator");
    return;
  }
  if (num_entries_ > 0 && options_.comparator->Compare(key, last_key_) <= 0) {
    status_ = Status::InvalidArgument(
        "sstable keys must be added in strictly increasing order");
    return;
  }
  if (filter_builder_) {
    filter_builder_->AddKey(options_.filter_on_user_key ? ExtractUserKey(key)
                                                        : key);
  }
  last_key_.assign(key.data(), key.size());
  ++num_entries_;
  data_block_.Add(key, value);
  if (data_block_.CurrentSizeEstimate() >= options_.block_size) {
    FlushDataBlock();
  }
}

void TableBuilder::FlushDataBlock() {
  if (!ok() || data_block_.empty()) {
    return;
  }
  BlockHandle handle;
  WriteBlock(&data_block_, options_.compression, &handle);
  if (!ok()) {
    return;
  }
  // The index maps the largest key of each data block to its location.
  std::string encoded_handle;
  handle.EncodeTo(&encoded_handle);
  index_block_.Add(last_key_, encoded_handle);
  ++num_data_blocks_;
  status_ = file_->Flush();
}

void TableBuilder::WriteBlock(BlockBuilder* block, Compression compression,
                              BlockHandle* handle) {
  WriteRawBlock(block->Finish(), compression, handle);
  block->Reset();
}

void TableBuilder::WriteRawBlock(std::string_view contents,
                                 Compression compression, BlockHandle* handle) {
  std::string_view stored = contents;
  if (compression != Compression::kNone) {
    if (CompressBlock(compression, contents, &compressed_)) {
      stored = compressed_;
      codec_flags_ |= compression == Compression::kLz4
                          ? Footer::kFlagLz4Blocks
                          : Footer::kFlagZstdBlocks;
    } else {
      compression = Compression::kNone;
    }
  }
  handle->set_offset(offset_);
  handle->set_size(stored.size());
  status_ = file_->Append(stored);
  if (!ok()) {
    return;
  }
  std::string trailer;
  if (format_version_ == Footer::kCompressedVersion) {
    trailer.push_back(static_cast<char>(compression));
  }
  PutFixed32(&trailer, crc32::Extend(crc32::Value(stored), trailer.data(),
                                     trailer.size()));
  assert(trailer.size() == BlockTrailerSize(format_version_));
  status_ = file_->Append(trailer);
  if (ok()) {
    offset_ += stored.size() + trailer.size();
  }
}

Status TableBuilder::Finish() {
  assert(!closed_);
  FlushDataBlock();
  closed_ = true;

  BlockHandle filter_handle(0, 0);
  if (ok() && filter_builder_) {
    const std::string filter = filter_builder_->Finish();
    WriteRawBlock(filter, Compression::kNone, &filter_handle);
  }

  BlockHandle index_handle;
  if (ok()) {
    WriteBlock(&index_block_, Compression::kNone, &index_handle);
  }

  if (ok()) {
    Footer footer;
    footer.set_filter_handle(filter_handle);
    footer.set_index_handle(index_handle);
    footer.set_format_version(format_version_);
    footer.set_flags(
        codec_flags_ |
        (options_.filter_on_user_key ? Footer::kFlagFilterOnUserKey : 0));
    footer.set_comparator_id(Footer::ComparatorId(options_.comparator->Name()));
    std::string encoded;
    footer.EncodeTo(&encoded);
    status_ = file_->Append(encoded);
    if (ok()) {
      offset_ += encoded.size();
      status_ = file_->Flush();
    }
  }
  return status_;
}

void TableBuilder::Abandon() {
  assert(!closed_);
  closed_ = true;
}

}  // namespace lsm
