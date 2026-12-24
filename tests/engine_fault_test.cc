// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What survives a crash, a power cut or a failing disk (design doc 6.2, FI-01
// and FI-02): a cut at every point of a workload, on a file system that keeps
// only synced data, and every failed file-system call in turn.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "crash_workload.h"
#include "engine_fixtures.h"
#include "fault_env.h"
#include "lsm/db.h"
#include "test_util.h"

namespace lsm {
namespace {

using test::ApplyOp;
using test::CrashWorkload;
using test::Execute;
using test::FileImage;
using test::GetString;
using test::kDb;
using test::KVMap;
using test::LoadFiles;
using test::ModelAfter;
using test::SaveFiles;
using test::ScanAll;
using test::SmallOptions;
using test::WorkOp;

// ======================================================== Crash workloads

// Opens the database in the image and checks that it is usable: a new
// write survives a further reopen. Returns the recovered contents.
KVMap RecoverImage(const test::PowerCutEnv::Image& image,
                   uint64_t crash_point) {
  auto env = NewMemEnv();
  EXPECT_OK(test::PowerCutEnv::Restore(image, env.get()));
  const Options options = SmallOptions(env.get());
  std::unique_ptr<StorageEngine> db;
  const Status s = StorageEngine::Open(kDb, options, &db);
  EXPECT_OK(s) << "crash point " << crash_point;
  if (!s.ok()) {
    return {{"<open failed>", s.to_string()}};
  }
  const KVMap state = ScanAll(db.get());
  EXPECT_OK(db->CheckInvariants()) << "crash point " << crash_point;
  EXPECT_OK(db->Put("zzz-after-crash", "x"));
  EXPECT_OK(db->Close());
  db.reset();
  EXPECT_OK(StorageEngine::Open(kDb, options, &db));
  if (db) {
    KVMap expected = state;
    expected["zzz-after-crash"] = "x";
    EXPECT_EQ(ScanAll(db.get()), expected) << "crash point " << crash_point;
  }
  return state;
}

// Each test runs for every fate of the data that was not synced.
class EngineCrashTest : public ::testing::TestWithParam<test::Unsynced> {};

INSTANTIATE_TEST_SUITE_P(Unsynced, EngineCrashTest,
                         ::testing::Values(test::Unsynced::kLost,
                                           test::Unsynced::kPrefix,
                                           test::Unsynced::kZeros),
                         [](const auto& param) -> std::string {
                           switch (param.param) {
                             case test::Unsynced::kLost:
                               return "Lost";
                             case test::Unsynced::kPrefix:
                               return "CutAnywhere";
                             case test::Unsynced::kZeros:
                               return "EndsInZeros";
                           }
                           return "";
                         });

// A power cut before each mutating file-system call of a workload with
// sync_wal: recovery returns exactly the acknowledged writes (plus, at
// most, the one write in flight at the cut). Covers flushes, compactions,
// WAL switches and manifest updates.
TEST_P(EngineCrashTest, EveryCrashPointKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(60);
  uint64_t n = 1;
  for (;; ++n) {
    ASSERT_LT(n, 50000u);
    auto base = NewMemEnv();
    test::PowerCutEnv env(base.get(), GetParam(), /*seed=*/n);
    env.SetCrashPoint(n);
    Options options = SmallOptions(&env);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    size_t acked = 0;  // ops that returned before the cut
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
      break;  // this run had fewer than n mutating calls
    }
    const KVMap state = RecoverImage(*image, n);
    const KVMap before = ModelAfter(ops, acked);
    const KVMap after = ModelAfter(ops, acked + 1);
    ASSERT_TRUE(state == before || state == after)
        << "crash point " << n << ", " << acked << " ops acknowledged, "
        << state.size() << " keys recovered, expected " << before.size();
  }
  EXPECT_GT(n, 200u);
}

// Without sync_wal, Sync() is the durability point: after a power cut the
// state is the model after some prefix of the writes that includes every
// write before the last completed Sync().
TEST_P(EngineCrashTest, EveryCrashPointKeepsTheWritesBeforeSync) {
  auto ops = CrashWorkload(60);
  for (size_t i = 0; i < ops.size(); i += 10) {
    ops[i].kind = WorkOp::kFlush;  // a flush also syncs; keep some
  }
  uint64_t n = 1;
  for (;; ++n) {
    ASSERT_LT(n, 50000u);
    auto base = NewMemEnv();
    test::PowerCutEnv env(base.get(), GetParam(), /*seed=*/n);
    env.SetCrashPoint(n);
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, SmallOptions(&env), &db));
    size_t synced = 0;
    for (size_t i = 0; i < ops.size(); ++i) {
      ASSERT_OK(Execute(db.get(), ops[i]));
      if (i % 7 == 6) {
        ASSERT_OK(db->Sync());
        if (env.mutating_ops() < n) {
          synced = i + 1;
        }
      }
    }
    ASSERT_OK(db->Close());
    db.reset();
    const auto image = env.crash_image();
    if (!image) {
      break;
    }
    const KVMap state = RecoverImage(*image, n);
    bool is_prefix = false;
    for (size_t m = synced; m <= ops.size() && !is_prefix; ++m) {
      is_prefix = state == ModelAfter(ops, m);
    }
    ASSERT_TRUE(is_prefix) << "crash point " << n << ", synced through op "
                           << synced;
  }
  EXPECT_GT(n, 100u);
}

