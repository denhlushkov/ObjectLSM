// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A disk cache in front of an object store (docs/OBJECT_STORE.md, section
// 8.6): a store that answers reads of another store from chunks of its
// objects kept as files in a local directory, so that a range read once is
// not requested again.
//
//  * A read is widened to whole chunks of chunk_size bytes. The chunks that
//    are on the disk are read there; each run of missing ones is one range
//    request to the store, and is kept for later reads. A successful write
//    through the cache keeps the new object's chunks too (cache_writes).
//  * The cache keeps at most capacity bytes of chunks; the least recently
//    used ones go first.
//  * Writes, deletes and listings go to the store. A write or a delete of a
//    key through the cache drops the key's chunks, and a read never mixes
//    bytes from before and after it: the contract of lsm/object_store.h
//    holds for the cache as for the store.
//  * Only keys whose objects nobody else changes may be cached: a write or
//    delete that bypasses the cache (another process, another store
//    object) is not seen while the chunks of the key are cached. The tables
//    of the engine are such keys: a table is written once under a number
//    that is never used again. Deleting a database and creating another at
//    the same prefix breaks that rule while a cache of the old one is open.
//  * The cache starts empty: the chunks that an earlier cache left in the
//    directory are deleted when it opens. A cache that survived a restart
//    could not know whether another process replaced one of its keys
//    meanwhile.
//  * The disk is only a copy: a chunk that cannot be written is not kept, and
//    one that cannot be read back intact (a checksum guards each) is
//    requested from the store again.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "lsm/env.h"
#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm {

struct DiskCacheOptions {
  // The file system of dir; nullptr is Env::Default().
  Env* env = nullptr;
  // The directory of the cache, created if needed. One cache at a time uses
  // it, in this process or in another: the cache holds a lock on dir/LOCK.
  // Of the files there, the cache deletes and writes only its own chunks
  // (named "<number>.chunk").
  std::string dir;
  // At most so many bytes of objects stay on the disk.
  uint64_t capacity = uint64_t{1} << 30;
  // The unit in which objects are read and kept, 1 byte to kMaxChunkSize.
  size_t chunk_size = size_t{1} << 20;
  // Whether a write through the cache that succeeds keeps the new object.
  bool cache_writes = true;
  // Which keys are cached; the others go to the store as they are. Empty:
  // the keys that end in ".sst", the tables of the engine.
  std::function<bool(const std::string& key)> cacheable;
};

inline constexpr size_t kMaxChunkSize = size_t{64} << 20;

struct DiskCacheStats {
  uint64_t chunk_hits = 0;      // chunks of reads that came from the disk
  uint64_t chunk_misses = 0;    // chunks of reads that came from the store
  uint64_t bypassed_reads = 0;  // reads that went to the store whole, as
                                // their key was written or deleted meanwhile
  uint64_t evictions = 0;       // chunks dropped to make room
  uint64_t disk_errors = 0;     // chunk files that failed to be written or read
  uint64_t chunks = 0;          // chunks on the disk now
  uint64_t bytes = 0;           // their bytes of objects
};

class CachedObjectStore : public ObjectStore {
 public:
  virtual DiskCacheStats GetStats() const = 0;
};

// Opens a cache of store in options.dir. store must outlive the cache.
// InvalidArgument for a null store, an empty dir or a chunk_size out of
// range; IOError if another cache uses dir.
Status NewCachedObjectStore(ObjectStore* store, const DiskCacheOptions& options,
                            std::unique_ptr<CachedObjectStore>* result);

}  // namespace lsm
