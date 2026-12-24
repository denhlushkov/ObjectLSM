// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The levels of the engine and its compactions (docs/OBJECT_STORE.md 9):
// databases that reach the deeper levels, tombstones over older versions
// there, compactions that run at once, reading ahead, and a database written
// when there were two levels only.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "engine_fixtures.h"
#include "fault_env.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "sstable/table_options.h"
#include "test_util.h"
#include "two_level_database.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::EngineTest;
using test::kDb;
using test::KVMap;
using test::NumberKey;
using test::ObjectOp;
using test::ScanAll;

// Until condition holds; false after 30 seconds.
bool Eventually(const std::function<bool()>& condition) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

int DeepestLevel(const EngineStats& stats) {
  int level = static_cast<int>(stats.levels.size()) - 1;
  while (level > 0 && stats.levels[level].files == 0) {
    --level;
  }
  return level;
}

class EngineLevelsTest : public EngineTest {
 protected:
  EngineLevelsTest() { options_ = test::SmallOptions(env_.get()); }

  // n writes of random keys below `keys`, a quarter of them deletes.
  void Write(int n, int keys, uint64_t seed) {
    Random rng(seed);
    for (int i = 0; i < n; ++i) {
      const std::string key = NumberKey(static_cast<int>(rng.Uniform(keys)));
      if (rng.Uniform(4) == 0) {
        ASSERT_OK(db_->Delete(key));
        model_.erase(key);
      } else {
        const std::string value =
            std::to_string(i) + std::string(rng.Uniform(60), 'v');
        ASSERT_OK(db_->Put(key, value));
        model_[key] = value;
      }
    }
  }
  void ExpectModel(int keys) {
    EXPECT_EQ(ScanAll(db_.get()), model_);
    for (int i = 0; i < keys; ++i) {
      ASSERT_EQ(Get(NumberKey(i)), test::Expected(model_, NumberKey(i)));
    }
    ASSERT_OK(db_->CheckInvariants());
  }
  bool WithinLimits() {
    const EngineStats stats = db_->GetStats();
    if (stats.level0_files >=
        static_cast<size_t>(options_.level0_compaction_trigger)) {
      return false;
    }
    uint64_t limit = *options_.level1_size;
    for (size_t level = 1; level + 1 < stats.levels.size(); ++level) {
      if (stats.levels[level].bytes > limit) {
        return false;
      }
      limit *= static_cast<uint64_t>(options_.level_size_multiplier);
    }
    return true;
  }

  KVMap model_;
};

// Random writes and deletes go down several levels, and no deleted key and no
// older value comes back: neither during the run nor after a restart.
TEST_F(EngineLevelsTest, DataGoesDownTheLevelsAndStaysCorrect) {
  for (const int threads : {1, 4}) {
    options_.max_background_compactions = threads;
    db_.reset();
    env_ = NewMemEnv();
    options_.env = env_.get();
    model_.clear();
    Open();
    for (int round = 0; round < 6; ++round) {
      Write(1500, 2000, static_cast<uint64_t>(10 * threads + round));
      ExpectModel(2000);
    }
    EXPECT_TRUE(Eventually([&] { return WithinLimits(); }));
    const EngineStats stats = db_->GetStats();
    EXPECT_GE(DeepestLevel(stats), 3);
    EXPECT_GT(stats.compaction_bytes_written, stats.flush_bytes_written);
    ExpectModel(2000);
    Reopen();
    ExpectModel(2000);
  }
}

// A deleted key whose older version is three levels down stays deleted while
// the tombstone goes down to it, and both are gone in the end.
TEST_F(EngineLevelsTest, TombstoneHidesAnOlderVersionInADeeperLevel) {
  test::TurnOffAutomaticCompaction(&options_);
  options_.level1_size = 1;  // every compaction of a level goes on at once
  options_.level_size_multiplier = 2;
  Open();
  ASSERT_OK(db_->Put("k", std::string(500, 'o')));
  ASSERT_OK(db_->CompactAll());
  // It moves down until the level is large enough for it.
  ASSERT_TRUE(Eventually([&] { return DeepestLevel(db_->GetStats()) >= 5; }));
  ASSERT_OK(db_->Close());
  options_.level1_size = 1 << 20;  // from here on nothing moves by itself
  Open();
  ASSERT_OK(db_->Delete("k"));
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  Reopen();
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  EXPECT_TRUE(ScanAll(db_.get()).empty());

  // Down to Level 1 only: the tombstone has to stay.
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  Reopen();
  ASSERT_OK(db_->Put("j", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_TRUE(Eventually([&] {
    const EngineStats stats = db_->GetStats();
    return stats.level0_files == 0 && stats.level1_files == 1;
  }));
  EXPECT_EQ(db_->GetStats().compaction_entries_dropped, 0u);
  EXPECT_EQ(Get("k"), "NOT_FOUND");

  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(db_->GetStats().compaction_entries_dropped, 2u);
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"j", "v"}}));
  EXPECT_EQ(test::LiveTables(db_->GetStats()), 1u);
}

