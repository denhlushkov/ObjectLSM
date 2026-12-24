// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Engine options (design doc, section 5).
//
// The options are validated once, by StorageEngine::Open, which returns
// InvalidArgument for a value out of range or a combination that can never
// succeed; the modules never clamp them. The range of a numeric option is
// written next to it as [min, max].
#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "lsm/comparator.h"
#include "lsm/compression.h"

namespace lsm {

class Env;
class ObjectStore;

// Size limits of a key and of a value: constants of the file formats, not
// settings (design doc 9.2). The WAL writer and reader, the MemTable, the
// SSTable builder and Put() all check these numbers, and a stored length above
// them is read as damage. A WAL record therefore never exceeds 64 MiB of
// key + value (design doc 4.1).
inline constexpr size_t kMaxKeySize = size_t{64} << 10;  // 64 KiB
inline constexpr size_t kMaxValueSize = (size_t{64} << 20) - kMaxKeySize;
// Size limit of an encoded WriteBatch (WriteBatch::ByteSize()). A batch is
// one WAL record, which recovery reads into memory whole.
inline constexpr size_t kMaxBatchSize = size_t{256} << 20;  // 256 MiB

// What the options below that are not set mean: a table on a local disk is
// read by blocks of the page size; in an object store every read is a request
// and every table an object, so both are larger there.
inline constexpr size_t kDefaultBlockSize = size_t{4} << 10;
inline constexpr size_t kDefaultObjectBlockSize = size_t{16} << 10;
inline constexpr size_t kDefaultTargetFileSize = size_t{2} << 20;
inline constexpr size_t kDefaultObjectTargetFileSize = size_t{64} << 20;

// Bounds of the options below.
inline constexpr size_t kMinWriteBufferSize = 1024;
inline constexpr size_t kMaxBlockSize = size_t{1} << 30;  // 1 GiB
inline constexpr int kMaxBloomBitsPerKey = 64;
inline constexpr int kMaxCacheShardBits = 8;
inline constexpr int kMaxLevelSizeMultiplier = 1000;
inline constexpr int kMaxBackgroundCompactions = 64;
inline constexpr int kMaxWalUploadIntervalMs = 60000;             // one minute
inline constexpr int kMaxObjectGcDelayMs = 7 * 24 * 3600 * 1000;  // a week
inline constexpr int kMaxReplicaRefreshMs = 3600 * 1000;          // an hour

struct Options {
  // MemTable size after which it becomes immutable and is flushed (4 MB).
  // [kMinWriteBufferSize, SIZE_MAX]
  size_t write_buffer_size = 4 * 1024 * 1024;
  // Target size of an uncompressed SSTable data block. A block is cut once
  // its size reaches the target, so blocks can be somewhat larger; the
  // offsets inside a block have 32 bits. Not set: 4 KiB, and 16 KiB with an
  // object store. It may differ from one Open to the next: every table is
  // read with the blocks it was written with.
  // [1, kMaxBlockSize]
  std::optional<size_t> block_size;
  // Capacity of the LRU block cache in bytes (32 MB). 0 disables the cache.
  // [0, SIZE_MAX]
  size_t block_cache_capacity = 32 * 1024 * 1024;
  // Bloom filter bits per key; 10 bits gives ~1% false positives, 0 disables
  // filters. A filter is built only for a comparator under which equal keys
  // have equal bytes (Comparator::EqualKeysHaveEqualBytes).
  // [0, kMaxBloomBitsPerKey]
  int bloom_bits_per_key = 10;
  // fsync the WAL after every write. Of a diskless database: a write returns
  // once its WAL object is uploaded (wal_upload_interval_ms).
  bool sync_wal = false;

