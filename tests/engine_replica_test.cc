// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A read-only replica of a diskless database (Options::read_only;
// docs/OBJECT_STORE.md 8.2): it follows the writer's manifests and WAL
// objects, writes nothing, and catches up on Refresh and in the background.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "db/object_log.h"
#include "engine_fixtures.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::FaultInjectionObjectStore;
using test::GetString;
using test::KVMap;
using test::ObjectOp;
using test::ScanAll;

constexpr const char* kPrefix = "p/";

// Waits up to ten seconds for what a background thread does.
bool Eventually(const std::function<bool()>& done) {
  for (int i = 0; i < 1000 && !done(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

class ReplicaTest : public ::testing::Test {
 protected:
  ReplicaTest()
      : store_(NewMemObjectStore()),
        writer_store_(store_.get()),
        replica_store_(store_.get()) {
    options_ = test::SmallOptions(nullptr);
    options_.object_store = &writer_store_;
    options_.object_prefix = kPrefix;
    options_.wal_upload_interval_ms = 0;
    options_.object_gc_delay_ms = kMaxObjectGcDelayMs;
    replica_options_ = options_;
    replica_options_.object_store = &replica_store_;
    replica_options_.read_only = true;
    replica_options_.replica_refresh_ms = 0;  // Refresh only
  }

  void OpenWriter() {
    writer_.reset();
    ASSERT_OK(StorageEngine::Open("", options_, &writer_));
  }
  void OpenReplica() {
    replica_.reset();
    ASSERT_OK(StorageEngine::Open("", replica_options_, &replica_));
  }

  // n writes, recorded in model_, then Sync: the replica can read them.
  void Write(int n, uint64_t seed) {
    Random rnd(seed);
    for (int i = 0; i < n; ++i) {
      const std::string key = test::NumberKey(rnd.Uniform(n * 2));
      const std::string value = test::RandomString(&rnd, 40);
      ASSERT_OK(writer_->Put(key, value));
      model_[key] = value;
    }
    ASSERT_OK(writer_->Sync());
  }

  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore writer_store_;
  FaultInjectionObjectStore replica_store_;  // counts the replica's requests
  Options options_;
  Options replica_options_;
  std::unique_ptr<StorageEngine> writer_;
  std::unique_ptr<StorageEngine> replica_;
  KVMap model_;
};

TEST_F(ReplicaTest, ReadsWhatTheWriterUploadedAndCatchesUpOnRefresh) {
  OpenWriter();
  Write(100, 1);
  OpenReplica();
  EXPECT_EQ(ScanAll(replica_.get()), model_);

  ASSERT_OK(writer_->Put("late", "1"));
  ASSERT_OK(writer_->Sync());
  EXPECT_EQ(GetString(replica_.get(), "late"), "NOT_FOUND");
  ASSERT_OK(replica_->Refresh());
  EXPECT_EQ(GetString(replica_.get(), "late"), "1");
  model_["late"] = "1";
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  ASSERT_OK(replica_->CheckInvariants());
}

TEST_F(ReplicaTest, FollowsFlushesCompactionsAndWrites) {
  OpenWriter();
  OpenReplica();
  for (uint64_t round = 1; round <= 6; ++round) {
    Write(150, round);
    if (round % 2 == 0) {
      ASSERT_OK(writer_->FlushMemTable());
    }
    if (round % 3 == 0) {
      ASSERT_OK(writer_->CompactAll());
    }
    ASSERT_OK(replica_->Refresh());
    EXPECT_EQ(ScanAll(replica_.get()), model_) << "round " << round;
    EXPECT_EQ(replica_->GetStats().last_sequence,
              writer_->GetStats().last_sequence);
  }
  ASSERT_OK(replica_->CheckInvariants());
}

TEST_F(ReplicaTest, ReadsEachNewTableOnce) {
  options_.write_buffer_size = 1 << 20;
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->FlushMemTable());
  OpenReplica();
  for (int i = 2; i < 5; ++i) {
    Write(100, i);
    ASSERT_OK(writer_->FlushMemTable());
  }
  std::atomic<int> table_reads{0};
  replica_store_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kRead && key.ends_with(".sst")) {
      ++table_reads;
    }
  });
  replica_store_.ResetCounters();
  ASSERT_OK(replica_->Refresh());
  replica_store_.SetHook(nullptr);
  EXPECT_EQ(table_reads, 3);  // the three tables it did not have
  EXPECT_EQ(replica_store_.requests(ObjectOp::kGetSize), 0u);
  EXPECT_EQ(ScanAll(replica_.get()), model_);
}

