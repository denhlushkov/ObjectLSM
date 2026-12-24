// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The disk cache in front of an object store (lsm/cached_object_store.h):
// which requests it saves, what it keeps and drops, a damaged or full disk,
// its directory, reads while an object is replaced, and the engine on it.
// The object store contract is checked for it in tests/object_store_test.cc.
#include "lsm/cached_object_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "engine_fixtures.h"
#include "fault_env.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "lsm/options.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::FaultInjectionObjectStore;
using test::ObjectOp;

constexpr char kDir[] = "/cache";

// size bytes that differ from chunk to chunk.
std::string Pattern(size_t size, char base = 'a') {
  std::string data;
  for (size_t i = 0; i < size; ++i) {
    data.push_back(static_cast<char>(base + (i / 7) % 20));
  }
  return data;
}

class DiskCacheTest : public ::testing::Test {
 protected:
  void SetUp() override {
    base_ = NewMemObjectStore();
    store_ = std::make_unique<FaultInjectionObjectStore>(base_.get());
    env_ = NewMemEnv();
    options_.env = env_.get();
    options_.dir = kDir;
    options_.chunk_size = 100;
    options_.capacity = 1000;
  }

  void Open() {
    cache_.reset();
    ASSERT_OK(NewCachedObjectStore(store_.get(), options_, &cache_));
    store_->ResetCounters();
  }

  uint64_t Reads() const { return store_->requests(ObjectOp::kRead); }

  std::vector<std::string> ChunkFiles() {
    std::vector<std::string> names;
    EXPECT_OK(env_->GetChildren(kDir, &names));
    std::erase_if(names, [](const std::string& name) {
      return name.find(".chunk") == std::string::npos;
    });
    return names;
  }

  std::string Range(const std::string& key, uint64_t offset, size_t n) {
    std::string data;
    EXPECT_OK(cache_->GetRange(key, offset, n, &data)) << key;
    return data;
  }

  std::string GetOrDie(const std::string& key) {
    std::string data;
    EXPECT_OK(cache_->Get(key, &data)) << key;
    return data;
  }

  std::unique_ptr<ObjectStore> base_;
  std::unique_ptr<FaultInjectionObjectStore> store_;  // counts the requests
  std::unique_ptr<Env> env_;
  DiskCacheOptions options_;
  std::unique_ptr<CachedObjectStore> cache_;
};

// ------------------------------------------------------------------ reads

TEST_F(DiskCacheTest, SecondReadComesFromTheDisk) {
  const std::string data = Pattern(350);
  ASSERT_OK(base_->Put("t.sst", data));
  Open();
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Reads(), 1u);
  EXPECT_EQ(ChunkFiles().size(), 4u);
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Range("t.sst", 150, 100), data.substr(150, 100));
  EXPECT_EQ(Range("t.sst", 340, 100), data.substr(340));
  EXPECT_EQ(Reads(), 1u);
  const DiskCacheStats stats = cache_->GetStats();
  EXPECT_EQ(stats.chunk_misses, 4u);
  EXPECT_EQ(stats.chunk_hits, 4u + 2u + 1u);
  EXPECT_EQ(stats.chunks, 4u);
  EXPECT_EQ(stats.bytes, 350u);
}

TEST_F(DiskCacheTest, ReadIsWidenedToWholeChunks) {
  const std::string data = Pattern(1000);
  ASSERT_OK(base_->Put("t.sst", data));
  Open();
  EXPECT_EQ(Range("t.sst", 105, 10), data.substr(105, 10));
  EXPECT_EQ(store_->bytes_read(), 100u);
  EXPECT_EQ(Range("t.sst", 150, 150), data.substr(150, 150));
  EXPECT_EQ(store_->bytes_read(), 200u);  // chunk 1 was there
  EXPECT_EQ(Reads(), 2u);
}

TEST_F(DiskCacheTest, RunOfMissingChunksIsOneRequest) {
  const std::string data = Pattern(1000);
  ASSERT_OK(base_->Put("t.sst", data));
  Open();
  EXPECT_EQ(Range("t.sst", 250, 50), data.substr(250, 50));
  EXPECT_EQ(Range("t.sst", 650, 100), data.substr(650, 100));
  EXPECT_EQ(Reads(), 2u);
  // Chunks 0-1, 3-5 and 8-9 are missing: three requests.
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Reads(), 5u);
  EXPECT_EQ(cache_->GetStats().chunks, 10u);
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Reads(), 5u);
}

