// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for writing SSTables: the flush of a MemTable (design doc: 3.1,
// FI-02) and the publication of a file (WriteFileAtomically).
#include "db/builder.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "db/filename.h"
#include "fault_env.h"
#include "format/dbformat.h"
#include "memtable/memtable.h"
#include "sstable/table.h"
#include "sstable/table_builder.h"
#include "table_fixtures.h"
#include "test_util.h"

namespace lsm {
namespace {

class BuilderTest : public ::testing::Test {
 protected:
  BuilderTest()
      : base_env_(NewMemEnv()),
        env_(base_env_.get()),
        icmp_(BytewiseComparator()),
        mem_(MemTable::Create(icmp_)) {
    EXPECT_OK(base_env_->CreateDir(kDb));
  }

  TableOptions EngineTableOptions() const {
    return TableOptions::ForEngine(options_, &icmp_);
  }

  // 1000 keys, then an update of key 5 and a delete of key 7.
  void FillMemTable() {
    SequenceNumber seq = 1;
    for (int i = 0; i < 1000; ++i) {
      ASSERT_OK(
          mem_->Put(seq++, test::NumberKey(i), "value" + std::to_string(i)));
    }
    ASSERT_OK(mem_->Put(seq++, test::NumberKey(5), "updated"));
    ASSERT_OK(mem_->Delete(seq++, test::NumberKey(7)));
    mem_->MarkImmutable();
  }

  Status Flush(FileNumber number, std::optional<FileMetaData>* meta) {
    return FlushMemTable(env_, kDb, options_, *mem_, number, meta);
  }

  std::shared_ptr<Table> OpenTable(const FileMetaData& meta) {
    std::unique_ptr<RandomAccessFile> file;
    EXPECT_OK(
        base_env_->NewRandomAccessFile(TableFileName(kDb, meta.number), &file));
    std::shared_ptr<Table> table;
    EXPECT_OK(Table::Open(EngineTableOptions(), std::move(file), meta.file_size,
                          nullptr, &table));
    return table;
  }

  // The newest entry for user_key in the table (at any sequence).
  std::optional<ParsedInternalKey> NewestEntry(const Table& table,
                                               const std::string& user_key,
                                               std::string* value) {
    std::optional<ParsedInternalKey> result;
    EXPECT_OK(table.InternalGet(
        LookupKey(user_key, kMaxSequenceNumber).internal_key(),
        [&](std::string_view k, std::string_view v) {
          ParsedInternalKey parsed;
          if (ParseInternalKey(k, &parsed) && parsed.user_key == user_key) {
            result = parsed;
            value->assign(v.data(), v.size());
          }
        }));
    return result;
  }

  std::vector<std::string> Files() {
    return test::ListDir(base_env_.get(), kDb);
  }

  const std::string kDb = "/db";
  std::unique_ptr<Env> base_env_;
  test::FaultInjectionEnv env_;
  InternalKeyComparator icmp_;
  std::shared_ptr<MemTable> mem_;
  Options options_;
};

// ------------------------------------------------------ the flush result

TEST_F(BuilderTest, FlushRecordsMetadataAndFinalFileName) {
  FillMemTable();
  std::optional<FileMetaData> meta;
  ASSERT_OK(Flush(FileNumber(3), &meta));
  ASSERT_TRUE(meta.has_value());
  EXPECT_EQ(meta->number, FileNumber(3));
  EXPECT_EQ(meta->num_entries, 1002u);
  EXPECT_EQ(ExtractUserKey(meta->smallest), test::NumberKey(0));
  EXPECT_EQ(ExtractUserKey(meta->largest), test::NumberKey(999));
  uint64_t size = 0;
  ASSERT_OK(base_env_->GetFileSize(TableFileName(kDb, FileNumber(3)), &size));
  EXPECT_EQ(meta->file_size, size);
  EXPECT_EQ(Files(), std::vector<std::string>{"000003.sst"});
}

TEST_F(BuilderTest, FlushedTableIteratesLikeTheMemTable) {
  FillMemTable();
  std::optional<FileMetaData> meta;
  ASSERT_OK(Flush(FileNumber(3), &meta));
  auto table = OpenTable(*meta);
  auto expected = mem_->NewIterator();
  auto actual = table->NewIterator();
  expected->SeekToFirst();
  for (actual->SeekToFirst(); actual->Valid();
       actual->Next(), expected->Next()) {
    ASSERT_TRUE(expected->Valid());
    ASSERT_EQ(actual->key(), expected->key());
    ASSERT_EQ(actual->value(), expected->value());
  }
  EXPECT_FALSE(expected->Valid());
  EXPECT_OK(actual->status());
}

TEST_F(BuilderTest, LookupInFlushedTableFindsNewestVersion) {
  FillMemTable();
  std::optional<FileMetaData> meta;
  ASSERT_OK(Flush(FileNumber(3), &meta));
  auto table = OpenTable(*meta);
  std::string value;
  const auto entry = NewestEntry(*table, test::NumberKey(5), &value);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->type, kTypeValue);
  EXPECT_EQ(value, "updated");
}

// The flush keeps tombstones.
TEST_F(BuilderTest, LookupInFlushedTableFindsTombstone) {
  FillMemTable();
  std::optional<FileMetaData> meta;
  ASSERT_OK(Flush(FileNumber(3), &meta));
  auto table = OpenTable(*meta);
  std::string value;
  const auto entry = NewestEntry(*table, test::NumberKey(7), &value);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->type, kTypeDeletion);
  EXPECT_EQ(entry->sequence, 1002u);
}