// A batch counts as many writes as it holds, both in a WAL object that the
// replica reads and in one that it applies again under a newer manifest.
TEST_F(ReplicaTest, FollowsBatches) {
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  OpenReplica();
  const auto write_batch = [&](int from, int n) {
    WriteBatch batch;
    for (int i = from; i < from + n; ++i) {
      ASSERT_OK(batch.Put(test::NumberKey(i), std::to_string(n)));
      model_[test::NumberKey(i)] = std::to_string(n);
    }
    ASSERT_OK(writer_->Write(batch));
    ASSERT_OK(writer_->Sync());
  };
  const auto expect_caught_up = [&] {
    ASSERT_OK(replica_->Refresh());
    EXPECT_EQ(ScanAll(replica_.get()), model_);
    EXPECT_EQ(replica_->GetStats().last_sequence,
              writer_->GetStats().last_sequence);
  };
  write_batch(0, 5);
  expect_caught_up();
  write_batch(3, 7);
  expect_caught_up();
  Write(10, 1);
  expect_caught_up();
}

// A log format that this version does not know is not damage.
TEST_F(ReplicaTest, WalObjectWithANewerLogIsNotSupported) {
  OpenWriter();
  Write(50, 1);
  OpenReplica();
  std::vector<uint64_t> ids;
  ASSERT_OK(ListLogObjects(*store_, WalObjectDir(kPrefix), 0, &ids));
  std::string log = EmptyLog();
  log[4] = 3;  // the format version
  ASSERT_OK(store_->Put(
      WalObjectKey(kPrefix, ids.back() + 1),
      EncodeWalObject(WriterTag{1, std::string(kWriterIdSize, 'n')}, log)));
  EXPECT_NOT_SUPPORTED(replica_->Refresh());
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  writer_.reset();  // it would find its next WAL object taken
}

// Close wakes the thread that catches up: it does not wait for the interval.
TEST_F(ReplicaTest, CloseDoesNotWaitForTheInterval) {
  OpenWriter();
  replica_options_.replica_refresh_ms = kMaxReplicaRefreshMs;
  replica_options_.replica_min_refresh_ms = kMaxReplicaRefreshMs;
  OpenReplica();
  // The thread waits by then.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto start = std::chrono::steady_clock::now();
  ASSERT_OK(replica_->Close());
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(20));
}

TEST_F(ReplicaTest, WritesNothing) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->FlushMemTable());
  Write(50, 2);
  replica_store_.ResetCounters();
  OpenReplica();
  EXPECT_NOT_SUPPORTED(replica_->Put("k", "v"));
  EXPECT_NOT_SUPPORTED(replica_->Delete("k"));
  WriteBatch batch;
  ASSERT_OK(batch.Put("k", "v"));
  EXPECT_NOT_SUPPORTED(replica_->Write(batch));
  EXPECT_NOT_SUPPORTED(replica_->FlushMemTable());
  EXPECT_NOT_SUPPORTED(replica_->CompactAll());
  EXPECT_OK(replica_->Sync());
  ASSERT_OK(replica_->Refresh());
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  ASSERT_OK(replica_->Close());
  EXPECT_EQ(replica_store_.requests(ObjectOp::kWrite), 0u);
  EXPECT_EQ(replica_store_.requests(ObjectOp::kDelete), 0u);

  // And the writer goes on: the replica took nothing over.
  ASSERT_OK(writer_->Put("after", "1"));
  ASSERT_OK(writer_->Sync());
  EXPECT_NOT_SUPPORTED(writer_->Refresh());
}

TEST_F(ReplicaTest, OptionsAreChecked) {
  std::unique_ptr<StorageEngine> db;
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open("", replica_options_, &db))
      << "no database yet";
  OpenWriter();
  Options options = replica_options_;
  options.error_if_exists = true;
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open("", options, &db));
  for (const int bad : {-1, kMaxReplicaRefreshMs + 1}) {
    options = replica_options_;
    options.replica_refresh_ms = bad;
    EXPECT_INVALID_ARGUMENT(StorageEngine::Open("", options, &db)) << bad;
  }
  for (const int bad : {0, kMaxReplicaRefreshMs + 1}) {
    options = replica_options_;
    options.replica_min_refresh_ms = bad;
    EXPECT_INVALID_ARGUMENT(StorageEngine::Open("", options, &db)) << bad;
  }
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open("/dir", replica_options_, &db));
  ASSERT_OK(StorageEngine::Open("", replica_options_, &db));
}