TEST_F(DiskCacheTest, EndOfAnObjectIsKnownOnceReadUpToIt) {
  ASSERT_OK(base_->Put("a.sst", Pattern(250)));
  ASSERT_OK(base_->Put("b.sst", Pattern(200)));  // ends with a full chunk
  Open();
  uint64_t size = 0;
  ASSERT_OK(cache_->GetSize("a.sst", &size));  // not known yet
  EXPECT_EQ(size, 250u);
  EXPECT_EQ(store_->requests(ObjectOp::kGetSize), 1u);
  EXPECT_EQ(Range("a.sst", 0, 100), Pattern(100));
  ASSERT_OK(cache_->GetSize("a.sst", &size));  // nor now
  EXPECT_EQ(store_->requests(ObjectOp::kGetSize), 2u);

  GetOrDie("a.sst");
  GetOrDie("b.sst");
  store_->ResetCounters();
  ASSERT_OK(cache_->GetSize("a.sst", &size));
  EXPECT_EQ(size, 250u);
  ASSERT_OK(cache_->GetSize("b.sst", &size));
  EXPECT_EQ(size, 200u);
  EXPECT_EQ(Range("a.sst", 250, 10), "");
  EXPECT_EQ(Range("a.sst", 900, 10), "");
  EXPECT_EQ(Range("b.sst", 200, 10), "");
  EXPECT_EQ(Range("b.sst", 150, 1000), Pattern(200).substr(150));
  EXPECT_EQ(store_->requests(ObjectOp::kGetSize), 0u);
  EXPECT_EQ(Reads(), 0u);
}

TEST_F(DiskCacheTest, MissingObjectIsNotFoundAndNothingIsKept) {
  Open();
  std::string data = "x";
  EXPECT_TRUE(cache_->GetRange("none.sst", 0, 10, &data).is_not_found());
  EXPECT_EQ(data, "");
  EXPECT_TRUE(cache_->Get("none.sst", &data).is_not_found());
  uint64_t size = 1;
  EXPECT_TRUE(cache_->GetSize("none.sst", &size).is_not_found());
  EXPECT_EQ(size, 0u);
  EXPECT_TRUE(ChunkFiles().empty());
}

TEST_F(DiskCacheTest, KeysThatAreNotCachedGoToTheStore) {
  ASSERT_OK(base_->Put("p/manifest/1", Pattern(150)));
  ASSERT_OK(base_->Put("p/sst/000002.sst", Pattern(150)));
  Open();
  for (int i = 0; i < 2; ++i) {
    GetOrDie("p/manifest/1");
    GetOrDie("p/sst/000002.sst");
  }
  EXPECT_EQ(Reads(), 3u);  // by default, only tables
  EXPECT_EQ(ChunkFiles().size(), 2u);

  options_.cacheable = [](const std::string& key) {
    return key.find("/manifest/") != std::string::npos;
  };
  Open();
  for (int i = 0; i < 2; ++i) {
    GetOrDie("p/manifest/1");
    GetOrDie("p/sst/000002.sst");
  }
  EXPECT_EQ(Reads(), 3u);
}

// ---------------------------------------------------- writes and deletes

TEST_F(DiskCacheTest, WriteThroughTheCacheKeepsTheObject) {
  Open();
  const std::string data = Pattern(250);
  ASSERT_OK(cache_->Put("w.sst", data));
  EXPECT_EQ(ChunkFiles().size(), 3u);
  EXPECT_EQ(GetOrDie("w.sst"), data);
  uint64_t size = 0;
  ASSERT_OK(cache_->GetSize("w.sst", &size));
  EXPECT_EQ(size, 250u);
  EXPECT_EQ(Reads(), 0u);
  EXPECT_EQ(store_->requests(ObjectOp::kGetSize), 0u);
  EXPECT_EQ(GetOrDie("w.sst"), data);

  // A writer that streams its object in pieces of other sizes.
  std::unique_ptr<ObjectWriter> writer;
  ASSERT_OK(cache_->NewWriter("s.sst", WriteMode::kIfAbsent, &writer));
  const std::string big = Pattern(430, 'A');
  for (size_t at = 0; at < big.size(); at += 37) {
    ASSERT_OK(writer->Append(big.substr(at, 37)));
  }
  ASSERT_OK(writer->Close());
  EXPECT_EQ(GetOrDie("s.sst"), big);
  EXPECT_EQ(Range("s.sst", 399, 31), big.substr(399));
  EXPECT_EQ(Reads(), 0u);
}