// CompactAll leaves one version of each key, in one level.
TEST_F(EngineLevelsTest, CompactAllMergesEveryLevel) {
  Open();
  Write(6000, 1000, 5);
  ASSERT_OK(db_->Close());
  options_.level1_size = 100 << 20;  // nothing moves by itself afterwards
  Open();
  ASSERT_GE(DeepestLevel(db_->GetStats()), 2);
  ASSERT_OK(db_->CompactAll());
  const EngineStats stats = db_->GetStats();
  const int deepest = DeepestLevel(stats);
  EXPECT_EQ(stats.levels[static_cast<size_t>(deepest)].files,
            test::LiveTables(stats));
  ExpectModel(1000);
}

// The bytes written per byte flushed do not grow with the size of the
// database: with two levels, eight times the data costs eight times as much.
TEST_F(EngineLevelsTest, WriteAmplificationGrowsByLevelsNotWithTheSize) {
  options_.write_buffer_size = 4096;
  options_.target_file_size = 4096;
  options_.level0_compaction_trigger = 4;
  options_.level0_stop_writes_trigger = 8;
  options_.level1_size = 16384;
  options_.level_size_multiplier = 4;
  const auto amplification = [&](int keys) {
    db_.reset();
    env_ = NewMemEnv();
    options_.env = env_.get();
    Open();
    Random rng(3);
    for (int i = 0; i < keys; ++i) {
      EXPECT_OK(db_->Put(NumberKey(static_cast<int>(rng.Uniform(1u << 30))),
                         std::string(50, 'v')));
    }
    EXPECT_OK(db_->FlushMemTable());
    EXPECT_TRUE(Eventually([&] { return WithinLimits(); }));
    const EngineStats stats = db_->GetStats();
    return static_cast<double>(stats.flush_bytes_written +
                               stats.compaction_bytes_written) /
           static_cast<double>(stats.flush_bytes_written);
  };
  const double small = amplification(4000);
  const double large = amplification(32000);
  EXPECT_GT(small, 1.5);
  EXPECT_LT(large, small * 3) << "small: " << small;
}

TEST_F(EngineLevelsTest, StatsNameEveryLevel) {
  test::TurnOffAutomaticCompaction(&options_);
  options_.level1_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());
  EngineStats stats = db_->GetStats();
  ASSERT_EQ(stats.levels.size(), 7u);
  EXPECT_EQ(stats.levels[0].files, 1u);
  EXPECT_GT(stats.levels[0].bytes, 0u);
  EXPECT_EQ(stats.levels[0].bytes, stats.flush_bytes_written);
  EXPECT_EQ(stats.compaction_bytes_read, 0u);
  ASSERT_OK(db_->CompactAll());
  const uint64_t flushed = stats.flush_bytes_written;
  stats = db_->GetStats();
  EXPECT_EQ(stats.levels[0].files, 0u);
  EXPECT_EQ(stats.levels[0].bytes, 0u);
  EXPECT_EQ(stats.levels[1].files, stats.level1_files);
  EXPECT_EQ(stats.levels[1].bytes, stats.compaction_bytes_written);
  EXPECT_EQ(stats.compaction_bytes_read, flushed);
  EXPECT_EQ(stats.flush_bytes_written, flushed);
}

// ------------------------------------------------------ several at once

// Holds the reads of tables by compactions, of which it counts the distinct
// tables, until Open.
class HeldTables {
 public:
  explicit HeldTables(test::FaultInjectionEnv* env) {
    env->SetReadHook([this](const std::string& fname, uint64_t offset) {
      if (!fname.ends_with(".sst") || offset != 0) {
        return;
      }
      std::unique_lock<std::mutex> lock(mu_);
      if (open_) {
        return;
      }
      threads_.insert(std::this_thread::get_id());
      cv_.notify_all();
      cv_.wait(lock, [this] { return open_; });
    });
  }
  ~HeldTables() { Open(); }
  bool WaitForThreads(size_t n) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::seconds(30),
                        [&] { return threads_.size() >= n; });
  }
  size_t threads() {
    std::lock_guard<std::mutex> lock(mu_);
    return threads_.size();
  }
  void Open() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      open_ = true;
    }
    cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::set<std::thread::id> threads_;
  bool open_ = false;
};