TEST(EngineDurabilityTest, SyncCoversWritesOfEarlierMemTables) {
  auto base = NewMemEnv();
  test::PowerCutEnv env(base.get());
  Options options = SmallOptions(&env);
  options.level0_compaction_trigger = 100;
  options.level0_stop_writes_trigger = 101;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  KVMap model;
  for (int i = 0; i < 200; ++i) {
    model[test::NumberKey(i)] = std::string(20, 'v');
    ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
  }
  ASSERT_OK(db->Sync());
  const auto image = env.DurableImage();
  ASSERT_OK(db->Put("unsynced", "x"));
  EXPECT_EQ(RecoverImage(image, 0), model);
  ASSERT_OK(db->Close());
}

// ========================================================= Failed calls

// Fail each file-system call of a workload in turn (a process crash keeps
// everything written). Every operation returns OK or the I/O error; the
// next Open succeeds and returns the acknowledged writes, plus at most the
// write that failed while it was being logged.
TEST(EngineFaultTest, EveryFailedCallKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(40);
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 50000u);
    auto base = NewMemEnv();
    test::FaultInjectionEnv env(base.get());
    Options options = SmallOptions(&env);
    options.sync_wal = true;
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    env.FailNthCall(k);
    KVMap acked;
    std::optional<WorkOp> in_flight;  // failed write that may be logged
    for (const auto& op : ops) {
      const Status s = Execute(db.get(), op);
      if (s.ok()) {
        ApplyOp(&acked, op);
        in_flight.reset();
      } else {
        ASSERT_IO_ERROR(s) << "call " << k << ": " << s.to_string();
        if (!in_flight && test::IsWrite(op)) {
          in_flight = op;
        }
      }
    }
    const Status close_status = db->Close();
    db.reset();
    const bool injected = env.fault_injected();
    env.ClearFaults();
    if (!injected) {
      ASSERT_OK(close_status);
    }

    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "call " << k;
    const KVMap state = ScanAll(db.get());
    KVMap with_in_flight = acked;
    if (in_flight) {
      ApplyOp(&with_in_flight, *in_flight);
    }
    ASSERT_TRUE(state == acked || state == with_in_flight) << "call " << k;
    ASSERT_OK(db->CheckInvariants()) << "call " << k;
    ASSERT_OK(db->Close());  // waits for background work of this session
    // Open removed what the failed session left behind.
    for (const auto& name : test::ListDir(base.get(), kDb)) {
      EXPECT_EQ(name.find(".tmp"), std::string::npos) << "call " << k;
    }
    if (!injected) {
      break;
    }
  }
  EXPECT_GT(k, 200u);
}

// Fail each call of a recovery that replays and flushes several MemTables.
// Open returns the error or succeeds; either way the next Open succeeds
// with every write.
TEST(EngineFaultTest, EveryFailedCallDuringRecoveryIsHarmless) {
  FileImage saved;
  KVMap model;
  {
    auto env = NewMemEnv();
    Options options = SmallOptions(env.get());
    options.write_buffer_size = 1 << 20;  // all in the WAL
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(kDb, options, &db));
    for (int i = 0; i < 50; ++i) {
      model[test::NumberKey(i)] = std::string(40, 'v');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
    ASSERT_OK(db->Close());
    saved = SaveFiles(env.get(), kDb);
  }
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 50000u);
    auto base = NewMemEnv();
    LoadFiles(base.get(), kDb, saved);
    test::FaultInjectionEnv env(base.get());
    Options options = SmallOptions(&env);  // 1 KiB: several flushes
    // No compaction after the recovery: only Open's own calls can fail.
    options.level0_compaction_trigger = 100;
    options.level0_stop_writes_trigger = 101;
    env.FailNthCall(k);
    std::unique_ptr<StorageEngine> db;
    const Status s = StorageEngine::Open(kDb, options, &db);
    const bool injected = env.fault_injected();
    env.ClearFaults();
    if (s.ok()) {
      EXPECT_EQ(ScanAll(db.get()), model) << "call " << k;
      db->Close().IgnoreError();
      db.reset();
    }
    ASSERT_OK(StorageEngine::Open(kDb, options, &db)) << "call " << k;
    ASSERT_EQ(ScanAll(db.get()), model) << "call " << k;
    ASSERT_OK(db->CheckInvariants()) << "call " << k;
    ASSERT_OK(db->Close());
    if (!injected) {
      ASSERT_OK(s);
      break;
    }
  }
  EXPECT_GT(k, 50u);
}

