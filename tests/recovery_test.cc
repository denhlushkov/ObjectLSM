// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Which WAL files Open replays, and the replay (db/recovery.h): what is
// recovered is the sequence of writes up to some point, without a gap, or the
// answer is Corruption.
#include "db/recovery.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "db/filename.h"
#include "engine_fixtures.h"
#include "fault_env.h"
#include "memtable/memtable.h"
#include "sstable/table_options.h"
#include "table_fixtures.h"
#include "test_util.h"
#include "wal/log_format.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using test::kDb;

// ============================================================== ChooseLogs

std::vector<uint64_t> Numbers(const std::vector<ReplayedLog>& logs) {
  std::vector<uint64_t> out;
  for (const auto& log : logs) {
    out.push_back(log.number.value);
  }
  return out;
}

TEST(ChooseLogsTest, TakesTheLogsFromTheLogNumberOnInOrder) {
  std::vector<ReplayedLog> logs;
  ASSERT_OK(ChooseLogs({"000012.log", "CURRENT", "000004.log", "000009.log",
                        "000011.sst", "000007.log", "MANIFEST-000010"},
                       FileNumber(7), {}, &logs));
  EXPECT_EQ(Numbers(logs), (std::vector<uint64_t>{7, 9, 12}));
}

TEST(ChooseLogsTest, NoLogIsNoError) {
  std::vector<ReplayedLog> logs = {{FileNumber(1), std::nullopt, false}};
  ASSERT_OK(ChooseLogs({"CURRENT"}, FileNumber(3), {}, &logs));
  EXPECT_TRUE(logs.empty());
}

TEST(ChooseLogsTest, FilesOfOtherProgramsAreNoLogs) {
  std::vector<ReplayedLog> logs;
  ASSERT_OK(ChooseLogs({"9.log", "0000009.log", "000009.log.bak", "app.log"},
                       FileNumber(1), {}, &logs));
  EXPECT_TRUE(logs.empty());
}

TEST(ChooseLogsTest, SizesOfClosedLogsComeFromTheManifest) {
  std::vector<ReplayedLog> logs;
  ASSERT_OK(
      ChooseLogs({"000007.log", "000009.log", "000010.log"}, FileNumber(7),
                 {{FileNumber(7), 123}, {FileNumber(9), std::nullopt}}, &logs));
  ASSERT_EQ(logs.size(), 3u);
  EXPECT_EQ(logs[0].final_size, 123u);
  EXPECT_EQ(logs[1].final_size, std::nullopt);
  EXPECT_EQ(logs[2].final_size, std::nullopt);
  EXPECT_FALSE(logs[0].unnamed);
  EXPECT_FALSE(logs[1].unnamed);
  EXPECT_TRUE(logs[2].unnamed);
}

// No live logs at all: a database of an older version if the manifest has a
// log number, one that Open has just created if it has none.
TEST(ChooseLogsTest, ManifestsOfOlderVersionsNameNoLogs) {
  std::vector<ReplayedLog> logs;
  ASSERT_OK(ChooseLogs({"000002.log", "000003.log"}, FileNumber(2), {}, &logs));
  ASSERT_EQ(logs.size(), 2u);
  EXPECT_FALSE(logs[0].unnamed);
  EXPECT_FALSE(logs[1].unnamed);
  ASSERT_OK(ChooseLogs({"000002.log"}, FileNumber(0), {}, &logs));
  ASSERT_EQ(logs.size(), 1u);
  EXPECT_TRUE(logs[0].unnamed);
}

TEST(ChooseLogsTest, MissingNamedLogIsCorruptionWithItsName) {
  for (const auto& size :
       {std::optional<uint64_t>(5), std::optional<uint64_t>()}) {
    std::vector<ReplayedLog> logs;
    const Status s =
        ChooseLogs({"000007.log", "8.log"}, FileNumber(7),
                   {{FileNumber(7), 1}, {FileNumber(8), size}}, &logs);
    EXPECT_CORRUPTION(s);
    EXPECT_NE(s.message().find("000008.log"), std::string::npos) << s;
  }
}

// ============================================================== ReplayLogs

class ReplayLogsTest : public ::testing::Test {
 protected:
  using Puts = std::vector<std::pair<std::string, std::string>>;

