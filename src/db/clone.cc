// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// StorageEngine::CloneCheckpoint (docs/OBJECT_STORE.md 8.4): a new diskless
// database that starts with the state of a checkpoint of another one, and
// reads its tables where they are.
//
// The clone numbers those tables anew, from 2 on, and records for each one
// its origin and its number there (VersionEdit::external_tables); the
// tables that it writes itself get later numbers. Its tables may be of the
// source, or of the databases that the source's own tables were cloned
// from: each of them is an origin.
//
// In each origin, a checkpoint "anchor" keeps the tables for the clone:
// clone-<id>, where id is the clone's. In the source, it is a copy of the
// checkpoint; in an origin of the source, a copy of the source's anchor,
// which names every table of that origin that the source has, as a source
// never gets tables of another database after it is made. Once the copies
// are in, the clone checks that each original is still there, as it was.
// The writer of an origin learns of the checkpoints that are gone only by
// listing them, after the deletion; so it finds the copy then, and keeps
// the tables. Last, the clone's first manifest makes the clone: written in
// kIfAbsent mode, it fails if the prefix holds a database. A database that
// another process made at the prefix meanwhile may have deleted its own
// first manifest already, though; so the clone then looks at the newest
// manifest after its own. One of the clone (a writer opened it already) is
// fine; one of another database fails the clone, which deletes its
// manifest and its anchors.

#include <map>
#include <set>
#include <string>
#include <vector>

#include "db/checkpoint.h"
#include "db/db_impl.h"
#include "db/object_log.h"
#include "db/table_store.h"
#include "lsm/db.h"

namespace lsm {

namespace {

// The tables of a clone are numbered below 2^32, the range of its first
// writer (VersionSet::TakeOver), which never writes.
constexpr uint64_t kMaxClonedTables = (uint64_t{1} << 32) - 2;

// An anchor in an origin: a copy of `from`, at `to`.
struct AnchorCopy {
  std::string from;
  std::string to;
  std::string data;
};

// Deletes the anchors that a failed clone made.
void DeleteCopies(ObjectStore& store, const std::vector<AnchorCopy>& copies,
                  size_t count) {
  std::vector<std::string> keys;
  for (size_t i = 0; i < count; ++i) {
    keys.push_back(copies[i].to);
  }
  store.DeleteMany(keys, nullptr).IgnoreError();
}

// After the clone's first manifest: InvalidArgument if a newer manifest at
// prefix is of another database than the clone, whose id is `id`.
Status CheckNoOtherDatabase(ObjectStore& store, const std::string& prefix,
                            const std::string& id) {
  // A manifest that is deleted after the listing has a newer one.
  constexpr int kMaxAttempts = 100;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    std::vector<uint64_t> newer;
    Status s = ListLogObjects(store, ManifestObjectDir(prefix), 1, &newer);
    if (!s.ok() || newer.empty()) {
      return s;
    }
    const std::string key = ManifestObjectKey(prefix, newer.back());
    std::string data;
    s = store.Get(key, &data);
    if (s.is_not_found()) {
      continue;
    }
    VersionEdit state;
    if (s.ok()) {
      s = DecodeManifestObject(data, &state);
    }
    if (s.is_corruption()) {
      return Status::Corruption(key + ": " + s.message());
    }
    if (!s.ok()) {
      return s;
    }
    return state.table_store_id == id
               ? Status::OK()
               : Status::InvalidArgument("the prefix \"" + prefix +
                                         "\" holds a database");
  }
  return Status::IOError(prefix +
                         ": the manifests keep changing while the clone "
                         "looks at them");
}

}  // namespace

