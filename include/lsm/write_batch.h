// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// WriteBatch: writes that StorageEngine::Write applies atomically.
//
// A read sees all writes of a batch or none of them, and Open after a crash
// recovers all of them or none. They take effect in the order in which they
// were added: of two writes to the same key, the later one wins.
//
// A batch is a value: it can be copied, moved, and used again after Clear()
// or after Write. A batch that changes needs external synchronization; const
// methods of one batch may run at the same time.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "lsm/status.h"

namespace lsm {

class WriteBatch {
 public:
  WriteBatch();

  // Add a write. InvalidArgument, and the batch is unchanged, for a key above
  // kMaxKeySize, a value above kMaxValueSize, or a write after which
  // ByteSize() would be above kMaxBatchSize.
  Status Put(std::string_view key, std::string_view value);
  Status Delete(std::string_view key);

  // Removes every write.
  void Clear();

  // Number of writes.
  size_t Count() const;
  bool Empty() const { return Count() == 0; }
  // Bytes of the encoding that the WAL stores, at most kMaxBatchSize: 4 bytes,
  // and 9 bytes for each write plus its key and value.
  size_t ByteSize() const { return rep_.size(); }

  // Receives the writes of a batch in their order (Iterate).
  class Handler {
   public:
    virtual ~Handler() = default;
    virtual void Put(std::string_view key, std::string_view value) = 0;
    virtual void Delete(std::string_view key) = 0;
  };
  void Iterate(Handler& handler) const;

 private:
  friend class WriteBatchInternal;
  // The value of a WAL BATCH record, but with a count that may be 0.
  std::string rep_;
};

}  // namespace lsm
