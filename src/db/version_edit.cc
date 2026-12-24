// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/version_edit.h"

#include "util/coding.h"

namespace lsm {

namespace {

enum Tag : uint32_t {
  kComparator = 1,
  kLogNumber = 2,
  kNextFileNumber = 3,
  kLastSequence = 4,
  kDeletedFile = 5,
  kNewFile = 6,
  kNewLog = 7,
  kClosedLog = 8,
  kTableStoreId = 9,
  kWriter = 10,
  kWalStart = 11,
  kGarbage = 12,
  kOrigin = 13,
  kExternalTable = 14,
};

bool GetLevel(std::string_view* input, int* level) {
  uint32_t v = 0;
  if (!GetVarint32(input, &v) || v >= static_cast<uint32_t>(kNumLevels)) {
    return false;
  }
  *level = static_cast<int>(v);
  return true;
}

bool GetFileNumber(std::string_view* input, FileNumber* number) {
  uint64_t v = 0;
  if (!GetVarint64(input, &v) || v > kMaxFileNumber) {
    return false;
  }
  *number = FileNumber(v);
  return true;
}

}  // namespace

void VersionEdit::EncodeTo(std::string* dst) const {
  if (comparator_name) {
    PutVarint32(dst, kComparator);
    PutLengthPrefixedSlice(dst, *comparator_name);
  }
  if (table_store_id) {
    PutVarint32(dst, kTableStoreId);
    PutLengthPrefixedSlice(dst, *table_store_id);
  }
  if (writer) {
    PutVarint32(dst, kWriter);
    PutVarint64(dst, writer->epoch);
    PutLengthPrefixedSlice(dst, writer->id);
  }
  if (wal_start) {
    PutVarint32(dst, kWalStart);
    PutVarint64(dst, *wal_start);
  }
  if (log_number) {
    PutVarint32(dst, kLogNumber);
    PutVarint64(dst, log_number->value);
  }
  if (next_file_number) {
    PutVarint32(dst, kNextFileNumber);
    PutVarint64(dst, next_file_number->value);
  }
  if (last_sequence) {
    PutVarint32(dst, kLastSequence);
    PutVarint64(dst, *last_sequence);
  }
  for (const auto& [level, number] : deleted_files) {
    PutVarint32(dst, kDeletedFile);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutVarint64(dst, number.value);
  }
  for (const auto& [level, meta] : new_files) {
    PutVarint32(dst, kNewFile);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutVarint64(dst, meta.number.value);
    PutVarint64(dst, meta.file_size);
    PutVarint64(dst, meta.num_entries);
    PutLengthPrefixedSlice(dst, meta.smallest);
    PutLengthPrefixedSlice(dst, meta.largest);
  }
  for (const FileNumber number : new_logs) {
    PutVarint32(dst, kNewLog);
    PutVarint64(dst, number.value);
  }
  for (const auto& [number, size] : closed_logs) {
    PutVarint32(dst, kClosedLog);
    PutVarint64(dst, number.value);
    PutVarint64(dst, size);
  }
  for (const GarbageEntry& entry : garbage) {
    PutVarint32(dst, kGarbage);
    PutVarint32(dst, static_cast<uint32_t>(entry.kind));
    PutVarint64(dst, entry.first);
    PutVarint64(dst, entry.last);
    PutVarint64(dst, entry.since_ms);
  }
  for (const Origin& origin : origins) {
    PutVarint32(dst, kOrigin);
    PutVarint32(dst, origin.id);
    PutLengthPrefixedSlice(dst, origin.prefix);
    PutLengthPrefixedSlice(dst, origin.anchor);
  }
  for (const ExternalTable& table : external_tables) {
    PutVarint32(dst, kExternalTable);
    PutVarint64(dst, table.number.value);
    PutVarint32(dst, table.origin);
    PutVarint64(dst, table.origin_number.value);
  }
}

Status VersionEdit::DecodeFrom(std::string_view input) {
  *this = VersionEdit();
  while (!input.empty()) {
    uint32_t tag = 0;
    if (!GetVarint32(&input, &tag)) {
      return Status::Corruption("version edit: bad tag");
    }
    bool ok = true;
    switch (tag) {
      case kComparator: {
        std::string_view name;
        ok = GetLengthPrefixedSlice(&input, &name);
        if (ok) {
          comparator_name = std::string(name);
        }
        break;
      }
      case kTableStoreId: {
        std::string_view id;
        ok = GetLengthPrefixedSlice(&input, &id) && !id.empty();
        if (ok) {
          table_store_id = std::string(id);
        }
        break;
      }
      case kWriter: {
        WriterTag tag_value;
        std::string_view id;
        ok = GetVarint64(&input, &tag_value.epoch) && tag_value.epoch > 0 &&
             GetLengthPrefixedSlice(&input, &id) && !id.empty();
        if (ok) {
          tag_value.id = std::string(id);
          writer = std::move(tag_value);
        }
        break;
      }
      case kWalStart: {
        uint64_t start = 0;
        ok = GetVarint64(&input, &start) && start > 0;
        wal_start = start;
        break;
      }
      case kLogNumber: {
        FileNumber n;
        ok = GetFileNumber(&input, &n);
        log_number = n;
        break;
      }
      case kNextFileNumber: {
        FileNumber n;
        ok = GetFileNumber(&input, &n);
        next_file_number = n;
        break;
      }
      case kLastSequence: {
        uint64_t seq = 0;
        ok = GetVarint64(&input, &seq) && seq <= kMaxSequenceNumber;
        last_sequence = seq;
        break;
      }
      case kDeletedFile: {
        int level = 0;
        FileNumber n;
        ok = GetLevel(&input, &level) && GetFileNumber(&input, &n);
        deleted_files.emplace(level, n);
        break;
      }
      case kNewFile: {
        int level = 0;
        FileMetaData meta;
        std::string_view smallest;
        std::string_view largest;
        ok = GetLevel(&input, &level) && GetFileNumber(&input, &meta.number) &&
             GetVarint64(&input, &meta.file_size) &&
             GetVarint64(&input, &meta.num_entries) &&
             GetLengthPrefixedSlice(&input, &smallest) &&
             GetLengthPrefixedSlice(&input, &largest) &&
             IsWellFormedInternalKey(smallest) &&
             IsWellFormedInternalKey(largest);
        meta.smallest = std::string(smallest);
        meta.largest = std::string(largest);
        new_files.emplace_back(level, std::move(meta));
        break;
      }
      case kNewLog: {
        FileNumber n;
        ok = GetFileNumber(&input, &n);
        new_logs.push_back(n);
        break;
      }
      case kClosedLog: {
        FileNumber n;
        uint64_t size = 0;
        ok = GetFileNumber(&input, &n) && GetVarint64(&input, &size);
        closed_logs.emplace_back(n, size);
        break;
      }
      case kGarbage: {
        uint32_t kind = 0;
        GarbageEntry entry;
        ok = GetVarint32(&input, &kind) && kind >= 1 &&
             kind <= kMaxGarbageKind && GetVarint64(&input, &entry.first) &&
             GetVarint64(&input, &entry.last) &&
             GetVarint64(&input, &entry.since_ms) && entry.first <= entry.last;
        entry.kind = static_cast<GarbageKind>(kind);
        if (ok && entry.kind != GarbageKind::kWal) {
          ok = entry.first == entry.last;  // one table or one manifest
        }
        if (ok && entry.kind == GarbageKind::kTable) {
          ok = entry.first <= kMaxFileNumber;
        }
        garbage.push_back(entry);
        break;
      }
      case kOrigin: {
        Origin origin;
        std::string_view prefix;
        std::string_view anchor;
        ok = GetVarint32(&input, &origin.id) && origin.id >= 1 &&
             GetLengthPrefixedSlice(&input, &prefix) &&
             GetLengthPrefixedSlice(&input, &anchor) && !anchor.empty();
        origin.prefix = std::string(prefix);
        origin.anchor = std::string(anchor);
        origins.push_back(std::move(origin));
        break;
      }
      case kExternalTable: {
        ExternalTable table;
        ok = GetFileNumber(&input, &table.number) &&
             GetVarint32(&input, &table.origin) && table.origin >= 1 &&
             GetFileNumber(&input, &table.origin_number);
        external_tables.push_back(table);
        break;
      }
      default:
        return Status::Corruption("version edit: unknown tag " +
                                  std::to_string(tag));
    }
    if (!ok) {
      return Status::Corruption("version edit: malformed field " +
                                std::to_string(tag));
    }
  }
  return Status::OK();
}

}  // namespace lsm
