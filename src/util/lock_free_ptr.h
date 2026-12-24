// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// LockFreeSharedPtr<T>: a shared_ptr that any number of threads copy while
// one thread replaces it. Load() takes no lock and never waits: a reader is
// not blocked by a writer, by another reader, or by a thread that the system
// stopped in the middle of either call (design doc 2.3 asks this of Get).
//
// std::atomic<std::shared_ptr> would do, but the standard libraries we build
// with implement it with a lock. This class uses hazard pointers instead:
//  * the current value lives in a heap node, and an atomic pointer names it;
//  * a reader announces the node it is about to read in a slot, checks that
//    the node is still the current one, copies the shared_ptr out of it and
//    clears the slot. The announcement lasts a few instructions, whatever the
//    reader does with its copy afterwards;
//  * Store() swaps the pointer and frees the replaced nodes that no slot
//    announces. A node that is announced at that moment is freed by a later
//    Store() or by the destructor.
// The announcement and the check are sequentially consistent, as are the
// swap and the look at the slots. So either Store() sees the announcement,
// or the reader sees the new pointer and starts again.
//
// The slots are reused and their number grows to the largest number of
// Load() calls that ever ran at once.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace lsm {

template <typename T>
class LockFreeSharedPtr {
 public:
  LockFreeSharedPtr() = default;
  LockFreeSharedPtr(const LockFreeSharedPtr&) = delete;
  LockFreeSharedPtr& operator=(const LockFreeSharedPtr&) = delete;
  // REQUIRES: no other thread uses the object any more.
  ~LockFreeSharedPtr() {
    delete current_.load(std::memory_order_relaxed);
    for (const Node* node : retired_) {
      delete node;
    }
    for (auto& list : slots_) {
      for (Slot* slot = list.load(std::memory_order_relaxed);
           slot != nullptr;) {
        delete std::exchange(slot, slot->next);
      }
    }
  }

  // The current value (nullptr before the first Store). Any thread.
  std::shared_ptr<T> Load() const {
    Slot* const slot = ClaimSlot();
    const Node* node = current_.load(std::memory_order_acquire);
    while (true) {
      slot->announced.store(node, std::memory_order_seq_cst);
      const Node* const now = current_.load(std::memory_order_seq_cst);
      if (now == node) {
        break;
      }
      node = now;  // replaced in between; the old node may be gone
    }
    std::shared_ptr<T> value = node != nullptr ? node->value : nullptr;
    slot->announced.store(nullptr, std::memory_order_release);
    slot->claimed.store(false, std::memory_order_release);
    return value;
  }

  // Replaces the value. REQUIRES: one Store at a time (the engine calls it
  // under its mutex). May release the last reference to an older value.
  void Store(std::shared_ptr<T> value) {
    const Node* const old = current_.exchange(new Node{std::move(value)},
                                              std::memory_order_seq_cst);
    if (old != nullptr) {
      retired_.push_back(old);
    }
    std::vector<const Node*> in_use;
    for (const Node* node : retired_) {
      if (IsAnnounced(node)) {
        in_use.push_back(node);
      } else {
        delete node;
      }
    }
    retired_ = std::move(in_use);
  }

 private:
  struct Node {
    std::shared_ptr<T> value;
  };
  // On a cache line of its own, so readers on different slots do not slow
  // each other down.
  struct alignas(64) Slot {
    std::atomic<bool> claimed{true};  // by the thread that creates it
    std::atomic<const Node*> announced{nullptr};
    Slot* next = nullptr;  // constant once the slot is in a list
  };
  static_assert(std::atomic<const Node*>::is_always_lock_free &&
                std::atomic<bool>::is_always_lock_free);

  // Threads start at different lists, so that they seldom meet on a slot.
  static constexpr size_t kLists = 16;
  static size_t ListOfThisThread() {
    static std::atomic<size_t> threads{0};
    thread_local const size_t number =
        threads.fetch_add(1, std::memory_order_relaxed);
    return number % kLists;
  }

  Slot* ClaimSlot() const {
    auto& list = slots_[ListOfThisThread()];
    for (Slot* s = list.load(std::memory_order_acquire); s != nullptr;
         s = s->next) {
      if (!s->claimed.exchange(true, std::memory_order_acquire)) {
        return s;
      }
    }
    auto* const slot = new Slot;
    slot->next = list.load(std::memory_order_relaxed);
    while (!list.compare_exchange_weak(slot->next, slot,
                                       std::memory_order_seq_cst)) {
    }
    return slot;
  }

  bool IsAnnounced(const Node* node) const {
    for (const auto& list : slots_) {
      for (const Slot* s = list.load(std::memory_order_seq_cst); s != nullptr;
           s = s->next) {
        if (s->announced.load(std::memory_order_seq_cst) == node) {
          return true;
        }
      }
    }
    return false;
  }

  std::atomic<const Node*> current_{nullptr};
  mutable std::atomic<Slot*> slots_[kLists] = {};
  std::vector<const Node*> retired_;  // replaced, announced when last seen
};

}  // namespace lsm
