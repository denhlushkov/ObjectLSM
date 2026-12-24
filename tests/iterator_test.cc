// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The contract of lsm/iterator.h for the iterators that read files, checked
// with an error that occurs once and is gone: after it the iterator stays
// invalid and keeps the error, and it does not touch the files again. A
// damaged block cannot show the difference between "stays failed" and "fails
// again". Also: the iterator over a whole level.
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "compaction/compaction.h"
#include "compaction/merging_iterator.h"
#include "db/db_iter.h"
#include "db/level_iterator.h"
#include "db/version_set.h"
#include "fault_env.h"
#include "memtable/memtable.h"
#include "sstable/table.h"
#include "table_fixtures.h"
#include "test_util.h"

namespace lsm {
namespace {

using test::InternalEntry;
using test::PutEntry;

constexpr const char* kDb = "/db";

// Tables on a file system that can fail, with one open file at a time and no
// block cache: every block is read from the file, every time.
class TableFilesTest : public ::testing::Test {
 protected:
  TableFilesTest()
      : env_(NewMemEnv()), fault_(env_.get()), icmp_(BytewiseComparator()) {
    options_.block_size = 64;
    options_.block_cache_capacity = 0;
    options_.max_open_files = 1;
    EXPECT_OK(env_->CreateDir(kDb));
    resources_.emplace(options_, &fault_);
  }

  std::shared_ptr<TableFile> Table(const std::vector<InternalEntry>& entries) {
    const TableOptions topts = TableOptions::ForEngine(options_, &icmp_);
    const FileMetaData meta = test::BuildInternalTable(env_.get(), kDb, topts,
                                                       next_number_++, entries);
    std::shared_ptr<TableFile> file;
    EXPECT_OK(TableFile::Open(&fault_, kDb, topts, *resources_, meta, &file));
    return file;
  }
  // A table with the keys NumberKey(first), ..., every second number.
  std::shared_ptr<TableFile> NumberTable(int first, int n) {
    std::vector<InternalEntry> entries;
    for (int i = 0; i < n; ++i) {
      entries.push_back(PutEntry(test::NumberKey(first + 2 * i), 5, "value"));
    }
    return Table(entries);
  }
  static std::string UserKey(const Iterator& it) {
    return std::string(ExtractUserKey(it.key()));
  }
  static std::string Target(const std::string& user_key) {
    return MakeInternalKey(user_key, kMaxSequenceNumber, kValueTypeForSeek);
  }

