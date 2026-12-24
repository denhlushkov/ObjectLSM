// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/db_impl.h"

#include <algorithm>
#include <set>
#include <utility>

#include "compaction/merging_iterator.h"
#include "db/builder.h"
#include "db/checkpoint.h"
#include "db/db_iter.h"
#include "db/filename.h"
#include "db/level_iterator.h"
#include "db/object_log.h"
#include "db/recovery.h"
#include "db/table_store.h"
#include "db/write_batch_internal.h"
#include "filter/bloom_filter.h"
#include "sstable/table_options.h"

namespace lsm {

namespace {

Options ResolveEnv(const Options& options) {
  Options result = options;
  if (result.env == nullptr) {
    result.env = Env::Default();
  }
  return result;
}

Status ClosedError() { return Status::InvalidArgument("engine is closed"); }
Status ReadOnlyError() {
  return Status::NotSupported("a read-only replica takes no writes");
}

// Appends to a string: the log of a WAL group of a diskless database.
class StringWritableFile final : public WritableFile {
 public:
  explicit StringWritableFile(std::string* dst) : dst_(dst) {}
  Status Append(std::string_view data) override {
    dst_->append(data.data(), data.size());
    return Status::OK();
  }
  Status Flush() override { return Status::OK(); }
  Status Sync() override { return Status::OK(); }
  Status Close() override { return Status::OK(); }

 private:
  std::string* const dst_;
};

}  // namespace

Status ValidateOptions(const Options& o) {
  if (o.comparator == nullptr) {
    return Status::InvalidArgument("comparator must not be null");
  }
  if (o.write_buffer_size < kMinWriteBufferSize) {
    return Status::InvalidArgument("write_buffer_size must be at least 1024");
  }
  if (BlockSize(o) < 1 || BlockSize(o) > kMaxBlockSize) {
    return Status::InvalidArgument("block_size must be in [1, 1 GiB]");
  }
  if (o.bloom_bits_per_key != 0 &&
      !BloomFilterPolicy::Create(o.bloom_bits_per_key)) {
    return Status::InvalidArgument("bloom_bits_per_key must be in [0, 64]");
  }
  if (o.block_restart_interval < 1) {
    return Status::InvalidArgument("block_restart_interval must be >= 1");
  }
  if (!CompressionSupported(o.compression)) {
    return Status::InvalidArgument(std::string("compression: ") +
                                   CompressionName(o.compression) +
                                   " is not in this build of the library");
  }
  if (o.level0_compaction_trigger < 2) {
    return Status::InvalidArgument("level0_compaction_trigger must be >= 2");
  }
  if (o.level0_stop_writes_trigger <= o.level0_compaction_trigger) {
    return Status::InvalidArgument(
        "level0_stop_writes_trigger must be above level0_compaction_trigger");
  }
  if (TargetFileSize(o) == 0) {
    return Status::InvalidArgument("target_file_size must be positive");
  }
  if (o.level1_size && *o.level1_size == 0) {
    return Status::InvalidArgument("level1_size must be positive");
  }
  if (o.level_size_multiplier < 2 ||
      o.level_size_multiplier > kMaxLevelSizeMultiplier) {
    return Status::InvalidArgument(
        "level_size_multiplier must be in [2, 1000]");
  }
  if (o.max_background_compactions < 1 ||
      o.max_background_compactions > kMaxBackgroundCompactions) {
    return Status::InvalidArgument(
        "max_background_compactions must be in [1, 64]");
  }
  if (o.cache_shard_bits < 0 || o.cache_shard_bits > kMaxCacheShardBits) {
    return Status::InvalidArgument("cache_shard_bits must be in [0, 8]");
  }
  if (o.max_open_files < 1) {
    return Status::InvalidArgument("max_open_files must be >= 1");
  }
  if (o.error_if_exists && !o.create_if_missing) {
    return Status::InvalidArgument(
        "error_if_exists needs create_if_missing: no Open could succeed");
  }
  if (o.object_store == nullptr && !o.object_prefix.empty()) {
    return Status::InvalidArgument("object_prefix needs object_store");
  }
  if (o.object_store != nullptr) {
    Status s = CheckObjectPrefix(o.object_prefix);
    if (!s.ok()) {
      return s;
    }
  }
  if (o.wal_upload_interval_ms < 0 ||
      o.wal_upload_interval_ms > kMaxWalUploadIntervalMs) {
    return Status::InvalidArgument(
        "wal_upload_interval_ms must be in [0, 60000]");
  }
  if (o.object_gc_delay_ms < 0 || o.object_gc_delay_ms > kMaxObjectGcDelayMs) {
    return Status::InvalidArgument(
        "object_gc_delay_ms must be in [0, 604800000]");
  }
  if (o.replica_refresh_ms < 0 || o.replica_refresh_ms > kMaxReplicaRefreshMs) {
    return Status::InvalidArgument(
        "replica_refresh_ms must be in [0, 3600000]");
  }
  if (o.replica_min_refresh_ms < 1 ||
      o.replica_min_refresh_ms > kMaxReplicaRefreshMs) {
    return Status::InvalidArgument(
        "replica_min_refresh_ms must be in [1, 3600000]");
  }
  if (o.read_only && o.error_if_exists) {
    return Status::InvalidArgument(
        "read_only opens a database that exists: error_if_exists is off");
  }
  if (!o.checkpoint.empty()) {
    if (!o.read_only) {
      return Status::InvalidArgument("checkpoint needs read_only");
    }
    return CheckCheckpointName(o.checkpoint);
  }
  return Status::OK();
}

Status StorageEngine::Open(const std::string& db_path, const Options& options,
                           std::unique_ptr<StorageEngine>* db) {
  db->reset();
  if (db_path.empty() && options.object_store == nullptr) {
    return Status::InvalidArgument(
        "the database path must not be empty without an object store");
  }
  if (options.read_only && !db_path.empty()) {
    return Status::InvalidArgument(
        "read_only needs a diskless database: an empty path");
  }
  Status s = ValidateOptions(options);
  if (!s.ok()) {
    return s;
  }
  auto impl = std::make_unique<DBImpl>(options, db_path);
  s = impl->Recover();
  if (!s.ok()) {
    return s;
  }
  *db = std::move(impl);
  return Status::OK();
}

DBImpl::DBImpl(const Options& options, std::string dbname)
    : diskless_(options.object_store != nullptr && dbname.empty()),
      dbname_(diskless_ ? options.object_prefix + "sst" : std::move(dbname)),
      options_(ResolveEnv(options)),
      resources_(std::make_shared<const ReadResources>(options_, options_.env,
                                                       dbname_, diskless_)),
      env_(resources_->env),
      versions_(std::make_unique<VersionSet>(dbname_, env_, options_,
                                             resources_, diskless_)),
      running_(options_.comparator),
      read_only_(options.read_only) {}

DBImpl::~DBImpl() { Close().IgnoreError(); }

// ---------------------------------------------------------------------------
// Open
// ---------------------------------------------------------------------------

Status DBImpl::FindDatabase(bool* exists) const {
  const std::string current = CurrentFileName(dbname_);
  Env* const disk = options_.env;
  *exists = disk->FileExists(current);
  if (*exists) {
    return Status::OK();
  }
  std::vector<std::string> names;
  Status s = disk->GetChildren(dbname_, &names);
  if (s.is_not_found()) {
    return Status::OK();  // not even a directory
  }
  if (!s.ok()) {
    return s;
  }
  for (const std::string& name : names) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) &&
        (type == FileType::kWalFile || type == FileType::kTableFile)) {
      // The engine writes CURRENT before the first log, so this is a database
      // that lost it. Another process may have created it just now, though.
      *exists = disk->FileExists(current);
      return *exists ? Status::OK()
                     : Status::Corruption(dbname_ +
                                          ": CURRENT is missing, but "
                                          "there is a file " +
                                          name);
    }
  }
  // A manifest alone is what a first Open that failed leaves behind.
  return Status::OK();
}

