// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// WriteBatch and StorageEngine::Write: the writes of a batch take effect
// together, for readers and for recovery.
#include "lsm/write_batch.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine_fixtures.h"
#include "fault_env.h"
#include "lsm/db.h"
#include "test_util.h"
#include "wal/log_format.h"

namespace lsm {
namespace {

using test::EngineTest;
using test::FaultOp;
using test::FileImage;
using test::kDb;
using test::KVMap;
using test::LoadFiles;
using test::NewestLog;
using test::SaveFiles;
using test::ScanAll;

// What Iterate hands over, one line per write.
class Recorder : public WriteBatch::Handler {
 public:
  void Put(std::string_view key, std::string_view value) override {
    writes.push_back("put " + std::string(key) + "=" + std::string(value));
  }
  void Delete(std::string_view key) override {
    writes.push_back("delete " + std::string(key));
  }
  std::vector<std::string> writes;
};

std::vector<std::string> WritesOf(const WriteBatch& batch) {
  Recorder recorder;
  batch.Iterate(recorder);
  return recorder.writes;
}

// ================================================================ WriteBatch

TEST(WriteBatchTest, NewBatchIsEmpty) {
  const WriteBatch batch;
  EXPECT_TRUE(batch.Empty());
  EXPECT_EQ(batch.Count(), 0u);
  EXPECT_EQ(batch.ByteSize(), 4u);
  EXPECT_TRUE(WritesOf(batch).empty());
}

TEST(WriteBatchTest, WritesKeepTheirOrder) {
  WriteBatch batch;
  ASSERT_OK(batch.Put("b", "2"));
  ASSERT_OK(batch.Delete("a"));
  ASSERT_OK(batch.Put("a", ""));
  ASSERT_OK(batch.Put("", "empty key"));
  ASSERT_OK(batch.Delete(""));
  EXPECT_FALSE(batch.Empty());
  EXPECT_EQ(batch.Count(), 5u);
  EXPECT_EQ(WritesOf(batch),
            (std::vector<std::string>{"put b=2", "delete a",
                                      "put a=", "put =empty key", "delete "}));
}

TEST(WriteBatchTest, KeysAndValuesMayHoldAnyByte) {
  const std::string key("k\0\xff", 3);
  const std::string value("\0v\x80", 3);
  WriteBatch batch;
  ASSERT_OK(batch.Put(key, value));
  ASSERT_OK(batch.Delete(key));
  EXPECT_EQ(WritesOf(batch), (std::vector<std::string>{
                                 "put " + key + "=" + value, "delete " + key}));
}

// The encoding of log_format.h: a count, then 9 bytes per write before its
// key and value.
TEST(WriteBatchTest, ByteSizeIsTheSizeOfTheEncoding) {
  WriteBatch batch;
  ASSERT_OK(batch.Put("key", "value"));
  EXPECT_EQ(batch.ByteSize(), 4u + 9 + 3 + 5);
  ASSERT_OK(batch.Delete("ab"));
  EXPECT_EQ(batch.ByteSize(), 4u + 9 + 3 + 5 + 9 + 2);
}

TEST(WriteBatchTest, ClearRemovesEveryWrite) {
  WriteBatch batch;
  ASSERT_OK(batch.Put("a", "1"));
  ASSERT_OK(batch.Delete("b"));
  batch.Clear();
  EXPECT_TRUE(batch.Empty());
  EXPECT_EQ(batch.ByteSize(), 4u);
  EXPECT_TRUE(WritesOf(batch).empty());
  ASSERT_OK(batch.Put("c", "3"));
  EXPECT_EQ(WritesOf(batch), (std::vector<std::string>{"put c=3"}));
}

TEST(WriteBatchTest, CopiesAreIndependent) {
  WriteBatch a;
  ASSERT_OK(a.Put("k", "1"));
  WriteBatch b = a;
  ASSERT_OK(b.Delete("k"));
  EXPECT_EQ(WritesOf(a), (std::vector<std::string>{"put k=1"}));
  EXPECT_EQ(WritesOf(b), (std::vector<std::string>{"put k=1", "delete k"}));
  const WriteBatch c = std::move(b);
  EXPECT_EQ(c.Count(), 2u);
  a = c;
  EXPECT_EQ(WritesOf(a), WritesOf(c));
}

TEST(WriteBatchTest, WriteAboveTheEntryLimitsIsRefusedAndChangesNothing) {
  WriteBatch batch;
  ASSERT_OK(batch.Put("k", "v"));
  const size_t size = batch.ByteSize();
  const std::string max_key(kMaxKeySize, 'k');
  EXPECT_INVALID_ARGUMENT(batch.Put(max_key + "k", "v"));
  EXPECT_INVALID_ARGUMENT(batch.Delete(max_key + "k"));
  EXPECT_INVALID_ARGUMENT(batch.Put("k", std::string(kMaxValueSize + 1, 'v')));
  EXPECT_EQ(batch.Count(), 1u);
  EXPECT_EQ(batch.ByteSize(), size);
  ASSERT_OK(batch.Put(max_key, "v"));
  ASSERT_OK(batch.Delete(max_key));
  EXPECT_EQ(batch.Count(), 3u);
}

// Four values of the largest size, and one more write that leaves exactly 9
// bytes of kMaxBatchSize: the size of a write with an empty key and no value.
WriteBatch BatchWithNineBytesLeft() {
  WriteBatch batch;
  const std::string value(kMaxValueSize, 'v');
  for (int i = 0; i < 4; ++i) {
    EXPECT_OK(batch.Put("", value));
  }
  const size_t rest = kMaxBatchSize - batch.ByteSize();
  EXPECT_LT(rest, kMaxValueSize);
  EXPECT_INVALID_ARGUMENT(batch.Put("", std::string(rest - 9 + 1, 'v')));
  EXPECT_OK(batch.Put("", std::string(rest - 18, 'v')));
  EXPECT_EQ(batch.ByteSize(), kMaxBatchSize - 9);
  // Ten bytes do not fit.
  EXPECT_INVALID_ARGUMENT(batch.Put("", "v"));
  EXPECT_INVALID_ARGUMENT(batch.Put("k", ""));
  EXPECT_INVALID_ARGUMENT(batch.Delete("k"));
  EXPECT_EQ(batch.Count(), 5u);
  return batch;
}

TEST(WriteBatchTest, PutUpToExactlyTheBatchSizeLimitIsAccepted) {
  WriteBatch batch = BatchWithNineBytesLeft();
  ASSERT_OK(batch.Put("", ""));
  EXPECT_EQ(batch.ByteSize(), kMaxBatchSize);
  EXPECT_INVALID_ARGUMENT(batch.Put("", ""));
  EXPECT_INVALID_ARGUMENT(batch.Delete(""));
  EXPECT_EQ(batch.Count(), 6u);
}

TEST(WriteBatchTest, DeleteUpToExactlyTheBatchSizeLimitIsAccepted) {
  WriteBatch batch = BatchWithNineBytesLeft();
  ASSERT_OK(batch.Delete(""));
  EXPECT_EQ(batch.ByteSize(), kMaxBatchSize);
  EXPECT_INVALID_ARGUMENT(batch.Delete(""));
  EXPECT_INVALID_ARGUMENT(batch.Put("", ""));
  EXPECT_EQ(batch.Count(), 6u);
}

// ===================================================== StorageEngine::Write

WriteBatch Batch(const std::vector<std::pair<std::string, std::string>>& puts,
                 const std::vector<std::string>& deletes = {}) {
  WriteBatch batch;
  for (const auto& [key, value] : puts) {
    EXPECT_OK(batch.Put(key, value));
  }
  for (const auto& key : deletes) {
    EXPECT_OK(batch.Delete(key));
  }
  return batch;
}

uint64_t SizeOf(Env* env, const std::string& fname) {
  uint64_t size = 0;
  EXPECT_OK(env->GetFileSize(fname, &size));
  return size;
}

TEST_F(EngineTest, WriteAppliesTheBatchInOrder) {
  Open();
  ASSERT_OK(db_->Put("a", "old"));
  WriteBatch batch;
  ASSERT_OK(batch.Put("b", "1"));
  ASSERT_OK(batch.Delete("a"));
  ASSERT_OK(batch.Put("c", "2"));
  ASSERT_OK(batch.Put("b", "3"));  // the later write to a key wins
  ASSERT_OK(batch.Delete("d"));
  ASSERT_OK(db_->Write(batch));
  const KVMap expected = {{"b", "3"}, {"c", "2"}};
  EXPECT_EQ(ScanAll(db_.get()), expected);
  EXPECT_EQ(Get("a"), "NOT_FOUND");
  EXPECT_EQ(Get("b"), "3");
  // One sequence number for each write.
  EXPECT_EQ(db_->GetStats().last_sequence, 6u);
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), expected);
  EXPECT_EQ(db_->GetStats().last_sequence, 6u);
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(ScanAll(db_.get()), expected);
}

