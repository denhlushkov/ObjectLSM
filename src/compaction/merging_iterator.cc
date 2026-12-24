// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "compaction/merging_iterator.h"

#include <cassert>
#include <queue>

namespace lsm {

namespace {

class MergingIterator final : public Iterator {
 public:
  MergingIterator(const Comparator* comparator,
                  std::vector<std::unique_ptr<Iterator>> children)
      : comparator_(comparator),
        children_(std::move(children)),
        heap_(HeapOrder{this}) {}

  bool Valid() const override { return !heap_.empty(); }

  void SeekToFirst() override {
    Reposition([](Iterator* it) { it->SeekToFirst(); });
  }

  void Seek(std::string_view target) override {
    Reposition([&](Iterator* it) { it->Seek(target); });
  }

  void Next() override {
    assert(Valid());
    const size_t top = heap_.top();
    heap_.pop();
    Iterator* child = children_[top].get();
    child->Next();
    Push(top);
  }

  std::string_view key() const override {
    assert(Valid());
    return children_[heap_.top()]->key();
  }
  std::string_view value() const override {
    assert(Valid());
    return children_[heap_.top()]->value();
  }
  Status status() const override { return status_; }

 private:
  // priority_queue keeps the "largest" element on top, so the order is
  // reversed: a is below b when a's key is greater, or equal keys and a is
  // an older (higher-index) child.
  struct HeapOrder {
    const MergingIterator* self;
    bool operator()(size_t a, size_t b) const {
      const int r = self->comparator_->Compare(self->children_[a]->key(),
                                               self->children_[b]->key());
      return r > 0 || (r == 0 && a > b);
    }
  };

  // After an error the heap is empty and stays empty: the children are not
  // asked again.
  template <typename Fn>
  void Reposition(Fn position) {
    heap_ = Heap(HeapOrder{this});
    for (size_t i = 0; i < children_.size() && status_.ok(); ++i) {
      position(children_[i].get());
      Push(i);
    }
  }

  // Adds child i to the heap if it is positioned; records its error.
  void Push(size_t i) {
    Iterator* child = children_[i].get();
    if (child->Valid()) {
      heap_.push(i);
    } else if (!child->status().ok()) {
      status_ = child->status();
      heap_ = Heap(HeapOrder{this});
    }
  }

  using Heap = std::priority_queue<size_t, std::vector<size_t>, HeapOrder>;

  const Comparator* const comparator_;
  std::vector<std::unique_ptr<Iterator>> children_;
  Heap heap_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewMergingIterator(
    const Comparator* comparator,
    std::vector<std::unique_ptr<Iterator>> children) {
  return std::make_unique<MergingIterator>(comparator, std::move(children));
}

}  // namespace lsm
