// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Versions: the set of live SSTables, and the manifest that persists it.
//
//  * A TableFile is one open SSTable with its metadata. It is shared by
//    every Version (and every engine iterator) that contains it; once it is
//    obsolete (compacted away) its file is deleted when the last reference
//    is dropped (design doc, section 5.2).
//  * A Version is an immutable snapshot of the live files: Level 0 newest
//    first (files may overlap), the levels below sorted by key (no overlaps).
//  * VersionSet owns the current Version, the list of live logs, the counters
//    that must survive a restart (next file number, last sequence, log
//    number) and the manifest. Every change goes through LogAndApply, which
//    appends a VersionEdit to the manifest, syncs it and only then installs
//    the new Version. Not thread-safe: the engine calls it under its mutex.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cache/file_cache.h"
#include "cache/lru_cache.h"
#include "db/builder.h"
#include "db/table_store.h"
#include "db/version_edit.h"
#include "format/dbformat.h"
#include "lsm/env.h"
#include "lsm/options.h"
#include "lsm/status.h"
#include "sstable/table.h"
#include "wal/log_writer.h"

namespace lsm {

// What all tables of one database are read with. Shared: the engine owns it
// together with every iterator that reads those tables, so an iterator keeps
// working after the engine is gone.
struct ReadResources {
  // env is the resolved environment of the options. dbname, the directory of
  // the database, is needed with an object store only. A diskless database
  // (db/object_log.h) writes its tables into memory instead of env.
  ReadResources(const Options& options, Env* env,
                const std::string& dbname = {}, bool diskless = false);

  const InternalKeyComparator icmp;
  // Of a diskless database: the in-memory Env that holds each table while it
  // is written and checked, before it is uploaded. Null otherwise.
  const std::unique_ptr<Env> scratch_env;
  // Of a clone: where its tables of other databases are. Set by VersionSet
  // before it opens them.
  const std::unique_ptr<ExternalTableKeys> external_keys;
  // With an object store, the Env that keeps the tables in it
  // (db/table_store.h); null otherwise. Owned here because the tables, and
  // the iterators reading them, use it as long as they live.
  const std::unique_ptr<Env> table_store_env;
  // The Env of every file of the database: table_store_env, or the env given.
  Env* const env;
  const std::unique_ptr<LRUCache> block_cache;  // null: blocks are not cached
  const std::shared_ptr<FileCache> file_cache;
};

class TableFile {
 public:
  // Opens table `meta.number` of dbname. Corruption if the file is missing,
  // has another size than meta says, or is not a table.
  //
  // In an object store that costs one request: a read of the end of the
  // table, sized so that it covers the filter and the index
  // (TableTailSize). With index (of the table as it was checked before its
  // upload) it costs none, and trusts the upload; a missing or damaged object
  // then shows up at the first read of a block.
  static Status Open(Env* env, const std::string& dbname,
                     const TableOptions& options,
                     const ReadResources& resources, const FileMetaData& meta,
                     std::shared_ptr<TableFile>* out,
                     const TableIndex* index = nullptr);

  TableFile(const TableFile&) = delete;
  TableFile& operator=(const TableFile&) = delete;
  // Deletes the file if MarkObsolete() was called.
  ~TableFile();

  const FileMetaData& meta() const { return meta_; }
  const Table& table() const { return *table_; }
  std::string_view smallest_user_key() const {
    return ExtractUserKey(meta_.smallest);
  }
  std::string_view largest_user_key() const {
    return ExtractUserKey(meta_.largest);
  }
  void MarkObsolete() { obsolete_.store(true, std::memory_order_release); }

 private:
  TableFile(Env* env, std::string fname, FileMetaData meta,
            std::shared_ptr<Table> table)
      : env_(env),
        fname_(std::move(fname)),
        meta_(std::move(meta)),
        table_(std::move(table)) {}

