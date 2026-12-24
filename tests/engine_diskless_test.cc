// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A diskless database (an empty path with Options::object_store;
// docs/OBJECT_STORE.md, phase 4): everything is an object, the WAL is
// uploaded in groups, and Open takes the database over from the writer
// before it, which from then on fails with Fenced, and none of whose later
// writes is applied. Also what survives a failed request or a crash of the
// process.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "crash_workload.h"
#include "db/filename.h"
#include "db/object_log.h"
#include "db/table_store.h"
#include "db/version_edit.h"
#include "engine_fixtures.h"
#include "fault_env.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"
#include "util/random.h"
#include "wal/log_format.h"

namespace lsm {
namespace {

using test::ApplyOp;
using test::CrashWorkload;
using test::Execute;
using test::FaultInjectionObjectStore;
using test::GetString;
using test::KVMap;
using test::LoadObjects;
using test::ModelAfter;
using test::ObjectOp;
using test::Objects;
using test::SaveObjects;
using test::ScanAll;
using test::WorkOp;

constexpr const char* kPrefix = "p/";

Options DisklessOptions(Env* env, ObjectStore* store) {
  Options options = test::SmallOptions(env);
  options.object_store = store;
  options.object_prefix = kPrefix;
  options.wal_upload_interval_ms = 0;
  options.object_gc_delay_ms = 0;  // garbage goes at once (8.1 tests delays)
  return options;
}

Status OpenDiskless(const Options& options,
                    std::unique_ptr<StorageEngine>* db) {
  return StorageEngine::Open("", options, db);
}

// The numbers of the objects in dir (ManifestObjectDir or WalObjectDir).
std::vector<uint64_t> LogObjects(ObjectStore* store, const std::string& dir) {
  std::vector<uint64_t> numbers;
  EXPECT_OK(ListLogObjects(*store, dir, 0, &numbers));
  return numbers;
}

std::set<uint64_t> TableObjects(ObjectStore* store) {
  std::vector<ObjectInfo> list;
  EXPECT_OK(store->List(std::string(kPrefix) + "sst/", "", &list));
  std::set<uint64_t> numbers;
  for (const auto& o : list) {
    FileNumber number;
    FileType type;
    EXPECT_TRUE(ParseFileName(o.key.substr(std::string(kPrefix).size() + 4),
                              &number, &type))
        << o.key;
    numbers.insert(number.value);
  }
  return numbers;
}

size_t LiveTables(StorageEngine* db) {
  return test::LiveTables(db->GetStats());
}

// The state that the newest manifest records.
VersionEdit NewestManifest(ObjectStore* store) {
  const auto numbers = LogObjects(store, ManifestObjectDir(kPrefix));
  VersionEdit edit;
  if (numbers.empty()) {
    ADD_FAILURE() << "no manifest";
    return edit;
  }
  std::string data;
  EXPECT_OK(store->Get(ManifestObjectKey(kPrefix, numbers.back()), &data));
  EXPECT_OK(DecodeManifestObject(data, &edit));
  return edit;
}

// Whether WAL object id holds no writes, as a fence.
bool IsFence(ObjectStore* store, uint64_t id) {
  std::string data;
  EXPECT_OK(store->Get(WalObjectKey(kPrefix, id), &data));
  WalObject object;
  EXPECT_OK(DecodeWalObject(data, &object));
  return object.log == EmptyLog();
}

// The WAL objects with writes, oldest first. By their sizes: the garbage
// thread may delete one after the listing.
std::vector<uint64_t> WalDataObjects(ObjectStore* store) {
  std::vector<uint64_t> ids;
  std::vector<uint64_t> sizes;
  EXPECT_OK(ListLogObjects(*store, WalObjectDir(kPrefix), 0, &ids, &sizes));
  std::vector<uint64_t> with_writes;
  for (size_t i = 0; i < ids.size(); ++i) {
    if (sizes[i] != FenceSize()) {
      with_writes.push_back(ids[i]);
    }
  }
  return with_writes;
}

bool IsWalWrite(ObjectOp op, const std::string& key) {
  return op == ObjectOp::kWrite && key.starts_with(WalObjectDir(kPrefix));
}

// Holds every write of an object whose key starts with `start` until Open(),
// e.g. to keep a flush from finishing. Shared: a thread of the engine may
// still be in the hook when the test lets go.
class WriteGate {
 public:
  WriteGate(FaultInjectionObjectStore* store, const std::string& start) {
    store->SetHook(
        [state = state_, start](ObjectOp op, const std::string& key) {
          if (op != ObjectOp::kWrite || !key.starts_with(start)) {
            return;
          }
          std::unique_lock<std::mutex> lock(state->mu);
          state->held = true;
          state->cv.notify_all();
          state->cv.wait(lock, [&] { return state->open; });
        });
  }
  ~WriteGate() { Open(); }

  // Waits until a write is held; false after 30 seconds.
  bool WaitUntilHeld() {
    std::unique_lock<std::mutex> lock(state_->mu);
    return state_->cv.wait_for(lock, std::chrono::seconds(30),
                               [this] { return state_->held; });
  }
  void Open() {
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      state_->open = true;
    }
    state_->cv.notify_all();
  }

 private:
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool held = false;
    bool open = false;
  };
  const std::shared_ptr<State> state_ = std::make_shared<State>();
};

class DisklessTest : public ::testing::Test {
 protected:
  DisklessTest()
      : base_env_(NewMemEnv()),
        env_(base_env_.get()),
        store_(NewMemObjectStore()),
        faults_(store_.get()),
        options_(DisklessOptions(&env_, &faults_)) {}

  void Open() {
    db_.reset();
    ASSERT_OK(OpenDiskless(options_, &db_));
  }
  void Reopen() {
    if (db_) {
      ASSERT_OK(db_->Close());
    }
    Open();
  }
  std::string Get(std::string_view key) { return GetString(db_.get(), key); }
  // A flush writes one table, and a compaction too.
  void OneTablePerFlush() {
    options_.write_buffer_size = 1 << 20;
    options_.target_file_size = 1 << 20;
  }

  // A write into the key range of what Fill wrote: a compaction merges the
  // table that holds it with theirs, instead of moving theirs into Level 1
  // as they are.
  void Overlap() {
    ASSERT_OK(db_->Put(test::NumberKey(200), "overlap"));
    model_[test::NumberKey(200)] = "overlap";
  }
  // n writes of values of value_size bytes, recorded in model_.
  void Fill(int n, size_t value_size, uint64_t seed = 1) {
    Random rnd(seed);
    for (int i = 0; i < n; ++i) {
      const std::string key = test::NumberKey(rnd.Uniform(n * 2));
      const std::string value = test::RandomString(&rnd, value_size);
      ASSERT_OK(db_->Put(key, value));
      model_[key] = value;
    }
  }

  std::unique_ptr<Env> base_env_;
  test::FaultInjectionEnv env_;  // counts the calls, of which there are none
  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore faults_;
  Options options_;
  std::unique_ptr<StorageEngine> db_;
  KVMap model_;
};

// ------------------------------------------------------------ The basics

TEST_F(DisklessTest, EverythingIsAnObjectAndNoFileIsTouched) {
  test::TurnOffAutomaticCompaction(&options_);  // counts below are stable
  Open();
  Fill(300, 40);
  ASSERT_OK(db_->CompactAll());
  Fill(40, 40, 2);
  ASSERT_OK(db_->Close());
  EXPECT_EQ(env_.calls(), 0u);

  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("", "", &list));
  for (const auto& o : list) {
    const std::string name = o.key.substr(std::string(kPrefix).size());
    EXPECT_TRUE(o.key.starts_with(kPrefix) &&
                (name == "IDENTITY" || name.starts_with("manifest/") ||
                 name.starts_with("wal/") || name.starts_with("sst/")))
        << o.key;
  }
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());
  EXPECT_EQ(TableObjects(store_.get()).size(), LiveTables(db_.get()));
  ASSERT_OK(db_->Close());
  EXPECT_EQ(env_.calls(), 0u);
}

