// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// FileCache: the limit on open table files, what it closes, and what a reader
// sees of it.
#include "cache/file_cache.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fault_env.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

// Holds a thread that calls Pass() until Open().
class Gate {
 public:
  void Pass() {
    std::unique_lock<std::mutex> lock(mu_);
    held_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this] { return open_; });
  }
  void WaitUntilHeld() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return held_; });
  }
  void Open() {
    std::lock_guard<std::mutex> lock(mu_);
    open_ = true;
    cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool held_ = false;
  bool open_ = false;
};

class FileCacheTest : public ::testing::Test {
 protected:
  FileCacheTest() : env_(NewMemEnv()), fault_(env_.get()) {}

  // The file holds its own name.
  std::unique_ptr<RandomAccessFile> Open(FileCache* cache,
                                         const std::string& name) {
    EXPECT_OK(WriteStringToFile(env_.get(), name, name));
    std::unique_ptr<RandomAccessFile> file;
    EXPECT_OK(cache->Open(name, &file));
    return file;
  }
  static std::string Read(const RandomAccessFile& file) {
    char scratch[64];
    std::string_view result;
    const Status s = file.Read(0, sizeof(scratch), &result, scratch);
    return s.ok() ? std::string(result) : "ERROR: " + s.to_string();
  }

  // Reads the file in another thread. The result must come within 30 seconds:
  // a reader that nobody wakes fails the test and does not hang it.
  static std::future<std::string> ReadInThread(const RandomAccessFile& file) {
    return std::async(std::launch::async, [&file] { return Read(file); });
  }
  static bool Finishes(const std::future<std::string>& read) {
    return read.wait_for(std::chrono::seconds(30)) == std::future_status::ready;
  }

  std::unique_ptr<Env> env_;
  test::FaultInjectionEnv fault_;
};

TEST_F(FileCacheTest, FileStaysOpenWhileThereIsRoom) {
  auto cache = FileCache::Create(&fault_, 2);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(Read(*a), "a");
    EXPECT_EQ(Read(*b), "b");
  }
  EXPECT_EQ(cache->total_opens(), 2u);
  EXPECT_EQ(cache->open_files(), 2u);
  EXPECT_EQ(fault_.open_random_files(), 2);
}

TEST_F(FileCacheTest, LeastRecentlyReadFileIsClosedFirst) {
  auto cache = FileCache::Create(&fault_, 2);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");
  EXPECT_EQ(Read(*a), "a");               // b is the older one now
  const auto c = Open(cache.get(), "c");  // closes b
  EXPECT_EQ(cache->open_files(), 2u);
  EXPECT_EQ(fault_.open_random_files(), 2);
  const uint64_t opens = cache->total_opens();
  EXPECT_EQ(Read(*a), "a");
  EXPECT_EQ(Read(*c), "c");
  EXPECT_EQ(cache->total_opens(), opens);
  EXPECT_EQ(Read(*b), "b");  // opened again, closes a
  EXPECT_EQ(cache->total_opens(), opens + 1);
  EXPECT_EQ(Read(*c), "c");
  EXPECT_EQ(cache->total_opens(), opens + 1);
}

TEST_F(FileCacheTest, LimitOfOneFileServesManyFiles) {
  auto cache = FileCache::Create(&fault_, 1);
  std::vector<std::unique_ptr<RandomAccessFile>> files;
  for (int i = 0; i < 5; ++i) {
    files.push_back(Open(cache.get(), "f" + std::to_string(i)));
  }
  for (int round = 0; round < 2; ++round) {
    for (int i = 0; i < 5; ++i) {
      EXPECT_EQ(Read(*files[i]), "f" + std::to_string(i));
    }
  }
  EXPECT_EQ(fault_.max_open_random_files(), 1);
  EXPECT_EQ(cache->total_opens(), 15u);
}

TEST_F(FileCacheTest, DestroyedFileIsClosedAndFreesItsPlace) {
  auto cache = FileCache::Create(&fault_, 2);
  auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");
  a.reset();
  EXPECT_EQ(cache->open_files(), 1u);
  EXPECT_EQ(fault_.open_random_files(), 1);
  const auto c = Open(cache.get(), "c");
  EXPECT_EQ(Read(*b), "b");  // was not closed for c
  EXPECT_EQ(cache->total_opens(), 3u);
}

TEST_F(FileCacheTest, ClosedFileCanBeDestroyed) {
  auto cache = FileCache::Create(&fault_, 1);
  auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");  // closes a
  a.reset();
  EXPECT_EQ(cache->open_files(), 1u);
  EXPECT_EQ(Read(*b), "b");
}

// A table outlives the engine in an iterator, and the cache with it.
TEST_F(FileCacheTest, FileKeepsItsCacheAlive) {
  auto cache = FileCache::Create(&fault_, 1);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");
  cache.reset();
  EXPECT_EQ(Read(*a), "a");
  EXPECT_EQ(Read(*b), "b");
}

TEST_F(FileCacheTest, FileThatCannotBeOpenedFailsAndTakesNoPlace) {
  auto cache = FileCache::Create(&fault_, 1);
  std::unique_ptr<RandomAccessFile> file = Open(cache.get(), "before");
  EXPECT_NOT_FOUND(cache->Open("missing", &file));
  EXPECT_EQ(file, nullptr);
  EXPECT_EQ(cache->open_files(), 0u);
  const auto a = Open(cache.get(), "a");
  EXPECT_EQ(Read(*a), "a");
}