TEST_F(DiskCacheTest, WritesAreNotKeptIfToldSo) {
  options_.cache_writes = false;
  Open();
  ASSERT_OK(cache_->Put("w.sst", Pattern(250)));
  EXPECT_TRUE(ChunkFiles().empty());
  EXPECT_EQ(GetOrDie("w.sst"), Pattern(250));
  EXPECT_EQ(Reads(), 1u);
}

TEST_F(DiskCacheTest, ObjectLargerThanTheCacheIsNotKept) {
  Open();
  ASSERT_OK(cache_->Put("w.sst", Pattern(1001)));
  EXPECT_TRUE(ChunkFiles().empty());
  EXPECT_EQ(GetOrDie("w.sst"), Pattern(1001));
  EXPECT_EQ(cache_->GetStats().bytes, 901u);  // all its chunks but the first
  EXPECT_LE(ChunkFiles().size(), 10u);
}

TEST_F(DiskCacheTest, WriteAndDeleteDropTheChunksOfTheKey) {
  ASSERT_OK(base_->Put("k.sst", Pattern(250)));
  ASSERT_OK(base_->Put("other.sst", Pattern(150)));
  Open();
  GetOrDie("k.sst");
  GetOrDie("other.sst");
  ASSERT_OK(cache_->Put("k.sst", Pattern(120, 'K')));
  EXPECT_EQ(GetOrDie("k.sst"), Pattern(120, 'K'));
  EXPECT_EQ(ChunkFiles().size(), 4u);  // 2 of k.sst, 2 of other.sst

  ASSERT_OK(cache_->Delete("k.sst"));
  std::string data;
  EXPECT_TRUE(cache_->Get("k.sst", &data).is_not_found());
  EXPECT_EQ(ChunkFiles().size(), 2u);
  EXPECT_EQ(GetOrDie("other.sst"), Pattern(150));
  EXPECT_EQ(Reads(), 3u);  // k.sst, other.sst, and k.sst once deleted
}

TEST_F(DiskCacheTest, DeleteManyIsOneRequestAndDropsTheChunks) {
  for (const char* key : {"a.sst", "b.sst", "other.sst", "plain"}) {
    ASSERT_OK(base_->Put(key, Pattern(150)));
  }
  Open();
  GetOrDie("a.sst");
  GetOrDie("b.sst");
  GetOrDie("other.sst");
  EXPECT_EQ(ChunkFiles().size(), 6u);
  std::vector<std::string> failed;
  ASSERT_OK(cache_->DeleteMany({"a.sst", "plain", "b.sst"}, &failed));
  EXPECT_TRUE(failed.empty());
  EXPECT_EQ(store_->requests(ObjectOp::kDelete), 1u);
  EXPECT_EQ(ChunkFiles().size(), 2u);
  std::string data;
  for (const char* key : {"a.sst", "b.sst", "plain"}) {
    EXPECT_NOT_FOUND(cache_->Get(key, &data)) << key;
  }

  // A deletion that failed may have taken effect: the chunks go as well.
  store_->SetFailing(ObjectOp::kDelete, true);
  EXPECT_IO_ERROR(cache_->DeleteMany({"other.sst"}, &failed));
  EXPECT_EQ(failed, std::vector<std::string>{"other.sst"});
  EXPECT_TRUE(ChunkFiles().empty());
  EXPECT_EQ(GetOrDie("other.sst"), Pattern(150));
  EXPECT_EQ(ChunkFiles().size(), 2u);  // and it is cached again
}