TEST_F(DisklessTest, OptionsAreChecked) {
  std::unique_ptr<StorageEngine> db;
  Options options = options_;
  options.object_store = nullptr;
  options.object_prefix.clear();
  EXPECT_INVALID_ARGUMENT(OpenDiskless(options, &db));  // no path, no store
  for (const int bad : {-1, kMaxWalUploadIntervalMs + 1}) {
    options = options_;
    options.wal_upload_interval_ms = bad;
    EXPECT_INVALID_ARGUMENT(OpenDiskless(options, &db)) << bad;
  }
  for (const int bad : {-1, kMaxObjectGcDelayMs + 1}) {
    options = options_;
    options.object_gc_delay_ms = bad;
    EXPECT_INVALID_ARGUMENT(OpenDiskless(options, &db)) << bad;
  }
  options = options_;
  options.create_if_missing = false;
  EXPECT_INVALID_ARGUMENT(OpenDiskless(options, &db));
  EXPECT_TRUE(LogObjects(store_.get(), ManifestObjectDir(kPrefix)).empty());

  options = options_;
  options.wal_upload_interval_ms = kMaxWalUploadIntervalMs;
  ASSERT_OK(OpenDiskless(options, &db));
  ASSERT_OK(db->Close());
  options.error_if_exists = true;
  EXPECT_INVALID_ARGUMENT(OpenDiskless(options, &db));
}

TEST_F(DisklessTest, ADatabaseKeepsItsDirectoryOrStaysWithout) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  // A directory for the prefix of a diskless database.
  std::unique_ptr<StorageEngine> db;
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open(test::kDb, options_, &db));

  // No directory for the prefix of a database that has one.
  Options local = options_;
  local.object_prefix = "q/";
  ASSERT_OK(StorageEngine::Open("/other", local, &db));
  ASSERT_OK(db->Put("k", "v"));
  ASSERT_OK(db->FlushMemTable());
  ASSERT_OK(db->Close());
  db.reset();
  EXPECT_INVALID_ARGUMENT(OpenDiskless(local, &db));

  Open();
  EXPECT_EQ(Get("k"), "v");
}

class DisklessSyncTest : public DisklessTest,
                         public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(SyncWal, DisklessSyncTest, ::testing::Bool(),
                         [](const auto& param) {
                           return param.param ? "On" : "Off";
                         });

TEST_P(DisklessSyncTest, EveryWriteSurvivesReopen) {
  options_.sync_wal = GetParam();
  Open();
  const auto ops = CrashWorkload(300);
  for (size_t i = 0; i < ops.size(); ++i) {
    ASSERT_OK(Execute(db_.get(), ops[i]));
    ApplyOp(&model_, ops[i]);
    if (i % 70 == 69) {
      Reopen();
      ASSERT_EQ(ScanAll(db_.get()), model_) << "after op " << i;
    }
  }
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());
}

TEST_F(DisklessTest, ObsoleteObjectsAreDeletedButFencesStay) {
  test::TurnOffAutomaticCompaction(&options_);
  constexpr int kOpens = 5;
  for (int i = 0; i < kOpens; ++i) {
    Reopen();
    Fill(100, 40, static_cast<uint64_t>(i) + 1);
  }
  ASSERT_OK(db_->Close());
  db_.reset();

  EXPECT_EQ(LogObjects(store_.get(), ManifestObjectDir(kPrefix)).size(), 1u);
  const VersionEdit manifest = NewestManifest(store_.get());
  ASSERT_TRUE(manifest.wal_start.has_value());
  size_t fences = 0;
  for (const uint64_t id : LogObjects(store_.get(), WalObjectDir(kPrefix))) {
    if (IsFence(store_.get(), id)) {
      ++fences;
    } else {
      EXPECT_GE(id, *manifest.wal_start) << "WAL object " << id;
    }
  }
  EXPECT_EQ(fences, static_cast<size_t>(kOpens));  // one for each Open
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  EXPECT_EQ(TableObjects(store_.get()).size(), LiveTables(db_.get()));
}

// ------------------------------------------------------------ Garbage

// Waits up to ten seconds for what the garbage thread does.
bool Eventually(const std::function<bool()>& done) {
  for (int i = 0; i < 1000 && !done(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

TEST_F(DisklessTest, GarbageWaitsForTheDelayAndEveryManifestRecordsIt) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  options_.object_gc_delay_ms = kMaxObjectGcDelayMs;
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  Fill(200, 40, 2);
  const uint64_t before = WallClockMs();
  ASSERT_OK(db_->CompactAll());
  const uint64_t after = WallClockMs();
  const std::set<uint64_t> tables = TableObjects(store_.get());
  EXPECT_EQ(tables.size(), LiveTables(db_.get()) + 2);  // the two inputs
  const auto manifests = LogObjects(store_.get(), ManifestObjectDir(kPrefix));
  EXPECT_GE(manifests.size(), 4u);  // claim, replay, flushes, compaction

  // The newest manifest names all of it, each with the time it became
  // garbage.
  const VersionEdit state = NewestManifest(store_.get());
  std::set<uint64_t> live;
  for (const auto& [level, meta] : state.new_files) {
    live.insert(meta.number.value);
  }
  std::set<uint64_t> garbage_tables;
  std::set<uint64_t> garbage_manifests;
  std::vector<GarbageEntry> wal_ranges;
  for (const GarbageEntry& entry : state.garbage) {
    EXPECT_LE(entry.since_ms, after);
    switch (entry.kind) {
      case GarbageKind::kTable:
        garbage_tables.insert(entry.first);
        EXPECT_GE(entry.since_ms, before);  // dropped by the compaction
        break;
      case GarbageKind::kManifest:
        garbage_manifests.insert(entry.first);
        break;
      case GarbageKind::kWal:
        wal_ranges.push_back(entry);
        EXPECT_LT(entry.last, *state.wal_start);
        break;
    }
  }
  for (const uint64_t table : tables) {
    EXPECT_EQ(live.count(table) + garbage_tables.count(table), 1u) << table;
  }
  EXPECT_EQ(garbage_manifests,
            std::set<uint64_t>(manifests.begin(), manifests.end() - 1));
  for (const uint64_t id : LogObjects(store_.get(), WalObjectDir(kPrefix))) {
    if (id < *state.wal_start && !IsFence(store_.get(), id)) {
      EXPECT_TRUE(std::any_of(
          wal_ranges.begin(), wal_ranges.end(),
          [id](const auto& e) { return e.first <= id && id <= e.last; }))
          << "WAL object " << id;
    }
  }

  ASSERT_OK(db_->Close());  // none is due: Close deletes nothing
  EXPECT_EQ(TableObjects(store_.get()), tables);
  options_.object_gc_delay_ms = 0;
  Open();  // a later writer deletes what is due
  EXPECT_EQ(TableObjects(store_.get()).size(), LiveTables(db_.get()));
  EXPECT_EQ(LogObjects(store_.get(), ManifestObjectDir(kPrefix)).size(), 1u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// The delay counts from the time that the manifest records, not from the
// next Open.
TEST_F(DisklessTest, LaterOpenDeletesGarbageWhoseDelayHasPassed) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  options_.object_gc_delay_ms = 1000;
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  Overlap();
  ASSERT_OK(db_->CompactAll());  // the two tables of the flushes are garbage
  ASSERT_OK(db_->Close());       // before it is due
  ASSERT_EQ(TableObjects(store_.get()).size(), 3u);

  uint64_t due = 0;
  for (const GarbageEntry& entry : NewestManifest(store_.get()).garbage) {
    due = std::max(due, entry.since_ms + 1000);
  }
  while (WallClockMs() <= due) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  Open();
  EXPECT_EQ(TableObjects(store_.get()).size(), 1u);
  // The last of the first session, which this Open made garbage, and the
  // two of this Open.
  EXPECT_EQ(LogObjects(store_.get(), ManifestObjectDir(kPrefix)).size(), 3u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// The clock of the writer before was ahead, or the clock stepped back since:
// garbage from the future counts from the moment a writer finds it.
TEST_F(DisklessTest, GarbageFromTheFutureWaitsNoLongerThanTheDelay) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  options_.object_gc_delay_ms = kMaxObjectGcDelayMs;
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  Overlap();
  ASSERT_OK(db_->CompactAll());  // the two tables of the flushes are garbage
  ASSERT_OK(db_->Close());
  db_.reset();
  ASSERT_EQ(TableObjects(store_.get()).size(), 3u);
  VersionEdit state = NewestManifest(store_.get());
  ASSERT_FALSE(state.garbage.empty());
  for (GarbageEntry& entry : state.garbage) {
    entry.since_ms = UINT64_MAX;
  }
  const uint64_t last =
      LogObjects(store_.get(), ManifestObjectDir(kPrefix)).back();
  ASSERT_OK(CreateObject(*store_, ManifestObjectKey(kPrefix, last + 1),
                         EncodeManifestObject(state), nullptr));

  // Without a delay it goes at once.
  auto copy = LoadObjects(SaveObjects(store_.get()));
  Options at_once = options_;
  at_once.object_store = copy.get();
  at_once.object_gc_delay_ms = 0;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(OpenDiskless(at_once, &db));
  EXPECT_EQ(TableObjects(copy.get()).size(), 1u);
  EXPECT_EQ(ScanAll(db.get()), model_);
  ASSERT_OK(db->Close());

  // With one it waits, from now on (give or take an hour: the clock of this
  // machine may step as well).
  constexpr uint64_t kHour = 3600 * 1000;
  const uint64_t before = WallClockMs();
  Open();
  EXPECT_EQ(TableObjects(store_.get()).size(), 3u);
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());  // its manifest records the new time
  size_t tables = 0;
  for (const GarbageEntry& entry : NewestManifest(store_.get()).garbage) {
    if (entry.kind == GarbageKind::kTable) {
      ++tables;
      EXPECT_GT(entry.since_ms, before - kHour);
      EXPECT_LT(entry.since_ms, before + kHour);
    }
  }
  EXPECT_EQ(tables, 2u);
}

TEST_F(DisklessTest, TableThatAReadUsesIsKeptUntilTheReadEnds) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  const std::set<uint64_t> flushed = TableObjects(store_.get());
  ASSERT_EQ(flushed.size(), 1u);
  const uint64_t table = *flushed.begin();
  Overlap();
  auto it = db_->NewIterator();  // pins the table of the flush
  ASSERT_OK(db_->CompactAll());  // which a new one replaces
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(TableObjects(store_.get()).count(table), 1u);
  KVMap seen;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    seen[std::string(it->key())] = std::string(it->value());
  }
  ASSERT_OK(it->status());
  EXPECT_EQ(seen, model_);
  it.reset();
  EXPECT_TRUE(
      Eventually([&] { return TableObjects(store_.get()).count(table) == 0; }));
  EXPECT_EQ(TableObjects(store_.get()).size(), LiveTables(db_.get()));
}

// After a manifest whose check for a newer writer failed, its garbage waits:
// had another writer taken the database over, that one could use it. A
// later check that passes vouches for every manifest before it.
TEST_F(DisklessTest, GarbageOfAManifestNotCheckedYetWaitsForACheck) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  const uint64_t table = *TableObjects(store_.get()).begin();
  Overlap();
  faults_.SetFailing(ObjectOp::kList, true);
  ASSERT_OK(db_->CompactAll());  // its check fails, the compaction does not
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(TableObjects(store_.get()).count(table), 1u);
  faults_.SetFailing(ObjectOp::kList, false);
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());  // its check passes
  EXPECT_TRUE(
      Eventually([&] { return TableObjects(store_.get()).count(table) == 0; }));
}