Status StorageEngine::CloneCheckpoint(const Options& options,
                                      const std::string& source_prefix,
                                      const std::string& checkpoint) {
  if (options.object_store == nullptr) {
    return Status::InvalidArgument(
        "a clone is a diskless database: options.object_store is null");
  }
  Status s = ValidateOptions(options);
  if (s.ok()) {
    s = CheckObjectPrefix(source_prefix);
  }
  if (s.ok()) {
    s = CheckCheckpointName(checkpoint);
  }
  if (!s.ok()) {
    return s;
  }
  ObjectStore& store = *options.object_store;
  const std::string& prefix = options.object_prefix;
  if (prefix == source_prefix) {
    return Status::InvalidArgument("the clone has the prefix of its source");
  }

  VersionEdit source;
  std::string data;
  s = ReadCheckpoint(store, source_prefix, checkpoint, &source, &data);
  if (!s.ok()) {
    return s;
  }
  if (source.comparator_name &&
      *source.comparator_name != options.comparator->Name()) {
    return Status::InvalidArgument("the source was created with comparator " +
                                   *source.comparator_name);
  }
  if (source.new_files.size() > kMaxClonedTables) {
    return Status::InvalidArgument("the checkpoint has too many tables");
  }

  // The state of the clone, and its anchors.
  const std::string id = NewDatabaseId();
  const std::string anchor = "clone-" + id;
  std::vector<AnchorCopy> copies;
  copies.push_back(AnchorCopy{CheckpointObjectKey(source_prefix, checkpoint),
                              CheckpointObjectKey(source_prefix, anchor),
                              data});
  VersionEdit clone;
  clone.origins.push_back(Origin{1, source_prefix, anchor});
  std::map<uint32_t, const Origin*> source_origins;
  for (const Origin& origin : source.origins) {
    source_origins.emplace(origin.id, &origin);
  }
  std::map<FileNumber, const ExternalTable*> source_external;
  for (const ExternalTable& table : source.external_tables) {
    source_external.emplace(table.number, &table);
  }
  std::map<uint32_t, uint32_t> origin_ids;  // of the source -> of the clone
  uint64_t next = 2;
  for (const auto& [level, meta] : source.new_files) {
    FileMetaData table = meta;
    table.number = FileNumber(next++);
    ExternalTable external{table.number, 1, meta.number};
    const auto it = source_external.find(meta.number);
    if (it != source_external.end()) {
      const Origin& origin = *source_origins.at(it->second->origin);
      const auto [ids, added] = origin_ids.emplace(
          origin.id, static_cast<uint32_t>(clone.origins.size() + 1));
      if (added) {
        if (origin.prefix == prefix) {
          return Status::InvalidArgument(
              "the clone has the prefix of a database that its tables are of");
        }
        const std::string from =
            CheckpointObjectKey(origin.prefix, origin.anchor);
        std::string anchor_data;
        s = store.Get(from, &anchor_data);
        if (s.is_not_found()) {
          s = Status::Corruption(
              from + ": missing, while the checkpoint names tables of it");
        }
        if (!s.ok()) {
          return s;
        }
        copies.push_back(AnchorCopy{
            from, CheckpointObjectKey(origin.prefix, anchor), anchor_data});
        clone.origins.push_back(Origin{ids->second, origin.prefix, anchor});
      }
      external.origin = ids->second;
      external.origin_number = it->second->origin_number;
    }
    clone.AddFile(level, std::move(table));
    clone.external_tables.push_back(external);
  }
  clone.comparator_name = options.comparator->Name();
  clone.table_store_id = id;
  clone.writer = WriterTag{1, NewDatabaseId()};
  clone.wal_start = 1;
  clone.log_number = FileNumber(0);
  clone.next_file_number = FileNumber(next);
  clone.last_sequence = *source.last_sequence;

  // The prefix must be free. The manifest's kIfAbsent write decides; this
  // spares the copies when it is not.
  std::vector<uint64_t> manifests;
  s = ListLogObjects(store, ManifestObjectDir(prefix), 0, &manifests);
  if (s.ok() && !manifests.empty()) {
    s = Status::InvalidArgument("the prefix \"" + prefix +
                                "\" holds a database");
  }
  if (s.ok()) {
    uint64_t size = 0;
    s = store.GetSize(IdentityObjectKey(prefix), &size);
    s = s.ok() ? Status::InvalidArgument(
                     "the prefix \"" + prefix +
                     "\" belongs to a database whose manifest is in a "
                     "directory")
        : s.is_not_found() ? Status::OK()
                           : s;
  }
  if (!s.ok()) {
    return s;
  }

  for (size_t i = 0; i < copies.size(); ++i) {
    s = CreateObject(store, copies[i].to, copies[i].data, nullptr);
    if (!s.ok()) {
      // Also the one whose write may have taken effect.
      DeleteCopies(store, copies, i + 1);
      return s;
    }
  }
  for (const AnchorCopy& copy : copies) {
    std::string now;
    s = store.Get(copy.from, &now);
    if (s.ok() && now != copy.data) {
      s = Status::NotFound(copy.from);
    }
    if (s.is_not_found()) {
      s = Status::InvalidArgument(copy.from + ": deleted while it was cloned");
    }
    if (!s.ok()) {
      DeleteCopies(store, copies, copies.size());
      return s;
    }
  }

  const std::string manifest = ManifestObjectKey(prefix, 1);
  s = CreateObject(store, manifest, EncodeManifestObject(clone), nullptr);
  if (s.is_already_exists()) {
    s = Status::InvalidArgument("the prefix \"" + prefix +
                                "\" holds a database");
  }
  if (s.ok()) {
    s = CheckNoOtherDatabase(store, prefix, id);
    if (s.is_invalid_argument()) {
      // Nobody reads it: the other database's manifest is newer.
      store.Delete(manifest).IgnoreError();
    }
  }
  if (s.ok() || !s.is_invalid_argument()) {
    // An error may hide a manifest that took effect, or a clone that a
    // writer opened already: both need the anchors.
    return s;
  }
  DeleteCopies(store, copies, copies.size());
  return s;
}

}  // namespace lsm
