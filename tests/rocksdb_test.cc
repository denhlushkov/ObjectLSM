// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// D-02 (design doc 6.1, L3): range scans give what RocksDB gives, at the
// edges of the range and for a random history. RocksDB is written by others:
// an agreement with it also checks how the test model reads the contract.
//
// Built only with -DLSM_WITH_ROCKSDB=ON (needs RocksDB, e.g. the package
// librocksdb-dev); one job of the CI does it. The same edges are compared
// with a std::map in EngineScanTest, which runs everywhere.
#include <gtest/gtest.h>
#include <rocksdb/db.h>
#include <rocksdb/env.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "engine_fixtures.h"
#include "lsm/db.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::CollectEntries;
using test::Entries;
using test::kDb;

rocksdb::Slice ToSlice(const std::string& s) { return {s.data(), s.size()}; }

// Entries from the iterator's current position to its end.
Entries CollectRocks(rocksdb::Iterator* it) {
  Entries out;
  for (; it->Valid(); it->Next()) {
    out.emplace_back(it->key().ToString(), it->value().ToString());
  }
  EXPECT_TRUE(it->status().ok()) << it->status().ToString();
  return out;
}

// A RocksDB iterator over [start, end). It owns the bounds, which the
// iterator reads through pointers.
class RocksRange {
 public:
  RocksRange(rocksdb::DB* db, std::string start, std::string end)
      : start_(std::move(start)),
        end_(std::move(end)),
        start_slice_(ToSlice(start_)),
        end_slice_(ToSlice(end_)) {
    rocksdb::ReadOptions options;
    options.iterate_lower_bound = &start_slice_;
    options.iterate_upper_bound = &end_slice_;
    it_.reset(db->NewIterator(options));
    it_->SeekToFirst();
  }
  RocksRange(const RocksRange&) = delete;
  RocksRange& operator=(const RocksRange&) = delete;

  rocksdb::Iterator* get() { return it_.get(); }

 private:
  const std::string start_;
  const std::string end_;
  const rocksdb::Slice start_slice_;
  const rocksdb::Slice end_slice_;
  std::unique_ptr<rocksdb::Iterator> it_;
};

// The two engines get the same writes. Both keep their files in memory, have
// small buffers and a Bloom filter, and compact when they are told to.
class RocksDbTest : public ::testing::Test {
 protected:
  RocksDbTest() : rocks_env_(rocksdb::NewMemEnv(rocksdb::Env::Default())) {}

  void SetUp() override { Open(); }

  void Open() {
    Options options = test::SmallOptions(env_.get());
    options.block_size = 64;
    options.target_file_size = 512;
    test::TurnOffAutomaticCompaction(&options);
    ASSERT_OK(StorageEngine::Open(kDb, options, &db_));

    rocksdb::Options rocks;
    rocks.env = rocks_env_.get();
    rocks.create_if_missing = true;
    rocks.compression = rocksdb::kNoCompression;
    rocks.disable_auto_compactions = true;
    rocksdb::BlockBasedTableOptions table;
    table.block_size = 64;
    table.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10));
    rocks.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table));
    rocksdb::DB* db = nullptr;
    const rocksdb::Status s = rocksdb::DB::Open(rocks, kDb, &db);
    ASSERT_TRUE(s.ok()) << s.ToString();
    rocks_.reset(db);
  }

  void Reopen() {
    db_.reset();
    rocks_.reset();
    ASSERT_NO_FATAL_FAILURE(Open());
  }

  void Put(const std::string& key, const std::string& value) {
    ASSERT_OK(db_->Put(key, value));
    ASSERT_TRUE(rocks_->Put({}, ToSlice(key), ToSlice(value)).ok());
  }
  void Delete(const std::string& key) {
    ASSERT_OK(db_->Delete(key));
    ASSERT_TRUE(rocks_->Delete({}, ToSlice(key)).ok());
  }
  void Flush() {
    ASSERT_OK(db_->FlushMemTable());
    ASSERT_TRUE(rocks_->Flush({}).ok());
  }
  void Compact() {
    ASSERT_OK(db_->CompactAll());
    ASSERT_TRUE(
        rocks_->CompactRange(rocksdb::CompactRangeOptions(), nullptr, nullptr)
            .ok());
  }

  void ExpectSameScan(const std::string& start, const std::string& end) {
    SCOPED_TRACE("[" + ::testing::PrintToString(start) + ", " +
                 ::testing::PrintToString(end) + ")");
    RocksRange rocks(rocks_.get(), start, end);
    EXPECT_EQ(CollectEntries(db_->Scan(start, end).get()),
              CollectRocks(rocks.get()));
  }

  void ExpectSameContents() {
    auto it = db_->NewIterator();
    it->SeekToFirst();
    std::unique_ptr<rocksdb::Iterator> rocks(rocks_->NewIterator({}));
    rocks->SeekToFirst();
    EXPECT_EQ(CollectEntries(it.get()), CollectRocks(rocks.get()));
  }

  std::unique_ptr<Env> env_ = NewMemEnv();
  std::unique_ptr<StorageEngine> db_;
  std::unique_ptr<rocksdb::Env> rocks_env_;
  std::unique_ptr<rocksdb::DB> rocks_;
};

