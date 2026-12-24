// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Many threads on one engine (design doc 2.3 and 6.2, S-02). CI runs these
// tests under ThreadSanitizer too.
//
// Each oracle knows what a read may return: a key that no thread deletes is
// never absent, and what a writer wrote to a key never goes back. The
// properties P-02 and P-03 (engine_property_test.cc) check the same with
// random operations.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "engine_fixtures.h"
#include "lsm/db.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::EngineTest;
using test::GetString;
using test::kDb;
using test::KVMap;
using test::ScanAll;

// What went wrong in the threads of a test: the first few messages.
class Failures {
 public:
  void Add(const std::string& message) {
    std::lock_guard<std::mutex> lock(mu_);
    if (++count_ <= 5) {
      text_ += "\n  " + message;
    }
  }
  ~Failures() { EXPECT_EQ(count_, 0) << text_; }

 private:
  std::mutex mu_;
  int count_ = 0;
  std::string text_;
};

// ========================================================== reads and writes

// One key, overwritten while a flush and a compaction follow every second
// write, so the old versions disappear from the files all the time. Each
// reader finds the key, with a value that never goes back. There are more
// readers than processors: the system stops them at any point of a read for
// long enough that a compaction passes.
TEST(EngineConcurrencyTest, KeyThatIsNeverDeletedIsAlwaysFound) {
  auto env = NewMemEnv();
  Options options;
  options.env = env.get();
  options.write_buffer_size = 4096;
  options.level0_compaction_trigger = 2;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  ASSERT_OK(db->Put("k", "0"));

  Failures failures;
  std::atomic<bool> done{false};
  // Checks the result of one read; last is the newest version that the
  // thread has seen.
  auto check = [&](const std::string& what, const std::string& value,
                   int* last) {
    const int version =
        value.find_first_not_of("0123456789") == std::string::npos
            ? std::stoi(value)
            : -1;
    if (version < *last) {
      failures.Add(what + ": " + value + " after version " +
                   std::to_string(*last));
    } else {
      *last = version;
    }
  };
  std::vector<std::thread> threads;
  const int processors =
      static_cast<int>(std::max(2u, std::thread::hardware_concurrency()));
  for (int i = 0; i < processors; ++i) {
    threads.emplace_back([&] {
      for (int last = 0; !done;) {
        check("Get", GetString(db.get(), "k"), &last);
      }
    });
  }
  for (int i = 0; i < processors / 2; ++i) {
    threads.emplace_back([&] {
      for (int last = 0; !done;) {
        auto it = db->Scan("a", "z");
        const std::string first(it->Valid() ? it->value() : "nothing");
        check("Scan", first, &last);
        it->SeekToFirst();  // the iterator stays at its moment
        const std::string again(it->Valid() ? it->value() : "nothing");
        if (again != first) {
          failures.Add("an iterator returns " + first + ", then " + again);
        }
      }
    });
  }
  const auto until =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  int i = 1;
  for (; i <= 20000 && std::chrono::steady_clock::now() < until; ++i) {
    EXPECT_OK(db->Put("k", std::to_string(i)));
    if (i % 2 == 0) {
      EXPECT_OK(db->CompactAll());
    }
  }
  done = true;
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(GetString(db.get(), "k"), std::to_string(i - 1));
}

