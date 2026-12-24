// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "wal/log_writer.h"

#include <vector>

#include "util/coding.h"
#include "util/crc32.h"

namespace lsm::wal {

void EncodeFileHeader(std::string* dst) {
  dst->append(kFileMagic, sizeof(kFileMagic));
  PutFixed32(dst, kFormatVersion);
}

void EncodeRecord(RecordType type, std::string_view key, std::string_view value,
                  std::string* dst) {
  const size_t start = dst->size();
  dst->resize(start + kHeaderSize);
  char* header = dst->data() + start;
  header[kTypeOffset] = static_cast<char>(type);
  EncodeFixed32(header + kKeyLengthOffset, static_cast<uint32_t>(key.size()));
  EncodeFixed32(header + kValueLengthOffset,
                static_cast<uint32_t>(value.size()));
  uint32_t record_crc =
      crc32::Value(header + kTypeOffset, kHeaderCrcOffset - kTypeOffset);
  record_crc = crc32::Extend(record_crc, key.data(), key.size());
  record_crc = crc32::Extend(record_crc, value.data(), value.size());
  EncodeFixed32(header + kRecordCrcOffset, record_crc);
  EncodeFixed32(header + kHeaderCrcOffset,
                crc32::Value(header, kHeaderCrcOffset));
  dst->append(key.data(), key.size());
  dst->append(value.data(), value.size());
}

Writer::Writer(WritableFile* dest, bool sync_each_record, EntryLimits limits)
    : dest_(dest), sync_each_record_(sync_each_record), limits_(limits) {}

Status Writer::AddRecord(RecordType type, std::string_view key,
                         std::string_view value) {
  if (!status_.ok()) {
    return status_;
  }
  // No default label: -Wswitch reports a record type added later.
  bool known_type = false;
  size_t max_value_size = limits_.max_value_size;
  switch (type) {
    case RecordType::kPut:
      known_type = true;
      break;
    case RecordType::kDelete:
      if (!value.empty()) {
        return Status::InvalidArgument("DELETE record must not carry a value");
      }
      known_type = true;
      break;
    case RecordType::kBatch:
      if (!key.empty()) {
        return Status::InvalidArgument("BATCH record must not carry a key");
      }
      max_value_size = limits_.max_batch_size;
      known_type = true;
      break;
  }
  if (!known_type) {
    return Status::InvalidArgument("unknown WAL record type");
  }
  if (key.size() > limits_.max_key_size) {
    return Status::InvalidArgument("key exceeds the size limit");
  }
  if (value.size() > max_value_size) {
    return Status::InvalidArgument("value exceeds the size limit");
  }
  if (type == RecordType::kBatch) {
    std::vector<BatchEntry> entries;
    if (const char* reason = ParseBatch(value, limits_, &entries)) {
      return Status::InvalidArgument(reason);
    }
  }

  buffer_.clear();
  if (bytes_written_ == 0) {
    EncodeFileHeader(&buffer_);
  }
  EncodeRecord(type, key, value, &buffer_);
  // One Append per record keeps torn writes confined to the last record.
  Status s = dest_->Append(buffer_);
  if (s.ok()) {
    s = sync_each_record_ ? dest_->Sync() : dest_->Flush();
  }
  if (!s.ok()) {
    status_ = s;
    return s;
  }
  bytes_written_ += buffer_.size();
  return Status::OK();
}

Status Writer::Sync() {
  if (!status_.ok()) {
    return status_;
  }
  Status s = dest_->Sync();
  if (!s.ok()) {
    status_ = s;
  }
  return s;
}

}  // namespace lsm::wal