// The cases that D-02 names: an empty range, a range outside the keys, and
// keys with a common prefix; and bounds that are keys, deleted keys, or lie
// between two keys. Every pair of bounds, in every state of the data.
TEST_F(RocksDbTest, D02_ScansAtTheEdges) {
  const std::string zero(1, '\0');
  const std::vector<std::string> keys = {
      "",  "b",     "b" + zero,  "ba",         "bab",     "bb",
      "c", "user",  "user:",     "user:1",     "user:10", "user:2",
      "v", "v\xff", "v\xff\xff", "v\xff\xffz", "w\x7f",   "w\x80"};
  std::vector<std::string> bounds = keys;
  for (const char* extra : {"a", "bZ", "bz", "d", "user;", "user:1a", "user:3",
                            "zz", "\xff\xff\xff"}) {
    bounds.emplace_back(extra);
  }
  const auto expect_same = [&] {
    for (const auto& start : bounds) {
      for (const auto& end : bounds) {
        ASSERT_NO_FATAL_FAILURE(ExpectSameScan(start, end));
      }
    }
    ExpectSameContents();
  };

  {
    SCOPED_TRACE("no data");
    expect_same();
  }
  for (const auto& key : keys) {
    ASSERT_NO_FATAL_FAILURE(Put(key, "first " + key));
  }
  {
    SCOPED_TRACE("in the MemTable");
    expect_same();
  }
  ASSERT_NO_FATAL_FAILURE(Compact());
  {
    SCOPED_TRACE("in Level 1");
    expect_same();
  }
  ASSERT_NO_FATAL_FAILURE(Delete("b"));
  ASSERT_NO_FATAL_FAILURE(Delete("user:1"));
  ASSERT_NO_FATAL_FAILURE(Put("bb", "second"));
  ASSERT_NO_FATAL_FAILURE(Flush());
  ASSERT_NO_FATAL_FAILURE(Delete("w\x80"));  // the largest key
  ASSERT_NO_FATAL_FAILURE(Delete(""));       // the smallest key
  ASSERT_NO_FATAL_FAILURE(Put("user:1", "third"));
  {
    SCOPED_TRACE("in the MemTable, Level 0 and Level 1");
    expect_same();
  }
  ASSERT_NO_FATAL_FAILURE(Compact());
  {
    SCOPED_TRACE("compacted again");
    expect_same();
  }
}

// A Seek of an iterator over a range: below it, inside it, at its exclusive
// end and above it.
TEST_F(RocksDbTest, D02_SeeksStayInsideTheRange) {
  for (const char* key : {"a", "c", "d", "e", "g", "h"}) {
    ASSERT_NO_FATAL_FAILURE(Put(key, std::string("value of ") + key));
  }
  ASSERT_NO_FATAL_FAILURE(Delete("d"));
  for (const char* start : {"", "b", "c", "h"}) {
    for (const char* end : {"c", "f", "g", "z"}) {
      if (std::string(start) >= end) {
        continue;  // RocksDB does not define a Seek with crossed bounds
      }
      auto it = db_->Scan(start, end);
      RocksRange rocks(rocks_.get(), start, end);
      for (const char* target :
           {"g", "", "a", "b", "c", "cc", "d", "e", "f", "h", "zz"}) {
        SCOPED_TRACE(std::string("[") + start + ", " + end + ") seek " +
                     target);
        it->Seek(target);
        rocks.get()->Seek(target);
        EXPECT_EQ(CollectEntries(it.get()), CollectRocks(rocks.get()));
      }
    }
  }
}

// Random writes, flushes, compactions and reopens. Scans with random bounds,
// point reads, and iterators that were opened before later writes.
TEST_F(RocksDbTest, D02_RandomHistory) {
  Random rnd(20261212);
  const std::vector<std::string> keys = test::SmallAlphabetKeys(5);
  const auto any_key = [&] { return keys[rnd.Uniform(keys.size())]; };

  struct Pinned {
    std::unique_ptr<Iterator> ours;
    std::unique_ptr<rocksdb::Iterator> theirs;
  };
  std::vector<Pinned> pinned;
  const auto check_pinned = [&] {
    for (auto& p : pinned) {
      p.ours->SeekToFirst();
      p.theirs->SeekToFirst();
      EXPECT_EQ(CollectEntries(p.ours.get()), CollectRocks(p.theirs.get()));
    }
    pinned.clear();  // RocksDB needs its iterators gone before it closes
  };

  for (int i = 0; i < 20000 && !HasFailure(); ++i) {
    const std::string key = any_key();
    if (rnd.OneIn(3)) {
      ASSERT_NO_FATAL_FAILURE(Delete(key));
    } else {
      ASSERT_NO_FATAL_FAILURE(
          Put(key, test::RandomString(&rnd, rnd.Uniform(40))));
    }
    if (i % 10 == 0) {
      ExpectSameScan(any_key(), any_key());
      const std::string read = any_key();
      std::string expected;
      if (!rocks_->Get({}, ToSlice(read), &expected).ok()) {
        expected = "NOT_FOUND";
      }
      EXPECT_EQ(test::GetString(db_.get(), read), expected) << read;
    }
    if (i % 400 == 0) {
      pinned.push_back({db_->NewIterator(), std::unique_ptr<rocksdb::Iterator>(
                                                rocks_->NewIterator({}))});
    }
    if (i % 500 == 499) {
      ASSERT_NO_FATAL_FAILURE(Flush());
    }
    if (i % 2000 == 1999) {
      ASSERT_NO_FATAL_FAILURE(Compact());
    }
    if (i % 3000 == 2999) {
      check_pinned();
      ASSERT_NO_FATAL_FAILURE(Reopen());
    }
  }
  check_pinned();
  ExpectSameContents();
  EXPECT_GT(db_->GetStats().last_sequence, 19999u);
}

}  // namespace
}  // namespace lsm
