// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Append-only WAL writer. Writes a new log file from its first byte.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "format/dbformat.h"
#include "lsm/env.h"
#include "lsm/status.h"
#include "wal/log_format.h"

namespace lsm::wal {

class Writer {
 public:
  // dest must be empty and outlive the writer. With sync_each_record every
  // record is fsync'ed before AddRecord returns (Options::sync_wal);
  // otherwise it is only flushed to the operating system.
  explicit Writer(WritableFile* dest, bool sync_each_record = false,
                  EntryLimits limits = kDefaultEntryLimits);
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

  // A record the reader would reject (unknown type, DELETE with a value,
  // BATCH with a key or with a value that ParseBatch rejects, a key or value
  // above the limits) is refused with InvalidArgument; such a refusal writes
  // nothing and is not sticky. A failed write or sync is sticky: every later
  // call returns that error.
  Status AddRecord(RecordType type, std::string_view key,
                   std::string_view value);
  Status AddPut(std::string_view key, std::string_view value) {
    return AddRecord(RecordType::kPut, key, value);
  }
  Status AddDelete(std::string_view key) {
    return AddRecord(RecordType::kDelete, key, {});
  }
  // batch: an encoding of AppendBatchEntry, with at least one entry.
  Status AddBatch(std::string_view batch) {
    return AddRecord(RecordType::kBatch, {}, batch);
  }

  Status Sync();

  // Bytes written, including the file header.
  uint64_t bytes_written() const { return bytes_written_; }

 private:
  WritableFile* dest_;
  bool sync_each_record_;
  EntryLimits limits_;
  // After a failed write the log may end with a partial record; anything
  // appended after it would be unreachable on replay, so errors are sticky.
  Status status_;
  std::string buffer_;
  uint64_t bytes_written_ = 0;
};

}  // namespace lsm::wal
