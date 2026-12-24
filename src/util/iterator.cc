// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "lsm/iterator.h"

#include <cassert>

namespace lsm {

namespace {

class ErrorIterator final : public Iterator {
 public:
  explicit ErrorIterator(Status s) : status_(std::move(s)) {}
  bool Valid() const override { return false; }
  void SeekToFirst() override {}
  void Seek(std::string_view) override {}
  void Next() override { assert(false); }
  std::string_view key() const override {
    assert(false);
    return {};
  }
  std::string_view value() const override {
    assert(false);
    return {};
  }
  Status status() const override { return status_; }

 private:
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewErrorIterator(const Status& status) {
  return std::make_unique<ErrorIterator>(status);
}

}  // namespace lsm
