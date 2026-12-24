// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Checkpoints of a diskless database (StorageEngine::CreateCheckpoint;
// docs/OBJECT_STORE.md 8.3): a state that stays, whose tables the writer
// keeps until the checkpoint is deleted, and that a replica opens.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "db/checkpoint.h"
#include "db/object_log.h"
#include "engine_fixtures.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::FaultInjectionObjectStore;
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

class CheckpointTest : public ::testing::Test {
 protected:
  CheckpointTest() : store_(NewMemObjectStore()), writer_store_(store_.get()) {
    options_ = test::SmallOptions(nullptr);
    options_.object_store = &writer_store_;
    options_.object_prefix = kPrefix;
    options_.wal_upload_interval_ms = 0;
    // Garbage goes at once, unless something keeps it.
    options_.object_gc_delay_ms = 0;
    test::TurnOffAutomaticCompaction(&options_);
  }

  void OpenWriter() {
    writer_.reset();
    ASSERT_OK(StorageEngine::Open("", options_, &writer_));
  }

  Options ReplicaOptions() const {
    Options options = options_;
    options.object_store = store_.get();
    options.read_only = true;
    options.replica_refresh_ms = 0;
    return options;
  }
  Status OpenCheckpoint(const std::string& name,
                        std::unique_ptr<StorageEngine>* db) const {
    Options options = ReplicaOptions();
    options.checkpoint = name;
    return StorageEngine::Open("", options, db);
  }
  // What a replica of checkpoint `name` reads.
  KVMap ReadCheckpoint(const std::string& name) const {
    std::unique_ptr<StorageEngine> db;
    const Status s = OpenCheckpoint(name, &db);
    EXPECT_OK(s);
    return s.ok() ? ScanAll(db.get()) : KVMap{};
  }
  size_t TablesOfCheckpoint(const std::string& name) const {
    std::unique_ptr<StorageEngine> db;
    EXPECT_OK(OpenCheckpoint(name, &db));
    if (!db) {
      return 0;
    }
    return test::LiveTables(db->GetStats());
  }

  // n writes, a fifth of them deletes, recorded in model_.
  void Write(int n, uint64_t seed) {
    Random rnd(seed);
    for (int i = 0; i < n; ++i) {
      const std::string key = test::NumberKey(rnd.Uniform(n));
      if (rnd.OneIn(5)) {
        ASSERT_OK(writer_->Delete(key));
        model_.erase(key);
      } else {
        const std::string value = test::RandomString(&rnd, 40);
        ASSERT_OK(writer_->Put(key, value));
        model_[key] = value;
      }
    }
  }

  // Calls f once, before the listing of manifest/ that CreateCheckpoint
  // makes on this thread after it wrote checkpoint "a".
  void BeforeTheCheckForANewerWriter(std::function<void()> f) {
    const auto caller = std::this_thread::get_id();
    auto written = std::make_shared<bool>(false);  // of this thread only
    writer_store_.SetHook([f = std::move(f), caller, written](
                              ObjectOp op, const std::string& key) {
      if (std::this_thread::get_id() != caller) {
        return;
      }
      if (op == ObjectOp::kWrite && key == CheckpointKey("a")) {
        *written = true;
      } else if (op == ObjectOp::kList && *written &&
                 key == std::string(kPrefix) + "manifest/") {
        *written = false;
        f();
      }
    });
  }
  static std::string CheckpointKey(const std::string& name) {
    return std::string(kPrefix) + "checkpoint/" + name;
  }

  size_t LiveTables() const { return test::LiveTables(writer_->GetStats()); }
  size_t TableObjects() const {
    std::vector<ObjectInfo> list;
    EXPECT_OK(store_->List(std::string(kPrefix) + "sst/", "", &list));
    return list.size();
  }

  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore writer_store_;
  Options options_;
  std::unique_ptr<StorageEngine> writer_;
  KVMap model_;
};

