// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// StorageEngine: the public engine API (design doc, sections 2.1.5 and 5).
//
// Thread safety (design doc 2.3): every method may be called from any
// number of threads at the same time, also while another one calls Close.
// Only the destruction of the engine must come after every call returned.
//  * Put, Delete and Write are serialized by an internal mutex: the writes
//    have one order, the one of the WAL. They wait while the previous
//    MemTable is being flushed or Level 0 is full.
//  * Get, Scan and NewIterator pin the MemTables and the set of tables
//    without a lock, and never wait for a writer, a flush or a compaction to
//    finish. Reads of table files share the block cache and the cache of open
//    files: they take short locks there, under which no file is read or
//    written, and wait for another read if max_open_files reads run at once.
//  * One background thread flushes MemTables and runs compactions.
//
// A read sees the state of one moment between its call and its return: the
// writes up to that moment, all of them and no other.
//
// Lifetime: an iterator may outlive Close and the engine; it keeps what it
// reads. Once the database is opened again, the new engine may delete tables
// that an old iterator still needs, and the iterator can then end with an
// error. The Env and the Comparator of the options must outlive the engine
// and its iterators.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/iterator.h"
#include "lsm/options.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"

namespace lsm {

struct EngineStats {
  size_t level0_files = 0;
  size_t level1_files = 0;
  // Of every level from 0 on, the empty ones too.
  struct Level {
    size_t files = 0;
    uint64_t bytes = 0;
  };
  std::vector<Level> levels;
  uint64_t last_sequence = 0;
  uint64_t flushes = 0;
  uint64_t compactions = 0;
  uint64_t compaction_entries_dropped = 0;
  // Tables that went into the next level as they were: they overlapped
  // nothing there. From Level 0 only with an object store.
  uint64_t compaction_tables_moved = 0;
  // Bytes of the tables that flushes wrote, and that compactions read and
  // wrote. (flush + compaction bytes written) / flush bytes written is the
  // write amplification.
  uint64_t flush_bytes_written = 0;
  uint64_t compaction_bytes_read = 0;
  uint64_t compaction_bytes_written = 0;
};

class StorageEngine {
 public:
  // Opens (and with options.create_if_missing creates) the database in
  // directory db_path, replaying the WAL files of the last session. With an
  // empty path and options.object_store the database has no directory (a
  // diskless database, lsm/options.h): Open takes it over from the writer
  // that had it open, if any, which fails with Fenced from then on. On
  // success *db holds the engine; otherwise it is null, and the status is
  //  * InvalidArgument: an empty path without an object store, options out
  //    of range, a database created with another comparator, or one that
  //    exists or does not exist against create_if_missing and
  //    error_if_exists;
  //  * IOError: the database is open already (in its directory), or a call
  //    of the file system or the object store failed;
  //  * Fenced: another writer took the diskless database over meanwhile;
  //  * Corruption: a file or an object of the database is missing (CURRENT,
  //    the manifest, a table or a WAL), or damaged. No file is changed then;
  //    a diskless database gets only the manifest that claims it. Blocks of
  //    the tables are checked when they are read, so damage there is
  //    reported by the read. The end of the newest WAL file may be cut off:
  //    that is what a crash during a write leaves, and only that write is
  //    lost;
  //  * NotSupported: a file was written by a newer version.
  // Files that the engine did not write are ignored and kept, whatever their
  // names.
  static Status Open(const std::string& db_path, const Options& options,
                     std::unique_ptr<StorageEngine>* db);

  // Creates a diskless database at options.object_prefix whose state is
  // checkpoint `checkpoint` of the diskless database at source_prefix, in
  // the same object store, without copying a table (docs/OBJECT_STORE.md
  // 8.4); Open it then, as any other. The clone reads those tables where
  // they are, and writes its own under its prefix. The checkpoint
  // clone-<its id> of the source keeps them for it, until neither its state
  // nor a checkpoint of its own uses one of them: then it deletes it. A
  // clone of a clone does the same in each database that its tables are of.
  //  * InvalidArgument: options without an object store, or bad ones; a bad
  //    name; no such checkpoint, also one deleted while it is cloned;
  //    another comparator; a prefix that holds a database, or is the
  //    source's;
  //  * Corruption: a damaged checkpoint;
  //  * errors of the store. The checkpoint clone-<id> may stay in the source
  //    then, as after a crash; DeleteCheckpoint drops it.
  static Status CloneCheckpoint(const Options& options,
                                const std::string& source_prefix,
                                const std::string& checkpoint);

  StorageEngine() = default;
  StorageEngine(const StorageEngine&) = delete;
  StorageEngine& operator=(const StorageEngine&) = delete;
  // Calls Close().
  virtual ~StorageEngine() = default;

  // InvalidArgument for a key above kMaxKeySize or a value above
  // kMaxValueSize. After a background error (e.g. a full disk during a
  // flush) every write returns that error; the data written before is safe
  // in the WAL and is recovered by the next Open.
  // Writes to a diskless database return Fenced once another Open has taken
  // it over; the engine stops for good then.
  virtual Status Put(std::string_view key, std::string_view value) = 0;
  virtual Status Delete(std::string_view key) = 0;