Status DBImpl::PrepareDirectory() {
  bool exists = false;
  if (!options_.create_if_missing) {
    // Looks before it creates the directory and the LOCK file.
    Status s = FindDatabase(&exists);
    if (!s.ok()) {
      return s;
    }
    if (!exists) {
      return Status::InvalidArgument(
          dbname_ + " does not exist (create_if_missing is off)");
    }
  }
  Status s = env_->CreateDir(dbname_);
  if (!s.ok()) {
    return s;
  }
  s = env_->LockFile(LockFileName(dbname_), &db_lock_);
  if (!s.ok()) {
    return s;
  }
  s = FindDatabase(&exists);
  if (!s.ok()) {
    return s;
  }
  if (exists && options_.error_if_exists) {
    return Status::InvalidArgument(dbname_ + " exists (error_if_exists is on)");
  }
  return exists ? Status::OK() : versions_->CreateNew();
}

Status DBImpl::Recover() {
  if (read_only_) {
    return RecoverReplica();
  }
  std::unique_lock<std::mutex> lock(mutex_);
  if (diskless_) {
    Status s = RecoverDiskless(lock);
    if (!s.ok()) {
      return s;
    }
    StartBackgroundThreads();
    wal_thread_ = std::thread([this] { WalThread(); });
    gc_thread_ = std::thread([this] { GarbageThread(); });
    return Status::OK();
  }
  Status s = PrepareDirectory();
  if (!s.ok()) {
    return s;
  }
  s = versions_->Recover();
  if (!s.ok()) {
    return s;
  }

  std::vector<std::string> names;
  s = env_->GetChildren(dbname_, &names);
  if (!s.ok()) {
    return s;
  }
  std::vector<ReplayedLog> logs;
  s = ChooseLogs(names, versions_->log_number(), versions_->live_logs(), &logs);
  if (!s.ok()) {
    return s;
  }
  // Every file number found on disk counts as used, also the numbers of files
  // that the manifest did not get to name before a crash.
  for (const std::string& name : names) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type)) {
      versions_->MarkFileNumberUsed(number);
    }
  }

  // Sequence numbers are not stored in the WAL: they continue after the last
  // one of the manifest (design doc 9.2).
  ReplayResult replayed;
  s = ReplayLogs(
      *env_, dbname_, options_, resources_->icmp, logs,
      versions_->last_sequence(), [this] { return versions_->NewFileNumber(); },
      &replayed);
  if (!s.ok()) {
    return s;
  }
  PublishSequence(replayed.last_sequence);
  s = StartSession(replayed);
  if (!s.ok()) {
    return s;
  }
  RemoveObsoleteFiles(/*at_open=*/true);
  StartBackgroundThreads();
  return Status::OK();
}

Status DBImpl::StartSession(const ReplayResult& replayed) {
  const FileNumber number = versions_->NewFileNumber();
  std::unique_ptr<WritableFile> file;
  Status s = CreateLogFile(number, &file);
  if (!s.ok()) {
    for (const FileMetaData& meta : replayed.tables) {
      env_->RemoveFile(TableFileName(dbname_, meta.number)).IgnoreError();
    }
    return s;
  }
  // The edit makes the new log the first live one, so the replayed logs
  // become obsolete only once their contents are recorded as tables.
  VersionEdit edit;
  edit.log_number = number;
  edit.new_logs.push_back(number);
  for (const FileMetaData& meta : replayed.tables) {
    edit.AddFile(0, meta);
  }
  s = versions_->LogAndApply(&edit, replayed.indexes);
  if (!s.ok()) {
    // The new files stay: the edit may be on the disk although LogAndApply
    // failed (e.g. the fsync failed after the write), and then they belong to
    // the database. The next Open deletes the ones that do not.
    return s;
  }
  UseLogFile(number, std::move(file));
  mem_ = MemTable::Create(resources_->icmp);
  InstallSuperVersion();
  return Status::OK();
}

Status DBImpl::RecoverDiskless(std::unique_lock<std::mutex>& lock) {
  // The directory in memory where tables are written before their upload.
  Status s = env_->CreateDir(dbname_);
  if (s.ok()) {
    s = versions_->TakeOver(options_.create_if_missing,
                            options_.error_if_exists);
  }
  if (!s.ok()) {
    return s;
  }
  writer_ = versions_->writer();
  // Every table number in the store counts as used, also of tables that no
  // manifest names: an upload before a crash, or a writer before this one.
  std::vector<std::string> names;
  s = env_->GetChildren(dbname_, &names);
  if (!s.ok()) {
    return s;
  }
  for (const std::string& name : names) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type)) {
      versions_->MarkFileNumberUsed(number);
    }
  }

  ReplayResult replayed;
  WalObjectsReplayed wal;
  s = ReplayWalObjects(
      *options_.object_store, options_.object_prefix, versions_->wal_start(),
      writer_, *env_, dbname_, options_, resources_->icmp,
      versions_->last_sequence(), [this] { return versions_->NewFileNumber(); },
      &replayed, &wal);
  if (!s.ok()) {
    return s;
  }
  PublishSequence(replayed.last_sequence);
  wal_durable_ = replayed.last_sequence;
  // The replayed objects, and the fence, become obsolete once their writes
  // are recorded as tables.
  VersionEdit edit;
  edit.wal_start = wal.fence + 1;
  edit.last_sequence = replayed.last_sequence;
  for (const FileMetaData& meta : replayed.tables) {
    edit.AddFile(0, meta);
  }
  s = versions_->LogAndApply(&edit, replayed.indexes);
  if (!s.ok()) {
    // The tables stay: the manifest may name them although its answer was
    // lost. A later Open deletes them if it does not.
    return s;
  }
  next_wal_id_ = wal.fence + 1;
  mem_wal_start_ = next_wal_id_;
  wal_uploaded_end_ = next_wal_id_;
  mem_ = MemTable::Create(resources_->icmp);
  InstallSuperVersion();
  // The listed tables that this state does not use are garbage, unless a
  // writer took the database over from an older manifest than this one's,
  // and this one's got in only once that writer deleted the one it replaced.
  // Every writer that takes it over later starts its tables above the
  // listed ones (MarkFileNumberUsed), and lists them only after this point.
  uint64_t checked = 0;
  s = CheckNoNewerWriter(lock, &checked);
  if (s.is_fenced()) {
    return s;
  }
  if (s.ok()) {
    versions_->ConfirmGarbage(checked);
    CollectLeftoverTables(names);
  }  // unknown: the leftovers stay, and the garbage of the manifest waits
  // The tables of the checkpoints stay, before anything is deleted. A
  // writer before this one that makes a checkpoint after this listing finds
  // this one's manifest, and deletes the checkpoint.
  s = LoadCheckpoints(lock);
  if (!s.ok()) {
    return s;
  }
  // What is due already, before Open returns; the garbage thread takes the
  // rest.
  CollectGarbage(lock);
  return Status::OK();
}

