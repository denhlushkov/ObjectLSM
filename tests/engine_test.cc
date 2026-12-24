// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// StorageEngine end to end (design doc sections 5, 6.2 and 9.3): the API and
// its errors, recovery, scans, options, and D-01 against std::map after every
// operation. The files of the database are in engine_files_test.cc, crashes
// and failing calls in engine_fault_test.cc, threads in
// engine_concurrency_test.cc.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "db/filename.h"
#include "db/version_edit.h"
#include "engine_fixtures.h"
#include "fault_env.h"
#include "format/dbformat.h"
#include "lsm/db.h"
#include "test_util.h"
#include "util/random.h"
#include "wal/log_format.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using test::Collect;
using test::CollectEntries;
using test::EngineTest;
using test::Entries;
using test::Expected;
using test::FileImage;
using test::GetString;
using test::kDb;
using test::KVMap;
using test::LoadFiles;
using test::ModelRange;
using test::NewestLog;
using test::SaveFiles;
using test::ScanAll;
using test::ScanRange;
using test::TurnOffAutomaticCompaction;

// ===================================================================== API

TEST_F(EngineTest, PutGetDelete) {
  Open();
  ASSERT_OK(db_->Put("k1", "v1"));
  EXPECT_EQ(Get("k1"), "v1");
  ASSERT_OK(db_->Put("k1", "v2"));
  EXPECT_EQ(Get("k1"), "v2");
  ASSERT_OK(db_->Delete("k1"));
  EXPECT_EQ(Get("k1"), "NOT_FOUND");
  EXPECT_EQ(Get("never"), "NOT_FOUND");
  ASSERT_OK(db_->Delete("never"));  // deleting a missing key is not an error
  EXPECT_EQ(Get("never"), "NOT_FOUND");
  ASSERT_OK(db_->Put("k1", "v3"));  // a put after a delete
  EXPECT_EQ(Get("k1"), "v3");
}

TEST_F(EngineTest, EmptyAndBinaryKeysAndValues) {
  Open();
  const std::string binary_key("\0k\xff", 3);
  const std::string binary_value("\0\x01\x80\xff", 4);
  ASSERT_OK(db_->Put("", "empty key"));
  ASSERT_OK(db_->Put("empty value", ""));
  ASSERT_OK(db_->Put(binary_key, binary_value));
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(Get(""), "empty key");
    EXPECT_EQ(Get("empty value"), "");
    EXPECT_EQ(Get(binary_key), binary_value);
    EXPECT_EQ(Get(std::string("\0k", 2)), "NOT_FOUND");  // a prefix
    ASSERT_OK(db_->CompactAll());  // the same from Level 1
  }
  EXPECT_EQ(ScanAll(db_.get()).size(), 3u);
}

TEST_F(EngineTest, SizeLimitsAreInvalidArgumentAndNotSticky) {
  Open();
  const std::string max_key(kMaxKeySize, 'k');
  ASSERT_OK(db_->Put(max_key, "v"));
  EXPECT_INVALID_ARGUMENT(db_->Put(max_key + "k", "v"));
  EXPECT_INVALID_ARGUMENT(db_->Delete(max_key + "k"));
  EXPECT_INVALID_ARGUMENT(db_->Put("k", std::string(kMaxValueSize + 1, 'v')));
  // A large value, larger than the write buffer.
  const std::string big(1 << 20, 'b');
  ASSERT_OK(db_->Put("big", big));
  ASSERT_OK(db_->Put("after", "ok"));
  Reopen();
  EXPECT_EQ(Get(max_key), "v");
  EXPECT_EQ(Get("big"), big);
  EXPECT_EQ(Get("after"), "ok");
}

// One read path over the MemTable, a Level-0 table and Level 1.
TEST_F(EngineTest, ReadsMergeEverySource) {
  Open();
  ASSERT_OK(db_->Put("a", "a1"));
  ASSERT_OK(db_->Put("b", "b1"));
  ASSERT_OK(db_->Put("c", "c1"));
  ASSERT_OK(db_->CompactAll());  // Level 1
  ASSERT_OK(db_->Put("b", "b2"));
  ASSERT_OK(db_->Put("d", "d2"));
  ASSERT_OK(db_->FlushMemTable());  // Level 0
  ASSERT_OK(db_->Put("c", "c3"));
  ASSERT_OK(db_->Delete("a"));  // MemTable
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.level0_files, 1u);
  EXPECT_EQ(stats.level1_files, 1u);
  EXPECT_EQ(stats.flushes, 2u);
  EXPECT_EQ(stats.compactions, 1u);
  EXPECT_EQ(stats.last_sequence, 7u);

  EXPECT_EQ(Get("a"), "NOT_FOUND");
  EXPECT_EQ(Get("b"), "b2");
  EXPECT_EQ(Get("c"), "c3");
  EXPECT_EQ(Get("d"), "d2");
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"b", "b2"}, {"c", "c3"}, {"d", "d2"}}));
  ASSERT_OK(db_->CheckInvariants());
}

// ================================================================ Recovery

TEST_F(EngineTest, ReopenReplaysTheWal) {
  Open();
  KVMap model;
  for (int i = 0; i < 100; ++i) {
    ASSERT_OK(db_->Put(test::NumberKey(i), "v" + std::to_string(i)));
    model[test::NumberKey(i)] = "v" + std::to_string(i);
  }
  ASSERT_OK(db_->Delete(test::NumberKey(7)));
  model.erase(test::NumberKey(7));
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model);
  EXPECT_EQ(db_->GetStats().last_sequence, 101u);
  // Recovery flushed the replayed entries; the new WAL starts empty.
  EXPECT_EQ(db_->GetStats().level0_files, 1u);
  EXPECT_EQ(CountFiles(FileType::kWalFile), 1);
}

TEST_F(EngineTest, SequenceNumbersContinueAcrossReopen) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  Reopen();
  ASSERT_OK(db_->Put("a", "2"));  // must shadow the recovered version
  EXPECT_EQ(Get("a"), "2");
  Reopen();
  EXPECT_EQ(Get("a"), "2");
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Put("a", "3"));
  Reopen();
  EXPECT_EQ(Get("a"), "3");
  EXPECT_EQ(db_->GetStats().last_sequence, 3u);
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(Get("a"), "3");
}

TEST_F(EngineTest, CloseWithoutFlushKeepsEveryWrite) {
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 100;
  options_.level0_stop_writes_trigger = 101;
  Open();
  KVMap model;
  Random rnd(5);
  for (int i = 0; i < 500; ++i) {
    const std::string key = test::NumberKey(rnd.Uniform(100));
    model[key] = test::RandomString(&rnd, 40);
    ASSERT_OK(db_->Put(key, model[key]));
  }
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model);
  ASSERT_OK(db_->CheckInvariants());
}

// A log written with a large write buffer is replayed with a small one:
// recovery flushes a table each time the MemTable fills.
TEST_F(EngineTest, RecoveryFlushesALargeLogIntoSeveralTables) {
  options_.write_buffer_size = 4 << 20;
  Open();
  KVMap model;
  for (int i = 0; i < 3000; ++i) {
    model[test::NumberKey(i)] =
        std::string(100, static_cast<char>('a' + i % 26));
    ASSERT_OK(db_->Put(test::NumberKey(i), model[test::NumberKey(i)]));
  }
  ASSERT_OK(db_->Close());
  options_.write_buffer_size = 32 * 1024;
  options_.level0_compaction_trigger = 100;
  options_.level0_stop_writes_trigger = 101;
  Open();
  EXPECT_GE(db_->GetStats().level0_files, 5u);
  EXPECT_EQ(ScanAll(db_.get()), model);
  ASSERT_OK(db_->CheckInvariants());
  // Every record went into exactly one table: merging them drops nothing.
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(db_->GetStats().compaction_entries_dropped, 0u);
  EXPECT_EQ(ScanAll(db_.get()), model);
}

