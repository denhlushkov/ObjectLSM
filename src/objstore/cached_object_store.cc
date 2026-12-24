// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A disk cache in front of an object store (lsm/cached_object_store.h).
//
// Index. In memory, under one mutex: for each cached key its chunks (index
// -> file serial and size), and the size of the object once the cache knows
// where it ends; one LRU list over all chunks. A chunk is the file
// "<serial>.chunk": its bytes, then their CRC-32 (fixed32). A serial is not
// used twice while the cache is open, so no file name ever names two chunks.
//
// File IO happens outside the mutex. A read pins the chunks it reads; a
// chunk dropped meanwhile (evicted, or its key written) keeps its file until
// the last pin goes.
//
// One version per read. Each key falls into one of kStripes stripes, each
// with a count of the writes and deletes under way and a generation that the
// start and the end of each of them advance. A read notes the generation
// when it starts. If a change was under way then, or the generation has
// moved when the read ends, the read may hold bytes of two versions: it is
// dropped, and the range is read from the store in one request instead. A
// write keeps its chunks only if no other change of its stripe began or
// ended while it was under way, so its object is the newest.
#include "lsm/cached_object_store.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "util/coding.h"
#include "util/crc32.h"

namespace lsm {

namespace {

constexpr size_t kStripes = 64;
constexpr std::string_view kLockName = "LOCK";
constexpr std::string_view kChunkSuffix = ".chunk";
constexpr size_t kChecksumSize = 4;

bool IsTableKey(const std::string& key) {
  constexpr std::string_view kSuffix = ".sst";
  return key.size() >= kSuffix.size() &&
         key.compare(key.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0;
}

// Whether name is a chunk file of a cache: digits, then ".chunk".
bool IsChunkFileName(std::string_view name) {
  if (name.size() <= kChunkSuffix.size() ||
      name.substr(name.size() - kChunkSuffix.size()) != kChunkSuffix) {
    return false;
  }
  name.remove_suffix(kChunkSuffix.size());
  return std::all_of(name.begin(), name.end(),
                     [](char c) { return c >= '0' && c <= '9'; });
}

// A chunk file written and not in the index yet.
struct NewChunk {
  uint64_t index = 0;
  uint64_t serial = 0;
  uint64_t size = 0;
};

class CachedStore;

// Passes the object to the store's writer and, if the cache keeps written
// objects, writes its chunks as files on the way.
class CachedWriter final : public ObjectWriter {
 public:
  CachedWriter(CachedStore* cache, std::string key,
               std::unique_ptr<ObjectWriter> inner, bool keep)
      : cache_(cache),
        key_(std::move(key)),
        inner_(std::move(inner)),
        keep_(keep) {}
  ~CachedWriter() override;

  Status Append(std::string_view data) override;
  Status Close() override;

 private:
  void Keep(std::string_view data);
  void StopKeeping();

  CachedStore* const cache_;
  const std::string key_;
  std::unique_ptr<ObjectWriter> inner_;
  bool keep_;
  bool closed_ = false;
  Status close_status_;
  uint64_t size_ = 0;
  std::string pending_;  // the bytes of the chunk being filled
  std::vector<NewChunk> chunks_;
};

class CachedStore final : public CachedObjectStore {
 public:
  CachedStore(ObjectStore* store, const DiskCacheOptions& options, Env* env,
              std::string dir, std::unique_ptr<FileLock> lock)
      : lock_(std::move(lock)),
        store_(store),
        env_(env),
        dir_(std::move(dir)),
        capacity_(options.capacity),
        chunk_size_(options.chunk_size),
        cache_writes_(options.cache_writes),
        cacheable_(options.cacheable
                       ? options.cacheable
                       : std::function<bool(const std::string&)>(IsTableKey)) {}

  ~CachedStore() override {
    // No read or write is under way, so nothing is pinned. The next cache
    // would delete the files anyway; this frees the disk now.
    std::vector<uint64_t> serials(doomed_.begin(), doomed_.end());
    for (const auto& [key, state] : keys_) {
      for (const auto& [index, chunk] : state.chunks) {
        serials.push_back(chunk.serial);
      }
    }
    RemoveChunkFiles(serials);
  }

  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    result->reset();
    std::unique_ptr<ObjectWriter> inner;
    Status s = store_->NewWriter(key, mode, &inner);
    if (!s.ok()) {
      return s;
    }
    if (!cacheable_(key)) {
      *result = std::move(inner);
      return s;
    }
    *result = std::make_unique<CachedWriter>(this, key, std::move(inner),
                                             cache_writes_);
    return s;
  }

  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    data->clear();
    if (n == 0 || !cacheable_(key)) {
      return store_->GetRange(key, offset, n, data);
    }
    return ReadThroughCache(key, offset, n, data);
  }