TEST_F(BuilderTest, FilterOfFlushedTableRejectsAbsentKey) {
  FillMemTable();
  std::optional<FileMetaData> meta;
  ASSERT_OK(Flush(FileNumber(3), &meta));
  auto table = OpenTable(*meta);
  ASSERT_TRUE(table->has_filter());
  EXPECT_TRUE(
      table->KeyMayMatch(LookupKey(test::NumberKey(5), 1).internal_key()));
  int rejected = 0;
  for (int i = 0; i < 100; ++i) {
    rejected += table->KeyMayMatch(
                    LookupKey("absent" + std::to_string(i), 1).internal_key())
                    ? 0
                    : 1;
  }
  EXPECT_GE(rejected, 90);
}

TEST_F(BuilderTest, EmptyMemTableWritesNoFile) {
  std::optional<FileMetaData> meta = FileMetaData{};
  ASSERT_OK(Flush(FileNumber(3), &meta));
  EXPECT_FALSE(meta.has_value());
  EXPECT_TRUE(Files().empty());
}

// ------------------------------------------------------ bad input

TEST_F(BuilderTest, ReusedFileNumberIsRejected) {
  FillMemTable();
  ASSERT_OK(WriteStringToFile(base_env_.get(), "existing",
                              TableFileName(kDb, FileNumber(3))));
  std::optional<FileMetaData> meta;
  EXPECT_INVALID_ARGUMENT(Flush(FileNumber(3), &meta));
  std::string contents;
  ASSERT_OK(ReadFileToString(base_env_.get(), TableFileName(kDb, FileNumber(3)),
                             &contents));
  EXPECT_EQ(contents, "existing");
}

TEST_F(BuilderTest, MalformedInternalKeyIsCorruptionAndLeavesNoFile) {
  test::VectorIterator input(
      {{MakeInternalKey("a", 1, kTypeValue), "1"}, {"abc", "short key"}},
      Status::OK(), &icmp_);
  std::optional<FileMetaData> meta = FileMetaData{};
  const Status s =
      BuildTable(env_, kDb, EngineTableOptions(), &input, FileNumber(4), &meta);
  EXPECT_CORRUPTION(s);
  EXPECT_FALSE(meta.has_value());
  EXPECT_TRUE(Files().empty());
}

TEST_F(BuilderTest, InputErrorIsReturnedAndLeavesNoFile) {
  test::VectorIterator input({{MakeInternalKey("a", 1, kTypeValue), "1"}},
                             Status::IOError("source failed"), &icmp_);
  std::optional<FileMetaData> meta;
  const Status s =
      BuildTable(env_, kDb, EngineTableOptions(), &input, FileNumber(4), &meta);
  EXPECT_IO_ERROR(s);
  EXPECT_EQ(s.message(), "source failed");
  EXPECT_TRUE(Files().empty());
}

// ------------------------------------------------------ failures

// FI-02: disk full during the flush.
TEST_F(BuilderTest, DiskFullReportsErrorAndKeepsData) {
  FillMemTable();
  env_.SetWriteBudget(1000);
  std::optional<FileMetaData> meta;
  const Status s = Flush(FileNumber(4), &meta);
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("No space left"), std::string::npos);
  EXPECT_FALSE(meta.has_value());
  EXPECT_TRUE(Files().empty());  // neither .sst nor .tmp
  EXPECT_EQ(mem_->NumEntries(), 1002u);

  env_.SetWriteBudget(-1);  // space is back: the retry succeeds
  ASSERT_OK(Flush(FileNumber(5), &meta));
  EXPECT_EQ(Files(), std::vector<std::string>{"000005.sst"});
}