// The tombstone must survive the flush into Level 0 (it hides the value in
// Level 1); only the compaction into the last level drops both.
TEST_F(EngineTest, TombstoneIsDroppedOnlyAtTheLastLevel) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->Put("other", "o"));
  ASSERT_OK(db_->CompactAll());
  ASSERT_OK(db_->Delete("k"));
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(db_->GetStats().level0_files, 1u);
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  Reopen();
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  const uint64_t dropped_before = db_->GetStats().compaction_entries_dropped;
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(db_->GetStats().compaction_entries_dropped - dropped_before, 2u);
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  EXPECT_EQ(ScanAll(db_.get()), (KVMap{{"other", "o"}}));
}

TEST_F(EngineTest, ObsoleteFilesAreDeleted) {
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 4;
  Open();
  for (int i = 0; i < 2000; ++i) {
    ASSERT_OK(db_->Put(test::NumberKey(i % 300), std::string(30, 'x')));
  }
  ASSERT_OK(db_->CompactAll());
  const EngineStats stats = db_->GetStats();
  EXPECT_GT(stats.compactions, 3u);
  EXPECT_EQ(CountFiles(FileType::kTableFile),
            static_cast<int>(stats.level1_files));
  EXPECT_EQ(CountFiles(FileType::kWalFile), 1);
  EXPECT_EQ(CountFiles(FileType::kManifestFile), 1);
  EXPECT_EQ(CountFiles(FileType::kTempFile), 0);
}

TEST_F(EngineTest, LeftoversOfACrashAreRemovedAtOpen) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  // A table no manifest names, and a temporary file.
  ASSERT_OK(WriteStringToFile(env_.get(), "junk",
                              std::string(kDb) + "/000999.sst", false));
  ASSERT_OK(WriteStringToFile(env_.get(), "junk",
                              std::string(kDb) + "/001000.tmp", false));
  Open();
  for (const auto& name : Files()) {
    EXPECT_NE(name, "000999.sst");
    EXPECT_NE(name, "001000.tmp");
  }
  EXPECT_EQ(Get("a"), "1");
  // Numbers found on disk are never reused.
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->FlushMemTable());
  int above = 0;
  for (const auto& name : Files()) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) && type == FileType::kTableFile &&
        number > FileNumber(1000)) {
      ++above;
    }
  }
  EXPECT_EQ(above, 1);
}

TEST_F(EngineTest, DamagedWalRecordFailsOpenAndChangesNothing) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Put("b", "2"));
  ASSERT_OK(db_->Put("c", "3"));
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string log = NewestLog(env_.get());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), log, &contents));
  contents[wal::kFileHeaderSize + 20] ^= 0x10;  // inside the second record
  ASSERT_OK(WriteStringToFile(env_.get(), contents, log, false));
  const FileImage before = SaveFiles(env_.get(), kDb);

  const Status s = TryOpen();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(".log"), std::string::npos) << s.to_string();
  EXPECT_EQ(db_, nullptr);
  EXPECT_EQ(SaveFiles(env_.get(), kDb), before);
}

// Cut the WAL at every byte (a crash while writing): recovery returns the
// complete records before the cut, and a write after the recovery survives
// the next one (it goes to a new WAL, not after the torn record).
TEST_F(EngineTest, TornWalTailIsRecoveredAndLaterWritesSurvive) {
  const std::vector<std::pair<std::string, std::string>> writes = {
      {"a", "1"}, {"bb", "22"}, {"ccc", "333"}};
  Open();
  for (const auto& [k, v] : writes) {
    ASSERT_OK(db_->Put(k, v));
  }
  ASSERT_OK(db_->Close());
  db_.reset();
  const std::string log = NewestLog(env_.get());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), log, &contents));
  const FileImage saved = SaveFiles(env_.get(), kDb);
  std::vector<size_t> ends;
  size_t end = wal::kFileHeaderSize;
  for (const auto& [k, v] : writes) {
    end += wal::kHeaderSize + k.size() + v.size();
    ends.push_back(end);
  }
  ASSERT_EQ(ends.back(), contents.size());

  for (size_t cut = 0; cut <= contents.size(); ++cut) {
    db_.reset();
    env_ = NewMemEnv();
    options_.env = env_.get();
    LoadFiles(env_.get(), kDb, saved);
    ASSERT_OK(
        WriteStringToFile(env_.get(), contents.substr(0, cut), log, false));
    Open();
    KVMap expected;
    for (size_t i = 0; i < writes.size(); ++i) {
      if (ends[i] <= cut) {
        expected.insert(writes[i]);
      }
    }
    ASSERT_EQ(ScanAll(db_.get()), expected) << "cut " << cut;
    ASSERT_OK(db_->Put("later", "x"));
    Reopen();
    expected["later"] = "x";
    ASSERT_EQ(ScanAll(db_.get()), expected) << "cut " << cut;
  }
}

// A damaged data block fails the reads that need it, with Corruption from
// Get and from the iterator's status, not with wrong data or a scan that
// just ends. Reads that do not touch the table, and writes, go on.
TEST_F(EngineTest, DamagedTableFailsOnlyTheReadsThatNeedIt) {
  Open();
  for (char c = 'a'; c <= 'm'; ++c) {
    ASSERT_OK(db_->Put(std::string(1, c), std::string(20, c)));
  }
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  db_.reset();
  std::string table;
  for (const auto& name : Files()) {
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) && type == FileType::kTableFile) {
      table = std::string(kDb) + "/" + name;
    }
  }
  ASSERT_FALSE(table.empty());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), table, &contents));
  contents[5] ^= 0x01;  // inside the first entry of the only data block
  ASSERT_OK(WriteStringToFile(env_.get(), contents, table, false));

  Open();  // tables are read lazily
  EXPECT_EQ(Get("c").rfind("ERROR: Corruption", 0), 0u) << Get("c");
  EXPECT_EQ(Get("z"), "NOT_FOUND");  // past the table's key range
  auto it = db_->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
  auto range = db_->Scan("b", "e");
  range->SeekToFirst();
  EXPECT_FALSE(range->Valid());
  EXPECT_CORRUPTION(range->status());
  ASSERT_OK(db_->Put("z", "new"));
  EXPECT_EQ(Get("z"), "new");
}

// ========================================================== Scans/iterators

class EngineScanTest : public EngineTest {
 protected:
  void SetUp() override {
    Open();
    // a..j spread over Level 1, Level 0 and the MemTable, with older
    // versions and deleted keys in between.
    for (char c = 'a'; c <= 'j'; ++c) {
      ASSERT_OK(db_->Put(std::string(1, c), "old"));
    }
    ASSERT_OK(db_->Put("bb", "deleted later"));
    ASSERT_OK(db_->CompactAll());
    for (char c = 'a'; c <= 'j'; c += 2) {
      ASSERT_OK(db_->Put(std::string(1, c), "new"));
    }
    ASSERT_OK(db_->FlushMemTable());
    ASSERT_OK(db_->Delete("bb"));
    ASSERT_OK(db_->Put("e", "newest"));
    for (char c = 'a'; c <= 'j'; ++c) {
      model_[std::string(1, c)] = (c - 'a') % 2 == 0 ? "new" : "old";
    }
    model_["e"] = "newest";
  }
  KVMap model_;
};

TEST_F(EngineScanTest, ScanReturnsTheHalfOpenRange) {
  EXPECT_EQ(ScanRange(db_.get(), "c", "f"), ModelRange(model_, "c", "f"));
  EXPECT_EQ(ScanRange(db_.get(), "c", "f").size(), 3u);  // c, d, e
  EXPECT_EQ(ScanRange(db_.get(), "bb", "cc"), (KVMap{{"c", "new"}}));
  EXPECT_TRUE(ScanRange(db_.get(), "c", "c").empty());
  EXPECT_TRUE(ScanRange(db_.get(), "f", "c").empty());
  EXPECT_TRUE(ScanRange(db_.get(), "k", "z").empty());
  EXPECT_EQ(ScanRange(db_.get(), "", "\xff"), model_);
  EXPECT_EQ(ScanAll(db_.get()), model_);
}

TEST_F(EngineScanTest, SeekStaysInsideTheRange) {
  auto it = db_->Scan("c", "f");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  it->Seek("a");  // below the range: clamps to its start
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  it->Seek("dd");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "e");
  EXPECT_EQ(it->value(), "newest");
  it->Next();
  EXPECT_FALSE(it->Valid());  // f is the exclusive end
  it->Seek("f");
  EXPECT_FALSE(it->Valid());
  it->SeekToFirst();
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  EXPECT_OK(it->status());
}