  Status GetSize(const std::string& key, uint64_t* size) override {
    *size = 0;
    if (cacheable_(key)) {
      std::lock_guard<std::mutex> l(mu_);
      const auto it = keys_.find(key);
      if (StripeOf(key).active == 0 && it != keys_.end() && it->second.size) {
        *size = *it->second.size;
        return Status::OK();
      }
    }
    return store_->GetSize(key, size);
  }

  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    return store_->List(prefix, start_after, result);
  }

  Status Delete(const std::string& key) override {
    if (!cacheable_(key)) {
      return store_->Delete(key);
    }
    const uint64_t generation = BeginChange(key);
    const Status s = store_->Delete(key);
    EndChange(key, generation, nullptr, 0);
    return s;
  }

  Status DeleteMany(const std::vector<std::string>& keys,
                    std::vector<std::string>* failed) override {
    std::vector<std::pair<const std::string*, uint64_t>> changes;
    for (const std::string& key : keys) {
      if (cacheable_(key)) {
        changes.emplace_back(&key, BeginChange(key));
      }
    }
    const Status s = store_->DeleteMany(keys, failed);
    for (const auto& [key, generation] : changes) {
      EndChange(*key, generation, nullptr, 0);
    }
    return s;
  }

  DiskCacheStats GetStats() const override {
    std::lock_guard<std::mutex> l(mu_);
    DiskCacheStats stats = stats_;
    stats.disk_errors = disk_errors_.load(std::memory_order_relaxed);
    stats.chunks = lru_.size();
    stats.bytes = bytes_;
    return stats;
  }

  // --- For CachedWriter ------------------------------------------------------

  size_t chunk_size() const { return chunk_size_; }
  uint64_t capacity() const { return capacity_; }

  // Writes data as a new chunk file: its serial, or 0 if it failed.
  uint64_t WriteChunkFile(std::string_view data) {
    const uint64_t serial =
        next_serial_.fetch_add(1, std::memory_order_relaxed);
    const std::string fname = ChunkFileName(serial);
    std::unique_ptr<WritableFile> file;
    Status s = env_->NewWritableFile(fname, &file);
    if (s.ok()) {
      s = file->Append(data);
    }
    if (s.ok()) {
      std::string checksum;
      PutFixed32(&checksum, crc32::Value(data));
      s = file->Append(checksum);
    }
    if (s.ok()) {
      s = file->Close();  // a copy: no need to sync
    }
    if (!s.ok()) {
      file.reset();
      env_->RemoveFile(fname).IgnoreError();
      disk_errors_.fetch_add(1, std::memory_order_relaxed);
      return 0;
    }
    return serial;
  }

  void RemoveChunkFiles(const std::vector<uint64_t>& serials) {
    for (const uint64_t serial : serials) {
      env_->RemoveFile(ChunkFileName(serial)).IgnoreError();
    }
  }

  void RemoveChunkFiles(const std::vector<NewChunk>& chunks) {
    for (const NewChunk& chunk : chunks) {
      env_->RemoveFile(ChunkFileName(chunk.serial)).IgnoreError();
    }
  }

  // A write or a delete of key starts: the generation after it.
  uint64_t BeginChange(const std::string& key) {
    std::lock_guard<std::mutex> l(mu_);
    Stripe& stripe = StripeOf(key);
    ++stripe.active;
    return ++stripe.generation;
  }

  // The change that BeginChange returned generation for has ended: the
  // chunks of key go. A write that succeeded passes the chunks of its
  // object (and its size), which are kept if no other change of the stripe
  // overlapped it; the cache owns their files from here on.
  void EndChange(const std::string& key, uint64_t generation,
                 const std::vector<NewChunk>* chunks, uint64_t size) {
    std::vector<uint64_t> remove;
    {
      std::lock_guard<std::mutex> l(mu_);
      DropKey(key, &remove);
      Stripe& stripe = StripeOf(key);
      const bool alone = stripe.generation == generation;
      --stripe.active;
      ++stripe.generation;
      if (chunks != nullptr) {
        if (alone) {
          Insert(key, *chunks, size, &remove);
          Evict(&remove);
        } else {
          for (const NewChunk& chunk : *chunks) {
            remove.push_back(chunk.serial);
          }
        }
      }
    }
    RemoveChunkFiles(remove);
  }

 private:
  struct Chunk {
    uint64_t serial = 0;
    uint64_t size = 0;
    std::list<std::pair<const std::string*, uint64_t>>::iterator lru;
  };