  ReplayLogsTest() : env_(NewMemEnv()), icmp_(BytewiseComparator()) {
    options_.env = env_.get();
    EXPECT_OK(env_->CreateDir(kDb));
  }

  // Writes log `number` and returns its size.
  uint64_t WriteLog(uint64_t number, const Puts& puts) {
    std::unique_ptr<WritableFile> file;
    EXPECT_OK(
        env_->NewWritableFile(WalFileName(kDb, FileNumber(number)), &file));
    wal::Writer writer(file.get());
    for (const auto& [k, v] : puts) {
      EXPECT_OK(writer.AddPut(k, v));
    }
    EXPECT_OK(writer.Sync());
    EXPECT_OK(file->Close());
    return writer.bytes_written();
  }
  // Writes log `number` with one BATCH record for each element of batches.
  void WriteBatchLog(uint64_t number, const std::vector<Puts>& batches) {
    std::unique_ptr<WritableFile> file;
    EXPECT_OK(
        env_->NewWritableFile(WalFileName(kDb, FileNumber(number)), &file));
    wal::Writer writer(file.get());
    for (const Puts& puts : batches) {
      std::string batch = wal::EmptyBatch();
      for (const auto& [k, v] : puts) {
        wal::AppendBatchEntry(wal::RecordType::kPut, k, v, &batch);
      }
      EXPECT_OK(writer.AddBatch(batch));
    }
    EXPECT_OK(file->Close());
  }
  void CutLog(uint64_t number, size_t bytes) {
    const std::string fname = WalFileName(kDb, FileNumber(number));
    std::string contents;
    ASSERT_OK(ReadFileToString(env_.get(), fname, &contents));
    ASSERT_GT(contents.size(), bytes);
    contents.resize(contents.size() - bytes);
    ASSERT_OK(WriteStringToFile(env_.get(), contents, fname));
  }
  Status Replay(const std::vector<ReplayedLog>& logs, SequenceNumber last = 0,
                Env* env = nullptr) {
    return ReplayLogs(
        env != nullptr ? *env : *env_, kDb, options_, icmp_, logs, last,
        [this] { return FileNumber(next_number_++); }, &result_);
  }
  // Every "key@sequence=value" of the replayed tables, in table order.
  std::vector<std::string> Recovered() {
    const TableOptions topts = TableOptions::ForEngine(options_, &icmp_);
    std::vector<std::string> out;
    for (const FileMetaData& meta : result_.tables) {
      std::shared_ptr<Table> table;
      EXPECT_OK(test::OpenTable(env_.get(), TableFileName(kDb, meta.number),
                                topts, nullptr, &table));
      if (!table) {
        continue;
      }
      auto it = table->NewIterator();
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
        ParsedInternalKey key;
        EXPECT_TRUE(ParseInternalKey(it->key(), &key));
        out.push_back(std::string(key.user_key) + "@" +
                      std::to_string(key.sequence) + "=" +
                      std::string(it->value()));
      }
    }
    return out;
  }

  static ReplayedLog Open(uint64_t number) {
    return {FileNumber(number), std::nullopt, false};
  }
  static ReplayedLog Closed(uint64_t number, uint64_t size) {
    return {FileNumber(number), size, false};
  }
  static ReplayedLog Unnamed(uint64_t number) {
    return {FileNumber(number), std::nullopt, true};
  }

  std::unique_ptr<Env> env_;
  InternalKeyComparator icmp_;
  Options options_;
  uint64_t next_number_ = 100;
  ReplayResult result_;
};

TEST_F(ReplayLogsTest, SequenceNumbersContinueThroughTheLogs) {
  const uint64_t size = WriteLog(3, {{"a", "1"}, {"b", "2"}});
  WriteLog(5, {{"a", "3"}});
  ASSERT_OK(Replay({Closed(3, size), Open(5)}, /*last=*/10));
  EXPECT_EQ(result_.last_sequence, 13u);
  EXPECT_EQ(Recovered(),
            (std::vector<std::string>{"a@13=3", "a@11=1", "b@12=2"}));
}

