// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// MemTable: in-memory sorted buffer of recent writes (design doc, 2.1.2).
//
// Each entry is stored in the arena as
//   varint32(internal_key_len) | internal_key | varint32(value_len) | value
// and indexed by a SkipList of pointers to these records. This record
// layout is private to memtable.cc. Deletes are stored as tombstone entries
// (kTypeDeletion) rather than removing anything.
//
// A MemTable is always owned by a shared_ptr (Create() is the only way to
// make one), so its iterators can keep it alive (design doc, section 5.2).
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <string_view>

#include "format/dbformat.h"
#include "lsm/iterator.h"
#include "lsm/status.h"
#include "memtable/skiplist.h"
#include "util/arena.h"

namespace lsm {

class MemTableIterator;

class MemTable : public std::enable_shared_from_this<MemTable> {
 public:
  static std::shared_ptr<MemTable> Create(
      const InternalKeyComparator& comparator);

  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // Adds an entry. Requires external synchronization between writers;
  // readers may run concurrently. Returns InvalidArgument once the table is
  // immutable, for an unknown type, a sequence number outside
  // 1..kMaxSequenceNumber, a key or value above the engine-wide limits, or
  // an entry with the same user key, sequence and type as an existing one.
  Status Add(SequenceNumber seq, ValueType type, std::string_view key,
             std::string_view value);
  Status Put(SequenceNumber seq, std::string_view key, std::string_view value) {
    return Add(seq, kTypeValue, key, value);
  }
  Status Delete(SequenceNumber seq, std::string_view key) {
    return Add(seq, kTypeDeletion, key, {});
  }

  // Looks up the newest entry for key.user_key() with sequence <= the lookup
  // sequence. kFound fills *value; kDeleted means a tombstone hides older
  // data; kNotPresent means older data must be consulted.
  LookupResult Get(const LookupKey& key, std::string* value) const;

  // Iterator over internal keys; it keeps the MemTable alive.
  std::unique_ptr<MemTableIterator> NewIterator() const;

  // Bytes of memory used, compared against Options::write_buffer_size. An
  // empty table uses less than kMinWriteBufferSize, so it is never full.
  // Both calls belong to the writer side, like Add().
  size_t ApproximateMemoryUsage() const { return arena_.BytesUsed(); }
  bool ShouldFlush(size_t write_buffer_size) const {
    return ApproximateMemoryUsage() >= write_buffer_size;
  }

  size_t NumEntries() const { return index_.Size(); }
  bool Empty() const { return NumEntries() == 0; }

  // Freezes the table before it is flushed to an SSTable (design doc, 3.1).
  // Must be called by the writer side, under the engine's write lock, so no
  // Add() can run between the check in Add() and the freeze.
  void MarkImmutable() { immutable_.store(true, std::memory_order_release); }
  bool IsImmutable() const {
    return immutable_.load(std::memory_order_acquire);
  }

  const InternalKeyComparator& internal_comparator() const {
    return comparator_.comparator;
  }

 private:
  friend class MemTableIterator;

  explicit MemTable(const InternalKeyComparator& comparator);

  struct KeyComparator {
    InternalKeyComparator comparator;
    explicit KeyComparator(const InternalKeyComparator& c) : comparator(c) {}
    int operator()(const char* a, const char* b) const;
  };
  // The ordered index over the arena records.
  using EntryIndex = SkipList<const char*, KeyComparator>;

  KeyComparator comparator_;
  Arena arena_;
  EntryIndex index_;
  std::atomic<bool> immutable_{false};
};

// Bidirectional iterator over a MemTable; key() is an internal key.
class MemTableIterator final : public Iterator {
 public:
  bool Valid() const override { return iter_.Valid(); }
  void SeekToFirst() override { iter_.SeekToFirst(); }
  void SeekToLast() { iter_.SeekToLast(); }
  void Seek(std::string_view internal_key) override;
  // Position at the last entry with key <= internal_key.
  void SeekForPrev(std::string_view internal_key);
  void Next() override { iter_.Next(); }
  void Prev() { iter_.Prev(); }
  std::string_view key() const override;
  std::string_view value() const override;
  Status status() const override { return Status::OK(); }

 private:
  friend class MemTable;
  MemTableIterator(std::shared_ptr<const MemTable> owner,
                   const MemTable::EntryIndex* index)
      : owner_(std::move(owner)), iter_(index) {}

  std::shared_ptr<const MemTable> owner_;
  MemTable::EntryIndex::Iterator iter_;
  std::string tmp_;  // scratch space for encoding seek targets
};

}  // namespace lsm
