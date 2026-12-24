// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// File systems for fault injection (design doc 6.1, level L5).
//
//  * FaultInjectionEnv wraps another Env and can fail every kind of call:
//    opening files, reads on both kinds of file, Append (also as a partial
//    write on a full disk), Flush, Sync, Close, and the directory
//    operations. Every failable call is counted, so a test can fail call k
//    for k = 1, 2, ... until a run completes without a fault. A read hook
//    can hold a read, e.g. to keep a compaction from finishing. A file that
//    is open cannot be removed or renamed, as on Windows.
//  * PowerCutEnv wraps another Env and remembers what a power cut can leave:
//    each file's contents at its last Sync, each directory's entries at its
//    last SyncDir, and more or less of what was written after that. A test
//    restores such a state into a fresh MemEnv and recovers from it.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/env.h"
#include "lsm/status.h"
#include "util/random.h"

namespace lsm::test {

// ===========================================================================
// FaultInjectionEnv
// ===========================================================================

enum class FaultOp {
  kOpenRead,   // NewSequentialFile, NewRandomAccessFile
  kOpenWrite,  // NewWritableFile, NewAppendableFile
  kRead,       // SequentialFile::Read/Skip, RandomAccessFile::Read
  kAppend,
  kFlush,
  kSync,
  kClose,
  kRename,
  kRemove,
  kGetFileSize,
  kGetChildren,
  kCreateDir,
  kSyncDir,
  kLock,
};

class FaultInjectionEnv final : public Env {
 public:
  explicit FaultInjectionEnv(Env* target) : target_(target) {}

  // --- Counter loop ---------------------------------------------------------
  // Restarts the call counter; the k-th failable call from now on (1-based)
  // fails once with IOError. k = 0 disables it.
  void FailNthCall(uint64_t k) {
    std::lock_guard<std::mutex> l(mu_);
    calls_ = 0;
    fail_at_ = k;
    injected_ = false;
  }
  uint64_t calls() const {
    std::lock_guard<std::mutex> l(mu_);
    return calls_;
  }
  bool fault_injected() const {
    std::lock_guard<std::mutex> l(mu_);
    return injected_;
  }

  // --- Persistent faults ----------------------------------------------------
  // Every call of this kind fails (for files matching the suffix filter).
  void SetFailing(FaultOp op, bool fail) {
    std::lock_guard<std::mutex> l(mu_);
    if (fail) {
      failing_.insert(op);
    } else {
      failing_.erase(op);
    }
  }
  void SetFailSync(bool fail) { SetFailing(FaultOp::kSync, fail); }
  // Disk full: once `bytes` more have been appended, Append writes the part
  // that still fits and fails with an ENOSPC-like IOError. -1 = unlimited.
  void SetWriteBudget(int64_t bytes) { write_budget_.store(bytes); }
  // RandomAccessFile::Read returns only half of the requested bytes.
  void SetShortReads(bool on) { short_reads_.store(on); }
  // Called with the file name and offset before every RandomAccessFile
  // read; it may block, e.g. to hold a compaction. Set before use.
  void SetReadHook(std::function<void(const std::string&, uint64_t)> hook) {
    read_hook_ = std::move(hook);
  }
  // Called with the name before a RandomAccessFile is opened, and before one
  // is closed. Set before use.
  void SetOpenHook(std::function<void(const std::string&)> hook) {
    open_hook_ = std::move(hook);
  }
  void SetCloseHook(std::function<void(const std::string&)> hook) {
    close_hook_ = std::move(hook);
  }
  // Called before LockFile is passed on, e.g. to play another process that
  // had the lock until now. Set before use.
  void SetLockHook(std::function<void()> hook) { lock_hook_ = std::move(hook); }
  // What MaxOpenFiles answers. Nothing here enforces it.
  void SetMaxOpenFiles(size_t limit) { max_open_files_ = limit; }
  // Only files whose name ends with this suffix are affected ("" = all).
  void SetFaultSuffix(std::string suffix) {
    std::lock_guard<std::mutex> l(mu_);
    fault_suffix_ = std::move(suffix);
  }
  void ClearFaults() {
    FailNthCall(0);
    std::lock_guard<std::mutex> l(mu_);
    failing_.clear();
    fault_suffix_.clear();
    write_budget_.store(-1);
    short_reads_.store(false);
  }

