// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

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
//
// A diskless database (an empty path with an object store; db/object_log.h)
// has no directory. Open takes it over (VersionSet::TakeOver), replays its
// WAL objects and fences them (ReplayWalObjects). A write appends its record
// to a group in memory; the WAL thread uploads the group as the next WAL
// object, at most once per wal_upload_interval_ms, or at once when a switch
// of the MemTable, Sync or Close waits for it. With sync_wal a write returns,
// and becomes visible, once its group is uploaded. A switch of the MemTable
// seals the group: it gets its id and waits for its upload in a queue, and
// the writes of the next MemTable go to a new group. So the flush of a
// MemTable makes the WAL objects before the next one's first obsolete,
// whether they are uploaded by then or not.
//
// Garbage (VersionSet::garbage): what no state needs any more is deleted by
// the garbage thread, object_gc_delay_ms after it became garbage, outside
// the mutex. A table that a read of this process still uses waits for it
// (held_tables_), and one that a checkpoint names waits for the checkpoint's
// deletion (checkpoints_); WAL objects wait for the uploads below them; a
// fenced writer deletes nothing.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "compaction/compaction.h"
#include "db/version_set.h"
#include "format/dbformat.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "memtable/memtable.h"
#include "util/lock_free_ptr.h"
#include "wal/log_writer.h"

namespace lsm {

struct ReplayResult;  // db/recovery.h

// Checks the options alone (InvalidArgument names the first bad one).
Status ValidateOptions(const Options& options);

// How often a diskless writer that keeps tables for checkpoints lists them,
// to find the ones deleted elsewhere: object_gc_delay_ms, from 1 to 60 s.
std::chrono::milliseconds CheckpointRelistInterval(const Options& options);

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
  Status Refresh() override;
  Status CreateCheckpoint(const std::string& name) override;
  Status DeleteCheckpoint(const std::string& name) override;
  Status ListCheckpoints(std::vector<std::string>* names) override;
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
  Status StartSession(const ReplayResult& replayed);
  // Recover of a diskless database, up to the threads.
  Status RecoverDiskless(std::unique_lock<std::mutex>& lock);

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
  // REQUIRES: mutex_ held. Starts a new WAL file (of a diskless database: a
  // new group) and MemTable.
  Status SwitchMemTable();
  // REQUIRES: mutex_ held. Makes the WAL file durable, and starts the next.
  Status SwitchLogFile();
  // Creates WAL file `number`; on failure nothing is left of it.
  Status CreateLogFile(FileNumber number, std::unique_ptr<WritableFile>* file);
  // Makes file the log that the next writes go to.
  void UseLogFile(FileNumber number, std::unique_ptr<WritableFile> file);
  // REQUIRES: mutex_ held. Keeps the first error, which stops all writes and
  // background work, and wakes every thread that waits for such work.
  void SetBackgroundError(const Status& s);
  // REQUIRES: mutex_ held. Records that every write up to seq is complete.
  void PublishSequence(SequenceNumber seq);
  // REQUIRES: mutex_ held. Appends a record to the WAL: to the log file, or
  // to the group in memory of a diskless database.
  Status AppendToLog(wal::RecordType type, std::string_view key,
                     std::string_view value);

  // --- The WAL of a diskless database ---------------------------------------
  struct WalGroup {
    uint64_t id;
    std::string log;
    SequenceNumber last;  // its last write
  };
  void WalThread();
  // REQUIRES: mutex_ held. Waits until a group is due for upload: a sealed
  // one at once, the open one after the interval (or at once if someone waits
  // for it or Close asked for it). False once Close asked the thread to stop
  // and every group is uploaded.
  bool WaitForWalGroup(std::unique_lock<std::mutex>& lock);
  // REQUIRES: mutex_ held. Ends the open group, if it has a record: it gets
  // the next id and joins the queue of sealed groups.
  void SealWalGroup();
  // Uploads a group as WAL object id. Fenced if another writer has that id.
  Status UploadWalObject(uint64_t id, const std::string& log) const;
  // REQUIRES: mutex_ held. Waits until every write up to seq is uploaded;
  // with urgent, the WAL thread does not wait for the interval. The error
  // that stopped the writes if one did first.
  Status WaitForWal(std::unique_lock<std::mutex>& lock, SequenceNumber seq,
                    bool urgent);
  // REQUIRES: mutex_ held; released while it lists. After a manifest of this
  // writer: confirms its garbage (VersionSet::ConfirmGarbage) if no other
  // writer has taken the database over. Fenced if one has; OK otherwise,
  // also when the check failed: the garbage waits for a later one then.
  Status ConfirmGarbage(std::unique_lock<std::mutex>& lock);
  // REQUIRES: mutex_ held. At Open: adds to the garbage the tables among
  // table_names (the names of the tables in the store) that the state does
  // not use, and the garbage does not have yet: uploads that no manifest
  // named before a crash.
  void CollectLeftoverTables(const std::vector<std::string>& table_names);
  // REQUIRES: mutex_ held; released while it deletes. Deletes the garbage
  // that is due (object_gc_delay_ms after it became garbage, and no longer
  // used: GarbageEntryUsed). Returns how long until more of it is due, or
  // nothing if no entry waits for time.
  std::optional<std::chrono::milliseconds> CollectGarbage(
      std::unique_lock<std::mutex>& lock);
  // REQUIRES: mutex_ held. False for an entry that names what the state
  // uses: a live table, the last manifest, WAL objects from the WAL start on.
  bool GarbageEntryValid(const GarbageEntry& entry) const;
  // REQUIRES: mutex_ held. Whether this process may still need the objects
  // of the entry: a table that a read uses, WAL objects whose upload may be
  // running.
  bool GarbageEntryUsed(const GarbageEntry& entry);
  // REQUIRES: mutex_ held; released while it deletes. Deletes the objects of
  // the entries, all in one call of the store, and returns the entries of
  // which an error left an object behind.
  std::vector<GarbageEntry> DeleteGarbage(
      std::unique_lock<std::mutex>& lock,
      const std::vector<GarbageEntry>& entries);
  void GarbageThread();

