// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/table_store.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <set>
#include <string_view>
#include <thread>
#include <vector>

#include "db/filename.h"

namespace lsm {

namespace {

constexpr std::string_view kTableDir = "sst/";
constexpr std::string_view kIdentityName = "IDENTITY";
// Bytes of the local file that an upload reads at once.
constexpr size_t kUploadChunkSize = size_t{1} << 20;

std::string NotSupportedOn(const std::string& fname, const char* call) {
  return fname + ": " + call +
         " is not supported on a table in an object store";
}

// A table object, read by ranges. Opening it makes no request.
class ObjectTableFile final : public RandomAccessFile {
 public:
  ObjectTableFile(ObjectStore* store, std::string key)
      : store_(store), key_(std::move(key)) {}

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    *result = {};
    std::string data;
    Status s = store_->GetRange(key_, offset, n, &data);
    if (s.is_not_found()) {
      // NotFound means "no such key" to the callers of a lookup.
      return Status::Corruption(key_ + ": the table object is missing");
    }
    if (!s.ok()) {
      return s;
    }
    if (data.size() > n) {
      return Status::Corruption(key_ +
                                ": the store returned more bytes than "
                                "were asked for");
    }
    std::memcpy(scratch, data.data(), data.size());
    *result = std::string_view(scratch, data.size());
    return Status::OK();
  }

 private:
  ObjectStore* const store_;
  const std::string key_;
};

class TableStoreEnv final : public Env {
 public:
  TableStoreEnv(Env* base, const std::string& dbname, ObjectStore* store,
                const std::string& prefix, const ExternalTableKeys* external)
      : base_(base),
        dbname_(dbname),
        dir_prefix_(dbname + "/"),
        store_(store),
        prefix_(prefix),
        external_(external) {}

  Status NewSequentialFile(const std::string& fname,
                           std::unique_ptr<SequentialFile>* result) override {
    if (IsTable(fname)) {
      result->reset();
      return Status::NotSupported(NotSupportedOn(fname, "NewSequentialFile"));
    }
    return base_->NewSequentialFile(fname, result);
  }

  Status NewRandomAccessFile(
      const std::string& fname,
      std::unique_ptr<RandomAccessFile>* result) override {
    FileNumber number;
    if (IsTable(fname, &number)) {
      *result = std::make_unique<ObjectTableFile>(store_, Key(number));
      return Status::OK();
    }
    return base_->NewRandomAccessFile(fname, result);
  }

  Status NewWritableFile(const std::string& fname,
                         std::unique_ptr<WritableFile>* result) override {
    if (IsTable(fname)) {
      result->reset();
      return Status::NotSupported(NotSupportedOn(fname, "NewWritableFile"));
    }
    return base_->NewWritableFile(fname, result);
  }

  Status NewAppendableFile(const std::string& fname,
                           std::unique_ptr<WritableFile>* result) override {
    if (IsTable(fname)) {
      result->reset();
      return Status::NotSupported(NotSupportedOn(fname, "NewAppendableFile"));
    }
    return base_->NewAppendableFile(fname, result);
  }

  bool FileExists(const std::string& fname) override {
    FileNumber number;
    if (IsTable(fname, &number)) {
      uint64_t size = 0;
      return store_->GetSize(Key(number), &size).ok();
    }
    return base_->FileExists(fname);
  }

  Status GetChildren(const std::string& dir,
                     std::vector<std::string>* result) override {
    Status s = base_->GetChildren(dir, result);
    if (!s.ok() || dir != dbname_) {
      return s;
    }
    std::vector<ObjectInfo> objects;
    const std::string table_prefix = prefix_ + std::string(kTableDir);
    s = store_->List(table_prefix, "", &objects);
    if (!s.ok()) {
      result->clear();
      return s;
    }
    std::set<std::string> names(result->begin(), result->end());
    for (const ObjectInfo& object : objects) {
      // Only what TableObjectKey makes: e.g. not "sst/x/000123.sst".
      const std::string name = object.key.substr(table_prefix.size());
      FileNumber number;
      FileType type;
      if (ParseFileName(name, &number, &type) && type == FileType::kTableFile &&
          names.insert(name).second) {
        result->push_back(name);
      }
    }
    return Status::OK();
  }

