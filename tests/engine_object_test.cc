// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The engine with its tables in an object store (Options::object_store;
// docs/OBJECT_STORE.md, phase 3): where the files go, which prefix a
// database may use, how many requests reads cost, and what survives a
// failed request or a power cut.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "crash_workload.h"
#include "db/filename.h"
#include "db/table_store.h"
#include "db/version_set.h"
#include "engine_fixtures.h"
#include "fault_env.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "sstable/table_options.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::ApplyOp;
using test::CrashWorkload;
using test::Execute;
using test::FaultInjectionObjectStore;
using test::GetString;
using test::kDb;
using test::KVMap;
using test::LoadObjects;
using test::ModelAfter;
using test::ObjectOp;
using test::Objects;
using test::SaveObjects;
using test::ScanAll;
using test::SmallOptions;
using test::WorkOp;

constexpr const char* kPrefix = "p/";

// The numbers of the table objects under prefix.
std::set<uint64_t> TableObjects(ObjectStore* store,
                                const std::string& prefix = kPrefix) {
  std::vector<ObjectInfo> list;
  EXPECT_OK(store->List(prefix + "sst/", "", &list));
  std::set<uint64_t> numbers;
  for (const auto& o : list) {
    FileNumber number;
    FileType type;
    EXPECT_TRUE(ParseFileName(o.key.substr(prefix.size() + 4), &number, &type))
        << o.key;
    numbers.insert(number.value);
  }
  return numbers;
}

size_t LiveTables(StorageEngine* db) {
  return test::LiveTables(db->GetStats());
}

Options ObjectOptions(Env* env, ObjectStore* store) {
  Options options = SmallOptions(env);
  options.object_store = store;
  options.object_prefix = kPrefix;
  return options;
}

class EngineObjectTest : public ::testing::Test {
 protected:
  EngineObjectTest()
      : env_(NewMemEnv()),
        store_(NewMemObjectStore()),
        faults_(store_.get()),
        options_(ObjectOptions(env_.get(), &faults_)) {}

  Status TryOpen() {
    db_.reset();
    return StorageEngine::Open(kDb, options_, &db_);
  }
  void Open() { ASSERT_OK(TryOpen()); }
  void Reopen() {
    if (db_) {
      ASSERT_OK(db_->Close());
    }
    Open();
  }
  std::string Get(std::string_view key) { return GetString(db_.get(), key); }

  // n keys with values of value_size bytes, written and recorded in model_.
  void Fill(int n, size_t value_size, uint64_t seed = 1) {
    Random rnd(seed);
    for (int i = 0; i < n; ++i) {
      const std::string key = test::NumberKey(rnd.Uniform(n * 2));
      const std::string value = test::RandomString(&rnd, value_size);
      ASSERT_OK(db_->Put(key, value));
      model_[key] = value;
    }
  }

  std::vector<std::string> LocalFiles(FileType wanted) {
    return test::FilesOfType(env_.get(), wanted);
  }

  std::unique_ptr<Env> env_;
  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore faults_;
  Options options_;
  std::unique_ptr<StorageEngine> db_;
  KVMap model_;
};

TEST_F(EngineObjectTest, TablesAreObjectsAndEverythingElseIsLocal) {
  test::TurnOffAutomaticCompaction(&options_);  // counts below are stable
  Open();
  Fill(600, 40);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->CompactAll());
  Fill(300, 40, 2);
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(ScanAll(db_.get()), model_);
  EXPECT_OK(db_->CheckInvariants());

  EXPECT_TRUE(LocalFiles(FileType::kTableFile).empty());
  EXPECT_TRUE(LocalFiles(FileType::kTempFile).empty());
  EXPECT_FALSE(LocalFiles(FileType::kWalFile).empty());
  EXPECT_FALSE(LocalFiles(FileType::kManifestFile).empty());
  EXPECT_EQ(TableObjects(store_.get()).size(), LiveTables(db_.get()));
  EXPECT_GT(LiveTables(db_.get()), 1u);
  std::string identity;
  ASSERT_OK(store_->Get("p/IDENTITY", &identity));
  EXPECT_EQ(identity.size(), 32u);

  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  for (const auto& [key, value] : model_) {
    ASSERT_EQ(Get(key), value) << key;
  }
  EXPECT_OK(db_->CheckInvariants());
}

