// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// LockFreeSharedPtr (util/lock_free_ptr.h): the pin of the engine's state.
#include "util/lock_free_ptr.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

namespace lsm {
namespace {

TEST(LockFreeSharedPtrTest, LoadReturnsTheLastStoredValue) {
  LockFreeSharedPtr<int> ptr;
  EXPECT_EQ(ptr.Load(), nullptr);
  for (int i = 0; i < 3; ++i) {
    ptr.Store(std::make_shared<int>(i));
    ASSERT_NE(ptr.Load(), nullptr);
    EXPECT_EQ(*ptr.Load(), i);
    EXPECT_EQ(ptr.Load(), ptr.Load());  // the same object
  }
  ptr.Store(nullptr);
  EXPECT_EQ(ptr.Load(), nullptr);
}

// Without readers a replaced value is released by the Store that replaces it:
// the engine deletes the files of obsolete tables this way.
TEST(LockFreeSharedPtrTest, StoreReleasesTheOldValueAtOnce) {
  LockFreeSharedPtr<int> ptr;
  auto first = std::make_shared<int>(1);
  const std::weak_ptr<int> watch = first;
  ptr.Store(std::move(first));
  ptr.Load().reset();  // a reader that is done leaves nothing behind
  EXPECT_FALSE(watch.expired());
  ptr.Store(std::make_shared<int>(2));
  EXPECT_TRUE(watch.expired());
}

TEST(LockFreeSharedPtrTest, LoadedValueOutlivesStoreAndThePointer) {
  std::shared_ptr<int> loaded;
  {
    LockFreeSharedPtr<int> ptr;
    ptr.Store(std::make_shared<int>(1));
    loaded = ptr.Load();
    ptr.Store(std::make_shared<int>(2));
    EXPECT_EQ(*loaded, 1);
    loaded = ptr.Load();
  }
  EXPECT_EQ(*loaded, 2);
  EXPECT_EQ(loaded.use_count(), 1);  // the destructor let go of its own
}

// Counts its instances, and notices when it is read after its destruction.
class Tracked {
 public:
  Tracked(int version, std::atomic<int>* alive)
      : version_(version), alive_(alive) {
    ++*alive_;
  }
  ~Tracked() {
    version_ = -1;
    --*alive_;
  }
  Tracked(const Tracked&) = delete;
  Tracked& operator=(const Tracked&) = delete;
  int version() const { return version_; }

 private:
  int version_;
  std::atomic<int>* alive_;
};

// Readers copy the pointer while one thread replaces it: each value that they
// get is alive and not older than one they had before. No value is left over,
// and while the readers run the replaced ones do not pile up.
TEST(LockFreeSharedPtrTest, ManyReadersOneWriter) {
  std::atomic<int> alive{0};
  {
    LockFreeSharedPtr<const Tracked> ptr;
    ptr.Store(std::make_shared<const Tracked>(0, &alive));
    const int readers =
        static_cast<int>(std::max(4u, std::thread::hardware_concurrency()));
    constexpr int kStores = 20000;
    std::latch start(readers + 1);
    std::atomic<bool> done{false};
    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    for (int r = 0; r < readers; ++r) {
      threads.emplace_back([&] {
        start.arrive_and_wait();
        for (int last = 0; !done;) {
          const std::shared_ptr<const Tracked> value = ptr.Load();
          const int version = value ? value->version() : -1;
          if (version < last) {
            ++errors;
            break;
          }
          last = version;
        }
      });
    }
    start.arrive_and_wait();
    int most_alive = 0;
    for (int i = 1; i <= kStores; ++i) {
      ptr.Store(std::make_shared<const Tracked>(i, &alive));
      most_alive = std::max(most_alive, alive.load());
    }
    done = true;
    for (auto& t : threads) {
      t.join();
    }
    EXPECT_EQ(errors, 0);
    // One per reader that holds or announces an old value, the current one,
    // and one that a reader has loaded but not yet let go.
    EXPECT_LE(most_alive, 2 * readers + 2);
    EXPECT_EQ(ptr.Load()->version(), kStores);
  }
  EXPECT_EQ(alive, 0);
}

// Threads look for a free slot in one of 16 lists, each in its own as long as
// there are enough. Here all readers have the same list, so they meet on its
// slots all the time: a slot has one owner, or a reader would wipe out the
// announcement of another one, and the writer would free what that one reads.
TEST(LockFreeSharedPtrTest, ReadersWithTheSameListOfSlots) {
  struct Value {  // a type of its own: its threads are counted from 0
    explicit Value(std::atomic<int>* a) : tracked(0, a) {}
    Tracked tracked;
  };
  constexpr int kLists = 16;
  constexpr int kReaders = 4;
  constexpr int kStores = 200000;
  std::atomic<int> alive{0};
  {
    LockFreeSharedPtr<const Value> ptr;
    ptr.Store(std::make_shared<const Value>(&alive));
    std::atomic<bool> done{false};
    std::atomic<int> errors{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < kReaders * kLists; ++i) {
      std::latch counted(1);
      std::thread thread([&, reader = i % kLists == 0] {
        (void)ptr.Load();
        counted.count_down();
        while (reader && !done) {
          const std::shared_ptr<const Value> value = ptr.Load();
          if (value == nullptr || value->tracked.version() != 0) {
            ++errors;
            break;
          }
        }
      });
      counted.wait();
      if (i % kLists == 0) {
        readers.push_back(std::move(thread));
      } else {
        thread.join();
      }
    }
    for (int i = 0; i < kStores && errors == 0; ++i) {
      ptr.Store(std::make_shared<const Value>(&alive));
    }
    done = true;
    for (auto& t : readers) {
      t.join();
    }
    EXPECT_EQ(errors, 0);
  }
  EXPECT_EQ(alive, 0);
}

}  // namespace
}  // namespace lsm
