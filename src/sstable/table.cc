// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/table.h"

#include <algorithm>
#include <cassert>

#include "filter/bloom_filter.h"
#include "format/dbformat.h"
#include "sstable/block.h"
#include "sstable/buffered_file.h"
#include "sstable/format.h"
#include "sstable/prefetching_file.h"
#include "util/coding.h"

namespace lsm {

void TableBlockCache::MakeKey(uint64_t block_offset, char* key) const {
  EncodeFixed64(key, id_);
  EncodeFixed64(key + 8, block_offset);
}

Status Table::Open(const TableOptions& options,
                   std::unique_ptr<RandomAccessFile> file, uint64_t file_size,
                   LRUCache* block_cache, std::shared_ptr<Table>* table,
                   size_t tail_read) {
  table->reset();
  if (file_size < Footer::kEncodedLength) {
    return Status::Corruption("file is too short to be an sstable");
  }

  BufferedFile meta(file.get(), /*max_readahead=*/0);
  Status s;
  if (tail_read > 0) {
    const uint64_t tail =
        std::clamp<uint64_t>(tail_read, Footer::kEncodedLength, file_size);
    s = meta.Prefetch(file_size - tail, static_cast<size_t>(tail) + 1);
    if (!s.ok()) {
      return s;
    }
    if (meta.buffer_end() != file_size) {
      return Status::Corruption(
          (meta.buffer_end() > file_size ? "is longer than "
                                         : "is shorter than ") +
          std::to_string(file_size) + " bytes, its size in the manifest");
    }
  }
  char footer_space[Footer::kEncodedLength];
  std::string_view footer_input;
  s = meta.Read(file_size - Footer::kEncodedLength, Footer::kEncodedLength,
                &footer_input, footer_space);
  if (!s.ok()) {
    return s;
  }
  Footer footer;
  s = footer.DecodeFrom(footer_input);
  if (!s.ok()) {
    return s;
  }
  if (footer.comparator_id() !=
      Footer::ComparatorId(options.comparator->Name())) {
    return Status::InvalidArgument(
        std::string("sstable was written with another comparator than ") +
        options.comparator->Name());
  }
  const bool filter_on_user_key =
      (footer.flags() & Footer::kFlagFilterOnUserKey) != 0;
  if (filter_on_user_key != options.filter_on_user_key) {
    return Status::InvalidArgument(
        "sstable was written with another filter mode");
  }

  for (const auto& [flag, codec] :
       {std::pair(Footer::kFlagLz4Blocks, Compression::kLz4),
        std::pair(Footer::kFlagZstdBlocks, Compression::kZstd)}) {
    if ((footer.flags() & flag) != 0 && !CompressionSupported(codec)) {
      return Status::NotSupported(
          std::string("sstable has blocks compressed with ") +
          CompressionName(codec) + ", which is not in this build");
    }
  }

  // Meta blocks are always verified: they are read once per table.
  const uint64_t data_limit = file_size - Footer::kEncodedLength;
  const uint32_t version = footer.format_version();
  const size_t trailer_size = BlockTrailerSize(version);
  // A filter hashes the bytes of a key, so it says nothing about a key that
  // the comparator calls equal and that is spelled differently.
  const BlockHandle& filter_handle = footer.filter_handle();
  const BlockHandle& index_handle = footer.index_handle();
  const bool read_filter =
      filter_handle.size() > 0 && options.comparator->EqualKeysHaveEqualBytes();
  // TableBuilder writes the filter block right before the index block: one
  // read gets both.
  const bool adjacent =
      read_filter && BlockInRange(version, filter_handle, data_limit) &&
      BlockInRange(version, index_handle, data_limit) &&
      filter_handle.offset() + filter_handle.size() + trailer_size ==
          index_handle.offset();
  if (tail_read > 0) {
    if (BlockInRange(version, index_handle, data_limit)) {
      s = meta.ExtendBack(adjacent ? filter_handle.offset()
                                   : index_handle.offset());
    }
  } else if (adjacent) {
    s = meta.Prefetch(
        filter_handle.offset(),
        static_cast<size_t>(index_handle.offset() + index_handle.size() +
                            trailer_size - filter_handle.offset()));
  }
  if (!s.ok()) {
    return s;
  }
  std::string index_contents;
  s = ReadBlock(&meta, version, data_limit, index_handle,
                /*verify_checksum=*/true, &index_contents);
  if (!s.ok()) {
    return s;
  }
  TableIndex index;
  index.format_version = version;
  s = Block::Create(std::move(index_contents), &index.index_block);
  if (!s.ok()) {
    return Status::Corruption("malformed index block: " + s.message());
  }

  std::string filter;
  if (read_filter) {
    s = ReadBlock(&meta, version, data_limit, filter_handle,
                  /*verify_checksum=*/true, &filter);
    if (!s.ok()) {
      return s;
    }
  }

  index.filter = std::make_shared<const std::string>(std::move(filter));

  *table = FromIndex(options, std::move(file), file_size, block_cache,
                     std::move(index));
  return Status::OK();
}

std::shared_ptr<Table> Table::FromIndex(const TableOptions& options,
                                        std::unique_ptr<RandomAccessFile> file,
                                        uint64_t file_size,
                                        LRUCache* block_cache,
                                        TableIndex index) {
  return std::shared_ptr<Table>(new Table(options, std::move(file), file_size,
                                          block_cache, std::move(index)));
}

Table::Table(const TableOptions& options,
             std::unique_ptr<RandomAccessFile> file, uint64_t file_size,
             LRUCache* cache, TableIndex index)
    : options_(options),
      file_(std::move(file)),
      file_size_(file_size),
      cache_(cache),
      index_(std::move(index)) {}

Table::~Table() = default;

std::string_view Table::FilterKey(std::string_view key) const {
  return options_.filter_on_user_key ? ExtractUserKey(key) : key;
}

bool Table::KeyMayMatch(std::string_view key) const {
  if (index_.filter->empty()) {
    return true;
  }
  return BloomFilterPolicy::KeyMayMatch(FilterKey(key), *index_.filter);
}

Status Table::ReadDataBlock(const RandomAccessFile* file,
                            std::string_view encoded_handle,
                            std::shared_ptr<const Block>* block) const {
  BlockHandle handle;
  Status s = handle.DecodeFrom(&encoded_handle);
  if (!s.ok()) {
    return s;
  }
  const uint64_t data_limit = file_size_ - Footer::kEncodedLength;

  if (auto cached = cache_.Lookup(handle.offset())) {
    if (options_.paranoid_cache_checks) {
      std::string fresh;
      s = ReadBlock(file, index_.format_version, data_limit, handle,
                    /*verify_checksum=*/true, &fresh);
      if (!s.ok()) {
        return s;
      }
      if (fresh != cached->contents()) {
        return Status::Corruption("block cache returned another block");
      }
    }
    cache_hits_.fetch_add(1, std::memory_order_relaxed);
    *block = std::move(cached);
    return Status::OK();
  }

  std::string contents;
  s = ReadBlock(file, index_.format_version, data_limit, handle,
                options_.verify_checksums, &contents);
  if (s.is_not_supported()) {
    // Open has checked the codecs that the footer names.
    return Status::Corruption("a block has a codec that the footer lacks");
  }
  if (!s.ok()) {
    return s;
  }
  block_reads_.fetch_add(1, std::memory_order_relaxed);
  std::shared_ptr<const Block> new_block;
  s = Block::Create(std::move(contents), &new_block);
  if (!s.ok()) {
    return Status::Corruption("malformed data block: " + s.message());
  }
  cache_.Insert(handle.offset(), new_block);
  *block = std::move(new_block);
  return Status::OK();
}

std::unique_ptr<Iterator> Table::NewDataBlockIterator(
    const RandomAccessFile* file, std::string_view encoded_handle) const {
  std::shared_ptr<const Block> block;
  Status s = ReadDataBlock(file, encoded_handle, &block);
  if (!s.ok()) {
    return NewErrorIterator(s);
  }
  return NewBlockIterator(std::move(block), options_.comparator);
}

Status Table::InternalGet(
    std::string_view key,
    const std::function<void(std::string_view, std::string_view)>& handler)
    const {
  if (!KeyMayMatch(key)) {
    filter_negatives_.fetch_add(1, std::memory_order_relaxed);
    return Status::OK();
  }
  auto index_iter = NewBlockIterator(index_.index_block, options_.comparator);
  index_iter->Seek(key);
  if (!index_iter->Valid()) {
    return index_iter->status();  // key is past the last block
  }
  auto block_iter = NewDataBlockIterator(file_.get(), index_iter->value());
  block_iter->Seek(key);
  if (block_iter->Valid()) {
    handler(block_iter->key(), block_iter->value());
  }
  return block_iter->status();
}

Status Table::Get(std::string_view key, std::string* value, bool* found) const {
  *found = false;
  return InternalGet(key, [&](std::string_view k, std::string_view v) {
    if (options_.comparator->Compare(k, key) == 0) {
      value->assign(v.data(), v.size());
      *found = true;
    }
  });
}

TableReadStats Table::GetStats() const {
  TableReadStats stats;
  stats.block_reads = block_reads_.load(std::memory_order_relaxed);
  stats.cache_hits = cache_hits_.load(std::memory_order_relaxed);
  stats.filter_negatives = filter_negatives_.load(std::memory_order_relaxed);
  return stats;
}

// Two-level iterator: walks the index block and, for each index entry, the
// data block it points to. After an error (Fail) there is no data block any
// more and Seek* do not open one, so the iterator stays invalid (errors are
// sticky, see lsm/iterator.h).
class TableIterator final : public Iterator {
 public:
  TableIterator(std::shared_ptr<const Table> table, size_t prefetch_window)
      : table_(std::move(table)),
        file_(OpenFile(*table_, prefetch_window)),
        index_iter_(NewBlockIterator(table_->index_.index_block,
                                     table_->options_.comparator)) {}