// The listing of a compaction vouches for the manifests before it, not for one
// that a flush writes while the compaction lists: the garbage of that one
// waits for a check of its own.
TEST_F(DisklessTest, GarbageOfAManifestWrittenDuringACheckWaits) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool armed = false;
    bool listed = false;
    bool go_on = false;
  };
  // Shared: the threads of the engine list until the fixture closes it.
  const auto gate = std::make_shared<Gate>();
  faults_.SetAfterList([gate](const std::string& prefix) {
    std::unique_lock<std::mutex> lock(gate->mu);
    if (!gate->armed || prefix != ManifestObjectDir(kPrefix)) {
      return;
    }
    gate->armed = false;
    gate->listed = true;
    gate->cv.notify_all();
    gate->cv.wait(lock, [&] { return gate->go_on; });
  });
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  Overlap();
  ASSERT_OK(db_->FlushMemTable());
  {
    std::lock_guard<std::mutex> lock(gate->mu);
    gate->armed = true;
  }
  std::thread compactor([&] { EXPECT_OK(db_->CompactAll()); });
  {
    std::unique_lock<std::mutex> lock(gate->mu);
    EXPECT_TRUE(gate->cv.wait_for(lock, std::chrono::seconds(30),
                                  [&] { return gate->listed; }));
  }
  const uint64_t manifest =
      LogObjects(store_.get(), ManifestObjectDir(kPrefix)).back();
  faults_.SetFailing(ObjectOp::kList, true);
  EXPECT_OK(db_->Put("a", "1"));
  EXPECT_OK(db_->FlushMemTable());  // the next manifest; its check fails
  {
    std::lock_guard<std::mutex> lock(gate->mu);
    gate->go_on = true;
  }
  gate->cv.notify_all();
  compactor.join();
  const auto exists = [&] {
    const auto numbers = LogObjects(store_.get(), ManifestObjectDir(kPrefix));
    return std::count(numbers.begin(), numbers.end(), manifest) > 0;
  };
  EXPECT_EQ(LogObjects(store_.get(), ManifestObjectDir(kPrefix)).back(),
            manifest + 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_TRUE(exists());
  faults_.SetFailing(ObjectOp::kList, false);
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->FlushMemTable());  // its check passes
  EXPECT_TRUE(Eventually([&] { return !exists(); }));
}

TEST_F(DisklessTest, FailedDeletionIsTriedAgain) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  const uint64_t table = *TableObjects(store_.get()).begin();
  Overlap();
  faults_.SetFailing(ObjectOp::kDelete, true);
  ASSERT_OK(db_->CompactAll());
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(TableObjects(store_.get()).count(table), 1u);
  faults_.SetFailing(ObjectOp::kDelete, false);
  EXPECT_TRUE(
      Eventually([&] { return TableObjects(store_.get()).count(table) == 0; }));
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// All that is due goes in one call of the store, and an object that cannot
// be deleted keeps no other one.
TEST_F(DisklessTest, GarbageIsDeletedTogether) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  options_.object_gc_delay_ms = 3600000;
  Open();
  constexpr int kFlushes = 6;
  for (int i = 0; i < kFlushes; ++i) {
    Fill(100, 40, static_cast<uint64_t>(i) + 1);
    ASSERT_OK(db_->FlushMemTable());
  }
  const std::set<uint64_t> tables = TableObjects(store_.get());
  ASSERT_EQ(tables.size(), static_cast<size_t>(kFlushes));
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(faults_.requests(ObjectOp::kDelete), 0u);
  ASSERT_OK(db_->Close());
  const size_t before = SaveObjects(store_.get()).size();

  const uint64_t stuck = *tables.begin();
  const auto old_tables = [&] {
    std::set<uint64_t> left;
    for (const uint64_t table : TableObjects(store_.get())) {
      if (tables.count(table) > 0) {
        left.insert(table);
      }
    }
    return left;
  };
  faults_.SetUndeletable(TableObjectKey(kPrefix, FileNumber(stuck)));
  faults_.ResetCounters();
  options_.object_gc_delay_ms = 0;
  Open();
  EXPECT_TRUE(
      Eventually([&] { return old_tables() == std::set<uint64_t>{stuck}; }));
  // The tables, and a manifest and WAL objects for each flush: one request
  // for what the first session left, one for the manifest before this one,
  // and a retry of the stuck table a second later.
  EXPECT_GE(before - SaveObjects(store_.get()).size(),
            static_cast<size_t>(2 * kFlushes));
  EXPECT_LE(faults_.requests(ObjectOp::kDelete), 4u);
  EXPECT_EQ(ScanAll(db_.get()), model_);

  faults_.SetUndeletable("");
  EXPECT_TRUE(Eventually([&] { return old_tables().empty(); }));
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

// The WAL objects of a flush go once its manifest is in, with no further
// write.
TEST_F(DisklessTest, WalObjectsGoOnceTheirFlushIsRecorded) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Sync());
  EXPECT_EQ(WalDataObjects(store_.get()).size(), 1u);
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_TRUE(Eventually([&] { return WalDataObjects(store_.get()).empty(); }));
}

// A flush may be recorded before the WAL object of its writes is uploaded.
// That object is garbage before it exists, and goes once it does.
TEST_F(DisklessTest, WalObjectUploadedAfterItsFlushIsDeletedToo) {
  Open();
  WriteGate gate(&faults_, WalObjectDir(kPrefix));
  ASSERT_OK(db_->Put("a", "1"));
  EXPECT_TRUE(gate.WaitUntilHeld());
  EXPECT_OK(db_->FlushMemTable());
  // The garbage thread looks for the object meanwhile, and finds none.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_TRUE(WalDataObjects(store_.get()).empty());
  gate.Open();
  ASSERT_OK(db_->Close());  // after the upload
  EXPECT_TRUE(WalDataObjects(store_.get()).empty());
  Open();
  EXPECT_EQ(Get("a"), "1");
}