// The compactions after the checkpoint make its tables garbage, which goes
// at once without it; the next writer keeps them too.
TEST_F(CheckpointTest, ReplicaReadsTheCheckpointWhileTheWriterGoesOn) {
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->FlushMemTable());
  Write(300, 2);  // in the MemTable: the checkpoint flushes it
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  const KVMap at_a = model_;
  const uint64_t sequence_a = writer_->GetStats().last_sequence;
  for (uint64_t round = 3; round <= 5; ++round) {
    Write(300, round);
    ASSERT_OK(writer_->CompactAll());
  }
  ASSERT_OK(writer_->Close());  // deletes the garbage that is due

  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(OpenCheckpoint("a", &db));
  EXPECT_EQ(ScanAll(db.get()), at_a);
  EXPECT_EQ(db->GetStats().last_sequence, sequence_a);
  EXPECT_NOT_SUPPORTED(db->Put("k", "v"));
  EXPECT_NOT_SUPPORTED(db->CreateCheckpoint("b"));
  ASSERT_OK(db->Refresh());  // nothing to catch up
  EXPECT_EQ(ScanAll(db.get()), at_a);
  ASSERT_OK(db->CheckInvariants());
  db.reset();

  OpenWriter();
  EXPECT_EQ(ScanAll(writer_.get()), model_);
  Write(300, 6);
  ASSERT_OK(writer_->CompactAll());
  ASSERT_OK(writer_->Close());
  EXPECT_EQ(ReadCheckpoint("a"), at_a);
}

TEST_F(CheckpointTest, DeletingACheckpointLetsItsTablesGo) {
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  const size_t kept = TablesOfCheckpoint("a");
  Write(300, 2);
  ASSERT_OK(writer_->CompactAll());  // replaces every table of "a"
  const size_t live = LiveTables();
  EXPECT_TRUE(Eventually([&] { return TableObjects() == live + kept; }));

  ASSERT_OK(writer_->DeleteCheckpoint("a"));
  EXPECT_TRUE(Eventually([&] { return TableObjects() == live; }));
  std::unique_ptr<StorageEngine> db;
  EXPECT_INVALID_ARGUMENT(OpenCheckpoint("a", &db));
  EXPECT_OK(writer_->DeleteCheckpoint("a"));  // gone already
  EXPECT_EQ(ScanAll(writer_.get()), model_);
  ASSERT_OK(writer_->CheckInvariants());
}

// A replica of the checkpoint has object_gc_delay_ms from the deletion on,
// also when its tables became garbage long before.
TEST_F(CheckpointTest, ItsTablesWaitForTheDelayFromTheDeletionOn) {
  options_.object_gc_delay_ms = 1000;
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  const size_t kept = TablesOfCheckpoint("a");
  Write(300, 2);
  ASSERT_OK(writer_->CompactAll());
  const size_t live = LiveTables();
  // The delay of the garbage passes: only "a" keeps its tables. The deletion
  // comes shortly before the garbage thread looks again, two seconds after
  // Open.
  std::this_thread::sleep_for(std::chrono::milliseconds(1700));
  EXPECT_TRUE(Eventually([&] { return TableObjects() == live + kept; }));

  ASSERT_OK(writer_->DeleteCheckpoint("a"));
  // The garbage thread has run by then; the delay has not passed.
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  EXPECT_EQ(TableObjects(), live + kept);
  EXPECT_TRUE(Eventually([&] { return TableObjects() == live; }));
}

TEST(CheckpointNameTest, TheEndsOfEachRangeAreAllowed) {
  for (const std::string name : {"a", "z", "A", "Z", "0", "9"}) {
    EXPECT_OK(CheckCheckpointName(name));
    EXPECT_OK(CheckCheckpointName("x" + name));
  }
  // The characters next to them are not.
  for (const std::string name : {"`", "{", "@", "[", "/", ":"}) {
    EXPECT_INVALID_ARGUMENT(CheckCheckpointName(name));
    EXPECT_INVALID_ARGUMENT(CheckCheckpointName("x" + name));
  }
}

// Each listing is a request: a writer without checkpoints makes none after
// Open, also once the time of the next listing has come.
TEST_F(CheckpointTest, WithoutCheckpointsNoneAreListed) {
  OpenWriter();
  // The interval is a second at least (CheckpointRelistInterval).
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  std::atomic<int> listings{0};
  std::atomic<int> deletions{0};
  writer_store_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kList && key == CheckpointKey("")) {
      ++listings;
    } else if (op == ObjectOp::kDelete) {
      ++deletions;
    }
  });
  Write(50, 1);
  ASSERT_OK(writer_->FlushMemTable());  // its garbage wakes the thread
  EXPECT_TRUE(Eventually([&] { return deletions.load() > 0; }));
  ASSERT_OK(writer_->Close());
  EXPECT_EQ(listings.load(), 0);
}