TEST_F(EngineTest, BatchWithOneWriteIsLikeThatWrite) {
  Open();
  ASSERT_OK(db_->Write(Batch({{"a", "1"}})));
  ASSERT_OK(db_->Write(Batch({}, {"a"})));
  ASSERT_OK(db_->Write(Batch({{"b", "2"}})));
  EXPECT_EQ(db_->GetStats().last_sequence, 3u);
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"b", "2"}}));
}

TEST_F(EngineTest, EmptyBatchWritesNothing) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  const std::string log = NewestLog(env_.get());
  const uint64_t size = SizeOf(env_.get(), log);
  ASSERT_OK(db_->Write(WriteBatch()));
  EXPECT_EQ(db_->GetStats().last_sequence, 1u);
  EXPECT_EQ(SizeOf(env_.get(), log), size);
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"a", "1"}}));
}

TEST_F(EngineTest, WriteAfterCloseIsInvalidArgument) {
  Open();
  ASSERT_OK(db_->Close());
  EXPECT_INVALID_ARGUMENT(db_->Write(Batch({{"a", "1"}})));
  EXPECT_INVALID_ARGUMENT(db_->Write(WriteBatch()));
}

TEST_F(EngineTest, BatchesAndSingleWritesKeepOneOrder) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Write(Batch({{"a", "2"}, {"b", "2"}})));
  ASSERT_OK(db_->Delete("b"));
  ASSERT_OK(db_->Write(Batch({{"c", "3"}}, {"a"})));
  ASSERT_OK(db_->Put("a", "4"));
  const KVMap expected = {{"a", "4"}, {"c", "3"}};
  EXPECT_EQ(ScanAll(db_.get()), expected);
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), expected);
  EXPECT_EQ(db_->GetStats().last_sequence, 7u);
}

