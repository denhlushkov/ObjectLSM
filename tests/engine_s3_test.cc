// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A database without a directory in an S3 bucket (phase 5): the engine on
// the S3 store, on the fake service in process, over TCP with libcurl, and
// on a real service if one is configured (tests/s3_test_stores.h). Then each
// request of a workload fails in turn, in each way a network or S3 fails:
// the store's retries hide every failure, the lost answers of conditional
// writes included, so every call succeeds and nothing is lost.
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "crash_workload.h"
#include "engine_fixtures.h"
#include "fake_s3.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "s3_test_stores.h"
#include "test_util.h"

namespace lsm {
namespace {

using test::ApplyOp;
using test::Execute;
using test::FakeS3;
using test::HttpFault;
using test::KVMap;
using test::ScanAll;
using test::WorkOp;

Options EngineOptions(ObjectStore* store) {
  Options options = test::SmallOptions(nullptr);
  options.object_store = store;
  options.object_prefix = "db/";
  options.sync_wal = true;
  options.wal_upload_interval_ms = 0;
  options.object_gc_delay_ms = 0;
  return options;
}

Status OpenDiskless(const Options& options,
                    std::unique_ptr<StorageEngine>* db) {
  return StorageEngine::Open("", options, db);
}

class EngineS3Test : public ::testing::TestWithParam<std::string> {};

INSTANTIATE_TEST_SUITE_P(Stores, EngineS3Test,
                         ::testing::ValuesIn(test::S3TestStoreKinds()),
                         [](const auto& param) {
                           std::string name = param.param;
                           std::replace(name.begin(), name.end(), '-', '_');
                           return name;
                         });

TEST_P(EngineS3Test, WorkloadSurvivesReopen) {
  test::S3TestStore s3;
  ASSERT_OK(test::OpenS3TestStore(GetParam(), size_t{5} << 20, &s3));
  Options options = EngineOptions(s3.store.get());
  KVMap model;
  {
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(OpenDiskless(options, &db));
    for (const WorkOp& op : test::CrashWorkload(150)) {
      ASSERT_OK(Execute(db.get(), op));
      ApplyOp(&model, op);
    }
    EXPECT_EQ(ScanAll(db.get()), model);
    ASSERT_OK(db->Close());
  }
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(OpenDiskless(options, &db));
  EXPECT_EQ(ScanAll(db.get()), model);
  ASSERT_OK(db->CheckInvariants());
  // A second writer takes over; the first is fenced.
  std::unique_ptr<StorageEngine> next;
  ASSERT_OK(OpenDiskless(options, &next));
  EXPECT_FENCED(db->Put("k", "v"));
  ASSERT_OK(next->Put("k", "v"));
  model["k"] = "v";
  ASSERT_OK(next->Close());
  db.reset();
  ASSERT_OK(OpenDiskless(options, &db));
  EXPECT_EQ(ScanAll(db.get()), model);
  ASSERT_OK(db->Close());
}

TEST_P(EngineS3Test, ConditionalWritesAreHonoured) {
  test::S3TestStore s3;
  ASSERT_OK(test::OpenS3TestStore(GetParam(), size_t{5} << 20, &s3));
  EXPECT_OK(CheckConditionalWrites(*s3.store, "probe"));
}

// ---------------------------------------------------------------- failures

struct FaultRun {
  int requests = 0;  // after Open, until Close returned
  std::vector<std::string> failures;
};

// Opens a database on a fresh fake service, runs the workload with request
// `k` (from 0, counted after Open) failing with `fault`, closes, reopens,
// and checks every write.
FaultRun RunWithFault(const std::vector<WorkOp>& ops, int k, HttpFault fault) {
  FaultRun run;
  auto fake = std::make_shared<FakeS3>();
  fake->CreateBucket("bucket");
  S3Options s3_options;
  s3_options.endpoint = "http://s3.test";
  s3_options.bucket = "bucket";
  s3_options.credentials = {"AKIDFAKE", "fake/secret+key", ""};
  s3_options.http = fake;
  s3_options.part_size = kMinS3PartSize;
  s3_options.max_attempts = 3;
  s3::StoreHooks hooks;
  hooks.sleep = [](int) {};
  std::unique_ptr<ObjectStore> store;
  Status s = s3::NewS3ObjectStore(s3_options, hooks, &store);
  if (!s.ok()) {
    run.failures.push_back("store: " + s.to_string());
    return run;
  }
  const Options options = EngineOptions(store.get());
  std::unique_ptr<StorageEngine> db;
  s = OpenDiskless(options, &db);
  if (!s.ok()) {
    run.failures.push_back("open: " + s.to_string());
    return run;
  }
  std::atomic<int> requests{0};
  fake->SetFault([&requests, k, fault](const HttpRequest&, int i) {
    requests.fetch_add(1);
    return i == k ? fault : HttpFault::kNone;
  });
  KVMap model;
  for (size_t i = 0; i < ops.size(); ++i) {
    s = Execute(db.get(), ops[i]);
    if (!s.ok()) {
      run.failures.push_back("op " + std::to_string(i) + ": " + s.to_string());
      continue;
    }
    ApplyOp(&model, ops[i]);
  }
  s = db->Close();
  run.requests = requests.load();
  fake->SetFault(nullptr);
  db.reset();
  if (!s.ok()) {
    run.failures.push_back("close: " + s.to_string());
  }
  s = OpenDiskless(options, &db);
  if (!s.ok()) {
    run.failures.push_back("reopen: " + s.to_string());
    return run;
  }
  if (ScanAll(db.get()) != model) {
    run.failures.push_back("the database differs from the model");
  }
  s = db->CheckInvariants();
  if (!s.ok()) {
    run.failures.push_back("invariants: " + s.to_string());
  }
  return run;
}

class EngineS3FaultTest : public ::testing::TestWithParam<HttpFault> {};

INSTANTIATE_TEST_SUITE_P(Faults, EngineS3FaultTest,
                         ::testing::Values(HttpFault::kLoseAnswer,
                                           HttpFault::kRefuse,
                                           HttpFault::kServerError,
                                           HttpFault::kSlowDown),
                         [](const auto& param) -> std::string {
                           switch (param.param) {
                             case HttpFault::kLoseAnswer:
                               return "LostAnswer";
                             case HttpFault::kRefuse:
                               return "Refused";
                             case HttpFault::kServerError:
                               return "ServerError";
                             default:
                               return "SlowDown";
                           }
                         });

TEST_P(EngineS3FaultTest, EveryRequestThatFailsOnceIsRetried) {
  const auto ops = test::CrashWorkload(40);
  const FaultRun clean = RunWithFault(ops, -1, HttpFault::kNone);
  ASSERT_TRUE(clean.failures.empty()) << clean.failures.front();
  ASSERT_GT(clean.requests, 40);
  for (int k = 0; k < clean.requests; ++k) {
    const FaultRun run = RunWithFault(ops, k, GetParam());
    ASSERT_TRUE(run.failures.empty())
        << "request " << k << " of " << clean.requests << ": "
        << run.failures.front();
  }
}

}  // namespace
}  // namespace lsm