TEST_F(DiskCacheTest, FailedWriteDropsTheChunksAndKeepsNone) {
  ASSERT_OK(base_->Put("k.sst", Pattern(250)));
  Open();
  GetOrDie("k.sst");
  // The write takes effect, but its answer is lost: the cache cannot know
  // which object the key has.
  store_->SetLoseAnswers(true);
  store_->SetFailing(ObjectOp::kWrite, true);
  EXPECT_TRUE(cache_->Put("k.sst", Pattern(180, 'N')).is_io_error());
  store_->ClearFaults();
  EXPECT_TRUE(ChunkFiles().empty());
  EXPECT_EQ(GetOrDie("k.sst"), Pattern(180, 'N'));

  // A write that does not take effect.
  store_->SetFailing(ObjectOp::kWrite, true);
  EXPECT_TRUE(cache_->Put("k.sst", Pattern(90, 'X')).is_io_error());
  store_->ClearFaults();
  EXPECT_EQ(GetOrDie("k.sst"), Pattern(180, 'N'));

  // A writer abandoned before Close leaves no file.
  std::unique_ptr<ObjectWriter> writer;
  ASSERT_OK(cache_->NewWriter("a.sst", WriteMode::kOverwrite, &writer));
  ASSERT_OK(writer->Append(Pattern(350)));
  writer.reset();
  EXPECT_EQ(ChunkFiles().size(), 2u);  // of k.sst
}

TEST_F(DiskCacheTest, RefusedConditionalWriteKeepsTheObjectThatIsThere) {
  ASSERT_OK(base_->Put("k.sst", Pattern(250)));
  Open();
  EXPECT_TRUE(cache_->Put("k.sst", Pattern(90, 'X'), WriteMode::kIfAbsent)
                  .is_already_exists());
  EXPECT_EQ(GetOrDie("k.sst"), Pattern(250));
  EXPECT_EQ(GetOrDie("k.sst"), Pattern(250));
  EXPECT_EQ(Reads(), 1u);
}

// ------------------------------------------------------------- eviction

TEST_F(DiskCacheTest, LeastRecentlyUsedChunksGoFirst) {
  options_.capacity = 300;
  ASSERT_OK(base_->Put("a.sst", Pattern(200, 'a')));
  ASSERT_OK(base_->Put("b.sst", Pattern(200, 'b')));
  Open();
  GetOrDie("a.sst");
  EXPECT_EQ(Range("a.sst", 0, 10), Pattern(10, 'a'));  // chunk 0 is used
  GetOrDie("b.sst");                                   // chunk 1 of a.sst goes
  DiskCacheStats stats = cache_->GetStats();
  EXPECT_EQ(stats.evictions, 1u);
  EXPECT_EQ(stats.chunks, 3u);
  EXPECT_EQ(stats.bytes, 300u);
  EXPECT_EQ(ChunkFiles().size(), 3u);
  EXPECT_EQ(Reads(), 2u);

  EXPECT_EQ(Range("a.sst", 0, 100), Pattern(100, 'a'));
  EXPECT_EQ(Reads(), 2u);
  EXPECT_EQ(GetOrDie("a.sst"), Pattern(200, 'a'));
  EXPECT_EQ(Reads(), 3u);
  stats = cache_->GetStats();
  EXPECT_EQ(stats.bytes, 300u);
  EXPECT_EQ(ChunkFiles().size(), 3u);
}

TEST_F(DiskCacheTest, ZeroCapacityKeepsNothing) {
  options_.capacity = 0;
  ASSERT_OK(base_->Put("a.sst", Pattern(200)));
  Open();
  EXPECT_EQ(GetOrDie("a.sst"), Pattern(200));
  ASSERT_OK(cache_->Put("b.sst", Pattern(200)));
  EXPECT_EQ(GetOrDie("a.sst"), Pattern(200));
  EXPECT_TRUE(ChunkFiles().empty());
  EXPECT_EQ(Reads(), 2u);
}

// ------------------------------------------------------------- the disk

