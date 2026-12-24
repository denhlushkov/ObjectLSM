// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A read-only replica of a diskless database (Options::read_only;
// docs/OBJECT_STORE.md 8.2): the part of DBImpl that follows a writer.
//
// The replica holds the Version of the manifest that it follows, and a
// MemTable with the writes of the WAL objects from that manifest's WAL start
// on. To catch up, it lists the manifests after its own: if there is one, it
// follows the newest (Follow keeps the tables that it shares with the old
// state open) and builds the MemTable again from the WAL objects that it has
// read already. Then it reads the WAL objects after the last one it read,
// and adds their writes to the MemTable.
//
// A listing costs far more than a GET, and most catch-ups find nothing new.
// So in the background only manifests are listed: the ids of WAL objects
// have no gaps, so the replica asks for the next one by its key, and
// NotFound means that there is none yet. That cannot tell a lost object from
// one that is not written, so Open and Refresh list the WAL objects as well.
//
// Sequence numbers are not in the WAL: a write gets the next number after
// the last write of the manifest, as at the writer, so both number every
// write alike. A replica publishes the last number before the state that
// holds it: a table of the new manifest may hold a later version of a key
// than the old state, and a compaction may have dropped the older one, so a
// reader with the new state and the old number could find nothing.
//
// The writer deletes garbage object_gc_delay_ms after it became garbage
// (8.1). A replica that is late finds a WAL object or a table gone: then a
// newer manifest exists, which it follows instead, and tries again.

#include <algorithm>
#include <chrono>

#include "db/db_impl.h"
#include "db/object_log.h"
#include "db/write_batch_internal.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace lsm {

namespace {

// How often one catch-up starts over because the writer moved on meanwhile.
constexpr int kMaxCatchUpAttempts = 100;

// How many WAL objects a catch-up in the background asks for by key before it
// lists the rest. It bounds a catch-up, which holds the mutex: a listing
// ends, but a writer may upload objects as fast as the replica reads them.
constexpr int kMaxWalObjectsByKey = 16;

// The records of a whole log (of a WAL object). Corruption, naming the
// object, for a damaged log or one cut short; NotSupported for a newer
// format.
Status ReadWholeLog(std::string_view log, const std::string& name,
                    std::vector<wal::Record>* records) {
  records->clear();
  auto file = NewStringSequentialFile(log);
  wal::Reader reader(file.get());
  wal::Record record;
  while (reader.ReadRecord(&record)) {
    records->push_back(std::move(record));
  }
  if (reader.status().is_corruption()) {
    return Status::Corruption(name + ": " + reader.status().message());
  }
  if (!reader.status().ok()) {
    return reader.status();
  }
  if (reader.end() == wal::LogEnd::kTornTail) {
    return Status::Corruption(name + ": is cut short");
  }
  return Status::OK();
}

// Adds the writes of records to mem, numbered after *last_sequence, which
// it advances. On failure mem may hold some of them.
Status ApplyRecords(const std::vector<wal::Record>& records,
                    const std::string& name, MemTable& mem,
                    SequenceNumber* last_sequence) {
  for (const wal::Record& record : records) {
    const bool batch = record.type == wal::RecordType::kBatch;
    const uint64_t count = batch ? wal::BatchCount(record.value) : 1;
    if (count > kMaxSequenceNumber - *last_sequence) {
      return Status::Corruption(name + ": sequence numbers exhausted");
    }
    const SequenceNumber first = *last_sequence + 1;
    Status s = batch ? InsertBatch(record.value, first, mem)
                     : mem.Add(first, wal::ToValueType(record.type), record.key,
                               record.value);
    if (!s.ok()) {
      return s;
    }
    *last_sequence += count;
  }
  return Status::OK();
}

// Both for a WAL object that the replica read before.
Status ApplyObject(const std::string& data, const std::string& name,
                   MemTable& mem, SequenceNumber* last_sequence) {
  WalObject object;
  std::vector<wal::Record> records;
  Status s = DecodeWalObject(data, &object);
  if (s.ok()) {
    s = ReadWholeLog(object.log, name, &records);
  }
  return s.ok() ? ApplyRecords(records, name, mem, last_sequence) : s;
}

}  // namespace