TEST_F(BuilderTest, FsyncFailureIsReportedAndLeavesNoFile) {
  FillMemTable();
  env_.SetFailSync(true);
  std::optional<FileMetaData> meta;
  EXPECT_IO_ERROR(Flush(FileNumber(4), &meta));
  EXPECT_TRUE(Files().empty());
}

// Every file-system call of a flush is failed once, in turn (k = 1, 2, ...
// until a flush completes without a fault). After each failure: an I/O
// error, no file left, the MemTable intact, and a retry succeeds.
TEST_F(BuilderTest, EveryFailedCallLeavesNoFileAndRetrySucceeds) {
  FillMemTable();
  FileNumber number(10);
  for (uint64_t k = 1;; ++k) {
    env_.FailNthCall(k);
    std::optional<FileMetaData> meta;
    const Status s = Flush(number, &meta);
    if (!env_.fault_injected()) {
      ASSERT_OK(s);
      EXPECT_GT(k, 10u);  // the flush makes many calls
      break;
    }
    SCOPED_TRACE("failed call " + std::to_string(k));
    ASSERT_FALSE(s.ok());
    EXPECT_IO_ERROR(s);
    EXPECT_FALSE(meta.has_value());
    EXPECT_TRUE(Files().empty()) << Files().front();
    EXPECT_EQ(mem_->NumEntries(), 1002u);

    env_.FailNthCall(0);
    ASSERT_OK(Flush(number, &meta));
    ASSERT_OK(base_env_->RemoveFile(TableFileName(kDb, number)));
    number = FileNumber(number.value + 1);
  }
}

// After a successful flush, the table survives a power cut.
TEST_F(BuilderTest, FlushedTableSurvivesPowerCut) {
  FillMemTable();
  test::PowerCutEnv pc(base_env_.get());
  std::optional<FileMetaData> meta;
  ASSERT_OK(FlushMemTable(pc, kDb, options_, *mem_, FileNumber(3), &meta));
  const auto image = pc.DurableImage();
  const std::string fname = TableFileName(kDb, FileNumber(3));
  ASSERT_EQ(image.count(fname), 1u);
  EXPECT_EQ(image.at(fname).size(), meta->file_size);
  EXPECT_EQ(image.size(), 1u);  // no .tmp survives
}

// ------------------------------------------------------ VerifyTableFile

class VerifyTableFileTest : public BuilderTest {
 protected:
  void SetUp() override {
    FillMemTable();
    std::optional<FileMetaData> flushed;
    ASSERT_OK(Flush(FileNumber(3), &flushed));
    meta_ = *flushed;
    fname_ = TableFileName(kDb, meta_.number);
  }
  Status Verify(const FileMetaData& expected) {
    return VerifyTableFile(env_, fname_, EngineTableOptions(), meta_.file_size,
                           expected);
  }
  FileMetaData meta_;
  std::string fname_;
};

TEST_F(VerifyTableFileTest, AcceptsTheTableItDescribes) {
  EXPECT_OK(Verify(meta_));
}

TEST_F(VerifyTableFileTest, WrongEntryCountIsCorruption) {
  FileMetaData wrong = meta_;
  wrong.num_entries += 1;
  const Status s = Verify(wrong);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("number of entries"), std::string::npos) << s;
}

TEST_F(VerifyTableFileTest, WrongSmallestKeyIsCorruption) {
  FileMetaData wrong = meta_;
  wrong.smallest = MakeInternalKey("a", 1, kTypeValue);
  const Status s = Verify(wrong);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("key range"), std::string::npos) << s;
}

TEST_F(VerifyTableFileTest, WrongLargestKeyIsCorruption) {
  FileMetaData wrong = meta_;
  wrong.largest = MakeInternalKey("zzz", 1, kTypeValue);
  EXPECT_CORRUPTION(Verify(wrong));
}

