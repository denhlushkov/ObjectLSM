// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Helpers that build and open SSTables for the table, builder and property
// tests.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cache/lru_cache.h"
#include "db/builder.h"
#include "format/dbformat.h"
#include "lsm/env.h"
#include "sstable/format.h"
#include "sstable/table.h"
#include "sstable/table_builder.h"
#include "test_util.h"

namespace lsm::test {

using KVMap = std::map<std::string, std::string>;

// Plain user keys ordered bytewise, filter over the whole key.
inline TableOptions PlainTableOptions() {
  return TableOptions(BytewiseComparator(), /*filter_over_user_keys=*/false);
}

struct BuiltTable {
  Status status;
  uint64_t file_size = 0;
  uint64_t num_data_blocks = 0;
};

// Writes the entries (in map order) as a table to fname.
inline BuiltTable WriteTable(Env* env, const std::string& fname,
                             const TableOptions& options, const KVMap& data) {
  BuiltTable result;
  std::unique_ptr<WritableFile> file;
  result.status = env->NewWritableFile(fname, &file);
  if (!result.status.ok()) {
    return result;
  }
  TableBuilder builder(options, file.get());
  for (const auto& [k, v] : data) {
    builder.Add(k, v);
  }
  result.status = builder.Finish();
  if (result.status.ok()) {
    result.status = file->Close();
  }
  result.file_size = builder.FileSize();
  result.num_data_blocks = builder.NumDataBlocks();
  return result;
}

inline Status OpenTable(Env* env, const std::string& fname,
                        const TableOptions& options, LRUCache* cache,
                        std::shared_ptr<Table>* table) {
  table->reset();
  uint64_t size = 0;
  Status s = env->GetFileSize(fname, &size);
  if (!s.ok()) {
    return s;
  }
  std::unique_ptr<RandomAccessFile> file;
  s = env->NewRandomAccessFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  return Table::Open(options, std::move(file), size, cache, table);
}

// n entries with keys NumberKey(3 * i) and random printable values.
inline KVMap NumberedData(int n, size_t value_size = 100) {
  KVMap data;
  Random rnd(static_cast<uint64_t>(n) + 1);
  for (int i = 0; i < n; ++i) {
    data[NumberKey(static_cast<uint64_t>(i) * 3)] =
        RandomString(&rnd, value_size);
  }
  return data;
}

// Scans a whole table of plain keys; returns the entries and the final
// status. Fails unless the keys strictly increase: the map alone would hide
// a wrong order or a repeated entry.
inline KVMap ScanTable(const Table& table, Status* status) {
  KVMap out;
  auto it = table.NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    if (!out.empty()) {
      EXPECT_LT(out.rbegin()->first, it->key());
    }
    out.insert_or_assign(std::string(it->key()), std::string(it->value()));
  }
  *status = it->status();
  return out;
}

inline Footer ReadFooter(const std::string& contents) {
  Footer footer;
  EXPECT_OK(footer.DecodeFrom(std::string_view(contents).substr(
      contents.size() - Footer::kEncodedLength)));
  return footer;
}

// One version of a user key, for tables of internal keys.
struct InternalEntry {
  std::string user_key;
  SequenceNumber sequence;
  ValueType type;
  std::string value;
};

inline InternalEntry PutEntry(std::string key, SequenceNumber seq,
                              std::string value) {
  return {std::move(key), seq, kTypeValue, std::move(value)};
}
inline InternalEntry DeleteEntry(std::string key, SequenceNumber seq) {
  return {std::move(key), seq, kTypeDeletion, ""};
}

// The entries as (internal key, value) pairs in internal-key order.
inline VectorIterator::Entries InternalEntries(
    const InternalKeyComparator& icmp, const std::vector<InternalEntry>& in) {
  VectorIterator::Entries out;
  for (const auto& e : in) {
    out.emplace_back(MakeInternalKey(e.user_key, e.sequence, e.type), e.value);
  }
  std::sort(out.begin(), out.end(), [&](const auto& a, const auto& b) {
    return icmp.Compare(a.first, b.first) < 0;
  });
  return out;
}

// Writes the entries as table `number` of dbname (which must exist) with
// BuildTable and returns its metadata. options.comparator must be an
// InternalKeyComparator.
inline FileMetaData BuildInternalTable(Env* env, const std::string& dbname,
                                       const TableOptions& options,
                                       uint64_t number,
                                       const std::vector<InternalEntry>& in) {
  const auto* icmp =
      static_cast<const InternalKeyComparator*>(options.comparator);
  VectorIterator it(InternalEntries(*icmp, in), Status::OK(), icmp);
  std::optional<FileMetaData> meta;
  EXPECT_OK(BuildTable(*env, dbname, options, &it, FileNumber(number), &meta));
  EXPECT_TRUE(meta.has_value());
  return meta.value_or(FileMetaData{});
}

}  // namespace lsm::test