TEST_F(EngineScanTest, NewIteratorStartsUnpositioned) {
  auto it = db_->NewIterator();
  EXPECT_FALSE(it->Valid());
  EXPECT_OK(it->status());
  it->Seek("i");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "i");
  it->Next();
  EXPECT_EQ(it->key(), "j");
  it->Next();
  EXPECT_FALSE(it->Valid());
}

// An iterator reads the state at its creation, through later writes,
// flushes and compactions.
TEST_F(EngineScanTest, IteratorReadsASnapshot) {
  auto it = db_->NewIterator();
  ASSERT_OK(db_->Put("a", "changed"));
  ASSERT_OK(db_->Delete("b"));
  ASSERT_OK(db_->Put("zz", "added"));
  ASSERT_OK(db_->CompactAll());
  it->SeekToFirst();
  EXPECT_EQ(Collect(it.get()), model_);
  auto now = db_->NewIterator();
  now->SeekToFirst();
  KVMap expected = model_;
  expected["a"] = "changed";
  expected.erase("b");
  expected["zz"] = "added";
  EXPECT_EQ(Collect(now.get()), expected);
}

TEST_F(EngineScanTest, IteratorKeepsCompactedTablesAlive) {
  auto it = db_->NewIterator();
  const int tables_before = CountFiles(FileType::kTableFile);
  ASSERT_OK(db_->CompactAll());
  // The inputs are obsolete but still read by `it`.
  EXPECT_GT(CountFiles(FileType::kTableFile),
            static_cast<int>(db_->GetStats().level1_files));
  it->SeekToFirst();
  EXPECT_EQ(Collect(it.get()), model_);
  it.reset();
  EXPECT_EQ(CountFiles(FileType::kTableFile),
            static_cast<int>(db_->GetStats().level1_files));
  EXPECT_GT(tables_before, 0);
}

// An end key that has versions in every source, and a deleted key at either
// end of the range.
TEST_F(EngineScanTest, BoundsOnOverwrittenAndDeletedKeys) {
  ASSERT_OK(db_->Put("f", "newest"));  // versions in L1, MemTable
  model_["f"] = "newest";
  EXPECT_EQ(ScanRange(db_.get(), "d", "f"), ModelRange(model_, "d", "f"));
  EXPECT_EQ(ScanRange(db_.get(), "f", "g"), (KVMap{{"f", "newest"}}));
  EXPECT_EQ(ScanRange(db_.get(), "a", "bb"), ModelRange(model_, "a", "bb"));
  EXPECT_EQ(ScanRange(db_.get(), "bb", "d"), ModelRange(model_, "bb", "d"));
  EXPECT_TRUE(ScanRange(db_.get(), "bb", "bb").empty());
}

// The end is a key, not "no bound": before "" there is no key.
TEST_F(EngineScanTest, EmptyEndKeyGivesAnEmptyRange) {
  ASSERT_OK(db_->Put("", "the smallest key"));
  EXPECT_TRUE(ScanRange(db_.get(), "", "").empty());
  EXPECT_TRUE(ScanRange(db_.get(), "a", "").empty());
  EXPECT_EQ(ScanRange(db_.get(), "", std::string(1, '\0')),
            (KVMap{{"", "the smallest key"}}));
}

// Bounds are compared, never stored: they may be longer than any key.
TEST_F(EngineScanTest, BoundsMayBeLongerThanTheLongestKey) {
  const std::string after_c = "c" + std::string(kMaxKeySize + 10, 'x');
  EXPECT_EQ(ScanRange(db_.get(), after_c, "f"), ModelRange(model_, "d", "f"));
  EXPECT_EQ(ScanRange(db_.get(), "b", after_c), ModelRange(model_, "b", "d"));
  auto it = db_->NewIterator();
  it->Seek(after_c);
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "d");
}

// An iterator owns what it reads: it stays usable after Close and after the
// engine object is gone.
TEST_F(EngineScanTest, IteratorOutlivesTheEngine) {
  auto before_close = db_->NewIterator();
  auto range = db_->Scan("c", "f");
  ASSERT_OK(db_->Close());
  before_close->SeekToFirst();
  EXPECT_EQ(Collect(before_close.get()), model_);
  db_.reset();
  before_close->SeekToFirst();
  EXPECT_EQ(Collect(before_close.get()), model_);
  EXPECT_EQ(Collect(range.get()), ModelRange(model_, "c", "f"));
}

// The same with tables that a compaction made obsolete: the iterator deletes
// them when it is destroyed, after the engine.
TEST_F(EngineScanTest, IteratorThatOutlivesTheEngineDeletesObsoleteTables) {
  auto it = db_->NewIterator();
  ASSERT_OK(db_->CompactAll());
  const int live = static_cast<int>(db_->GetStats().level1_files);
  db_.reset();
  EXPECT_GT(CountFiles(FileType::kTableFile), live);
  it->SeekToFirst();
  EXPECT_EQ(Collect(it.get()), model_);
  it.reset();
  EXPECT_EQ(CountFiles(FileType::kTableFile), live);
}

// ----------------------------------------------- how much a read has to read

// 100 keys in Level 1, one entry per block and ten per table, no cache: every
// block that a read needs is one RandomAccessFile read.
class EngineReadCostTest : public EngineTest {
 protected:
  void SetUp() override {
    options_.env = &fault_;
    options_.block_size = 1;
    options_.target_file_size = 1000;
    options_.block_cache_capacity = 0;
    TurnOffAutomaticCompaction(&options_);
    Open();
    for (int i = 0; i < 100; ++i) {
      ASSERT_OK(db_->Put(test::NumberKey(i), std::string(50, 'v')));
    }
    ASSERT_OK(db_->CompactAll());
    ASSERT_GE(db_->GetStats().level1_files, 8u);
  }
  template <typename Read>
  uint64_t ReadsOf(Read read) {
    fault_.ResetCounters();
    read();
    return fault_.random_reads();
  }
};

// Level 1 is one sorted sequence, so a scan needs blocks of the tables that
// hold its range, and of no other.
TEST_F(EngineReadCostTest, ScanOfOneKeyReadsOneTable) {
  const uint64_t reads = ReadsOf([&] {
    EXPECT_EQ(
        ScanRange(db_.get(), test::NumberKey(55), test::NumberKey(56)).size(),
        1u);
  });
  EXPECT_LE(reads, 2u);  // its block, and the one that ends the range
  EXPECT_LE(ReadsOf([&] {
              EXPECT_TRUE(ScanRange(db_.get(), "a", "b").empty());
              EXPECT_TRUE(ScanRange(db_.get(), "x", "z").empty());
            }),
            1u);
}

TEST_F(EngineReadCostTest, ScanOfEverythingReadsEachBlockOnce) {
  EXPECT_EQ(ReadsOf([&] { EXPECT_EQ(ScanAll(db_.get()).size(), 100u); }), 100u);
}

// A Level-0 table whose key range does not meet the range of the scan.
TEST_F(EngineReadCostTest, ScanSkipsLevel0TablesOutsideItsRange) {
  for (const char* key : {"a", "b", "c", "y", "z"}) {
    ASSERT_OK(db_->Put(key, "v"));
    ASSERT_OK(db_->FlushMemTable());
  }
  ASSERT_EQ(db_->GetStats().level0_files, 5u);
  EXPECT_LE(ReadsOf([&] {
              EXPECT_EQ(
                  ScanRange(db_.get(), test::NumberKey(55), test::NumberKey(56))
                      .size(),
                  1u);
            }),
            2u);
  // A table that begins at the end of the range is outside it; one that ends
  // at its start is not. So: a block of one Level-0 table, and the first one
  // of Level 1, whose key ends the scan.
  EXPECT_EQ(ReadsOf([&] {
              EXPECT_EQ(ScanRange(db_.get(), "b", "c"), (KVMap{{"b", "v"}}));
            }),
            2u);
  EXPECT_EQ(ScanRange(db_.get(), "a", "b"), (KVMap{{"a", "v"}}));
}

