// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/prefetching_file.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <system_error>
#include <utility>

namespace lsm {

PrefetchingFile::PrefetchingFile(const RandomAccessFile* file, uint64_t limit,
                                 size_t window)
    : file_(file), limit_(limit), window_(window) {
  assert(window > 0);
  StartFetch(0);
}

PrefetchingFile::~PrefetchingFile() {
  if (next_.valid()) {
    next_.wait();
  }
}

PrefetchingFile::Window PrefetchingFile::Fetch(uint64_t offset) const {
  Window w;
  w.offset = offset;
  const size_t n =
      offset < limit_
          ? static_cast<size_t>(std::min<uint64_t>(window_, limit_ - offset))
          : 0;
  if (n == 0) {
    return w;
  }
  w.data.resize(n);
  std::string_view result;
  w.status = file_->Read(offset, n, &result, w.data.data());
  if (!w.status.ok()) {
    w.data.clear();
  } else if (result.data() != w.data.data()) {
    w.data.assign(result.data(), result.size());
  } else {
    w.data.resize(result.size());  // shorter at the end of the file
  }
  return w;
}

void PrefetchingFile::StartFetch(uint64_t offset) const {
  if (offset >= limit_) {
    return;
  }
  try {
    next_ = std::async(std::launch::async,
                       [this, offset] { return Fetch(offset); });
    next_offset_ = offset;
  } catch (const std::system_error&) {
    // No thread to have: Advance fetches the window when it is needed.
  }
}

void PrefetchingFile::Advance(uint64_t offset) const {
  if (next_.valid()) {
    current_ = next_.get();
    if (offset < current_.offset || offset >= current_.offset + window_) {
      current_ = Fetch(offset);  // the reads have jumped
    }
  } else {
    current_ = Fetch(offset);
  }
  if (current_.status.ok() && !current_.data.empty()) {
    StartFetch(current_.end());
  }
}

Status PrefetchingFile::Read(uint64_t offset, size_t n,
                             std::string_view* result, char* scratch) const {
  *result = {};
  if (offset < current_.offset) {
    return file_->Read(offset, n, result, scratch);
  }
  size_t copied = 0;  // into scratch, of a read that spans windows
  while (copied < n) {
    const uint64_t at = offset + copied;
    if (at < current_.offset || at >= current_.end()) {
      if (at >= limit_) {
        break;  // the end of the file
      }
      Advance(at);
      if (!current_.status.ok()) {
        const Status s = current_.status;
        current_ = Window();
        return s;
      }
      if (at >= current_.end()) {
        break;  // the file is shorter than limit_
      }
    }
    const std::string_view rest =
        std::string_view(current_.data)
            .substr(static_cast<size_t>(at - current_.offset));
    if (copied == 0 && rest.size() >= n) {
      *result = rest.substr(0, n);
      return Status::OK();
    }
    const size_t part = std::min(n - copied, rest.size());
    std::memcpy(scratch + copied, rest.data(), part);
    copied += part;
  }
  *result = std::string_view(scratch, copied);
  return Status::OK();
}

}  // namespace lsm
