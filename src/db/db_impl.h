// DBImpl: the StorageEngine implementation (design doc, sections 2.3, 3).
//
// Write path (3.1): under mutex_, assign the next sequence numbers (one for
// each write of a batch), append one record to the WAL, insert the writes
// into the MemTable, then publish the last sequence number: a reader sees
// the whole record or nothing of it.
// When the MemTable is full it becomes immutable, a new MemTable and a new
// WAL file are started, and the background thread flushes it into a
// Level-0 table. When Level 0 holds level0_compaction_trigger tables the
// background thread compacts Level 0 into Level 1.
//
// Read path (3.2): pin a SuperVersion (MemTable, immutable MemTable,
// Version), then take the last published sequence number, then search
// MemTable, immutable MemTable and tables, newest first. Neither step takes
// a lock (PinSnapshot).
//
// Recovery (Open): read the manifest, replay every WAL file it does not
// cover into Level-0 tables (recovery.h), record them in a new manifest, and
// only then delete the old WAL files.
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "db/version_set.h"
#include "format/dbformat.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "memtable/memtable.h"
#include "util/lock_free_ptr.h"
#include "wal/log_writer.h"

namespace lsm {

// Checks the options alone (InvalidArgument names the first bad one).
Status ValidateOptions(const Options& options);

class DBImpl final : public StorageEngine {
 public:
  DBImpl(const Options& options, std::string dbname);
  ~DBImpl() override;

  // Called once by StorageEngine::Open.
  Status Recover();

  Status Put(std::string_view key, std::string_view value) override;
  Status Delete(std::string_view key) override;
  Status Write(const WriteBatch& batch) override;
  Status Get(std::string_view key, std::string* value) override;
  std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                 std::string_view end_key) override;
  std::unique_ptr<Iterator> NewIterator() override;
  Status Sync() override;
  Status Close() override;
  Status FlushMemTable() override;
  Status CompactAll() override;
  EngineStats GetStats() override;
  Status CheckInvariants() override;

 private:
  // What readers pin: replaced, never modified. An iterator keeps it, and
  // with it everything the iterator reads, also after the engine is gone.
  struct SuperVersion {
    std::shared_ptr<const ReadResources> resources;  // destroyed last
    std::shared_ptr<MemTable> mem;
    std::shared_ptr<MemTable> imm;  // may be null
    std::shared_ptr<const Version> version;
  };
  struct Snapshot {
    std::shared_ptr<const SuperVersion> sv;
    SequenceNumber sequence;
  };
  // User keys [start, end).
  struct KeyRange {
    std::string_view start;
    std::string_view end;
  };

  // --- Open ---------------------------------------------------------------
  // Whether the directory holds a database, i.e. a CURRENT file. Corruption
  // if CURRENT is missing although there are logs or tables in the
  // directory. Only the directory counts: tables in an object store under
  // the prefix of another database make Recover fail, with a clearer error.
  Status FindDatabase(bool* exists) const;
  // Creates the directory if needed, locks it, and creates an empty database
  // if there is none, as the options allow.
  Status PrepareDirectory();
  // Starts the first log and the first manifest of this session.
  Status StartSession(const std::vector<FileMetaData>& replayed_tables);

  // --- Writes ---------------------------------------------------------------
  Status WriteOne(ValueType type, std::string_view key, std::string_view value);
  // Takes mutex_ and makes room; then appends a WAL record with log_record(),
  // adds `count` writes to the MemTable with insert(first sequence number)
  // and publishes them. An error of either step stops all writes.
  template <typename LogRecord, typename Insert>
  Status WriteRecord(uint64_t count, const LogRecord& log_record,
                     const Insert& insert);
  // REQUIRES: mutex_ held (through lock). Makes room in the MemTable,
  // switching to a new one (and a new WAL) if it is full; waits while the
  // previous MemTable is still being flushed or Level 0 is too large.
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& lock, bool force);
  // REQUIRES: mutex_ held. Starts a new WAL file and MemTable.
  Status SwitchMemTable();
  // Creates WAL file `number`; on failure nothing is left of it.
  Status CreateLogFile(FileNumber number, std::unique_ptr<WritableFile>* file);
  // Makes file the log that the next writes go to.
  void UseLogFile(FileNumber number, std::unique_ptr<WritableFile> file);
  // REQUIRES: mutex_ held. Keeps the first error, which stops all writes and
  // background work, and wakes every thread that waits for such work.
  void SetBackgroundError(const Status& s);
  // REQUIRES: mutex_ held. Records that every write up to seq is complete.
  void PublishSequence(SequenceNumber seq);

  // --- Reads ----------------------------------------------------------------
  void InstallSuperVersion();  // REQUIRES: mutex_ held
  Snapshot PinSnapshot() const;
  // All entries of the pinned sources; with a range, at least those in it.
  std::unique_ptr<Iterator> NewInternalIterator(const SuperVersion& sv,
                                                const KeyRange* range) const;

  // --- Background work ------------------------------------------------------
  void BackgroundThread();
  bool HasBackgroundWork() const;  // REQUIRES: mutex_ held
  // REQUIRES: mutex_ held; released while the files are written.
  void BackgroundFlush(std::unique_lock<std::mutex>& lock);
  void BackgroundCompaction(std::unique_lock<std::mutex>& lock);
  // Compacts Level 0 into Level 1 if it reached the trigger (with force: if
  // it holds any file). REQUIRES: mutex_ held; released while it runs.
  void CompactLevel0(std::unique_lock<std::mutex>& lock, bool force);
  // Deletes WAL files below the log number and manifests other than the
  // live one; at_open also deletes temporary files and tables that are not
  // live (leftovers of a crash). REQUIRES: mutex_ held.
  void RemoveObsoleteFiles(bool at_open);

  const std::string dbname_;
  const Options options_;  // env resolved
  const std::shared_ptr<const ReadResources> resources_;
  // Of every file: options_.env, or the Env that keeps the tables in the
  // object store (resources_->env).
  Env* const env_;
  std::unique_ptr<FileLock> db_lock_;

  std::mutex mutex_;
  std::condition_variable bg_cv_;  // background work to do, or done
  std::unique_ptr<VersionSet> versions_;
  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;
  std::unique_ptr<WritableFile> log_file_;
  std::unique_ptr<wal::Writer> log_;
  FileNumber log_number_;
  Status bg_error_;  // the first one; set only by SetBackgroundError
  bool shutting_down_ = false;
  // CompactAll requests: request n is done once manual_done_ >= n. A flag
  // would be cleared when the compaction starts, while it still runs with
  // the mutex released.
  uint64_t manual_requested_ = 0;
  uint64_t manual_done_ = 0;
  EngineStats stats_;
  std::atomic<bool> closed_{false};

  // Last sequence number whose write is complete; readers snapshot it.
  std::atomic<SequenceNumber> visible_sequence_{0};
  LockFreeSharedPtr<const SuperVersion> sv_;  // stored under mutex_

  std::thread bg_thread_;
};

}  // namespace lsm