TEST_F(ReplayLogsTest, EmptyLogsWriteNoTable) {
  const uint64_t size = WriteLog(3, {});
  WriteLog(4, {});
  ASSERT_OK(WriteStringToFile(env_.get(), "", WalFileName(kDb, FileNumber(5))));
  ASSERT_OK(Replay({Closed(3, size), Open(4), Open(5)}, 7));
  EXPECT_TRUE(result_.tables.empty());
  EXPECT_EQ(result_.last_sequence, 7u);
}

TEST_F(ReplayLogsTest, FullMemTableStartsANewTable) {
  options_.write_buffer_size = kMinWriteBufferSize;
  Puts puts;
  for (int i = 0; i < 30; ++i) {
    puts.emplace_back(test::NumberKey(i), std::string(100, 'v'));
  }
  WriteLog(3, puts);
  ASSERT_OK(Replay({Open(3)}));
  EXPECT_GE(result_.tables.size(), 3u);
  EXPECT_EQ(Recovered().size(), 30u);
}

// The trace of a crash during the last write.
TEST_F(ReplayLogsTest, TornTailOfTheNewestLogIsAccepted) {
  const uint64_t size = WriteLog(3, {{"a", "1"}});
  WriteLog(4, {{"b", "2"}, {"c", "3"}});
  CutLog(4, 1);
  ASSERT_OK(Replay({Closed(3, size), Open(4)}));
  EXPECT_EQ(Recovered(), (std::vector<std::string>{"a@1=1", "b@2=2"}));
}

// A crash between the creation of a log and its first record: the log before
// it was the last one that got writes.
TEST_F(ReplayLogsTest, TornLogFollowedByEmptyLogsIsAccepted) {
  WriteLog(3, {{"a", "1"}, {"b", "2"}});
  CutLog(3, 1);
  WriteLog(4, {});
  ASSERT_OK(Replay({Open(3), Open(4)}));
  EXPECT_EQ(Recovered(), (std::vector<std::string>{"a@1=1"}));
}

// "c" was written after "b": without "b" the recovered state never existed.
TEST_F(ReplayLogsTest, TornLogFollowedByAWriteIsCorruption) {
  WriteLog(3, {{"a", "1"}, {"b", "2"}});
  CutLog(3, 1);
  WriteLog(4, {});
  WriteLog(5, {{"c", "3"}});
  const Status s = Replay({Open(3), Open(4), Open(5)});
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("000003.log"), std::string::npos) << s;
  EXPECT_TRUE(result_.tables.empty());
}

// The manifest names a log before its first record: one that it does not name
// is empty, or the manifest lost its end.
TEST_F(ReplayLogsTest, UnnamedLogMustBeEmpty) {
  WriteLog(3, {{"a", "1"}});
  WriteLog(4, {});
  ASSERT_OK(Replay({Open(3), Unnamed(4)}));
  EXPECT_EQ(Recovered(), (std::vector<std::string>{"a@1=1"}));
  WriteLog(4, {{"b", "2"}});
  const Status s = Replay({Open(3), Unnamed(4)});
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("000004.log"), std::string::npos) << s;
  EXPECT_TRUE(result_.tables.empty());
}

// A closed log that lost whole records ends cleanly: only its size tells.
TEST_F(ReplayLogsTest, ClosedLogOfAnotherSizeIsCorruption) {
  const uint64_t size = WriteLog(3, {{"a", "1"}, {"b", "2"}});
  const uint64_t shorter = WriteLog(3, {{"a", "1"}});
  ASSERT_LT(shorter, size);
  EXPECT_CORRUPTION(Replay({Closed(3, size)}));
  EXPECT_CORRUPTION(Replay({Closed(3, shorter - 1)}));
  EXPECT_OK(Replay({Closed(3, shorter)}));
}

TEST_F(ReplayLogsTest, ClosedLogWithATornTailIsCorruption) {
  const uint64_t size = WriteLog(3, {{"a", "1"}, {"b", "2"}});
  CutLog(3, 1);
  EXPECT_CORRUPTION(Replay({Closed(3, size - 1)}));
}

TEST_F(ReplayLogsTest, DamagedRecordIsCorruptionWithTheFileName) {
  WriteLog(3, {{"a", "1"}, {"b", "2"}});
  const std::string fname = WalFileName(kDb, FileNumber(3));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), fname, &contents));
  contents[wal::kFileHeaderSize + 1] ^= 1;
  ASSERT_OK(WriteStringToFile(env_.get(), contents, fname));
  const Status s = Replay({Open(3)});
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(fname), std::string::npos) << s;
}

