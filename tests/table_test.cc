// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for SSTable building and reading (design doc: 4.3, 9.2, U-04, F-01).
#include "sstable/table.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <iterator>
#include <latch>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "cache/lru_cache.h"
#include "fault_env.h"
#include "format/dbformat.h"
#include "sstable/block.h"
#include "sstable/block_builder.h"
#include "sstable/format.h"
#include "sstable/table_builder.h"
#include "table_fixtures.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"

namespace lsm {
namespace {

using test::KVMap;

class TableTest : public ::testing::Test {
 protected:
  TableTest() : base_env_(NewMemEnv()), env_(base_env_.get()) {
    EXPECT_OK(base_env_->CreateDir("/t"));
  }

  uint64_t Build(const KVMap& data,
                 const TableOptions& opts = test::PlainTableOptions()) {
    const test::BuiltTable built = test::WriteTable(&env_, kFile, opts, data);
    EXPECT_OK(built.status);
    last_num_blocks_ = built.num_data_blocks;
    return built.file_size;
  }

  Status Open(std::shared_ptr<Table>* table, LRUCache* cache = nullptr,
              const TableOptions& opts = test::PlainTableOptions()) {
    return test::OpenTable(&env_, kFile, opts, cache, table);
  }

  std::string Contents() {
    std::string data;
    EXPECT_OK(ReadFileToString(base_env_.get(), kFile, &data));
    return data;
  }
  void Overwrite(const std::string& data) {
    ASSERT_OK(WriteStringToFile(base_env_.get(), data, kFile));
  }
  // Rewrites the footer CRC after a test changed a footer field.
  static void FixFooterCrc(std::string* contents) {
    char* f = contents->data() + contents->size() - Footer::kEncodedLength;
    EncodeFixed32(f + Footer::kCrcOffset, crc32::Value(f, Footer::kCrcOffset));
  }
  static char* FooterField(std::string* contents, size_t offset) {
    return contents->data() + contents->size() - Footer::kEncodedLength +
           offset;
  }

  const std::string kFile = "/t/000001.sst";
  std::unique_ptr<Env> base_env_;
  test::FaultInjectionEnv env_;
  uint64_t last_num_blocks_ = 0;
};

// ------------------------------------------------------ known answers

TEST_F(TableTest, MagicNumberKnownAnswer) {
  Build(test::NumberedData(10));
  const std::string contents = Contents();
  EXPECT_EQ(contents.substr(contents.size() - 8),
            std::string("\x31\x56\x4B\x5F\x4D\x53\x47\xDB", 8));
}

TEST_F(TableTest, FooterFieldsKnownAnswer) {
  const uint64_t size = Build(test::NumberedData(10));
  std::string contents = Contents();
  ASSERT_EQ(contents.size(), size);
  const char* f = FooterField(&contents, 0);
  EXPECT_EQ(DecodeFixed32(f + 32), 2u);  // format version
  EXPECT_EQ(DecodeFixed32(f + 36), 0u);  // flags: filter over whole keys
  EXPECT_EQ(DecodeFixed32(f + 40), crc32::Value("lsm.BytewiseComparator"));
  EXPECT_EQ(DecodeFixed32(f + 44), crc32::Value(f, 44));
  // The index block (and its trailer) ends where the footer starts, and the
  // filter block ends where the index block starts.
  const uint64_t filter_offset = DecodeFixed64(f + 0);
  const uint64_t filter_size = DecodeFixed64(f + 8);
  const uint64_t index_offset = DecodeFixed64(f + 16);
  const uint64_t index_size = DecodeFixed64(f + 24);
  EXPECT_EQ(filter_offset + filter_size + BlockTrailerSize(2), index_offset);
  EXPECT_EQ(index_offset + index_size + BlockTrailerSize(2) + 56, size);
}

TEST_F(TableTest, FilterOverUserKeysSetsFlag) {
  const InternalKeyComparator icmp(BytewiseComparator());
  const TableOptions opts(&icmp, /*filter_over_user_keys=*/true);
  KVMap data;
  data[MakeInternalKey("a", 1, kTypeValue)] = "v";
  Build(data, opts);
  std::string contents = Contents();
  EXPECT_EQ(DecodeFixed32(FooterField(&contents, Footer::kFlagsOffset)),
            Footer::kFlagFilterOnUserKey);
}

TEST_F(TableTest, FooterEncodeAppendsToNonEmptyBuffer) {
  Footer footer;
  footer.set_index_handle(BlockHandle(7, 9));
  std::string alone;
  footer.EncodeTo(&alone);
  std::string buffer = "xyz";
  footer.EncodeTo(&buffer);
  EXPECT_EQ(buffer, "xyz" + alone);
  Footer decoded;
  ASSERT_OK(decoded.DecodeFrom(std::string_view(buffer).substr(3)));
  EXPECT_EQ(decoded.index_handle().offset(), 7u);
  EXPECT_EQ(decoded.index_handle().size(), 9u);
}

// The data block layout of design doc 4.3, through the TableBuilder.
TEST_F(TableTest, FirstDataBlockKnownAnswer) {
  Build({{"a", "12"}, {"abc", "3456"}});
  const std::string contents = Contents();
  const std::string block = std::string(
                                "\x00\x01\x02"
                                "a"
                                "12",
                                6) +
                            std::string(
                                "\x01\x02\x04"
                                "bc"
                                "3456",
                                9) +
                            std::string("\x00\x00\x00\x00\x01\x00\x00\x00", 8);
  EXPECT_EQ(contents.substr(0, block.size()), block);
  EXPECT_EQ(DecodeFixed32(contents.data() + block.size()), crc32::Value(block));
}

// ------------------------------------------------------ round trips

TEST_F(TableTest, EmptyTableHasNoEntries) {
  Build({});
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  EXPECT_TRUE(test::ScanTable(*table, &s).empty());
  EXPECT_OK(s);
  std::string value;
  bool found = true;
  ASSERT_OK(table->Get("x", &value, &found));
  EXPECT_FALSE(found);
}

TEST_F(TableTest, RoundTripAcrossManyBlocks) {
  const KVMap data = test::NumberedData(5000);
  Build(data);
  EXPECT_GT(last_num_blocks_, 100u);  // ~120 bytes/entry in 4 KB blocks
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  EXPECT_EQ(test::ScanTable(*table, &s), data);
  EXPECT_OK(s);
}

TEST_F(TableTest, LongKeysAndValuesRoundTrip) {
  KVMap data;
  for (size_t len : test::LengthsAroundVarintBoundary()) {
    data[std::string(len, 'k') + std::to_string(len)] = std::string(len, 'v');
  }
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  EXPECT_EQ(test::ScanTable(*table, &s), data);
  EXPECT_OK(s);
}

TEST_F(TableTest, PointLookupsFindEveryKey) {
  const KVMap data = test::NumberedData(2000);
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  for (const auto& [k, v] : data) {
    std::string value;
    bool found = false;
    ASSERT_OK(table->Get(k, &value, &found));
    ASSERT_TRUE(found) << k;
    ASSERT_EQ(value, v);
  }
}

TEST_F(TableTest, PointLookupsOfAbsentKeysFindNothing) {
  Build(test::NumberedData(2000));
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  for (const std::string& key : {test::NumberKey(1), std::string("a"),
                                 std::string("zzzz"), std::string()}) {
    std::string value;
    bool found = true;
    ASSERT_OK(table->Get(key, &value, &found));
    EXPECT_FALSE(found) << key;
  }
}

TEST_F(TableTest, SeekPositionsAtFirstKeyGreaterOrEqual) {
  const KVMap data = test::NumberedData(1000);
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  auto it = table->NewIterator();
  for (uint64_t i = 0; i < 3100; i += 7) {  // the last key is 2997
    const std::string target = test::NumberKey(i);
    it->Seek(target);
    const auto expected = data.lower_bound(target);
    if (expected == data.end()) {
      EXPECT_FALSE(it->Valid());
    } else {
      ASSERT_TRUE(it->Valid());
      EXPECT_EQ(it->key(), expected->first);
    }
  }
  EXPECT_OK(it->status());
}

// The iterator remembers the block that it stands in. Past the last key it
// stands in none, also if the next target is in the block that it left.
TEST_F(TableTest, SeekBackFromTheEnd) {
  const KVMap data = test::NumberedData(100);
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  const std::string& last = data.rbegin()->first;
  auto it = table->NewIterator();
  for (int round = 0; round < 2; ++round) {
    it->Seek(last);
    ASSERT_TRUE(it->Valid());
    EXPECT_EQ(it->key(), last);
    if (round == 0) {
      it->Next();
    } else {
      it->Seek(last + "x");
    }
    EXPECT_FALSE(it->Valid());
  }
  it->Seek(last);
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), last);
  EXPECT_OK(it->status());
}