  // --- Observation ----------------------------------------------------------
  uint64_t sync_calls() const { return sync_calls_.load(); }
  uint64_t random_reads() const { return random_reads_.load(); }
  // RandomAccessFiles that are open now, and the most that were at once.
  int open_random_files() const { return open_random_files_.load(); }
  int max_open_random_files() const { return max_open_random_files_.load(); }
  void ResetCounters() {
    sync_calls_ = 0;
    random_reads_ = 0;
  }

  // Counts the call and decides whether it fails. Public for the file
  // wrappers below.
  Status MaybeFail(FaultOp op, const std::string& fname) {
    std::lock_guard<std::mutex> l(mu_);
    ++calls_;
    if (fail_at_ != 0 && calls_ == fail_at_) {
      injected_ = true;
      return Status::IOError(fname + ": injected fault (call " +
                             std::to_string(calls_) + ")");
    }
    if (failing_.count(op) > 0 && AffectsLocked(fname)) {
      injected_ = true;
      return Status::IOError(fname + ": injected fault");
    }
    return Status::OK();
  }
  bool Affects(const std::string& fname) const {
    std::lock_guard<std::mutex> l(mu_);
    return AffectsLocked(fname);
  }

  // --- Env ------------------------------------------------------------------
  Status NewSequentialFile(const std::string& f,
                           std::unique_ptr<SequentialFile>* r) override;
  Status NewRandomAccessFile(const std::string& f,
                             std::unique_ptr<RandomAccessFile>* r) override;
  Status NewWritableFile(const std::string& f,
                         std::unique_ptr<WritableFile>* r) override;
  Status NewAppendableFile(const std::string& f,
                           std::unique_ptr<WritableFile>* r) override;
  bool FileExists(const std::string& f) override {
    return target_->FileExists(f);
  }
  Status GetChildren(const std::string& d,
                     std::vector<std::string>* r) override {
    Status s = MaybeFail(FaultOp::kGetChildren, d);
    return s.ok() ? target_->GetChildren(d, r) : s;
  }
  Status RemoveFile(const std::string& f) override {
    Status s = MaybeFail(FaultOp::kRemove, f);
    if (s.ok()) {
      s = CheckNotOpen(f);
    }
    return s.ok() ? target_->RemoveFile(f) : s;
  }
  Status CreateDir(const std::string& d) override {
    Status s = MaybeFail(FaultOp::kCreateDir, d);
    return s.ok() ? target_->CreateDir(d) : s;
  }
  Status GetFileSize(const std::string& f, uint64_t* size) override {
    Status s = MaybeFail(FaultOp::kGetFileSize, f);
    return s.ok() ? target_->GetFileSize(f, size) : s;
  }
  Status RenameFile(const std::string& src, const std::string& t) override {
    Status s = MaybeFail(FaultOp::kRename, t);
    for (const std::string* name : {&src, &t}) {
      if (s.ok()) {
        s = CheckNotOpen(*name);
      }
    }
    return s.ok() ? target_->RenameFile(src, t) : s;
  }
  Status SyncDir(const std::string& d) override {
    Status s = MaybeFail(FaultOp::kSyncDir, d);
    return s.ok() ? target_->SyncDir(d) : s;
  }
  Status LockFile(const std::string& f,
                  std::unique_ptr<FileLock>* lock) override {
    if (lock_hook_) {
      lock_hook_();
    }
    Status s = MaybeFail(FaultOp::kLock, f);
    return s.ok() ? target_->LockFile(f, lock) : s;
  }
  size_t MaxOpenFiles() const override {
    return std::min(max_open_files_, target_->MaxOpenFiles());
  }

  // A file wrapper holds one for as long as its file is open.
  class OpenFile {
   public:
    OpenFile(FaultInjectionEnv* env, std::string fname)
        : env_(env), fname_(std::move(fname)) {
      std::lock_guard<std::mutex> l(env_->mu_);
      env_->open_files_.insert(fname_);
    }
    ~OpenFile() { Release(); }
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    void Release() {
      if (env_ != nullptr) {
        std::lock_guard<std::mutex> l(env_->mu_);
        env_->open_files_.erase(env_->open_files_.find(fname_));
      }
      env_ = nullptr;
    }