  Env* const env_;
  const std::string fname_;
  const FileMetaData meta_;
  std::shared_ptr<Table> table_;
  std::atomic<bool> obsolete_{false};
};

// How many bytes at the end of a table in an object store to read when it is
// opened: an estimate, from above, of its filter, index and footer, within
// [kMinTableTail, kMaxTableTail] and at most the whole table.
inline constexpr size_t kMinTableTail = size_t{64} << 10;
inline constexpr size_t kMaxTableTail = size_t{4} << 20;
size_t TableTailSize(const TableOptions& options, const FileMetaData& meta);

struct Version {
  // files[0]: Level 0, newest (largest file number) first.
  // The levels below: sorted by smallest key, key ranges disjoint. Of a user
  // key, a level has older versions only than the levels above it.
  std::vector<std::shared_ptr<TableFile>> files[kNumLevels];

  size_t NumFiles(int level) const { return files[level].size(); }

  // Point lookup in the tables, newest data first. *result is kFound,
  // kDeleted or kNotPresent; the status reports I/O errors and corruption.
  Status Get(const LookupKey& key, const Comparator* user_comparator,
             std::string* value, LookupResult* result) const;

  // OK if the levels below 0 are sorted and disjoint and each file's key
  // range is ordered; Corruption naming the problem otherwise (a global invariant
  // checked by tests after every change).
  Status CheckInvariants(const Comparator* user_comparator) const;
};

// Point lookup of one table holding internal keys.
Status TableGet(const Table& table, const LookupKey& key,
                const Comparator* user_comparator, std::string* value,
                LookupResult* result);

// The WAL files that the manifest names and that are not obsolete, with the
// final size of each closed one. Every log but the newest is closed.
using LiveLogs = std::map<FileNumber, std::optional<uint64_t>>;

class VersionSet {
 public:
  // diskless: the manifests are objects of options.object_store
  // (db/object_log.h), and dbname names no directory.
  VersionSet(std::string dbname, Env* env, const Options& options,
             std::shared_ptr<const ReadResources> resources,
             bool diskless = false);
  VersionSet(const VersionSet&) = delete;
  VersionSet& operator=(const VersionSet&) = delete;

  // Initializes an empty database: writes MANIFEST-000001 and CURRENT. With
  // an object store the manifest records a new id for it; Recover then
  // claims the prefix (db/table_store.h).
  Status CreateNew();
  // Reads CURRENT and the manifest it names, and opens every live table.
  // Corruption for a damaged manifest or a missing table; InvalidArgument if
  // the database was created with another comparator, keeps its tables
  // elsewhere than the options say (on the disk or in an object store), or
  // if the prefix belongs to another database. The prefix is checked, and
  // claimed by a new database, before any table is opened. The caller checks
  // the logs against live_logs().
  Status Recover();

  // The same for a diskless database: takes it over. Reads its newest
  // manifest, or creates the database (as the two options allow), and writes
  // the next manifest, with the same state and the next epoch, in kIfAbsent
  // mode; written first, it makes this writer the owner. Then claims the
  // prefix and opens every table, as Recover does. A writer that loses the
  // race for a number reads the newer manifest and tries again; of writers
  // that open the database at once, each succeeds in turn, and the last one
  // owns it. Errors as for Recover, and InvalidArgument for a database that
  // exists, or does not, against the two options, or a prefix that belongs to
  // a database whose manifest is in a directory. The manifest written stays
  // also if the database then fails to open.
  Status TakeOver(bool create_if_missing, bool error_if_exists);

  // Of a read-only replica of a diskless database: makes snapshot (a
  // manifest, or a checkpoint) the current state. Writes nothing and claims
  // nothing; keeps open the tables that it shares with the current state.
  // Corruption for a state that does not hold together or names a missing
  // or damaged table, InvalidArgument for another comparator; nothing
  // changes then.
  Status Follow(const VersionEdit& snapshot);