class EngineParallelCompactionTest : public EngineLevelsTest {
 protected:
  // Level 1 with ten tables over ten of Level 2 with the same keys; while it
  // is open nothing runs. Then opens it with a Level 1 that is far too large.
  void OpenWithWork(int threads) {
    options_.target_file_size = 2048;
    options_.write_buffer_size = 1 << 20;
    test::TurnOffAutomaticCompaction(&options_);
    options_.level_size_multiplier = kMaxLevelSizeMultiplier;
    options_.level1_size = 100;  // Level 2: 100,000 bytes
    Open();
    PutAll("old");
    ASSERT_OK(db_->CompactAll());
    ASSERT_TRUE(Eventually([&] {
      return db_->GetStats().levels[2].files >= 10 &&
             db_->GetStats().level1_files == 0;
    }));
    ASSERT_OK(db_->Close());
    options_.level1_size = 1 << 20;
    options_.level0_compaction_trigger = 2;
    options_.level0_stop_writes_trigger = 3;
    Open();
    PutAll("new");
    ASSERT_OK(db_->FlushMemTable());
    ASSERT_OK(db_->Put(NumberKey(0), model_[NumberKey(0)]));
    ASSERT_OK(db_->FlushMemTable());  // Level 0 goes to Level 1
    ASSERT_TRUE(Eventually([&] {
      return db_->GetStats().level0_files == 0 &&
             db_->GetStats().level1_files >= 10;
    }));
    ASSERT_OK(db_->Close());
    held_.emplace(&fault_);
    options_.env = &fault_;
    options_.level1_size = 100;
    options_.max_background_compactions = threads;
    Open();
  }
  void PutAll(const std::string& prefix) {
    for (int i = 0; i < 400; ++i) {
      model_[NumberKey(i)] = prefix + std::string(50, 'v');
      ASSERT_OK(db_->Put(NumberKey(i), model_[NumberKey(i)]));
    }
  }
  void TearDown() override {
    if (held_) {
      held_->Open();
    }
    db_.reset();
  }

  std::optional<HeldTables> held_;
};

TEST_F(EngineParallelCompactionTest, DisjointCompactionsRunAtOnce) {
  OpenWithWork(/*threads=*/3);
  EXPECT_TRUE(held_->WaitForThreads(3));
  EXPECT_EQ(db_->GetStats().compactions, 0u);
  held_->Open();
  EXPECT_TRUE(Eventually([&] { return db_->GetStats().level1_files == 0; }));
  ExpectModel(400);
  Reopen();
  ExpectModel(400);
}