TEST_F(ReplicaTest, CatchesUpInTheBackground) {
  replica_options_.replica_refresh_ms = 5;
  OpenWriter();
  OpenReplica();
  Write(50, 1);
  EXPECT_TRUE(Eventually([&] { return ScanAll(replica_.get()) == model_; }));
  ASSERT_OK(writer_->CompactAll());
  Write(50, 2);
  EXPECT_TRUE(Eventually([&] { return ScanAll(replica_.get()) == model_; }));
  ASSERT_OK(replica_->Close());  // stops the thread
}

// An iterator reads the state of its creation, also across a Refresh that
// follows a newer manifest.
TEST_F(ReplicaTest, IteratorKeepsItsStateAcrossRefresh) {
  OpenWriter();
  Write(100, 1);
  OpenReplica();
  const KVMap before = model_;
  auto it = replica_->NewIterator();
  Write(100, 2);
  ASSERT_OK(writer_->CompactAll());
  ASSERT_OK(replica_->Refresh());
  it->SeekToFirst();
  EXPECT_EQ(test::Collect(it.get()), before);
  EXPECT_EQ(ScanAll(replica_.get()), model_);
}

TEST_F(ReplicaTest, FollowsTheNextWriter) {
  OpenWriter();
  Write(100, 1);
  OpenReplica();
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(StorageEngine::Open("", options_, &next));  // fences writer_
  // Without sync_wal a write returns before its upload, which finds out.
  Status s = writer_->Put("x", "y");
  if (s.ok()) {
    s = writer_->Sync();
  }
  EXPECT_FENCED(s);
  ASSERT_OK(next->Put("next", "1"));
  ASSERT_OK(next->Sync());
  model_["next"] = "1";
  ASSERT_OK(replica_->Refresh());
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  ASSERT_OK(next->Close());
}

// With no delay the writer deletes what the replica's state uses: Refresh
// finds it gone, and follows the newer manifest instead.
TEST_F(ReplicaTest, LateReplicaFollowsTheNewerManifest) {
  options_.object_gc_delay_ms = 0;
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(200, 1);
  ASSERT_OK(writer_->FlushMemTable());
  OpenReplica();
  for (uint64_t round = 2; round <= 4; ++round) {
    Write(200, round);
    ASSERT_OK(writer_->CompactAll());  // deletes what the replica reads
  }
  ASSERT_OK(replica_->Refresh());
  EXPECT_EQ(ScanAll(replica_.get()), model_);
}

// A missing WAL object that no newer manifest covers is lost.
TEST_F(ReplicaTest, LostWalObjectIsCorruptionAndTheStateStays) {
  options_.write_buffer_size = 1 << 20;
  OpenWriter();
  Write(50, 1);
  OpenReplica();
  ASSERT_OK(writer_->Put("a", "1"));
  ASSERT_OK(writer_->Sync());
  ASSERT_OK(writer_->Put("b", "2"));
  ASSERT_OK(writer_->Sync());
  std::vector<uint64_t> ids;
  ASSERT_OK(ListLogObjects(*store_, WalObjectDir(kPrefix), 0, &ids));
  ASSERT_GE(ids.size(), 2u);
  ASSERT_OK(store_->Delete(WalObjectKey(kPrefix, ids[ids.size() - 2])));
  EXPECT_CORRUPTION(replica_->Refresh());
  EXPECT_EQ(ScanAll(replica_.get()), model_);  // what it had
  EXPECT_CORRUPTION(replica_->Refresh());
}

// The requests of a replica, in order, with the time of each.
class RequestLog {
 public:
  struct Request {
    ObjectOp op;
    std::string key;
    std::chrono::steady_clock::time_point at;
  };

  explicit RequestLog(FaultInjectionObjectStore* store) : store_(store) {
    store_->SetHook([this](ObjectOp op, const std::string& key) {
      std::lock_guard<std::mutex> l(mu_);
      requests_.push_back({op, key, std::chrono::steady_clock::now()});
    });
  }
  // REQUIRES: no request is under way.
  ~RequestLog() { store_->SetHook(nullptr); }

