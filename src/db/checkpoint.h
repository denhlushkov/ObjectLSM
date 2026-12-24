// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Checkpoints of a diskless database (docs/OBJECT_STORE.md 8.3):
//
//   <prefix>checkpoint/<name>   a state of the database that stays
//
// A checkpoint object has the format of a manifest object (db/object_log.h),
// without garbage: the state of the writer that made it, right after a
// flush, so that its tables hold every write up to its last sequence and it
// has no WAL to replay. The writer keeps every table that a checkpoint
// names; a replica can open it (Options::checkpoint), and a new database can
// start from it without copying a table (a clone).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "db/version_edit.h"
#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr size_t kMaxCheckpointNameSize = 128;

std::string CheckpointObjectDir(const std::string& prefix);
std::string CheckpointObjectKey(const std::string& prefix,
                                const std::string& name);

// OK for 1 to kMaxCheckpointNameSize letters, digits, '.', '_' and '-',
// the first a letter or a digit; InvalidArgument otherwise.
Status CheckCheckpointName(const std::string& name);

// The names of the checkpoints of prefix, in byte order. Keys under the
// directory that are not a valid name are skipped.
Status ListCheckpointNames(ObjectStore& store, const std::string& prefix,
                           std::vector<std::string>* names);

// Reads checkpoint `name`, and its bytes into *data if not null:
// InvalidArgument if it does not exist, Corruption (naming it) if it is
// damaged or not a whole state.
Status ReadCheckpoint(ObjectStore& store, const std::string& prefix,
                      const std::string& name, VersionEdit* state,
                      std::string* data = nullptr);

}  // namespace lsm
