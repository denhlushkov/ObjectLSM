// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "wal/log_reader.h"

#include <algorithm>
#include <cstring>

#include "util/coding.h"
#include "util/crc32.h"

namespace lsm::wal {

namespace {

constexpr size_t kReadChunk = 32 * 1024;

bool AllZero(std::string_view s) {
  return std::all_of(s.begin(), s.end(), [](char c) { return c == 0; });
}

}  // namespace

Reader::Reader(SequentialFile* file, EntryLimits limits)
    : file_(file),
      limits_(limits),
      scratch_(std::make_unique<char[]>(kReadChunk)) {}

Status Reader::ReadUpTo(size_t n, std::string* out) {
  out->clear();
  // Read in bounded chunks. Lengths are verified by the header CRC before
  // they get here, but a chunked read still never allocates more than the
  // file holds.
  while (out->size() < n) {
    const size_t want = std::min(kReadChunk, n - out->size());
    std::string_view fragment;
    Status s = file_->Read(want, &fragment, scratch_.get());
    if (!s.ok()) {
      return s;
    }
    if (fragment.empty()) {
      break;  // end of file
    }
    out->append(fragment.data(), fragment.size());
  }
  return Status::OK();
}

bool Reader::StopClean() {
  end_ = LogEnd::kClean;
  return false;
}

bool Reader::StopTorn() {
  end_ = LogEnd::kTornTail;
  return false;
}

bool Reader::StopCorrupt(const char* reason) {
  end_ = LogEnd::kCorruption;
  status_ = Status::Corruption(std::string(reason) + " at WAL offset " +
                               std::to_string(valid_bytes_));
  return false;
}

bool Reader::StopError(const Status& s, LogEnd end) {
  end_ = end;
  status_ = s;
  return false;
}

bool Reader::StopTornIfZeroElseCorrupt(const char* reason) {
  std::string chunk = header_;
  while (AllZero(chunk)) {
    Status s = ReadUpTo(kReadChunk, &chunk);
    if (!s.ok()) {
      return StopError(s, LogEnd::kIOError);
    }
    if (chunk.empty()) {
      return StopTorn();
    }
  }
  return StopCorrupt(reason);
}

bool Reader::ReadFileHeader() {
  file_header_read_ = true;
  Status s = ReadUpTo(kFileHeaderSize, &header_);
  if (!s.ok()) {
    return StopError(s, LogEnd::kIOError);
  }
  if (header_.empty()) {
    return StopClean();  // an empty log: created, nothing written yet
  }
  if (header_.size() < kFileHeaderSize) {
    return StopTorn();  // crash during the first write
  }
  if (std::memcmp(header_.data(), kFileMagic, sizeof(kFileMagic)) != 0) {
    return StopTornIfZeroElseCorrupt("not a WAL file (bad magic)");
  }
  const uint32_t version = DecodeFixed32(header_.data() + sizeof(kFileMagic));
  if (version < kOldestFormatVersion || version > kFormatVersion) {
    return StopError(
        Status::NotSupported("WAL format version " + std::to_string(version)),
        LogEnd::kNotSupported);
  }
  batches_allowed_ = version >= kFirstVersionWithBatches;
  valid_bytes_ = kFileHeaderSize;
  return true;
}

bool Reader::ReadRecord(Record* record) {
  if (end_ != LogEnd::kNotReached) {
    return false;
  }
  if (!file_header_read_ && !ReadFileHeader()) {
    return false;
  }

  // 1. Header. A short header was cut by the end of the file.
  Status s = ReadUpTo(kHeaderSize, &header_);
  if (!s.ok()) {
    return StopError(s, LogEnd::kIOError);
  }
  if (header_.empty()) {
    return StopClean();
  }
  if (header_.size() < kHeaderSize) {
    return StopTorn();
  }

  // 2. Header CRC: nothing in the header is used before it is verified.
  const char* h = header_.data();
  if (DecodeFixed32(h + kHeaderCrcOffset) !=
      crc32::Value(h, kHeaderCrcOffset)) {
    return StopTornIfZeroElseCorrupt("header checksum mismatch");
  }

  // 3. Type and size limits.
  const auto type = static_cast<uint8_t>(h[kTypeOffset]);
  const uint32_t key_len = DecodeFixed32(h + kKeyLengthOffset);
  const uint32_t value_len = DecodeFixed32(h + kValueLengthOffset);
  const bool batch =
      batches_allowed_ && type == static_cast<uint8_t>(RecordType::kBatch);
  if (type != static_cast<uint8_t>(RecordType::kPut) &&
      type != static_cast<uint8_t>(RecordType::kDelete) && !batch) {
    return StopCorrupt("unknown record type");
  }
  if (type == static_cast<uint8_t>(RecordType::kDelete) && value_len != 0) {
    return StopCorrupt("DELETE record with a value");
  }
  if (batch && key_len != 0) {
    return StopCorrupt("BATCH record with a key");
  }
  const size_t max_value_size =
      batch ? limits_.max_batch_size : limits_.max_value_size;
  if (key_len > limits_.max_key_size || value_len > max_value_size) {
    return StopCorrupt("record length exceeds limit");
  }

  // 4. Payload. Its length is trusted now, so a short payload really is a
  //    record cut short by the end of the file.
  const size_t payload_len = size_t{key_len} + value_len;
  s = ReadUpTo(payload_len, &payload_);
  if (!s.ok()) {
    return StopError(s, LogEnd::kIOError);
  }
  if (payload_.size() < payload_len) {
    return StopTorn();
  }

  // 5. Record CRC.
  uint32_t actual =
      crc32::Value(h + kTypeOffset, kHeaderCrcOffset - kTypeOffset);
  actual = crc32::Extend(actual, payload_.data(), payload_.size());
  if (actual != DecodeFixed32(h + kRecordCrcOffset)) {
    return StopCorrupt("record checksum mismatch");
  }
  // 6. The entries of a batch: a whole record whose writes do not decode
  //    was written so, or damaged before its checksum was computed.
  if (batch) {
    if (const char* reason = ParseBatch(payload_, limits_, &batch_entries_)) {
      return StopCorrupt(reason);
    }
  }

  record->type = static_cast<RecordType>(type);
  record->key.assign(payload_.data(), key_len);
  record->value.assign(payload_.data() + key_len, value_len);
  valid_bytes_ += kHeaderSize + payload_len;
  return true;
}

}  // namespace lsm::wal