TEST_F(TableTest, ScanYieldsEveryEntryOnceInOrder) {
  const KVMap data = test::NumberedData(500);
  Build(data);
  ASSERT_GT(last_num_blocks_, 1u);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  std::vector<std::string> keys;
  auto it = table->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    keys.emplace_back(it->key());
    ASSERT_LE(keys.size(), data.size());
  }
  EXPECT_OK(it->status());
  std::vector<std::string> expected;
  for (const auto& [k, v] : data) {
    expected.push_back(k);
  }
  EXPECT_EQ(keys, expected);
}

TEST_F(TableTest, PointLookupsOfLongKeysFindEveryKey) {
  KVMap data;
  for (int i = 0; i < 200; ++i) {
    data[std::string(60, 'k') + test::NumberKey(i)] = "v" + std::to_string(i);
  }
  TableOptions opts = test::PlainTableOptions();
  opts.block_size = 256;
  Build(data, opts);
  ASSERT_GT(last_num_blocks_, 10u);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table, nullptr, opts));
  for (const auto& [k, v] : data) {
    std::string value;
    bool found = false;
    ASSERT_OK(table->Get(k, &value, &found));
    ASSERT_TRUE(found) << k;
    EXPECT_EQ(value, v);
  }
}

// The iterator keeps its data block while seeks stay inside it.
TEST_F(TableTest, SeeksWithinTheCurrentBlockReadItOnce) {
  const KVMap data = test::NumberedData(500);
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));  // no block cache
  auto it = table->NewIterator();
  auto k = data.begin();
  for (int i = 0; i < 3; ++i, ++k) {
    it->Seek(k->first);
    ASSERT_TRUE(it->Valid());
    EXPECT_EQ(it->key(), k->first);
  }
  EXPECT_EQ(table->GetStats().block_reads, 1u);
}

// ----------------------------------------------- filter and cache

