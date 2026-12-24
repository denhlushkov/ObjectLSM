// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The manifest record decoder on arbitrary bytes.
//
// Oracle: DecodeFrom returns OK or Corruption; a decoded edit holds only
// levels in range, file keys with room for the tag, and fields of a
// database in an object store (writer, WAL start, garbage, origins and
// their tables) within the ranges of version_edit.h; and encoding a
// decoded edit gives bytes that decode to the same edit (encode, decode
// and encode again yield identical bytes).
#include <string>
#include <vector>

#include "db/version_edit.h"
#include "fuzz_util.h"

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  VersionEdit edit;
  edit.comparator_name = "lsm.BytewiseComparator";
  edit.log_number = FileNumber(12);
  edit.next_file_number = FileNumber(300);
  edit.last_sequence = 1u << 20;
  edit.DeleteFile(0, FileNumber(4));
  edit.DeleteFile(1, FileNumber(5));
  FileMetaData meta;
  meta.number = FileNumber(7);
  meta.file_size = 4096;
  meta.num_entries = 10;
  meta.smallest = MakeInternalKey("a", 3, kTypeValue);
  meta.largest = MakeInternalKey("z", 9, kTypeDeletion);
  edit.AddFile(1, meta);
  std::string full;
  edit.EncodeTo(&full);
  VersionEdit counters;
  counters.log_number = FileNumber(3);
  std::string small;
  counters.EncodeTo(&small);
  // The fields of a database in an object store (tags 9 to 14).
  VersionEdit objects;
  objects.table_store_id = "0123456789abcdef";
  objects.writer = WriterTag{3, "writer"};
  objects.wal_start = 17;
  objects.garbage = {{GarbageKind::kTable, 8, 8, 1000},
                     {GarbageKind::kManifest, 4, 4, 2000},
                     {GarbageKind::kWal, 2, 9, 3000}};
  objects.origins = {{1, "source/", "clone-ab"}, {2, "", "clone-cd"}};
  objects.external_tables = {{FileNumber(2), 1, FileNumber(40)},
                             {FileNumber(3), 2, FileNumber(41)}};
  std::string object_fields;
  objects.EncodeTo(&object_fields);
  return {"", full, small, object_fields};
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  VersionEdit edit;
  const Status s = edit.DecodeFrom(
      std::string_view(reinterpret_cast<const char*>(data), size));
  if (!s.ok()) {
    FUZZ_CHECK(s.is_corruption());
    return 0;
  }
  for (const auto& [level, number] : edit.deleted_files) {
    FUZZ_CHECK(level >= 0 && level < kNumLevels);
  }
  for (const auto& [level, meta] : edit.new_files) {
    FUZZ_CHECK(level >= 0 && level < kNumLevels);
    FUZZ_CHECK(meta.smallest.size() >= kTagSize);
    FUZZ_CHECK(meta.largest.size() >= kTagSize);
  }
  if (edit.writer) {
    FUZZ_CHECK(edit.writer->epoch >= 1 && !edit.writer->id.empty());
  }
  FUZZ_CHECK(!edit.wal_start || *edit.wal_start >= 1);
  for (const GarbageEntry& entry : edit.garbage) {
    const auto kind = static_cast<uint32_t>(entry.kind);
    FUZZ_CHECK(kind >= 1 && kind <= kMaxGarbageKind);
    FUZZ_CHECK(entry.first <= entry.last);
    FUZZ_CHECK(entry.kind == GarbageKind::kWal || entry.first == entry.last);
  }
  for (const Origin& origin : edit.origins) {
    FUZZ_CHECK(origin.id >= 1 && !origin.anchor.empty());
  }
  for (const ExternalTable& table : edit.external_tables) {
    FUZZ_CHECK(table.origin >= 1);
  }
  std::string encoded;
  edit.EncodeTo(&encoded);
  VersionEdit again;
  FUZZ_CHECK(again.DecodeFrom(encoded).ok());
  std::string reencoded;
  again.EncodeTo(&reencoded);
  FUZZ_CHECK(reencoded == encoded);
  return 0;
}