  struct KeyState {
    std::map<uint64_t, Chunk> chunks;  // by index
    std::optional<uint64_t> size;      // of the object, once known
  };

  struct Stripe {
    uint64_t active = 0;      // writes and deletes under way
    uint64_t generation = 0;  // advanced at the start and end of each
  };

  // A chunk that a read found in the index, pinned.
  struct CachedChunk {
    uint64_t serial = 0;
    uint64_t size = 0;
  };

  Stripe& StripeOf(const std::string& key) {
    return stripes_[std::hash<std::string>{}(key) % kStripes];
  }

  std::string ChunkFileName(uint64_t serial) const {
    return dir_ + "/" + std::to_string(serial) + std::string(kChunkSuffix);
  }

  // Reads a chunk file into *data; false if it is missing or damaged.
  bool ReadChunkFile(const CachedChunk& chunk, std::string* data) {
    Status s = ReadFileToString(env_, ChunkFileName(chunk.serial), data);
    if (s.ok() && data->size() == chunk.size + kChecksumSize &&
        DecodeFixed32(data->data() + chunk.size) ==
            crc32::Value(data->data(), chunk.size)) {
      data->resize(chunk.size);
      return true;
    }
    data->clear();
    disk_errors_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  Status ReadThroughCache(const std::string& key, uint64_t offset, size_t n,
                          std::string* data) {
    constexpr uint64_t kMaxOffset = std::numeric_limits<uint64_t>::max();
    constexpr size_t kMaxSize = std::numeric_limits<size_t>::max();
    const uint64_t cs = chunk_size_;
    const uint64_t first = offset / cs;
    uint64_t end = offset > kMaxOffset - n ? kMaxOffset : offset + n;

    // What is on the disk, pinned.
    uint64_t generation = 0;
    std::map<uint64_t, CachedChunk> cached;
    {
      std::lock_guard<std::mutex> l(mu_);
      const Stripe& stripe = StripeOf(key);
      if (stripe.active > 0) {
        ++stats_.bypassed_reads;  // it may hold the old version or the new
        return store_->GetRange(key, offset, n, data);
      }
      generation = stripe.generation;
      const auto it = keys_.find(key);
      if (it != keys_.end() && it->second.size) {
        end = std::min(end, *it->second.size);
        if (offset >= end) {
          return Status::OK();  // the object exists, and ends before
        }
      }
      if (it != keys_.end() && offset < end) {
        for (auto c = it->second.chunks.lower_bound(first);
             c != it->second.chunks.end() && c->first <= (end - 1) / cs; ++c) {
          ++pins_[c->second.serial];
          lru_.splice(lru_.begin(), lru_, c->second.lru);
          cached.emplace(c->first,
                         CachedChunk{c->second.serial, c->second.size});
        }
      }
    }
    if (offset >= end) {
      // Only at the largest offsets: there is no chunk to read.
      return store_->GetRange(key, offset, n, data);
    }
    const uint64_t last = (end - 1) / cs;

    // The chunks on the disk first, so that the ones that fail to be read
    // join the runs of missing ones.
    std::map<uint64_t, std::string> on_disk;            // index -> bytes
    std::vector<std::pair<uint64_t, uint64_t>> broken;  // index, serial
    for (const auto& [index, chunk] : cached) {
      std::string chunk_data;
      if (ReadChunkFile(chunk, &chunk_data)) {
        on_disk.emplace(index, std::move(chunk_data));
      } else {
        broken.emplace_back(index, chunk.serial);
      }
    }

    // The chunks from `first` on: from the disk, or a run of missing ones in
    // one request.
    std::string bytes;
    std::vector<std::pair<uint64_t, std::string>> fetched;  // index, bytes
    std::optional<uint64_t> found_size;
    uint64_t hits = 0;
    uint64_t misses = 0;
    Status s;
    uint64_t pos = first;
    bool at_end = false;
    while (!at_end && pos <= last) {
      const auto c = on_disk.find(pos);
      if (c != on_disk.end()) {
        bytes += c->second;
        ++hits;
        at_end = c->second.size() < cs;
        ++pos;
        continue;
      }
      uint64_t run_last = last;
      const auto next = on_disk.upper_bound(pos);
      if (next != on_disk.end()) {
        run_last = std::min(run_last, next->first - 1);
      }
      const uint64_t count = run_last - pos + 1;
      const size_t want =
          count > kMaxSize / cs ? kMaxSize : static_cast<size_t>(count * cs);
      std::string run;
      s = store_->GetRange(key, pos * cs, want, &run);
      if (!s.ok()) {
        break;
      }
      for (size_t at = 0; at < run.size(); at += cs) {
        fetched.emplace_back(pos + at / cs, run.substr(at, cs));
        ++misses;
      }
      if (run.size() < want) {
        at_end = true;
        if (!run.empty()) {
          found_size = pos * cs + run.size();
        }
      }
      bytes += run;
      pos = run_last + 1;
    }

    // The new chunks as files.
    std::vector<NewChunk> written;
    if (s.ok()) {
      for (const auto& [index, chunk] : fetched) {
        if (chunk.size() > capacity_) {
          continue;
        }
        const uint64_t serial = WriteChunkFile(chunk);
        if (serial != 0) {
          written.push_back(NewChunk{index, serial, chunk.size()});
        }
      }
    }

    // Into the index, unless the key changed meanwhile.
    std::vector<uint64_t> remove;
    bool bypass = false;
    {
      std::lock_guard<std::mutex> l(mu_);
      for (const auto& [index, chunk] : cached) {
        Unpin(chunk.serial, &remove);
      }
      for (const auto& [index, serial] : broken) {
        DropChunk(key, index, serial, &remove);
      }
      stats_.chunk_hits += hits;
      stats_.chunk_misses += misses;
      if (StripeOf(key).generation != generation) {
        bypass = true;
        ++stats_.bypassed_reads;
        for (const NewChunk& chunk : written) {
          remove.push_back(chunk.serial);
        }
      } else {
        Insert(key, written, found_size, &remove);
        Evict(&remove);
      }
    }
    RemoveChunkFiles(remove);
    if (bypass) {
      return store_->GetRange(key, offset, n, data);
    }
    if (!s.ok()) {
      return s;
    }
    const uint64_t skip = offset - first * cs;
    if (skip < bytes.size()) {
      data->assign(bytes, skip, n);
    }
    return Status::OK();
  }

  // --- The index, under mu_ ----------------------------------------------

  void Unpin(uint64_t serial, std::vector<uint64_t>* remove) {
    const auto it = pins_.find(serial);
    if (--it->second == 0) {
      pins_.erase(it);
      if (doomed_.erase(serial) > 0) {
        remove->push_back(serial);
      }
    }
  }

  // Takes a chunk out of the index; its file goes now, or with its last pin.
  void Remove(std::unordered_map<std::string, KeyState>::iterator state,
              std::map<uint64_t, Chunk>::iterator chunk,
              std::vector<uint64_t>* remove) {
    const uint64_t serial = chunk->second.serial;
    lru_.erase(chunk->second.lru);
    bytes_ -= chunk->second.size;
    if (pins_.count(serial) > 0) {
      doomed_.insert(serial);
    } else {
      remove->push_back(serial);
    }
    state->second.chunks.erase(chunk);
    if (state->second.chunks.empty()) {
      keys_.erase(state);  // its size is forgotten with its last chunk
    }
  }

  void DropKey(const std::string& key, std::vector<uint64_t>* remove) {
    auto state = keys_.find(key);
    while (state != keys_.end()) {
      Remove(state, state->second.chunks.begin(), remove);
      state = keys_.find(key);
    }
  }

  // Drops a chunk that failed to be read, if the index still has it.
  void DropChunk(const std::string& key, uint64_t index, uint64_t serial,
                 std::vector<uint64_t>* remove) {
    const auto state = keys_.find(key);
    if (state == keys_.end()) {
      return;
    }
    const auto chunk = state->second.chunks.find(index);
    if (chunk != state->second.chunks.end() && chunk->second.serial == serial) {
      Remove(state, chunk, remove);
    }
  }

  void Insert(const std::string& key, const std::vector<NewChunk>& chunks,
              std::optional<uint64_t> size, std::vector<uint64_t>* remove) {
    if (chunks.empty()) {
      return;
    }
    auto [state, created] = keys_.try_emplace(key);
    for (const NewChunk& chunk : chunks) {
      auto& slot = state->second.chunks;
      if (slot.count(chunk.index) > 0) {
        remove->push_back(chunk.serial);  // another read kept it first
        continue;
      }
      lru_.emplace_front(&state->first, chunk.index);
      slot.emplace(chunk.index, Chunk{chunk.serial, chunk.size, lru_.begin()});
      bytes_ += chunk.size;
    }
    if (size) {
      state->second.size = size;
    }
  }

  void Evict(std::vector<uint64_t>* remove) {
    while (bytes_ > capacity_ && !lru_.empty()) {
      const auto [key, index] = lru_.back();
      const auto state = keys_.find(*key);
      Remove(state, state->second.chunks.find(index), remove);
      ++stats_.evictions;
    }
  }

  // Released last: no other cache may use the directory before.
  const std::unique_ptr<FileLock> lock_;
  ObjectStore* const store_;
  Env* const env_;
  const std::string dir_;
  const uint64_t capacity_;
  const size_t chunk_size_;
  const bool cache_writes_;
  const std::function<bool(const std::string&)> cacheable_;

  std::atomic<uint64_t> next_serial_{1};
  std::atomic<uint64_t> disk_errors_{0};

  mutable std::mutex mu_;
  std::unordered_map<std::string, KeyState> keys_;
  // Most recently used first: the key (in keys_) and index of each chunk.
  std::list<std::pair<const std::string*, uint64_t>> lru_;
  uint64_t bytes_ = 0;
  std::unordered_map<uint64_t, uint32_t> pins_;  // serial -> reads under way
  std::unordered_set<uint64_t> doomed_;  // out of the index, still pinned
  Stripe stripes_[kStripes];
  DiskCacheStats stats_;
};

CachedWriter::~CachedWriter() {
  if (!closed_) {
    cache_->RemoveChunkFiles(chunks_);  // abandoned: nothing is published
  }
}

Status CachedWriter::Append(std::string_view data) {
  const Status s = inner_->Append(data);
  if (!s.ok()) {
    StopKeeping();
  } else if (keep_) {
    Keep(data);
  }
  return s;
}

void CachedWriter::Keep(std::string_view data) {
  size_ += data.size();
  if (size_ > cache_->capacity()) {
    StopKeeping();  // it would not fit
    return;
  }
  const size_t cs = cache_->chunk_size();
  while (!data.empty()) {
    const size_t take = std::min(cs - pending_.size(), data.size());
    pending_.append(data.substr(0, take));
    data.remove_prefix(take);
    if (pending_.size() == cs) {
      const uint64_t serial = cache_->WriteChunkFile(pending_);
      if (serial == 0) {
        StopKeeping();
        return;
      }
      chunks_.push_back(NewChunk{chunks_.size(), serial, pending_.size()});
      pending_.clear();
    }
  }
}

void CachedWriter::StopKeeping() {
  keep_ = false;
  cache_->RemoveChunkFiles(chunks_);
  chunks_.clear();
  pending_.clear();
  pending_.shrink_to_fit();
}

Status CachedWriter::Close() {
  if (closed_) {
    return close_status_;
  }
  closed_ = true;
  if (keep_ && !pending_.empty()) {
    const uint64_t serial = cache_->WriteChunkFile(pending_);
    if (serial == 0) {
      StopKeeping();
    } else {
      chunks_.push_back(NewChunk{chunks_.size(), serial, pending_.size()});
    }
  }
  const uint64_t generation = cache_->BeginChange(key_);
  close_status_ = inner_->Close();
  const bool kept = keep_ && close_status_.ok();
  cache_->EndChange(key_, generation, kept ? &chunks_ : nullptr, size_);
  if (!kept) {
    cache_->RemoveChunkFiles(chunks_);
  }
  chunks_.clear();
  return close_status_;
}

}  // namespace