// The same when nobody knows whether that upload took effect: its answer is
// lost, and the object cannot be read back. No later group is uploaded, so
// the object goes without waiting for the next Open.
TEST_F(DisklessTest, WalObjectWithALostAnswerIsDeletedAfterItsFlushToo) {
  Open();
  WriteGate gate(&faults_, WalObjectDir(kPrefix));
  ASSERT_OK(db_->Put("a", "1"));
  EXPECT_TRUE(gate.WaitUntilHeld());
  EXPECT_OK(db_->FlushMemTable());
  faults_.SetLoseAnswers(true);
  faults_.SetFailing(ObjectOp::kWrite, true);
  faults_.SetFailing(ObjectOp::kRead, true);
  gate.Open();
  EXPECT_IO_ERROR(db_->Sync());  // the upload has ended
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!WalDataObjects(store_.get()).empty() &&
         std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_TRUE(WalDataObjects(store_.get()).empty());
  faults_.ClearFaults();
  db_->Close().IgnoreError();
  Open();
  EXPECT_EQ(Get("a"), "1");
}

// The database is another writer's: this one deletes nothing any more, also
// not the garbage that it had confirmed.
TEST_F(DisklessTest, FencedWriterDeletesNothing) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  options_.object_gc_delay_ms = 1500;
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  Overlap();
  ASSERT_OK(db_->CompactAll());  // the two tables of the flushes are garbage
  Options options = options_;
  options.object_store = store_.get();
  options.object_gc_delay_ms = kMaxObjectGcDelayMs;
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options, &next));
  ASSERT_OK(db_->Put("late", "1"));
  EXPECT_FENCED(db_->Sync());
  faults_.ResetCounters();
  const std::set<uint64_t> tables = TableObjects(store_.get());
  std::this_thread::sleep_for(std::chrono::milliseconds(1700));
  EXPECT_FENCED(db_->Close());
  EXPECT_EQ(faults_.requests(ObjectOp::kDelete), 0u);
  EXPECT_EQ(TableObjects(store_.get()), tables);
  EXPECT_EQ(ScanAll(next.get()), model_);
}

// The numbers of manifests, tables and WAL objects are apart: garbage of one
// kind says nothing about an object of another with the same number.
TEST_F(DisklessTest, GarbageOfAnotherKindWithTheSameNumberHidesNothing) {
  test::TurnOffAutomaticCompaction(&options_);
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const uint64_t manifest =
      LogObjects(store_.get(), ManifestObjectDir(kPrefix)).back() + 1;
  constexpr uint64_t kLeftover = 900;  // a table that no manifest names
  ASSERT_OK(
      store_->Put(TableObjectKey(kPrefix, FileNumber(kLeftover)), "table"));
  VersionEdit state = NewestManifest(store_.get());
  state.garbage.push_back(
      GarbageEntry{GarbageKind::kTable, manifest, manifest, 0});
  state.garbage.push_back(
      GarbageEntry{GarbageKind::kManifest, kLeftover, kLeftover, 0});
  ASSERT_OK(CreateObject(*store_, ManifestObjectKey(kPrefix, manifest),
                         EncodeManifestObject(state), nullptr));
  Open();
  EXPECT_EQ(Get("a"), "1");
  ASSERT_OK(db_->Close());
  EXPECT_EQ(TableObjects(store_.get()).count(kLeftover), 0u);
  const auto left = LogObjects(store_.get(), ManifestObjectDir(kPrefix));
  EXPECT_EQ(std::count(left.begin(), left.end(), manifest), 0);
}

// A list of garbage that names what the state uses (damaged, or written by
// a faulty writer) deletes none of it.
TEST_F(DisklessTest, GarbageThatNamesWhatTheStateUsesIsNeverDeleted) {
  test::TurnOffAutomaticCompaction(&options_);
  OneTablePerFlush();
  Open();
  Fill(200, 40);
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();

  const auto manifests = LogObjects(store_.get(), ManifestObjectDir(kPrefix));
  VersionEdit state = NewestManifest(store_.get());
  ASSERT_EQ(state.new_files.size(), 1u);
  const uint64_t table = state.new_files[0].second.number.value;
  const uint64_t claim = manifests.back() + 2;  // the one Open will write
  state.garbage.push_back(GarbageEntry{GarbageKind::kTable, table, table, 0});
  // Also the manifest after it, which records the replay.
  for (const uint64_t manifest : {claim, claim + 1}) {
    state.garbage.push_back(
        GarbageEntry{GarbageKind::kManifest, manifest, manifest, 0});
  }
  // The first WAL object of the next session, after its fence.
  const uint64_t first_wal = *state.wal_start + 1;
  state.garbage.push_back(
      GarbageEntry{GarbageKind::kWal, first_wal, first_wal, 0});
  state.garbage.push_back(GarbageEntry{GarbageKind::kWal, *state.wal_start,
                                       *state.wal_start + 1000, 0});
  ASSERT_OK(CreateObject(*store_,
                         ManifestObjectKey(kPrefix, manifests.back() + 1),
                         EncodeManifestObject(state), nullptr));

  Open();
  EXPECT_EQ(TableObjects(store_.get()).count(table), 1u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->Put("new", "1"));
  model_["new"] = "1";
  ASSERT_OK(db_->Sync());
  EXPECT_EQ(LogObjects(store_.get(), WalObjectDir(kPrefix)).back(), first_wal);
  EXPECT_EQ(LogObjects(store_.get(), ManifestObjectDir(kPrefix)).back(),
            claim + 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  Reopen();  // replays the WAL object of the write
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());
}

// ------------------------------------------------------------ The WAL

TEST_F(DisklessTest, CrashLosesOnlyTheWritesNotUploaded) {
  options_.wal_upload_interval_ms = kMaxWalUploadIntervalMs;
  options_.write_buffer_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->Sync());
  ASSERT_OK(db_->Put("c", "3"));
  EXPECT_EQ(Get("c"), "3");  // visible at once, durable a minute later

  auto crashed = LoadObjects(SaveObjects(store_.get()));
  Options options = options_;
  options.object_store = crashed.get();
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(OpenDiskless(options, &db));
  EXPECT_EQ(GetString(db.get(), "a"), "1");
  EXPECT_EQ(GetString(db.get(), "b"), "2");
  EXPECT_EQ(GetString(db.get(), "c"), "NOT_FOUND");

  ASSERT_OK(db_->Close());  // uploads c
  auto closed = LoadObjects(SaveObjects(store_.get()));
  options.object_store = closed.get();
  ASSERT_OK(db->Close());
  ASSERT_OK(OpenDiskless(options, &db));
  EXPECT_EQ(GetString(db.get(), "c"), "3");
  db.reset();  // before the store it uses
}

TEST_F(DisklessTest, GroupIsUploadedOnceTheIntervalHasPassed) {
  options_.wal_upload_interval_ms = 10;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Sync());  // an upload starts the interval
  const size_t before = LogObjects(store_.get(), WalObjectDir(kPrefix)).size();
  ASSERT_OK(db_->Put("b", "2"));
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (LogObjects(store_.get(), WalObjectDir(kPrefix)).size() == before) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

TEST_F(DisklessTest, WithSyncWalAWriteIsVisibleOnceUploaded) {
  options_.sync_wal = true;
  Open();
  std::mutex mu;
  std::condition_variable cv;
  bool held = false;
  bool released = false;
  faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (!IsWalWrite(op, key)) {
      return;
    }
    std::unique_lock<std::mutex> lock(mu);
    held = true;
    cv.notify_all();
    cv.wait(lock, [&] { return released; });
  });
  std::thread writer([&] { EXPECT_OK(db_->Put("k", "v")); });
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&] { return held; });
  }
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  {
    std::lock_guard<std::mutex> lock(mu);
    released = true;
  }
  cv.notify_all();
  writer.join();
  EXPECT_EQ(Get("k"), "v");
  ASSERT_OK(db_->CheckInvariants());
}