  // Sets the counters in *edit, applies it to the current Version, writes
  // it to the manifest (starting a new manifest with a full snapshot first,
  // if none is open yet) and installs the result. On failure nothing changes
  // in memory, but the edit may have reached the disk. InvalidArgument for an
  // edit that does not fit the current state.
  //
  // A diskless database writes the whole new state as the next manifest
  // object instead. Fenced if another writer has written that number: it
  // has taken the database over.
  //
  // indexes: of new tables that were just written and checked. In an object
  // store they are not read back to be opened.
  Status LogAndApply(VersionEdit* edit, const TableIndexes& indexes = {});

  std::shared_ptr<const Version> current() const { return current_; }
  const TableOptions& table_options() const { return table_options_; }

  FileNumber NewFileNumber() { return FileNumber(next_file_number_++); }
  // Makes sure later numbers are above n (numbers are never reused).
  void MarkFileNumberUsed(FileNumber n) {
    if (next_file_number_ <= n.value) {
      next_file_number_ = n.value + 1;
    }
  }
  SequenceNumber last_sequence() const { return last_sequence_; }
  void SetLastSequence(SequenceNumber s) { last_sequence_ = s; }
  FileNumber log_number() const { return log_number_; }
  const LiveLogs& live_logs() const { return live_logs_; }
  FileNumber manifest_number() const { return manifest_number_; }

  // --- A diskless database, once taken over -------------------------------
  // This writer: its epoch and id.
  const WriterTag& writer() const { return writer_; }
  // The first WAL object whose writes are not in tables.
  uint64_t wal_start() const { return wal_start_; }
  // The number of the last manifest that this writer wrote.
  uint64_t object_manifest() const { return object_manifest_; }

  // The garbage of the database (GarbageEntry), which every manifest
  // records. A manifest that this writer writes adds what it makes garbage:
  // the manifest before it, the tables that the edit deletes, and the WAL
  // objects below a new WAL start. TakeOver adds the manifests it lists.
  //
  // Those entries stay unconfirmed until ConfirmGarbage: a writer that has
  // taken the database over may have deleted the manifest that this one
  // replaced, which let this one's next manifest in where no writer reads
  // it. Then the state that it records is not the database's, and neither is
  // its garbage. garbage() holds the confirmed entries only, the ones that
  // the engine may delete.
  const std::vector<GarbageEntry>& garbage() const { return garbage_; }
  void SetGarbage(std::vector<GarbageEntry> garbage) {
    garbage_ = std::move(garbage);
  }
  void AddGarbage(const GarbageEntry& entry) { garbage_.push_back(entry); }
  // Call once CheckNoNewerManifest found no manifest after number `manifest`
  // of this writer: it and those before it are part of the database's
  // history. The garbage of a later one, which another thread wrote during
  // that check, stays unconfirmed.
  void ConfirmGarbage(uint64_t manifest);
  // The garbage entries of these tables start their delay again at now_ms,
  // confirmed or not: a checkpoint kept them, and a replica may read them
  // until the delay passes.
  void RenewTableGarbage(const std::set<uint64_t>& tables, uint64_t now_ms);

  // The state of a checkpoint (db/checkpoint.h): the current one, without
  // garbage, whose last sequence is the last write below the WAL start, so
  // that its tables hold every write up to it.
  VersionEdit CheckpointState() const;

  // --- A clone (docs/OBJECT_STORE.md 8.4) ---------------------------------
  // Its origins, by id, and its tables that are theirs: the live ones, and
  // those that the garbage still names.
  const std::map<uint32_t, Origin>& origins() const { return origins_; }
  bool IsExternal(uint64_t number) const {
    return external_.count(FileNumber(number)) > 0;
  }
  // Whether a table that the clone records is of origin `id`.
  bool OriginUsed(uint32_t id) const;
  // The table is neither live nor garbage any more; the origin is
  // released. The next manifest records it.
  void ForgetExternalTable(FileNumber number) { external_.erase(number); }
  void DropOrigin(uint32_t id) { origins_.erase(id); }