TEST_F(TableTest, FilterRejectionsAreCountedExactly) {
  Build(test::NumberedData(1000));
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  ASSERT_TRUE(table->has_filter());
  uint64_t rejected = 0;
  for (int i = 0; i < 2000; ++i) {
    const std::string key = "absent" + std::to_string(i);
    rejected += table->KeyMayMatch(key) ? 0 : 1;
    std::string value;
    bool found = true;
    ASSERT_OK(table->Get(key, &value, &found));
    EXPECT_FALSE(found);
  }
  EXPECT_EQ(table->GetStats().filter_negatives, rejected);
  EXPECT_GE(rejected, 2000u * 97 / 100);  // ~1% false positives
}

TEST_F(TableTest, FilterSkipsDiskReadsForAbsentKeys) {
  Build(test::NumberedData(1000));
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  env_.ResetCounters();
  for (int i = 0; i < 2000; ++i) {
    std::string value;
    bool found = true;
    ASSERT_OK(table->Get("absent" + std::to_string(i), &value, &found));
  }
  EXPECT_LE(env_.random_reads(), 2000u * 3 / 100);
}

TEST_F(TableTest, TableWithoutFilterStillFindsKeys) {
  TableOptions opts = test::PlainTableOptions();
  opts.bloom_bits_per_key = 0;
  const KVMap data = test::NumberedData(100);
  Build(data, opts);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table, nullptr, opts));
  EXPECT_FALSE(table->has_filter());
  EXPECT_TRUE(table->KeyMayMatch("anything"));
  std::string value;
  bool found = false;
  ASSERT_OK(table->Get(data.begin()->first, &value, &found));
  EXPECT_TRUE(found);
  EXPECT_EQ(value, data.begin()->second);
}

TEST_F(TableTest, BlockCacheServesRepeatedReads) {
  const KVMap data = test::NumberedData(1000);
  Build(data);
  LRUCache cache(1 << 20, 0);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table, &cache));
  std::string value;
  bool found = false;
  const std::string key = data.begin()->first;
  ASSERT_OK(table->Get(key, &value, &found));
  env_.ResetCounters();
  for (int i = 0; i < 100; ++i) {
    ASSERT_OK(table->Get(key, &value, &found));
  }
  EXPECT_EQ(env_.random_reads(), 0u);  // all served from the cache
  const TableReadStats stats = table->GetStats();
  EXPECT_EQ(stats.block_reads, 1u);
  EXPECT_EQ(stats.cache_hits, 100u);
}

// Two tables with the same block layout on one cache.
TEST_F(TableTest, TwoTablesOnOneCacheReturnTheirOwnData) {
  KVMap a;
  KVMap b;
  for (int i = 0; i < 300; ++i) {
    a[test::NumberKey(i)] = "A-" + test::NumberKey(i);
    b[test::NumberKey(i)] = "B-" + test::NumberKey(i);
  }
  TableOptions opts = test::PlainTableOptions();
  opts.paranoid_cache_checks = true;
  ASSERT_OK(test::WriteTable(base_env_.get(), "/t/a.sst", opts, a).status);
  ASSERT_OK(test::WriteTable(base_env_.get(), "/t/b.sst", opts, b).status);
  LRUCache cache(1 << 20, 1);
  std::shared_ptr<Table> ta;
  std::shared_ptr<Table> tb;
  ASSERT_OK(test::OpenTable(base_env_.get(), "/t/a.sst", opts, &cache, &ta));
  ASSERT_OK(test::OpenTable(base_env_.get(), "/t/b.sst", opts, &cache, &tb));
  for (int round = 0; round < 2; ++round) {
    for (int i = 0; i < 300; ++i) {
      std::string va;
      std::string vb;
      bool fa = false;
      bool fb = false;
      ASSERT_OK(ta->Get(test::NumberKey(i), &va, &fa));
      ASSERT_OK(tb->Get(test::NumberKey(i), &vb, &fb));
      ASSERT_EQ(va, a[test::NumberKey(i)]);
      ASSERT_EQ(vb, b[test::NumberKey(i)]);
    }
  }
  Status s;
  EXPECT_EQ(test::ScanTable(*ta, &s), a);
  EXPECT_EQ(test::ScanTable(*tb, &s), b);
}

// ----------------------------------------------------- restart intervals

TEST_F(TableTest, DataBlocksUseTheConfiguredRestartInterval) {
  KVMap data;
  for (const auto& k : test::KeysWithLongSharedPrefixes(500)) {
    data[k] = "v";
  }
  TableOptions r16 = test::PlainTableOptions();
  r16.block_restart_interval = 16;
  TableOptions r1 = test::PlainTableOptions();
  r1.block_restart_interval = 1;
  const uint64_t size16 = Build(data, r16);
  const uint64_t size1 = Build(data, r1);
  EXPECT_LT(size16, size1 / 2);
}

TEST_F(TableTest, IndexBlockHasARestartAtEveryEntry) {
  TableOptions opts = test::PlainTableOptions();
  opts.block_restart_interval = 16;
  opts.block_size = 256;
  Build(test::NumberedData(500), opts);
  const std::string contents = Contents();
  const Footer footer = test::ReadFooter(contents);
  const std::string index = contents.substr(footer.index_handle().offset(),
                                            footer.index_handle().size());
  std::shared_ptr<const Block> block;
  ASSERT_OK(Block::Create(index, &block));
  auto it = NewBlockIterator(block, BytewiseComparator());
  uint32_t entries = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    ++entries;
  }
  EXPECT_EQ(entries, last_num_blocks_);
  EXPECT_EQ(block->num_restarts(), entries);
}

// ------------------------------------------------------ builder misuse