// Once its table is live, a flushed MemTable is let go: its memory is free,
// and the entry comes from the table.
TEST_F(EngineReadCostTest, GetAfterAFlushReadsTheTable) {
  ASSERT_OK(db_->Put("a", "v"));
  EXPECT_EQ(ReadsOf([&] { EXPECT_EQ(Get("a"), "v"); }), 0u);
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(ReadsOf([&] { EXPECT_EQ(Get("a"), "v"); }), 1u);
}

// The filter answers for nearly every key that a table does not hold.
TEST_F(EngineReadCostTest, GetOfAMissingKeyRarelyReadsABlock) {
  const uint64_t reads = ReadsOf([&] {
    for (int i = 0; i < 99; ++i) {
      EXPECT_EQ(Get(test::NumberKey(i) + "x"), "NOT_FOUND");
    }
  });
  EXPECT_LE(reads, 10u);  // about 1 % of 99
  EXPECT_EQ(ReadsOf([&] { EXPECT_EQ(Get(test::NumberKey(55)).size(), 50u); }),
            1u);
}

// ================================================= Options and lifecycle

TEST_F(EngineTest, CreateIfMissingAndErrorIfExists) {
  options_.create_if_missing = false;
  EXPECT_INVALID_ARGUMENT(TryOpen());
  EXPECT_TRUE(Files().empty());  // nothing was created
  options_.create_if_missing = true;
  Open();
  ASSERT_OK(db_->Close());
  options_.error_if_exists = true;
  EXPECT_INVALID_ARGUMENT(TryOpen());
  options_.error_if_exists = false;
  options_.create_if_missing = false;
  Open();
}

TEST_F(EngineTest, OptionsOutOfRangeAreInvalidArgument) {
  const std::vector<std::pair<const char*, std::function<void(Options*)>>> bad =
      {
          {"null comparator", [](Options* o) { o->comparator = nullptr; }},
          {"write buffer", [](Options* o) { o->write_buffer_size = 1023; }},
          {"block size", [](Options* o) { o->block_size = 0; }},
          {"huge block size",
           [](Options* o) { o->block_size = kMaxBlockSize + 1; }},
          {"negative bloom bits",
           [](Options* o) { o->bloom_bits_per_key = -1; }},
          {"too many bloom bits",
           [](Options* o) { o->bloom_bits_per_key = 65; }},
          {"huge bloom bits",
           [](Options* o) { o->bloom_bits_per_key = INT_MAX; }},
          {"restart interval",
           [](Options* o) { o->block_restart_interval = 0; }},
          {"compaction trigger",
           [](Options* o) { o->level0_compaction_trigger = 1; }},
          {"stop trigger",
           [](Options* o) {
             o->level0_compaction_trigger = 4;
             o->level0_stop_writes_trigger = 4;
           }},
          {"target file size", [](Options* o) { o->target_file_size = 0; }},
          {"empty Level 1", [](Options* o) { o->level1_size = 0; }},
          {"level multiplier",
           [](Options* o) { o->level_size_multiplier = 1; }},
          {"huge level multiplier",
           [](Options* o) {
             o->level_size_multiplier = kMaxLevelSizeMultiplier + 1;
           }},
          {"no compaction threads",
           [](Options* o) { o->max_background_compactions = 0; }},
          {"too many compaction threads",
           [](Options* o) {
             o->max_background_compactions = kMaxBackgroundCompactions + 1;
           }},
          {"negative shard bits", [](Options* o) { o->cache_shard_bits = -1; }},
          {"too many shard bits", [](Options* o) { o->cache_shard_bits = 9; }},
          {"no open files", [](Options* o) { o->max_open_files = 0; }},
          {"negative open files", [](Options* o) { o->max_open_files = -1; }},
          {"a database that must not exist and must not be created",
           [](Options* o) {
             o->error_if_exists = true;
             o->create_if_missing = false;
           }},
      };
  for (const auto& [name, change] : bad) {
    Options o = options_;
    change(&o);
    std::unique_ptr<StorageEngine> db;
    EXPECT_INVALID_ARGUMENT(StorageEngine::Open(kDb, o, &db)) << name;
    EXPECT_EQ(db, nullptr) << name;
  }
  EXPECT_TRUE(Files().empty());
}

TEST_F(EngineTest, EmptyPathIsInvalidArgument) {
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open("", options_, &db_));
  EXPECT_EQ(db_, nullptr);
}

// The bounds that lsm/options.h states belong to the range: the engine works
// with every option at its smallest value, and at its largest.
class EngineOptionBoundsTest : public EngineTest {
 protected:
  void ExpectTheEngineWorks() {
    Open();
    KVMap model;
    for (int i = 0; i < 300; ++i) {
      const std::string key = test::NumberKey(i % 100);
      model[key] = std::to_string(i);
      ASSERT_OK(db_->Put(key, model[key]));
      if (i == 100) {
        ASSERT_OK(db_->FlushMemTable());
      }
    }
    EXPECT_EQ(ScanAll(db_.get()), model);
    ASSERT_OK(db_->CompactAll());
    EXPECT_EQ(ScanAll(db_.get()), model);
    Reopen();
    EXPECT_EQ(ScanAll(db_.get()), model);
    EXPECT_EQ(Get(test::NumberKey(5)), model[test::NumberKey(5)]);
    EXPECT_OK(db_->CheckInvariants());
  }
};

TEST_F(EngineOptionBoundsTest, EveryOptionAtItsSmallestValue) {
  options_.write_buffer_size = kMinWriteBufferSize;
  options_.block_size = 1;
  options_.bloom_bits_per_key = 0;
  options_.block_restart_interval = 1;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  options_.level1_size = 1;
  options_.level_size_multiplier = 2;
  options_.max_background_compactions = 1;
  options_.target_file_size = 1;
  options_.block_cache_capacity = 0;
  options_.cache_shard_bits = 0;
  options_.max_open_files = 1;
  ExpectTheEngineWorks();
}

TEST_F(EngineOptionBoundsTest, EveryOptionAtItsLargestValue) {
  options_.write_buffer_size = SIZE_MAX;
  options_.block_size = kMaxBlockSize;
  options_.bloom_bits_per_key = kMaxBloomBitsPerKey;
  options_.block_restart_interval = INT_MAX;
  options_.level0_compaction_trigger = INT_MAX - 1;
  options_.level0_stop_writes_trigger = INT_MAX;
  options_.level1_size = SIZE_MAX;
  options_.level_size_multiplier = kMaxLevelSizeMultiplier;
  options_.max_background_compactions = kMaxBackgroundCompactions;
  options_.target_file_size = SIZE_MAX;
  options_.block_cache_capacity = SIZE_MAX;
  options_.cache_shard_bits = kMaxCacheShardBits;
  options_.max_open_files = INT_MAX;
  ExpectTheEngineWorks();
}

// A failed Open empties *db, also when it held an engine before.
TEST_F(EngineTest, FailedOpenLeavesNoEngine) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  Options bad = options_;
  bad.write_buffer_size = 0;
  EXPECT_INVALID_ARGUMENT(StorageEngine::Open(kDb, bad, &db_));
  EXPECT_EQ(db_, nullptr);
  Open();  // the engine was closed, so the lock is free
  EXPECT_EQ(Get("k"), "v");
}

TEST_F(EngineTest, SecondOpenFailsWhileTheDatabaseIsLocked) {
  Open();
  std::unique_ptr<StorageEngine> other;
  const Status s = StorageEngine::Open(kDb, options_, &other);
  EXPECT_IO_ERROR(s);
  EXPECT_EQ(other, nullptr);
  ASSERT_OK(db_->Put("k", "v"));  // the first engine is unaffected
  ASSERT_OK(db_->Close());
  ASSERT_OK(StorageEngine::Open(kDb, options_, &other));
  EXPECT_EQ(GetString(other.get(), "k"), "v");
}

TEST_F(EngineTest, OtherComparatorIsRejectedAtOpen) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->Close());
  static const test::ReverseComparator reverse;
  options_.comparator = &reverse;
  const Status s = TryOpen();
  EXPECT_INVALID_ARGUMENT(s);
}