TEST_F(CheckpointTest, NamesAreCheckedAndListed) {
  OpenWriter();
  Write(50, 1);
  for (const std::string& bad :
       {std::string(), std::string(129, 'a'), std::string("a/b"),
        std::string("a b"), std::string("\xc3\xa4"), std::string("."),
        std::string(".."), std::string("-a"), std::string("_a")}) {
    EXPECT_INVALID_ARGUMENT(writer_->CreateCheckpoint(bad)) << bad;
    EXPECT_INVALID_ARGUMENT(writer_->DeleteCheckpoint(bad)) << bad;
  }
  ASSERT_OK(writer_->CreateCheckpoint(std::string(128, 'z')));
  ASSERT_OK(writer_->CreateCheckpoint("b-1.x_y"));
  ASSERT_OK(writer_->CreateCheckpoint("A"));
  EXPECT_ALREADY_EXISTS(writer_->CreateCheckpoint("A"));
  Write(50, 2);
  EXPECT_ALREADY_EXISTS(writer_->CreateCheckpoint("A"));

  const std::vector<std::string> expected = {"A", "b-1.x_y",
                                             std::string(128, 'z')};
  std::vector<std::string> names;
  ASSERT_OK(writer_->ListCheckpoints(&names));
  EXPECT_EQ(names, expected);
  // A key under the directory that is not a name is no checkpoint.
  ASSERT_OK(store_->Put(std::string(kPrefix) + "checkpoint/x y", "data"));
  ASSERT_OK(writer_->ListCheckpoints(&names));
  EXPECT_EQ(names, expected);
  OpenWriter();
  EXPECT_ALREADY_EXISTS(writer_->CreateCheckpoint("A"));  // known at Open
  ASSERT_OK(writer_->ListCheckpoints(&names));
  EXPECT_EQ(names, expected);
  ASSERT_OK(writer_->Close());
  EXPECT_INVALID_ARGUMENT(writer_->CreateCheckpoint("z"));
  EXPECT_INVALID_ARGUMENT(writer_->DeleteCheckpoint("A"));
  EXPECT_INVALID_ARGUMENT(writer_->ListCheckpoints(&names));
}

TEST_F(CheckpointTest, OnlyADisklessWriterMakesThem) {
  OpenWriter();
  Write(50, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  std::vector<std::string> names;
  std::unique_ptr<StorageEngine> replica;
  ASSERT_OK(StorageEngine::Open("", ReplicaOptions(), &replica));
  EXPECT_NOT_SUPPORTED(replica->CreateCheckpoint("b"));
  ASSERT_OK(replica->ListCheckpoints(&names));
  EXPECT_EQ(names, std::vector<std::string>{"a"});

  auto env = NewMemEnv();
  Options options = test::SmallOptions(env.get());
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(test::kDb, options, &db));
  EXPECT_NOT_SUPPORTED(db->CreateCheckpoint("a"));
  EXPECT_NOT_SUPPORTED(db->DeleteCheckpoint("a"));
  EXPECT_NOT_SUPPORTED(db->ListCheckpoints(&names));
  EXPECT_TRUE(names.empty());
}

TEST_F(CheckpointTest, OptionsAreChecked) {
  OpenWriter();
  Write(50, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  std::unique_ptr<StorageEngine> db;
  Options options = options_;
  options.checkpoint = "a";
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open("", options, &db))
      << "needs read_only";
  EXPECT_INVALID_ARGUMENT(OpenCheckpoint("a/b", &db));
  EXPECT_INVALID_ARGUMENT(OpenCheckpoint("missing", &db));
  ASSERT_OK(OpenCheckpoint("a", &db));
}

// Deleted through a replica, the writer learns of it at its next Open.
TEST_F(CheckpointTest, DeletedThroughAReplicaTheNextOpenLetsItsTablesGo) {
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  const size_t kept = TablesOfCheckpoint("a");
  Write(300, 2);
  ASSERT_OK(writer_->CompactAll());
  const size_t live = LiveTables();
  std::unique_ptr<StorageEngine> replica;
  ASSERT_OK(StorageEngine::Open("", ReplicaOptions(), &replica));
  ASSERT_OK(replica->DeleteCheckpoint("a"));
  ASSERT_OK(writer_->Close());
  EXPECT_EQ(TableObjects(), live + kept);
  OpenWriter();  // deletes what is due before it returns
  EXPECT_EQ(TableObjects(), live);
  EXPECT_EQ(ScanAll(writer_.get()), model_);
}