TEST_F(DiskCacheTest, DamagedChunkIsReadAgainFromTheStore) {
  const std::string data = Pattern(350);
  ASSERT_OK(base_->Put("t.sst", data));
  Open();
  GetOrDie("t.sst");
  std::vector<std::string> files = ChunkFiles();
  std::sort(files.begin(), files.end());
  ASSERT_EQ(files.size(), 4u);
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), std::string(kDir) + "/" + files[1],
                             &contents));
  contents[5] ^= 1;
  ASSERT_OK(WriteStringToFile(env_.get(), contents,
                              std::string(kDir) + "/" + files[1]));
  ASSERT_OK(WriteStringToFile(env_.get(), "short",
                              std::string(kDir) + "/" + files[2]));
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Reads(), 2u);  // the two chunks, in one request
  EXPECT_EQ(store_->bytes_read(), 350u + 200u);
  EXPECT_EQ(cache_->GetStats().disk_errors, 2u);
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Reads(), 2u);
  EXPECT_EQ(ChunkFiles().size(), 4u);

  ASSERT_OK(env_->RemoveFile(std::string(kDir) + "/" + ChunkFiles()[0]));
  EXPECT_EQ(GetOrDie("t.sst"), data);
  EXPECT_EQ(Reads(), 3u);
}

TEST_F(DiskCacheTest, DiskThatFailsKeepsNothingAndReadsGoOn) {
  test::FaultInjectionEnv faulty(env_.get());
  options_.env = &faulty;
  ASSERT_OK(base_->Put("t.sst", Pattern(350)));
  Open();
  faulty.SetFailing(test::FaultOp::kAppend, true);  // a full disk
  EXPECT_EQ(GetOrDie("t.sst"), Pattern(350));
  ASSERT_OK(cache_->Put("w.sst", Pattern(250)));
  EXPECT_EQ(GetOrDie("w.sst"), Pattern(250));
  EXPECT_EQ(GetOrDie("t.sst"), Pattern(350));
  EXPECT_EQ(Reads(), 3u);
  EXPECT_TRUE(ChunkFiles().empty());
  EXPECT_GE(cache_->GetStats().disk_errors, 5u);

  faulty.ClearFaults();
  EXPECT_EQ(GetOrDie("t.sst"), Pattern(350));
  EXPECT_EQ(GetOrDie("t.sst"), Pattern(350));
  EXPECT_EQ(Reads(), 4u);

  faulty.SetFailing(test::FaultOp::kOpenRead, true);  // nor can it read
  EXPECT_EQ(GetOrDie("t.sst"), Pattern(350));
  EXPECT_EQ(Reads(), 5u);
  faulty.ClearFaults();
  cache_.reset();  // before the Env it uses
  EXPECT_TRUE(ChunkFiles().empty());
}

// -------------------------------------------------------- its directory

TEST_F(DiskCacheTest, OpeningDeletesTheChunksOfAnEarlierCacheOnly) {
  ASSERT_OK(env_->CreateDir(kDir));
  ASSERT_OK(WriteStringToFile(env_.get(), "old", "/cache/7.chunk"));
  ASSERT_OK(WriteStringToFile(env_.get(), "keep", "/cache/notes.txt"));
  ASSERT_OK(WriteStringToFile(env_.get(), "keep", "/cache/x7.chunk"));
  Open();
  EXPECT_FALSE(env_->FileExists("/cache/7.chunk"));
  EXPECT_TRUE(env_->FileExists("/cache/notes.txt"));
  EXPECT_TRUE(env_->FileExists("/cache/x7.chunk"));
}

TEST_F(DiskCacheTest, OneCacheAtATimeUsesADirectory) {
  Open();
  std::unique_ptr<CachedObjectStore> second;
  EXPECT_TRUE(
      NewCachedObjectStore(store_.get(), options_, &second).is_io_error());
  EXPECT_EQ(second, nullptr);
  options_.dir = std::string(kDir) + "/";  // the same directory
  EXPECT_TRUE(
      NewCachedObjectStore(store_.get(), options_, &second).is_io_error());
  cache_.reset();
  ASSERT_OK(NewCachedObjectStore(store_.get(), options_, &second));
}

TEST_F(DiskCacheTest, ClosedCacheLeavesNoChunks) {
  ASSERT_OK(base_->Put("t.sst", Pattern(350)));
  Open();
  GetOrDie("t.sst");
  EXPECT_EQ(ChunkFiles().size(), 4u);
  cache_.reset();
  EXPECT_TRUE(ChunkFiles().empty());
}