TEST_F(EngineObjectTest, OptionsAreChecked) {
  Options options = SmallOptions(env_.get());
  options.object_prefix = "p/";
  std::unique_ptr<StorageEngine> db;
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open(kDb, options, &db));
  options_.object_prefix = "p";
  EXPECT_INVALID_ARGUMENT(TryOpen());
  options_.object_prefix = std::string(kMaxObjectKeySize, 'p') + "/";
  EXPECT_INVALID_ARGUMENT(TryOpen());
  EXPECT_FALSE(env_->FileExists(kDb));  // refused before anything is made
  options_.object_prefix = "";
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(TableObjects(store_.get(), "").size(), 1u);
}

TEST_F(EngineObjectTest, UnsetSizesDependOnWhereTheTablesAre) {
  Options options;
  EXPECT_EQ(BlockSize(options), 4096u);
  EXPECT_EQ(TargetFileSize(options), 2u << 20);
  options.object_store = store_.get();
  EXPECT_EQ(BlockSize(options), 16u << 10);
  EXPECT_EQ(TargetFileSize(options), 64u << 20);
  EXPECT_EQ(TableOptions::ForEngine(options, BytewiseComparator()).block_size,
            16u << 10);
  // Set, they count as they are, also with the value of a default.
  options.block_size = 4096;
  options.target_file_size = 2 << 20;
  EXPECT_EQ(BlockSize(options), 4096u);
  EXPECT_EQ(TargetFileSize(options), 2u << 20);
  options.object_store = nullptr;
  options.block_size = 16 << 10;
  options.target_file_size = 64 << 20;
  EXPECT_EQ(BlockSize(options), 16u << 10);
  EXPECT_EQ(TargetFileSize(options), 64u << 20);
}

// 5 MiB of tables, compacted: one table by default, three of 2 MiB if the
// options say so. The size of the blocks shows in the number of requests.
TEST_F(EngineObjectTest, CompactionMakesLargeTablesByDefault) {
  options_ = Options();
  options_.env = env_.get();
  options_.object_store = &faults_;
  options_.object_prefix = kPrefix;
  test::TurnOffAutomaticCompaction(&options_);
  Open();
  Fill(4000, 1000);
  ASSERT_OK(db_->FlushMemTable());
  Fill(4000, 1000, 2);
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(LiveTables(db_.get()), 1u);
  EXPECT_EQ(ScanAll(db_.get()), model_);

  options_.target_file_size = 2 << 20;
  Reopen();
  ASSERT_OK(db_->Put(test::NumberKey(0), "first"));
  ASSERT_OK(db_->Put(test::NumberKey(8000), "last"));
  model_[test::NumberKey(0)] = "first";
  model_[test::NumberKey(8000)] = "last";
  ASSERT_OK(db_->CompactAll());
  EXPECT_GE(LiveTables(db_.get()), 3u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(EngineObjectTest, DatabaseKeepsItsTablesWhereItWasCreated) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->Close());
  db_.reset();
  Options local = SmallOptions(env_.get());
  std::unique_ptr<StorageEngine> db;
  Status s = StorageEngine::Open(kDb, local, &db);
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find("object store"), std::string::npos) << s;

  ASSERT_OK(StorageEngine::Open("/local", local, &db));
  ASSERT_OK(db->Close());
  db.reset();
  Options moved = options_;
  s = StorageEngine::Open("/local", moved, &db);
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find("on the disk"), std::string::npos) << s;

  Open();
  EXPECT_EQ(Get("k"), "v");
}

