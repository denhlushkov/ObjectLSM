// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// An object store for fault injection and request accounting.
//
// FaultInjectionObjectStore wraps another store. Every request can fail:
// a writer's Close (the write), GetRange, GetSize, List, Delete and
// DeleteMany, which counts as one kDelete. A failed
// write or delete either never reached the store (the default) or reached
// it and lost its answer (SetLoseAnswers), the two outcomes the contract in
// lsm/object_store.h allows for an IOError. Every request is counted, so a
// test can fail request k for k = 1, 2, ... until a run completes without a
// fault, and can check how many requests of each kind an operation costs.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm::test {

enum class ObjectOp {
  kWrite,  // ObjectWriter::Close (and so Put)
  kRead,   // GetRange (and so Get)
  kGetSize,
  kList,
  kDelete,  // Delete, or a whole DeleteMany
};
inline constexpr size_t kObjectOpCount = 5;

// Passes every call on to another store; a test overrides the one that it
// changes.
class ForwardingObjectStore : public ObjectStore {
 public:
  explicit ForwardingObjectStore(ObjectStore* target) : target_(target) {}

  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    return target_->NewWriter(key, mode, result);
  }
  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    return target_->GetRange(key, offset, n, data);
  }
  Status GetSize(const std::string& key, uint64_t* size) override {
    return target_->GetSize(key, size);
  }
  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    return target_->List(prefix, start_after, result);
  }
  Status Delete(const std::string& key) override {
    return target_->Delete(key);
  }
  Status DeleteMany(const std::vector<std::string>& keys,
                    std::vector<std::string>* failed) override {
    return target_->DeleteMany(keys, failed);
  }

 private:
  ObjectStore* const target_;
};

class FaultInjectionObjectStore final : public ObjectStore {
 public:
  explicit FaultInjectionObjectStore(ObjectStore* target) : target_(target) {}

  // --- Counter loop ---------------------------------------------------------
  // Restarts the request counter; the k-th request from now on (1-based)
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
  // Every request of this kind fails.
  void SetFailing(ObjectOp op, bool fail) {
    std::lock_guard<std::mutex> l(mu_);
    failing_[static_cast<size_t>(op)] = fail;
  }
  // A failing write or delete still takes effect: its answer is lost, not
  // its request.
  void SetLoseAnswers(bool on) {
    std::lock_guard<std::mutex> l(mu_);
    lose_answers_ = on;
  }
  // DeleteMany deletes all objects but this one, which it names as failed;
  // Delete fails for it. "" for none.
  void SetUndeletable(const std::string& key) {
    std::lock_guard<std::mutex> l(mu_);
    undeletable_ = key;
  }
  // Called before every request with its kind and key (the prefix for
  // kList, the first key for DeleteMany), e.g. to let another writer in first; outside the lock, on the
  // thread of the request. It may be set while requests run, on threads of
  // an engine for instance: a request under way then may still call the
  // hook it replaces.
  void SetHook(std::function<void(ObjectOp, const std::string&)> hook) {
    std::shared_ptr<const Hook> shared;
    if (hook) {
      shared = std::make_shared<const Hook>(std::move(hook));
    }
    std::lock_guard<std::mutex> l(mu_);
    hook_ = std::move(shared);
  }
  // Called with the prefix after a listing that worked, before its caller gets
  // it, e.g. to change the store meanwhile. Set before use.
  void SetAfterList(std::function<void(const std::string&)> hook) {
    after_list_ = std::move(hook);
  }
  void ClearFaults() {
    FailNthCall(0);
    std::lock_guard<std::mutex> l(mu_);
    failing_.fill(false);
    lose_answers_ = false;
    undeletable_.clear();
  }

  // --- Accounting -----------------------------------------------------------
  // Requests of a kind made so far, failed ones included.
  uint64_t requests(ObjectOp op) const {
    std::lock_guard<std::mutex> l(mu_);
    return requests_[static_cast<size_t>(op)];
  }
  uint64_t bytes_written() const {
    std::lock_guard<std::mutex> l(mu_);
    return bytes_written_;
  }
  uint64_t bytes_read() const {
    std::lock_guard<std::mutex> l(mu_);
    return bytes_read_;
  }
  void ResetCounters() {
    std::lock_guard<std::mutex> l(mu_);
    requests_.fill(0);
    bytes_written_ = 0;
    bytes_read_ = 0;
  }