TEST_F(TableTest, OutOfOrderKeysAreRejected) {
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(test::PlainTableOptions(), file.get());
  builder.Add("b", "1");
  builder.Add("a", "2");
  EXPECT_INVALID_ARGUMENT(builder.status());
  EXPECT_INVALID_ARGUMENT(builder.Finish());
}

TEST_F(TableTest, NothingIsAddedAfterAnError) {
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(test::PlainTableOptions(), file.get());
  builder.Add("b", "1");
  builder.Add("a", "2");
  const Status first = builder.status();
  EXPECT_INVALID_ARGUMENT(first);
  builder.Add("c", std::string(10000, 'v'));  // more than a block
  builder.Add("c", "3");                      // another error
  EXPECT_EQ(builder.NumEntries(), 1u);
  EXPECT_EQ(builder.status(), first);
  EXPECT_EQ(builder.Finish(), first);
  uint64_t size = 1;
  ASSERT_OK(env_.GetFileSize(kFile, &size));
  EXPECT_EQ(size, 0u);
}

// One call on the file fails, and the ones after it would work: Finish
// reports the error all the same.
TEST_F(TableTest, EveryFailedWriteIsReported) {
  const KVMap data = test::NumberedData(50);
  TableOptions opts = test::PlainTableOptions();
  opts.block_size = 512;
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 1000u);
    std::unique_ptr<WritableFile> file;
    ASSERT_OK(env_.NewWritableFile(kFile, &file));
    TableBuilder builder(opts, file.get());
    env_.FailNthCall(k);
    for (const auto& [key, value] : data) {
      builder.Add(key, value);
    }
    const Status s = builder.Finish();
    if (!env_.fault_injected()) {
      ASSERT_OK(s);
      break;
    }
    EXPECT_IO_ERROR(s) << "call " << k;
  }
  EXPECT_GT(k, 30u);  // two writes and a flush for each of the ~10 blocks
}

TEST_F(TableTest, EqualKeyTwiceIsRejected) {
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(test::PlainTableOptions(), file.get());
  builder.Add("a", "1");
  builder.Add("a", "2");
  EXPECT_INVALID_ARGUMENT(builder.status());
  builder.Abandon();
}

TEST_F(TableTest, MalformedInternalKeyIsRejected) {
  const InternalKeyComparator icmp(BytewiseComparator());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(TableOptions(&icmp, true), file.get());
  builder.Add("abc", "too short for a tag");
  EXPECT_INVALID_ARGUMENT(builder.status());
  builder.Abandon();
}

TEST_F(TableTest, EntryAtTheSizeLimitsIsAccepted) {
  TableOptions opts = test::PlainTableOptions();
  opts.block_size = SIZE_MAX;  // keep the block in memory
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(opts, file.get());
  builder.Add(std::string(kMaxKeySize + kTagSize, 'k'),
              std::string(kMaxValueSize, 'v'));
  EXPECT_OK(builder.status());
  builder.Abandon();
}

TEST_F(TableTest, OversizedValueIsRejected) {
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(test::PlainTableOptions(), file.get());
  builder.Add("k", std::string(kMaxValueSize + 1, 'v'));
  EXPECT_INVALID_ARGUMENT(builder.status());
  builder.Abandon();
}

// A data block is cut as soon as its size estimate reaches block_size.
TEST_F(TableTest, BlockIsCutWhenItReachesBlockSize) {
  BlockBuilder one_entry(16);
  one_entry.Add("k1", "v");
  TableOptions opts = test::PlainTableOptions();
  opts.block_size = one_entry.CurrentSizeEstimate();
  Build({{"k1", "v"}, {"k2", "v"}}, opts);
  EXPECT_EQ(last_num_blocks_, 2u);
}

TEST_F(TableTest, OversizedKeyIsRejected) {
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(test::PlainTableOptions(), file.get());
  builder.Add(std::string(kMaxKeySize + kTagSize + 1, 'k'), "v");
  EXPECT_INVALID_ARGUMENT(builder.status());
  builder.Abandon();
}

// Finish flushes: every byte reached the file before Sync or Close.
TEST_F(TableTest, FinishFlushesTheFile) {
  base_env_->CreateDir("/t").IgnoreError();
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_.NewWritableFile(kFile, &file));
  TableBuilder builder(test::PlainTableOptions(), file.get());
  builder.Add("k", "v");
  ASSERT_OK(builder.Finish());
  EXPECT_EQ(Contents().size(), builder.FileSize());
  ASSERT_OK(file->Close());
}

// ---------------------------------------------------- opening damaged files

TEST_F(TableTest, NotAnSSTableIsCorruption) {
  Overwrite(std::string(100, 'x'));
  std::shared_ptr<Table> table;
  const Status s = Open(&table);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("magic"), std::string::npos);
  EXPECT_EQ(table, nullptr);
}

TEST_F(TableTest, FailedOpenLeavesNoTable) {
  Build(test::NumberedData(10));
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  std::unique_ptr<RandomAccessFile> file;
  ASSERT_OK(env_.NewRandomAccessFile(kFile, &file));
  EXPECT_CORRUPTION(Table::Open(test::PlainTableOptions(), std::move(file), 5,
                                nullptr, &table));
  EXPECT_EQ(table, nullptr);
}

TEST_F(TableTest, FileShorterThanFooterIsCorruption) {
  Overwrite("short");
  std::shared_ptr<Table> table;
  EXPECT_CORRUPTION(Open(&table));
}

