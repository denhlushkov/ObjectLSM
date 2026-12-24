// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// In-memory Env. File handles share ownership of the file contents, so (as on
// POSIX) a removed file stays readable through handles that are still open.
// Error codes follow the contract in lsm/env.h; data is never lost (Sync is a
// no-op). PowerCutEnv in tests/fault_env.h is an Env that simulates power loss.
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "lsm/env.h"

namespace lsm {

namespace {

struct MemFile {
  std::mutex mu;
  std::string data;
};

size_t CopyOut(MemFile& file, uint64_t offset, size_t n, char* scratch) {
  std::lock_guard<std::mutex> lock(file.mu);
  if (offset >= file.data.size()) {
    return 0;
  }
  const size_t available = file.data.size() - static_cast<size_t>(offset);
  const size_t len = std::min(n, available);
  if (len > 0) {
    std::memcpy(scratch, file.data.data() + offset, len);
  }
  return len;
}

class MemSequentialFile final : public SequentialFile {
 public:
  explicit MemSequentialFile(std::shared_ptr<MemFile> file)
      : file_(std::move(file)) {}

  Status Read(size_t n, std::string_view* result, char* scratch) override {
    const size_t len = CopyOut(*file_, pos_, n, scratch);
    pos_ += len;
    *result = std::string_view(scratch, len);
    return Status::OK();
  }

  Status Skip(uint64_t n) override {
    pos_ += n;
    return Status::OK();
  }

 private:
  std::shared_ptr<MemFile> file_;
  uint64_t pos_ = 0;
};

class MemRandomAccessFile final : public RandomAccessFile {
 public:
  explicit MemRandomAccessFile(std::shared_ptr<MemFile> file)
      : file_(std::move(file)) {}

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    const size_t len = CopyOut(*file_, offset, n, scratch);
    *result = std::string_view(scratch, len);
    return Status::OK();
  }

 private:
  std::shared_ptr<MemFile> file_;
};

class MemWritableFile final : public WritableFile {
 public:
  explicit MemWritableFile(std::shared_ptr<MemFile> file)
      : file_(std::move(file)) {}

  Status Append(std::string_view data) override {
    if (closed_) {
      return Closed();
    }
    std::lock_guard<std::mutex> lock(file_->mu);
    file_->data.append(data.data(), data.size());
    return Status::OK();
  }
  Status Flush() override { return closed_ ? Closed() : Status::OK(); }
  Status Sync() override { return closed_ ? Closed() : Status::OK(); }
  Status Close() override {
    closed_ = true;
    return Status::OK();
  }

 private:
  static Status Closed() { return Status::IOError("file is closed"); }

  std::shared_ptr<MemFile> file_;
  bool closed_ = false;
};

class MemEnv;

class MemFileLock final : public FileLock {
 public:
  MemFileLock(MemEnv* env, std::string path)
      : env_(env), path_(std::move(path)) {}
  ~MemFileLock() override;

 private:
  MemEnv* env_;
  std::string path_;
};

// Every entry is kept under one spelling of its path: "/a/b". The root is ""
// and is also the current directory, so "a" and "/a" name the same entry.
std::string NormalPath(const std::string& name) {
  std::string path;
  size_t begin = 0;
  while (begin < name.size()) {
    const size_t end = std::min(name.find('/', begin), name.size());
    const std::string part = name.substr(begin, end - begin);
    if (!part.empty() && part != ".") {
      path += "/" + part;
    }
    begin = end + 1;
  }
  return path;
}

// "/a/b" -> "/a"; "/a" -> "" (the root).
std::string ParentPath(const std::string& path) {
  return path.substr(0, path.rfind('/'));
}

class MemEnv final : public Env {
 public:
  Status NewSequentialFile(const std::string& fname,
                           std::unique_ptr<SequentialFile>* result) override {
    result->reset();
    std::shared_ptr<MemFile> file;
    Status s = Find(fname, &file);
    if (s.ok()) {
      *result = std::make_unique<MemSequentialFile>(std::move(file));
    }
    return s;
  }

  Status NewRandomAccessFile(
      const std::string& fname,
      std::unique_ptr<RandomAccessFile>* result) override {
    result->reset();
    std::shared_ptr<MemFile> file;
    Status s = Find(fname, &file);
    if (s.ok()) {
      *result = std::make_unique<MemRandomAccessFile>(std::move(file));
    }
    return s;
  }

  Status NewWritableFile(const std::string& fname,
                         std::unique_ptr<WritableFile>* result) override {
    return OpenForWrite(fname, /*truncate=*/true, result);
  }

  Status NewAppendableFile(const std::string& fname,
                           std::unique_ptr<WritableFile>* result) override {
    return OpenForWrite(fname, /*truncate=*/false, result);
  }

  bool FileExists(const std::string& fname) override {
    const std::string path = NormalPath(fname);
    std::lock_guard<std::mutex> lock(mu_);
    return files_.count(path) > 0 || IsDirLocked(path);
  }