  std::unique_ptr<Env> env_;
  test::FaultInjectionEnv fault_;
  InternalKeyComparator icmp_;
  Options options_;
  std::optional<ReadResources> resources_;
  uint64_t next_number_ = 2;
};

// ========================================================= errors stay

struct IteratorKind {
  const char* name;
  std::function<std::unique_ptr<Iterator>(
      const std::vector<std::shared_ptr<TableFile>>& tables,
      const InternalKeyComparator& icmp)>
      make;
  bool internal_keys = true;  // false: Seek takes a user key
};

std::unique_ptr<Iterator> MergeOf(
    const std::vector<std::shared_ptr<TableFile>>& tables,
    const InternalKeyComparator& icmp) {
  std::vector<std::unique_ptr<Iterator>> children;
  for (const auto& table : tables) {
    children.push_back(table->table().NewIterator());
  }
  return NewMergingIterator(&icmp, std::move(children));
}

const std::vector<IteratorKind>& IteratorKinds() {
  static CompactionStats stats;
  static const std::vector<IteratorKind> kinds = {
      {"Table", [](const auto& tables,
                   const auto&) { return tables[0]->table().NewIterator(); }},
      {"Level",
       [](const auto& tables, const auto& icmp) {
         return NewLevelIterator(&tables, &icmp);
       }},
      {"Merging", [](const auto& tables,
                     const auto& icmp) { return MergeOf(tables, icmp); }},
      {"Compaction",
       [](const auto& tables, const auto& icmp) {
         return NewCompactionIterator(MergeOf(tables, icmp),
                                      BytewiseComparator(), &stats);
       }},
      {"Engine",
       [](const auto& tables, const auto& icmp) {
         return NewDBIterator(nullptr, MergeOf(tables, icmp),
                              BytewiseComparator(), kMaxSequenceNumber,
                              std::nullopt, std::nullopt);
       },
       false},
  };
  return kinds;
}

class IteratorErrorTest : public TableFilesTest,
                          public ::testing::WithParamInterface<size_t> {};

// Fails file-system call 1, 2, ... of a scan, once.
TEST_P(IteratorErrorTest, ErrorThatOccursOnceStays) {
  const IteratorKind& kind = IteratorKinds()[GetParam()];
  const std::vector<std::shared_ptr<TableFile>> tables = {
      NumberTable(0, 10), NumberTable(20, 10), NumberTable(40, 10)};
  auto keys_of = [](Iterator* it) {
    std::vector<std::string> keys;
    for (; it->Valid(); it->Next()) {
      keys.emplace_back(it->key());
    }
    return keys;
  };
  const std::string middle = test::NumberKey(10);
  const std::string target = kind.internal_keys ? Target(middle) : middle;

  for (const bool seek : {false, true}) {
    auto start = [&](Iterator* it) {
      if (seek) {
        it->Seek(target);
      } else {
        it->SeekToFirst();
      }
    };
    auto healthy = kind.make(tables, icmp_);
    start(healthy.get());
    const std::vector<std::string> all = keys_of(healthy.get());
    ASSERT_OK(healthy->status());
    ASSERT_GE(all.size(), 5u);

    uint64_t k = 1;
    for (;; ++k) {
      ASSERT_LT(k, 1000u);
      SCOPED_TRACE((seek ? "Seek, call " : "SeekToFirst, call ") +
                   std::to_string(k));
      auto it = kind.make(tables, icmp_);
      fault_.FailNthCall(k);
      start(it.get());
      const std::vector<std::string> before = keys_of(it.get());
      if (!fault_.fault_injected()) {
        EXPECT_EQ(before, all);
        EXPECT_OK(it->status());
        fault_.ClearFaults();
        break;
      }
      // What came before the error is right, and the error is the end.
      ASSERT_LT(before.size(), all.size());
      EXPECT_TRUE(std::equal(before.begin(), before.end(), all.begin()));
      const Status first = it->status();
      EXPECT_IO_ERROR(first);
      const uint64_t calls = fault_.calls();
      for (int round = 0; round < 2; ++round) {
        it->SeekToFirst();
        EXPECT_FALSE(it->Valid());
        EXPECT_EQ(it->status(), first);
        it->Seek(target);
        EXPECT_FALSE(it->Valid());
        EXPECT_EQ(it->status(), first);
      }
      EXPECT_EQ(fault_.calls(), calls) << "reads files after an error";
      fault_.ClearFaults();
    }
    EXPECT_GE(k, 3u);
  }
}

INSTANTIATE_TEST_SUITE_P(Kinds, IteratorErrorTest,
                         ::testing::Range(size_t{0}, size_t{5}),
                         [](const auto& param) {
                           return std::string(
                               IteratorKinds()[param.param].name);
                         });

// A key without a tag cannot come from a healthy file. The iterators that
// parse keys stop at it, and a new seek does not start them again.
TEST(IteratorMalformedKeyTest, ScanStopsForGood) {
  const InternalKeyComparator icmp(BytewiseComparator());
  auto input = [&] {
    test::VectorIterator::Entries entries =
        test::InternalEntries(icmp, {PutEntry("a", 1, "v")});
    entries.emplace_back("short", "v");  // under 8 bytes
    return std::make_unique<test::VectorIterator>(std::move(entries));
  };
  CompactionStats stats;
  std::vector<std::unique_ptr<Iterator>> iterators;
  iterators.push_back(
      NewCompactionIterator(input(), BytewiseComparator(), &stats));
  iterators.push_back(NewDBIterator(nullptr, input(), BytewiseComparator(),
                                    kMaxSequenceNumber, std::nullopt,
                                    std::nullopt));
  for (const auto& it : iterators) {
    it->SeekToFirst();
    ASSERT_TRUE(it->Valid());
    EXPECT_EQ(it->value(), "v");
    it->Next();
    EXPECT_FALSE(it->Valid());
    const Status first = it->status();
    EXPECT_CORRUPTION(first);
    it->SeekToFirst();
    EXPECT_FALSE(it->Valid());
    EXPECT_EQ(it->status(), first);
    it->Seek("zzzzzzzzz");  // after the last entry
    EXPECT_FALSE(it->Valid());
    EXPECT_EQ(it->status(), first);
  }
}

// =============================================== a user key as the target

// A seek or a lookup with a key that is not an internal key stops the process
// wherever it enters the search (design doc 9.2): it never returns a wrong
// "not found".
using SearchKeyDeathTest = TableFilesTest;

TEST_F(SearchKeyDeathTest, UserKeyAsTheTargetStopsTheProcess) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const std::vector<std::shared_ptr<TableFile>> tables = {
      NumberTable(0, 10), NumberTable(20, 10), NumberTable(40, 10)};
  const std::string message = "not an internal key: 5 bytes";
  for (const IteratorKind& kind : IteratorKinds()) {
    if (kind.internal_keys) {
      auto it = kind.make(tables, icmp_);
      EXPECT_DEATH(it->Seek("apple"), message) << kind.name;
    }
  }
  EXPECT_DEATH(
      tables[0]->table().InternalGet("apple", [](auto, auto) {}).IgnoreError(),
      message);
  auto mem = MemTable::Create(icmp_);
  ASSERT_OK(mem->Put(1, "k", "v"));
  EXPECT_DEATH(mem->NewIterator()->Seek("apple"), message);
}

// ======================================================= LevelIterator

using LevelIteratorTest = TableFilesTest;

TEST_F(LevelIteratorTest, ReturnsTheEntriesOfAllTablesInOrder) {
  const std::vector<std::shared_ptr<TableFile>> tables = {
      NumberTable(0, 3), NumberTable(6, 1), NumberTable(8, 4)};
  auto it = NewLevelIterator(&tables, &icmp_);
  EXPECT_FALSE(it->Valid());  // not positioned yet
  for (int round = 0; round < 2; ++round) {
    int n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      EXPECT_EQ(UserKey(*it), test::NumberKey(2 * n));
      EXPECT_EQ(it->value(), "value");
      ++n;
    }
    EXPECT_EQ(n, 8);
    EXPECT_OK(it->status());
  }
}

