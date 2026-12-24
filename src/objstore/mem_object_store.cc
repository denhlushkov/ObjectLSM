// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Object store in memory: a sorted map from key to an immutable value. A
// read takes a reference to the value under the lock and copies outside it,
// so a write that replaces the object meanwhile does not disturb it.
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "lsm/object_store.h"
#include "objstore/object_key.h"

namespace lsm {

namespace {

using Value = std::shared_ptr<const std::string>;

class MemObjectStore;

class MemObjectWriter final : public ObjectWriter {
 public:
  MemObjectWriter(MemObjectStore* store, std::string key, WriteMode mode)
      : store_(store), key_(std::move(key)), mode_(mode) {}

  Status Append(std::string_view data) override {
    if (closed_) {
      return Status::IOError(key_ + ": the writer is closed");
    }
    data_.append(data);
    return Status::OK();
  }

  Status Close() override;

 private:
  MemObjectStore* const store_;
  const std::string key_;
  const WriteMode mode_;
  std::string data_;
  bool closed_ = false;
  Status close_status_;
};

class MemObjectStore final : public ObjectStore {
 public:
  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    result->reset();
    Status s = CheckObjectKey(key);
    if (s.ok()) {
      *result = std::make_unique<MemObjectWriter>(this, key, mode);
    }
    return s;
  }

  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    data->clear();
    Value value;
    Status s = Find(key, &value);
    if (s.ok() && offset < value->size()) {
      const size_t start = static_cast<size_t>(offset);
      data->assign(*value, start, std::min(n, value->size() - start));
    }
    return s;
  }

  Status GetSize(const std::string& key, uint64_t* size) override {
    *size = 0;
    Value value;
    Status s = Find(key, &value);
    if (s.ok()) {
      *size = value->size();
    }
    return s;
  }

  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    result->clear();
    Status s = CheckObjectKeyText(prefix, "the prefix");
    if (s.ok()) {
      s = CheckObjectKeyText(start_after, "start_after");
    }
    if (!s.ok()) {
      return s;
    }
    std::lock_guard<std::mutex> l(mu_);
    auto it = start_after < prefix ? objects_.lower_bound(prefix)
                                   : objects_.upper_bound(start_after);
    for (; it != objects_.end() && it->first.starts_with(prefix); ++it) {
      result->push_back({it->first, it->second->size()});
    }
    return Status::OK();
  }

  Status Delete(const std::string& key) override {
    Status s = CheckObjectKey(key);
    if (s.ok()) {
      std::lock_guard<std::mutex> l(mu_);
      objects_.erase(key);
    }
    return s;
  }

  Status Publish(const std::string& key, WriteMode mode, std::string data) {
    auto value = std::make_shared<const std::string>(std::move(data));
    std::lock_guard<std::mutex> l(mu_);
    if (mode == WriteMode::kIfAbsent) {
      if (!objects_.emplace(key, std::move(value)).second) {
        return Status::AlreadyExists(key);
      }
    } else {
      objects_[key] = std::move(value);
    }
    return Status::OK();
  }

 private:
  Status Find(const std::string& key, Value* value) {
    Status s = CheckObjectKey(key);
    if (!s.ok()) {
      return s;
    }
    std::lock_guard<std::mutex> l(mu_);
    const auto it = objects_.find(key);
    if (it == objects_.end()) {
      return Status::NotFound(key);
    }
    *value = it->second;
    return Status::OK();
  }

  std::mutex mu_;
  std::map<std::string, Value> objects_;
};

Status MemObjectWriter::Close() {
  if (!closed_) {
    closed_ = true;
    close_status_ = store_->Publish(key_, mode_, std::move(data_));
    data_.clear();
  }
  return close_status_;
}

}  // namespace

std::unique_ptr<ObjectStore> NewMemObjectStore() {
  return std::make_unique<MemObjectStore>();
}

}  // namespace lsm