TEST_F(TableTest, FooterCrcMismatchIsCorruption) {
  Build(test::NumberedData(50));
  std::string bad = Contents();
  FooterField(&bad, Footer::kIndexHandleOffset)[0] ^= 0x01;
  Overwrite(bad);
  std::shared_ptr<Table> table;
  const Status s = Open(&table);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("footer checksum"), std::string::npos);
}

// An older version is as unknown as a newer one.
TEST_F(TableTest, OtherFormatVersionIsNotSupported) {
  Build(test::NumberedData(50));
  for (const uint32_t version : {0, 1, 4}) {
    SCOPED_TRACE(version);
    std::string bad = Contents();
    EncodeFixed32(FooterField(&bad, Footer::kVersionOffset), version);
    FixFooterCrc(&bad);
    Overwrite(bad);
    std::shared_ptr<Table> table;
    EXPECT_NOT_SUPPORTED(Open(&table));
  }
}

TEST_F(TableTest, UnknownFlagIsNotSupported) {
  Build(test::NumberedData(50));
  std::string bad = Contents();
  // The flags of version 3 are unknown in version 2.
  for (const auto& [version, flags] :
       {std::pair(2u, 1u << 7), std::pair(2u, 1u << 1), std::pair(2u, 1u << 2),
        std::pair(3u, 1u << 3)}) {
    EncodeFixed32(FooterField(&bad, Footer::kVersionOffset), version);
    EncodeFixed32(FooterField(&bad, Footer::kFlagsOffset), flags);
    FixFooterCrc(&bad);
    Overwrite(bad);
    std::shared_ptr<Table> table;
    EXPECT_NOT_SUPPORTED(Open(&table)) << version << " " << flags;
  }
}

TEST_F(TableTest, OtherFilterModeIsInvalidArgument) {
  Build(test::NumberedData(50));
  std::string bad = Contents();
  EncodeFixed32(FooterField(&bad, Footer::kFlagsOffset),
                Footer::kFlagFilterOnUserKey);
  FixFooterCrc(&bad);
  Overwrite(bad);
  std::shared_ptr<Table> table;
  EXPECT_INVALID_ARGUMENT(Open(&table));
}

TEST_F(TableTest, OtherComparatorIsInvalidArgument) {
  Build(test::NumberedData(50));
  const InternalKeyComparator icmp(BytewiseComparator());
  std::shared_ptr<Table> table;
  EXPECT_INVALID_ARGUMENT(Open(&table, nullptr, TableOptions(&icmp, false)));
}

TEST_F(TableTest, IndexHandleOutOfRangeIsCorruption) {
  Build(test::NumberedData(50));
  std::string bad = Contents();
  EncodeFixed64(FooterField(&bad, Footer::kIndexHandleOffset + 8), bad.size());
  FixFooterCrc(&bad);
  Overwrite(bad);
  std::shared_ptr<Table> table;
  const Status s = Open(&table);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("out of range"), std::string::npos);
}

// The index block is the last one: one byte more runs into the footer.
TEST_F(TableTest, IndexBlockRunningIntoTheFooterIsOutOfRange) {
  Build(test::NumberedData(50));
  std::string bad = Contents();
  EncodeFixed64(FooterField(&bad, Footer::kIndexHandleOffset + 8),
                test::ReadFooter(bad).index_handle().size() + 1);
  FixFooterCrc(&bad);
  Overwrite(bad);
  std::shared_ptr<Table> table;
  const Status s = Open(&table);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("out of range"), std::string::npos) << s;
}

// An index entry that breaks the block format although the index block's
// CRC is right: every index entry is a restart point, so its shared prefix
// length must be 0.
TEST_F(TableTest, DamagedIndexEntryIsCorruptionOnScan) {
  Build(test::NumberedData(500));
  std::string bad = Contents();
  const BlockHandle index = test::ReadFooter(bad).index_handle();
  char* const block = bad.data() + index.offset();
  const size_t size = index.size();
  const uint32_t num_restarts = DecodeFixed32(block + size - 4);
  ASSERT_GT(num_restarts, 2u);
  const uint32_t second =
      DecodeFixed32(block + size - 4 * (1 + num_restarts) + 4);
  block[second] = 1;  // shared prefix length of the second entry
  EncodeFixed32(block + size, crc32::Value(block, size));
  Overwrite(bad);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  test::ScanTable(*table, &s);
  EXPECT_CORRUPTION(s);
}

TEST_F(TableTest, DamagedIndexBlockIsCorruption) {
  Build(test::NumberedData(500));
  std::string bad = Contents();
  bad[test::ReadFooter(bad).index_handle().offset() + 2] ^= 0x01;
  Overwrite(bad);
  std::shared_ptr<Table> table;
  EXPECT_CORRUPTION(Open(&table));
}

// The filter block is protected by its CRC too.
TEST_F(TableTest, DamagedFilterBlockIsCorruption) {
  Build(test::NumberedData(500));
  std::string bad = Contents();
  bad[test::ReadFooter(bad).filter_handle().offset() + 1] ^= 0x01;
  Overwrite(bad);
  std::shared_ptr<Table> table;
  const Status s = Open(&table);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("checksum"), std::string::npos);
}