  std::vector<Request> all() const {
    std::lock_guard<std::mutex> l(mu_);
    return requests_;
  }
  int Count(ObjectOp op, const std::string& key) const {
    int n = 0;
    for (const Request& r : all()) {
      n += r.op == op && r.key == key ? 1 : 0;
    }
    return n;
  }
  // The times between the listings of dir.
  std::vector<std::chrono::steady_clock::duration> Gaps(
      const std::string& dir) const {
    std::vector<std::chrono::steady_clock::duration> gaps;
    const Request* previous = nullptr;
    const std::vector<Request> requests = all();
    for (const Request& r : requests) {
      if (r.op == ObjectOp::kList && r.key == dir) {
        if (previous != nullptr) {
          gaps.push_back(r.at - previous->at);
        }
        previous = &r;
      }
    }
    return gaps;
  }

 private:
  FaultInjectionObjectStore* const store_;
  mutable std::mutex mu_;
  std::vector<Request> requests_;
};

// A catch-up in the background that finds nothing: a listing of the
// manifests and a GET of the next WAL object. New WAL objects cost a GET
// each, and no listing.
TEST_F(ReplicaTest, CatchUpInTheBackgroundListsOnlyManifests) {
  options_.write_buffer_size = 1 << 20;
  options_.wal_upload_interval_ms = 60000;  // a WAL object per Sync
  replica_options_.replica_refresh_ms = 5;
  OpenWriter();
  Write(20, 1);
  RequestLog log(&replica_store_);
  OpenReplica();
  const std::string manifests = ManifestObjectDir(kPrefix);
  const std::string wal = WalObjectDir(kPrefix);
  EXPECT_TRUE(
      Eventually([&] { return log.Count(ObjectOp::kList, manifests) >= 10; }));
  for (uint64_t seed = 2; seed < 5; ++seed) {
    Write(20, seed);
    EXPECT_TRUE(Eventually([&] { return ScanAll(replica_.get()) == model_; }));
  }
  ASSERT_OK(replica_->Close());  // ends the last catch-up

  std::vector<uint64_t> ids;
  ASSERT_OK(ListLogObjects(*store_, wal, 0, &ids));
  const int lists = log.Count(ObjectOp::kList, manifests);
  EXPECT_EQ(log.Count(ObjectOp::kList, wal), 1) << "that of Open";
  int wal_reads = 0;
  for (const RequestLog::Request& r : log.all()) {
    wal_reads += r.op == ObjectOp::kRead && r.key.starts_with(wal) ? 1 : 0;
  }
  // Every object once, but for the writer's fence, which is below the WAL
  // start; and one GET that finds none per catch-up after Open.
  const int objects = static_cast<int>(ids.size()) - 1;
  EXPECT_EQ(wal_reads, objects + lists - 1);
  EXPECT_EQ(replica_store_.requests(ObjectOp::kList),
            static_cast<uint64_t>(lists) + 1);
}

// Many new WAL objects at once: the replica lists those beyond the first
// ones, so a catch-up ends even if the writer goes on.
TEST_F(ReplicaTest, ManyNewWalObjectsAreListedInTheBackground) {
  options_.write_buffer_size = 1 << 20;
  options_.wal_upload_interval_ms = 60000;
  replica_options_.replica_refresh_ms = 5;
  OpenWriter();
  Write(10, 1);
  std::atomic<bool> hold{false};
  std::atomic<int> wal_lists{0};
  replica_store_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kList && key == WalObjectDir(kPrefix)) {
      ++wal_lists;
    }
    while (hold.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  OpenReplica();
  EXPECT_EQ(wal_lists, 1);
  hold = true;
  for (int i = 0; i < 40; ++i) {
    const std::string key = "many" + std::to_string(i);
    EXPECT_OK(writer_->Put(key, "v"));
    EXPECT_OK(writer_->Sync());
    model_[key] = "v";
  }
  hold = false;
  EXPECT_TRUE(Eventually([&] { return ScanAll(replica_.get()) == model_; }));
  ASSERT_OK(replica_->Close());
  replica_store_.SetHook(nullptr);
  EXPECT_EQ(wal_lists, 2);
}