// Keys that the comparator calls equal are one key, wherever it is stored: in
// the MemTable, in Level 0, in Level 1 and after a reopen. The Bloom filter
// hashes bytes, so it must not answer for such a comparator.
TEST_F(EngineTest, EqualKeysWithDifferentBytesAreOneKey) {
  static const test::CaseFoldComparator fold;
  options_.comparator = &fold;
  ASSERT_GT(options_.bloom_bits_per_key, 0);
  Open();
  ASSERT_OK(db_->Put("Alpha", "1"));
  const auto expect_value = [&](const char* value, const char* where) {
    for (const char* spelling : {"Alpha", "alpha", "ALPHA"}) {
      EXPECT_EQ(Get(spelling), value) << where;
    }
  };
  expect_value("1", "MemTable");
  ASSERT_OK(db_->FlushMemTable());
  expect_value("1", "Level 0");
  ASSERT_OK(db_->CompactAll());
  expect_value("1", "Level 1");
  ASSERT_OK(db_->Put("aLPHA", "2"));  // overwrites the same key
  expect_value("2", "MemTable over Level 1");
  ASSERT_OK(db_->CompactAll());
  EXPECT_EQ(CollectEntries(db_->Scan("ALPHA", "beta").get()),
            (Entries{{"aLPHA", "2"}}));
  Reopen();
  expect_value("2", "reopened");
  ASSERT_OK(db_->Delete("alphA"));
  ASSERT_OK(db_->FlushMemTable());
  expect_value("NOT_FOUND", "deleted");
}

TEST_F(EngineTest, ReverseComparatorOrdersScans) {
  static const test::ReverseComparator reverse;
  options_.comparator = &reverse;
  Open();
  for (const char* k : {"a", "b", "c"}) {
    ASSERT_OK(db_->Put(k, k));
  }
  ASSERT_OK(db_->CompactAll());
  std::vector<std::string> keys;
  auto it = db_->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    keys.emplace_back(it->key());
  }
  EXPECT_EQ(keys, (std::vector<std::string>{"c", "b", "a"}));
  EXPECT_EQ(Get("b"), "b");
}

TEST_F(EngineTest, CloseIsFinal) {
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  ASSERT_OK(db_->Close());
  EXPECT_INVALID_ARGUMENT(db_->Close());
  EXPECT_INVALID_ARGUMENT(db_->Put("b", "2"));
  EXPECT_INVALID_ARGUMENT(db_->Delete("a"));
  std::string value;
  EXPECT_INVALID_ARGUMENT(db_->Get("a", &value));
  EXPECT_INVALID_ARGUMENT(db_->Sync());
  EXPECT_INVALID_ARGUMENT(db_->FlushMemTable());
  EXPECT_INVALID_ARGUMENT(db_->CompactAll());
  EXPECT_INVALID_ARGUMENT(db_->CheckInvariants());
  EXPECT_EQ(db_->GetStats().last_sequence, 1u);  // has no status: still works
  std::vector<std::unique_ptr<Iterator>> its;
  its.push_back(db_->Scan("a", "z"));
  its.push_back(db_->NewIterator());
  for (auto& it : its) {
    it->SeekToFirst();
    EXPECT_FALSE(it->Valid());
    EXPECT_INVALID_ARGUMENT(it->status());
  }
  Open();
  EXPECT_EQ(Get("a"), "1");
}

TEST_F(EngineTest, WritesWaitWhileLevel0IsFull) {
  options_.write_buffer_size = 1024;
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  Open();
  KVMap model;
  for (int i = 0; i < 3000; ++i) {
    const std::string key = test::NumberKey(i % 400);
    model[key] = std::to_string(i);
    ASSERT_OK(db_->Put(key, model[key]));
    ASSERT_LE(db_->GetStats().level0_files, 3u) << "write " << i;
  }
  EXPECT_EQ(ScanAll(db_.get()), model);
  ASSERT_OK(db_->CheckInvariants());
}

// While Level 0 holds level0_stop_writes_trigger files, a write that needs
// a new MemTable waits for the compaction. The compaction is held at its
// first read of a table, so the wait is certain.
class EngineHeldCompactionTest : public EngineTest {
 protected:
  // Opens a database with three Level-0 tables ("a", "b" and "c") and returns
  // while their compaction is held. By default three is the stop trigger.
  void OpenWithAHeldCompaction(int stop_writes_trigger = 3) {
    options_.write_buffer_size = 1024;
    TurnOffAutomaticCompaction(&options_);
    Open();
    for (const char* key : {"a", "b", "c"}) {
      ASSERT_OK(db_->Put(key, "v"));
      ASSERT_OK(db_->FlushMemTable());
    }
    ASSERT_OK(db_->Close());
    gate_.emplace(&fault_);
    options_.env = &fault_;
    options_.level0_compaction_trigger = 2;
    options_.level0_stop_writes_trigger = stop_writes_trigger;
    Open();  // the compaction starts at once
    ASSERT_TRUE(gate_->WaitUntilHeld());
  }
  void TearDown() override { gate_->Open(); }

  std::optional<test::TableReadGate> gate_;
};

TEST_F(EngineHeldCompactionTest, WritesWaitWhileLevel0IsAtTheStopTrigger) {
  OpenWithAHeldCompaction();
  const int logs = CountFiles(FileType::kWalFile);
  const std::string value(100, 'x');
  std::thread writer([&] {
    for (int i = 0; i < 50; ++i) {
      EXPECT_OK(db_->Put(test::NumberKey(i), value));
    }
  });
  // The writer fills the MemTable, then waits: no new WAL, and so no new
  // MemTable, while the compaction is held.
  const auto until =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
  while (std::chrono::steady_clock::now() < until &&
         CountFiles(FileType::kWalFile) == logs) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_EQ(CountFiles(FileType::kWalFile), logs);
  gate_->Open();
  writer.join();
  for (int i = 0; i < 50; ++i) {
    EXPECT_EQ(Get(test::NumberKey(i)), value);
  }
  EXPECT_EQ(Get("a"), "v");
  EXPECT_LE(db_->GetStats().level0_files, 3u);
  ASSERT_OK(db_->CheckInvariants());
}