TEST_F(ReplayLogsTest, SequenceNumbersDoNotPassTheMaximum) {
  WriteLog(3, {{"a", "1"}, {"b", "2"}});
  EXPECT_CORRUPTION(Replay({Open(3)}, kMaxSequenceNumber - 1));
  EXPECT_OK(Replay({Open(3)}, kMaxSequenceNumber - 2));
  EXPECT_EQ(result_.last_sequence, kMaxSequenceNumber);
}

// ------------------------------------------------------------------ batches

TEST_F(ReplayLogsTest, BatchGetsOneSequenceNumberPerWrite) {
  WriteBatchLog(3, {{{"a", "1"}, {"b", "2"}, {"a", "3"}}, {{"c", "4"}}});
  ASSERT_OK(Replay({Open(3)}, /*last=*/10));
  EXPECT_EQ(result_.last_sequence, 14u);
  EXPECT_EQ(Recovered(),
            (std::vector<std::string>{"a@13=3", "a@11=1", "b@12=2", "c@14=4"}));
}

// A batch is the unit of a crash: one cut short is lost whole.
TEST_F(ReplayLogsTest, BatchCutShortIsLostWhole) {
  WriteBatchLog(3, {{{"a", "1"}}, {{"b", "2"}, {"c", "3"}}});
  CutLog(3, 1);
  ASSERT_OK(Replay({Open(3)}));
  EXPECT_EQ(result_.last_sequence, 1u);
  EXPECT_EQ(Recovered(), (std::vector<std::string>{"a@1=1"}));
}

// Tables are cut between records: each batch is in one table, whatever its
// size.
TEST_F(ReplayLogsTest, BatchIsNotSplitAcrossTables) {
  options_.write_buffer_size = kMinWriteBufferSize;
  std::vector<Puts> batches(2);
  for (int i = 0; i < 30; ++i) {
    batches[0].emplace_back(test::NumberKey(i), std::string(100, 'a'));
    batches[1].emplace_back(test::NumberKey(i), std::string(100, 'b'));
  }
  WriteBatchLog(3, batches);
  ASSERT_OK(Replay({Open(3)}));
  ASSERT_EQ(result_.tables.size(), 2u);
  EXPECT_EQ(Recovered().size(), 60u);
  EXPECT_EQ(result_.last_sequence, 60u);
}

TEST_F(ReplayLogsTest, BatchSequenceNumbersDoNotPassTheMaximum) {
  WriteBatchLog(3, {{{"a", "1"}, {"b", "2"}}});
  EXPECT_CORRUPTION(Replay({Open(3)}, kMaxSequenceNumber - 1));
  EXPECT_TRUE(result_.tables.empty());
  EXPECT_OK(Replay({Open(3)}, kMaxSequenceNumber - 2));
  EXPECT_EQ(result_.last_sequence, kMaxSequenceNumber);
}

// Every file-system call fails in turn; the directory is then as before.
TEST_F(ReplayLogsTest, EveryFailedCallRemovesTheTables) {
  options_.write_buffer_size = kMinWriteBufferSize;
  Puts puts;
  for (int i = 0; i < 30; ++i) {
    puts.emplace_back(test::NumberKey(i), std::string(100, 'v'));
  }
  const uint64_t size = WriteLog(3, puts);
  WriteLog(4, puts);
  const auto files = test::ListDir(env_.get(), kDb);
  test::FaultInjectionEnv faulty(env_.get());
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 2000u);
    faulty.FailNthCall(k);
    const Status s = Replay({Closed(3, size), Open(4)}, 0, &faulty);
    if (!faulty.fault_injected()) {
      ASSERT_OK(s);
      break;
    }
    EXPECT_IO_ERROR(s) << "call " << k;
    EXPECT_TRUE(result_.tables.empty()) << "call " << k;
    EXPECT_EQ(test::ListDir(env_.get(), kDb), files) << "call " << k;
  }
  EXPECT_GT(k, 30u);
}

}  // namespace
}  // namespace lsm