// The table builder refuses keys that do not increase, so these tables are
// built with a comparator that has the right name and calls every key greater
// than the one before.
TEST_F(VerifyTableFileTest, KeysOutOfOrderAreCorruption) {
  class AnyOrder final : public Comparator {
   public:
    int Compare(std::string_view, std::string_view) const override { return 1; }
    const char* Name() const override { return BytewiseComparator()->Name(); }
  };
  const AnyOrder any_order;
  const InternalKeyComparator icmp(&any_order);
  for (const auto& [first, second] :
       {std::pair("b", "a"), std::pair("b", "b")}) {
    SCOPED_TRACE(std::string(first) + ", then " + second);
    FileMetaData meta;
    meta.number = FileNumber(4);
    meta.smallest = MakeInternalKey(first, 1, kTypeValue);
    meta.largest = MakeInternalKey(second, 1, kTypeValue);
    meta.num_entries = 2;
    const std::string fname = TableFileName(kDb, meta.number);
    std::unique_ptr<WritableFile> file;
    ASSERT_OK(base_env_->NewWritableFile(fname, &file));
    TableBuilder builder(TableOptions::ForEngine(options_, &icmp), file.get());
    builder.Add(meta.smallest, "1");
    builder.Add(meta.largest, "2");
    ASSERT_OK(builder.Finish());
    ASSERT_OK(file->Close());
    meta.file_size = builder.FileSize();
    const Status s = VerifyTableFile(env_, fname, EngineTableOptions(),
                                     meta.file_size, meta);
    EXPECT_CORRUPTION(s);
    EXPECT_NE(s.message().find("order"), std::string::npos) << s;
  }
}

// A bit flipped in a written data block is caught by the verification.
TEST_F(VerifyTableFileTest, DamagedDataBlockIsCorruption) {
  std::string contents;
  ASSERT_OK(ReadFileToString(base_env_.get(), fname_, &contents));
  contents[20] ^= 0x04;
  ASSERT_OK(WriteStringToFile(base_env_.get(), contents, fname_));
  EXPECT_CORRUPTION(Verify(meta_));
}

// ------------------------------------------------------ WriteFileAtomically

class WriteFileAtomicallyTest : public BuilderTest {
 protected:
  Status Publish(const FileVerifyFn& verify = nullptr) {
    auto write = [](WritableFile* f, uint64_t* size) {
      *size = 7;
      return f->Append("payload");
    };
    auto accept = [](const std::string&, uint64_t) { return Status::OK(); };
    return WriteFileAtomically(env_, kDb, FileNumber(9),
                               TableFileName(kDb, FileNumber(9)), write,
                               verify ? verify : FileVerifyFn(accept));
  }
};

TEST_F(WriteFileAtomicallyTest, PublishesUnderTheFinalName) {
  ASSERT_OK(Publish());
  EXPECT_EQ(Files(), std::vector<std::string>{"000009.sst"});
}

TEST_F(WriteFileAtomicallyTest, VerifySeesTheClosedTempFile) {
  std::string seen_name;
  uint64_t seen_size = 0;
  ASSERT_OK(Publish([&](const std::string& fname, uint64_t size) {
    seen_name = fname;
    seen_size = size;
    return Status::OK();
  }));
  EXPECT_EQ(seen_name, TempFileName(kDb, FileNumber(9)));
  EXPECT_EQ(seen_size, 7u);
}

TEST_F(WriteFileAtomicallyTest, FailedVerifyRemovesTheTempFile) {
  const Status s = Publish(
      [](const std::string&, uint64_t) { return Status::Corruption("bad"); });
  EXPECT_CORRUPTION(s);
  EXPECT_TRUE(Files().empty());
}

TEST_F(WriteFileAtomicallyTest, FailedRenameLeavesNoFile) {
  env_.SetFailing(test::FaultOp::kRename, true);
  EXPECT_IO_ERROR(Publish());
  EXPECT_TRUE(Files().empty());
}

TEST_F(WriteFileAtomicallyTest, FailedDirectorySyncLeavesNoFile) {
  env_.SetFailing(test::FaultOp::kSyncDir, true);
  EXPECT_IO_ERROR(Publish());
  EXPECT_TRUE(Files().empty());
}

TEST_F(WriteFileAtomicallyTest, FailedCloseLeavesNoFile) {
  env_.SetFailing(test::FaultOp::kClose, true);
  EXPECT_IO_ERROR(Publish());
  EXPECT_TRUE(Files().empty());
}

TEST_F(WriteFileAtomicallyTest, DirectoryEntryIsSyncedAfterRename) {
  test::PowerCutEnv pc(base_env_.get());
  auto write = [](WritableFile* f, uint64_t* size) {
    *size = 7;
    return f->Append("payload");
  };
  auto accept = [](const std::string&, uint64_t) { return Status::OK(); };
  ASSERT_OK(WriteFileAtomically(pc, kDb, FileNumber(9),
                                TableFileName(kDb, FileNumber(9)), write,
                                accept));
  const auto image = pc.DurableImage();
  ASSERT_EQ(image.size(), 1u);
  EXPECT_EQ(image.begin()->first, TableFileName(kDb, FileNumber(9)));
  EXPECT_EQ(image.begin()->second, "payload");
}

}  // namespace
}  // namespace lsm