// A filter answers for the bytes of a key, so it must not be asked when the
// comparator calls keys of different bytes equal. The builder writes none
// then, but a table from elsewhere may have one.
TEST_F(TableTest, FilterIsIgnoredWhenEqualKeysDifferInBytes) {
  class FoldWithFilter final : public Comparator {
   public:
    int Compare(std::string_view a, std::string_view b) const override {
      return fold_.Compare(a, b);
    }
    const char* Name() const override { return fold_.Name(); }
    bool EqualKeysHaveEqualBytes() const override { return true; }

   private:
    test::CaseFoldComparator fold_;
  };
  const FoldWithFilter with_filter;
  Build({{"alpha", "1"}, {"beta", "2"}}, TableOptions(&with_filter, false));
  ASSERT_GT(test::ReadFooter(Contents()).filter_handle().size(), 0u);

  const test::CaseFoldComparator fold;
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table, nullptr, TableOptions(&fold, false)));
  for (const char* key : {"alpha", "ALPHA", "Beta"}) {
    std::string value;
    bool found = false;
    ASSERT_OK(table->Get(key, &value, &found));
    EXPECT_TRUE(found) << key;
  }
}

// ---------------------------------------- opening with one read of the end

class TableTailTest : public TableTest {
 protected:
  // Opens the file as a table of file_size bytes, first reading tail bytes.
  Status OpenTail(size_t tail, uint64_t file_size,
                  std::shared_ptr<Table>* table) {
    std::unique_ptr<RandomAccessFile> file;
    Status s = env_.NewRandomAccessFile(kFile, &file);
    if (!s.ok()) {
      return s;
    }
    env_.ResetCounters();
    return Table::Open(test::PlainTableOptions(), std::move(file), file_size,
                       nullptr, table, tail);
  }
};

TEST_F(TableTailTest, EveryTailOpensTheSameTable) {
  const KVMap data = test::NumberedData(300, 20);
  const uint64_t size = Build(data);
  const Footer footer = test::ReadFooter(Contents());
  const uint64_t needed = size - footer.filter_handle().offset();
  ASSERT_LT(needed, size);
  for (const uint64_t tail :
       {uint64_t{1}, uint64_t{Footer::kEncodedLength}, needed - 1, needed,
        needed + 1, size - 1, size, size + 1, size * 10}) {
    std::shared_ptr<Table> table;
    ASSERT_OK(OpenTail(tail, size, &table)) << tail;
    EXPECT_EQ(env_.random_reads(), tail < needed ? 2u : 1u) << tail;
    EXPECT_TRUE(table->has_filter());
    Status s;
    EXPECT_EQ(test::ScanTable(*table, &s), data);
    EXPECT_OK(s);
  }
}

TEST_F(TableTailTest, OpensATableWithoutAFilter) {
  TableOptions options = test::PlainTableOptions();
  options.bloom_bits_per_key = 0;
  const KVMap data = test::NumberedData(300, 20);
  const uint64_t size = Build(data, options);
  for (const size_t tail : {size_t{1}, static_cast<size_t>(size)}) {
    std::shared_ptr<Table> table;
    ASSERT_OK(OpenTail(tail, size, &table));
    EXPECT_EQ(env_.random_reads(), tail == 1 ? 2u : 1u);
    EXPECT_FALSE(table->has_filter());
    Status s;
    EXPECT_EQ(test::ScanTable(*table, &s), data);
    EXPECT_OK(s);
  }
}

TEST_F(TableTailTest, FileOfAnotherSizeIsCorruption) {
  const uint64_t size = Build(test::NumberedData(300, 20));
  const std::string contents = Contents();
  const auto expect_corruption = [&](const std::string& bad,
                                     const std::string& what) {
    Overwrite(bad);
    for (const size_t tail : {size_t{1}, size_t{2000}, size_t{1} << 20}) {
      std::shared_ptr<Table> table;
      const Status s = OpenTail(tail, size, &table);
      EXPECT_CORRUPTION(s);
      EXPECT_NE(s.message().find(what), std::string::npos) << s;
      EXPECT_EQ(table, nullptr);
      EXPECT_EQ(env_.random_reads(), 1u);
    }
  };
  expect_corruption(contents + "x", "is longer than");
  expect_corruption(contents + contents, "is longer than");
  expect_corruption(contents.substr(0, size - 1), "is shorter than");
  expect_corruption(contents.substr(0, 100), "is shorter than");
  expect_corruption("", "is shorter than");
}

TEST_F(TableTailTest, EveryFailedReadIsIOError) {
  const uint64_t size = Build(test::NumberedData(300, 20));
  for (uint64_t k = 1; k <= 2; ++k) {
    std::unique_ptr<RandomAccessFile> file;
    ASSERT_OK(env_.NewRandomAccessFile(kFile, &file));
    env_.FailNthCall(k);
    std::shared_ptr<Table> table;
    EXPECT_IO_ERROR(Table::Open(test::PlainTableOptions(), std::move(file),
                                size, nullptr, &table, /*tail_read=*/1));
    EXPECT_EQ(table, nullptr);
    env_.ClearFaults();
  }
}

TEST_F(TableTailTest, IndexOfATableServesItsCopyWithoutARead) {
  const KVMap data = test::NumberedData(300, 20);
  const uint64_t size = Build(data);
  std::shared_ptr<Table> original;
  ASSERT_OK(Open(&original));
  const TableIndex index = original->index();
  original.reset();
  std::unique_ptr<RandomAccessFile> file;
  ASSERT_OK(env_.NewRandomAccessFile(kFile, &file));
  env_.ResetCounters();
  const std::shared_ptr<Table> copy = Table::FromIndex(
      test::PlainTableOptions(), std::move(file), size, nullptr, index);
  EXPECT_EQ(env_.random_reads(), 0u);
  EXPECT_EQ(copy->file_size(), size);
  EXPECT_TRUE(copy->has_filter());
  EXPECT_FALSE(copy->KeyMayMatch("absent"));
  Status s;
  EXPECT_EQ(test::ScanTable(*copy, &s), data);
  EXPECT_OK(s);
}

