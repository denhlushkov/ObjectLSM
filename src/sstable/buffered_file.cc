// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/buffered_file.h"

#include <algorithm>
#include <utility>

namespace lsm {

Status BufferedFile::Fill(uint64_t offset, size_t n) const {
  buffer_.resize(n);
  std::string_view result;
  ++file_reads_;
  Status s = file_->Read(offset, n, &result, buffer_.data());
  if (!s.ok()) {
    buffer_.clear();
    return s;
  }
  if (result.data() != buffer_.data()) {
    buffer_.assign(result.data(), result.size());
  } else {
    buffer_.resize(result.size());  // shorter at the end of the file
  }
  buffer_offset_ = offset;
  return Status::OK();
}

Status BufferedFile::Prefetch(uint64_t offset, size_t n) {
  readahead_ = 0;
  return Fill(offset, n);
}

Status BufferedFile::ExtendBack(uint64_t offset) {
  if (offset >= buffer_offset_) {
    return Status::OK();
  }
  const std::string tail = std::move(buffer_);
  const auto missing = static_cast<size_t>(buffer_offset_ - offset);
  Status s = Prefetch(offset, missing);
  if (s.ok() && buffer_.size() != missing) {
    buffer_.clear();
    return Status::Corruption("the file is shorter than it was");
  }
  if (s.ok()) {
    buffer_ += tail;
  }
  return s;
}

Status BufferedFile::Read(uint64_t offset, size_t n, std::string_view* result,
                          char* scratch) const {
  *result = {};
  // Close enough to the last read to count as going on from it: a scan may
  // skip the blocks that the block cache had.
  const bool sequential =
      offset >= next_offset_ && offset - next_offset_ <= readahead_;
  next_offset_ = offset + n;
  if (offset >= buffer_offset_ && offset - buffer_offset_ <= buffer_.size() &&
      n <= buffer_.size() - (offset - buffer_offset_)) {
    *result = std::string_view(buffer_).substr(offset - buffer_offset_, n);
    return Status::OK();
  }
  if (max_readahead_ == 0 || !sequential) {
    readahead_ = 0;
    ++file_reads_;
    return file_->Read(offset, n, result, scratch);
  }
  readahead_ = readahead_ == 0 ? std::min(kInitialReadahead, max_readahead_)
                               : std::min(readahead_ * 2, max_readahead_);
  Status s = Fill(offset, std::max(n, readahead_));
  if (!s.ok()) {
    return s;
  }
  *result = std::string_view(buffer_).substr(0, std::min(n, buffer_.size()));
  return Status::OK();
}

}  // namespace lsm