// A clone copies the checkpoint that it starts from, which the writer does
// not know of; deleting the original finds the copy.
TEST_F(CheckpointTest, CopyMadeBeforeTheDeletionKeepsTheTables) {
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  const KVMap at_a = model_;
  Write(300, 2);
  ASSERT_OK(writer_->CompactAll());
  std::string data;
  ASSERT_OK(store_->Get(std::string(kPrefix) + "checkpoint/a", &data));
  ASSERT_OK(store_->Put(std::string(kPrefix) + "checkpoint/copy", data));
  ASSERT_OK(writer_->DeleteCheckpoint("a"));
  ASSERT_OK(writer_->Close());
  EXPECT_EQ(ReadCheckpoint("copy"), at_a);
}

// A writer that has been taken over writes its checkpoint after the next
// writer listed them: the next one does not keep its tables, so it goes.
TEST_F(CheckpointTest, WriterTakenOverDeletesTheCheckpointItWrote) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->FlushMemTable());
  Options next_options = options_;
  next_options.object_store = store_.get();
  std::unique_ptr<StorageEngine> next;
  const std::string key = std::string(kPrefix) + "checkpoint/a";
  writer_store_.SetHook([&](ObjectOp op, const std::string& k) {
    if (op == ObjectOp::kWrite && k == key && !next) {
      EXPECT_OK(StorageEngine::Open("", next_options, &next));
    }
  });
  EXPECT_FENCED(writer_->CreateCheckpoint("a"));
  ASSERT_NE(next, nullptr);
  std::vector<std::string> names;
  ASSERT_OK(next->ListCheckpoints(&names));
  EXPECT_TRUE(names.empty());
  EXPECT_FENCED(writer_->Put("k", "v"));
  writer_.reset();  // before next, which the hook uses
  EXPECT_EQ(ScanAll(next.get()), model_);
}

// After it wrote the checkpoint, the writer looks for a newer manifest: of
// another writer, which has taken the database over. One that its own
// background thread wrote meanwhile, for a flush, is none.
TEST_F(CheckpointTest, FlushDuringTheCheckForANewerWriterDoesNotFence) {
  OpenWriter();
  Write(100, 1);
  const KVMap at_a = model_;
  int flushes = 0;
  BeforeTheCheckForANewerWriter([&] {
    ++flushes;
    ASSERT_OK(writer_->Put("later", "1"));
    ASSERT_OK(writer_->FlushMemTable());
  });
  EXPECT_OK(writer_->CreateCheckpoint("a"));
  writer_store_.SetHook(nullptr);
  EXPECT_EQ(flushes, 1);
  EXPECT_EQ(ReadCheckpoint("a"), at_a);
  model_["later"] = "1";
  Write(100, 2);  // not fenced
  ASSERT_OK(writer_->FlushMemTable());
  EXPECT_EQ(ScanAll(writer_.get()), model_);
}

// Its own manifest does not hide the one of another writer after it.
TEST_F(CheckpointTest, TakeoverAfterAFlushDuringTheCheckIsFoundOut) {
  OpenWriter();
  Write(100, 1);
  Options next_options = options_;
  next_options.object_store = store_.get();
  std::unique_ptr<StorageEngine> next;
  BeforeTheCheckForANewerWriter([&] {
    ASSERT_OK(writer_->Put("later", "1"));
    ASSERT_OK(writer_->FlushMemTable());
    ASSERT_OK(StorageEngine::Open("", next_options, &next));
  });
  EXPECT_FENCED(writer_->CreateCheckpoint("a"));
  writer_store_.SetHook(nullptr);
  ASSERT_NE(next, nullptr);
  std::vector<std::string> names;
  ASSERT_OK(next->ListCheckpoints(&names));
  EXPECT_TRUE(names.empty());
  model_["later"] = "1";
  EXPECT_EQ(ScanAll(next.get()), model_);
}

// A write that failed with nobody knowing whether it took effect: its
// tables stay, and a later attempt under the same name succeeds.
TEST_F(CheckpointTest, FailedAttemptKeepsItsTablesUntilOneSucceeds) {
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->FlushMemTable());
  // No WAL object may be on its way: its failure would stop the writer.
  ASSERT_OK(writer_->Sync());
  writer_store_.SetFailing(ObjectOp::kWrite, true);
  writer_store_.SetFailing(ObjectOp::kRead, true);  // nobody can tell
  EXPECT_IO_ERROR(writer_->CreateCheckpoint("a"));
  writer_store_.ClearFaults();
  std::vector<std::string> names;
  ASSERT_OK(writer_->ListCheckpoints(&names));
  EXPECT_TRUE(names.empty());

  Write(300, 2);
  ASSERT_OK(writer_->CompactAll());
  const size_t live = LiveTables();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_GT(TableObjects(), live) << "the tables of the attempt stay";

  ASSERT_OK(writer_->CreateCheckpoint("a"));
  EXPECT_TRUE(Eventually([&] { return TableObjects() == live; }));
  EXPECT_EQ(ReadCheckpoint("a"), model_);
}