// Before a table holds a write, readers can see it, that is, its group is
// uploaded: a compaction would drop the older version that they still read.
TEST_F(DisklessTest, WithSyncWalAFlushWaitsForTheUpload) {
  options_.sync_wal = true;
  Open();
  WriteGate gate(&faults_, WalObjectDir(kPrefix));
  std::thread writer([&] { EXPECT_OK(db_->Put("k", "v")); });
  EXPECT_TRUE(gate.WaitUntilHeld());
  std::thread flusher([&] { EXPECT_OK(db_->FlushMemTable()); });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_TRUE(TableObjects(store_.get()).empty());
  gate.Open();
  writer.join();
  flusher.join();
  EXPECT_EQ(TableObjects(store_.get()).size(), 1u);
  EXPECT_EQ(Get("k"), "v");
}

// That upload fails: so do the write and the flush, and Close waits for
// nothing.
TEST_F(DisklessTest, WithSyncWalAFlushFailsWithTheUpload) {
  options_.sync_wal = true;
  Open();
  WriteGate gate(&faults_, WalObjectDir(kPrefix));
  std::thread writer([&] { EXPECT_IO_ERROR(db_->Put("k", "v")); });
  EXPECT_TRUE(gate.WaitUntilHeld());
  std::thread flusher([&] { EXPECT_IO_ERROR(db_->FlushMemTable()); });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  faults_.SetFailing(ObjectOp::kWrite, true);
  gate.Open();
  writer.join();
  flusher.join();
  EXPECT_IO_ERROR(db_->Close());
  db_.reset();
  faults_.ClearFaults();
  EXPECT_TRUE(TableObjects(store_.get()).empty());
  Open();
  EXPECT_EQ(Get("k"), "NOT_FOUND");
}

// A flush seals the group of its writes, which is uploaded at once, however
// long the interval is.
TEST_F(DisklessTest, FlushUploadsItsGroupAtOnce) {
  options_.sync_wal = true;
  options_.wal_upload_interval_ms = kMaxWalUploadIntervalMs;
  Open();
  ASSERT_OK(db_->Put("a", "1"));  // the first is due at once
  const auto start = std::chrono::steady_clock::now();
  std::thread writer([&] { EXPECT_OK(db_->Put("b", "2")); });
  EXPECT_TRUE(Eventually([&] { return db_->GetStats().last_sequence == 2; }));
  EXPECT_OK(db_->FlushMemTable());
  writer.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start,
            std::chrono::milliseconds(kMaxWalUploadIntervalMs / 2));
  EXPECT_EQ(Get("b"), "2");
}

// Nothing is uploaded for a MemTable whose writes all are.
TEST_F(DisklessTest, FlushAfterASyncUploadsNoWalObject) {
  options_.object_gc_delay_ms = kMaxObjectGcDelayMs;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Sync());
  const auto before = LogObjects(store_.get(), WalObjectDir(kPrefix));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  EXPECT_EQ(LogObjects(store_.get(), WalObjectDir(kPrefix)), before);
}

// Close ends the wait of a flush that is still uploading its table.
TEST_F(DisklessTest, FlushThatCloseOvertakesIsInvalidArgument) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Sync());
  WriteGate gate(&faults_, std::string(kPrefix) + "sst/");
  std::atomic<bool> closed{false};
  std::thread flusher([&] { EXPECT_INVALID_ARGUMENT(db_->FlushMemTable()); });
  EXPECT_TRUE(gate.WaitUntilHeld());
  std::thread closer([&] {
    EXPECT_OK(db_->Close());
    closed.store(true);
  });
  flusher.join();
  EXPECT_FALSE(closed.load());  // it waits for the upload
  gate.Open();
  closer.join();
  Open();
  EXPECT_EQ(Get("a"), "1");
}

TEST_F(DisklessTest, SyncedWriteCostsOneRequest) {
  options_.sync_wal = true;
  options_.write_buffer_size = 1 << 20;
  Open();
  faults_.ResetCounters();
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(db_->Put(test::NumberKey(i), "v"));
  }
  EXPECT_EQ(faults_.requests(ObjectOp::kWrite), 10u);
  EXPECT_EQ(faults_.requests(ObjectOp::kRead) +
                faults_.requests(ObjectOp::kGetSize) +
                faults_.requests(ObjectOp::kList) +
                faults_.requests(ObjectOp::kDelete),
            0u);
}

TEST_F(DisklessTest, ConcurrentWritersShareUploads) {
  options_.sync_wal = true;
  options_.write_buffer_size = 1 << 20;
  Open();
  faults_.SetHook([](ObjectOp op, const std::string& key) {
    if (IsWalWrite(op, key)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  faults_.ResetCounters();
  constexpr int kThreads = 8;
  constexpr int kWrites = 25;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kWrites; ++i) {
        EXPECT_OK(db_->Put(test::NumberKey(t * 1000 + i), "v"));
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_LT(faults_.requests(ObjectOp::kWrite),
            static_cast<uint64_t>(kThreads * kWrites));
  EXPECT_EQ(ScanAll(db_.get()).size(), static_cast<size_t>(kThreads * kWrites));
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()).size(), static_cast<size_t>(kThreads * kWrites));
}

// ------------------------------------------------------------ Fencing

TEST_F(DisklessTest, OpenFencesTheWriterBefore) {
  options_.sync_wal = true;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options_, &next));
  EXPECT_EQ(GetString(next.get(), "a"), "1");

  EXPECT_FENCED(db_->Put("b", "2"));
  EXPECT_FENCED(db_->Put("c", "3"));  // sticky
  EXPECT_FENCED(db_->Close());
  db_.reset();
  EXPECT_EQ(GetString(next.get(), "b"), "NOT_FOUND");

  ASSERT_OK(next->Put("d", "4"));
  ASSERT_OK(next->CompactAll());
  ASSERT_OK(next->CheckInvariants());
  ASSERT_OK(next->Close());
  next.reset();
  Open();
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "NOT_FOUND");
  EXPECT_EQ(Get("d"), "4");
}

// Without sync_wal a write is acknowledged before its upload; once another
// writer has the database, the upload fails, and the write is lost.
TEST_F(DisklessTest, WritesOfAFencedWriterAreNeverApplied) {
  options_.wal_upload_interval_ms = kMaxWalUploadIntervalMs;
  options_.write_buffer_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Sync());
  ASSERT_OK(db_->Put("b", "2"));  // waits for the interval
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options_, &next));
  EXPECT_FENCED(db_->Close());
  db_.reset();
  EXPECT_EQ(GetString(next.get(), "a"), "1");
  EXPECT_EQ(GetString(next.get(), "b"), "NOT_FOUND");
  ASSERT_OK(next->Close());
  next.reset();
  Open();
  EXPECT_EQ(Get("b"), "NOT_FOUND");
}

TEST_F(DisklessTest, FencedFlushLeavesTheNextWriterIntact) {
  test::TurnOffAutomaticCompaction(&options_);
  options_.write_buffer_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Sync());
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options_, &next));
  EXPECT_FENCED(db_->FlushMemTable());  // its table is garbage
  EXPECT_FENCED(db_->Close());
  db_.reset();

  ASSERT_OK(next->Put("b", "2"));
  ASSERT_OK(next->FlushMemTable());
  ASSERT_OK(next->CheckInvariants());
  ASSERT_OK(next->Close());
  next.reset();
  Open();  // deletes the garbage
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "2");
  ASSERT_OK(db_->CheckInvariants());
  EXPECT_EQ(TableObjects(store_.get()).size(), LiveTables(db_.get()));
}

// The next writer deletes the manifest that the one before it would write
// next. Then that one's manifest gets in, but no writer reads it: the one
// before must not delete the tables that its compaction replaced.
TEST_F(DisklessTest, ZombieCompactionDeletesNoTableOfTheNextWriter) {
  test::TurnOffAutomaticCompaction(&options_);
  Open();
  Fill(100, 40);  // tables in Level 0
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_GE(db_->GetStats().level0_files, 2u);

  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options_, &next));
  for (int i = 0; i < 3; ++i) {  // each flush deletes the manifest before
    ASSERT_OK(next->Put("n" + std::to_string(i), "v"));
    ASSERT_OK(next->FlushMemTable());
  }
  EXPECT_FENCED(db_->CompactAll());
  db_->Close().IgnoreError();
  db_.reset();

  ASSERT_OK(next->CheckInvariants());
  KVMap expected = model_;
  for (int i = 0; i < 3; ++i) {
    expected["n" + std::to_string(i)] = "v";
  }
  EXPECT_EQ(ScanAll(next.get()), expected);
  ASSERT_OK(next->Close());
  next.reset();
  Open();
  EXPECT_EQ(ScanAll(db_.get()), expected);
  ASSERT_OK(db_->CheckInvariants());
}