 private:
  // What the records of a manifest add up to.
  struct ManifestState {
    std::optional<FileNumber> log_number;
    std::optional<FileNumber> next_file_number;
    std::optional<SequenceNumber> last_sequence;
    std::map<FileNumber, FileMetaData> files[kNumLevels];
    LiveLogs logs;
    std::optional<std::string> table_store_id;
    std::optional<WriterTag> writer;
    std::optional<uint64_t> wal_start;
    bool has_garbage = false;            // only a diskless database has garbage
    std::map<uint32_t, Origin> origins;  // of a clone
    std::map<FileNumber, ExternalTable> external;  // of a clone
  };
  Status ReadCurrentFile(FileNumber* manifest_number) const;
  // Messages of Corruption do not name the file; the caller does.
  Status ReadManifest(const std::string& fname, ManifestState* state) const;
  Status ApplyEdit(const VersionEdit& edit, ManifestState* state) const;
  // Corruption if a field is missing, or one of the other kind of database.
  Status CheckComplete(const ManifestState& state) const;
  // Checks the tables (CheckTableStore), opens them, and makes the state
  // the current one.
  Status Install(ManifestState* state);
  // A new diskless database may not take a prefix that has an IDENTITY:
  // InvalidArgument.
  Status CheckPrefixIsFree() const;
  // Checks that the tables are where the options look for them, and claims
  // the prefix of the object store for the database.
  Status CheckTableStore(const ManifestState& state);
  // Of a clone: makes the external tables of state readable where they are
  // (ReadResources::external_keys), before they are opened.
  void UseExternalTables(const ManifestState& state);
  // Opens tables and adds each to its level of *v (unsorted): those in an
  // object store up to kMaxParallelOpens at a time, on threads of its own.
  // On failure returns the error of the first table, in the order given, that
  // could not be opened.
  struct TableToOpen {
    int level;
    const FileMetaData* meta;
  };
  Status AddTables(const std::vector<TableToOpen>& tables,
                   const TableIndexes& indexes, Version* v) const;
  // Sorts the levels of a Version that AddTable filled and checks it.
  Status FinishVersion(Version* v) const;
  // Builds the Version that results from applying edit to base.
  Status Apply(const Version& base, const VersionEdit& edit,
               const TableIndexes& indexes,
               std::shared_ptr<Version>* result) const;
  Status StartNewManifest();
  Status WriteCurrentFile(FileNumber manifest_number);
  // The whole state with v as its Version, and, of a diskless database, the
  // garbage, with `added` after the entries known so far.
  VersionEdit Snapshot(const Version& v, FileNumber log_number,
                       uint64_t wal_start,
                       const std::vector<GarbageEntry>& added = {}) const;
  // LogAndApply of a diskless database.
  Status WriteManifestObject(VersionEdit* edit, std::shared_ptr<Version> v);

  const std::string dbname_;
  Env* const env_;
  const std::shared_ptr<const ReadResources> resources_;
  const InternalKeyComparator& icmp_;  // of resources_
  const TableOptions table_options_;
  ObjectStore* const object_store_;  // of the options
  const std::string object_prefix_;
  const bool diskless_;
  std::optional<std::string> table_store_id_;  // once recovered

  // Diskless only.
  WriterTag writer_;
  uint64_t wal_start_ = 0;
  // The last write below the WAL start, which every manifest records as its
  // last sequence: a replay numbers the writes from the WAL start on after
  // it, as the writer did.
  SequenceNumber wal_start_sequence_ = 0;
  uint64_t object_manifest_ = 0;
  std::vector<GarbageEntry> garbage_;
  // By the number of the manifest that made it garbage, ascending.
  std::vector<std::pair<uint64_t, GarbageEntry>> unconfirmed_garbage_;
  std::map<uint32_t, Origin> origins_;
  std::map<FileNumber, ExternalTable> external_;

  std::shared_ptr<const Version> current_;
  uint64_t next_file_number_ = 2;
  SequenceNumber last_sequence_ = 0;
  FileNumber log_number_;
  LiveLogs live_logs_;
  FileNumber manifest_number_;
  std::unique_ptr<WritableFile> manifest_file_;
  std::unique_ptr<wal::Writer> manifest_log_;
};

}  // namespace lsm
