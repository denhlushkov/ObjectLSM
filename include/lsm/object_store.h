// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Object storage: the interface through which the engine keeps its files in
// an object store such as Amazon S3 or an S3-compatible service. The design
// is in docs/OBJECT_STORE.md.
//
// Model. A store holds objects: byte strings named by keys. An object is
// written whole by one writer and never changed in place; it can only be
// replaced whole, or deleted. Keys form one flat name space: "/" is an
// ordinary character to the store, and listing is by key prefix, in the byte
// order of the keys.
//
// Contract (every implementation; tests/object_store_test.cc runs each rule
// against each implementation):
//
//  * A key is 1 to 1024 bytes of valid UTF-8 without control characters
//    (U+0000..U+001F and U+007F). A call with any other key fails with
//    InvalidArgument and does nothing. An implementation may refuse more
//    keys with InvalidArgument, and must say which (see NewLocalObjectStore).
//  * Atomic writes. An object becomes visible only when its writer's
//    Close() succeeds, and then whole: a reader sees the previous object (or
//    none) or the new one, never a mix or a part of one.
//  * Strong consistency. Once a write or a delete has succeeded, every call
//    that starts later, in any thread or process, sees it.
//  * Durability. A write or delete that succeeded survives a crash of the
//    process and of the machine.
//  * Conditional writes. Of the writers in WriteMode::kIfAbsent that race
//    for one key, at most one succeeds; the others fail with AlreadyExists
//    and change nothing. A write in kIfAbsent mode to a key that names an
//    object when it closes fails the same way.
//  * A missing object: GetRange and GetSize fail with NotFound. Delete and
//    DeleteMany succeed: deleting is idempotent, so a retried delete is harmless.
//  * Lost answers. A write or delete that fails with IOError may still have
//    taken effect: the request may have reached the store while its answer
//    was lost. A caller that must know reads back. In particular, a retried
//    kIfAbsent write can fail with AlreadyExists because its first attempt
//    succeeded.
//  * A call that fails leaves its output empty: no writer, no data, a size
//    of 0, an empty list.
//  * Every method of a store may be called from several threads at once. A
//    writer is used by one thread at a time. A store outlives its writers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// The longest key a store accepts, in bytes.
inline constexpr size_t kMaxObjectKeySize = 1024;

enum class WriteMode {
  // The new object replaces any object that has the key.
  kOverwrite,
  // The write succeeds only if no object has the key when it closes.
  kIfAbsent,
};

// Writes one object. Nothing is visible until Close() succeeds; destroying a
// writer that was not closed abandons its object.
class ObjectWriter {
 public:
  virtual ~ObjectWriter() = default;
  virtual Status Append(std::string_view data) = 0;
  // Publishes the object. After Close(), Append fails with IOError, and
  // Close returns what the first Close returned.
  virtual Status Close() = 0;
};

struct ObjectInfo {
  std::string key;
  uint64_t size = 0;

  friend bool operator==(const ObjectInfo& a, const ObjectInfo& b) {
    return a.key == b.key && a.size == b.size;
  }
};

class ObjectStore {
 public:
  virtual ~ObjectStore() = default;

  // Starts writing an object. The key is checked here; whether it is free
  // (kIfAbsent) is checked when the writer closes.
  virtual Status NewWriter(const std::string& key, WriteMode mode,
                           std::unique_ptr<ObjectWriter>* result) = 0;

  // Replaces *data with up to n bytes of the object, from offset on. *data
  // is shorter than n only at the end of the object; from an offset at or
  // past the end it is empty. All bytes come from one version of the object.
  virtual Status GetRange(const std::string& key, uint64_t offset, size_t n,
                          std::string* data) = 0;

  virtual Status GetSize(const std::string& key, uint64_t* size) = 0;

  // Replaces *result with the objects whose keys start with prefix and are
  // greater than start_after (bytewise), in the byte order of their keys.
  // Either argument may be empty. Neither has to be a valid key, but each
  // must be at most kMaxObjectKeySize bytes of valid UTF-8 without control
  // characters.
  virtual Status List(const std::string& prefix, const std::string& start_after,
                      std::vector<ObjectInfo>* result) = 0;

  virtual Status Delete(const std::string& key) = 0;

  // Deletes several objects, in fewer requests where the store can: S3 takes
  // 1000 keys at once. Here it calls Delete for each key; a store that
  // passes its calls on to another should pass this one on too.
  //
  // Not atomic. OK if every object is gone. InvalidArgument if a key is
  // invalid by the rules above; nothing is deleted then. After any other
  // error the first one is returned, and the rest of the objects are deleted
  // all the same. *failed, if not null, is replaced with the keys whose
  // deletion failed; as with Delete, such an object may be gone or not.
  virtual Status DeleteMany(const std::vector<std::string>& keys,
                            std::vector<std::string>* failed);

  // Helpers built on the calls above.
  //
  // Writes a whole object.
  Status Put(const std::string& key, std::string_view data,
             WriteMode mode = WriteMode::kOverwrite);
  // Replaces *data with the whole object.
  Status Get(const std::string& key, std::string* data);
};

// Checks a key against the contract above: OK or InvalidArgument.
Status CheckObjectKey(std::string_view key);

// Whether the store keeps the rule of conditional writes, which a database
// without a directory relies on to have one writer: some S3-compatible
// services ignore "If-None-Match: *" and replace the object. Writes the
// object `key` twice in kIfAbsent mode, checks that the second write fails
// with AlreadyExists and changed nothing, and deletes it. OK if so;
// NotSupported if the store broke the rule; InvalidArgument if the key
// names another object already (the object of an earlier check that could
// not delete it is reused); otherwise the error of a request.
Status CheckConditionalWrites(ObjectStore& store, const std::string& key);

// A store that keeps its objects in memory, for tests and for fault
// injection. Its objects live as long as the store.
std::unique_ptr<ObjectStore> NewMemObjectStore();

// A store that keeps its objects as files under the directory dir, which it
// creates if needed. Several stores, in this process or in others, may use
// one directory at once.
//
//  * Each part of a key between slashes becomes a file or directory name,
//    with every byte other than a-z, 0-9, "_" and "-" escaped as "%XX", so
//    keys that differ only in case stay apart on Windows. A key with a part
//    longer than kMaxLocalKeyPartSize bytes once escaped is refused with
//    InvalidArgument; so, on Windows, is a key whose file path would be
//    longer than MAX_PATH (260 characters) allows.
//  * Writes go to a temporary file that is synced and then moved into place.
//    Temporary files left by a crash are removed by the next store opened on
//    the directory, once they are an hour old.
//  * kIfAbsent needs a file system with hard links: ext4, XFS, APFS and NTFS
//    have them, FAT and exFAT do not.
inline constexpr size_t kMaxLocalKeyPartSize = 240;
Status NewLocalObjectStore(const std::string& dir,
                           std::unique_ptr<ObjectStore>* result);

}  // namespace lsm
