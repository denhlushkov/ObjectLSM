// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What the engine needs of a WriteBatch beyond its public API.
#pragma once

#include <string_view>

#include "format/dbformat.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"

namespace lsm {

class MemTable;

class WriteBatchInternal {
 public:
  // The value of a WAL BATCH record (wal/log_format.h) once the batch has a
  // write.
  static std::string_view Contents(const WriteBatch& batch) {
    return batch.rep_;
  }
};

// Adds the writes of a BATCH record value to mem with the sequence numbers
// first, first + 1, ..., in order. Corruption if the value does not decode;
// otherwise the first error of MemTable::Add, after which mem may hold some
// of the writes.
Status InsertBatch(std::string_view batch, SequenceNumber first, MemTable& mem);

}  // namespace lsm