void DBImpl::CollectLeftoverTables(
    const std::vector<std::string>& table_names) {
  std::set<FileNumber> known;
  const auto version = versions_->current();
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : version->files[level]) {
      known.insert(f->meta().number);
    }
  }
  for (const GarbageEntry& entry : versions_->garbage()) {
    if (entry.kind == GarbageKind::kTable) {
      known.insert(FileNumber(entry.first));
    }
  }
  const uint64_t now = WallClockMs();
  for (const std::string& name : table_names) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) && type == FileType::kTableFile &&
        known.count(number) == 0) {
      versions_->AddGarbage(
          GarbageEntry{GarbageKind::kTable, number.value, number.value, now});
    }
  }
}

Status DBImpl::ConfirmGarbage(std::unique_lock<std::mutex>& lock) {
  uint64_t checked = 0;
  Status s = CheckNoNewerWriter(lock, &checked);
  if (s.ok()) {
    // Not what another thread made garbage since the listing began.
    versions_->ConfirmGarbage(checked);
    gc_cv_.notify_one();
  }
  // Unknown: the garbage waits for a later check.
  return s.is_fenced() ? s : Status::OK();
}

Status DBImpl::CheckNoNewerWriter(std::unique_lock<std::mutex>& lock,
                                  uint64_t* checked) {
  // The writer that takes the database over keeps its last manifest, so this
  // finds it, also after it deleted the manifest that this one replaced, and
  // so let this one's next manifest in, which no writer reads.
  while (true) {
    const uint64_t manifest = versions_->object_manifest();
    lock.unlock();
    Status s = CheckNoNewerManifest(*options_.object_store,
                                    options_.object_prefix, manifest);
    lock.lock();
    // Meanwhile another thread may have written a manifest of this writer,
    // which the listing then finds: look again after that one. They are
    // written under the mutex, so it counts already.
    if (!s.is_fenced() || versions_->object_manifest() == manifest) {
      if (checked != nullptr) {
        *checked = manifest;
      }
      return s;
    }
  }
}

// ---------------------------------------------------------------------------
// Garbage of a diskless database
// ---------------------------------------------------------------------------

namespace {

// How soon the garbage thread looks again at garbage that is due but used,
// and at garbage whose deletion failed; and the longest it sleeps, so that
// a step of the wall clock does not keep it asleep.
constexpr std::chrono::milliseconds kGarbageUsedRecheck{100};
constexpr std::chrono::milliseconds kGarbageRetry{1000};
constexpr std::chrono::milliseconds kGarbageMaxSleep{60000};

}  // namespace

void DBImpl::GarbageThread() {
  std::unique_lock<std::mutex> lock(mutex_);
  checkpoints_listed_ = std::chrono::steady_clock::now();
  while (!gc_stop_) {
    RelistCheckpoints(lock);
    auto sleep = CollectGarbage(lock);
    if (gc_stop_) {
      break;
    }
    if (!checkpoints_.empty()) {
      // Until the next listing.
      const auto next = std::max(
          std::chrono::milliseconds(0),
          std::chrono::duration_cast<std::chrono::milliseconds>(
              checkpoints_listed_ + CheckpointRelistInterval(options_) -
              std::chrono::steady_clock::now()));
      sleep = sleep ? std::min(*sleep, next) : next;
    }
    if (sleep) {
      gc_cv_.wait_for(lock, *sleep);
    } else {
      gc_cv_.wait(lock);
    }
  }
}

std::optional<std::chrono::milliseconds> DBImpl::CollectGarbage(
    std::unique_lock<std::mutex>& lock) {
  if (bg_error_.is_fenced()) {
    return std::nullopt;  // the database is another writer's now
  }
  const auto delay = static_cast<uint64_t>(options_.object_gc_delay_ms);
  std::vector<GarbageEntry> due;
  std::vector<GarbageEntry> keep;
  const uint64_t now = WallClockMs();
  for (GarbageEntry entry : versions_->garbage()) {
    if (!GarbageEntryValid(entry)) {
      continue;  // never deleted, and dropped
    }
    // One from the future, after the clock stepped back or by the clock of
    // a writer before this one, became garbage now at the latest.
    entry.since_ms = std::min(entry.since_ms, now);
    if (entry.since_ms + delay <= now && !GarbageEntryUsed(entry)) {
      due.push_back(entry);
    } else {
      keep.push_back(entry);
    }
  }
  versions_->SetGarbage(std::move(keep));
  std::erase_if(due, [this](const GarbageEntry& entry) {
    if (entry.kind != GarbageKind::kTable ||
        !versions_->IsExternal(entry.first)) {
      return false;
    }
    // Another database's table, which its origin keeps: a clone only
    // forgets it.
    versions_->ForgetExternalTable(FileNumber(entry.first));
    return true;
  });
  bool failed = false;
  for (const GarbageEntry& entry : DeleteGarbage(lock, due)) {
    versions_->AddGarbage(entry);  // tried again later
    failed = true;
  }
  if (!ReleaseOrigins(lock)) {
    failed = true;
  }

  std::optional<std::chrono::milliseconds> sleep;
  const uint64_t later = WallClockMs();
  for (const GarbageEntry& entry : versions_->garbage()) {
    if (entry.kind == GarbageKind::kTable && TableProtected(entry.first)) {
      continue;  // waits for the deletion of a checkpoint, which wakes it
    }
    const uint64_t due_ms = entry.since_ms + delay;
    std::chrono::milliseconds wait = kGarbageUsedRecheck;
    if (due_ms > later) {
      wait = std::chrono::milliseconds(
          std::min<uint64_t>(due_ms - later, kGarbageMaxSleep.count()));
    }
    if (failed) {
      wait = std::max(wait, kGarbageRetry);
    }
    sleep = sleep ? std::min(*sleep, wait) : wait;
  }
  if (failed && !sleep) {
    sleep = kGarbageRetry;  // an origin to release
  }
  return sleep;
}