TEST_F(EngineObjectTest, TwoDatabasesCannotShareAPrefix) {
  Open();
  Fill(300, 40);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  const Objects before = SaveObjects(store_.get());

  std::unique_ptr<StorageEngine> other;
  const Status s = StorageEngine::Open("/other", options_, &other);
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find("another database"), std::string::npos) << s;
  EXPECT_EQ(SaveObjects(store_.get()), before);  // nothing deleted

  // The other database works under a prefix of its own.
  Options own = options_;
  own.object_prefix = "q/";
  ASSERT_OK(StorageEngine::Open("/other", own, &other));
  ASSERT_OK(other->Put("x", "y"));
  ASSERT_OK(other->FlushMemTable());
  ASSERT_OK(other->Close());

  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// Tables under a prefix that no database owns are not taken, or deleted.
TEST_F(EngineObjectTest, NewDatabaseRefusesAPrefixWithTablesOfNobody) {
  const std::string stray = TableObjectKey(kPrefix, FileNumber(5));
  ASSERT_OK(store_->Put(stray, "not ours"));
  const Status s = TryOpen();
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find(stray), std::string::npos) << s;
  std::string contents;
  ASSERT_OK(store_->Get(stray, &contents));
  EXPECT_EQ(contents, "not ours");
  ASSERT_OK(store_->Delete(stray));
  Open();  // the database that was made then works
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  Reopen();
  EXPECT_EQ(Get("k"), "v");
}

TEST_F(EngineObjectTest, ObjectsCanMoveToAnotherPrefix) {
  Open();
  Fill(300, 40);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  for (const auto& [key, data] : SaveObjects(store_.get())) {
    ASSERT_OK(store_->Put("moved/" + key.substr(2), data));
    ASSERT_OK(store_->Delete(key));
  }
  options_.object_prefix = "moved/";
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(EngineObjectTest, MissingIdentityOrTableIsCorruption) {
  Open();
  Fill(300, 40);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  const Objects saved = SaveObjects(store_.get());

  ASSERT_OK(store_->Delete("p/IDENTITY"));
  Status s = TryOpen();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("p/IDENTITY"), std::string::npos) << s;
  EXPECT_EQ(SaveObjects(store_.get()).size(), saved.size() - 1);

  ASSERT_OK(store_->Put("p/IDENTITY", saved.at("p/IDENTITY")));
  const uint64_t table = *TableObjects(store_.get()).begin();
  ASSERT_OK(store_->Delete(TableObjectKey(kPrefix, FileNumber(table))));
  s = TryOpen();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(TableFileName("", FileNumber(table)).substr(1)),
            std::string::npos)
      << s;
}