  // --- Checkpoints (db_checkpoint.cc) ---------------------------------------
  // What a writer knows of a checkpoint: the tables that it keeps for it.
  struct KnownCheckpoint {
    std::vector<FileNumber> tables;
    std::set<uint32_t> origins;  // of a clone: those its tables are of
    // Its object names exactly these tables. Otherwise attempts to create
    // it failed without a clear answer, and the tables of each one stay.
    bool confirmed = false;
  };
  // REQUIRES: mutex_ held; released while it reads. Brings checkpoints_ in
  // line with the checkpoint objects: keeps the tables of the ones that it
  // did not know (a writer before this one made them, or a clone copied
  // one), then lets the ones that are gone go (deleted through a replica),
  // but not the attempts that failed: their writes may still arrive. On
  // error nothing changes.
  Status LoadCheckpoints(std::unique_lock<std::mutex>& lock);
  // REQUIRES: mutex_ held. Makes checkpoint what this writer knows of
  // checkpoint `name`; nullopt: it is gone. A table that no checkpoint keeps
  // any more waits object_gc_delay_ms again from now on, if it is garbage.
  void SetCheckpoint(const std::string& name,
                     std::optional<KnownCheckpoint> checkpoint);
  // REQUIRES: mutex_ held. A checkpoint keeps the table.
  bool TableProtected(uint64_t number) const {
    return protected_tables_.count(FileNumber(number)) > 0;
  }
  // Open of a replica of a checkpoint (Options::checkpoint).
  Status OpenCheckpoint();
  // REQUIRES: mutex_ held; released while it deletes. Of a clone: deletes
  // the anchor of each origin that no table that it records and no
  // checkpoint uses any more, and drops the origin. False if a deletion
  // failed.
  bool ReleaseOrigins(std::unique_lock<std::mutex>& lock);
  // REQUIRES: mutex_ held; released while it lists. Of the garbage thread:
  // once in a while, LoadCheckpoints, to let go of the checkpoints that
  // were deleted elsewhere: through a replica, or by a clone that released
  // this database.
  void RelistCheckpoints(std::unique_lock<std::mutex>& lock);

  // --- A read-only replica (db_replica.cc) ----------------------------------
  // Open of a replica: catches up for the first time.
  Status RecoverReplica();
  // REQUIRES: mutex_ held, also while it reads objects (only readers run
  // meanwhile, and they take no lock). Follows the newest manifest, then
  // reads the WAL objects after it. list_wal: lists them, which finds a lost
  // one; else asks for the next ones by key, which costs less.
  Status CatchUp(bool list_wal);
  // Both REQUIRE mutex_ held. *retry: the writer moved on meanwhile (a
  // newer manifest replaced what the replica was reading).
  Status FollowNewestManifest(bool* retry);
  Status FollowWal(bool list, bool* retry);
  // REQUIRES: mutex_ held. Reads WAL object replica_wal_next_ and adds its
  // writes. *found = false, and OK, if it does not exist.
  Status ReadNextWalObject(bool* found);
  void ReplicaThread();
  // REQUIRES: mutex_ held; released while it lists. OK if no manifest is
  // newer than the last one of this writer, Fenced if one is: another writer
  // has taken the database over. Or the error of the listing. *checked (if not
  // null): with OK, the manifest of this writer that was the last one when the
  // listing began. Another thread may have written the next one since.
  Status CheckNoNewerWriter(std::unique_lock<std::mutex>& lock,
                            uint64_t* checked = nullptr);

  // --- Reads ----------------------------------------------------------------
  void InstallSuperVersion();  // REQUIRES: mutex_ held
  Snapshot PinSnapshot() const;
  // All entries of the pinned sources; with a range, at least those in it.
  std::unique_ptr<Iterator> NewInternalIterator(const SuperVersion& sv,
                                                const KeyRange* range) const;