TEST_F(DiskCacheTest, OptionsAreChecked) {
  std::unique_ptr<CachedObjectStore> cache;
  EXPECT_TRUE(
      NewCachedObjectStore(nullptr, options_, &cache).is_invalid_argument());
  DiskCacheOptions options = options_;
  options.dir = "";
  EXPECT_TRUE(NewCachedObjectStore(store_.get(), options, &cache)
                  .is_invalid_argument());
  options = options_;
  options.chunk_size = 0;
  EXPECT_TRUE(NewCachedObjectStore(store_.get(), options, &cache)
                  .is_invalid_argument());
  options.chunk_size = kMaxChunkSize + 1;
  EXPECT_TRUE(NewCachedObjectStore(store_.get(), options, &cache)
                  .is_invalid_argument());
  EXPECT_EQ(cache, nullptr);
  options.chunk_size = kMaxChunkSize;
  EXPECT_OK(NewCachedObjectStore(store_.get(), options, &cache));
}

TEST(DiskCacheFileTest, WorksOnTheRealFileSystem) {
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("lsm_disk_cache_" + std::to_string(stamp));
  const std::string dir = path.generic_string();
  auto base = NewMemObjectStore();
  ASSERT_OK(base->Put("t.sst", Pattern(5000)));
  DiskCacheOptions options;
  options.dir = dir;
  options.chunk_size = 1024;
  std::unique_ptr<CachedObjectStore> cache;
  ASSERT_OK(NewCachedObjectStore(base.get(), options, &cache));
  for (int i = 0; i < 2; ++i) {
    std::string data;
    ASSERT_OK(cache->Get("t.sst", &data));
    EXPECT_EQ(data, Pattern(5000));
  }
  const DiskCacheStats stats = cache->GetStats();
  EXPECT_EQ(stats.chunk_misses, 5u);
  EXPECT_EQ(stats.chunk_hits, 5u);
  EXPECT_EQ(stats.disk_errors, 0u);
  cache.reset();
  std::vector<std::string> names;
  ASSERT_OK(Env::Default()->GetChildren(dir, &names));
  EXPECT_EQ(names, std::vector<std::string>{"LOCK"});
  std::error_code ec;
  std::filesystem::remove_all(path, ec);
}

// ----------------------------------------------------------- concurrency

// Readers of ranges, a writer that replaces and deletes the object through
// the cache, and too little room for all of it: every read sees one version
// whole.
TEST_F(DiskCacheTest, ReadsSeeOneVersionWhileTheObjectChanges) {
  options_.capacity = 600;
  constexpr size_t kBig = 1000;
  constexpr size_t kSmall = 450;
  ASSERT_OK(base_->Put("k.sst", std::string(kBig, 'a')));
  Open();
  std::atomic<bool> stop{false};
  std::atomic<int> torn{0};
  std::atomic<int> reads{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&, t] {
      Random rnd(100 + t);
      while (!stop.load()) {
        const uint64_t offset = rnd.Uniform(kBig + 50);
        const size_t n = 1 + rnd.Uniform(700);
        std::string data;
        const Status s = cache_->GetRange("k.sst", offset, n, &data);
        if (s.is_not_found() && data.empty()) {
          continue;  // deleted meanwhile
        }
        if (!s.ok()) {
          torn.fetch_add(1);
          continue;
        }
        reads.fetch_add(1);
        if (data.empty()) {
          continue;  // past the end of either version
        }
        const size_t size = data[0] == 'a' ? kBig : kSmall;
        const size_t want =
            offset >= size ? 0 : std::min<size_t>(n, size - offset);
        if (data.size() != want ||
            data.find_first_not_of(data[0]) != std::string::npos) {
          torn.fetch_add(1);
        }
      }
    });
  }
  // Until the readers have read as well: under load, 300 writes may be over
  // before their threads run.
  const auto until =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (int i = 0; i < 300 || (reads.load() < 20 &&
                              std::chrono::steady_clock::now() < until);
       ++i) {
    if (i % 25 == 24) {
      EXPECT_OK(cache_->Delete("k.sst"));
    }
    const bool big = i % 2 == 0;
    EXPECT_OK(cache_->Put("k.sst",
                          std::string(big ? kBig : kSmall, big ? 'a' : 'b')));
  }
  stop.store(true);
  for (std::thread& t : readers) {
    t.join();
  }
  EXPECT_EQ(torn.load(), 0);
  EXPECT_GT(reads.load(), 0);
  const DiskCacheStats stats = cache_->GetStats();
  EXPECT_LE(stats.bytes, 600u);
  EXPECT_EQ(ChunkFiles().size(), stats.chunks);  // none left behind
  cache_.reset();
  EXPECT_TRUE(ChunkFiles().empty());  // no file outlived its chunk
}