  // --- Extensions over the design document --------------------------------
  // Number of keys between restart points for prefix (delta) compression.
  // [1, INT_MAX]
  int block_restart_interval = 16;
  // How the data blocks of new tables are compressed. A block that does not
  // get an eighth smaller is stored as it is. block_size counts the bytes
  // before compression, as does the block cache; target_file_size those after
  // it. It may differ from one Open to the next: a table is read with the
  // codecs it was written with, and rewritten by a compaction with this one.
  // InvalidArgument if this build has no such codec (CompressionSupported).
  // Tables written with kNone can be read by versions of the library older
  // than this option, the others cannot.
  Compression compression = Compression::kNone;
  // Verify CRC32 of every data block read from an SSTable (meta blocks are
  // always verified).
  bool verify_checksums = true;
  // Ordering of user keys. Must have the same Name() on every Open. Not null.
  // The caller keeps it alive until the engine and every iterator made by the
  // engine are destroyed.
  const Comparator* comparator = BytewiseComparator();
  // File system; nullptr means Env::Default(). Resolved once by Open. The
  // same lifetime rule as for the comparator.
  Env* env = nullptr;
  // Open creates the database if it does not exist. Without it Open creates
  // nothing, and fails with InvalidArgument if there is no database.
  bool create_if_missing = true;
  // Open fails with InvalidArgument if the database already exists. Needs
  // create_if_missing: without it no Open could succeed.
  bool error_if_exists = false;
  // Number of Level-0 files that triggers a compaction into Level 1.
  // [2, INT_MAX - 1]
  int level0_compaction_trigger = 4;
  // Writes wait for the compaction when Level 0 holds this many files.
  // [level0_compaction_trigger + 1, INT_MAX]
  int level0_stop_writes_trigger = 12;
  // The size of Level 1 in bytes above which it is compacted into Level 2, one
  // table at a time, and how many times larger each level below may be than
  // the one above it (docs/OBJECT_STORE.md 9). Not set: the larger of
  // level0_compaction_trigger * write_buffer_size and target_file_size. Each
  // may differ from one Open to the next. A larger multiplier means fewer
  // levels to read, and more bytes rewritten by each compaction.
  // [1, SIZE_MAX]
  std::optional<size_t> level1_size;
  // [2, kMaxLevelSizeMultiplier]
  int level_size_multiplier = 10;
  // Threads that compact. Several compactions run at once only where they do
  // not touch the same keys (docs/OBJECT_STORE.md 9.4), so more threads help
  // a database that is large enough to have tables on several levels. Each
  // compaction of a diskless database holds a table of target_file_size in
  // memory; with an object store each also buffers up to 32 MiB of its
  // inputs. A flush has a thread of its own.
  // [1, kMaxBackgroundCompactions]
  int max_background_compactions = 2;
  // Size at which a compaction output file is closed and a new one started.
  // Not set: 2 MiB, and 64 MiB with an object store. A diskless database
  // holds each table in memory until it is uploaded, so a compaction needs
  // this much memory there.
  // [1, SIZE_MAX]
  std::optional<size_t> target_file_size;
  // Number of block cache shards = 2^cache_shard_bits.
  // [0, kMaxCacheShardBits]
  int cache_shard_bits = 4;
  // Number of table files that may be open for reading at once. The engine
  // closes the least recently used one when it needs another. Besides these it
  // has a few files open: LOCK, the MANIFEST, the old and the new log during a
  // switch, the directory while it is synced, and the tables that are being
  // written or checked, one by the flush and one by each of
  // max_background_compactions. Where the system limits the open files of the
  // process (Env::MaxOpenFiles, e.g. `ulimit -n`), the engine keeps at most
  // half of that limit open, also when this option allows more.
  // [1, INT_MAX]
  int max_open_files = 256;

