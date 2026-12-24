// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "cache/file_cache.h"

#include <cassert>
#include <utility>

namespace lsm {

class FileCache::CachedFile final : public RandomAccessFile {
 public:
  CachedFile(std::shared_ptr<FileCache> cache, std::string fname)
      : cache_(std::move(cache)), entry_(std::move(fname)) {}
  ~CachedFile() override { cache_->Close(&entry_); }

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    Status s = cache_->Acquire(&entry_);
    if (!s.ok()) {
      *result = {};
      return s.is_not_found()
                 ? Status::Corruption("missing table file " + entry_.fname)
                 : s;
    }
    s = entry_.file->Read(offset, n, result, scratch);
    cache_->Release(&entry_);
    return s;
  }

  Status Open() {
    Status s = cache_->Acquire(&entry_);
    if (s.ok()) {
      cache_->Release(&entry_);
    }
    return s;
  }

 private:
  const std::shared_ptr<FileCache> cache_;
  mutable Entry entry_;
};

std::shared_ptr<FileCache> FileCache::Create(Env* env, size_t max_open_files) {
  return std::shared_ptr<FileCache>(new FileCache(env, max_open_files));
}

FileCache::FileCache(Env* env, size_t max_open_files)
    : env_(env), max_open_files_(max_open_files) {
  assert(max_open_files > 0);
}

Status FileCache::Open(const std::string& fname,
                       std::unique_ptr<RandomAccessFile>* file) {
  file->reset();
  auto cached = std::make_unique<CachedFile>(shared_from_this(), fname);
  Status s = cached->Open();
  if (s.ok()) {
    *file = std::move(cached);
  }
  return s;
}

Status FileCache::Acquire(Entry* entry) {
  std::unique_lock<std::mutex> lock(mu_);
  changed_.wait(lock, [&] {
    return entry->file != nullptr ||
           (!entry->opening &&
            (open_files_ < max_open_files_ || !idle_.empty()));
  });
  if (entry->file != nullptr) {
    if (entry->readers++ == 0) {
      idle_.erase(entry->idle_position);
    }
    return Status::OK();
  }

  // A file that is closed to make room hands its place to this one.
  std::unique_ptr<RandomAccessFile> evicted;
  if (open_files_ < max_open_files_) {
    ++open_files_;
  } else {
    evicted = std::move(idle_.front()->file);
    idle_.pop_front();
  }
  entry->opening = true;
  lock.unlock();

  evicted.reset();  // closed before the next one is opened
  std::unique_ptr<RandomAccessFile> file;
  Status s = env_->NewRandomAccessFile(entry->fname, &file);

  lock.lock();
  entry->opening = false;
  ++total_opens_;
  if (s.ok()) {
    entry->file = std::move(file);
    entry->readers = 1;
  } else {
    --open_files_;
  }
  lock.unlock();
  changed_.notify_all();
  return s;
}

void FileCache::Release(Entry* entry) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (--entry->readers == 0) {
      entry->idle_position = idle_.insert(idle_.end(), entry);
    }
  }
  changed_.notify_all();
}

void FileCache::Close(Entry* entry) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (entry->file == nullptr) {
      return;
    }
    assert(entry->readers == 0);
    idle_.erase(entry->idle_position);
  }
  entry->file.reset();
  {
    std::lock_guard<std::mutex> lock(mu_);
    --open_files_;
  }
  changed_.notify_all();
}

size_t FileCache::open_files() const {
  std::lock_guard<std::mutex> lock(mu_);
  return open_files_;
}

uint64_t FileCache::total_opens() const {
  std::lock_guard<std::mutex> lock(mu_);
  return total_opens_;
}

}  // namespace lsm