// The catch-ups of a quiet database get rarer, and frequent again after a
// change.
TEST_F(ReplicaTest, IntervalGrowsWhileNothingChanges) {
  using std::chrono::milliseconds;
  options_.write_buffer_size = 1 << 20;
  replica_options_.replica_min_refresh_ms = 10;
  replica_options_.replica_refresh_ms = kMaxReplicaRefreshMs;
  OpenWriter();
  RequestLog log(&replica_store_);
  OpenReplica();
  const std::string dir = ManifestObjectDir(kPrefix);
  // After 10, 20, 40, ... ms: the first six gaps after that of Open.
  ASSERT_TRUE(Eventually([&] { return log.Count(ObjectOp::kList, dir) >= 7; }));
  std::vector<std::chrono::steady_clock::duration> gaps = log.Gaps(dir);
  for (size_t i = 0; i < 6; ++i) {
    EXPECT_GE(gaps[i], milliseconds(10 << i)) << i;
  }

  // The next gap is 640 ms or more without a change. A change makes the one
  // after it short; a busy machine may delay it, so it gets several tries.
  bool shorter = false;
  for (uint64_t seed = 1; seed <= 5 && !shorter; ++seed) {
    Write(10, seed);
    ASSERT_TRUE(Eventually([&] { return ScanAll(replica_.get()) == model_; }));
    const size_t before = log.Gaps(dir).size();
    ASSERT_TRUE(Eventually([&] { return log.Gaps(dir).size() > before; }));
    gaps = log.Gaps(dir);
    shorter = gaps[before] < milliseconds(320);
  }
  EXPECT_TRUE(shorter);
  ASSERT_OK(replica_->Close());
}

// replica_refresh_ms bounds the interval, whatever replica_min_refresh_ms is.
TEST_F(ReplicaTest, IntervalStaysWithinReplicaRefreshMs) {
  OpenWriter();
  replica_options_.replica_refresh_ms = 20;
  for (const int shortest : {1, kMaxReplicaRefreshMs}) {
    replica_options_.replica_min_refresh_ms = shortest;
    RequestLog log(&replica_store_);
    OpenReplica();
    // Doubling from 1 ms without a bound would take minutes.
    EXPECT_TRUE(Eventually([&] {
      return log.Count(ObjectOp::kList, ManifestObjectDir(kPrefix)) >= 20;
    })) << shortest;
    ASSERT_OK(replica_->Close());
  }
}

// Each request of a catch-up fails in turn, after the same changes of the
// writer each round: writes, a flush, a compaction and writes. Refresh
// returns the error, the replica stays whole, and the next Refresh catches
// up.
TEST_F(ReplicaTest, EveryFailedRequestOfACatchUpIsHarmless) {
  options_.wal_upload_interval_ms = 60000;  // a WAL object per Sync
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->FlushMemTable());
  OpenReplica();
  uint64_t n = 1;
  for (bool injected = true; injected; ++n) {
    Write(100, 2 * n);
    ASSERT_OK(writer_->FlushMemTable());
    ASSERT_OK(writer_->CompactAll());
    Write(50, 2 * n + 1);
    replica_store_.FailNthCall(n);
    const Status s = replica_->Refresh();
    injected = replica_store_.fault_injected();
    replica_store_.ClearFaults();
    EXPECT_EQ(s.ok(), !injected) << "request " << n << ": " << s.to_string();
    ASSERT_OK(replica_->CheckInvariants()) << "request " << n;
    ASSERT_OK(replica_->Refresh()) << "request " << n;
    ASSERT_EQ(ScanAll(replica_.get()), model_) << "request " << n;
  }
  EXPECT_GT(n, 6u);
}

