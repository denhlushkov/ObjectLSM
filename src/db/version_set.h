// Versions: the set of live SSTables, and the manifest that persists it.
//
//  * A TableFile is one open SSTable with its metadata. It is shared by
//    every Version (and every engine iterator) that contains it; once it is
//    obsolete (compacted away) its file is deleted when the last reference
//    is dropped (design doc, section 5.2).
//  * A Version is an immutable snapshot of the live files: Level 0 newest
//    first (files may overlap), Level 1 sorted by key (no overlaps).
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
#include <string>
#include <vector>

#include "cache/file_cache.h"
#include "cache/lru_cache.h"
#include "db/builder.h"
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
  // the database, is needed with an object store only.
  ReadResources(const Options& options, Env* env,
                const std::string& dbname = {});

  const InternalKeyComparator icmp;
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
  static Status Open(Env* env, const std::string& dbname,
                     const TableOptions& options,
                     const ReadResources& resources, const FileMetaData& meta,
                     std::shared_ptr<TableFile>* out);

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

struct Version {
  // files[0]: Level 0, newest (largest file number) first.
  // files[1]: Level 1, sorted by smallest key, key ranges disjoint.
  std::vector<std::shared_ptr<TableFile>> files[kNumLevels];

  size_t NumFiles(int level) const { return files[level].size(); }

  // Point lookup in the tables, newest data first. *result is kFound,
  // kDeleted or kNotPresent; the status reports I/O errors and corruption.
  Status Get(const LookupKey& key, const Comparator* user_comparator,
             std::string* value, LookupResult* result) const;

  // OK if Level 1 is sorted and disjoint and each file's key range is
  // ordered; Corruption naming the problem otherwise (a global invariant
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
  VersionSet(std::string dbname, Env* env, const Options& options,
             std::shared_ptr<const ReadResources> resources);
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

  // Sets the counters in *edit, applies it to the current Version, writes
  // it to the manifest (starting a new manifest with a full snapshot first,
  // if none is open yet) and installs the result. On failure nothing changes
  // in memory, but the edit may have reached the disk. InvalidArgument for an
  // edit that does not fit the current state.
  Status LogAndApply(VersionEdit* edit);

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

 private:
  // What the records of a manifest add up to.
  struct ManifestState {
    std::optional<FileNumber> log_number;
    std::optional<FileNumber> next_file_number;
    std::optional<SequenceNumber> last_sequence;
    std::map<FileNumber, FileMetaData> files[kNumLevels];
    LiveLogs logs;
    std::optional<std::string> table_store_id;
  };
  Status ReadCurrentFile(FileNumber* manifest_number) const;
  // Messages of Corruption do not name the file; the caller does.
  Status ReadManifest(const std::string& fname, ManifestState* state) const;
  // Checks that the tables are where the options look for them, and claims
  // the prefix of the object store for the database.
  Status CheckTableStore(const ManifestState& state);
  // Opens a table and adds it to a level of *v (unsorted).
  Status AddTable(const FileMetaData& meta, int level, Version* v) const;
  // Sorts the levels of a Version that AddTable filled and checks it.
  Status FinishVersion(Version* v) const;
  // Builds the Version that results from applying edit to base.
  Status Apply(const Version& base, const VersionEdit& edit,
               std::shared_ptr<Version>* result) const;
  Status StartNewManifest();
  Status WriteCurrentFile(FileNumber manifest_number);

  const std::string dbname_;
  Env* const env_;
  const std::shared_ptr<const ReadResources> resources_;
  const InternalKeyComparator& icmp_;  // of resources_
  const TableOptions table_options_;
  ObjectStore* const object_store_;  // of the options
  const std::string object_prefix_;
  std::optional<std::string> table_store_id_;  // once recovered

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