// The garbage thread lists the checkpoints once in a while, and lets go of
// the ones that are gone. An attempt that failed is not listed, but its
// write may still arrive: the listings, and the deletion of another
// checkpoint, do not let its tables go. Its own deletion does.
TEST_F(CheckpointTest, FailedAttemptOutlivesTheListingsUntilItIsDeleted) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->CreateCheckpoint("other"));
  Write(300, 2);
  ASSERT_OK(writer_->FlushMemTable());
  ASSERT_OK(writer_->Sync());  // as above
  writer_store_.SetFailing(ObjectOp::kWrite, true);
  writer_store_.SetFailing(ObjectOp::kRead, true);
  EXPECT_IO_ERROR(writer_->CreateCheckpoint("a"));
  writer_store_.ClearFaults();
  Write(300, 3);
  ASSERT_OK(writer_->CompactAll());
  const size_t live = LiveTables();
  ASSERT_OK(writer_->DeleteCheckpoint("other"));

  // The second listing starts once the garbage was collected after the
  // first.
  std::atomic<int> listings{0};
  writer_store_.SetHook([&](ObjectOp op, const std::string& prefix) {
    if (op == ObjectOp::kList &&
        prefix == std::string(kPrefix) + "checkpoint/") {
      ++listings;
    }
  });
  EXPECT_TRUE(Eventually([&] { return listings.load() >= 2; }));
  writer_store_.SetHook(nullptr);
  EXPECT_GT(TableObjects(), live);

  ASSERT_OK(writer_->DeleteCheckpoint("a"));
  EXPECT_TRUE(Eventually([&] { return TableObjects() == live; }));
  EXPECT_EQ(ScanAll(writer_.get()), model_);
}

TEST_F(CheckpointTest, LostAnswerOfTheWriteIsFoundOut) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->FlushMemTable());
  writer_store_.SetFailing(ObjectOp::kWrite, true);
  writer_store_.SetLoseAnswers(true);  // it takes effect all the same
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  writer_store_.ClearFaults();
  EXPECT_ALREADY_EXISTS(writer_->CreateCheckpoint("a"));
  EXPECT_EQ(ReadCheckpoint("a"), model_);
}

// The writer cannot tell which tables a damaged checkpoint keeps: it does
// not open until the checkpoint is deleted, which a replica can do.
TEST_F(CheckpointTest, DamagedCheckpointStopsTheWriterUntilItIsDeleted) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->Close());
  writer_.reset();
  const std::string key = std::string(kPrefix) + "checkpoint/bad";
  ASSERT_OK(store_->Put(key, "not a checkpoint"));
  std::unique_ptr<StorageEngine> db;
  const Status s = StorageEngine::Open("", options_, &db);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(key), std::string::npos) << s.to_string();
  EXPECT_CORRUPTION(OpenCheckpoint("bad", &db));

  ASSERT_OK(StorageEngine::Open("", ReplicaOptions(), &db));
  ASSERT_OK(db->DeleteCheckpoint("bad"));
  OpenWriter();
  EXPECT_EQ(ScanAll(writer_.get()), model_);
}

// A manifest object that is not the whole state of a checkpoint, and a
// checkpoint whose tables are gone, are damaged too.
TEST_F(CheckpointTest, CheckpointThatIsNoStateOrLacksItsTablesIsCorruption) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  ASSERT_OK(writer_->Close());
  writer_.reset();
  const std::string key = std::string(kPrefix) + "checkpoint/a";
  std::string data;
  ASSERT_OK(store_->Get(key, &data));
  VersionEdit state;
  ASSERT_OK(DecodeManifestObject(data, &state));
  std::vector<VersionEdit> bad(3, state);
  bad[0].garbage.push_back(GarbageEntry{GarbageKind::kManifest, 1, 1, 0});
  bad[1].writer.reset();
  bad[2].external_tables.push_back(
      ExternalTable{FileNumber(1000), 7, FileNumber(3)});  // no origin 7
  std::unique_ptr<StorageEngine> db;
  for (size_t i = 0; i < bad.size(); ++i) {
    ASSERT_OK(store_->Put(key, EncodeManifestObject(bad[i])));
    const Status s = OpenCheckpoint("a", &db);
    EXPECT_CORRUPTION(s) << i;
    EXPECT_NE(s.message().find(key), std::string::npos) << s.to_string();
  }

  ASSERT_OK(store_->Put(key, data));
  std::vector<ObjectInfo> tables;
  ASSERT_OK(store_->List(std::string(kPrefix) + "sst/", "", &tables));
  ASSERT_FALSE(tables.empty());
  for (const ObjectInfo& table : tables) {
    ASSERT_OK(store_->Delete(table.key));
  }
  const Status s = OpenCheckpoint("a", &db);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(key), std::string::npos) << s.to_string();
}

