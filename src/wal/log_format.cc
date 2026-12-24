// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The value of a BATCH record (log_format.h).
#include "wal/log_format.h"

#include <algorithm>
#include <cassert>

#include "util/coding.h"

namespace lsm::wal {

uint32_t BatchCount(std::string_view batch) {
  assert(batch.size() >= kBatchCountSize);
  return DecodeFixed32(batch.data());
}

void AppendBatchEntry(RecordType type, std::string_view key,
                      std::string_view value, std::string* batch) {
  assert(batch->size() >= kBatchCountSize);
  assert(type == RecordType::kPut || type == RecordType::kDelete);
  assert(type == RecordType::kPut || value.empty());
  const uint32_t count = BatchCount(*batch);
  batch->push_back(static_cast<char>(type));
  PutFixed32(batch, static_cast<uint32_t>(key.size()));
  PutFixed32(batch, static_cast<uint32_t>(value.size()));
  batch->append(key.data(), key.size());
  batch->append(value.data(), value.size());
  EncodeFixed32(batch->data(), count + 1);
}

const char* ParseBatch(std::string_view batch, const EntryLimits& limits,
                       std::vector<BatchEntry>* entries) {
  entries->clear();
  if (batch.size() < kBatchCountSize) {
    return "batch without a count";
  }
  const uint32_t count = BatchCount(batch);
  if (count == 0) {
    return "batch without an entry";
  }
  batch.remove_prefix(kBatchCountSize);
  // A damaged count must not allocate: every entry has a header.
  entries->reserve(
      std::min<size_t>(count, batch.size() / kBatchEntryHeaderSize));
  for (uint32_t i = 0; i < count; ++i) {
    if (batch.size() < kBatchEntryHeaderSize) {
      return "batch entry cut short";
    }
    const auto type = static_cast<uint8_t>(batch[0]);
    const uint32_t key_len = DecodeFixed32(batch.data() + 1);
    const uint32_t value_len = DecodeFixed32(batch.data() + 5);
    if (type != static_cast<uint8_t>(RecordType::kPut) &&
        type != static_cast<uint8_t>(RecordType::kDelete)) {
      return "unknown type of a batch entry";
    }
    if (type == static_cast<uint8_t>(RecordType::kDelete) && value_len != 0) {
      return "DELETE batch entry with a value";
    }
    if (key_len > limits.max_key_size || value_len > limits.max_value_size) {
      return "batch entry length exceeds limit";
    }
    batch.remove_prefix(kBatchEntryHeaderSize);
    if (batch.size() < size_t{key_len} + value_len) {
      return "batch entry cut short";
    }
    entries->push_back({static_cast<RecordType>(type), batch.substr(0, key_len),
                        batch.substr(key_len, value_len)});
    batch.remove_prefix(size_t{key_len} + value_len);
  }
  if (!batch.empty()) {
    return "bytes after the last batch entry";
  }
  return nullptr;
}

}  // namespace lsm::wal