// A damaged WAL object or manifest stops the catch-up with Corruption,
// naming it; the replica stays whole (with the objects before it), and
// goes on once it is whole too.
TEST_F(ReplicaTest, DamagedObjectIsCorruptionNamingIt) {
  options_.wal_upload_interval_ms = 60000;
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(50, 1);
  OpenReplica();
  auto expect_damaged = [&](const std::string& key, const std::string& bad,
                            const std::string& what) {
    std::string data;
    ASSERT_OK(store_->Get(key, &data));
    ASSERT_OK(store_->Put(key, bad));
    const Status s = replica_->Refresh();
    EXPECT_CORRUPTION(s) << what;
    EXPECT_NE(s.message().find(key), std::string::npos) << s.to_string();
    EXPECT_OK(replica_->CheckInvariants()) << what;
    EXPECT_NE(ScanAll(replica_.get()), model_) << what;
    ASSERT_OK(store_->Put(key, data));
  };

  Write(50, 2);
  std::vector<uint64_t> ids;
  ASSERT_OK(ListLogObjects(*store_, WalObjectDir(kPrefix), 0, &ids));
  const std::string wal = WalObjectKey(kPrefix, ids.back());
  std::string data;
  ASSERT_OK(store_->Get(wal, &data));
  std::string flipped = data;
  flipped[5] ^= 1;  // in the header
  expect_damaged(wal, flipped, "header");
  flipped = data;
  flipped[data.size() - 2] ^= 1;  // in the last record
  expect_damaged(wal, flipped, "record");
  expect_damaged(wal, data.substr(0, data.size() - 3), "cut short");

  ASSERT_OK(writer_->FlushMemTable());
  std::vector<uint64_t> manifests;
  ASSERT_OK(ListLogObjects(*store_, ManifestObjectDir(kPrefix), 0, &manifests));
  const std::string manifest = ManifestObjectKey(kPrefix, manifests.back());
  ASSERT_OK(store_->Get(manifest, &data));
  flipped = data;
  flipped[data.size() / 2] ^= 1;
  expect_damaged(manifest, flipped, "manifest");
  VersionEdit state;
  ASSERT_OK(DecodeManifestObject(data, &state));
  state.wal_start.reset();
  expect_damaged(manifest, EncodeManifestObject(state), "no WAL start");

  // A table that the newest manifest names is gone, and no newer manifest
  // replaced it: the manifest is damaged as far as the replica can tell.
  std::vector<ObjectInfo> tables;
  ASSERT_OK(store_->List(std::string(kPrefix) + "sst/", "", &tables));
  ASSERT_FALSE(tables.empty());
  const std::string table = tables.back().key;  // the flush's, the newest
  ASSERT_OK(store_->Get(table, &data));
  ASSERT_OK(store_->Delete(table));
  const Status s = replica_->Refresh();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(manifest), std::string::npos) << s.to_string();
  ASSERT_OK(store_->Put(table, data));

  ASSERT_OK(replica_->Refresh());
  EXPECT_EQ(ScanAll(replica_.get()), model_);
}

// The writer flushes and deletes a WAL object that the replica listed,
// before the replica reads it: the newer manifest covers it, and the
// replica follows that one.
TEST_F(ReplicaTest, WalObjectDeletedBeforeItIsReadMeansANewerManifest) {
  options_.wal_upload_interval_ms = 60000;
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(50, 1);
  OpenReplica();
  Write(50, 2);
  std::vector<uint64_t> ids;
  ASSERT_OK(ListLogObjects(*store_, WalObjectDir(kPrefix), 0, &ids));
  const std::string wal = WalObjectKey(kPrefix, ids.back());
  bool deleted = false;
  replica_store_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kRead && key == wal && !deleted) {
      deleted = true;
      ASSERT_OK(writer_->FlushMemTable());  // its writes are in a table now
      ASSERT_OK(store_->Delete(wal));
    }
  });
  ASSERT_OK(replica_->Refresh());
  replica_store_.SetHook(nullptr);
  EXPECT_TRUE(deleted);
  EXPECT_EQ(ScanAll(replica_.get()), model_);
}

// WAL objects come in the order of their writers' epochs: one of an
// earlier epoch after one of a later epoch is damaged.
TEST_F(ReplicaTest, WalObjectOfAnEarlierEpochIsCorruption) {
  OpenWriter();
  Write(50, 1);
  OpenWriter();  // the next epoch, whose fence the replica reads
  Write(50, 2);
  OpenReplica();
  std::vector<uint64_t> ids;
  ASSERT_OK(ListLogObjects(*store_, WalObjectDir(kPrefix), 0, &ids));
  const std::string next = WalObjectKey(kPrefix, ids.back() + 1);
  ASSERT_OK(store_->Put(
      next,
      EncodeWalObject(WriterTag{1, std::string(kWriterIdSize, 'e')}, "")));
  const Status s = replica_->Refresh();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(next), std::string::npos) << s.to_string();
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  writer_.reset();  // it would find its next WAL object taken
}