// Another process wrote a checkpoint under the name before the writer
// listed it: AlreadyExists, and the writer keeps the tables that it names.
TEST_F(CheckpointTest, NameThatAnotherProcessTookIsAlreadyExists) {
  OpenWriter();
  Write(300, 1);
  ASSERT_OK(writer_->FlushMemTable());
  const KVMap at_b = model_;
  // An earlier state as a checkpoint: a manifest without its garbage. (The
  // writer takes its own current state, written already, for the answer to
  // its write that was lost.)
  std::vector<uint64_t> manifests;
  ASSERT_OK(ListLogObjects(*store_, ManifestObjectDir(kPrefix), 0, &manifests));
  std::string data;
  ASSERT_OK(store_->Get(ManifestObjectKey(kPrefix, manifests.back()), &data));
  VersionEdit state;
  ASSERT_OK(DecodeManifestObject(data, &state));
  state.garbage.clear();
  Write(300, 2);
  ASSERT_OK(writer_->FlushMemTable());
  ASSERT_OK(store_->Put(std::string(kPrefix) + "checkpoint/b",
                        EncodeManifestObject(state)));

  EXPECT_ALREADY_EXISTS(writer_->CreateCheckpoint("b"));
  Write(300, 3);
  ASSERT_OK(writer_->CompactAll());  // the tables of b are garbage now
  EXPECT_EQ(ReadCheckpoint("b"), at_b);
  EXPECT_EQ(ScanAll(writer_.get()), model_);
}

// A checkpoint deleted between the listing at Open and its read is gone:
// Open goes on without it.
TEST_F(CheckpointTest, CheckpointDeletedWhileTheWriterListsThemIsGone) {
  OpenWriter();
  Write(100, 1);
  ASSERT_OK(writer_->CreateCheckpoint("a"));
  ASSERT_OK(writer_->Close());
  writer_.reset();
  const std::string key = std::string(kPrefix) + "checkpoint/a";
  writer_store_.SetHook([&](ObjectOp op, const std::string& k) {
    if (op == ObjectOp::kRead && k == key) {
      EXPECT_OK(store_->Delete(key));
    }
  });
  OpenWriter();
  writer_store_.SetHook(nullptr);
  std::vector<std::string> names;
  ASSERT_OK(writer_->ListCheckpoints(&names));
  EXPECT_TRUE(names.empty());
  EXPECT_EQ(ScanAll(writer_.get()), model_);
}

// Writes go on while checkpoints are made: each holds the writes that
// returned before its call, and no later write without the ones before it.
TEST_F(CheckpointTest, CheckpointsWhileWritesGoOnHoldAPrefixOfThem) {
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 8;
  OpenWriter();
  constexpr int kWrites = 3000;
  std::atomic<int> written{0};
  std::thread writer([&] {
    for (int i = 0; i < kWrites; ++i) {
      ASSERT_OK(writer_->Put(test::NumberKey(i), std::string(50, 'v')));
      written.store(i + 1);
    }
  });
  std::vector<int> before;
  for (int c = 0; c < 5; ++c) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    before.push_back(written.load());
    // Not ASSERT: the thread has to be joined.
    EXPECT_OK(writer_->CreateCheckpoint("c" + std::to_string(c)));
  }
  writer.join();
  for (int c = 0; c < 5; ++c) {
    const KVMap seen = ReadCheckpoint("c" + std::to_string(c));
    EXPECT_GE(seen.size(), static_cast<size_t>(before[c])) << c;
    int expected = 0;
    for (const auto& [key, value] : seen) {
      ASSERT_EQ(key, test::NumberKey(expected++)) << "checkpoint " << c;
    }
  }
}

}  // namespace
}  // namespace lsm