// The writer before uploads its next WAL object just before the next writer
// fences that id: the next writer replays it, and fences the one after.
TEST_F(DisklessTest, WalObjectRacingTheFenceIsReplayed) {
  options_.sync_wal = true;
  Open();
  ASSERT_OK(db_->Put("a", "1"));

  bool raced = false;
  std::atomic<bool> in_hook{false};
  faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (raced || !IsWalWrite(op, key) || in_hook.exchange(true)) {
      return;  // the first WAL write is the fence of the next Open
    }
    raced = true;
    EXPECT_OK(db_->Put("b", "2"));  // takes the id first
  });
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options_, &next));
  ASSERT_TRUE(raced);
  EXPECT_EQ(GetString(next.get(), "a"), "1");
  EXPECT_EQ(GetString(next.get(), "b"), "2");  // acknowledged, so replayed
  EXPECT_FENCED(db_->Put("c", "3"));
  db_->Close().IgnoreError();
  db_.reset();
  EXPECT_EQ(GetString(next.get(), "c"), "NOT_FOUND");
}

TEST_F(DisklessTest, NewWriterNumbersItsTablesAboveTheOneBefore) {
  test::TurnOffAutomaticCompaction(&options_);
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());
  const std::set<uint64_t> first = TableObjects(store_.get());
  Reopen();
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->FlushMemTable());
  const std::set<uint64_t> second = TableObjects(store_.get());
  ASSERT_FALSE(first.empty());
  ASSERT_GT(second.size(), first.size());
  EXPECT_LT(*first.rbegin(), uint64_t{1} << 32);   // epoch 1
  EXPECT_GE(*second.rbegin(), uint64_t{1} << 32);  // epoch 2
}

// ------------------------------------------------------------------ Damage

// Fails every request of kind op whose key (or prefix) starts with `start`.
// For one thread of requests, as during Open.
void FailRequestsOf(FaultInjectionObjectStore* store, ObjectOp op,
                    const std::string& start) {
  store->SetHook([=](ObjectOp o, const std::string& key) {
    store->SetFailing(op, o == op && key.starts_with(start));
  });
}

std::string WalObjectWithPut(uint64_t epoch, const std::string& key,
                             const std::string& value) {
  std::string log = EmptyLog();
  wal::EncodeRecord(wal::RecordType::kPut, key, value, &log);
  return EncodeWalObject(WriterTag{epoch, std::string(kWriterIdSize, 'x')},
                         log);
}

TEST_F(DisklessTest, MissingWalObjectIsCorruption) {
  options_.write_buffer_size = 1 << 20;
  Open();
  for (int i = 0; i < 3; ++i) {
    ASSERT_OK(db_->Put(test::NumberKey(i), "v"));
    ASSERT_OK(db_->Sync());
  }
  ASSERT_OK(db_->Close());
  db_.reset();
  const auto ids = WalDataObjects(store_.get());
  ASSERT_EQ(ids.size(), 3u);
  ASSERT_OK(store_->Delete(WalObjectKey(kPrefix, ids[1])));
  std::unique_ptr<StorageEngine> db;
  EXPECT_CORRUPTION(OpenDiskless(options_, &db));
}

TEST_F(DisklessTest, DamagedWalObjectIsCorruption) {
  options_.write_buffer_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const auto ids = WalDataObjects(store_.get());
  ASSERT_EQ(ids.size(), 1u);
  const std::string key = WalObjectKey(kPrefix, ids[0]);
  std::string good;
  ASSERT_OK(store_->Get(key, &good));
  // In the header, in the file header of the log, in the record, and a
  // record cut short.
  for (const size_t i :
       {size_t{2}, kWalObjectHeaderSize + 1, good.size() - 1}) {
    std::string bad = good;
    bad[i] ^= 0x01;
    ASSERT_OK(store_->Put(key, bad));
    std::unique_ptr<StorageEngine> db;
    const Status s = OpenDiskless(options_, &db);
    EXPECT_TRUE(s.is_corruption() || s.is_not_supported())
        << i << ": " << s.to_string();
  }
  ASSERT_OK(store_->Put(key, good.substr(0, good.size() - 1)));
  std::unique_ptr<StorageEngine> db;
  EXPECT_CORRUPTION(OpenDiskless(options_, &db));
  ASSERT_OK(store_->Put(key, good));
  Open();
  EXPECT_EQ(Get("a"), "1");
}

TEST_F(DisklessTest, DamagedManifestIsCorruption) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  const auto numbers = LogObjects(store_.get(), ManifestObjectDir(kPrefix));
  ASSERT_EQ(numbers.size(), 1u);
  const std::string key = ManifestObjectKey(kPrefix, numbers.back());
  std::string data;
  ASSERT_OK(store_->Get(key, &data));
  data[data.size() - 2] ^= 0x01;
  ASSERT_OK(store_->Put(key, data));
  std::unique_ptr<StorageEngine> db;
  EXPECT_CORRUPTION(OpenDiskless(options_, &db));
}

// A WAL object of a later epoch than the writer that opens: another writer
// has taken the database over meanwhile.
TEST_F(DisklessTest, WalObjectOfALaterWriterIsFenced) {
  options_.write_buffer_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const uint64_t next = LogObjects(store_.get(), WalObjectDir(kPrefix)).back();
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, next + 1),
                        WalObjectWithPut(1000, "b", "2")));
  std::unique_ptr<StorageEngine> db;
  EXPECT_FENCED(OpenDiskless(options_, &db));
}

// A WAL object of the epoch that this Open claims cannot exist: nobody else
// has that epoch.
TEST_F(DisklessTest, WalObjectOfTheOwnEpochIsCorruption) {
  Open();
  ASSERT_OK(db_->Close());
  db_.reset();
  const uint64_t next = LogObjects(store_.get(), WalObjectDir(kPrefix)).back();
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, next + 1),
                        WalObjectWithPut(2, "b", "2")));
  std::unique_ptr<StorageEngine> db;
  EXPECT_CORRUPTION(OpenDiskless(options_, &db));
}

TEST_F(DisklessTest, WalObjectOfANewerVersionIsNotSupported) {
  Open();
  ASSERT_OK(db_->Close());
  db_.reset();
  const uint64_t next = LogObjects(store_.get(), WalObjectDir(kPrefix)).back();
  std::string data =
      WalObjectWithPut(1, "b", "2").substr(0, kWalObjectHeaderSize - 4);
  data[4] = static_cast<char>(kWalObjectVersion + 1);
  PutFixed32(&data, crc32::Value(data.data(), data.size()));
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, next + 1), data + EmptyLog()));
  std::unique_ptr<StorageEngine> db;
  EXPECT_NOT_SUPPORTED(OpenDiskless(options_, &db));
}

// A failed request is an I/O error, not damage, and Open does not go on
// without its answer.
TEST_F(DisklessTest, FailedReadOfTheWalIsAnIOError) {
  options_.write_buffer_size = 1 << 20;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  db_.reset();
  for (const ObjectOp op : {ObjectOp::kList, ObjectOp::kRead}) {
    FailRequestsOf(&faults_, op, WalObjectDir(kPrefix));
    std::unique_ptr<StorageEngine> db;
    EXPECT_IO_ERROR(OpenDiskless(options_, &db));
    faults_.SetHook(nullptr);
    faults_.ClearFaults();
  }
  Open();
  EXPECT_EQ(Get("a"), "1");
}

// A manifest that lacks what every manifest in an object store has, or
// names what none has: a writer and a replica refuse it, naming it.
TEST_F(DisklessTest, ManifestThatIsNotAWholeStateIsCorruption) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string key = ManifestObjectKey(
      kPrefix, LogObjects(store_.get(), ManifestObjectDir(kPrefix)).back());
  const VersionEdit state = NewestManifest(store_.get());
  const std::function<void(VersionEdit*)> change[] = {
      [](VersionEdit* e) { e->writer.reset(); },
      [](VersionEdit* e) { e->wal_start.reset(); },
      [](VersionEdit* e) { e->table_store_id.reset(); },
      [](VersionEdit* e) { e->last_sequence.reset(); },
      [](VersionEdit* e) { e->new_logs.push_back(FileNumber(1)); },
      [](VersionEdit* e) {
        // Of no origin that the manifest names.
        e->external_tables.push_back(
            ExternalTable{FileNumber(1), 7, FileNumber(3)});
      },
  };
  Options replica_options = options_;
  replica_options.read_only = true;
  replica_options.replica_refresh_ms = 0;
  for (size_t i = 0; i < std::size(change); ++i) {
    VersionEdit bad = state;
    change[i](&bad);
    ASSERT_OK(store_->Put(key, EncodeManifestObject(bad)));
    for (const Options& options : {options_, replica_options}) {
      std::unique_ptr<StorageEngine> db;
      const Status s = OpenDiskless(options, &db);
      EXPECT_CORRUPTION(s) << i << ", read-only: " << options.read_only;
      EXPECT_NE(s.message().find(key), std::string::npos) << s;
    }
  }
  ASSERT_OK(store_->Put(key, EncodeManifestObject(state)));
  Open();
  EXPECT_EQ(Get("a"), "1");
}