// Each batch writes "n" to every key, or deletes them all, while flushes and
// compactions run. A scan reads one moment, so it sees one batch whole: every
// key with the same value, or no key. A later scan of the same thread never
// sees an earlier batch.
TEST(EngineConcurrencyTest, BatchIsSeenWholeOrNotAtAll) {
  auto env = NewMemEnv();
  Options options;
  options.env = env.get();
  options.write_buffer_size = 4096;
  options.level0_compaction_trigger = 2;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  constexpr int kKeys = 8;
  auto key = [](int k) { return "key" + std::to_string(k); };

  Failures failures;
  std::atomic<bool> done{false};
  std::vector<std::thread> threads;
  const int processors =
      static_cast<int>(std::max(2u, std::thread::hardware_concurrency()));
  for (int i = 0; i < processors; ++i) {
    threads.emplace_back([&, i] {
      for (int last = 0; !done;) {
        auto it = i % 2 == 0 ? db->Scan("key", "kez") : db->NewIterator();
        it->SeekToFirst();
        KVMap seen;
        for (; it->Valid(); it->Next()) {
          seen.emplace(it->key(), it->value());
        }
        if (!it->status().ok()) {
          failures.Add("scan: " + it->status().to_string());
          continue;
        }
        const bool all = seen.size() == kKeys;
        const std::string value = all ? seen.begin()->second : "";
        if (!seen.empty() &&
            (!all || std::any_of(seen.begin(), seen.end(),
                                 [&](auto& e) { return e.second != value; }))) {
          failures.Add("a scan sees part of a batch: " +
                       std::to_string(seen.size()) + " keys");
        }
        const int version = all ? std::stoi(value) : 0;
        if (all && version < last) {
          failures.Add("batch " + value + " after batch " +
                       std::to_string(last));
        }
        last = std::max(last, version);
      }
    });
  }
  const auto until =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (int n = 1; n <= 3000 && std::chrono::steady_clock::now() < until; ++n) {
    WriteBatch batch;
    for (int k = 0; k < kKeys; ++k) {
      // Every fifth batch deletes all; the others write in another order.
      EXPECT_OK(n % 5 == 0
                    ? batch.Delete(key(k))
                    : batch.Put(key((k + n) % kKeys), std::to_string(n)));
    }
    EXPECT_OK(db->Write(batch));
    if (n % 7 == 0) {
      EXPECT_OK(n % 14 == 0 ? db->CompactAll() : db->FlushMemTable());
    }
  }
  done = true;
  for (auto& t : threads) {
    t.join();
  }
  ASSERT_OK(db->CheckInvariants());
}