TEST_F(TableTest, ShortReadIsCorruption) {
  Build(test::NumberedData(500));
  env_.SetShortReads(true);
  std::shared_ptr<Table> table;
  const Status s = Open(&table);
  EXPECT_CORRUPTION(s);
}

TEST(BlockInRangeTest, Boundaries) {
  // A block of size s at offset o needs o + s + 4 <= limit.
  EXPECT_TRUE(BlockInRange(2, BlockHandle(0, 6), 10));
  EXPECT_FALSE(BlockInRange(2, BlockHandle(0, 7), 10));
  EXPECT_TRUE(BlockInRange(2, BlockHandle(6, 0), 10));
  EXPECT_FALSE(BlockInRange(2, BlockHandle(7, 0), 10));
  EXPECT_FALSE(BlockInRange(2, BlockHandle(11, 0), 10));
  EXPECT_FALSE(BlockInRange(2, BlockHandle(1, UINT64_MAX), 10));
  EXPECT_FALSE(BlockInRange(2, BlockHandle(UINT64_MAX, 1), 10));
  // The trailer of version 3 is a byte longer.
  EXPECT_TRUE(BlockInRange(3, BlockHandle(0, 5), 10));
  EXPECT_FALSE(BlockInRange(3, BlockHandle(0, 6), 10));
}

// A file in memory that returns views of its own memory, as an mmap-based
// file would, instead of filling the scratch buffer. It can fail every read.
class ViewFile final : public RandomAccessFile {
 public:
  explicit ViewFile(std::string data, bool fail = false)
      : data_(std::move(data)), fail_(fail) {}
  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* /*scratch*/) const override {
    if (fail_) {
      *result = {};
      return Status::IOError("injected read error");
    }
    *result = std::string_view(data_).substr(
        std::min<uint64_t>(offset, data_.size()), n);
    return Status::OK();
  }

 private:
  std::string data_;
  bool fail_;
};

// A block as stored in a table: contents and the CRC trailer.
std::string StoredBlock(const std::string& contents) {
  std::string stored = contents;
  PutFixed32(&stored, crc32::Value(contents));
  return stored;
}

TEST(BlockReadTest, ViewOfTheFilesMemoryIsCopied) {
  const std::string contents(100, 'b');
  const ViewFile file(StoredBlock(contents));
  std::string read;
  ASSERT_OK(ReadBlock(&file, 2, 104, BlockHandle(0, 100), true, &read));
  EXPECT_EQ(read, contents);
}

TEST(BlockReadTest, ContentsAreEmptyAfterEveryError) {
  const std::string stored = StoredBlock(std::string(100, 'b'));
  std::string damaged = stored;
  damaged[0] ^= 0x01;
  std::string contents;
  auto read = [&](const RandomAccessFile& file, uint64_t data_limit) {
    contents = "left over";
    return ReadBlock(&file, 2, data_limit, BlockHandle(0, 100), true,
                     &contents);
  };
  EXPECT_CORRUPTION(read(ViewFile(stored), 50));  // out of range
  EXPECT_EQ(contents, "");
  EXPECT_IO_ERROR(read(ViewFile(stored, /*fail=*/true), 104));
  EXPECT_EQ(contents, "");
  EXPECT_CORRUPTION(read(ViewFile(stored.substr(0, 60)), 104));  // short
  EXPECT_EQ(contents, "");
  EXPECT_CORRUPTION(read(ViewFile(damaged), 104));  // checksum
  EXPECT_EQ(contents, "");
}

// Also when only the trailer is cut, and nobody asks for its checksum.
TEST(BlockReadTest, ReadThatIsShortByOneByteIsCorruption) {
  const std::string stored = StoredBlock(std::string(100, 'b'));
  const ViewFile file(stored.substr(0, 103));
  for (const bool verify_checksum : {true, false}) {
    std::string contents;
    EXPECT_CORRUPTION(ReadBlock(&file, 2, 104, BlockHandle(0, 100),
                                verify_checksum, &contents));
  }
}

TEST(BlockHandleTest, TruncatedEncodingIsCorruption) {
  std::string encoded;
  BlockHandle(300, 70000).EncodeTo(&encoded);
  for (size_t len = 0; len < encoded.size(); ++len) {
    std::string_view input(encoded.data(), len);
    BlockHandle h;
    EXPECT_CORRUPTION(h.DecodeFrom(&input)) << len;
  }
}

// ----------------------------------------------- damaged data blocks

TEST_F(TableTest, DamagedDataBlockIsCorruptionOnGet) {
  const KVMap data = test::NumberedData(500);
  Build(data);
  std::string bad = Contents();
  bad[10] ^= 0x20;  // inside the first data block
  Overwrite(bad);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));  // the footer and index are intact
  std::string value;
  bool found = false;
  EXPECT_CORRUPTION(table->Get(data.begin()->first, &value, &found));
}