  Status GetChildren(const std::string& dir,
                     std::vector<std::string>* result) override {
    result->clear();
    const std::string path = NormalPath(dir);
    std::lock_guard<std::mutex> lock(mu_);
    Status s = CheckDirLocked(path);
    if (!s.ok()) {
      return s;
    }
    const auto collect = [&](const std::string& entry) {
      if (ParentPath(entry) == path) {
        result->push_back(entry.substr(path.size() + 1));
      }
    };
    for (const auto& [name, file] : files_) {
      collect(name);
    }
    for (const auto& name : dirs_) {
      collect(name);
    }
    return Status::OK();
  }

  Status RemoveFile(const std::string& fname) override {
    const std::string path = NormalPath(fname);
    std::lock_guard<std::mutex> lock(mu_);
    Status s = CheckFileLocked(path);
    if (s.ok()) {
      files_.erase(path);
    }
    return s;
  }

  Status CreateDir(const std::string& dirname) override {
    const std::string path = NormalPath(dirname);
    std::lock_guard<std::mutex> lock(mu_);
    for (std::string d = path; !d.empty(); d = ParentPath(d)) {
      if (files_.count(d) > 0) {
        return Status::IOError(d + ": is not a directory");
      }
    }
    for (std::string d = path; !d.empty(); d = ParentPath(d)) {
      dirs_.insert(d);
    }
    return Status::OK();
  }

  Status GetFileSize(const std::string& fname, uint64_t* size) override {
    *size = 0;
    std::shared_ptr<MemFile> file;
    Status s = Find(fname, &file);
    if (s.ok()) {
      std::lock_guard<std::mutex> lock(file->mu);
      *size = file->data.size();
    }
    return s;
  }

  Status RenameFile(const std::string& src,
                    const std::string& target) override {
    const std::string from = NormalPath(src);
    const std::string to = NormalPath(target);
    std::lock_guard<std::mutex> lock(mu_);
    Status s = CheckFileLocked(from);
    if (s.ok()) {
      s = CheckFileToCreateLocked(to);
    }
    if (s.ok() && from != to) {
      files_[to] = std::move(files_[from]);
      files_.erase(from);
    }
    return s;
  }

  Status SyncDir(const std::string& dirname) override {
    std::lock_guard<std::mutex> lock(mu_);
    return CheckDirLocked(NormalPath(dirname));
  }

  Status LockFile(const std::string& fname,
                  std::unique_ptr<FileLock>* lock) override {
    lock->reset();
    const std::string path = NormalPath(fname);
    std::lock_guard<std::mutex> guard(mu_);
    Status s = CheckFileToCreateLocked(path);
    if (!s.ok()) {
      return s;
    }
    if (!locks_.insert(path).second) {
      return Status::IOError(fname + ": already locked");
    }
    std::shared_ptr<MemFile>& slot = files_[path];
    if (!slot) {
      slot = std::make_shared<MemFile>();
    }
    *lock = std::make_unique<MemFileLock>(this, path);
    return Status::OK();
  }

  void Unlock(const std::string& path) {
    std::lock_guard<std::mutex> guard(mu_);
    locks_.erase(path);
  }

 private:
  bool IsDirLocked(const std::string& path) const {
    return path.empty() || dirs_.count(path) > 0;
  }

  Status CheckDirLocked(const std::string& path) const {
    if (files_.count(path) > 0) {
      return Status::IOError(path + ": is not a directory");
    }
    return IsDirLocked(path) ? Status::OK() : Status::NotFound(path);
  }

  Status CheckFileLocked(const std::string& path) const {
    if (IsDirLocked(path)) {
      return Status::IOError(path + ": is a directory");
    }
    return files_.count(path) > 0 ? Status::OK() : Status::NotFound(path);
  }

  Status CheckFileToCreateLocked(const std::string& path) const {
    if (IsDirLocked(path)) {
      return Status::IOError(path + ": is a directory");
    }
    return IsDirLocked(ParentPath(path)) ? Status::OK()
                                         : Status::NotFound(path);
  }

  Status OpenForWrite(const std::string& fname, bool truncate,
                      std::unique_ptr<WritableFile>* result) {
    result->reset();
    const std::string path = NormalPath(fname);
    std::lock_guard<std::mutex> lock(mu_);
    Status s = CheckFileToCreateLocked(path);
    if (!s.ok()) {
      return s;
    }
    std::shared_ptr<MemFile>& slot = files_[path];
    if (!slot) {
      slot = std::make_shared<MemFile>();
    } else if (truncate) {
      std::lock_guard<std::mutex> file_lock(slot->mu);
      slot->data.clear();
    }
    *result = std::make_unique<MemWritableFile>(slot);
    return Status::OK();
  }

  Status Find(const std::string& fname, std::shared_ptr<MemFile>* file) {
    const std::string path = NormalPath(fname);
    std::lock_guard<std::mutex> lock(mu_);
    Status s = CheckFileLocked(path);
    if (s.ok()) {
      *file = files_[path];
    }
    return s;
  }

  std::mutex mu_;
  std::map<std::string, std::shared_ptr<MemFile>> files_;
  std::set<std::string> dirs_;
  std::set<std::string> locks_;
};

MemFileLock::~MemFileLock() { env_->Unlock(path_); }

}  // namespace

std::unique_ptr<Env> NewMemEnv() { return std::make_unique<MemEnv>(); }

}  // namespace lsm