bool DBImpl::GarbageEntryValid(const GarbageEntry& entry) const {
  // Guards against a list that names what the state still uses.
  switch (entry.kind) {
    case GarbageKind::kTable: {
      const auto version = versions_->current();
      for (int level = 0; level < kNumLevels; ++level) {
        for (const auto& f : version->files[level]) {
          if (f->meta().number.value == entry.first) {
            return false;
          }
        }
      }
      return true;
    }
    case GarbageKind::kManifest:
      return entry.first < versions_->object_manifest();
    case GarbageKind::kWal:
      return entry.last < versions_->wal_start();
  }
  return false;
}

bool DBImpl::GarbageEntryUsed(const GarbageEntry& entry) {
  switch (entry.kind) {
    case GarbageKind::kTable: {
      if (TableProtected(entry.first)) {
        return true;
      }
      const auto it = held_tables_.find(FileNumber(entry.first));
      if (it == held_tables_.end()) {
        return false;
      }
      if (!it->second.expired()) {
        return true;
      }
      held_tables_.erase(it);
      return false;
    }
    case GarbageKind::kWal:
      // Uploads go in order: a later one may still create one of them.
      return entry.last >= wal_uploaded_end_ && bg_error_.ok();
    case GarbageKind::kManifest:
      return false;
  }
  return false;
}

std::vector<GarbageEntry> DBImpl::DeleteGarbage(
    std::unique_lock<std::mutex>& lock,
    const std::vector<GarbageEntry>& entries) {
  if (entries.empty()) {
    return {};
  }
  ObjectStore& store = *options_.object_store;
  const std::string& prefix = options_.object_prefix;
  lock.unlock();
  std::vector<std::string> keys;
  std::vector<size_t> entry_of;            // of each key
  std::vector<bool> left(entries.size());  // of each entry
  const auto add = [&](size_t entry, std::string key) {
    keys.push_back(std::move(key));
    entry_of.push_back(entry);
  };
  for (size_t e = 0; e < entries.size(); ++e) {
    const GarbageEntry& entry = entries[e];
    switch (entry.kind) {
      case GarbageKind::kTable:
        add(e, TableObjectKey(prefix, FileNumber(entry.first)));
        break;
      case GarbageKind::kManifest:
        add(e, ManifestObjectKey(prefix, entry.first));
        break;
      case GarbageKind::kWal: {
        // The objects with writes: fences stay, so that a writer that took
        // the database over before this one fails to write their numbers.
        std::vector<uint64_t> ids;
        std::vector<uint64_t> sizes;
        const Status s = ListLogObjects(store, WalObjectDir(prefix),
                                        entry.first == 0 ? 0 : entry.first - 1,
                                        &ids, &sizes);
        left[e] = !s.ok();
        const uint64_t fence = FenceSize();
        for (size_t i = 0; s.ok() && i < ids.size() && ids[i] <= entry.last;
             ++i) {
          if (sizes[i] != fence) {
            add(e, WalObjectKey(prefix, ids[i]));
          }
        }
        break;
      }
    }
  }
  if (!keys.empty()) {
    std::vector<std::string> failed_keys;
    store.DeleteMany(keys, &failed_keys).IgnoreError();  // they tell it all
    const std::set<std::string> failed(failed_keys.begin(), failed_keys.end());
    for (size_t k = 0; k < keys.size(); ++k) {
      if (failed.count(keys[k]) > 0) {
        left[entry_of[k]] = true;
      }
    }
  }
  std::vector<GarbageEntry> result;
  for (size_t e = 0; e < entries.size(); ++e) {
    if (left[e]) {
      result.push_back(entries[e]);
    }
  }
  lock.lock();
  return result;
}

void DBImpl::RemoveObsoleteFiles(bool at_open) {
  if (diskless_) {
    gc_cv_.notify_one();  // the garbage thread deletes what is due
    return;
  }
  std::vector<std::string> children;
  if (!env_->GetChildren(dbname_, &children).ok()) {
    return;  // retried at the next flush or Open
  }
  std::set<FileNumber> live;
  const auto version = versions_->current();
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : version->files[level]) {
      live.insert(f->meta().number);
    }
  }
  for (const auto& name : children) {
    FileNumber number;
    FileType type;
    if (!ParseFileName(name, &number, &type)) {
      continue;
    }
    bool keep = true;
    switch (type) {
      case FileType::kWalFile:
        keep = number >= versions_->log_number();
        break;
      case FileType::kManifestFile:
        keep = number == versions_->manifest_number();
        break;
      case FileType::kTableFile:
        // While running, tables are deleted by TableFile once unreferenced;
        // a table that is not live yet may be a compaction output.
        keep = !at_open || live.count(number) > 0;
        break;
      case FileType::kTempFile:
        keep = !at_open;  // a crash leftover, or a file being written now
        break;
      case FileType::kCurrentFile:
      case FileType::kLockFile:
        keep = true;
        break;
    }
    if (!keep) {
      env_->RemoveFile(dbname_ + "/" + name).IgnoreError();
    }
  }
}

// ---------------------------------------------------------------------------
// Write path
// ---------------------------------------------------------------------------

Status DBImpl::Put(std::string_view key, std::string_view value) {
  return WriteOne(kTypeValue, key, value);
}

Status DBImpl::Delete(std::string_view key) {
  return WriteOne(kTypeDeletion, key, {});
}

Status DBImpl::WriteOne(ValueType type, std::string_view key,
                        std::string_view value) {
  if (read_only_) {
    return ReadOnlyError();
  }
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key is larger than kMaxKeySize");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value is larger than kMaxValueSize");
  }
  return WriteRecord(
      1,
      [&] {
        return AppendToLog(type == kTypeValue ? wal::RecordType::kPut
                                              : wal::RecordType::kDelete,
                           key, value);
      },
      [&](SequenceNumber seq) { return mem_->Add(seq, type, key, value); });
}