TEST_F(LevelIteratorTest, LevelWithoutTablesIsEmpty) {
  const std::vector<std::shared_ptr<TableFile>> tables;
  auto it = NewLevelIterator(&tables, &icmp_);
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  it->Seek(Target("a"));
  EXPECT_FALSE(it->Valid());
  EXPECT_OK(it->status());
}

// Every target: each key, the gaps between the keys of a table and between
// two tables, before the first key and after the last one.
TEST_F(LevelIteratorTest, SeekFindsTheFirstKeyAtOrAfterTheTarget) {
  const std::vector<std::shared_ptr<TableFile>> tables = {
      NumberTable(10, 3), NumberTable(20, 1), NumberTable(30, 4)};
  const std::vector<int> numbers = {10, 12, 14, 20, 30, 32, 34, 36};
  auto it = NewLevelIterator(&tables, &icmp_);
  for (int target = 8; target <= 38; ++target) {
    SCOPED_TRACE(target);
    const auto expected =
        std::lower_bound(numbers.begin(), numbers.end(), target);
    it->Seek(Target(test::NumberKey(target)));
    ASSERT_EQ(it->Valid(), expected != numbers.end());
    if (it->Valid()) {
      EXPECT_EQ(UserKey(*it), test::NumberKey(*expected));
      it->Next();  // also over the end of a table
      ASSERT_EQ(it->Valid(), expected + 1 != numbers.end());
      if (it->Valid()) {
        EXPECT_EQ(UserKey(*it), test::NumberKey(*(expected + 1)));
      }
    }
    EXPECT_OK(it->status());
  }
}

// The version of the last key of a table that the target names may lie after
// the table's last entry: then the next table has the answer.
TEST_F(LevelIteratorTest, SeekComparesSequenceNumbersToo) {
  const std::vector<std::shared_ptr<TableFile>> tables = {
      Table({PutEntry("a", 1, "a1"), PutEntry("b", 7, "b7")}),
      Table({PutEntry("c", 3, "c3")})};
  auto it = NewLevelIterator(&tables, &icmp_);
  it->Seek(MakeInternalKey("b", 7, kValueTypeForSeek));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->value(), "b7");
  it->Seek(MakeInternalKey("b", 7, kTypeValue));  // the last entry itself
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->value(), "b7");
  it->Seek(MakeInternalKey("b", 6, kValueTypeForSeek));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->value(), "c3");
}

// Only the table that can hold the target is read.
TEST_F(LevelIteratorTest, SeekReadsOneTable) {
  std::vector<std::shared_ptr<TableFile>> tables;
  for (int i = 0; i < 20; ++i) {
    tables.push_back(NumberTable(100 * i, 10));
  }
  auto it = NewLevelIterator(&tables, &icmp_);
  fault_.ResetCounters();
  it->Seek(Target(test::NumberKey(702)));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(UserKey(*it), test::NumberKey(702));
  EXPECT_EQ(fault_.random_reads(), 1u);
}

}  // namespace
}  // namespace lsm