TEST_F(EngineParallelCompactionTest, OneThreadRunsOneCompaction) {
  OpenWithWork(/*threads=*/1);
  ASSERT_TRUE(held_->WaitForThreads(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(held_->threads(), 1u);
  held_->Open();
  EXPECT_TRUE(Eventually([&] { return db_->GetStats().level1_files == 0; }));
  ExpectModel(400);
}

// CompactAll waits for the compactions that run, lets no other start before
// it, and then has the whole of every level.
TEST_F(EngineParallelCompactionTest, CompactAllWaitsForTheOthers) {
  OpenWithWork(/*threads=*/2);
  const bool both = held_->WaitForThreads(2);
  EXPECT_TRUE(both);
  std::thread compactor([&] { EXPECT_OK(db_->CompactAll()); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  held_->Open();
  compactor.join();
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.levels[static_cast<size_t>(DeepestLevel(stats))].files,
            test::LiveTables(stats));
  ExpectModel(400);
}

// An error of one compaction stops the others too: they finish, but change
// nothing any more, and Close waits for them.
TEST_F(EngineParallelCompactionTest, AnErrorStopsEveryThread) {
  OpenWithWork(/*threads=*/3);
  EXPECT_TRUE(held_->WaitForThreads(3));
  fault_.SetFailing(test::FaultOp::kOpenWrite, true);
  held_->Open();
  EXPECT_TRUE(Eventually([&] { return !db_->Put("x", "v").ok(); }));
  fault_.ClearFaults();
  EXPECT_IO_ERROR(db_->Close());
  EXPECT_EQ(db_->GetStats().compactions, 0u);
  Open();
  EXPECT_TRUE(Eventually([&] { return db_->GetStats().level1_files == 0; }));
  model_ = ScanAll(db_.get());
  EXPECT_GE(model_.size(), 400u);
  EXPECT_EQ(model_[NumberKey(399)], "new" + std::string(50, 'v'));
  ASSERT_OK(db_->CheckInvariants());
}

// ------------------------------------------------------- an object store

// With small levels and several threads against a store: what is live is
// what the store has once the garbage is gone, and a restart finds it all.
TEST_F(EngineLevelsTest, DisklessDatabaseGoesDownTheLevels) {
  const auto store = NewMemObjectStore();
  options_.object_store = store.get();
  options_.object_gc_delay_ms = 0;
  options_.wal_upload_interval_ms = 0;
  options_.max_background_compactions = 4;
  const auto open = [&] {
    db_.reset();
    ASSERT_OK(StorageEngine::Open("", options_, &db_));
  };
  open();
  for (int round = 0; round < 4; ++round) {
    Write(1500, 2000, static_cast<uint64_t>(70 + round));
    ExpectModel(2000);
  }
  EXPECT_TRUE(Eventually([&] { return WithinLimits(); }));
  EXPECT_GE(DeepestLevel(db_->GetStats()), 3);
  EXPECT_TRUE(Eventually([&] {
    std::vector<ObjectInfo> tables;
    EXPECT_OK(store->List("sst/", "", &tables));
    return tables.size() == test::LiveTables(db_->GetStats());
  }));
  ASSERT_OK(db_->Close());
  open();
  ExpectModel(2000);
  db_.reset();
}

// A compaction asks for the next part of each input before it needs it, in
// large parts: few requests, and two of them for one table at a time.
TEST_F(EngineLevelsTest, CompactionReadsAheadInAnObjectStore) {
  const auto store = NewMemObjectStore();
  test::FaultInjectionObjectStore faults(store.get());
  options_.object_store = &faults;
  options_.object_gc_delay_ms = 0;
  options_.wal_upload_interval_ms = 0;
  options_.write_buffer_size = 64 << 20;
  options_.block_size = 16 << 10;
  options_.target_file_size = 64 << 20;
  options_.block_cache_capacity = 0;
  options_.level1_size = 1 << 30;
  test::TurnOffAutomaticCompaction(&options_);
  ASSERT_OK(StorageEngine::Open("", options_, &db_));
  for (const char* value : {"old", "new"}) {
    for (int i = 0; i < 600; ++i) {
      model_[NumberKey(i)] = value + std::string(16 << 10, 'v');
      ASSERT_OK(db_->Put(NumberKey(i), model_[NumberKey(i)]));
    }
    ASSERT_OK(db_->FlushMemTable());
  }
  faults.ResetCounters();
  ASSERT_OK(db_->CompactAll());
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.compactions, 1u);
  // Two tables of 9.4 MiB, in windows of 4 MiB.
  EXPECT_EQ(faults.requests(ObjectOp::kRead), 6u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
  db_.reset();
}

// ------------------------------------------- a database with two levels

std::string FromHex(const std::string& hex) {
  std::string bytes;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    bytes.push_back(
        static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
  }
  return bytes;
}

TEST_F(EngineLevelsTest, OpensADatabaseWrittenWithTwoLevels) {
  test::FileImage files;
  for (const auto& [name, contents] : test::kTwoLevelDatabase) {
    files[name] = FromHex(contents);
  }
  test::LoadFiles(env_.get(), kDb, files);
  const auto key = [](int i) {
    return "k0" + std::string(i < 10 ? "0" : "") + std::to_string(i);
  };
  for (int i = 0; i < 60; ++i) {
    if (i % 6 != 0) {
      model_[key(i)] = (i % 6 == 1 ? "new" : "old") + std::to_string(i);
    }
  }
  model_["k002"] = "wal";

  // Nothing is due in it: the levels are read as they are.
  Options roomy = options_;
  test::TurnOffAutomaticCompaction(&roomy);
  roomy.level1_size = 1 << 20;
  ASSERT_OK(StorageEngine::Open(kDb, roomy, &db_));
  EXPECT_EQ(db_->GetStats().level1_files, 3u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->Close());

  // Its Level 1 is far too large for these options: the tables go down.
  options_.level1_size = 1;
  options_.level_size_multiplier = 2;
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  EXPECT_TRUE(Eventually([&] { return DeepestLevel(db_->GetStats()) >= 3; }));
  EXPECT_EQ(ScanAll(db_.get()), model_);
  for (int i = 0; i < 60; ++i) {
    EXPECT_EQ(Get(key(i)), test::Expected(model_, key(i)));
  }
  Reopen();
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());
}

}  // namespace
}  // namespace lsm