   private:
    FaultInjectionEnv* env_;
    const std::string fname_;
  };

 private:
  friend class FaultyWritableFile;
  friend class FaultyRandomAccessFile;

  Status CheckNotOpen(const std::string& fname) const {
    std::lock_guard<std::mutex> l(mu_);
    return open_files_.count(fname) == 0 ? Status::OK()
                                         : Status::IOError(fname + ": is open");
  }

  bool AffectsLocked(const std::string& fname) const {
    return fault_suffix_.empty() || fname.ends_with(fault_suffix_);
  }
  void RandomFileOpened() {
    const int now = open_random_files_.fetch_add(1) + 1;
    int most = max_open_random_files_.load();
    while (now > most &&
           !max_open_random_files_.compare_exchange_weak(most, now)) {
    }
  }

  Env* const target_;
  mutable std::mutex mu_;
  uint64_t calls_ = 0;
  uint64_t fail_at_ = 0;
  bool injected_ = false;
  std::set<FaultOp> failing_;
  std::string fault_suffix_;
  std::multiset<std::string> open_files_;
  std::atomic<int64_t> write_budget_{-1};
  std::atomic<bool> short_reads_{false};
  std::atomic<uint64_t> sync_calls_{0};
  std::atomic<uint64_t> random_reads_{0};
  std::atomic<int> open_random_files_{0};
  std::atomic<int> max_open_random_files_{0};
  std::function<void(const std::string&, uint64_t)> read_hook_;
  std::function<void(const std::string&)> open_hook_;
  std::function<void(const std::string&)> close_hook_;
  std::function<void()> lock_hook_;
  size_t max_open_files_ = SIZE_MAX;
};

class FaultySequentialFile final : public SequentialFile {
 public:
  FaultySequentialFile(FaultInjectionEnv* env, std::string fname,
                       std::unique_ptr<SequentialFile> base)
      : env_(env),
        fname_(std::move(fname)),
        base_(std::move(base)),
        open_(env, fname_) {}
  Status Read(size_t n, std::string_view* result, char* scratch) override {
    Status s = env_->MaybeFail(FaultOp::kRead, fname_);
    if (!s.ok()) {
      *result = {};
      return s;
    }
    return base_->Read(n, result, scratch);
  }
  Status Skip(uint64_t n) override {
    Status s = env_->MaybeFail(FaultOp::kRead, fname_);
    return s.ok() ? base_->Skip(n) : s;
  }

 private:
  FaultInjectionEnv* env_;
  const std::string fname_;
  std::unique_ptr<SequentialFile> base_;
  const FaultInjectionEnv::OpenFile open_;
};

class FaultyRandomAccessFile final : public RandomAccessFile {
 public:
  FaultyRandomAccessFile(FaultInjectionEnv* env, std::string fname,
                         std::unique_ptr<RandomAccessFile> base)
      : env_(env),
        fname_(std::move(fname)),
        base_(std::move(base)),
        open_(env, fname_) {
    env_->RandomFileOpened();
  }
  ~FaultyRandomAccessFile() override {
    if (env_->close_hook_) {
      env_->close_hook_(fname_);
    }
    env_->open_random_files_.fetch_sub(1);
  }
  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    env_->random_reads_.fetch_add(1);
    if (env_->read_hook_) {
      env_->read_hook_(fname_, offset);
    }
    Status s = env_->MaybeFail(FaultOp::kRead, fname_);
    if (!s.ok()) {
      *result = {};
      return s;
    }
    if (env_->short_reads_.load() && env_->Affects(fname_) && n > 1) {
      n /= 2;
    }
    return base_->Read(offset, n, result, scratch);
  }

 private:
  FaultInjectionEnv* env_;
  const std::string fname_;
  std::unique_ptr<RandomAccessFile> base_;
  const FaultInjectionEnv::OpenFile open_;
};

class FaultyWritableFile final : public WritableFile {
 public:
  FaultyWritableFile(FaultInjectionEnv* env, std::string fname,
                     std::unique_ptr<WritableFile> base)
      : env_(env),
        fname_(std::move(fname)),
        base_(std::move(base)),
        open_(env, fname_) {}