  Status RemoveFile(const std::string& fname) override {
    FileNumber number;
    if (IsTable(fname, &number)) {
      if (external_ != nullptr && external_->Find(number)) {
        return Status::NotSupported(
            fname + ": a table of another database is not removed");
      }
      return store_->Delete(Key(number));
    }
    return base_->RemoveFile(fname);
  }

  Status CreateDir(const std::string& dirname) override {
    return base_->CreateDir(dirname);
  }

  Status GetFileSize(const std::string& fname, uint64_t* size) override {
    FileNumber number;
    if (IsTable(fname, &number)) {
      return store_->GetSize(Key(number), size);
    }
    return base_->GetFileSize(fname, size);
  }

  Status RenameFile(const std::string& src,
                    const std::string& target) override {
    if (IsTable(src)) {
      return Status::NotSupported(NotSupportedOn(src, "RenameFile"));
    }
    FileNumber number;
    if (!IsTable(target, &number)) {
      return base_->RenameFile(src, target);
    }
    Status s = Upload(src, Key(number));
    if (s.ok()) {
      // The table is published; a .tmp file that stays is removed by the
      // next Open.
      base_->RemoveFile(src).IgnoreError();
    }
    return s;
  }

  Status SyncDir(const std::string& dirname) override {
    return base_->SyncDir(dirname);
  }

  Status LockFile(const std::string& fname,
                  std::unique_ptr<FileLock>* lock) override {
    return base_->LockFile(fname, lock);
  }

  size_t MaxOpenFiles() const override { return base_->MaxOpenFiles(); }

 private:
  // True if fname is a table of the database: <dbname>/<number>.sst.
  bool IsTable(const std::string& fname, FileNumber* number = nullptr) const {
    if (!fname.starts_with(dir_prefix_)) {
      return false;
    }
    FileNumber n;
    FileType type;
    if (!ParseFileName(std::string_view(fname).substr(dir_prefix_.size()), &n,
                       &type) ||
        type != FileType::kTableFile) {
      return false;
    }
    if (number != nullptr) {
      *number = n;
    }
    return true;
  }

  std::string Key(FileNumber number) const {
    if (external_ != nullptr) {
      if (std::optional<std::string> key = external_->Find(number)) {
        return std::move(*key);
      }
    }
    return TableObjectKey(prefix_, number);
  }

  Status Upload(const std::string& src, const std::string& key) {
    std::unique_ptr<SequentialFile> file;
    Status s = base_->NewSequentialFile(src, &file);
    if (!s.ok()) {
      return s;
    }
    std::unique_ptr<ObjectWriter> writer;
    s = store_->NewWriter(key, WriteMode::kIfAbsent, &writer);
    if (!s.ok()) {
      return s;
    }
    std::vector<char> scratch(kUploadChunkSize);
    while (true) {
      std::string_view chunk;
      s = file->Read(scratch.size(), &chunk, scratch.data());
      if (!s.ok() || chunk.empty()) {
        break;
      }
      s = writer->Append(chunk);
      if (!s.ok()) {
        break;
      }
    }
    // Destroying a writer that was not closed abandons its object.
    s = s.ok() ? writer->Close() : s;
    if (s.is_already_exists()) {
      // An earlier attempt of this upload may have written the object and
      // lost its answer: a store that retries then finds the object. No
      // other writer uses this number (each epoch has its own range, and
      // Open marks every listed table as used), but compare the bytes.
      std::string local, stored;
      Status read = ReadFileToString(base_, src, &local);
      if (read.ok()) {
        read = store_->Get(key, &stored);
      }
      if (read.ok() && local == stored) {
        s = Status::OK();
      }
    }
    return s;
  }

  Env* const base_;
  const std::string dbname_;
  const std::string dir_prefix_;
  ObjectStore* const store_;
  const std::string prefix_;
  const ExternalTableKeys* const external_;  // may be null
};

}  // namespace