// A store in memory that holds one request until Release(): the first write
// of an object that starts with a given byte, after it took effect; or the
// first read at a given offset, before it is made.
class GatedStore final : public ObjectStore {
 public:
  void HoldWriteOf(char first) {
    std::lock_guard<std::mutex> l(mu_);
    hold_write_ = first;
  }
  void HoldReadAt(uint64_t offset) {
    std::lock_guard<std::mutex> l(mu_);
    hold_read_ = offset;
  }
  void WaitUntilHeld() {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [&] { return held_; });
  }
  void Release() {
    std::lock_guard<std::mutex> l(mu_);
    released_ = true;
    cv_.notify_all();
  }

  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    std::unique_ptr<ObjectWriter> inner;
    Status s = inner_->NewWriter(key, mode, &inner);
    result->reset();
    if (s.ok()) {
      *result = std::make_unique<Writer>(this, std::move(inner));
    }
    return s;
  }
  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    HoldIf([&] { return hold_read_ == offset; });
    return inner_->GetRange(key, offset, n, data);
  }
  Status GetSize(const std::string& key, uint64_t* size) override {
    return inner_->GetSize(key, size);
  }
  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    return inner_->List(prefix, start_after, result);
  }
  Status Delete(const std::string& key) override { return inner_->Delete(key); }

 private:
  class Writer final : public ObjectWriter {
   public:
    Writer(GatedStore* store, std::unique_ptr<ObjectWriter> inner)
        : store_(store), inner_(std::move(inner)) {}
    Status Append(std::string_view data) override {
      if (first_ == 0 && !data.empty()) {
        first_ = data[0];
      }
      return inner_->Append(data);
    }
    Status Close() override {
      const Status s = inner_->Close();
      store_->HoldIf([&] { return store_->hold_write_ == first_; });
      return s;
    }

   private:
    GatedStore* const store_;
    std::unique_ptr<ObjectWriter> inner_;
    char first_ = 0;
  };

  template <typename Pred>
  void HoldIf(const Pred& pred) {
    std::unique_lock<std::mutex> l(mu_);
    if (held_ || !pred()) {
      return;
    }
    held_ = true;
    cv_.notify_all();
    cv_.wait(l, [&] { return released_; });
  }

  const std::unique_ptr<ObjectStore> inner_ = NewMemObjectStore();
  std::mutex mu_;
  std::condition_variable cv_;
  std::optional<char> hold_write_;
  std::optional<uint64_t> hold_read_;
  bool held_ = false;
  bool released_ = false;
};

class DiskCacheRaceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    env_ = NewMemEnv();
    DiskCacheOptions options;
    options.env = env_.get();
    options.dir = kDir;
    options.chunk_size = 100;
    ASSERT_OK(NewCachedObjectStore(&store_, options, &cache_));
  }

  std::string GetOrDie(const std::string& key) {
    std::string data;
    EXPECT_OK(cache_->Get(key, &data));
    return data;
  }

  GatedStore store_;
  std::unique_ptr<Env> env_;
  std::unique_ptr<CachedObjectStore> cache_;
};

// A read that starts while a write has taken effect, but not yet ended, must
// not join the old chunks on the disk with new ones from the store.
TEST_F(DiskCacheRaceTest, ReadDuringAWriteGoesToTheStore) {
  ASSERT_OK(cache_->Put("k.sst", std::string(200, 'A')));  // on the disk
  store_.HoldWriteOf('B');
  std::thread writer(
      [&] { EXPECT_OK(cache_->Put("k.sst", std::string(150, 'B'))); });
  store_.WaitUntilHeld();
  EXPECT_EQ(GetOrDie("k.sst"), std::string(150, 'B'));
  uint64_t size = 0;
  ASSERT_OK(cache_->GetSize("k.sst", &size));
  EXPECT_EQ(size, 150u);
  store_.Release();
  writer.join();
  EXPECT_EQ(GetOrDie("k.sst"), std::string(150, 'B'));
  EXPECT_GE(cache_->GetStats().bypassed_reads, 1u);
}