  // --- Object storage (docs/OBJECT_STORE.md) ----------------------------
  // Where the tables live. nullptr: as files in the database directory.
  // Otherwise every table is an object of this store, under object_prefix:
  // written whole once it is finished and checked, and read by ranges through
  // the block cache. A database keeps its tables where it was created: Open
  // fails with InvalidArgument if this option does not match the database.
  // The same lifetime rule as for the comparator.
  //
  // With a directory (a non-empty path), the WAL, the MANIFEST, CURRENT and
  // LOCK stay in the directory, as does each table while it is written.
  //
  // With an empty path the database is diskless: everything is an object of
  // the store, and the engine writes no file. The WAL is a series of
  // objects, each holding the writes of a group (wal_upload_interval_ms), and
  // the manifest is a series of numbered snapshots. Open takes the database
  // over: a writer that had it open before fails from then on with Fenced,
  // and none of its later writes is lost or applied (docs/OBJECT_STORE.md,
  // section 6). A diskless database stays diskless, and one with a directory
  // keeps its directory: Open fails with InvalidArgument otherwise.
  ObjectStore* object_store = nullptr;
  // The beginning of the keys of the database's objects: empty, or ending in
  // "/", e.g. "databases/orders/". Table 123 is the object
  // <object_prefix>sst/000123.sst, and <object_prefix>IDENTITY names the
  // database that owns the prefix, so two databases never share one: Open
  // fails with InvalidArgument if the prefix belongs to another database.
  // Must be empty without object_store.
  std::string object_prefix;
  // Of a diskless database: the longest a write waits in memory for the
  // upload of its group, in milliseconds. A group is uploaded once this much
  // time has passed since the previous upload started, and at once when
  // Sync, Close or a writer with sync_wal waits for it. Each upload is one
  // request; one is in flight at a time, and the writes that arrive
  // meanwhile form the next group. 0: upload as soon as the previous upload
  // ends.
  //
  // Without sync_wal a write returns, and is visible, at once, and a crash
  // of the process loses the writes of the groups not uploaded yet. With
  // sync_wal a write returns, and becomes visible, once its group is
  // uploaded: up to one interval and one request later.
  // [0, kMaxWalUploadIntervalMs]
  int wal_upload_interval_ms = 100;
  // Of a diskless database: how long, in milliseconds, the engine keeps an
  // object that no state needs any more before it deletes it: a table that
  // a compaction replaced, a manifest that a newer one replaced, a WAL
  // object whose writes are in tables. Readers of an older state need them:
  // a read-only replica that has not caught up yet, and its reads that run
  // meanwhile. So the delay must cover a replica's refresh interval and its
  // longest read. The time counts from the moment the object became garbage,
  // which the manifest records, so a later Open deletes what an earlier
  // writer left. A table that a read of this process still uses is kept
  // until that read ends. 0: as soon as nothing in this process reads it.
  // [0, kMaxObjectGcDelayMs]
  int object_gc_delay_ms = 60000;

  // --- Read-only replicas (docs/OBJECT_STORE.md 8.2) ----------------------
  // Opens a diskless database read-only, as a replica: Open takes nothing
  // over and writes nothing, and the writer goes on. The replica reads the
  // newest manifest and the WAL objects after it, and catches up with the
  // writer at least every replica_refresh_ms, and on Refresh. It sees the writes
  // that the writer has uploaded: with sync_wal on the writer, every write
  // that returned. Put, Delete, Write, FlushMemTable and CompactAll return
  // NotSupported. Needs a diskless database: InvalidArgument otherwise, and
  // with error_if_exists.
  bool read_only = false;
  // Of a replica: the longest time, in milliseconds, between two catch-ups in
  // the background. 0: only on Refresh. The writer's object_gc_delay_ms must be longer than this and
  // than the longest read of the replica, or a read may find a table gone.
  // [0, kMaxReplicaRefreshMs]
  int replica_refresh_ms = 1000;
  // Of a replica: the time to the next catch-up after one that found
  // something new. Each one that finds nothing (or fails) doubles it, up to
  // replica_refresh_ms, so a replica of a quiet database costs few requests:
  // one listing and one GET per catch-up. With the defaults the two are equal
  // and the interval is fixed; to save requests raise replica_refresh_ms, the
  // longest time that a write after a quiet period stays unseen. A value above
  // replica_refresh_ms counts as that one. [1, kMaxReplicaRefreshMs]
  int replica_min_refresh_ms = 1000;
  // Of a replica: opens this checkpoint (StorageEngine::CreateCheckpoint)
  // instead of the newest state: a state that never changes, whose tables
  // the writer keeps; Refresh does nothing. Empty: the newest state. Needs
  // read_only; InvalidArgument if the checkpoint does not exist.
  std::string checkpoint;
};

}  // namespace lsm