  Status Append(std::string_view data) override {
    Status s = env_->MaybeFail(FaultOp::kAppend, fname_);
    if (!s.ok()) {
      return s;
    }
    if (env_->Affects(fname_)) {
      const int64_t budget = env_->write_budget_.load();
      if (budget >= 0 && static_cast<int64_t>(data.size()) > budget) {
        // Partial write, then "No space left on device". The part is
        // flushed so it is visible on every Env (stdio buffers otherwise).
        base_->Append(data.substr(0, static_cast<size_t>(budget)))
            .IgnoreError();
        base_->Flush().IgnoreError();
        env_->write_budget_.store(0);
        return Status::IOError("No space left on device (ENOSPC)");
      }
      if (budget >= 0) {
        env_->write_budget_.fetch_sub(static_cast<int64_t>(data.size()));
      }
    }
    return base_->Append(data);
  }
  Status Flush() override {
    Status s = env_->MaybeFail(FaultOp::kFlush, fname_);
    return s.ok() ? base_->Flush() : s;
  }
  Status Sync() override {
    env_->sync_calls_.fetch_add(1);
    Status s = env_->MaybeFail(FaultOp::kSync, fname_);
    return s.ok() ? base_->Sync() : s;
  }
  Status Close() override {
    Status s = env_->MaybeFail(FaultOp::kClose, fname_);
    // A failed close still releases the file, as close(2) does.
    Status base_status = base_->Close();
    open_.Release();
    return s.ok() ? base_status : s;
  }

 private:
  FaultInjectionEnv* env_;
  const std::string fname_;
  std::unique_ptr<WritableFile> base_;
  FaultInjectionEnv::OpenFile open_;
};

inline Status FaultInjectionEnv::NewSequentialFile(
    const std::string& f, std::unique_ptr<SequentialFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenRead, f);
  std::unique_ptr<SequentialFile> base;
  if (s.ok()) {
    s = target_->NewSequentialFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultySequentialFile>(this, f, std::move(base));
  }
  return s;
}

inline Status FaultInjectionEnv::NewRandomAccessFile(
    const std::string& f, std::unique_ptr<RandomAccessFile>* r) {
  if (open_hook_) {
    open_hook_(f);
  }
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenRead, f);
  std::unique_ptr<RandomAccessFile> base;
  if (s.ok()) {
    s = target_->NewRandomAccessFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultyRandomAccessFile>(this, f, std::move(base));
  }
  return s;
}

inline Status FaultInjectionEnv::NewWritableFile(
    const std::string& f, std::unique_ptr<WritableFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenWrite, f);
  std::unique_ptr<WritableFile> base;
  if (s.ok()) {
    s = target_->NewWritableFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultyWritableFile>(this, f, std::move(base));
  }
  return s;
}

inline Status FaultInjectionEnv::NewAppendableFile(
    const std::string& f, std::unique_ptr<WritableFile>* r) {
  r->reset();
  Status s = MaybeFail(FaultOp::kOpenWrite, f);
  std::unique_ptr<WritableFile> base;
  if (s.ok()) {
    s = target_->NewAppendableFile(f, &base);
  }
  if (s.ok()) {
    *r = std::make_unique<FaultyWritableFile>(this, f, std::move(base));
  }
  return s;
}

// ===========================================================================
// PowerCutEnv
// ===========================================================================

// What becomes of the data that was written but not synced.
enum class Unsynced {
  kLost,    // none of it is there
  kPrefix,  // a part of it, cut at any byte
  // The file has its full length, but only some of the writes reached the
  // disk: after them there are zeros.
  kZeros,
};

// Model: a file is an inode with its contents at the last Sync; a directory
// is a map from name to inode, made durable by SyncDir. Directories
// themselves are durable once created (a simplification). What was written
// after the last Sync is at the mercy of Unsynced; with kPrefix and kZeros
// the names that were created, renamed or removed after the last SyncDir may
// also be as they were then or as they are now, each directory by itself.
class PowerCutEnv final : public Env {
 public:
  using Image = std::map<std::string, std::string>;  // path -> contents