TEST_F(TableTest, DamagedDataBlockIsCorruptionOnScan) {
  Build(test::NumberedData(500));
  std::string bad = Contents();
  bad[10] ^= 0x20;
  Overwrite(bad);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  auto it = table->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

TEST_F(TableTest, DamagedDataBlockIsCorruptionOnSeek) {
  const KVMap data = test::NumberedData(500);
  Build(data);
  std::string bad = Contents();
  bad[10] ^= 0x20;
  Overwrite(bad);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  auto it = table->NewIterator();
  it->Seek(data.begin()->first);
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// Iterator errors are sticky (lsm/iterator.h), also when a later Seek
// targets an intact block.
TEST_F(TableTest, IteratorErrorIsStickyAcrossSeeks) {
  const KVMap data = test::NumberedData(500);
  Build(data);
  std::string bad = Contents();
  bad[10] ^= 0x20;
  Overwrite(bad);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  auto it = table->NewIterator();
  it->SeekToFirst();
  ASSERT_CORRUPTION(it->status());
  it->Seek(data.rbegin()->first);  // in the last, intact block
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// ------------------------------------------------- failed reads

TEST_F(TableTest, EveryFailedReadDuringOpenIsIOError) {
  Build(test::NumberedData(500));
  for (uint64_t k = 1;; ++k) {
    env_.FailNthCall(k);
    std::shared_ptr<Table> table;
    const Status s = Open(&table);
    if (!env_.fault_injected()) {
      ASSERT_OK(s);
      break;
    }
    EXPECT_IO_ERROR(s) << "call " << k << ": " << s;
    EXPECT_EQ(table, nullptr);
  }
}

TEST_F(TableTest, EveryFailedReadDuringGetIsIOError) {
  const KVMap data = test::NumberedData(500);
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  const std::string key = data.rbegin()->first;
  for (uint64_t k = 1;; ++k) {
    env_.FailNthCall(k);
    std::string value;
    bool found = false;
    const Status s = table->Get(key, &value, &found);
    if (!env_.fault_injected()) {
      ASSERT_OK(s);
      EXPECT_TRUE(found);
      break;
    }
    EXPECT_IO_ERROR(s) << "call " << k << ": " << s;
  }
}

// ---------------------------------------------- F-01 with its oracle

// Random damage anywhere: Open fails only with Corruption; otherwise a
// scan returns a prefix of the data, and all of it if it ends with OK.
TEST_F(TableTest, RandomDamageIsCorruptionOrExactPrefix) {
  TableOptions opts = test::PlainTableOptions();
  opts.block_size = 512;
  const KVMap data = test::NumberedData(300, 20);
  Build(data, opts);
  const std::string good = Contents();
  Random rnd(777);
  for (int trial = 0; trial < 500; ++trial) {
    std::string bad = good;
    const int changes = 1 + static_cast<int>(rnd.Uniform(4));
    for (int c = 0; c < changes; ++c) {
      const size_t pos = rnd.Uniform(bad.size());
      bad[pos] = static_cast<char>(bad[pos] ^ (1 + rnd.Uniform(255)));
    }
    Overwrite(bad);
    std::shared_ptr<Table> table;
    const Status open_status = Open(&table, nullptr, opts);
    if (!open_status.ok()) {
      ASSERT_CORRUPTION(open_status)
          << "trial " << trial << ": " << open_status;
      continue;
    }
    Status s;
    const KVMap scanned = test::ScanTable(*table, &s);
    ASSERT_TRUE(s.ok() || s.is_corruption()) << "trial " << trial << ": " << s;
    auto expected = data.begin();
    for (const auto& [k, v] : scanned) {
      ASSERT_EQ(k, expected->first) << "trial " << trial;
      ASSERT_EQ(v, expected->second) << "trial " << trial;
      ++expected;
    }
    if (s.ok()) {
      EXPECT_EQ(scanned.size(), data.size()) << "trial " << trial;
    }
  }
}

// ------------------------------------------------- lifetime, threads

TEST_F(TableTest, IteratorKeepsTableAlive) {
  const KVMap data = test::NumberedData(2000);
  Build(data);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  auto it = table->NewIterator();
  std::weak_ptr<Table> weak = table;
  table.reset();
  ASSERT_FALSE(weak.expired());  // the iterator holds the table
  KVMap scanned;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    scanned.emplace(std::string(it->key()), std::string(it->value()));
  }
  EXPECT_EQ(scanned, data);
  it.reset();
  EXPECT_TRUE(weak.expired());
}

TEST_F(TableTest, ConcurrentReadersWithSmallCacheSeeCorrectValues) {
  constexpr int kThreads = 4;
  const KVMap data = test::NumberedData(2000);
  Build(data);
  LRUCache cache(64 * 1024, 2);  // small: forces evictions
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table, &cache));
  std::vector<std::thread> readers;
  std::atomic<int> errors{0};
  std::atomic<int> wrong_values{0};
  std::atomic<int> missing{0};
  std::latch start(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    readers.emplace_back([&, t] {
      Random rnd(static_cast<uint64_t>(t) + 10);
      start.arrive_and_wait();
      for (int i = 0; i < 2000; ++i) {
        auto entry = data.begin();
        std::advance(entry, static_cast<long>(rnd.Uniform(data.size())));
        std::string value;
        bool found = false;
        if (!table->Get(entry->first, &value, &found).ok()) {
          ++errors;
        } else if (!found) {
          ++missing;
        } else if (value != entry->second) {
          ++wrong_values;
        }
      }
    });
  }
  for (auto& r : readers) {
    r.join();
  }
  EXPECT_EQ(errors.load(), 0);
  EXPECT_EQ(missing.load(), 0);
  EXPECT_EQ(wrong_values.load(), 0);
}

}  // namespace
}  // namespace lsm