  bool Valid() const override {
    return data_iter_ != nullptr && data_iter_->Valid();
  }

  void SeekToFirst() override {
    if (!status_.ok()) {
      return;
    }
    index_iter_->SeekToFirst();
    InitDataBlock();
    if (data_iter_) {
      data_iter_->SeekToFirst();
    }
    SkipEmptyDataBlocksForward();
  }

  void Seek(std::string_view target) override {
    if (!status_.ok()) {
      return;
    }
    index_iter_->Seek(target);
    InitDataBlock();
    if (data_iter_) {
      data_iter_->Seek(target);
    }
    SkipEmptyDataBlocksForward();
  }

  void Next() override {
    assert(Valid());
    data_iter_->Next();
    SkipEmptyDataBlocksForward();
  }

  std::string_view key() const override {
    assert(Valid());
    return data_iter_->key();
  }
  std::string_view value() const override {
    assert(Valid());
    return data_iter_->value();
  }
  Status status() const override { return status_; }

 private:
  static std::unique_ptr<const RandomAccessFile> OpenFile(
      const Table& table, size_t prefetch_window) {
    if (prefetch_window > 0) {
      return std::make_unique<PrefetchingFile>(
          table.file_.get(), table.file_size_, prefetch_window);
    }
    return std::make_unique<BufferedFile>(table.file_.get(),
                                          table.options_.readahead_size);
  }

