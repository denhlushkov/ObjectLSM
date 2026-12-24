// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/checkpoint.h"

#include <set>
#include <utility>

#include "db/object_log.h"

namespace lsm {

std::string CheckpointObjectDir(const std::string& prefix) {
  return prefix + "checkpoint/";
}

std::string CheckpointObjectKey(const std::string& prefix,
                                const std::string& name) {
  return CheckpointObjectDir(prefix) + name;
}

Status CheckCheckpointName(const std::string& name) {
  if (name.empty() || name.size() > kMaxCheckpointNameSize) {
    return Status::InvalidArgument("a checkpoint name has 1 to 128 characters");
  }
  const char first = name[0];
  if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') ||
        (first >= '0' && first <= '9'))) {
    return Status::InvalidArgument(
        "a checkpoint name starts with a letter or a digit");
  }
  for (const char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    if (!ok) {
      return Status::InvalidArgument(
          "a checkpoint name has letters, digits, '.', '_' and '-' only");
    }
  }
  return Status::OK();
}

Status ListCheckpointNames(ObjectStore& store, const std::string& prefix,
                           std::vector<std::string>* names) {
  names->clear();
  const std::string dir = CheckpointObjectDir(prefix);
  std::vector<ObjectInfo> objects;
  Status s = store.List(dir, "", &objects);
  if (!s.ok()) {
    return s;
  }
  for (const ObjectInfo& object : objects) {
    std::string name = object.key.substr(dir.size());
    if (CheckCheckpointName(name).ok()) {
      names->push_back(std::move(name));
    }
  }
  return Status::OK();
}

Status ReadCheckpoint(ObjectStore& store, const std::string& prefix,
                      const std::string& name, VersionEdit* state,
                      std::string* data_out) {
  const std::string key = CheckpointObjectKey(prefix, name);
  std::string data;
  Status s = store.Get(key, &data);
  if (s.is_not_found()) {
    return Status::InvalidArgument(key + ": no such checkpoint");
  }
  if (s.ok()) {
    s = DecodeManifestObject(data, state);
  }
  if (s.ok() && (!state->writer || !state->wal_start || !state->last_sequence ||
                 !state->next_file_number || !state->table_store_id ||
                 !state->garbage.empty())) {
    s = Status::Corruption("not the state of a checkpoint");
  }
  if (s.ok()) {
    std::set<uint32_t> origins;
    for (const Origin& origin : state->origins) {
      origins.insert(origin.id);
    }
    for (const ExternalTable& table : state->external_tables) {
      if (origins.count(table.origin) == 0) {
        s = Status::Corruption("names a table of an origin that it lacks");
      }
    }
  }
  if (s.is_corruption()) {
    return Status::Corruption(key + ": " + s.message());
  }
  if (s.ok() && data_out != nullptr) {
    *data_out = std::move(data);
  }
  return s;
}

}  // namespace lsm