Status NewCachedObjectStore(ObjectStore* store, const DiskCacheOptions& options,
                            std::unique_ptr<CachedObjectStore>* result) {
  result->reset();
  if (store == nullptr) {
    return Status::InvalidArgument("a disk cache needs a store");
  }
  if (options.dir.empty()) {
    return Status::InvalidArgument("a disk cache needs a directory");
  }
  if (options.chunk_size == 0 || options.chunk_size > kMaxChunkSize) {
    return Status::InvalidArgument(
        "the chunk size of a disk cache is 1 byte to kMaxChunkSize");
  }
  Env* env = options.env != nullptr ? options.env : Env::Default();
  std::string dir = options.dir;
  while (dir.size() > 1 && dir.back() == '/') {
    dir.pop_back();
  }
  Status s = env->CreateDir(dir);
  std::unique_ptr<FileLock> lock;
  if (s.ok()) {
    s = env->LockFile(dir + "/" + std::string(kLockName), &lock);
  }
  std::vector<std::string> names;
  if (s.ok()) {
    s = env->GetChildren(dir, &names);
  }
  if (!s.ok()) {
    return s;
  }
  // The chunks of an earlier cache: a serial of this one may reuse a name,
  // and then replaces the file.
  for (const std::string& name : names) {
    if (IsChunkFileName(name)) {
      env->RemoveFile(dir + "/" + name).IgnoreError();
    }
  }
  *result = std::make_unique<CachedStore>(store, options, env, std::move(dir),
                                          std::move(lock));
  return Status::OK();
}

}  // namespace lsm