  void Fail(const Status& s) {
    status_ = s;
    data_iter_.reset();
  }

  void InitDataBlock() {
    if (!index_iter_->Valid()) {
      data_iter_.reset();
      return;
    }
    const std::string_view handle = index_iter_->value();
    if (data_iter_ && handle == data_block_handle_) {
      return;  // already positioned in this block
    }
    data_iter_ = table_->NewDataBlockIterator(file_.get(), handle);
    data_block_handle_.assign(handle.data(), handle.size());
  }

  void SkipEmptyDataBlocksForward() {
    while (!data_iter_ || !data_iter_->Valid()) {
      if (data_iter_ && !data_iter_->status().ok()) {
        Fail(data_iter_->status());  // a corrupted table is not skipped
        return;
      }
      if (!index_iter_->Valid()) {
        if (!index_iter_->status().ok()) {
          Fail(index_iter_->status());
        }
        data_iter_.reset();
        return;
      }
      index_iter_->Next();
      InitDataBlock();
      if (data_iter_) {
        data_iter_->SeekToFirst();
      }
    }
  }

  std::shared_ptr<const Table> table_;
  // Reads the data blocks, with readahead.
  const std::unique_ptr<const RandomAccessFile> file_;
  std::unique_ptr<Iterator> index_iter_;
  std::unique_ptr<Iterator> data_iter_;
  std::string data_block_handle_;
  Status status_;
};

std::unique_ptr<Iterator> Table::NewIterator(size_t prefetch_window) const {
  return std::make_unique<TableIterator>(shared_from_this(), prefetch_window);
}

}  // namespace lsm