  // seed: how much survives, for kPrefix and kZeros.
  explicit PowerCutEnv(Env* target, Unsynced unsynced = Unsynced::kLost,
                       uint64_t seed = 1)
      : target_(target), unsynced_(unsynced), rnd_(seed) {}

  // What a power cut now would leave on disk.
  Image DurableImage() {
    std::lock_guard<std::mutex> l(mu_);
    return DurableImageLocked();
  }

  // Calls before mutating operation n (1-based) take the image a power cut
  // at that moment would leave; see crash_image().
  void SetCrashPoint(uint64_t n) {
    std::lock_guard<std::mutex> l(mu_);
    crash_point_ = n;
    crash_image_.reset();
  }
  // Called when the crash image is taken, in the thread of the call that
  // takes it, e.g. to copy an object store at the same moment. Set before
  // use.
  void SetCrashHook(std::function<void()> hook) {
    crash_hook_ = std::move(hook);
  }
  std::optional<Image> crash_image() const {
    std::lock_guard<std::mutex> l(mu_);
    return crash_image_;
  }
  uint64_t mutating_ops() const {
    std::lock_guard<std::mutex> l(mu_);
    return ops_;
  }

  // Writes an image into env, creating the directories.
  static Status Restore(const Image& image, Env* env) {
    for (const auto& [path, contents] : image) {
      Status s = env->CreateDir(DirName(path));
      if (s.ok()) {
        s = WriteStringToFile(env, contents, path, /*sync=*/true);
      }
      if (!s.ok()) {
        return s;
      }
    }
    return Status::OK();
  }

  // Bookkeeping hooks of the writable file wrapper.
  void BeforeMutation() {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
  }
  void Appended(uint64_t inode, std::string_view data) {
    std::lock_guard<std::mutex> l(mu_);
    Inode& file = inodes_[inode];
    file.contents.append(data.data(), data.size());
    file.writes.push_back(file.contents.size());
  }
  void Synced(uint64_t inode) {
    std::lock_guard<std::mutex> l(mu_);
    inodes_[inode].synced = inodes_[inode].contents.size();
  }

  Status NewSequentialFile(const std::string& f,
                           std::unique_ptr<SequentialFile>* r) override {
    return target_->NewSequentialFile(f, r);
  }
  Status NewRandomAccessFile(const std::string& f,
                             std::unique_ptr<RandomAccessFile>* r) override {
    return target_->NewRandomAccessFile(f, r);
  }
  Status NewWritableFile(const std::string& f,
                         std::unique_ptr<WritableFile>* r) override;
  Status NewAppendableFile(const std::string& f,
                           std::unique_ptr<WritableFile>* r) override;
  bool FileExists(const std::string& f) override {
    return target_->FileExists(f);
  }
  Status GetChildren(const std::string& d,
                     std::vector<std::string>* r) override {
    return target_->GetChildren(d, r);
  }
  Status RemoveFile(const std::string& f) override {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
    Status s = target_->RemoveFile(f);
    if (s.ok()) {
      names_.erase(f);
    }
    return s;
  }
  Status CreateDir(const std::string& d) override {
    return target_->CreateDir(d);
  }
  Status GetFileSize(const std::string& f, uint64_t* size) override {
    return target_->GetFileSize(f, size);
  }
  Status RenameFile(const std::string& src, const std::string& t) override {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
    Status s = target_->RenameFile(src, t);
    if (s.ok()) {
      auto it = names_.find(src);
      if (it != names_.end()) {
        names_[t] = it->second;
        names_.erase(src);
      }
    }
    return s;
  }
  Status SyncDir(const std::string& d) override {
    std::lock_guard<std::mutex> l(mu_);
    BeforeMutationLocked();
    Status s = target_->SyncDir(d);
    if (s.ok()) {
      durable_[d] = EntriesNowLocked(d);
    }
    return s;
  }
  Status LockFile(const std::string& f,
                  std::unique_ptr<FileLock>* lock) override {
    return target_->LockFile(f, lock);
  }

 private:
  struct Inode {
    std::string contents;
    size_t synced = 0;           // so many bytes are durable
    std::vector<size_t> writes;  // the size of the file after each Append
  };