// Each writer fences the one before, so the epochs of the WAL objects never
// fall.
TEST_F(DisklessTest, WalObjectsWhoseEpochsFallAreCorruption) {
  options_.write_buffer_size = 1 << 20;
  Open();  // epoch 1
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const uint64_t next = LogObjects(store_.get(), WalObjectDir(kPrefix)).back();
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, next + 1),
                        WalObjectWithPut(1, "b", "2")));  // the same epoch
  Open();                                                 // epoch 2
  EXPECT_EQ(Get("b"), "2");
  ASSERT_OK(db_->Close());
  db_.reset();

  const uint64_t last = LogObjects(store_.get(), WalObjectDir(kPrefix)).back();
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, last + 1),
                        WalObjectWithPut(2, "c", "3")));
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, last + 2),
                        WalObjectWithPut(1, "d", "4")));
  std::unique_ptr<StorageEngine> db;
  EXPECT_CORRUPTION(OpenDiskless(options_, &db));
}

// ------------------------------------------------------- Races of Open

class DisklessRaceTest : public DisklessTest {
 protected:
  // A closed database with "a" in a table and the newest manifest's number.
  uint64_t Prepare() {
    options_.sync_wal = true;
    Open();
    EXPECT_OK(db_->Put("a", "1"));
    EXPECT_OK(db_->FlushMemTable());
    EXPECT_OK(db_->Close());
    db_.reset();
    const auto numbers = LogObjects(store_.get(), ManifestObjectDir(kPrefix));
    EXPECT_EQ(numbers.size(), 1u);
    return numbers.empty() ? 0 : numbers.back();
  }
  // Copies manifest `from` to `to` in the store, as another writer's claim.
  void CopyManifest(uint64_t from, uint64_t to) {
    std::string data;
    ASSERT_OK(store_->Get(ManifestObjectKey(kPrefix, from), &data));
    ASSERT_OK(store_->Put(ManifestObjectKey(kPrefix, to), data));
  }
  // Runs f once, before the first request of kind op whose key (or prefix)
  // starts with `start`, skipping the first `skip` such requests.
  void Before(ObjectOp op, const std::string& start, int skip,
              std::function<void()> f) {
    // The hook runs on the threads of every engine on the store.
    auto seen = std::make_shared<std::atomic<int>>(0);
    auto done = std::make_shared<std::atomic<bool>>(false);
    faults_.SetHook([=](ObjectOp o, const std::string& key) {
      if (o != op || !key.starts_with(start) || done->load() ||
          seen->fetch_add(1) < skip || done->exchange(true)) {
        return;
      }
      f();
    });
  }
};

// Another writer creates the database between the listing of this Open, which
// found none, and its look at the prefix: Open starts over and takes it over.
TEST_F(DisklessRaceTest, DatabaseCreatedAfterTheListingIsTakenOver) {
  std::unique_ptr<StorageEngine> rival;
  Options options = options_;
  options.object_store = store_.get();
  Before(ObjectOp::kRead, IdentityObjectKey(kPrefix), 0, [&] {
    EXPECT_OK(OpenDiskless(options, &rival));
    EXPECT_OK(rival->Put("a", "1"));
    EXPECT_OK(rival->Sync());
  });
  Open();
  EXPECT_TRUE(rival != nullptr);
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(NewestManifest(store_.get()).writer->epoch, 2u);
}

// A damaged WAL object where this Open wants to put its fence, written after
// the listing: Open names it, and does not go past it.
TEST_F(DisklessRaceTest, DamagedWalObjectWrittenAfterTheListingIsCorruption) {
  Prepare();
  const std::string key =
      WalObjectKey(kPrefix, *NewestManifest(store_.get()).wal_start);
  Before(ObjectOp::kWrite, WalObjectDir(kPrefix), 0,
         [&] { EXPECT_OK(store_->Put(key, "damaged")); });
  std::unique_ptr<StorageEngine> db;
  const Status s = OpenDiskless(options_, &db);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(key), std::string::npos) << s;
}

// Another writer claims the next manifest first: Open starts over from it.
TEST_F(DisklessRaceTest, LostClaimStartsOver) {
  const uint64_t n = Prepare();
  Before(ObjectOp::kWrite, ManifestObjectDir(kPrefix), 0,
         [&] { CopyManifest(n, n + 1); });
  Open();
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(NewestManifest(store_.get()).writer->epoch, 2u);
}

// The newest manifest is deleted between the listing and its read, by a
// writer that wrote a newer one: Open starts over from that one.
TEST_F(DisklessRaceTest, NewestManifestDeletedBeforeItsReadStartsOver) {
  const uint64_t n = Prepare();
  Before(ObjectOp::kRead, ManifestObjectDir(kPrefix), 0, [&] {
    CopyManifest(n, n + 1);
    ASSERT_OK(store_->Delete(ManifestObjectKey(kPrefix, n)));
  });
  Open();
  EXPECT_EQ(Get("a"), "1");
}

// Another writer takes the database over completely, and deletes its claim,
// between the listing of this Open and its claim of the same number. The
// claim gets in, but a newer manifest exists: Open starts over.
TEST_F(DisklessRaceTest, ClaimInAFreedNumberStartsOver) {
  Prepare();
  std::unique_ptr<StorageEngine> rival;
  Before(ObjectOp::kWrite, ManifestObjectDir(kPrefix), 0,
         [&] { EXPECT_OK(OpenDiskless(options_, &rival)); });
  Open();
  EXPECT_EQ(Get("a"), "1");
  EXPECT_FENCED(rival->Put("b", "2"));
  ASSERT_OK(db_->Put("c", "3"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->CheckInvariants());
}

// Another writer takes the database over at the end of this Open, after its
// replay: Open fails with Fenced.
TEST_F(DisklessRaceTest, OpenOvertakenAtItsEndIsFenced) {
  Prepare();
  std::unique_ptr<StorageEngine> rival;
  // The third listing of manifest/ is the last check of Open, after the
  // one of TakeOver and the one after its claim.
  Before(ObjectOp::kList, ManifestObjectDir(kPrefix), 2,
         [&] { EXPECT_OK(OpenDiskless(options_, &rival)); });
  std::unique_ptr<StorageEngine> db;
  EXPECT_FENCED(OpenDiskless(options_, &db));
  ASSERT_TRUE(rival != nullptr);
  EXPECT_EQ(GetString(rival.get(), "a"), "1");
  ASSERT_OK(rival->Put("b", "2"));
}

// An Open that fails after its claim fences the writer before as well: that
// one's next manifest has the number of the claim.
TEST_F(DisklessRaceTest, ClaimOfAFailedOpenFencesTheWriterBefore) {
  options_.write_buffer_size = 1 << 20;
  Prepare();
  Open();
  ASSERT_OK(db_->Put("b", "2"));  // a WAL object, damaged below
  const auto ids = WalDataObjects(store_.get());
  ASSERT_FALSE(ids.empty());
  std::string data;
  ASSERT_OK(store_->Get(WalObjectKey(kPrefix, ids.back()), &data));
  data.back() ^= 0x01;
  ASSERT_OK(store_->Put(WalObjectKey(kPrefix, ids.back()), data));
  std::unique_ptr<StorageEngine> failed;
  EXPECT_CORRUPTION(OpenDiskless(options_, &failed));
  EXPECT_FENCED(db_->FlushMemTable());
}

// A WAL object that is listed and then missing is Corruption.
TEST_F(DisklessRaceTest, WalObjectMissingAfterItsListingIsCorruption) {
  options_.write_buffer_size = 1 << 20;
  Prepare();
  Open();
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const auto ids = WalDataObjects(store_.get());
  ASSERT_EQ(ids.size(), 1u);
  Before(ObjectOp::kRead, WalObjectKey(kPrefix, ids[0]), 0,
         [&] { ASSERT_OK(store_->Delete(WalObjectKey(kPrefix, ids[0]))); });
  std::unique_ptr<StorageEngine> db;
  EXPECT_CORRUPTION(OpenDiskless(options_, &db));
}

// ---------------------------------------------------- Failures and crashes

// Fail each request to the store in a workload, with the answer of a failed
// write or delete dropped or lost (the request took effect). Every
// operation returns OK or the I/O error; the next Open succeeds with the
// acknowledged writes, plus at most the write that failed, and no table is
// left that the database does not use.
class DisklessFaultTest : public ::testing::TestWithParam<bool> {};

INSTANTIATE_TEST_SUITE_P(Answers, DisklessFaultTest, ::testing::Bool(),
                         [](const auto& param) {
                           return param.param ? "Lost" : "Dropped";
                         });

TEST_P(DisklessFaultTest, EveryFailedRequestKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(40);
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 20000u);
    auto env = NewMemEnv();
    auto store = NewMemObjectStore();
    FaultInjectionObjectStore faults(store.get());
    Options options = DisklessOptions(env.get(), &faults);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(OpenDiskless(options, &db));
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
    ASSERT_OK(OpenDiskless(options, &db)) << "request " << k;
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
    if (!injected) {
      break;
    }
  }
  EXPECT_GT(k, 40u);
}

