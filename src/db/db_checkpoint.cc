// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Checkpoints of a diskless database (docs/OBJECT_STORE.md 8.3): the part
// of DBImpl that makes them, keeps their tables, and opens one.
//
// A checkpoint names tables of the writer's state when it was made. The
// writer keeps every table that a checkpoint it knows of names: the garbage
// thread skips such a table (TableProtected), also once a compaction made it
// garbage, until the checkpoint is deleted. The writer learns of the
// checkpoints at Open, and again when it deletes one, by listing them. A
// clone copies the checkpoint that it starts from under a new name and then
// checks that the original still exists: so a listing after the original's
// deletion finds the copy, and the tables stay.
//
// A writer that has been taken over may still write a checkpoint after the
// new writer listed them, which then does not keep its tables. So the old
// one checks, after the write, that no newer manifest exists, and deletes
// the checkpoint if one does.

#include <algorithm>
#include <set>
#include <utility>

#include "db/checkpoint.h"
#include "db/db_impl.h"
#include "db/object_log.h"

namespace lsm {

namespace {

Status NotDisklessError() {
  return Status::NotSupported(
      "checkpoints are of a database in an object store, without a "
      "directory");
}

Status ClosedError() { return Status::InvalidArgument("engine is closed"); }

std::vector<FileNumber> TablesOf(const VersionEdit& state) {
  std::vector<FileNumber> tables;
  tables.reserve(state.new_files.size());
  for (const auto& [level, meta] : state.new_files) {
    tables.push_back(meta.number);
  }
  return tables;
}

std::set<uint32_t> OriginsOf(const VersionEdit& state) {
  std::set<uint32_t> origins;
  for (const ExternalTable& table : state.external_tables) {
    origins.insert(table.origin);
  }
  return origins;
}

}  // namespace

Status DBImpl::CreateCheckpoint(const std::string& name) {
  Status s = CheckCheckpointName(name);
  if (!s.ok()) {
    return s;
  }
  if (!diskless_) {
    return NotDisklessError();
  }
  if (read_only_) {
    return Status::NotSupported("a read-only replica makes no checkpoint");
  }
  std::lock_guard<std::mutex> guard(checkpoint_mutex_);
  // Then every write that returned before the call is in a table.
  s = FlushMemTable();
  if (!s.ok()) {
    return s;
  }
  ObjectStore& store = *options_.object_store;
  const std::string key = CheckpointObjectKey(options_.object_prefix, name);
  std::unique_lock<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  if (!bg_error_.ok()) {
    return bg_error_;
  }
  KnownCheckpoint known;
  const auto it = checkpoints_.find(name);
  if (it != checkpoints_.end()) {
    if (it->second.confirmed) {
      return Status::AlreadyExists(key + ": the checkpoint exists");
    }
    known = it->second;  // an attempt whose outcome nobody knows
  }
  const VersionEdit state = versions_->CheckpointState();
  // Its tables stay from now on, also once a compaction replaces them.
  for (const FileNumber table : TablesOf(state)) {
    known.tables.push_back(table);
  }
  known.origins.merge(OriginsOf(state));
  std::sort(known.tables.begin(), known.tables.end());
  known.tables.erase(std::unique(known.tables.begin(), known.tables.end()),
                     known.tables.end());
  SetCheckpoint(name, known);
  lock.unlock();
  std::string existing;
  s = CreateObject(store, key, EncodeManifestObject(state), &existing);
  lock.lock();
  if (s.is_already_exists()) {
    // Some other state holds the name: keep the tables that it names.
    VersionEdit other;
    if (DecodeManifestObject(existing, &other).ok()) {
      SetCheckpoint(name,
                    KnownCheckpoint{TablesOf(other), OriginsOf(other), true});
    }
    return Status::AlreadyExists(key + ": the checkpoint exists");
  }
  if (!s.ok()) {
    return s;  // it may exist: its tables stay
  }
  s = CheckNoNewerWriter(lock);
  if (s.is_fenced()) {
    // The writer that took the database over may have listed the
    // checkpoints before this one existed, and then does not keep its
    // tables.
    SetBackgroundError(s);
    lock.unlock();
    store.Delete(key).IgnoreError();
    lock.lock();
    SetCheckpoint(name, std::nullopt);
    return s;
  }
  if (!s.ok()) {
    return s;  // it exists, but whether this writer still owns it is unknown
  }
  SetCheckpoint(name, KnownCheckpoint{TablesOf(state), OriginsOf(state), true});
  return Status::OK();
}

Status DBImpl::DeleteCheckpoint(const std::string& name) {
  Status s = CheckCheckpointName(name);
  if (!s.ok()) {
    return s;
  }
  if (!diskless_) {
    return NotDisklessError();
  }
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  std::lock_guard<std::mutex> guard(checkpoint_mutex_);
  s = options_.object_store->Delete(
      CheckpointObjectKey(options_.object_prefix, name));
  if (!s.ok() || read_only_) {
    return s;  // a writer learns of it at its next Open
  }
  // Copies that clones made of it keep its tables: the listing finds them
  // before the tables go.
  std::unique_lock<std::mutex> lock(mutex_);
  s = LoadCheckpoints(lock);
  const auto it = checkpoints_.find(name);
  if (s.ok() && it != checkpoints_.end() && !it->second.confirmed) {
    SetCheckpoint(name, std::nullopt);  // a failed attempt, not listed
  }
  return s;
}

Status DBImpl::ListCheckpoints(std::vector<std::string>* names) {
  names->clear();
  if (!diskless_) {
    return NotDisklessError();
  }
  if (closed_.load(std::memory_order_relaxed)) {
    return ClosedError();
  }
  return ListCheckpointNames(*options_.object_store, options_.object_prefix,
                             names);
}

Status DBImpl::LoadCheckpoints(std::unique_lock<std::mutex>& lock) {
  ObjectStore& store = *options_.object_store;
  const std::string& prefix = options_.object_prefix;
  std::set<std::string> known;
  for (const auto& [name, checkpoint] : checkpoints_) {
    if (checkpoint.confirmed) {
      known.insert(name);
    }
  }
  lock.unlock();
  std::vector<std::string> names;
  Status s = ListCheckpointNames(store, prefix, &names);
  std::map<std::string, VersionEdit> found;
  for (size_t i = 0; s.ok() && i < names.size(); ++i) {
    if (known.count(names[i]) > 0) {
      continue;
    }
    VersionEdit state;
    s = ReadCheckpoint(store, prefix, names[i], &state);
    if (s.is_invalid_argument()) {
      s = Status::OK();  // deleted since the listing
    } else if (s.ok()) {
      found.emplace(names[i], std::move(state));
    }
  }
  lock.lock();
  if (!s.ok()) {
    return s;
  }
  for (const auto& [name, state] : found) {
    SetCheckpoint(name,
                  KnownCheckpoint{TablesOf(state), OriginsOf(state), true});
  }
  const std::set<std::string> listed(names.begin(), names.end());
  std::vector<std::string> gone;
  for (const auto& [name, checkpoint] : checkpoints_) {
    // The write of an attempt that failed may still arrive.
    if (checkpoint.confirmed && listed.count(name) == 0) {
      gone.push_back(name);
    }
  }
  for (const std::string& name : gone) {
    SetCheckpoint(name, std::nullopt);
  }
  return Status::OK();
}

void DBImpl::SetCheckpoint(const std::string& name,
                           std::optional<KnownCheckpoint> checkpoint) {
  std::vector<FileNumber> old;
  const auto it = checkpoints_.find(name);
  if (it != checkpoints_.end()) {
    old = std::move(it->second.tables);
    checkpoints_.erase(it);
  }
  if (checkpoint) {
    for (const FileNumber table : checkpoint->tables) {
      ++protected_tables_[table];
    }
    checkpoints_.emplace(name, std::move(*checkpoint));
  }
  std::set<uint64_t> released;
  for (const FileNumber table : old) {
    const auto p = protected_tables_.find(table);
    if (--p->second == 0) {
      protected_tables_.erase(p);
      released.insert(table.value);
    }
  }
  if (!released.empty()) {
    versions_->RenewTableGarbage(released, WallClockMs());
    gc_cv_.notify_one();
  }
}

std::chrono::milliseconds CheckpointRelistInterval(const Options& options) {
  return std::chrono::milliseconds(
      std::clamp(options.object_gc_delay_ms, 1000, 60000));
}

void DBImpl::RelistCheckpoints(std::unique_lock<std::mutex>& lock) {
  const auto now = std::chrono::steady_clock::now();
  if (now - checkpoints_listed_ < CheckpointRelistInterval(options_)) {
    return;
  }
  checkpoints_listed_ = now;
  if (checkpoints_.empty() || bg_error_.is_fenced()) {
    return;  // nothing to let go of
  }
  // CreateCheckpoint and DeleteCheckpoint list them anyway: skip a round
  // while one runs. It comes before mutex_, so this one must not wait.
  std::unique_lock<std::mutex> guard(checkpoint_mutex_, std::try_to_lock);
  if (guard.owns_lock()) {
    LoadCheckpoints(lock).IgnoreError();  // tried again a round later
  }
}

bool DBImpl::ReleaseOrigins(std::unique_lock<std::mutex>& lock) {
  std::vector<Origin> unused;
  for (const auto& [id, origin] : versions_->origins()) {
    const uint32_t origin_id = id;
    const bool kept = std::any_of(
        checkpoints_.begin(), checkpoints_.end(), [origin_id](const auto& c) {
          return c.second.origins.count(origin_id) > 0;
        });
    if (!kept && !versions_->OriginUsed(id)) {
      unused.push_back(origin);
    }
  }
  // No table can be of them again: a clone gets tables of other databases
  // only when it is made.
  bool ok = true;
  for (const Origin& origin : unused) {
    lock.unlock();
    const Status s = options_.object_store->Delete(
        CheckpointObjectKey(origin.prefix, origin.anchor));
    lock.lock();
    if (s.ok()) {
      versions_->DropOrigin(origin.id);
    } else {
      ok = false;
    }
  }
  return ok;
}

Status DBImpl::OpenCheckpoint() {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string key =
      CheckpointObjectKey(options_.object_prefix, options_.checkpoint);
  VersionEdit state;
  Status s = ReadCheckpoint(*options_.object_store, options_.object_prefix,
                            options_.checkpoint, &state);
  if (!s.ok()) {
    return s;
  }
  s = versions_->Follow(state);
  if (s.is_corruption()) {
    return Status::Corruption(key + ": " + s.message());
  }
  if (!s.ok()) {
    return s;
  }
  mem_ = MemTable::Create(resources_->icmp);
  visible_sequence_.store(*state.last_sequence, std::memory_order_release);
  InstallSuperVersion();
  return Status::OK();
}

}  // namespace lsm