  // --- Background work ------------------------------------------------------
  // One thread flushes, and max_background_compactions threads compact. Each
  // changes the state only through LogAndApply, under mutex_.
  void StartBackgroundThreads();
  void FlushThread();
  void CompactionThread();
  // REQUIRES: mutex_ held; released while the files are written.
  void BackgroundFlush(std::unique_lock<std::mutex>& lock);
  // Runs one compaction (or only moves tables). REQUIRES: mutex_ held, inputs
  // picked from the current Version, and allowed by running_; mutex_ is
  // released while it runs. manual: of CompactAll, which lets others start
  // only while it runs.
  void Compact(std::unique_lock<std::mutex>& lock,
               const CompactionInputs& inputs, bool manual);
  // Serves the CompactAll requests made so far: compacts each level into the
  // next, down to the deepest that holds data. REQUIRES: mutex_ held;
  // released while it runs.
  void ManualCompaction(std::unique_lock<std::mutex>& lock);
  // Deletes WAL files below the log number and manifests other than the
  // live one; at_open also deletes temporary files and tables that are not
  // live (leftovers of a crash). REQUIRES: mutex_ held.
  void RemoveObsoleteFiles(bool at_open);

  // The WAL and the manifests are objects; there is no directory.
  const bool diskless_;
  // The directory; of a diskless database, <object_prefix>sst, where its
  // tables are written in memory before they become the objects of the same
  // names.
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
  bool manual_running_ = false;    // a thread is in ManualCompaction
  bool compactions_held_ = false;  // by it: no other compaction may start
  RunningCompactions running_;
  EngineStats stats_;
  std::atomic<bool> closed_{false};

  // Last sequence number whose write is complete; readers snapshot it.
  std::atomic<SequenceNumber> visible_sequence_{0};
  LockFreeSharedPtr<const SuperVersion> sv_;  // stored under mutex_

  std::thread flush_thread_;
  std::vector<std::thread> compaction_threads_;

  // --- Diskless: the WAL (under mutex_) -------------------------------------
  WriterTag writer_;              // set by Open, then constant
  std::string wal_group_buffer_;  // the log of the open group; empty: none
  std::unique_ptr<WritableFile> wal_group_file_;  // appends to the buffer
  std::unique_ptr<wal::Writer> wal_group_;
  SequenceNumber wal_group_last_ = 0;  // the last write in the open group
  std::deque<WalGroup> wal_sealed_;    // to upload, in this order
  bool wal_stop_ = false;              // Close: upload the rest, then stop
  // Some caller waits for this write: upload without waiting.
  SequenceNumber wal_wanted_ = 0;
  // Every write up to it is in an uploaded WAL object, or in a table.
  SequenceNumber wal_durable_ = 0;
  uint64_t next_wal_id_ = 0;  // the id of the next sealed group
  // The first WAL object that may hold writes of mem_.
  uint64_t mem_wal_start_ = 0;
  SequenceNumber imm_last_sequence_ = 0;  // the last write of imm_
  // Every group below it is uploaded, or failed for good.
  uint64_t wal_uploaded_end_ = 0;
  std::chrono::steady_clock::time_point wal_last_upload_;
  std::condition_variable wal_work_cv_;  // wakes the WAL thread
  std::condition_variable wal_done_cv_;  // a group uploaded, or an error
  std::thread wal_thread_;

  // --- Diskless: garbage (under mutex_) -------------------------------------
  // The tables that compactions of this process dropped, while a read may
  // still use them.
  std::map<FileNumber, std::weak_ptr<TableFile>> held_tables_;
  bool gc_stop_ = false;
  std::condition_variable gc_cv_;  // new garbage, or Close
  std::thread gc_thread_;

  // --- Diskless: checkpoints ------------------------------------------------
  // Serializes CreateCheckpoint and DeleteCheckpoint; taken before mutex_.
  std::mutex checkpoint_mutex_;
  // Under mutex_: the checkpoints that this writer knows of, and how many of
  // them keep each table.
  std::map<std::string, KnownCheckpoint> checkpoints_;
  std::map<FileNumber, int> protected_tables_;
  // Of the garbage thread: when it listed the checkpoints last.
  std::chrono::steady_clock::time_point checkpoints_listed_;

  // --- A read-only replica (under mutex_) -----------------------------------
  const bool read_only_;
  uint64_t replica_manifest_ = 0;  // the manifest that it follows
  // The WAL objects that it has read from the WAL start of that manifest
  // on, whole, by id; and the id of the next one.
  std::map<uint64_t, std::string> replica_wal_;
  uint64_t replica_wal_next_ = 0;
  uint64_t replica_wal_epoch_ = 0;  // of the last WAL object read
  // The MemTable holds part of a WAL object: build it again.
  bool replica_rebuild_ = false;
  bool replica_stop_ = false;
  std::condition_variable replica_cv_;  // Close
  std::thread replica_thread_;
};

}  // namespace lsm