// Fail each request of an Open that replays WAL objects: Open fails or
// succeeds, and the next Open succeeds with every write.
TEST_P(DisklessFaultTest, EveryFailedRequestDuringRecoveryIsHarmless) {
  Objects objects;
  KVMap model;
  {
    auto store = NewMemObjectStore();
    Options options = DisklessOptions(nullptr, store.get());
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(OpenDiskless(options, &db));
    for (int i = 0; i < 40; ++i) {  // some in tables
      model[test::NumberKey(i)] = std::string(40, 'a');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
    ASSERT_OK(db->Close());
    db.reset();
    options.write_buffer_size = 1 << 20;
    ASSERT_OK(OpenDiskless(options, &db));
    for (int i = 20; i < 70; ++i) {  // the rest in WAL objects
      model[test::NumberKey(i)] = std::string(40, 'b');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
      if (i % 10 == 0) {
        ASSERT_OK(db->Sync());  // several objects
      }
    }
    ASSERT_OK(db->Sync());
    objects = SaveObjects(store.get());  // a crash: no Close
    db->Close().IgnoreError();
  }
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 20000u);
    auto store = LoadObjects(objects);
    FaultInjectionObjectStore faults(store.get());
    Options options = DisklessOptions(nullptr, &faults);
    test::TurnOffAutomaticCompaction(&options);
    faults.SetLoseAnswers(GetParam());
    faults.FailNthCall(k);
    std::unique_ptr<StorageEngine> db;
    const Status s = OpenDiskless(options, &db);
    const bool injected = faults.fault_injected();
    faults.ClearFaults();
    if (s.ok()) {
      EXPECT_EQ(ScanAll(db.get()), model) << "request " << k;
      db->Close().IgnoreError();
      db.reset();
    }
    ASSERT_OK(OpenDiskless(options, &db)) << "request " << k;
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
  EXPECT_GT(k, 10u);
}

// The first Open of a new database fails at each request: a later Open
// completes the creation, also after a request whose answer was lost.
TEST_P(DisklessFaultTest, FailedCreationIsCompletedByTheNextOpen) {
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 100u);
    auto store = NewMemObjectStore();
    FaultInjectionObjectStore faults(store.get());
    const Options options = DisklessOptions(nullptr, &faults);
    faults.SetLoseAnswers(GetParam());
    faults.FailNthCall(k);
    std::unique_ptr<StorageEngine> db;
    const Status s = OpenDiskless(options, &db);
    const bool injected = faults.fault_injected();
    faults.ClearFaults();
    db.reset();
    ASSERT_OK(OpenDiskless(options, &db)) << "request " << k;
    ASSERT_OK(db->Put("k", "v"));
    ASSERT_OK(db->FlushMemTable());
    ASSERT_OK(db->Close());
    db.reset();
    ASSERT_OK(OpenDiskless(options, &db)) << "request " << k;
    EXPECT_EQ(GetString(db.get(), "k"), "v") << "request " << k;
    ASSERT_OK(db->Close());
    if (!injected) {
      ASSERT_OK(s);
      break;
    }
  }
  EXPECT_GE(k, 6u);
}

// The process dies before each request to the store: the objects that
// exist at that moment are all that is left. Recovery returns exactly the
// acknowledged writes (plus at most the one in flight) and keeps only the
// tables that the database uses.
TEST(DisklessCrashTest, EveryCrashPointKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(60);
  uint64_t n = 1;
  for (;; ++n) {
    ASSERT_LT(n, 50000u);
    auto store = NewMemObjectStore();
    FaultInjectionObjectStore faults(store.get());
    std::mutex mu;
    uint64_t requests = 0;
    std::optional<Objects> objects_at_crash;
    std::atomic<bool> crashed{false};
    faults.SetHook([&](ObjectOp, const std::string&) {
      std::lock_guard<std::mutex> lock(mu);
      if (++requests == n) {
        // First: a request already under way (an upload) may end during
        // the copy, and the write that waits for it may return then. It
        // returns after the crash, so it is not counted as acknowledged.
        crashed.store(true);
        objects_at_crash = SaveObjects(store.get());
      }
    });
    Options options = DisklessOptions(nullptr, &faults);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(OpenDiskless(options, &db));
    size_t acked = 0;
    for (size_t i = 0; i < ops.size(); ++i) {
      ASSERT_OK(Execute(db.get(), ops[i]));
      if (!crashed.load()) {
        acked = i + 1;
      }
    }
    ASSERT_OK(db->Close());
    db.reset();
    if (!crashed.load()) {
      break;
    }

    auto recovered_store = LoadObjects(*objects_at_crash);
    Options recover = DisklessOptions(nullptr, recovered_store.get());
    test::TurnOffAutomaticCompaction(&recover);
    // A crash before the database existed leaves none: Open creates one.
    ASSERT_OK(OpenDiskless(recover, &db)) << "crash point " << n;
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
  EXPECT_GT(n, 100u);
}

// A compaction moves a Level-0 table that overlaps nothing into Level 1,
// without a request for it; one that overlaps is merged.
TEST_F(DisklessTest, CompactionMovesTablesThatOverlapNothing) {
  OneTablePerFlush();
  test::TurnOffAutomaticCompaction(&options_);
  Open();
  for (int range = 0; range < 3; ++range) {
    for (int i = 0; i < 100; ++i) {
      const std::string key = std::to_string(range) + test::NumberKey(i);
      ASSERT_OK(db_->Put(key, "v" + key));
      model_[key] = "v" + key;
    }
    ASSERT_OK(db_->FlushMemTable());
  }
  const std::set<uint64_t> before = TableObjects(store_.get());
  ASSERT_OK(db_->Sync());  // a flush does not wait for its WAL objects
  faults_.ResetCounters();
  ASSERT_OK(db_->CompactAll());
  EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.compaction_tables_moved, 3u);
  EXPECT_EQ(stats.level0_files, 0u);
  EXPECT_EQ(stats.level1_files, 3u);
  EXPECT_EQ(faults_.requests(ObjectOp::kRead), 0u);
  EXPECT_EQ(faults_.requests(ObjectOp::kWrite), 1u);  // the manifest
  EXPECT_EQ(TableObjects(store_.get()), before);
  // Manifests and WAL objects that the thread has not deleted yet may be
  // listed; no table is.
  const std::vector<GarbageEntry> garbage =
      NewestManifest(store_.get()).garbage;
  EXPECT_TRUE(std::none_of(garbage.begin(), garbage.end(),
                           [](const GarbageEntry& entry) {
                             return entry.kind == GarbageKind::kTable;
                           }))
      << "a moved table is no garbage";
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());

  const std::string key = "1" + test::NumberKey(50);
  ASSERT_OK(db_->Put(key, "new"));
  model_[key] = "new";
  ASSERT_OK(db_->CompactAll());
  stats = db_->GetStats();
  EXPECT_EQ(stats.compaction_tables_moved, 0u);
  EXPECT_EQ(stats.level1_files, 3u);
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->CheckInvariants());
}

}  // namespace
}  // namespace lsm
