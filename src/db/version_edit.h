// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// VersionEdit: one change to the state that the manifest records: the live
// tables, the live logs and the counters (design doc, sections 9.2 and 9.3).
//
// Encoding: a sequence of fields, each a varint32 tag followed by its value:
//   1 comparator name    length-prefixed string
//   2 log number         varint64  (WAL files below it are obsolete)
//   3 next file number   varint64
//   4 last sequence      varint64
//   5 deleted file       varint32 level | varint64 number
//   6 new file           varint32 level | varint64 number | varint64 size |
//                        varint64 entries | lp smallest | lp largest
//   7 new log            varint64 number
//   8 closed log         varint64 number | varint64 size in bytes
//   9 table store id     length-prefixed string, not empty: the tables are
//                        objects of an object store, whose IDENTITY holds
//                        this id (db/table_store.h)
//  10 writer             varint64 epoch (>= 1) | lp id (not empty): the
//                        writer that owns a database in an object store
//                        (db/object_log.h)
//  11 WAL start          varint64 (>= 1): the first WAL object of a database
//                        in an object store whose writes are not in tables
//  12 garbage            varint32 kind | varint64 first | varint64 last |
//                        varint64 since: objects of a database in an object
//                        store that no state needs any more (GarbageEntry)
//  13 origin             varint32 id (>= 1) | lp prefix | lp anchor (not
//                        empty): a database that tables of this clone are
//                        of (Origin)
//  14 external table     varint64 number | varint32 origin (>= 1) |
//                        varint64 number in the origin (ExternalTable)
// Corruption: an unknown tag, a truncated field, a level outside
// [0, kNumLevels), a file number above kMaxFileNumber, a smallest or largest
// key that is not an internal key, or a value of 10 to 14 out of its range.
#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db/builder.h"
#include "format/dbformat.h"
#include "lsm/status.h"

namespace lsm {

// Level 0 (flushes), and six levels that compactions fill
// (docs/OBJECT_STORE.md 9.1). Versions before 0.3 knew two.
inline constexpr int kNumLevels = 7;

// The manifest is a log whose values are edits. One edit may describe all
// tables, each with two keys, so it may be larger than a value of the user: as
// large as the length field of the format allows. It holds no batch records.
inline constexpr EntryLimits kManifestLimits{kMaxKeySize, UINT32_MAX,
                                             /*max_batch_size=*/0};

// The writer of a database in an object store (docs/OBJECT_STORE.md 3.4).
// Each Open takes the database over with the next epoch; the id, random,
// tells this writer's objects from any other's.
struct WriterTag {
  uint64_t epoch = 0;
  std::string id;

  friend bool operator==(const WriterTag& a, const WriterTag& b) {
    return a.epoch == b.epoch && a.id == b.id;
  }
};

// Objects of a diskless database that no state needs any more, since a
// moment: the engine deletes them Options::object_gc_delay_ms later
// (docs/OBJECT_STORE.md 8.1). Every manifest records the whole list, so a
// writer that takes the database over deletes what the one before it could
// not.
enum class GarbageKind : uint32_t {
  kTable = 1,     // table `first` (== last)
  kManifest = 2,  // manifest `first` (== last)
  kWal = 3,       // the WAL objects in [first, last] that hold writes
};
inline constexpr uint32_t kMaxGarbageKind = 3;

struct GarbageEntry {
  GarbageKind kind = GarbageKind::kTable;
  uint64_t first = 0;
  uint64_t last = 0;
  uint64_t since_ms = 0;  // milliseconds since the Unix epoch (UTC)

  friend bool operator==(const GarbageEntry&, const GarbageEntry&) = default;
};

// A clone (docs/OBJECT_STORE.md 8.4) starts with the tables of a checkpoint
// of another database, its origin, and reads them where they are. The
// checkpoint `anchor` of the origin, which the clone made, keeps them there
// until the clone deletes it.
struct Origin {
  uint32_t id = 0;  // >= 1; never used again for another one
  std::string prefix;
  std::string anchor;

  friend bool operator==(const Origin&, const Origin&) = default;
};

// A table of a clone that is table `origin_number` of origin `origin`.
struct ExternalTable {
  FileNumber number;
  uint32_t origin = 0;
  FileNumber origin_number;

  friend bool operator==(const ExternalTable&, const ExternalTable&) = default;
};

class VersionEdit {
 public:
  std::optional<std::string> comparator_name;
  // Present in every snapshot of a database whose tables are in an object
  // store (db/table_store.h).
  std::optional<std::string> table_store_id;
  // Present in every manifest of a database that lives in an object store
  // (db/object_log.h), and only there.
  std::optional<WriterTag> writer;
  std::optional<uint64_t> wal_start;
  std::optional<FileNumber> log_number;
  std::optional<FileNumber> next_file_number;
  std::optional<SequenceNumber> last_sequence;
  std::set<std::pair<int, FileNumber>> deleted_files;
  std::vector<std::pair<int, FileMetaData>> new_files;
  // A log is recorded when its file exists, before any record goes into it,
  // and again, with its final size, when the next log takes over.
  std::vector<FileNumber> new_logs;
  std::vector<std::pair<FileNumber, uint64_t>> closed_logs;
  // In the manifests of a diskless database: its whole list of garbage.
  std::vector<GarbageEntry> garbage;
  // Of a clone, in each manifest and checkpoint: its origins, and its tables
  // that are theirs.
  std::vector<Origin> origins;
  std::vector<ExternalTable> external_tables;

  void AddFile(int level, FileMetaData meta) {
    new_files.emplace_back(level, std::move(meta));
  }
  void DeleteFile(int level, FileNumber number) {
    deleted_files.emplace(level, number);
  }

  // Appends the encoding to *dst.
  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(std::string_view input);
};

}  // namespace lsm