  // Applies the writes of batch atomically (lsm/write_batch.h): a read sees
  // all of them or none, and Open after a crash recovers all of them or none.
  // The batch is one WAL record, synced once with sync_wal. An empty batch
  // writes nothing. Errors as for Put. A batch whose write failed with an I/O
  // error may still be recovered by the next Open, but all of it or none.
  virtual Status Write(const WriteBatch& batch) = 0;

  // OK and *value, or NotFound if the key has no value (never written, or
  // deleted; a key above kMaxKeySize was never written). Any other status is
  // an error. Unless the status is OK, *value is unspecified.
  virtual Status Get(std::string_view key, std::string* value) = 0;

  // Iterator over the user keys in [start_key, end_key) (end exclusive; an
  // empty range if end_key <= start_key), positioned at its first entry.
  // end_key "" is the smallest key, so the range is empty then: for a scan
  // without an end use NewIterator and Seek. The iterator reads a snapshot:
  // writes made after it was created are not visible. Seek and SeekToFirst
  // stay inside the range. After Close: an iterator with InvalidArgument.
  virtual std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                         std::string_view end_key) = 0;
  // Iterator over all keys (unbounded), not yet positioned.
  virtual std::unique_ptr<Iterator> NewIterator() = 0;

  // Makes every write that has returned durable (fsync of the WAL; older WAL
  // files were synced when they were closed). Of a diskless database: waits
  // until every write that has returned is in an uploaded WAL object.
  virtual Status Sync() = 0;
  // Waits for a flush or a compaction that is running, syncs and closes the
  // WAL, and lets go of the directory. What is not flushed stays in the WAL
  // for the next Open. Returns the first background error, if any. Calls
  // after Close, a second Close among them, return InvalidArgument; only
  // GetStats goes on to work.
  // A diskless database uploads the writes that are not uploaded yet, and
  // deletes the garbage that is due (Options::object_gc_delay_ms).
  virtual Status Close() = 0;

  // Of a read-only replica (Options::read_only): catches up with the writer
  // now, as it does in the background (Options::replica_refresh_ms): reads the newest manifest and
  // the WAL objects after the ones it has. A read that starts after Refresh
  // returned sees every write that the writer had uploaded when Refresh
  // started. Errors of the object store, and Corruption for a damaged or
  // missing object; the replica keeps what it read before. A replica of a
  // checkpoint has nothing to catch up: OK. NotSupported on a writer.
  virtual Status Refresh() = 0;

  // --- Checkpoints of a diskless database (docs/OBJECT_STORE.md 8.3) ------
  // Flushes the MemTable, then records the state as checkpoint `name`: the
  // object <object_prefix>checkpoint/<name>, whose tables hold every write
  // that returned before the call. The writer keeps those tables while the
  // checkpoint exists, also once compactions replaced them: a replica can
  // open the checkpoint (Options::checkpoint), and a new database can start
  // from it without copying them (CloneCheckpoint).
  //  * InvalidArgument: a name that is not 1 to 128 letters, digits, '.',
  //    '_' and '-', the first a letter or a digit;
  //  * AlreadyExists: the name is taken;
  //  * NotSupported: a replica, or a database with a directory;
  //  * Fenced: another writer has taken the database over;
  //  * errors of the store. The checkpoint may exist then; the writer keeps
  //    its tables all the same, until DeleteCheckpoint or the next Open.
  virtual Status CreateCheckpoint(const std::string& name) = 0;
  // Deletes checkpoint `name`; OK if it does not exist. Through the writer,
  // the tables that only the checkpoint used become garbage at once, and
  // are deleted object_gc_delay_ms later: a replica that reads the
  // checkpoint has that long. Through a replica, the writer learns of it
  // when it lists the checkpoints again: at Open, and while it knows of a
  // checkpoint, every object_gc_delay_ms (at least a second, at most a
  // minute). NotSupported on a database with a directory.
  virtual Status DeleteCheckpoint(const std::string& name) = 0;
  // The names of the checkpoints, in byte order. NotSupported on a database
  // with a directory.
  virtual Status ListCheckpoints(std::vector<std::string>* names) = 0;

  // --- Maintenance and test hooks (extensions over the design doc) --------
  // Flushes the MemTable into a Level-0 table and waits for it.
  virtual Status FlushMemTable() = 0;
  // Flushes, then compacts every level into the next one, down to the deepest
  // that holds data (at least Level 1), and waits for it. It reads and
  // rewrites most of the database. If nothing is written meanwhile, one
  // version of each key is left; a deleted key may keep its tombstone.
  virtual Status CompactAll() = 0;
  // Never fails; after Close it returns the last state.
  virtual EngineStats GetStats() = 0;
  // Checks the invariants of the live file set (the levels below 0 sorted and disjoint,
  // key ranges ordered, every live table and WAL on the disk); Corruption
  // otherwise.
  virtual Status CheckInvariants() = 0;
};

}  // namespace lsm