Status DBImpl::Write(const WriteBatch& batch) {
  if (read_only_) {
    return ReadOnlyError();
  }
  if (batch.Empty()) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_.load(std::memory_order_relaxed)) {
      return ClosedError();
    }
    return bg_error_;  // nothing to write, but writes fail after an error
  }
  // Its writes are within the limits: WriteBatch checked each of them.
  const std::string_view record = WriteBatchInternal::Contents(batch);
  return WriteRecord(
      batch.Count(),
      [&] { return AppendToLog(wal::RecordType::kBatch, {}, record); },
      [&](SequenceNumber first) { return InsertBatch(record, first, *mem_); });
}

template <typename LogRecord, typename Insert>
Status DBImpl::WriteRecord(uint64_t count, const LogRecord& log_record,
                           const Insert& insert) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  Status s = MakeRoomForWrite(lock, /*force=*/false);
  if (!s.ok()) {
    return s;
  }
  const SequenceNumber last = versions_->last_sequence();
  if (count > kMaxSequenceNumber - last) {
    return Status::InvalidArgument("sequence numbers exhausted");
  }
  s = log_record();
  if (!s.ok()) {
    // The log may end in a partial record now; nothing may follow it.
    SetBackgroundError(s);
    return s;
  }
  s = insert(last + 1);
  if (!s.ok()) {
    // The WAL holds a record the MemTable lacks; stop accepting writes. The
    // writes of it that are in the MemTable stay invisible: their sequence
    // numbers are never published.
    SetBackgroundError(s);
    return s;
  }
  if (!diskless_) {
    PublishSequence(last + count);
    return Status::OK();
  }
  versions_->SetLastSequence(last + count);
  wal_group_last_ = last + count;
  if (!options_.sync_wal) {
    // Visible at once, durable once the WAL thread uploads its group.
    visible_sequence_.store(last + count, std::memory_order_release);
    return Status::OK();
  }
  // Visible once durable: the WAL thread publishes it after the upload. A
  // write that returns an error may still be in an object that a later Open
  // replays, as with a lost answer.
  return WaitForWal(lock, last + count, /*urgent=*/false);
}

Status DBImpl::AppendToLog(wal::RecordType type, std::string_view key,
                           std::string_view value) {
  if (!diskless_) {
    return log_->AddRecord(type, key, value);
  }
  if (wal_group_ == nullptr) {
    wal_group_file_ = std::make_unique<StringWritableFile>(&wal_group_buffer_);
    wal_group_ = std::make_unique<wal::Writer>(wal_group_file_.get());
  }
  const bool was_empty = wal_group_buffer_.empty();
  Status s = wal_group_->AddRecord(type, key, value);
  if (was_empty && !wal_group_buffer_.empty()) {
    wal_work_cv_.notify_one();  // the interval starts with the first write
  }
  return s;
}

Status DBImpl::MakeRoomForWrite(std::unique_lock<std::mutex>& lock,
                                bool force) {
  while (true) {
    if (!bg_error_.ok()) {
      return bg_error_;
    }
    if (shutting_down_) {
      return ClosedError();
    }
    if (!force && !mem_->ShouldFlush(options_.write_buffer_size)) {
      return Status::OK();
    }
    if (force && mem_->Empty()) {
      return Status::OK();
    }
    if (imm_ != nullptr) {
      bg_cv_.wait(lock);  // the previous MemTable is still being flushed
      continue;
    }
    if (static_cast<int>(versions_->current()->NumFiles(0)) >=
        options_.level0_stop_writes_trigger) {
      bg_cv_.wait(lock);  // Level 0 is full: wait for the compaction
      continue;
    }
    return SwitchMemTable();
  }
}

void DBImpl::SetBackgroundError(const Status& s) {
  if (bg_error_.ok()) {
    bg_error_ = s;
  }
  bg_cv_.notify_all();  // no flush or compaction will wake the waiters now
  wal_done_cv_.notify_all();  // their writes fail now
}

Status DBImpl::CreateLogFile(FileNumber number,
                             std::unique_ptr<WritableFile>* file) {
  const std::string fname = WalFileName(dbname_, number);
  Status s = env_->NewWritableFile(fname, file);
  if (!s.ok()) {
    return s;
  }
  // The new name must survive a power cut before any write in the file can be
  // durable (a file's fsync does not cover its directory entry).
  s = env_->SyncDir(dbname_);
  if (!s.ok()) {
    file->reset();
    env_->RemoveFile(fname).IgnoreError();
  }
  return s;
}

void DBImpl::UseLogFile(FileNumber number, std::unique_ptr<WritableFile> file) {
  log_file_ = std::move(file);
  log_ = std::make_unique<wal::Writer>(log_file_.get(), options_.sync_wal);
  log_number_ = number;
}

Status DBImpl::SwitchMemTable() {
  if (diskless_) {
    // The writes of the next MemTable start in a new group.
    SealWalGroup();
    mem_wal_start_ = next_wal_id_;
    imm_last_sequence_ = versions_->last_sequence();
  } else {
    Status s = SwitchLogFile();
    if (!s.ok()) {
      return s;
    }
  }
  mem_->MarkImmutable();
  imm_ = std::move(mem_);
  mem_ = MemTable::Create(resources_->icmp);
  InstallSuperVersion();
  bg_cv_.notify_all();
  return Status::OK();
}

Status DBImpl::SwitchLogFile() {
  // The full log is made durable before a newer one exists, so only the
  // newest log can lose its end in a crash, and Sync() covers the writes of
  // the immutable MemTable too.
  Status s = log_->Sync();
  if (!s.ok()) {
    SetBackgroundError(s);
    return s;
  }
  const FileNumber number = versions_->NewFileNumber();
  std::unique_ptr<WritableFile> file;
  s = CreateLogFile(number, &file);
  if (!s.ok()) {
    return s;  // nothing changed; a later write tries again
  }
  // From here on the old log has its final size. The manifest learns that
  // size and the name of the new log before the new log gets its first record,
  // so Open notices if one of them is missing or cut.
  s = log_file_->Close();
  if (s.ok()) {
    VersionEdit edit;
    edit.closed_logs.emplace_back(log_number_, log_->bytes_written());
    edit.new_logs.push_back(number);
    s = versions_->LogAndApply(&edit);
  }
  if (!s.ok()) {
    // The edit may be on the disk, so the old log must not grow any more.
    // The new file stays for the same reason.
    SetBackgroundError(s);
    return s;
  }
  UseLogFile(number, std::move(file));
  return Status::OK();
}

void DBImpl::PublishSequence(SequenceNumber seq) {
  versions_->SetLastSequence(seq);
  visible_sequence_.store(seq, std::memory_order_release);
}

Status DBImpl::Sync() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  if (read_only_) {
    return Status::OK();  // it writes nothing
  }
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  if (diskless_) {
    return WaitForWal(lock, versions_->last_sequence(), /*urgent=*/true);
  }
  Status s = log_->Sync();
  if (!s.ok()) {
    SetBackgroundError(s);
  }
  return s;
}