// A flush that fails (disk full) stops further writes with the error; the
// writes stay in the WAL and come back at the next Open.
TEST(EngineFaultTest, FailedFlushStopsWritesAndReopenRecoversThem) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  Options options = SmallOptions(&env);
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(db->Put(test::NumberKey(i), "v"));
  }
  env.SetFaultSuffix(".tmp");  // table files are written as .tmp first
  env.SetFailing(test::FaultOp::kAppend, true);
  const Status flush = db->FlushMemTable();
  EXPECT_IO_ERROR(flush);
  EXPECT_IO_ERROR(db->Put("later", "x"));                   // sticky
  EXPECT_EQ(GetString(db.get(), test::NumberKey(3)), "v");  // reads go on
  EXPECT_IO_ERROR(db->Close());
  db.reset();
  env.ClearFaults();
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(GetString(db.get(), test::NumberKey(i)), "v");
  }
  EXPECT_EQ(GetString(db.get(), "later"), "NOT_FOUND");
}

// A flush that can never succeed: the engine tries it once, says so to every
// later call, and does not run in circles in the background.
TEST(EngineFaultTest, FlushThatAlwaysFailsIsTriedOnce) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, SmallOptions(&env), &db));
  ASSERT_OK(db->Put("k", "v"));
  env.SetFaultSuffix(".tmp");
  env.SetFailing(test::FaultOp::kOpenWrite, true);
  const Status first = db->FlushMemTable();
  EXPECT_IO_ERROR(first);
  const uint64_t calls = env.calls();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(env.calls(), calls) << "the background thread goes on";
  EXPECT_EQ(db->Put("k", "v2"), first);
  EXPECT_EQ(db->Delete("k"), first);
  EXPECT_EQ(db->Sync(), first);
  EXPECT_EQ(db->FlushMemTable(), first);
  EXPECT_EQ(db->CompactAll(), first);
  EXPECT_EQ(GetString(db.get(), "k"), "v");
  EXPECT_EQ(db->GetStats().flushes, 0u);
  EXPECT_EQ(db->Close(), first);
}

// The same for a compaction: the tables that it read stay.
TEST(EngineFaultTest, CompactionThatAlwaysFailsIsTriedOnce) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  Options options = SmallOptions(&env);
  test::TurnOffAutomaticCompaction(&options);
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  for (const char* key : {"a", "b"}) {
    ASSERT_OK(db->Put(key, "v"));
    ASSERT_OK(db->FlushMemTable());
  }
  const FileImage files = SaveFiles(base.get(), kDb);
  env.SetFaultSuffix(".tmp");
  env.SetFailing(test::FaultOp::kOpenWrite, true);
  const Status first = db->CompactAll();
  EXPECT_IO_ERROR(first);
  const uint64_t calls = env.calls();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(env.calls(), calls);
  EXPECT_EQ(db->Put("c", "v"), first);
  EXPECT_EQ(SaveFiles(base.get(), kDb), files);
  EXPECT_EQ(ScanAll(db.get()), (KVMap{{"a", "v"}, {"b", "v"}}));
  EXPECT_EQ(db->GetStats().compactions, 0u);
  EXPECT_EQ(db->Close(), first);
}

// A failed Sync is reported, and the engine stops taking writes: it cannot
// tell what of the WAL is durable. Reads go on, and a reopen recovers what
// the WAL holds.
TEST(EngineFaultTest, FailedSyncIsStickyAndReopenRecovers) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  Options options;
  options.env = &env;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  ASSERT_OK(db->Put("a", "1"));
  ASSERT_OK(db->Sync());
  ASSERT_OK(db->Put("b", "2"));
  env.SetFailSync(true);
  const Status sync = db->Sync();
  EXPECT_IO_ERROR(sync);
  env.ClearFaults();
  EXPECT_IO_ERROR(db->Put("c", "3"));  // sticky
  EXPECT_IO_ERROR(db->Sync());
  EXPECT_EQ(GetString(db.get(), "b"), "2");
  EXPECT_IO_ERROR(db->Close());
  db.reset();
  ASSERT_OK(StorageEngine::Open(kDb, options, &db));
  EXPECT_EQ(GetString(db.get(), "a"), "1");
  EXPECT_EQ(GetString(db.get(), "b"), "2");  // appended before the failure
  EXPECT_EQ(GetString(db.get(), "c"), "NOT_FOUND");
}

}  // namespace
}  // namespace lsm