// Two threads write and delete the same keys. The writes have one order, so
// of the values of one writer no reader sees an older one after a newer one,
// and both writers, the files and a reopened database agree on the last one.
TEST_F(EngineTest, TwoThreadsWriteTheSameKeys) {
  options_ = test::SmallOptions(env_.get());
  Open();
  constexpr int kWriters = 2, kKeys = 3, kWrites = 3000;
  Failures failures;
  std::latch start(kWriters + 2);
  std::atomic<int> writers_done{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      start.arrive_and_wait();
      for (int i = 0; i < kWrites; ++i) {
        const std::string key = test::NumberKey(i % kKeys);
        const std::string own = std::to_string(w) + ":" + std::to_string(i);
        if (const Status s = db_->Put(key, own); !s.ok()) {
          failures.Add("Put: " + s.to_string());
        }
        // Its own write, or a newer one, which is then of the other writer.
        const std::string got = GetString(db_.get(), key);
        if (got != own && got.substr(0, 2) != std::to_string(1 - w) + ":") {
          failures.Add("writer " + own + " reads " + got);
        }
      }
      ++writers_done;
    });
  }
  for (int r = 0; r < 2; ++r) {
    threads.emplace_back([&] {
      int newest[kWriters][kKeys] = {{-1, -1, -1}, {-1, -1, -1}};
      start.arrive_and_wait();
      for (int j = 0; writers_done < kWriters; ++j) {
        const std::string got =
            GetString(db_.get(), test::NumberKey(j % kKeys));
        if (got == "NOT_FOUND") {
          if (newest[0][j % kKeys] >= 0 || newest[1][j % kKeys] >= 0) {
            failures.Add("a key that was read is absent");
          }
          continue;
        }
        const int w = got[0] - '0';
        const int version = std::stoi(got.substr(2));
        if (version < newest[w][j % kKeys]) {
          failures.Add("older than before: " + got);
        }
        newest[w][j % kKeys] = version;
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  const KVMap last = ScanAll(db_.get());
  ASSERT_EQ(last.size(), size_t{kKeys});
  for (const auto& [key, value] : last) {
    EXPECT_GE(std::stoi(value.substr(2)), kWrites - kKeys) << key;
    EXPECT_EQ(Get(key), value);
  }
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(ScanAll(db_.get()), last);
  EXPECT_EQ(db_->GetStats().last_sequence, uint64_t{kWriters} * kWrites);
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), last);
}

// S-02: 16 threads at once (design doc 6.2): 6 writers on their own keys, 7
// readers, 2 scanners, and one thread forcing flushes and compactions.
//
// A writer deletes only the keys whose number ends in 9. Every other key is
// there from the start, so a reader must always find it, and its version
// never goes back. A scan returns all of them, in order. Afterwards the
// state is exactly the last write of each key, also after a reopen.
TEST(EngineConcurrencyTest, S02_SixteenThreadsMixed) {
  auto env = NewMemEnv();
  Options options;
  options.env = env.get();
  options.write_buffer_size = 8 * 1024;
  options.level0_compaction_trigger = 3;
  options.level0_stop_writes_trigger = 8;
  options.target_file_size = 16 * 1024;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));

  constexpr int kWriters = 6, kReaders = 7, kScanners = 2;
  constexpr int kThreads = kWriters + kReaders + kScanners + 1;
  static_assert(kThreads == 16);
  constexpr int kKeysPerWriter = 40;
  constexpr int kWritesPerWriter = 2000;
  auto key_of = [](int w, int j) {
    return "w" + std::to_string(w) + "-" + test::NumberKey(j, 3);
  };
  // Write i of a writer goes to its key i % 40, and is a delete if i % 50 is
  // 49: the numbers of the deleted keys end in 9.
  auto is_delete = [](int i) { return i % 50 == 49; };
  auto may_be_absent = [](int j) { return j % 10 == 9; };
  // value = key ":" version; -1 if it has another form
  auto version_of = [](const std::string& key,
                       const std::string& value) -> long {
    if (value.compare(0, key.size() + 1, key + ":") != 0) {
      return -1;
    }
    return std::stol(value.substr(key.size() + 1));
  };
  KVMap expected;
  for (int w = 0; w < kWriters; ++w) {
    for (int j = 0; j < kKeysPerWriter; ++j) {
      expected[key_of(w, j)] = key_of(w, j) + ":0";
      ASSERT_OK(db->Put(key_of(w, j), key_of(w, j) + ":0"));
    }
  }

  Failures failures;
  std::latch start(kThreads);
  std::atomic<int> writers_done{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      start.arrive_and_wait();
      for (int i = 0; i < kWritesPerWriter; ++i) {
        const std::string key = key_of(w, i % kKeysPerWriter);
        const Status s = is_delete(i)
                             ? db->Delete(key)
                             : db->Put(key, key + ":" + std::to_string(i));
        if (!s.ok()) {
          failures.Add("write to " + key + ": " + s.to_string());
        }
      }
      ++writers_done;
    });
  }
  for (int r = 0; r < kReaders; ++r) {
    threads.emplace_back([&, r] {
      Random rnd(100 + r);
      std::map<std::string, long> last_seen;
      start.arrive_and_wait();
      while (writers_done.load() < kWriters) {
        const int j = static_cast<int>(rnd.Uniform(kKeysPerWriter));
        const std::string key =
            key_of(static_cast<int>(rnd.Uniform(kWriters)), j);
        const std::string value = GetString(db.get(), key);
        if (value == "NOT_FOUND" && may_be_absent(j)) {
          continue;
        }
        const long version = version_of(key, value);
        if (version < last_seen[key]) {  // also -1: absent, or another value
          failures.Add("Get " + key + ": " + value + " after version " +
                       std::to_string(last_seen[key]));
        }
        last_seen[key] = version;
      }
    });
  }
  for (int sc = 0; sc < kScanners; ++sc) {
    threads.emplace_back([&, sc] {
      Random rnd(200 + sc);
      start.arrive_and_wait();
      while (writers_done.load() < kWriters) {
        const int w = static_cast<int>(rnd.Uniform(kWriters));
        auto it = db->Scan(key_of(w, 0), key_of(w + 1, 0));
        int next = 0;  // the number of the next key that the scan may return
        for (; it->Valid(); it->Next()) {
          const std::string key(it->key());
          while (next < kKeysPerWriter && key != key_of(w, next) &&
                 may_be_absent(next)) {
            ++next;
          }
          if (key != key_of(w, next) ||
              version_of(key, std::string(it->value())) < 0) {
            failures.Add("Scan returns " + key + " instead of " +
                         key_of(w, next));
            break;
          }
          ++next;
        }
        if (!it->status().ok()) {
          failures.Add("Scan: " + it->status().to_string());
        } else if (!it->Valid() && next < kKeysPerWriter - 1) {
          failures.Add("Scan ends before " + key_of(w, next));
        }
      }
    });
  }
  threads.emplace_back([&] {
    start.arrive_and_wait();
    for (int i = 0; writers_done.load() < kWriters; ++i) {
      const Status s = i % 3 == 2 ? db->CompactAll() : db->FlushMemTable();
      if (!s.ok()) {
        failures.Add("flush or compaction: " + s.to_string());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  });
  for (auto& t : threads) {
    t.join();
  }

  for (int w = 0; w < kWriters; ++w) {
    for (int i = 0; i < kWritesPerWriter; ++i) {
      const std::string key = key_of(w, i % kKeysPerWriter);
      if (is_delete(i)) {
        ASSERT_TRUE(may_be_absent(i % kKeysPerWriter));
        expected.erase(key);
      } else {
        expected[key] = key + ":" + std::to_string(i);
      }
    }
  }
  EXPECT_EQ(ScanAll(db.get()), expected);
  ASSERT_OK(db->CheckInvariants());
  ASSERT_OK(db->Close());
  db.reset();
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  EXPECT_EQ(ScanAll(db.get()), expected);
}

// ================================================================== Close

// Close at any moment of the work of other threads: every call returns OK or
// InvalidArgument, and every write that returned OK is there after a reopen.
TEST_F(EngineTest, CloseWhileOtherThreadsUseTheEngine) {
  options_ = test::SmallOptions(env_.get());
  KVMap model;
  for (int round = 0; round < 60; ++round) {
    Open();
    Failures failures;
    std::latch start(5);
    std::vector<std::string> written;
    auto check = [&](const char* call, const Status& s) {
      if (!s.ok() && !s.is_invalid_argument()) {
        failures.Add(std::string(call) + ": " + s.to_string());
      }
      return s.ok();
    };
    const std::string prefix = test::NumberKey(round, 3) + "-";
    std::thread writer([&] {
      start.arrive_and_wait();
      for (int i = 0; i < 100000; ++i) {
        const std::string key = prefix + std::to_string(i % 100);
        if (!check("Put", db_->Put(key, std::to_string(i)))) {
          break;
        }
        written.push_back(std::to_string(i));
      }
    });
    std::thread flusher([&] {
      start.arrive_and_wait();
      while (check("FlushMemTable", db_->FlushMemTable())) {
      }
    });
    std::thread compactor([&] {
      start.arrive_and_wait();
      while (check("CompactAll", db_->CompactAll())) {
      }
    });
    std::thread reader([&] {
      start.arrive_and_wait();
      while (check("Scan", db_->Scan("a", "z")->status())) {
      }
    });
    start.arrive_and_wait();
    std::this_thread::sleep_for(std::chrono::microseconds(100 * (round % 20)));
    EXPECT_OK(db_->Close());
    for (auto* t : {&writer, &flusher, &compactor, &reader}) {
      t->join();
    }
    for (size_t i = 0; i < written.size(); ++i) {
      model[prefix + std::to_string(i % 100)] = written[i];
    }
    Open();
    EXPECT_EQ(ScanAll(db_.get()), model) << "round " << round;
    ASSERT_OK(db_->CheckInvariants());
    ASSERT_OK(db_->Close());
    if (HasFailure()) {
      break;
    }
  }
}

}  // namespace
}  // namespace lsm
