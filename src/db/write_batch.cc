// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "lsm/write_batch.h"

#include <cassert>
#include <vector>

#include "db/write_batch_internal.h"
#include "lsm/options.h"
#include "memtable/memtable.h"
#include "wal/log_format.h"

namespace lsm {

namespace {

// The entries of a batch that WriteBatch built: they always decode.
std::vector<wal::BatchEntry> EntriesOf(const std::string& rep) {
  std::vector<wal::BatchEntry> entries;
  if (wal::BatchCount(rep) > 0) {
    [[maybe_unused]] const char* reason =
        wal::ParseBatch(rep, kDefaultEntryLimits, &entries);
    assert(reason == nullptr);
  }
  return entries;
}

}  // namespace

WriteBatch::WriteBatch() : rep_(wal::EmptyBatch()) {}

Status WriteBatch::Put(std::string_view key, std::string_view value) {
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key is larger than kMaxKeySize");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value is larger than kMaxValueSize");
  }
  if (wal::kBatchEntryHeaderSize + key.size() + value.size() >
      kMaxBatchSize - rep_.size()) {
    return Status::InvalidArgument("batch would be larger than kMaxBatchSize");
  }
  wal::AppendBatchEntry(wal::RecordType::kPut, key, value, &rep_);
  return Status::OK();
}

Status WriteBatch::Delete(std::string_view key) {
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key is larger than kMaxKeySize");
  }
  if (wal::kBatchEntryHeaderSize + key.size() > kMaxBatchSize - rep_.size()) {
    return Status::InvalidArgument("batch would be larger than kMaxBatchSize");
  }
  wal::AppendBatchEntry(wal::RecordType::kDelete, key, {}, &rep_);
  return Status::OK();
}

void WriteBatch::Clear() { rep_ = wal::EmptyBatch(); }

size_t WriteBatch::Count() const { return wal::BatchCount(rep_); }

void WriteBatch::Iterate(Handler& handler) const {
  for (const wal::BatchEntry& entry : EntriesOf(rep_)) {
    if (entry.type == wal::RecordType::kPut) {
      handler.Put(entry.key, entry.value);
    } else {
      handler.Delete(entry.key);
    }
  }
}

Status InsertBatch(std::string_view batch, SequenceNumber first,
                   MemTable& mem) {
  std::vector<wal::BatchEntry> entries;
  if (const char* reason =
          wal::ParseBatch(batch, kDefaultEntryLimits, &entries)) {
    return Status::Corruption(reason);
  }
  SequenceNumber seq = first;
  for (const wal::BatchEntry& entry : entries) {
    Status s =
        mem.Add(seq++, wal::ToValueType(entry.type), entry.key, entry.value);
    if (!s.ok()) {
      return s;
    }
  }
  return Status::OK();
}

}  // namespace lsm