TEST_F(EngineObjectTest, CompactionDeletesTheTablesItReplaces) {
  test::TurnOffAutomaticCompaction(&options_);
  Open();
  for (int round = 0; round < 4; ++round) {
    Fill(200, 40, round);
    ASSERT_OK(db_->FlushMemTable());
  }
  const std::set<uint64_t> inputs = TableObjects(store_.get());
  EXPECT_GE(inputs.size(), 4u);
  ASSERT_OK(db_->CompactAll());
  const std::set<uint64_t> outputs = TableObjects(store_.get());
  EXPECT_EQ(outputs.size(), LiveTables(db_.get()));
  for (uint64_t n : inputs) {
    EXPECT_EQ(outputs.count(n), 0u) << n;
  }
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(EngineObjectTest, OrphanTablesAreRemovedAtOpenAndTheirNumbersSkipped) {
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  // A table that a crashed flush uploaded and no manifest names.
  ASSERT_OK(store_->Put(TableObjectKey(kPrefix, FileNumber(999)), "orphan"));
  Open();
  EXPECT_EQ(TableObjects(store_.get()).count(999), 0u);
  Fill(50, 40, 2);
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_GT(*TableObjects(store_.get()).rbegin(), 999u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// --------------------------------------------------------------- Requests

class ObjectRequestTest : public EngineObjectTest {
 protected:
  ObjectRequestTest() {
    options_.write_buffer_size = 8 << 20;
    options_.block_size = 4096;
    options_.target_file_size = 8 << 20;
    test::TurnOffAutomaticCompaction(&options_);
  }

  uint64_t Reads() { return faults_.requests(ObjectOp::kRead); }

  // A database of many small Level-1 tables, closed.
  void MakeManyTables() {
    options_.target_file_size = 8 << 10;
    options_.level1_size = SIZE_MAX;  // by number in one level
    Open();
    Fill(3000, 100);
    ASSERT_OK(db_->FlushMemTable());
    Fill(3000, 100, 2);  // overlaps: one table alone would only move
    ASSERT_OK(db_->CompactAll());
    ASSERT_GT(LiveTables(db_.get()), 20u);
    ASSERT_OK(db_->Close());
    db_.reset();
  }
};

TEST_F(ObjectRequestTest, OpenReadsEachTableOnceAndClaimsThePrefixOnce) {
  Open();
  for (int round = 0; round < 3; ++round) {
    Fill(500, 100, round);
    ASSERT_OK(db_->FlushMemTable());
  }
  ASSERT_OK(db_->Close());
  db_.reset();
  faults_.ResetCounters();
  Open();
  // One read per table: its end, with the filter, the index and the footer.
  // Then the IDENTITY object, and two listings (Open's own and the one that
  // removes leftovers).
  EXPECT_EQ(faults_.requests(ObjectOp::kGetSize), 0u);
  EXPECT_EQ(Reads(), 3u + 1);
  EXPECT_EQ(faults_.requests(ObjectOp::kList), 2u);
  EXPECT_EQ(faults_.requests(ObjectOp::kWrite), 0u);
  EXPECT_EQ(faults_.requests(ObjectOp::kDelete), 0u);
}

TEST_F(ObjectRequestTest, LargeIndexIsReadWithTheRestOfTheEnd) {
  options_.block_size = 256;
  Open();
  Fill(10000, 100);  // an index of ~8000 entries
  ASSERT_OK(db_->FlushMemTable());
  Reopen();
  faults_.ResetCounters();
  Reopen();
  EXPECT_EQ(Reads(), 1u + 1);
  EXPECT_GT(faults_.bytes_read(), kMinTableTail);
  // An estimate that is too low, because the table was written with smaller
  // blocks than the options say: one read more.
  options_.block_size = 1 << 20;
  faults_.ResetCounters();
  Reopen();
  EXPECT_EQ(Reads(), 2u + 1);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(ObjectRequestTest, NewTablesAreNotReadBack) {
  std::mutex mu;
  std::set<std::string> read;
  faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kRead) {
      std::lock_guard<std::mutex> l(mu);
      read.insert(key);
    }
  });
  Open();
  Fill(500, 100);
  read.clear();
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_TRUE(read.empty());
  Fill(500, 100, 2);
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_TRUE(read.empty());
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(read.size(), 2u);  // the inputs
  const std::set<uint64_t> tables = TableObjects(store_.get());
  ASSERT_EQ(tables.size(), 1u);
  EXPECT_EQ(read.count(TableObjectKey(kPrefix, FileNumber(*tables.begin()))),
            0u);
  EXPECT_EQ(ScanAll(db_.get()), model_);

  // The tables that a replay of the WAL writes are not read either.
  Fill(100, 100, 3);
  ASSERT_OK(db_->Close());
  db_.reset();
  read.clear();
  Open();
  EXPECT_EQ(LiveTables(db_.get()), 2u);
  EXPECT_EQ(read, (std::set<std::string>{
                      "p/IDENTITY",
                      TableObjectKey(kPrefix, FileNumber(*tables.begin()))}));
  EXPECT_EQ(ScanAll(db_.get()), model_);
  faults_.SetHook(nullptr);
}

TEST_F(ObjectRequestTest, TablesAreOpenedInParallel) {
  ASSERT_NO_FATAL_FAILURE(MakeManyTables());
  std::mutex mu;
  std::condition_variable cv;
  int running = 0;
  int peak = 0;
  faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op != ObjectOp::kRead || !key.ends_with(".sst")) {
      return;
    }
    std::unique_lock<std::mutex> lock(mu);
    peak = std::max(peak, ++running);
    cv.notify_all();
    // The first requests wait for each other; one at a time would time out.
    cv.wait_for(lock, std::chrono::seconds(20), [&] { return peak >= 16; });
    --running;
  });
  faults_.ResetCounters();
  Open();
  faults_.SetHook(nullptr);
  EXPECT_EQ(peak, 16);
  EXPECT_EQ(Reads(), LiveTables(db_.get()) + 1);
  EXPECT_EQ(faults_.requests(ObjectOp::kGetSize), 0u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());
}