  // --- ObjectStore ----------------------------------------------------------
  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    std::unique_ptr<ObjectWriter> inner;
    Status s = target_->NewWriter(key, mode, &inner);
    result->reset();
    if (s.ok()) {
      *result = std::make_unique<Writer>(this, key, std::move(inner));
    }
    return s;
  }

  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    if (Begin(ObjectOp::kRead, key) != Fault::kNone) {
      data->clear();
      return Status::IOError(key + ": injected read fault");
    }
    Status s = target_->GetRange(key, offset, n, data);
    std::lock_guard<std::mutex> l(mu_);
    bytes_read_ += data->size();
    return s;
  }

  Status GetSize(const std::string& key, uint64_t* size) override {
    if (Begin(ObjectOp::kGetSize, key) != Fault::kNone) {
      *size = 0;
      return Status::IOError(key + ": injected fault");
    }
    return target_->GetSize(key, size);
  }

  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    if (Begin(ObjectOp::kList, prefix) != Fault::kNone) {
      result->clear();
      return Status::IOError(prefix + ": injected list fault");
    }
    Status s = target_->List(prefix, start_after, result);
    if (s.ok() && after_list_) {
      after_list_(prefix);
    }
    return s;
  }

  Status Delete(const std::string& key) override {
    const Fault fault = Begin(ObjectOp::kDelete, key);
    if (fault == Fault::kDrop || (!key.empty() && key == Undeletable())) {
      return Status::IOError(key + ": injected delete fault");
    }
    Status s = target_->Delete(key);
    if (fault == Fault::kLoseAnswer) {
      s.IgnoreError();
      return Status::IOError(key + ": injected delete fault, answer lost");
    }
    return s;
  }

  Status DeleteMany(const std::vector<std::string>& keys,
                    std::vector<std::string>* failed) override {
    if (keys.empty()) {
      return target_->DeleteMany(keys, failed);  // no request
    }
    const Fault fault = Begin(ObjectOp::kDelete, keys.front());
    if (fault == Fault::kNone) {
      const std::string undeletable = Undeletable();
      std::vector<std::string> others = keys;
      const bool refused =
          !undeletable.empty() && std::erase(others, undeletable) > 0;
      Status s = target_->DeleteMany(others, failed);
      if (refused && failed != nullptr) {
        failed->push_back(undeletable);
      }
      return s.ok() && refused
                 ? Status::IOError(undeletable + ": injected delete fault")
                 : s;
    }
    if (fault == Fault::kLoseAnswer) {
      target_->DeleteMany(keys, nullptr).IgnoreError();
    }
    if (failed != nullptr) {
      *failed = keys;
    }
    return Status::IOError(keys.front() + ": injected delete fault");
  }

 private:
  enum class Fault { kNone, kDrop, kLoseAnswer };

  class Writer final : public ObjectWriter {
   public:
    Writer(FaultInjectionObjectStore* store, std::string key,
           std::unique_ptr<ObjectWriter> inner)
        : store_(store), key_(std::move(key)), inner_(std::move(inner)) {}

    Status Append(std::string_view data) override {
      if (closed_) {
        return Status::IOError(key_ + ": the writer is closed");
      }
      size_ += data.size();
      return inner_->Append(data);
    }

    Status Close() override {
      if (closed_) {
        return close_status_;
      }
      closed_ = true;
      const Fault fault = store_->Begin(ObjectOp::kWrite, key_);
      if (fault == Fault::kDrop) {
        inner_.reset();  // abandoned: nothing is published
        close_status_ = Status::IOError(key_ + ": injected write fault");
        return close_status_;
      }
      close_status_ = inner_->Close();
      if (close_status_.ok()) {
        std::lock_guard<std::mutex> l(store_->mu_);
        store_->bytes_written_ += size_;
      }
      if (fault == Fault::kLoseAnswer) {
        close_status_ =
            Status::IOError(key_ + ": injected write fault, answer lost");
      }
      return close_status_;
    }

   private:
    FaultInjectionObjectStore* const store_;
    const std::string key_;
    std::unique_ptr<ObjectWriter> inner_;
    uint64_t size_ = 0;
    bool closed_ = false;
    Status close_status_;
  };

  Fault Begin(ObjectOp op, const std::string& key) {
    std::shared_ptr<const Hook> hook;
    {
      std::lock_guard<std::mutex> l(mu_);
      hook = hook_;
    }
    if (hook) {
      (*hook)(op, key);
    }
    std::lock_guard<std::mutex> l(mu_);
    ++requests_[static_cast<size_t>(op)];
    ++calls_;
    const bool fail = failing_[static_cast<size_t>(op)] ||
                      (fail_at_ != 0 && calls_ == fail_at_);
    if (!fail) {
      return Fault::kNone;
    }
    injected_ = true;
    const bool changes = op == ObjectOp::kWrite || op == ObjectOp::kDelete;
    return lose_answers_ && changes ? Fault::kLoseAnswer : Fault::kDrop;
  }

  std::string Undeletable() const {
    std::lock_guard<std::mutex> l(mu_);
    return undeletable_;
  }

  using Hook = std::function<void(ObjectOp, const std::string&)>;

  ObjectStore* const target_;
  std::shared_ptr<const Hook> hook_;  // guarded by mu_
  std::function<void(const std::string&)> after_list_;

  mutable std::mutex mu_;
  uint64_t calls_ = 0;
  uint64_t fail_at_ = 0;
  bool injected_ = false;
  bool lose_answers_ = false;
  std::string undeletable_;
  std::array<bool, kObjectOpCount> failing_{};
  std::array<uint64_t, kObjectOpCount> requests_{};
  uint64_t bytes_written_ = 0;
  uint64_t bytes_read_ = 0;
};

}  // namespace lsm::test