// A lookup turns NotFound into "no such key", so a vanished file must be
// another error.
TEST_F(FileCacheTest, FileThatVanishedWhileClosedIsCorruption) {
  auto cache = FileCache::Create(&fault_, 1);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");  // closes a
  ASSERT_OK(env_->RemoveFile("a"));
  char scratch[8];
  std::string_view result = "stale";
  EXPECT_CORRUPTION(a->Read(0, 1, &result, scratch));
  EXPECT_TRUE(result.empty());
  EXPECT_EQ(Read(*b), "b");
}

// An open that fails once (e.g. the system is out of descriptors) fails that
// read; the next one tries again.
TEST_F(FileCacheTest, FailedReopenIsNotSticky) {
  auto cache = FileCache::Create(&fault_, 1);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");
  fault_.SetFailing(test::FaultOp::kOpenRead, true);
  char scratch[8];
  std::string_view result;
  EXPECT_IO_ERROR(a->Read(0, 1, &result, scratch));
  fault_.ClearFaults();
  EXPECT_EQ(Read(*a), "a");
  EXPECT_EQ(Read(*b), "b");
}

// With one place and a reader in it, the next reader waits for it.
TEST_F(FileCacheTest, ReaderWaitsWhileEveryOpenFileIsBeingRead) {
  auto cache = FileCache::Create(&fault_, 1);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");
  Gate gate;
  fault_.SetReadHook([&](const std::string& fname, uint64_t) {
    if (fname == "a") {
      gate.Pass();
    }
  });
  std::thread reader_a([&] { EXPECT_EQ(Read(*a), "a"); });
  gate.WaitUntilHeld();
  std::atomic<bool> b_done{false};
  std::thread reader_b([&] {
    EXPECT_EQ(Read(*b), "b");
    b_done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(b_done);
  gate.Open();
  reader_a.join();
  reader_b.join();
  EXPECT_TRUE(b_done);
  EXPECT_EQ(fault_.max_open_random_files(), 1);
}

// Two readers of one closed file: the second waits while the first opens it.
// When that fails, the second tries for itself; it does not wait for ever.
TEST_F(FileCacheTest, ReaderWaitsWhileItsFileIsBeingOpened) {
  auto cache = FileCache::Create(&fault_, 1);
  const auto a = Open(cache.get(), "a");
  const auto b = Open(cache.get(), "b");  // closes a
  Gate gate;
  std::atomic<int> opens{0};
  fault_.SetOpenHook([&](const std::string& fname) {
    if (fname == "a" && opens.fetch_add(1) == 0) {
      gate.Pass();
      fault_.SetFailing(test::FaultOp::kOpenRead, true);
    }
  });
  auto first = ReadInThread(*a);
  gate.WaitUntilHeld();
  auto second = ReadInThread(*a);
  EXPECT_EQ(second.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  EXPECT_EQ(opens, 1) << "both readers open the file";
  gate.Open();
  EXPECT_TRUE(Finishes(first));
  EXPECT_TRUE(Finishes(second)) << "nobody woke the second reader";
  fault_.ClearFaults();
  EXPECT_EQ(Read(*b), "b");  // wakes a reader that still waits
  EXPECT_EQ(first.get().substr(0, 6), "ERROR:");
  EXPECT_EQ(second.get().substr(0, 6), "ERROR:");
  EXPECT_EQ(opens, 2);
  EXPECT_EQ(cache->open_files(), 1u);
}

// A reader that waits for a place gets the one of a file that is destroyed.
TEST_F(FileCacheTest, ReaderGetsThePlaceOfAClosedFile) {
  auto cache = FileCache::Create(&fault_, 1);
  const auto b = Open(cache.get(), "b");
  auto a = Open(cache.get(), "a");  // closes b
  Gate gate;
  fault_.SetCloseHook([&](const std::string& fname) {
    if (fname == "a") {
      gate.Pass();
    }
  });
  std::thread closer([&] { a.reset(); });
  gate.WaitUntilHeld();
  auto reader = ReadInThread(*b);
  EXPECT_EQ(reader.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout)
      << "a is still open, so there is no place for b";
  gate.Open();
  closer.join();
  EXPECT_TRUE(Finishes(reader)) << "nobody woke the reader";
  fault_.SetCloseHook(nullptr);
  std::unique_ptr<RandomAccessFile> other;
  EXPECT_OK(cache->Open("b", &other));  // wakes a reader that still waits
  EXPECT_EQ(reader.get(), "b");
  EXPECT_LE(fault_.max_open_random_files(), 1);
}

// Files that come and go while more threads than places read them.
TEST_F(FileCacheTest, ConcurrentReadersStayUnderTheLimit) {
  constexpr int kFiles = 12, kThreads = 8, kLimit = 3;
  auto cache = FileCache::Create(&fault_, kLimit);
  std::vector<std::unique_ptr<RandomAccessFile>> files;
  for (int i = 0; i < kFiles; ++i) {
    files.push_back(Open(cache.get(), "f" + std::to_string(i)));
  }
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      Random rnd(static_cast<uint64_t>(t) + 1);
      for (int i = 0; i < 3000; ++i) {
        const int f = static_cast<int>(rnd.Uniform(kFiles));
        const std::string name = "f" + std::to_string(f);
        if (i % 50 == 0) {
          std::unique_ptr<RandomAccessFile> own;
          if (!cache->Open(name, &own).ok() || Read(*own) != name) {
            ++wrong;
          }
        } else if (Read(*files[f]) != name) {
          ++wrong;
        }
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(wrong, 0);
  EXPECT_LE(fault_.max_open_random_files(), kLimit);
  EXPECT_LE(cache->open_files(), static_cast<size_t>(kLimit));
  files.clear();
  EXPECT_EQ(cache->open_files(), 0u);
  EXPECT_EQ(fault_.open_random_files(), 0);
}

}  // namespace
}  // namespace lsm