TEST_F(ObjectRequestTest, ErrorOfAParallelOpenIsTheFirstTables) {
  ASSERT_NO_FATAL_FAILURE(MakeManyTables());
  const std::set<uint64_t> tables = TableObjects(store_.get());
  const std::vector<uint64_t> numbers(tables.begin(), tables.end());
  const Objects saved = SaveObjects(store_.get());
  for (const size_t first : {size_t{0}, size_t{7}, numbers.size() - 2}) {
    for (size_t i = first; i < numbers.size(); ++i) {
      ASSERT_OK(
          store_->Delete(TableObjectKey(kPrefix, FileNumber(numbers[i]))));
    }
    for (int round = 0; round < 10; ++round) {
      const Status s = TryOpen();
      EXPECT_CORRUPTION(s);
      EXPECT_NE(
          s.message().find(TableObjectKey(kPrefix, FileNumber(numbers[first]))),
          std::string::npos)
          << s;
      EXPECT_EQ(db_, nullptr);
    }
    for (const auto& [key, data] : saved) {
      ASSERT_OK(store_->Put(key, data));
    }
  }
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(ObjectRequestTest, DamagedOrResizedTableIsCorruptionAtOpen) {
  Open();
  Fill(500, 100);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string key =
      TableObjectKey(kPrefix, FileNumber(*TableObjects(store_.get()).begin()));
  std::string data;
  ASSERT_OK(store_->Get(key, &data));
  auto flipped = [&](size_t from_end) {
    std::string bad = data;
    bad[bad.size() - from_end] ^= 1;
    return bad;
  };
  const std::vector<std::string> damaged = {
      data + "x",   data.substr(0, data.size() - 1),
      "",           data.substr(0, data.size() / 2),
      flipped(1),   flipped(30),  // the footer
      flipped(100),               // the index
  };
  for (size_t i = 0; i < damaged.size(); ++i) {
    ASSERT_OK(store_->Put(key, damaged[i]));
    const Status s = TryOpen();
    EXPECT_CORRUPTION(s) << i;
    EXPECT_NE(s.message().find(key.substr(key.rfind('/') + 1)),
              std::string::npos)
        << i << ": " << s;
  }
  ASSERT_OK(store_->Put(key, data));
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(ObjectRequestTest, LookupCostsAtMostOneReadAndAMissUsuallyNone) {
  Open();
  Fill(5000, 100);
  ASSERT_OK(db_->FlushMemTable());
  Reopen();  // an empty block cache
  faults_.ResetCounters();
  int n = 0;
  for (const auto& [key, value] : model_) {
    if (++n % 50 != 0) {
      continue;
    }
    const uint64_t before = Reads();
    ASSERT_EQ(Get(key), value);
    EXPECT_LE(Reads() - before, 1u) << key;
  }
  faults_.ResetCounters();
  for (int i = 0; i < 1000; ++i) {
    ASSERT_EQ(Get(test::NumberKey(i) + "-absent"), "NOT_FOUND");
  }
  EXPECT_LE(Reads(), 50u);  // the Bloom filter answers ~99%
}

TEST_F(ObjectRequestTest, ScanAndCompactionReadAheadInsteadOfBlockByBlock) {
  Open();
  Fill(20000, 100);  // ~2 MiB: ~500 blocks
  ASSERT_OK(db_->FlushMemTable());
  Reopen();
  faults_.ResetCounters();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  // 16 KiB doubling up to 1 MiB: about 8 reads for 2 MiB.
  EXPECT_LE(Reads(), 12u);
  EXPECT_GE(Reads(), 3u);

  Fill(20000, 100, 2);
  ASSERT_OK(db_->FlushMemTable());
  Reopen();
  faults_.ResetCounters();
  ASSERT_OK(db_->CompactAll());
  EXPECT_LE(Reads(), 30u);  // two inputs; the outputs are checked locally
  EXPECT_EQ(faults_.requests(ObjectOp::kWrite), LiveTables(db_.get()));
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// ----------------------------------------------------- Failures and crashes

// Fail each request to the store in a workload, with the answer of a failed
// write or delete dropped or lost (the request took effect). Every operation
// returns OK or the I/O error; the next Open succeeds with the acknowledged
// writes, plus at most the write that failed, and no table is left that the
// database does not use.
class ObjectFaultTest : public ::testing::TestWithParam<bool> {};

INSTANTIATE_TEST_SUITE_P(Answers, ObjectFaultTest, ::testing::Bool(),
                         [](const auto& param) {
                           return param.param ? "Lost" : "Dropped";
                         });

TEST_P(ObjectFaultTest, EveryFailedRequestKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(70);
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 20000u);
    auto env = NewMemEnv();
    auto store = NewMemObjectStore();
    FaultInjectionObjectStore faults(store.get());
    Options options = ObjectOptions(env.get(), &faults);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    faults.SetLoseAnswers(GetParam());
    faults.FailNthCall(k);
    KVMap acked;
    std::optional<WorkOp> in_flight;
    for (const auto& op : ops) {
      const Status s = Execute(db.get(), op);
      if (s.ok()) {
        ApplyOp(&acked, op);
        in_flight.reset();
      } else {
        ASSERT_IO_ERROR(s) << "request " << k << ": " << s.to_string();
        if (!in_flight && test::IsWrite(op)) {
          in_flight = op;
        }
      }
    }
    const Status close_status = db->Close();
    db.reset();
    const bool injected = faults.fault_injected();
    faults.ClearFaults();
    if (!injected) {
      ASSERT_OK(close_status);
    }

    test::TurnOffAutomaticCompaction(&options);
    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "request " << k;
    const KVMap state = ScanAll(db.get());
    KVMap with_in_flight = acked;
    if (in_flight) {
      ApplyOp(&with_in_flight, *in_flight);
    }
    ASSERT_TRUE(state == acked || state == with_in_flight) << "request " << k;
    ASSERT_OK(db->CheckInvariants()) << "request " << k;
    EXPECT_EQ(TableObjects(store.get()).size(), LiveTables(db.get()))
        << "request " << k;
    ASSERT_OK(db->Close());
    for (const auto& name : test::ListDir(env.get(), kDb)) {
      EXPECT_EQ(name.find(".tmp"), std::string::npos) << "request " << k;
    }
    if (!injected) {
      break;
    }
  }
  EXPECT_GT(k, 40u);
}

// Fail each request of an Open that replays and flushes several MemTables:
// Open fails or succeeds, and the next Open succeeds with every write.
TEST_P(ObjectFaultTest, EveryFailedRequestDuringRecoveryIsHarmless) {
  test::FileImage files;
  Objects objects;
  KVMap model;
  {
    auto env = NewMemEnv();
    auto store = NewMemObjectStore();
    Options options = ObjectOptions(env.get(), store.get());
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    for (int i = 0; i < 100; ++i) {  // some in tables
      model[test::NumberKey(i)] = std::string(40, 'a');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
    ASSERT_OK(db->Close());
    db.reset();
    options.write_buffer_size = 1 << 20;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    for (int i = 50; i < 200; ++i) {  // the rest in the WAL
      model[test::NumberKey(i)] = std::string(40, 'b');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
    ASSERT_OK(db->Close());
    files = test::SaveFiles(env.get(), kDb);
    objects = SaveObjects(store.get());
  }
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 20000u);
    auto env = NewMemEnv();
    test::LoadFiles(env.get(), kDb, files);
    auto store = LoadObjects(objects);
    FaultInjectionObjectStore faults(store.get());
    Options options = ObjectOptions(env.get(), &faults);
    test::TurnOffAutomaticCompaction(&options);
    faults.SetLoseAnswers(GetParam());
    faults.FailNthCall(k);
    std::unique_ptr<StorageEngine> db;
    const Status s = StorageEngine::Open(kDb, options, &db);
    const bool injected = faults.fault_injected();
    faults.ClearFaults();
    if (s.ok()) {
      EXPECT_EQ(ScanAll(db.get()), model) << "request " << k;
      db->Close().IgnoreError();
      db.reset();
    }
    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "request " << k;
    ASSERT_EQ(ScanAll(db.get()), model) << "request " << k;
    ASSERT_OK(db->CheckInvariants()) << "request " << k;
    EXPECT_EQ(TableObjects(store.get()).size(), LiveTables(db.get()))
        << "request " << k;
    ASSERT_OK(db->Close());
    if (!injected) {
      ASSERT_OK(s);
      break;
    }
  }
  EXPECT_GT(k, 25u);
}

// The first Open of a new database fails at each request: a later Open
// completes the creation, also after a claim whose answer was lost.
TEST_P(ObjectFaultTest, FailedCreationIsCompletedByTheNextOpen) {
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 100u);
    auto env = NewMemEnv();
    auto store = NewMemObjectStore();
    FaultInjectionObjectStore faults(store.get());
    const Options options = ObjectOptions(env.get(), &faults);
    faults.SetLoseAnswers(GetParam());
    faults.FailNthCall(k);
    std::unique_ptr<StorageEngine> db;
    const Status s = StorageEngine::Open(kDb, options, &db);
    const bool injected = faults.fault_injected();
    faults.ClearFaults();
    db.reset();
    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "request " << k;
    ASSERT_OK(db->Put("k", "v"));
    ASSERT_OK(db->FlushMemTable());
    ASSERT_OK(db->Close());
    if (!injected) {
      ASSERT_OK(s);
      break;
    }
  }
  // The identity read, the listing of the tables, the identity write, and
  // two listings of Open.
  EXPECT_GE(k, 6u);
}