// An error of the WAL ends the waits that only a flush or a compaction would
// end otherwise: after the error neither runs any more.
TEST_F(EngineHeldCompactionTest, WalErrorWakesTheThreadsThatWait) {
  OpenWithAHeldCompaction();
  ASSERT_OK(db_->Put("d", "v"));
  std::atomic<bool> returned{false};
  Status flushed;
  std::thread flusher([&] {
    flushed = db_->FlushMemTable();  // waits: Level 0 is full
    returned = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(returned);
  fault_.SetFailSync(true);
  EXPECT_IO_ERROR(db_->Sync());
  // The compaction is still held, so nothing but the error can end the wait.
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!returned && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_TRUE(returned);
  gate_->Open();
  flusher.join();
  EXPECT_IO_ERROR(flushed);
}

// What fails after the first error may be only its consequence, so the first
// one stays.
TEST_F(EngineHeldCompactionTest, LaterErrorsDoNotReplaceTheFirst) {
  OpenWithAHeldCompaction();
  ASSERT_OK(db_->Put("d", "v"));
  fault_.SetFailSync(true);
  const Status first = db_->Sync();  // of the log
  EXPECT_IO_ERROR(first);
  gate_->Open();  // now the compaction fails too: it cannot sync its table
  EXPECT_EQ(db_->Close(), first);
  EXPECT_EQ(db_->GetStats().compactions, 0u);
}

// Close ends the wait of a flush or a compaction that cannot run any more.
TEST_F(EngineHeldCompactionTest, CloseEndsTheWaitOfFlushAndCompactAll) {
  OpenWithAHeldCompaction();
  ASSERT_OK(db_->Put("d", "v"));
  Status flushed;
  Status compacted;
  std::thread flusher([&] { flushed = db_->FlushMemTable(); });
  std::thread compactor([&] { compacted = db_->CompactAll(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::thread closer([&] { EXPECT_OK(db_->Close()); });
  // Close waits for the compaction that runs; the other two must not.
  flusher.join();
  compactor.join();
  gate_->Open();
  closer.join();
  EXPECT_INVALID_ARGUMENT(flushed);
  EXPECT_INVALID_ARGUMENT(compacted);
  Open();
  for (const char* key : {"a", "b", "c", "d"}) {
    EXPECT_EQ(Get(key), "v") << key;
  }
}

// A flush has a thread of its own: it does not wait for the compaction that
// runs, and neither do the writes that need it.
TEST_F(EngineHeldCompactionTest, FlushDoesNotWaitForACompaction) {
  OpenWithAHeldCompaction(/*stop_writes_trigger=*/10);
  for (const char* key : {"d", "e"}) {
    ASSERT_OK(db_->Put(key, "v"));
    ASSERT_OK(db_->FlushMemTable());
  }
  EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.flushes, 2u);
  EXPECT_EQ(stats.compactions, 0u);
  EXPECT_EQ(stats.level0_files, 5u);
  gate_->Open();
  ASSERT_OK(db_->CompactAll());
  stats = db_->GetStats();
  EXPECT_EQ(stats.level0_files, 0u);
  for (const char* key : {"a", "b", "c", "d", "e"}) {
    EXPECT_EQ(Get(key), "v") << key;
  }
  ASSERT_OK(db_->CheckInvariants());
}

// And for a compaction that did not start; the one that runs began before
// CompactAll was called.
TEST_F(EngineHeldCompactionTest,
       CloseEndsTheWaitForACompactionThatDidNotStart) {
  OpenWithAHeldCompaction();
  Status compacted;
  std::thread compactor([&] { compacted = db_->CompactAll(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::thread closer([&] { EXPECT_OK(db_->Close()); });
  compactor.join();
  gate_->Open();
  closer.join();
  EXPECT_INVALID_ARGUMENT(compacted);
}

// CompactAll takes along what was flushed before it was called, also while
// another compaction runs that does not have it.
TEST_F(EngineHeldCompactionTest, CompactAllComesAfterTheCompactionThatRuns) {
  OpenWithAHeldCompaction(/*stop_writes_trigger=*/10);
  ASSERT_OK(db_->Put("d", "v"));
  std::thread compactor([&] { EXPECT_OK(db_->CompactAll()); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  gate_->Open();
  compactor.join();
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.flushes, 1u);
  EXPECT_EQ(stats.level0_files, 0u);
  EXPECT_EQ(Get("d"), "v");
}

// A compaction starts as soon as Level 0 holds level0_compaction_trigger
// files.
TEST_F(EngineTest, CompactionStartsWhenLevel0ReachesTheTrigger) {
  options_.level0_compaction_trigger = 2;
  options_.level0_stop_writes_trigger = 3;
  Open();
  for (const char* key : {"a", "b"}) {
    ASSERT_OK(db_->Put(key, "v"));
    ASSERT_OK(db_->FlushMemTable());
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (db_->GetStats().compactions == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "no compaction";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const EngineStats stats = db_->GetStats();
  EXPECT_EQ(stats.level0_files, 0u);
  EXPECT_EQ(stats.level1_files, 1u);
}

// ======================================================= Edges and errors

// Get and Scan see every write acknowledged before them, after many
// writes too.
TEST_F(EngineTest, ReadsSeeEveryEarlierWrite) {
  Open();
  KVMap model;
  for (int i = 0; i < 100; ++i) {
    const std::string key = test::NumberKey(i % 10);
    model[key] = std::to_string(i);
    ASSERT_OK(db_->Put(key, model[key]));
    EXPECT_EQ(Get(key), model[key]) << "write " << i;
  }
  EXPECT_EQ(ScanRange(db_.get(), "", "\xff"), model);
}

TEST_F(EngineTest, ValueOfTheMaximumSizeIsAccepted) {
  Open();
  ASSERT_OK(db_->Put("k", std::string(kMaxValueSize, 'v')));
  std::string value;
  ASSERT_OK(db_->Get("k", &value));
  EXPECT_EQ(value.size(), kMaxValueSize);
}

// FlushMemTable with an empty MemTable writes nothing.
TEST_F(EngineTest, FlushWithNothingToFlushDoesNothing) {
  Open();
  const auto files = Files();
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(db_->GetStats().flushes, 0u);
  EXPECT_EQ(Files(), files);
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(db_->GetStats().flushes, 1u);
}

TEST_F(EngineTest, CheckInvariantsFindsATableOfTheWrongSize) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  ASSERT_OK(db_->CheckInvariants());
  ASSERT_EQ(CountFiles(FileType::kTableFile), 1);
  for (const auto& name : Files()) {
    if (name.ends_with(".sst")) {
      std::unique_ptr<WritableFile> file;
      ASSERT_OK(env_->NewAppendableFile(std::string(kDb) + "/" + name, &file));
      ASSERT_OK(file->Append("x"));
      ASSERT_OK(file->Close());
    }
  }
  EXPECT_CORRUPTION(db_->CheckInvariants());
}

TEST_F(EngineTest, CheckInvariantsFindsAMissingLog) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->CheckInvariants());
  ASSERT_EQ(CountFiles(FileType::kWalFile), 1);
  for (const auto& name : Files()) {
    if (name.ends_with(".log")) {
      ASSERT_OK(env_->RemoveFile(std::string(kDb) + "/" + name));
    }
  }
  EXPECT_CORRUPTION(db_->CheckInvariants());
}

// A database written by hand: a manifest whose last sequence number is
// last_sequence, and WAL 2 with a put of each key.
void WriteDatabase(Env* env, SequenceNumber last_sequence,
                   const std::vector<std::string>& wal_keys) {
  ASSERT_OK(env->CreateDir(kDb));
  VersionEdit edit;
  edit.comparator_name = BytewiseComparator()->Name();
  edit.log_number = FileNumber(2);
  edit.next_file_number = FileNumber(3);
  edit.last_sequence = last_sequence;
  std::string record;
  edit.EncodeTo(&record);
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env->NewWritableFile(ManifestFileName(kDb, FileNumber(1)), &file));
  ASSERT_OK(wal::Writer(file.get()).AddPut("", record));
  ASSERT_OK(file->Close());
  ASSERT_OK(WriteStringToFile(env, "MANIFEST-000001\n", CurrentFileName(kDb)));
  ASSERT_OK(env->NewWritableFile(WalFileName(kDb, FileNumber(2)), &file));
  wal::Writer wal(file.get());
  for (const auto& key : wal_keys) {
    ASSERT_OK(wal.AddPut(key, "v"));
  }
  ASSERT_OK(file->Close());
}

// The last write takes kMaxSequenceNumber; the next one is refused, and
// the engine goes on.
TEST_F(EngineTest, SequenceNumbersEndAtTheMaximum) {
  WriteDatabase(env_.get(), kMaxSequenceNumber - 1, {});
  Open();
  ASSERT_OK(db_->Put("a", "1"));
  EXPECT_INVALID_ARGUMENT(db_->Put("b", "2"));
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "NOT_FOUND");
  Reopen();
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(db_->GetStats().last_sequence, kMaxSequenceNumber);
}

// A WAL with more records than sequence numbers left fails Open.
TEST_F(EngineTest, ReplayPastTheLastSequenceNumberIsCorruption) {
  WriteDatabase(env_.get(), kMaxSequenceNumber - 1, {"a", "b"});
  const Status s = TryOpen();
  EXPECT_CORRUPTION(s);
}

// Close syncs the WAL and reports a failed sync.
TEST_F(EngineTest, CloseReportsAFailedWalSync) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  fault_.SetFailSync(true);
  EXPECT_IO_ERROR(db_->Close());
  fault_.ClearFaults();
  Open();
  EXPECT_EQ(Get("k"), "v");  // appended before the sync
}

// After Close every call is InvalidArgument, also after a background error
// (which Close returned).
TEST_F(EngineTest, CallsAfterCloseAreInvalidArgumentAfterAnErrorToo) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  fault_.SetFailSync(true);
  EXPECT_IO_ERROR(db_->Sync());  // sticky from now on
  fault_.ClearFaults();
  EXPECT_IO_ERROR(db_->Close());
  EXPECT_INVALID_ARGUMENT(db_->Put("k", "v"));
  EXPECT_INVALID_ARGUMENT(db_->Delete("k"));
  std::string value;
  EXPECT_INVALID_ARGUMENT(db_->Get("k", &value));
  EXPECT_INVALID_ARGUMENT(db_->Scan("a", "z")->status());
  EXPECT_INVALID_ARGUMENT(db_->NewIterator()->status());
  EXPECT_INVALID_ARGUMENT(db_->Sync());
  EXPECT_INVALID_ARGUMENT(db_->FlushMemTable());
  EXPECT_INVALID_ARGUMENT(db_->CompactAll());
  EXPECT_INVALID_ARGUMENT(db_->CheckInvariants());
  EXPECT_INVALID_ARGUMENT(db_->Close());
}

// No key longer than kMaxKeySize was ever stored, so it is absent: Get needs
// no other answer for it.
TEST_F(EngineTest, GetOfAKeyAboveTheLimitIsNotFound) {
  Open();
  const std::string max_key(kMaxKeySize, 'k');
  ASSERT_OK(db_->Put(max_key, "v"));
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(Get(max_key), "v");
    EXPECT_EQ(Get(max_key + "k"), "NOT_FOUND");
    EXPECT_EQ(Get(std::string(2 * kMaxKeySize, 'k')), "NOT_FOUND");
    ASSERT_OK(db_->CompactAll());
  }
}

// Get, Scan and an iterator over many tables, none of them kept open for
// longer than its turn.
TEST_F(EngineTest, MaxOpenFilesLimitsTheOpenTables) {
  options_.env = &fault_;
  options_.max_open_files = 3;
  options_.target_file_size = 500;
  options_.block_size = 100;
  options_.block_cache_capacity = 0;
  Open();
  KVMap model;
  for (int i = 0; i < 400; ++i) {
    model[test::NumberKey(i)] = std::string(20, 'v');
    ASSERT_OK(db_->Put(test::NumberKey(i), model[test::NumberKey(i)]));
  }
  ASSERT_OK(db_->CompactAll());
  ASSERT_GT(db_->GetStats().level1_files, 10u);
  EXPECT_EQ(ScanAll(db_.get()), model);
  for (int i = 0; i < 400; i += 7) {
    EXPECT_EQ(Get(test::NumberKey(i)), model[test::NumberKey(i)]);
  }
  Reopen();
  EXPECT_EQ(ScanAll(db_.get()), model);
  EXPECT_LE(fault_.open_random_files(), 3);
  // One more while a new table is read back before it is published.
  EXPECT_LE(fault_.max_open_random_files(), 4);
}

// The system may allow the process fewer open files than the option asks for.
TEST_F(EngineTest, TablesTakeAtMostHalfOfTheFilesTheSystemAllows) {
  options_.env = &fault_;
  options_.target_file_size = 500;
  options_.block_size = 100;
  options_.block_cache_capacity = 0;
  ASSERT_GT(options_.max_open_files, 10);
  for (const size_t limit : {9, 1}) {  // the half of 1 is still one table
    fault_.SetMaxOpenFiles(limit);
    Open();
    KVMap model;
    for (int i = 0; i < 400; ++i) {
      model[test::NumberKey(i)] = std::string(20, 'v');
      ASSERT_OK(db_->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
    ASSERT_OK(db_->CompactAll());
    ASSERT_GT(db_->GetStats().level1_files, 10u);
    EXPECT_EQ(ScanAll(db_.get()), model);
    EXPECT_EQ(fault_.open_random_files(), limit == 9 ? 4 : 1);
  }
}

// A block read once is served by the block cache; without a cache every
// lookup reads the file.
TEST_F(EngineTest, BlockCacheServesRepeatedReads) {
  options_.env = &fault_;
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());
  EXPECT_EQ(Get("k"), "v");
  fault_.ResetCounters();
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(fault_.random_reads(), 0u);

  options_.block_cache_capacity = 0;
  Reopen();
  EXPECT_EQ(Get("k"), "v");
  fault_.ResetCounters();
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(fault_.random_reads(), 1u);
}

// Open fails if the manifest cannot be updated. The WAL it made for the new
// session stays, because the manifest may name it all the same; the next Open
// works and leaves one WAL.
TEST_F(EngineTest, FailedManifestUpdateAtOpenIsRepairedByTheNextOpen) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->FlushMemTable());  // an empty WAL: Open flushes nothing
  ASSERT_OK(db_->Close());
  options_.env = &fault_;
  fault_.SetFailing(test::FaultOp::kRename,
                    true);  // CURRENT is renamed into place
  const Status s = TryOpen();
  EXPECT_IO_ERROR(s);
  EXPECT_EQ(db_, nullptr);
  EXPECT_EQ(CountFiles(FileType::kTempFile), 0);
  fault_.ClearFaults();
  Open();
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(CountFiles(FileType::kWalFile), 1);
  EXPECT_EQ(CountFiles(FileType::kManifestFile), 1);
}

// The tables that Open wrote from the log are of no use without a new log:
// the old one still has their contents.
TEST_F(EngineTest, FailedLogCreationAtOpenLeavesNoFile) {
  Open();
  ASSERT_OK(db_->Put("k", "v"));
  ASSERT_OK(db_->Close());
  const std::vector<std::string> files = Files();
  options_.env = &fault_;
  fault_.SetFaultSuffix(".log");
  fault_.SetFailing(test::FaultOp::kOpenWrite, true);
  EXPECT_IO_ERROR(TryOpen());
  fault_.ClearFaults();
  EXPECT_EQ(Files(), files);
  Open();
  EXPECT_EQ(Get("k"), "v");
}

// A full MemTable needs a new log. If its name cannot be made durable, the
// write fails, the new file goes, and a later write tries again.
TEST_F(EngineTest, FailedLogCreationFailsOneWriteOnly) {
  options_.env = &fault_;
  options_.write_buffer_size = 4 * 1024;
  Open();
  const std::vector<std::string> files = Files();
  fault_.SetFailing(test::FaultOp::kSyncDir, true);
  const std::string value(500, 'v');
  int n = 0;
  Status s;
  while (s.ok() && n < 100) {
    s = db_->Put(test::NumberKey(n), value);
    n += s.ok() ? 1 : 0;
  }
  EXPECT_IO_ERROR(s);
  EXPECT_GT(n, 1);
  EXPECT_EQ(Files(), files);
  fault_.ClearFaults();
  ASSERT_OK(db_->Put(test::NumberKey(n), value));
  Reopen();
  for (int i = 0; i <= n; ++i) {
    EXPECT_EQ(Get(test::NumberKey(i)), value);
  }
  EXPECT_EQ(Get(test::NumberKey(n + 1)), "NOT_FOUND");
}

// ===================================================================== D-01

// Random puts and deletes with small buffers and files, so that flushes and
// compactions run all the time. The model is a std::map with the order of the
// engine's comparator. After every operation the touched key, a random key and
// a random small range are compared with it; every 1,000 operations the whole
// state, the invariants, and an iterator taken 1,000 operations earlier (an
// old snapshot); every 5,000 operations the engine is reopened. Scans are
// compared entry by entry, so their order counts.
class EngineModelTest : public EngineTest {
 protected:
  struct Less {
    const Comparator* cmp;
    bool operator()(const std::string& a, const std::string& b) const {
      return cmp->Compare(a, b) < 0;
    }
  };
  using Model = std::map<std::string, std::string, Less>;

  void Run(const Comparator* cmp, std::vector<std::string> keys, int num_ops) {
    options_.comparator = cmp;
    options_.write_buffer_size = 8 * 1024;
    options_.block_size = 512;
    options_.level0_compaction_trigger = 3;
    options_.level0_stop_writes_trigger = 6;
    options_.target_file_size = 16 * 1024;
    Open();
    const Less less{cmp};
    std::sort(keys.begin(), keys.end(), less);
    Random rnd(301);
    const std::vector<size_t> lengths = test::LengthsAroundVarintBoundary();
    const auto any_key = [&] { return keys[rnd.Uniform(keys.size())]; };
    const auto any_value = [&] {
      // One value in 200 is as long as two write buffers.
      const size_t n = rnd.Uniform(8) != 0 ? rnd.Uniform(120)
                       : rnd.Uniform(25) != 0
                           ? lengths[rnd.Uniform(lengths.size() - 1)]
                           : lengths.back();
      return test::RandomBytes(&rnd, n);
    };

    Model model(less);
    std::unique_ptr<Iterator> snapshot;
    Entries snapshot_model;
    const auto scan_all = [&] {
      auto it = db_->NewIterator();
      it->SeekToFirst();
      return CollectEntries(it.get());
    };
    for (int i = 0; i < num_ops; ++i) {
      SCOPED_TRACE("operation " + std::to_string(i));
      const std::string key = any_key();
      model.erase(key);  // the newest spelling of a key replaces the older one
      if (rnd.Uniform(10) < 7) {
        const std::string value = any_value();
        ASSERT_OK(db_->Put(key, value));
        model.emplace(key, value);
      } else {
        ASSERT_OK(db_->Delete(key));
      }
      ASSERT_EQ(Get(key), Expected(model, key));
      const std::string probe = any_key() + (rnd.Uniform(8) == 0 ? "?" : "");
      ASSERT_EQ(Get(probe), Expected(model, probe));
      const size_t first = rnd.Uniform(keys.size());
      const size_t last = std::min(first + rnd.Uniform(8), keys.size() - 1);
      ASSERT_EQ(CollectEntries(db_->Scan(keys[first], keys[last]).get()),
                Entries(model.lower_bound(keys[first]),
                        model.lower_bound(keys[last])));

      if (i % 1000 == 999) {
        ASSERT_EQ(scan_all(), Entries(model.begin(), model.end()));
        ASSERT_OK(db_->CheckInvariants());
        if (snapshot) {
          snapshot->SeekToFirst();
          ASSERT_EQ(CollectEntries(snapshot.get()), snapshot_model);
        }
        snapshot = db_->NewIterator();
        snapshot_model = Entries(model.begin(), model.end());
      }
      if (i % 5000 == 2499) {
        snapshot.reset();  // the next session deletes the files it may need
        Reopen();
        ASSERT_EQ(scan_all(), Entries(model.begin(), model.end()));
      }
    }
    // Counted since the last reopen.
    const EngineStats stats = db_->GetStats();
    EXPECT_GT(stats.flushes, 5u);
    EXPECT_GT(stats.compactions, 2u);
  }
};

TEST_F(EngineModelTest, D01_MatchesStdMapAfterEveryOperation) {
  Run(BytewiseComparator(), test::KeysOfEveryShape(300), 50000);
}

TEST_F(EngineModelTest, MatchesStdMapInReverseOrder) {
  static const test::ReverseComparator reverse;
  Run(&reverse, test::KeysOfEveryShape(300), 10000);
}

// Every key has several spellings.
TEST_F(EngineModelTest, MatchesStdMapWhenEqualKeysDifferInBytes) {
  static const test::CaseFoldComparator fold;
  std::vector<std::string> keys;
  for (int i = 0; i < 150; ++i) {
    for (const char* prefix : {"key", "Key", "KEY"}) {
      keys.push_back(prefix + std::to_string(i));
    }
  }
  Run(&fold, keys, 10000);
}

// ========================================================= Real file system

// A directory of its own, removed with its contents afterwards.
class EngineStdEnvTest : public ::testing::Test {
 protected:
  EngineStdEnvTest()
      : dir_(
            (std::filesystem::temp_directory_path() /
             ("lsm_engine_test_" +
              std::to_string(
                  std::chrono::steady_clock::now().time_since_epoch().count())))
                .generic_string()) {}
  ~EngineStdEnvTest() override {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  const std::string dir_;
};

TEST_F(EngineStdEnvTest, WorksOnTheRealFileSystem) {
  const std::string& dir = dir_;
  Options options;                      // env = nullptr: Env::Default()
  options.write_buffer_size = 1 << 20;  // few fsyncs: they are slow
  options.level0_compaction_trigger = 2;
  options.level0_stop_writes_trigger = 4;
  KVMap model;
  {
    std::unique_ptr<StorageEngine> db;
    ASSERT_OK(StorageEngine::Open(dir, options, &db));
    std::unique_ptr<StorageEngine> second;
    EXPECT_IO_ERROR(StorageEngine::Open(dir, options, &second));
    for (int i = 0; i < 1000; ++i) {
      const std::string key = test::NumberKey(i % 300);
      model[key] = std::to_string(i);
      ASSERT_OK(db->Put(key, model[key]));
      if (i == 500) {
        ASSERT_OK(db->FlushMemTable());
      }
    }
    for (int i = 0; i < 300; i += 7) {
      ASSERT_OK(db->Delete(test::NumberKey(i)));
      model.erase(test::NumberKey(i));
    }
    ASSERT_OK(db->CompactAll());
    ASSERT_OK(db->Sync());
    ASSERT_OK(db->Close());
  }
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(dir, options, &db));
  EXPECT_EQ(ScanAll(db.get()), model);
  ASSERT_OK(db->CheckInvariants());
}

#if !defined(_WIN32)
// While it lives, the process may open only this many files more.
class LimitOpenFiles {
 public:
  explicit LimitOpenFiles(int more) {
    EXPECT_EQ(getrlimit(RLIMIT_NOFILE, &saved_), 0);
    const int next_free = dup(0);  // the smallest number that is not in use
    EXPECT_GE(next_free, 0);
    EXPECT_EQ(close(next_free), 0);
    const rlimit low{static_cast<rlim_t>(next_free + more), saved_.rlim_max};
    EXPECT_EQ(setrlimit(RLIMIT_NOFILE, &low), 0);
  }
  ~LimitOpenFiles() { setrlimit(RLIMIT_NOFILE, &saved_); }

 private:
  rlimit saved_{};
};

Options ManySmallTables() {
  Options options;
  options.write_buffer_size = 4 << 20;
  options.block_size = 256;
  options.target_file_size = 1024;
  return options;
}

// A database with more tables than the process may have files open: the
// engine stays at max_open_files and a few more (options.h).
TEST_F(EngineStdEnvTest, ManyTablesUnderALowLimitOfOpenFiles) {
  Options options = ManySmallTables();
  options.max_open_files = 8;
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(dir_, options, &db));
  KVMap model;
  auto write = [&](int from, int to) {
    for (int i = from; i < to; ++i) {
      model[test::NumberKey(i)] = std::string(50, 'v');
      ASSERT_OK(db->Put(test::NumberKey(i), model[test::NumberKey(i)]));
    }
  };
  write(0, 1500);
  ASSERT_OK(db->CompactAll());
  ASSERT_GT(db->GetStats().level1_files, 50u);

  // The tables that are open now already have their numbers. Leave room for
  // the rest of the 8, and for the 6 other files.
  const LimitOpenFiles limit(14);

  EXPECT_EQ(ScanAll(db.get()), model);
  write(1000, 1100);
  ASSERT_OK(db->CompactAll());
  for (int i = 0; i < 1500; i += 13) {
    EXPECT_EQ(GetString(db.get(), test::NumberKey(i)), std::string(50, 'v'));
  }
  ASSERT_OK(db->Close());
  db.reset();
  ASSERT_OK(StorageEngine::Open(dir_, options, &db));
  EXPECT_EQ(ScanAll(db.get()), model);
  ASSERT_OK(db->CheckInvariants());
}