// ---------------------------------------------------------------------------
// The WAL of a diskless database
// ---------------------------------------------------------------------------

void DBImpl::SealWalGroup() {
  if (wal_group_buffer_.empty()) {
    return;
  }
  wal_sealed_.push_back(
      WalGroup{next_wal_id_++, std::move(wal_group_buffer_), wal_group_last_});
  wal_group_buffer_.clear();
  wal_group_.reset();
  wal_group_file_.reset();
  wal_work_cv_.notify_one();  // a sealed group is due at once
}

bool DBImpl::WaitForWalGroup(std::unique_lock<std::mutex>& lock) {
  const auto interval =
      std::chrono::milliseconds(options_.wal_upload_interval_ms);
  // An error of a flush or a compaction does not stop it: the groups hold
  // writes that no table has. One of an upload does (WalThread).
  while (true) {
    if (!wal_sealed_.empty()) {
      return true;
    }
    if (wal_group_buffer_.empty()) {
      if (wal_stop_) {
        return false;
      }
      wal_work_cv_.wait(lock);
      continue;
    }
    if (wal_stop_ || wal_wanted_ > wal_durable_) {
      return true;
    }
    const auto due = wal_last_upload_ + interval;
    if (std::chrono::steady_clock::now() >= due) {
      return true;
    }
    wal_work_cv_.wait_until(lock, due);
  }
}

void DBImpl::WalThread() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (WaitForWalGroup(lock)) {
    if (wal_sealed_.empty()) {
      SealWalGroup();
    }
    WalGroup group = std::move(wal_sealed_.front());
    wal_sealed_.pop_front();
    wal_last_upload_ = std::chrono::steady_clock::now();
    lock.unlock();
    Status s = UploadWalObject(group.id, group.log);
    lock.lock();
    if (!s.ok()) {
      // The object may exist (a lost answer): no later group may be uploaded,
      // since a replay stops at the first missing id.
      SetBackgroundError(s);
      break;
    }
    // Groups are uploaded in order, so every write up to group.last is.
    wal_durable_ = group.last;
    wal_uploaded_end_ = group.id + 1;
    if (options_.sync_wal) {
      visible_sequence_.store(group.last, std::memory_order_release);
    }
    wal_done_cv_.notify_all();
  }
}

Status DBImpl::UploadWalObject(uint64_t id, const std::string& log) const {
  const Status s = CreateObject(*options_.object_store,
                                WalObjectKey(options_.object_prefix, id),
                                EncodeWalObject(writer_, log), nullptr);
  if (s.is_already_exists()) {
    return Status::Fenced("WAL object " + std::to_string(id) +
                          " exists: another writer took the database over");
  }
  return s;
}

Status DBImpl::WaitForWal(std::unique_lock<std::mutex>& lock,
                          SequenceNumber seq, bool urgent) {
  if (urgent && seq > wal_wanted_) {
    wal_wanted_ = seq;
    wal_work_cv_.notify_one();
  }
  wal_done_cv_.wait(lock,
                    [&] { return wal_durable_ >= seq || !bg_error_.ok(); });
  return wal_durable_ >= seq ? Status::OK() : bg_error_;
}

// ---------------------------------------------------------------------------
// Read path
// ---------------------------------------------------------------------------

void DBImpl::InstallSuperVersion() {
  // May drop the last reference to an older Version, which deletes its
  // obsolete table files.
  sv_.Store(std::make_shared<const SuperVersion>(
      SuperVersion{resources_, mem_, imm_, versions_->current()}));
}

// Pins the sources first and reads the sequence number second; the order
// matters. A compaction keeps only the newest version of a key. A reader that
// took its sequence number first could find only versions newer than that
// number in the tables it pins later, and report a live key as absent.
//
// This way round, whatever a compaction dropped from the pinned tables is
// shadowed there by a newer version, which was published before the pin, so
// the reader sees that one. A write that went to a newer MemTable than the
// pinned one is missed, and so is every write after it: the reader sees the
// writes up to one moment, all of them and no other. A write that returned
// before the reader started is always among them.
DBImpl::Snapshot DBImpl::PinSnapshot() const {
  Snapshot snapshot;
  snapshot.sv = sv_.Load();
  snapshot.sequence = visible_sequence_.load(std::memory_order_acquire);
  return snapshot;
}

Status DBImpl::Get(std::string_view key, std::string* value) {
  if (closed_.load(std::memory_order_acquire)) {
    return ClosedError();
  }
  const Snapshot snapshot = PinSnapshot();
  const SuperVersion& sv = *snapshot.sv;
  const LookupKey lkey(key, snapshot.sequence);
  LookupResult result = sv.mem->Get(lkey, value);
  if (result == LookupResult::kNotPresent && sv.imm) {
    result = sv.imm->Get(lkey, value);
  }
  if (result == LookupResult::kNotPresent) {
    Status s = sv.version->Get(lkey, options_.comparator, value, &result);
    if (!s.ok()) {
      return s;
    }
  }
  if (result == LookupResult::kFound) {
    return Status::OK();
  }
  return Status::NotFound();
}

std::unique_ptr<Iterator> DBImpl::NewInternalIterator(
    const SuperVersion& sv, const KeyRange* range) const {
  // Newest source first (the merge breaks ties by recency).
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(sv.mem->NewIterator());
  if (sv.imm) {
    children.push_back(sv.imm->NewIterator());
  }
  const Comparator* const ucmp = options_.comparator;
  for (const auto& f : sv.version->files[0]) {
    if (range == nullptr ||
        (ucmp->Compare(f->largest_user_key(), range->start) >= 0 &&
         ucmp->Compare(f->smallest_user_key(), range->end) < 0)) {
      children.push_back(f->table().NewIterator());
    }
  }
  // A level below is one sorted sequence: its tables are opened as they are
  // needed.
  for (int level = 1; level < kNumLevels; ++level) {
    if (!sv.version->files[level].empty()) {
      children.push_back(
          NewLevelIterator(&sv.version->files[level], &resources_->icmp));
    }
  }
  return NewMergingIterator(&resources_->icmp, std::move(children));
}

std::unique_ptr<Iterator> DBImpl::Scan(std::string_view start_key,
                                       std::string_view end_key) {
  if (closed_.load(std::memory_order_acquire)) {
    return NewErrorIterator(ClosedError());
  }
  Snapshot snapshot = PinSnapshot();
  const KeyRange range{start_key, end_key};
  auto internal = NewInternalIterator(*snapshot.sv, &range);
  auto iter = NewDBIterator(std::move(snapshot.sv), std::move(internal),
                            options_.comparator, snapshot.sequence,
                            std::string(start_key), std::string(end_key));
  iter->SeekToFirst();
  return iter;
}

