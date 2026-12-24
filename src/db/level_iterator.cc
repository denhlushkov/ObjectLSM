// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/level_iterator.h"

#include <algorithm>
#include <cassert>

namespace lsm {

namespace {

class LevelIterator final : public Iterator {
 public:
  LevelIterator(const std::vector<std::shared_ptr<TableFile>>* files,
                const Comparator* comparator, size_t prefetch_window)
      : files_(*files),
        comparator_(comparator),
        prefetch_window_(prefetch_window) {}

  bool Valid() const override {
    return table_iter_ != nullptr && table_iter_->Valid();
  }

  void SeekToFirst() override {
    OpenTable(0);
    if (table_iter_) {
      table_iter_->SeekToFirst();
    }
    SkipFinishedTables();
  }

  void Seek(std::string_view target) override {
    // The first table that ends at or after the target.
    const auto it = std::lower_bound(
        files_.begin(), files_.end(), target,
        [this](const std::shared_ptr<TableFile>& f, std::string_view key) {
          return comparator_->Compare(f->meta().largest, key) < 0;
        });
    OpenTable(static_cast<size_t>(it - files_.begin()));
    if (table_iter_) {
      table_iter_->Seek(target);
    }
    SkipFinishedTables();
  }

  void Next() override {
    assert(Valid());
    table_iter_->Next();
    SkipFinishedTables();
  }

  std::string_view key() const override {
    assert(Valid());
    return table_iter_->key();
  }
  std::string_view value() const override {
    assert(Valid());
    return table_iter_->value();
  }
  Status status() const override { return status_; }

 private:
  // Makes table i the current one, not positioned; there is none past the end
  // of the level, nor after an error.
  void OpenTable(size_t i) {
    index_ = i;
    table_iter_.reset();
    if (status_.ok() && i < files_.size()) {
      table_iter_ = files_[i]->table().NewIterator(prefetch_window_);
    }
  }

  // While the current table has no entry left: starts the next one.
  void SkipFinishedTables() {
    while (table_iter_ && !table_iter_->Valid()) {
      status_ = table_iter_->status();
      OpenTable(index_ + 1);
      if (table_iter_) {
        table_iter_->SeekToFirst();
      }
    }
  }

  const std::vector<std::shared_ptr<TableFile>>& files_;
  const Comparator* const comparator_;
  const size_t prefetch_window_;
  size_t index_ = 0;  // of the table that table_iter_ reads
  std::unique_ptr<Iterator> table_iter_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewLevelIterator(
    const std::vector<std::shared_ptr<TableFile>>* files,
    const Comparator* comparator, size_t prefetch_window) {
  return std::make_unique<LevelIterator>(files, comparator, prefetch_window);
}

}  // namespace lsm