// An iterator reads a snapshot: a batch written after it is not there, not
// even in part.
TEST_F(EngineTest, IteratorMadeBeforeABatchSeesNoneOfIt) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  auto it = db_->NewIterator();
  ASSERT_OK(db_->Write(Batch({{"a", "2"}, {"b", "2"}}, {"c"})));
  it->SeekToFirst();
  EXPECT_EQ(test::Collect(it.get()), (KVMap{{"a", "1"}}));
}

// A batch larger than the write buffer goes into one MemTable, which is
// flushed after it.
TEST_F(EngineTest, BatchLargerThanTheWriteBuffer) {
  options_.write_buffer_size = kMinWriteBufferSize;
  Open();
  KVMap expected;
  WriteBatch batch;
  for (int i = 0; i < 100; ++i) {
    expected[test::NumberKey(i)] =
        std::string(50, static_cast<char>('a' + i % 26));
    ASSERT_OK(batch.Put(test::NumberKey(i), expected[test::NumberKey(i)]));
  }
  ASSERT_GT(batch.ByteSize(), 4 * kMinWriteBufferSize);
  ASSERT_OK(db_->Write(batch));
  ASSERT_OK(db_->Put("after", "x"));  // switches the full MemTable
  expected["after"] = "x";
  EXPECT_EQ(ScanAll(db_.get()), expected);
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), expected);
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(ScanAll(db_.get()), expected);
  ASSERT_OK(db_->CheckInvariants());
}