// The writer deletes the manifest that the replica is about to read, for a
// newer one: the replica follows that one.
TEST_F(ReplicaTest, ManifestDeletedBeforeItIsReadIsReplacedByANewerOne) {
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(100, 1);
  OpenReplica();
  Write(100, 2);
  ASSERT_OK(writer_->FlushMemTable());
  std::vector<uint64_t> manifests;
  ASSERT_OK(ListLogObjects(*store_, ManifestObjectDir(kPrefix), 0, &manifests));
  const std::string newest = ManifestObjectKey(kPrefix, manifests.back());
  bool deleted = false;
  replica_store_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kRead && key == newest && !deleted) {
      deleted = true;
      Write(100, 3);
      ASSERT_OK(writer_->FlushMemTable());
      ASSERT_OK(store_->Delete(newest));
    }
  });
  ASSERT_OK(replica_->Refresh());
  replica_store_.SetHook(nullptr);
  EXPECT_TRUE(deleted);
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  ASSERT_OK(replica_->CheckInvariants());
}

// A compaction replaces a table while the replica opens it, and the writer
// deletes it: the replica finds the newer manifest and follows that one.
TEST_F(ReplicaTest, TableDeletedWhileItIsOpenedMeansANewerManifest) {
  test::TurnOffAutomaticCompaction(&options_);
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->FlushMemTable());
  OpenReplica();
  std::vector<ObjectInfo> listed;
  ASSERT_OK(store_->List(std::string(kPrefix) + "sst/", "", &listed));
  std::set<std::string> old_tables;
  for (const ObjectInfo& object : listed) {
    old_tables.insert(object.key);
  }
  Write(100, 2);
  ASSERT_OK(writer_->FlushMemTable());
  std::atomic<bool> deleted{false};  // tables are opened by several threads
  replica_store_.SetHook([&](ObjectOp op, const std::string& key) {
    if ((op == ObjectOp::kRead || op == ObjectOp::kGetSize) &&
        key.ends_with(".sst") && old_tables.count(key) == 0 &&
        !deleted.exchange(true)) {
      ASSERT_OK(writer_->CompactAll());  // replaces both tables
      ASSERT_OK(store_->Delete(key));
    }
  });
  ASSERT_OK(replica_->Refresh());
  replica_store_.SetHook(nullptr);
  EXPECT_TRUE(deleted);
  EXPECT_EQ(ScanAll(replica_.get()), model_);
  ASSERT_OK(replica_->CheckInvariants());
}

TEST_F(ReplicaTest, RefreshAfterCloseIsInvalidArgument) {
  OpenWriter();
  Write(10, 1);
  OpenReplica();
  ASSERT_OK(replica_->Close());
  EXPECT_INVALID_ARGUMENT(replica_->Refresh());
}

// Writes go in order, so every scan of a reader sees keys 0..m for some m:
// never a later write without the earlier ones, while the replica follows
// flushes and compactions.
TEST_F(ReplicaTest, ReadersSeeAPrefixOfTheWritesWhileItCatchesUp) {
  options_.write_buffer_size = 4 << 10;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 8;
  replica_options_.replica_refresh_ms = 1;
  OpenWriter();
  ASSERT_OK(writer_->Put(test::NumberKey(0), "v"));
  ASSERT_OK(writer_->Sync());
  OpenReplica();
  constexpr int kWrites = 2000;
  std::atomic<bool> done{false};
  std::atomic<int> bad{0};
  std::thread reader([&] {
    while (!done.load()) {
      const KVMap seen = ScanAll(replica_.get());
      int expected = 0;
      for (const auto& [key, value] : seen) {
        if (key != test::NumberKey(expected++)) {
          ++bad;
          break;
        }
      }
    }
  });
  // Not ASSERT: the thread has to be joined.
  for (int i = 1; i < kWrites; ++i) {
    EXPECT_OK(writer_->Put(test::NumberKey(i), std::string(100, 'v')));
    if (i % 100 == 0) {
      EXPECT_OK(writer_->Sync());
    }
  }
  EXPECT_OK(writer_->Sync());
  EXPECT_TRUE(Eventually(
      [&] { return replica_->GetStats().last_sequence == kWrites; }));
  done = true;
  reader.join();
  EXPECT_EQ(bad.load(), 0);
  EXPECT_EQ(ScanAll(replica_.get()).size(), static_cast<size_t>(kWrites));
}

}  // namespace
}  // namespace lsm