// The same with the default max_open_files, which is above the limit: nobody
// has to know the option to open a large database.
TEST_F(EngineStdEnvTest, DefaultOptionsFitTheLimitOfOpenFiles) {
  const Options options = ManySmallTables();
  KVMap model;
  auto write = [&](StorageEngine* db, const std::string& value) {
    for (int i = 0; i < 1500; ++i) {
      model[test::NumberKey(i)] = value;
      ASSERT_OK(db->Put(test::NumberKey(i), value));
    }
    ASSERT_OK(db->CompactAll());
    ASSERT_GT(db->GetStats().level1_files, 50u);
  };
  std::unique_ptr<StorageEngine> db;
  ASSERT_OK(StorageEngine::Open(dir_, options, &db));
  write(db.get(), std::string(50, 'v'));
  ASSERT_OK(db->Close());
  db.reset();
  const LimitOpenFiles limit(40);
  ASSERT_GT(static_cast<size_t>(options.max_open_files),
            Env::Default()->MaxOpenFiles());
  ASSERT_OK(StorageEngine::Open(dir_, options, &db));
  EXPECT_EQ(ScanAll(db.get()), model);
  write(db.get(), std::string(60, 'w'));
  EXPECT_EQ(ScanAll(db.get()), model);
  ASSERT_OK(db->CheckInvariants());
  ASSERT_OK(db->Close());
}
#endif

}  // namespace
}  // namespace lsm