// With sync_wal a batch is one record and one fsync.
TEST_F(EngineTest, SyncedBatchIsSyncedOnce) {
  options_.env = &fault_;
  options_.sync_wal = true;
  Open();
  WriteBatch batch;
  for (int i = 0; i < 20; ++i) {
    ASSERT_OK(batch.Put(test::NumberKey(i), "v"));
  }
  const uint64_t syncs = fault_.sync_calls();
  ASSERT_OK(db_->Write(batch));
  EXPECT_EQ(fault_.sync_calls(), syncs + 1);
  ASSERT_OK(db_->Put("one", "v"));
  EXPECT_EQ(fault_.sync_calls(), syncs + 2);
}

// The disk fills up in the middle of the record of a batch: the write fails,
// every later write returns the error, and the next Open recovers the writes
// before the batch and nothing of it.
TEST_F(EngineTest, BatchCutByAFullDiskIsLostWhole) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("before", "1"));
  const WriteBatch batch = Batch({{"a", "1"}, {"b", "2"}, {"c", "3"}});
  fault_.SetWriteBudget(30);
  EXPECT_IO_ERROR(db_->Write(batch));
  fault_.ClearFaults();
  EXPECT_IO_ERROR(db_->Write(batch));
  EXPECT_IO_ERROR(db_->Write(WriteBatch()));
  EXPECT_IO_ERROR(db_->Put("after", "2"));
  EXPECT_EQ(Get("a"), "NOT_FOUND");
  EXPECT_IO_ERROR(db_->Close());
  Open();
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"before", "1"}}));
}

// A batch that could not be logged is not visible and takes no sequence
// numbers.
TEST_F(EngineTest, BatchWhoseLogWriteFailedIsNotVisible) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  fault_.SetFailing(FaultOp::kAppend, true);
  EXPECT_IO_ERROR(db_->Write(Batch({{"a", "2"}, {"b", "2"}})));
  fault_.ClearFaults();
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"a", "1"}}));
  EXPECT_EQ(db_->GetStats().last_sequence, 1u);
}

// Cut the WAL at every byte (a crash while writing): each record, one write
// or a whole batch, is recovered completely or not at all.
TEST_F(EngineTest, TornBatchIsRecoveredWholeOrNotAtAll) {
  const std::vector<WriteBatch> records = {
      Batch({{"a", "1"}}), Batch({{"b", "2"}, {"c", "3"}}, {"a"}),
      Batch({{"d", "4"}}), Batch({{"e", "5"}, {"b", "6"}})};
  Open();
  ASSERT_OK(db_->Put("first", "0"));
  for (const WriteBatch& batch : records) {
    ASSERT_OK(db_->Write(batch));
  }
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string log = NewestLog(env_.get());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), log, &contents));
  const FileImage saved = SaveFiles(env_.get(), kDb);
  // Where each record ends, and the state after it.
  std::vector<std::pair<size_t, KVMap>> ends;
  size_t end = wal::kFileHeaderSize + wal::kHeaderSize + 5 + 1;
  KVMap state = {{"first", "0"}};
  ends.emplace_back(end, state);
  for (const WriteBatch& batch : records) {
    end += wal::kHeaderSize + batch.ByteSize();
    struct Apply : WriteBatch::Handler {
      explicit Apply(KVMap* m) : map(m) {}
      void Put(std::string_view k, std::string_view v) override {
        (*map)[std::string(k)] = std::string(v);
      }
      void Delete(std::string_view k) override { map->erase(std::string(k)); }
      KVMap* map;
    } apply(&state);
    batch.Iterate(apply);
    ends.emplace_back(end, state);
  }
  ASSERT_EQ(end, contents.size());

  for (size_t cut = 0; cut <= contents.size(); ++cut) {
    db_.reset();
    env_ = NewMemEnv();
    options_.env = env_.get();
    LoadFiles(env_.get(), kDb, saved);
    ASSERT_OK(
        WriteStringToFile(env_.get(), contents.substr(0, cut), log, false));
    Open();
    KVMap expected;
    for (const auto& [record_end, after] : ends) {
      if (record_end <= cut) {
        expected = after;
      }
    }
    ASSERT_EQ(ScanAll(db_.get()), expected) << "cut " << cut;
  }
}

}  // namespace
}  // namespace lsm