// A power cut before each mutating call on the local disk; the objects that
// exist at that moment survive it. Recovery returns exactly the
// acknowledged writes (plus at most the one in flight) and keeps only the
// tables that the database uses.
TEST(ObjectCrashTest, EveryCrashPointKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(60);
  uint64_t n = 1;
  for (;; ++n) {
    ASSERT_LT(n, 50000u);
    auto base = NewMemEnv();
    auto store = NewMemObjectStore();
    test::PowerCutEnv env(base.get(), test::Unsynced::kPrefix, /*seed=*/n);
    std::optional<Objects> objects_at_cut;
    env.SetCrashHook([&] { objects_at_cut = SaveObjects(store.get()); });
    env.SetCrashPoint(n);
    Options options = ObjectOptions(&env, store.get());
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    size_t acked = 0;
    for (size_t i = 0; i < ops.size(); ++i) {
      ASSERT_OK(Execute(db.get(), ops[i]));
      if (env.mutating_ops() < n) {
        acked = i + 1;
      }
    }
    ASSERT_OK(db->Close());
    db.reset();
    const auto image = env.crash_image();
    if (!image) {
      break;
    }
    ASSERT_TRUE(objects_at_cut.has_value());

    auto recovered_env = NewMemEnv();
    ASSERT_OK(test::PowerCutEnv::Restore(*image, recovered_env.get()));
    auto recovered_store = LoadObjects(*objects_at_cut);
    Options recover = ObjectOptions(recovered_env.get(), recovered_store.get());
    test::TurnOffAutomaticCompaction(&recover);
    // A cut before the database existed leaves none: Open creates one.
    const Status s = StorageEngine::Open(kDb, recover, &db);
    ASSERT_OK(s) << "crash point " << n;
    const KVMap state = ScanAll(db.get());
    const KVMap before = ModelAfter(ops, acked);
    const KVMap after = ModelAfter(ops, acked + 1);
    ASSERT_TRUE(state == before || state == after)
        << "crash point " << n << ", " << acked << " ops acknowledged";
    ASSERT_OK(db->CheckInvariants()) << "crash point " << n;
    EXPECT_EQ(TableObjects(recovered_store.get()).size(), LiveTables(db.get()))
        << "crash point " << n;
    ASSERT_OK(db->Close());
  }
  EXPECT_GT(n, 300u);
}

}  // namespace
}  // namespace lsm