std::unique_ptr<Iterator> DBImpl::NewIterator() {
  if (closed_.load(std::memory_order_acquire)) {
    return NewErrorIterator(ClosedError());
  }
  Snapshot snapshot = PinSnapshot();
  auto internal = NewInternalIterator(*snapshot.sv, /*range=*/nullptr);
  return NewDBIterator(std::move(snapshot.sv), std::move(internal),
                       options_.comparator, snapshot.sequence, std::nullopt,
                       std::nullopt);
}

// ---------------------------------------------------------------------------
// Background work
// ---------------------------------------------------------------------------

void DBImpl::StartBackgroundThreads() {
  flush_thread_ = std::thread([this] { FlushThread(); });
  for (int i = 0; i < options_.max_background_compactions; ++i) {
    compaction_threads_.emplace_back([this] { CompactionThread(); });
  }
}

void DBImpl::FlushThread() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (true) {
    bg_cv_.wait(lock, [this] {
      return shutting_down_ || (bg_error_.ok() && imm_ != nullptr);
    });
    if (shutting_down_) {
      return;
    }
    BackgroundFlush(lock);
    bg_cv_.notify_all();
  }
}

void DBImpl::CompactionThread() {
  const LevelLimits limits = LevelLimits::Of(options_);
  // In an object store a rewrite costs a read and a write of each table: one
  // of Level 0 that overlaps nothing goes into Level 1 as it is.
  const bool move_level0 = options_.object_store != nullptr;
  std::unique_lock<std::mutex> lock(mutex_);
  while (!shutting_down_) {
    if (bg_error_.ok()) {
      if (manual_done_ < manual_requested_ && !manual_running_) {
        ManualCompaction(lock);
        bg_cv_.notify_all();
        continue;
      }
      if (!compactions_held_) {
        const std::optional<CompactionInputs> inputs =
            PickCompaction(*versions_->current(), options_.comparator, limits,
                           running_, move_level0);
        if (inputs) {
          Compact(lock, *inputs, /*manual=*/false);
          bg_cv_.notify_all();
          continue;
        }
      }
    }
    // Whatever may allow a compaction wakes this: a flush, the end of
    // another compaction, a request.
    bg_cv_.wait(lock);
  }
}

void DBImpl::BackgroundFlush(std::unique_lock<std::mutex>& lock) {
  if (diskless_ && options_.sync_wal) {
    // A table may hold only writes that readers can see: a compaction keeps
    // only the newest write of a key, and an older one may be the newest
    // that readers can see until the upload of its group. The group is
    // sealed, so it is uploaded at once.
    wal_done_cv_.wait(lock, [this] {
      return wal_durable_ >= imm_last_sequence_ || !bg_error_.ok();
    });
    if (!bg_error_.ok()) {
      return;
    }
  }
  const std::shared_ptr<MemTable> imm = imm_;
  const FileNumber number = versions_->NewFileNumber();
  // No switch happens while imm_ is set, so every WAL file before the
  // current one holds only entries of imm (or of tables already written);
  // so does every WAL object before the first of mem_.
  const FileNumber log_number = log_number_;
  const uint64_t wal_start = mem_wal_start_;

  lock.unlock();
  std::optional<FileMetaData> meta;
  TableIndexes indexes;
  Status s = lsm::FlushMemTable(*env_, dbname_, options_, *imm, number, &meta,
                                &indexes);
  const uint64_t bytes = meta ? meta->file_size : 0;
  lock.lock();

  if (s.ok()) {
    s = bg_error_;  // after an error of another thread nothing changes
  }
  if (s.ok()) {
    VersionEdit edit;
    if (meta) {
      edit.AddFile(0, std::move(*meta));
    }
    if (diskless_) {
      edit.wal_start = wal_start;
      edit.last_sequence = imm_last_sequence_;  // the last write of imm
    } else {
      edit.log_number = log_number;
    }
    // On failure the table stays: the manifest may already name it. The
    // next Open deletes it if it does not.
    s = versions_->LogAndApply(&edit, indexes);
  }
  if (s.ok() && diskless_) {
    // The flush makes garbage of a manifest and of WAL objects, which a
    // writer that has taken the database over may still use.
    s = ConfirmGarbage(lock);
  }
  if (!s.ok()) {
    SetBackgroundError(s);
    return;
  }
  imm_.reset();
  ++stats_.flushes;
  stats_.flush_bytes_written += bytes;
  InstallSuperVersion();
  RemoveObsoleteFiles(/*at_open=*/false);
}

void DBImpl::ManualCompaction(std::unique_lock<std::mutex>& lock) {
  // Each request flushed first, so these compactions serve all of them.
  const uint64_t ticket = manual_requested_;
  manual_running_ = true;
  compactions_held_ = true;
  const auto deepest_level = [this] {
    const auto version = versions_->current();
    int level = kNumLevels - 1;
    while (level > 1 && version->files[level].empty()) {
      --level;
    }
    return level;
  };
  for (int level = 0;; ++level) {
    // The whole level: no other compaction may use a table of it.
    bg_cv_.wait(lock, [this] {
      return running_.empty() || !bg_error_.ok() || shutting_down_;
    });
    if (!bg_error_.ok() || shutting_down_) {
      break;
    }
    if (level >= deepest_level()) {
      manual_done_ = ticket;
      break;
    }
    const std::optional<CompactionInputs> inputs =
        PickWholeLevel(*versions_->current(), options_.comparator, level,
                       /*moves=*/level > 0 || options_.object_store != nullptr);
    if (inputs) {
      Compact(lock, *inputs, /*manual=*/true);
    }
  }
  compactions_held_ = false;
  manual_running_ = false;
}