  void BeforeMutationLocked() {
    ++ops_;
    if (ops_ == crash_point_) {
      crash_image_ = DurableImageLocked();
      if (crash_hook_) {
        crash_hook_();
      }
    }
  }
  Image DurableImageLocked() {
    Image image;
    for (const auto& [dir, entries] : durable_) {
      const bool as_now = unsynced_ != Unsynced::kLost && rnd_.OneIn(2);
      for (const auto& [name, inode] :
           as_now ? EntriesNowLocked(dir) : entries) {
        image[dir + "/" + name] = SurvivingContentsLocked(inode);
      }
    }
    return image;
  }
  std::string SurvivingContentsLocked(uint64_t inode) {
    const Inode& file = inodes_[inode];
    const size_t unsynced = file.contents.size() - file.synced;
    if (unsynced == 0 || unsynced_ == Unsynced::kLost) {
      return file.contents.substr(0, file.synced);
    }
    if (unsynced_ == Unsynced::kPrefix) {
      return file.contents.substr(0, file.synced + rnd_.Uniform(unsynced + 1));
    }
    std::vector<size_t> ends = {file.synced};
    for (const size_t end : file.writes) {
      if (end > file.synced) {
        ends.push_back(end);
      }
    }
    std::string result =
        file.contents.substr(0, ends[rnd_.Uniform(ends.size())]);
    result.resize(file.contents.size(), '\0');
    return result;
  }
  std::map<std::string, uint64_t> EntriesNowLocked(
      const std::string& dir) const {
    std::map<std::string, uint64_t> entries;
    for (const auto& [path, inode] : names_) {
      if (DirName(path) == dir) {
        entries[path.substr(dir.size() + 1)] = inode;
      }
    }
    return entries;
  }
  uint64_t NewInodeLocked(const std::string& path) {
    const uint64_t inode = next_inode_++;
    names_[path] = inode;
    return inode;
  }

  Env* const target_;
  const Unsynced unsynced_;
  mutable std::mutex mu_;
  Random rnd_;
  std::map<std::string, uint64_t> names_;  // current namespace
  std::map<std::string, std::map<std::string, uint64_t>> durable_;
  std::map<uint64_t, Inode> inodes_;
  uint64_t next_inode_ = 1;
  uint64_t ops_ = 0;
  uint64_t crash_point_ = 0;
  std::function<void()> crash_hook_;
  std::optional<Image> crash_image_;
};

class PowerCutWritableFile final : public WritableFile {
 public:
  PowerCutWritableFile(PowerCutEnv* env, uint64_t inode,
                       std::unique_ptr<WritableFile> base)
      : env_(env), inode_(inode), base_(std::move(base)) {}
  Status Append(std::string_view data) override {
    env_->BeforeMutation();
    Status s = base_->Append(data);
    if (s.ok()) {
      env_->Appended(inode_, data);
    }
    return s;
  }
  Status Flush() override { return base_->Flush(); }
  Status Sync() override {
    env_->BeforeMutation();
    Status s = base_->Sync();
    if (s.ok()) {
      env_->Synced(inode_);
    }
    return s;
  }
  Status Close() override { return base_->Close(); }

 private:
  PowerCutEnv* env_;
  const uint64_t inode_;
  std::unique_ptr<WritableFile> base_;
};

inline Status PowerCutEnv::NewWritableFile(const std::string& f,
                                           std::unique_ptr<WritableFile>* r) {
  std::lock_guard<std::mutex> l(mu_);
  BeforeMutationLocked();
  std::unique_ptr<WritableFile> base;
  Status s = target_->NewWritableFile(f, &base);
  if (s.ok()) {
    *r = std::make_unique<PowerCutWritableFile>(this, NewInodeLocked(f),
                                                std::move(base));
  }
  return s;
}

inline Status PowerCutEnv::NewAppendableFile(const std::string& f,
                                             std::unique_ptr<WritableFile>* r) {
  std::lock_guard<std::mutex> l(mu_);
  BeforeMutationLocked();
  std::unique_ptr<WritableFile> base;
  Status s = target_->NewAppendableFile(f, &base);
  if (s.ok()) {
    auto it = names_.find(f);
    const uint64_t inode = it != names_.end() ? it->second : NewInodeLocked(f);
    *r = std::make_unique<PowerCutWritableFile>(this, inode, std::move(base));
  }
  return s;
}

}  // namespace lsm::test