Status CheckObjectPrefix(const std::string& prefix) {
  if (!prefix.empty() && !prefix.ends_with('/')) {
    return Status::InvalidArgument("object_prefix must be empty or end in /");
  }
  // The longest keys: a table with the largest file number, and IDENTITY.
  for (const std::string& key :
       {TableObjectKey(prefix, FileNumber(kMaxFileNumber)),
        IdentityObjectKey(prefix)}) {
    Status s = CheckObjectKey(key);
    if (!s.ok()) {
      return Status::InvalidArgument("object_prefix makes an invalid key: " +
                                     s.message());
    }
  }
  return Status::OK();
}

std::string TableObjectKey(const std::string& prefix, FileNumber number) {
  // TableFileName("", n) is "/000123.sst".
  return prefix + std::string(kTableDir) + TableFileName("", number).substr(1);
}

std::string IdentityObjectKey(const std::string& prefix) {
  return prefix + std::string(kIdentityName);
}

void ExternalTableKeys::Set(FileNumber number, const std::string& key) {
  std::lock_guard<std::mutex> l(mu_);
  keys_.emplace(number, key);
}

std::optional<std::string> ExternalTableKeys::Find(FileNumber number) const {
  std::lock_guard<std::mutex> l(mu_);
  const auto it = keys_.find(number);
  if (it == keys_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::unique_ptr<Env> NewTableStoreEnv(Env* base, const std::string& dbname,
                                      ObjectStore* store,
                                      const std::string& prefix,
                                      const ExternalTableKeys* external) {
  return std::make_unique<TableStoreEnv>(base, dbname, store, prefix, external);
}

std::string NewDatabaseId() {
  // random_device is the source; the clocks and the thread make two ids
  // differ even where it is deterministic.
  std::random_device device;
  uint64_t words[2];
  for (uint64_t& word : words) {
    word = (uint64_t{device()} << 32) ^ device();
  }
  const auto now = static_cast<uint64_t>(
      std::chrono::system_clock::now().time_since_epoch().count());
  const auto ticks = static_cast<uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const auto thread = static_cast<uint64_t>(
      std::hash<std::thread::id>()(std::this_thread::get_id()));
  words[0] ^= now * 0x9E3779B97F4A7C15ULL;
  words[1] ^= (ticks ^ (thread << 1)) * 0xC2B2AE3D27D4EB4FULL;
  char buf[33];
  std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                static_cast<unsigned long long>(words[0]),
                static_cast<unsigned long long>(words[1]));
  return buf;
}

Status ClaimObjectPrefix(ObjectStore& store, const std::string& prefix,
                         const std::string& id, bool has_tables) {
  const std::string key = IdentityObjectKey(prefix);
  auto compare = [&](const std::string& contents) {
    return contents == id ? Status::OK()
                          : Status::InvalidArgument(
                                key + " names another database: the prefix \"" +
                                prefix + "\" belongs to it");
  };
  std::string contents;
  Status s = store.Get(key, &contents);
  if (s.ok()) {
    return compare(contents);
  }
  if (!s.is_not_found()) {
    return s;
  }
  if (has_tables) {
    return Status::Corruption(key + ": missing, but the database has tables");
  }
  // Tables that no database owns: Open would delete them as leftovers.
  std::vector<ObjectInfo> tables;
  s = store.List(prefix + std::string(kTableDir), "", &tables);
  if (!s.ok()) {
    return s;
  }
  if (!tables.empty()) {
    return Status::InvalidArgument(
        "the prefix \"" + prefix +
        "\" holds tables, but no IDENTITY: " + tables.front().key);
  }
  s = store.Put(key, id, WriteMode::kIfAbsent);
  if (s.is_already_exists()) {
    // Another database came first, or an earlier attempt of this one.
    s = store.Get(key, &contents);
    if (s.ok()) {
      return compare(contents);
    }
  }
  return s;
}

}  // namespace lsm