void DBImpl::Compact(std::unique_lock<std::mutex>& lock,
                     const CompactionInputs& inputs, bool manual) {
  Status s;
  CompactionResult result;
  uint64_t bytes_read = 0;
  for (const auto* tables : {&inputs.upper, &inputs.lower}) {
    for (const auto& f : *tables) {
      bytes_read += f->meta().file_size;
    }
  }
  // Moves alone take effect at once, so nothing can start meanwhile.
  if (!inputs.upper.empty()) {
    const std::shared_ptr<const Version> version = versions_->current();
    const uint64_t id = running_.Add(inputs);
    if (manual) {
      compactions_held_ = false;
      bg_cv_.notify_all();
    }
    lock.unlock();
    s = RunCompaction(
        *env_, dbname_, versions_->table_options(), options_.comparator,
        *version, inputs, TargetFileSize(options_),
        [this] {
          std::lock_guard<std::mutex> guard(mutex_);
          return versions_->NewFileNumber();
        },
        &result);
    lock.lock();
    if (manual) {
      compactions_held_ = true;
    }
    running_.Remove(id);
    if (s.ok()) {
      s = bg_error_;  // after an error of another thread nothing changes
    }
  }

  uint64_t bytes_written = 0;
  if (s.ok()) {
    // Applied to the Version of now: the inputs are still in it, and others
    // may have changed the rest.
    VersionEdit edit;
    const int output_level = inputs.level + 1;
    for (const auto& f : inputs.upper) {
      edit.DeleteFile(inputs.level, f->meta().number);
    }
    for (const auto& f : inputs.lower) {
      edit.DeleteFile(output_level, f->meta().number);
    }
    for (const auto& f : inputs.moved) {
      edit.DeleteFile(inputs.level, f->meta().number);
      edit.AddFile(output_level, f->meta());
    }
    for (auto& out : result.outputs) {
      bytes_written += out.file_size;
      edit.AddFile(output_level, std::move(out));
    }
    s = versions_->LogAndApply(&edit, result.indexes);
  }
  if (s.ok()) {
    // The inputs are deleted once the last reader drops them; in an object
    // store, also not before they are garbage for object_gc_delay_ms. Noted
    // before the mutex is released: another thread may confirm that garbage.
    for (const auto* tables : {&inputs.upper, &inputs.lower}) {
      for (const auto& f : *tables) {
        if (diskless_) {
          held_tables_[f->meta().number] = f;
        } else {
          f->MarkObsolete();
        }
      }
    }
    if (diskless_) {
      // If another writer has taken the database over, its tables may still
      // use the inputs.
      s = ConfirmGarbage(lock);
    }
  }
  if (!s.ok()) {
    SetBackgroundError(s);
    return;
  }
  ++stats_.compactions;
  stats_.compaction_entries_dropped += result.stats.entries_dropped;
  stats_.compaction_tables_moved += inputs.moved.size();
  stats_.compaction_bytes_read += bytes_read;
  stats_.compaction_bytes_written += bytes_written;
  InstallSuperVersion();
  RemoveObsoleteFiles(/*at_open=*/false);
}

// ---------------------------------------------------------------------------
// Maintenance
// ---------------------------------------------------------------------------

Status DBImpl::FlushMemTable() {
  if (read_only_) {
    return ReadOnlyError();
  }
  std::unique_lock<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  Status s = MakeRoomForWrite(lock, /*force=*/true);
  if (!s.ok()) {
    return s;
  }
  bg_cv_.wait(lock, [this] {
    return imm_ == nullptr || !bg_error_.ok() || shutting_down_;
  });
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  return imm_ == nullptr ? Status::OK() : ClosedError();
}

Status DBImpl::CompactAll() {
  if (read_only_) {
    return ReadOnlyError();
  }
  Status s = FlushMemTable();
  if (!s.ok()) {
    return s;
  }
  std::unique_lock<std::mutex> lock(mutex_);
  const uint64_t ticket = ++manual_requested_;
  bg_cv_.notify_all();
  bg_cv_.wait(lock, [this, ticket] {
    return manual_done_ >= ticket || !bg_error_.ok() || shutting_down_;
  });
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  return manual_done_ >= ticket ? Status::OK() : ClosedError();
}

EngineStats DBImpl::GetStats() {
  std::lock_guard<std::mutex> lock(mutex_);
  EngineStats stats = stats_;
  const auto version = versions_->current();
  stats.level0_files = version->NumFiles(0);
  stats.level1_files = version->NumFiles(1);
  stats.levels.resize(kNumLevels);
  for (int level = 0; level < kNumLevels; ++level) {
    stats.levels[level].files = version->NumFiles(level);
    for (const auto& f : version->files[level]) {
      stats.levels[level].bytes += f->meta().file_size;
    }
  }
  // A replica has published the writes of the WAL objects after its
  // manifest too.
  stats.last_sequence = read_only_
                            ? visible_sequence_.load(std::memory_order_acquire)
                            : versions_->last_sequence();
  return stats;
}

Status DBImpl::CheckInvariants() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  const auto version = versions_->current();
  Status s = version->CheckInvariants(options_.comparator);
  if (!s.ok()) {
    return s;
  }
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : version->files[level]) {
      uint64_t size = 0;
      const std::string fname = TableFileName(dbname_, f->meta().number);
      s = env_->GetFileSize(fname, &size);
      if (!s.ok() || size != f->meta().file_size) {
        return Status::Corruption(fname +
                                  ": is live, but missing or of the "
                                  "wrong size");
      }
    }
  }
  for (const auto& [number, final_size] : versions_->live_logs()) {
    const std::string fname = WalFileName(dbname_, number);
    if (!env_->FileExists(fname)) {
      return Status::Corruption(fname + ": is live, but missing");
    }
  }
  if (read_only_) {
    return Status::OK();  // it publishes what it reads (db_replica.cc)
  }
  // With sync_wal, a diskless write is published once it is uploaded.
  const SequenceNumber published = diskless_ && options_.sync_wal
                                       ? wal_durable_
                                       : versions_->last_sequence();
  if (published != visible_sequence_.load(std::memory_order_acquire)) {
    return Status::Corruption("published sequence lags the last sequence");
  }
  return Status::OK();
}

Status DBImpl::Close() {
  if (closed_.exchange(true, std::memory_order_acq_rel)) {
    return ClosedError();
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    shutting_down_ = true;
    replica_stop_ = true;
  }
  bg_cv_.notify_all();
  replica_cv_.notify_all();
  if (replica_thread_.joinable()) {
    replica_thread_.join();
  }
  if (flush_thread_.joinable()) {
    flush_thread_.join();
  }
  for (std::thread& thread : compaction_threads_) {
    thread.join();
  }
  std::unique_lock<std::mutex> lock(mutex_);
  if (wal_thread_.joinable()) {
    // It uploads every group first: they hold the writes of the MemTables.
    wal_stop_ = true;
    wal_work_cv_.notify_all();
    lock.unlock();
    wal_thread_.join();
    lock.lock();
  }
  if (gc_thread_.joinable()) {
    gc_stop_ = true;
    gc_cv_.notify_all();
    lock.unlock();
    gc_thread_.join();
    lock.lock();
    // What is due now, also the WAL objects whose uploads Close waited for.
    // The rest stays in the manifest, for a later Open. An Open that failed
    // started no thread, and deletes nothing.
    CollectGarbage(lock);
  }
  Status s = bg_error_;
  if (log_) {
    Status ls = log_->Sync();
    log_.reset();
    Status cs = log_file_->Close();
    if (s.ok()) {
      s = ls.ok() ? cs : ls;
    }
    log_file_.reset();
  }
  db_lock_.reset();
  return s;
}

}  // namespace lsm
