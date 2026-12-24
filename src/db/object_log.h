// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The logs of a database that lives in an object store, with no directory
// (a diskless database; docs/OBJECT_STORE.md 6): its manifests and its WAL.
//
//   <prefix>manifest/00000000000000000042   a state of the database
//   <prefix>wal/00000000000000001337        a group of writes
//
// Numbers have 20 digits, so a listing returns them in numeric order. Both
// kinds of object are written once, in kIfAbsent mode, and never changed:
// of two writers that race for a number, one wins, and the other learns
// that it lost.
//
// A manifest object is a log (wal/log_format.h) of one record: a PUT with
// an empty key whose value is a VersionEdit with the whole state, among it
// its writer (epoch and id) and its WAL start. Its last sequence is the
// one of the last write below the WAL start: a replay numbers the writes
// from there on after it, exactly as the writer did, which a read-only
// replica relies on.
//
// A WAL object is a header and a log:
//
//   header := magic "LSMW" | format version u32 | epoch u64 | writer id
//             (kWriterIdSize bytes) | CRC32 of the bytes before it (u32)
//   (little-endian; kWalObjectHeaderSize bytes)
//
// The log is a log file as a local one (file header, then records) with the
// writes of the group. A fence, which a writer writes when it takes the
// database over, holds no records.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "db/version_edit.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr size_t kWriterIdSize = 32;  // NewDatabaseId()
inline constexpr uint32_t kWalObjectVersion = 1;
inline constexpr size_t kWalObjectHeaderSize = 4 + 4 + 8 + kWriterIdSize + 4;

// The directories (key prefixes) of the two kinds, and the key of one object.
std::string ManifestObjectDir(const std::string& prefix);
std::string WalObjectDir(const std::string& prefix);
std::string ManifestObjectKey(const std::string& prefix, uint64_t number);
std::string WalObjectKey(const std::string& prefix, uint64_t id);
// The number in a key that the functions above made under dir; false for
// every other key.
bool ParseLogObjectKey(std::string_view key, std::string_view dir,
                       uint64_t* number);

std::string EncodeManifestObject(const VersionEdit& snapshot);
// Corruption unless data is one whole record holding a version edit;
// NotSupported for a log of a newer format version.
Status DecodeManifestObject(std::string_view data, VersionEdit* snapshot);

// log: a log file; EmptyLog() for a fence.
// REQUIRES: writer.id has kWriterIdSize bytes.
std::string EncodeWalObject(const WriterTag& writer, std::string_view log);
std::string EmptyLog();
// The size of a fence: a WAL object that holds no writes. Every other WAL
// object is larger.
uint64_t FenceSize();
struct WalObject {
  WriterTag writer;
  std::string_view log;  // points into the data decoded
};
// Corruption for a damaged or short header; NotSupported for a newer
// version of it. The log is checked by its reader.
Status DecodeWalObject(std::string_view data, WalObject* object);

// A file that reads data, which must outlive it.
std::unique_ptr<SequentialFile> NewStringSequentialFile(std::string_view data);

// Writes key in kIfAbsent mode, and finds out whether the write took effect,
// also when its answer was lost (lsm/object_store.h): a write that fails is
// read back.
//  * OK: the key names exactly data, written now or by an earlier attempt of
//    this writer;
//  * AlreadyExists: the key names another object, which *existing (if not
//    null) receives;
//  * another error: the write did not take effect, or nobody can tell
//    because the read failed as well.
Status CreateObject(ObjectStore& store, const std::string& key,
                    std::string_view data, std::string* existing);

// The numbers above `after` of the objects in dir (ManifestObjectDir or
// WalObjectDir), in increasing order. Other keys in dir are skipped.
// sizes, if not null, receives the size of each.
Status ListLogObjects(ObjectStore& store, const std::string& dir,
                      uint64_t after, std::vector<uint64_t>* numbers,
                      std::vector<uint64_t>* sizes = nullptr);

// OK if no manifest of prefix is numbered above `number`; Fenced if one is:
// another writer has taken the database over.
Status CheckNoNewerManifest(ObjectStore& store, const std::string& prefix,
                            uint64_t number);

// Milliseconds since the Unix epoch by the wall clock: the time that
// garbage entries record (GarbageEntry::since_ms).
uint64_t WallClockMs();

}  // namespace lsm