Status DBImpl::RecoverReplica() {
  if (!options_.checkpoint.empty()) {
    return OpenCheckpoint();  // a state that never changes: no thread
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Status s = CatchUp(/*list_wal=*/true);
  if (!s.ok()) {
    return s;
  }
  if (options_.replica_refresh_ms > 0) {
    replica_thread_ = std::thread([this] { ReplicaThread(); });
  }
  return Status::OK();
}

Status DBImpl::Refresh() {
  if (!read_only_) {
    return Status::NotSupported("Refresh is for a read-only replica");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_.load(std::memory_order_relaxed)) {
    return Status::InvalidArgument("engine is closed");
  }
  if (!options_.checkpoint.empty()) {
    return Status::OK();
  }
  return CatchUp(/*list_wal=*/true);
}

void DBImpl::ReplicaThread() {
  const std::chrono::milliseconds longest(options_.replica_refresh_ms);
  const std::chrono::milliseconds shortest(
      std::min(options_.replica_min_refresh_ms, options_.replica_refresh_ms));
  std::unique_lock<std::mutex> lock(mutex_);
  std::chrono::milliseconds interval = shortest;
  uint64_t manifest = replica_manifest_;
  uint64_t wal_next = replica_wal_next_;
  while (
      !replica_cv_.wait_for(lock, interval, [this] { return replica_stop_; })) {
    // An error is tried again at the next interval; Refresh reports it.
    CatchUp(/*list_wal=*/false).IgnoreError();
    // What a Refresh found meanwhile is a change too.
    const bool changed =
        replica_manifest_ != manifest || replica_wal_next_ != wal_next;
    manifest = replica_manifest_;
    wal_next = replica_wal_next_;
    interval = changed ? shortest : std::min(interval * 2, longest);
  }
}

Status DBImpl::CatchUp(bool list_wal) {
  for (int attempt = 0; attempt < kMaxCatchUpAttempts; ++attempt) {
    bool retry = false;
    Status s = FollowNewestManifest(&retry);
    if (s.ok() && !retry) {
      s = FollowWal(list_wal, &retry);
    }
    if (!s.ok() || !retry) {
      return s;
    }
  }
  return Status::IOError(options_.object_prefix +
                         ": the writer keeps changing the database before "
                         "the replica catches up");
}

Status DBImpl::FollowNewestManifest(bool* retry) {
  ObjectStore& store = *options_.object_store;
  const std::string& prefix = options_.object_prefix;
  // After a MemTable that failed halfway, the current manifest again.
  const uint64_t after =
      replica_rebuild_ ? replica_manifest_ - 1 : replica_manifest_;
  std::vector<uint64_t> manifests;
  Status s =
      ListLogObjects(store, ManifestObjectDir(prefix), after, &manifests);
  if (!s.ok()) {
    return s;
  }
  if (manifests.empty()) {
    return replica_manifest_ > 0
               ? Status::OK()
               : Status::InvalidArgument("the prefix \"" + prefix +
                                         "\" holds no database");
  }
  const uint64_t number = manifests.back();
  const std::string key = ManifestObjectKey(prefix, number);
  std::string data;
  s = store.Get(key, &data);
  if (s.is_not_found()) {
    *retry = true;  // a newer one replaced it, and it is garbage now
    return Status::OK();
  }
  VersionEdit snapshot;
  if (s.ok()) {
    s = DecodeManifestObject(data, &snapshot);
  }
  if (s.ok() && (!snapshot.wal_start || !snapshot.last_sequence)) {
    s = Status::Corruption("lacks the WAL start or the last sequence");
  }
  if (s.is_corruption()) {
    return Status::Corruption(key + ": " + s.message());
  }
  if (!s.ok()) {
    return s;
  }

  // The MemTable of the new state: the WAL objects that the replica has
  // read and the manifest does not cover.
  const uint64_t wal_start = *snapshot.wal_start;
  auto mem = MemTable::Create(resources_->icmp);
  SequenceNumber last = *snapshot.last_sequence;
  for (auto it = replica_wal_.lower_bound(wal_start); it != replica_wal_.end();
       ++it) {
    s = ApplyObject(it->second, WalObjectKey(prefix, it->first), *mem, &last);
    if (!s.ok()) {
      return s;
    }
  }
  s = versions_->Follow(snapshot);
  if (s.is_corruption()) {
    // A table that it names may be garbage already, of a newer manifest.
    std::vector<uint64_t> newer;
    if (ListLogObjects(store, ManifestObjectDir(prefix), number, &newer).ok() &&
        !newer.empty()) {
      *retry = true;
      return Status::OK();
    }
    return Status::Corruption(key + ": " + s.message());
  }
  if (!s.ok()) {
    return s;
  }
  replica_manifest_ = number;
  replica_rebuild_ = false;
  replica_wal_.erase(replica_wal_.begin(), replica_wal_.lower_bound(wal_start));
  replica_wal_next_ = std::max(replica_wal_next_, wal_start);
  mem_ = std::move(mem);
  visible_sequence_.store(last, std::memory_order_release);
  InstallSuperVersion();
  return Status::OK();
}

Status DBImpl::ReadNextWalObject(bool* found) {
  *found = false;
  const std::string key =
      WalObjectKey(options_.object_prefix, replica_wal_next_);
  std::string data;
  Status s = options_.object_store->Get(key, &data);
  if (s.is_not_found()) {
    return Status::OK();
  }
  if (!s.ok()) {
    return s;
  }
  WalObject object;
  s = DecodeWalObject(data, &object);
  if (s.is_corruption()) {
    return Status::Corruption(key + ": " + s.message());
  }
  if (!s.ok()) {
    return s;
  }
  if (object.writer.epoch < replica_wal_epoch_) {
    return Status::Corruption(key + ": of epoch " +
                              std::to_string(object.writer.epoch) +
                              ", out of order");
  }
  std::vector<wal::Record> records;
  s = ReadWholeLog(object.log, key, &records);
  if (!s.ok()) {
    return s;
  }
  // Into the MemTable that readers use: a write stays invisible to them
  // until its number is published below.
  SequenceNumber last = visible_sequence_.load(std::memory_order_relaxed);
  s = ApplyRecords(records, key, *mem_, &last);
  if (!s.ok()) {
    replica_rebuild_ = true;  // the MemTable holds part of the object
    return s;
  }
  visible_sequence_.store(last, std::memory_order_release);
  replica_wal_epoch_ = object.writer.epoch;
  replica_wal_.emplace(replica_wal_next_, std::move(data));
  ++replica_wal_next_;
  *found = true;
  return Status::OK();
}

Status DBImpl::FollowWal(bool list, bool* retry) {
  if (!list) {
    for (int i = 0; i < kMaxWalObjectsByKey; ++i) {
      bool found = false;
      Status s = ReadNextWalObject(&found);
      if (!s.ok() || !found) {
        return s;
      }
    }
  }
  ObjectStore& store = *options_.object_store;
  const std::string& prefix = options_.object_prefix;
  std::vector<uint64_t> ids;
  Status s =
      ListLogObjects(store, WalObjectDir(prefix), replica_wal_next_ - 1, &ids);
  if (!s.ok()) {
    return s;
  }
  std::string missing;
  for (const uint64_t id : ids) {
    const std::string key = WalObjectKey(prefix, id);
    if (id != replica_wal_next_) {
      missing = WalObjectKey(prefix, replica_wal_next_) + ": missing, but " +
                key + " exists";
      break;
    }
    bool found = false;
    s = ReadNextWalObject(&found);
    if (!s.ok()) {
      return s;
    }
    if (!found) {
      missing = key + ": listed, but missing";  // the manifests decide below
      break;
    }
  }
  if (!missing.empty()) {
    // A newer manifest moved the WAL start past it, and the writer deleted
    // it; or it is lost.
    std::vector<uint64_t> newer;
    s = ListLogObjects(store, ManifestObjectDir(prefix), replica_manifest_,
                       &newer);
    if (!s.ok()) {
      return s;
    }
    if (newer.empty()) {
      return Status::Corruption(missing);
    }
    *retry = true;
  }
  return Status::OK();
}

}  // namespace lsm