// A read whose request to the store comes after a write ended: its chunk on
// the disk is of the old object, the one from the store of the new.
TEST_F(DiskCacheRaceTest, ReadThatAWriteOvertakesGoesToTheStore) {
  ASSERT_OK(store_.Put("k.sst", std::string(200, 'A')));
  std::string data;
  ASSERT_OK(cache_->GetRange("k.sst", 0, 10, &data));  // only chunk 0
  store_.HoldReadAt(100);
  std::thread reader([&] {
    std::string read;
    EXPECT_OK(cache_->GetRange("k.sst", 0, 200, &read));
    EXPECT_EQ(read, std::string(200, 'B'));
  });
  store_.WaitUntilHeld();
  ASSERT_OK(cache_->Put("k.sst", std::string(200, 'B')));
  store_.Release();
  reader.join();
  EXPECT_EQ(GetOrDie("k.sst"), std::string(200, 'B'));
}

// Of two writes of a key, the one that took effect first but ends last
// keeps nothing: the newer object is the other's.
TEST_F(DiskCacheRaceTest, WriteThatEndsLastButWroteFirstKeepsNothing) {
  store_.HoldWriteOf('A');
  std::thread first(
      [&] { EXPECT_OK(cache_->Put("k.sst", std::string(200, 'A'))); });
  store_.WaitUntilHeld();
  ASSERT_OK(cache_->Put("k.sst", std::string(200, 'B')));
  store_.Release();
  first.join();
  EXPECT_EQ(GetOrDie("k.sst"), std::string(200, 'B'));
  EXPECT_EQ(GetOrDie("k.sst"), std::string(200, 'B'));
}

// ---------------------------------------------------------- the engine

// A database without a directory, with its tables behind a disk cache: an
// engine opened again asks the store for no table. (Before it writes a
// table, the engine asks for the size of its number, which no cache can
// answer: that request is not counted.)
TEST_F(DiskCacheTest, EngineReadsItsTablesFromTheDisk) {
  for (const bool cache_writes : {true, false}) {
    SCOPED_TRACE(cache_writes ? "writes kept" : "writes not kept");
    base_ = NewMemObjectStore();
    store_ = std::make_unique<FaultInjectionObjectStore>(base_.get());
    options_.capacity = 64 << 20;
    options_.chunk_size = 4096;
    options_.cache_writes = cache_writes;
    Open();
    std::atomic<int> table_reads{0};
    store_->SetHook([&](ObjectOp op, const std::string& key) {
      if (op == ObjectOp::kRead && key.find("/sst/") != std::string::npos) {
        table_reads.fetch_add(1);
      }
    });
    Options options = test::SmallOptions(nullptr);
    options.object_store = cache_.get();
    options.object_prefix = "db/";
    options.object_gc_delay_ms = 0;
    test::KVMap model;
    {
      std::unique_ptr<StorageEngine> db;
      ASSERT_OK(StorageEngine::Open("", options, &db));
      Random rnd(7);
      for (int i = 0; i < 400; ++i) {
        const std::string key = test::NumberKey(rnd.Uniform(200));
        const std::string value = test::RandomString(&rnd, 20);
        ASSERT_OK(db->Put(key, value));
        model[key] = value;
      }
      ASSERT_OK(db->CompactAll());
      ASSERT_OK(db->Close());
    }
    // Compactions read what flushes wrote: with the writes kept, all of that
    // is on the disk.
    if (cache_writes) {
      EXPECT_EQ(table_reads.load(), 0);
    } else {
      EXPECT_GT(table_reads.load(), 0);
    }
    int reads = table_reads.load();
    for (int round = 0; round < 3; ++round) {
      std::unique_ptr<StorageEngine> db;
      ASSERT_OK(StorageEngine::Open("", options, &db));
      EXPECT_EQ(test::ScanAll(db.get()), model);
      ASSERT_OK(db->Close());
      if (round == 0 && !cache_writes) {
        // Nobody has read the tables of the last compaction yet.
        EXPECT_GT(table_reads.load(), reads);
        reads = table_reads.load();
      }
      EXPECT_EQ(table_reads.load(), reads) << "round " << round;
    }
    EXPECT_GT(cache_->GetStats().chunk_hits, 0u);
    store_->SetHook(nullptr);
    cache_.reset();
  }
}

}  // namespace
}  // namespace lsm
