// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Compressed blocks: the codecs and format version 3 of a table (design doc
// 4.3, 9.2 item 43). A build may lack a codec; then its tests check that it is
// refused, or are skipped.
#include "sstable/compression.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>

#include "cache/lru_cache.h"
#include "engine_fixtures.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "sstable/block_builder.h"
#include "sstable/format.h"
#include "sstable/table.h"
#include "table_fixtures.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::KVMap;

std::string Bytes(std::initializer_list<int> bytes) {
  std::string s;
  for (const int b : bytes) {
    s.push_back(static_cast<char>(b));
  }
  return s;
}

std::string SizePrefix(size_t n) {
  std::string s;
  PutFixed32(&s, static_cast<uint32_t>(n));
  return s;
}

// contents, not compressed, in the format of the codec: written by hand from
// the descriptions of the LZ4 block format and of the zstd frame format.
// REQUIRES: 15 <= contents.size() < 32.
std::string StoreByHand(Compression codec, const std::string& contents) {
  const int n = static_cast<int>(contents.size());
  if (codec == Compression::kLz4) {
    // One token: 15 + (n - 15) literals, no match.
    return SizePrefix(contents.size()) + Bytes({0xF0, n - 15}) + contents;
  }
  // The magic number; one segment with a content size of one byte; the
  // header of the last block, raw, of n bytes.
  return SizePrefix(contents.size()) +
         Bytes({0x28, 0xB5, 0x2F, 0xFD, 0x20, n, (n << 3) | 1, 0, 0}) +
         contents;
}

KVMap CompressibleData(int n) {
  KVMap data;
  for (int i = 0; i < n; ++i) {
    data[test::NumberKey(static_cast<uint64_t>(i) * 3)] =
        "a value that repeats itself, a value that repeats itself " +
        std::to_string(i);
  }
  return data;
}

TEST(CompressionTest, NamesAndSupport) {
  EXPECT_TRUE(CompressionSupported(Compression::kNone));
  EXPECT_FALSE(CompressionSupported(static_cast<Compression>(3)));
  EXPECT_STREQ(CompressionName(Compression::kNone), "none");
  EXPECT_STREQ(CompressionName(Compression::kLz4), "LZ4");
  EXPECT_STREQ(CompressionName(Compression::kZstd), "zstd");
  EXPECT_STREQ(CompressionName(static_cast<Compression>(3)), "unknown");
  // The numbers are in the files.
  EXPECT_EQ(static_cast<int>(Compression::kNone), 0);
  EXPECT_EQ(static_cast<int>(Compression::kLz4), 1);
  EXPECT_EQ(static_cast<int>(Compression::kZstd), 2);
}

class CodecTest : public ::testing::TestWithParam<Compression> {
 protected:
  void SetUp() override {
    if (!CompressionSupported(GetParam())) {
      GTEST_SKIP() << CompressionName(GetParam()) << " is not in this build";
    }
  }
};

INSTANTIATE_TEST_SUITE_P(Codecs, CodecTest,
                         ::testing::Values(Compression::kLz4,
                                           Compression::kZstd),
                         [](const auto& codec) {
                           return std::string(CompressionName(codec.param));
                         });

TEST_P(CodecTest, KnownAnswer) {
  const std::string stored =
      SizePrefix(24) +
      (GetParam() == Compression::kLz4
           // 1 literal and a match of 4 + 14 bytes at distance 1; 5 literals.
           ? Bytes({0x1E, 'a', 1, 0, 0x50}) + "aaaaa"
           // A frame of 24 bytes whose only block repeats one byte 24 times.
           : Bytes({0x28, 0xB5, 0x2F, 0xFD, 0x20, 24, 0xC3, 0, 0, 'a'}));
  std::string contents;
  ASSERT_OK(UncompressBlock(GetParam(), stored, &contents));
  EXPECT_EQ(contents, std::string(24, 'a'));

  const std::string by_hand = StoreByHand(GetParam(), "0123456789abcdefghij");
  ASSERT_OK(UncompressBlock(GetParam(), by_hand, &contents));
  EXPECT_EQ(contents, "0123456789abcdefghij");
}

TEST_P(CodecTest, RoundTrip) {
  Random rnd(1);
  for (const size_t n : {100u, 4096u, 65536u, 1000000u}) {
    std::string contents;
    while (contents.size() < n) {
      contents += "key" + std::to_string(rnd.Uniform(1000)) + "-value;";
    }
    std::string stored;
    ASSERT_TRUE(CompressBlock(GetParam(), contents, &stored)) << n;
    EXPECT_EQ(DecodeFixed32(stored.data()), contents.size());
    EXPECT_LE(stored.size(), contents.size() - contents.size() / 8);
    std::string back = "left over";
    ASSERT_OK(UncompressBlock(GetParam(), stored, &back));
    EXPECT_EQ(back, contents);
  }
}

// The most that a codec can pack into few bytes is still accepted.
TEST_P(CodecTest, LongRunsRoundTrip) {
  const std::string contents(size_t{40} << 20, 'z');
  std::string stored;
  ASSERT_TRUE(CompressBlock(GetParam(), contents, &stored));
  std::string back;
  ASSERT_OK(UncompressBlock(GetParam(), stored, &back));
  EXPECT_TRUE(back == contents);
}

TEST_P(CodecTest, WhatDoesNotShrinkIsNotCompressed) {
  Random rnd(7);
  std::string stored;
  EXPECT_FALSE(
      CompressBlock(GetParam(), test::RandomString(&rnd, 20), &stored));
  EXPECT_FALSE(CompressBlock(GetParam(), "", &stored));
}

TEST_P(CodecTest, DamageIsCorruption) {
  std::string contents;
  for (int i = 0; i < 100; ++i) {
    contents += "abcdef" + std::to_string(i);
  }
  std::string stored;
  ASSERT_TRUE(CompressBlock(GetParam(), contents, &stored));
  auto expect_corruption = [&](const std::string& bad, const char* what) {
    std::string out = "left over";
    EXPECT_CORRUPTION(UncompressBlock(GetParam(), bad, &out)) << what;
    EXPECT_EQ(out, "") << what;
  };
  expect_corruption("", "empty");
  expect_corruption(stored.substr(0, 3), "a cut size");
  expect_corruption(stored.substr(0, 4), "no data");
  expect_corruption(stored.substr(0, stored.size() - 1), "cut short");
  expect_corruption(stored + "x", "a byte too many");
  const std::string packed = stored.substr(4);
  expect_corruption(SizePrefix(contents.size() - 1) + packed, "a size below");
  expect_corruption(SizePrefix(contents.size() + 1) + packed, "a size above");
  // Refused before 4 GiB are allocated.
  expect_corruption(SizePrefix(UINT32_MAX) + packed, "a huge size");
}

// ------------------------------------------------------------- tables

// Runs without the codec too: what a build lacks, it refuses.
TEST(CompressedTableTest, TableOfAMissingCodecIsNotSupported) {
  for (const Compression codec : {Compression::kLz4, Compression::kZstd}) {
    if (CompressionSupported(codec)) {
      continue;
    }
    std::string contents;
    EXPECT_NOT_SUPPORTED(UncompressBlock(codec, "12345678", &contents));
    EXPECT_FALSE(CompressBlock(codec, std::string(1000, 'a'), &contents));
    auto env = NewMemEnv();
    ASSERT_OK(test::WriteTable(env.get(), "/t", test::PlainTableOptions(),
                               {{"a", "1"}})
                  .status);
    std::string file;
    ASSERT_OK(ReadFileToString(env.get(), "/t", &file));
    char* f = file.data() + file.size() - Footer::kEncodedLength;
    EncodeFixed32(f + Footer::kVersionOffset, 3);
    EncodeFixed32(f + Footer::kFlagsOffset, codec == Compression::kLz4 ? 2 : 4);
    EncodeFixed32(f + Footer::kCrcOffset, crc32::Value(f, Footer::kCrcOffset));
    ASSERT_OK(WriteStringToFile(env.get(), file, "/t"));
    std::shared_ptr<Table> table;
    const Status s = test::OpenTable(env.get(), "/t", test::PlainTableOptions(),
                                     nullptr, &table);
    EXPECT_NOT_SUPPORTED(s);
    EXPECT_NE(s.message().find(CompressionName(codec)), std::string::npos);
  }
}

class CompressedTableCodecTest : public CodecTest {
 protected:
  CompressedTableCodecTest() : env_(NewMemEnv()) {}

  TableOptions Opts() const {
    TableOptions opts = test::PlainTableOptions();
    opts.compression = GetParam();
    return opts;
  }
  void Build(const KVMap& data) {
    const test::BuiltTable built =
        test::WriteTable(env_.get(), "/t", Opts(), data);
    ASSERT_OK(built.status);
    ASSERT_OK(ReadFileToString(env_.get(), "/t", &file_));
    ASSERT_EQ(built.file_size, file_.size());
  }
  // The reader needs no option: the table says how it is compressed.
  Status Open(std::shared_ptr<Table>* table, LRUCache* cache = nullptr) {
    return test::OpenTable(env_.get(), "/t", test::PlainTableOptions(), cache,
                           table);
  }
  uint32_t FooterField32(size_t offset) const {
    return DecodeFixed32(file_.data() + file_.size() - Footer::kEncodedLength +
                         offset);
  }
  uint32_t CodecFlag() const { return GetParam() == Compression::kLz4 ? 2 : 4; }

  std::unique_ptr<Env> env_;
  std::string file_;
};

INSTANTIATE_TEST_SUITE_P(Codecs, CompressedTableCodecTest,
                         ::testing::Values(Compression::kLz4,
                                           Compression::kZstd),
                         [](const auto& codec) {
                           return std::string(CompressionName(codec.param));
                         });

// A table of version 3 written by hand from section 4.3.
TEST_P(CompressedTableCodecTest, HandMadeTableIsRead) {
  auto trailer = [](const std::string& stored, int type) {
    const std::string typed = stored + Bytes({type});
    std::string crc;
    PutFixed32(&crc, crc32::Value(typed));
    return typed + crc;
  };
  const std::string block =
      Bytes({0,   1,   2,   'a', '1', '2', 1, 2, 4, 'b', 'c', '3',
             '4', '5', '6', 0,   0,   0,   0, 1, 0, 0,   0});
  const std::string data = StoreByHand(GetParam(), block);
  ASSERT_LT(data.size(), 128u);
  // The largest key, and the offset and size of the data block as varints.
  const std::string index =
      Bytes({0, 3, 2, 'a', 'b', 'c', 0, static_cast<int>(data.size()), 0, 0, 0,
             0, 1, 0, 0, 0});
  std::string file = trailer(data, static_cast<int>(GetParam()));
  const uint64_t index_offset = file.size();
  file += trailer(index, 0);
  std::string footer;
  PutFixed64(&footer, 0);  // no filter
  PutFixed64(&footer, 0);
  PutFixed64(&footer, index_offset);
  PutFixed64(&footer, index.size());
  PutFixed32(&footer, 3);  // the version
  PutFixed32(&footer, CodecFlag());
  PutFixed32(&footer, crc32::Value("lsm.BytewiseComparator"));
  PutFixed32(&footer, crc32::Value(footer));
  PutFixed64(&footer, 0xDB47534D5F4B5631ULL);
  ASSERT_OK(WriteStringToFile(env_.get(), file + footer, "/t"));

  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  EXPECT_EQ(test::ScanTable(*table, &s), (KVMap{{"a", "12"}, {"abc", "3456"}}));
  EXPECT_OK(s);
}

TEST_P(CompressedTableCodecTest, LayoutKnownAnswer) {
  Build({{"a", std::string(1000, 'x')}});
  EXPECT_EQ(FooterField32(32), 3u);  // the version
  EXPECT_EQ(FooterField32(36), CodecFlag());
  // The data block begins the file, and the filter follows it.
  const uint64_t filter_offset =
      DecodeFixed64(file_.data() + file_.size() - 56);
  const std::string_view stored(file_.data(), filter_offset - 5);
  std::string plain;
  ASSERT_OK(UncompressBlock(GetParam(), stored, &plain));
  BlockBuilder block(16);
  block.Add("a", std::string(1000, 'x'));
  EXPECT_EQ(plain, block.Finish());
  EXPECT_EQ(file_[filter_offset - 5], static_cast<char>(GetParam()));
  EXPECT_EQ(DecodeFixed32(file_.data() + filter_offset - 4),
            crc32::Value(file_.data(), filter_offset - 4));
  // The filter and the index are stored as they are.
  const uint64_t index_offset =
      DecodeFixed64(file_.data() + file_.size() - 56 + 16);
  EXPECT_EQ(file_[index_offset - 5], 0);
  EXPECT_EQ(file_[file_.size() - 56 - 5], 0);
}

TEST_P(CompressedTableCodecTest, RoundTripIsSmaller) {
  const KVMap data = CompressibleData(3000);
  const uint64_t plain =
      test::WriteTable(env_.get(), "/plain", test::PlainTableOptions(), data)
          .file_size;
  Build(data);
  EXPECT_LT(file_.size(), plain / 2);
  LRUCache cache(1 << 20, 0);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table, &cache));
  for (int round = 0; round < 2; ++round) {  // from the file, from the cache
    Status s;
    EXPECT_EQ(test::ScanTable(*table, &s), data);
    EXPECT_OK(s);
  }
  EXPECT_GT(table->GetStats().cache_hits, 0u);
  std::string value;
  bool found = false;
  ASSERT_OK(table->Get(test::NumberKey(300), &value, &found));
  EXPECT_TRUE(found);
  EXPECT_EQ(value, data.at(test::NumberKey(300)));
}

// Blocks that do not shrink are stored as they are, and the footer names no
// codec: every build reads the table.
TEST_P(CompressedTableCodecTest, RandomDataIsStoredAsItIs) {
  Random rnd(3);
  std::string value(3000, '\0');
  for (char& c : value) {
    c = static_cast<char>(rnd.Uniform(256));
  }
  Build({{"k", value}});
  EXPECT_EQ(FooterField32(32), 3u);
  EXPECT_EQ(FooterField32(36), 0u);
  EXPECT_NE(file_.find(value), std::string::npos);
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  EXPECT_EQ(test::ScanTable(*table, &s), (KVMap{{"k", value}}));
  EXPECT_OK(s);
}

// With checksums, any changed byte is Corruption or in a block that the scan
// had passed; without them nothing crashes.
TEST_P(CompressedTableCodecTest, RandomDamageIsCorruptionOrExactPrefix) {
  const KVMap data = CompressibleData(400);
  Build(data);
  const std::string good = file_;
  Random rnd(11);
  for (int i = 0; i < 400; ++i) {
    std::string bad = good;
    bad[rnd.Uniform(bad.size())] ^= static_cast<char>(1 + rnd.Uniform(255));
    ASSERT_OK(WriteStringToFile(env_.get(), bad, "/t"));
    for (const bool verify : {true, false}) {
      TableOptions opts = test::PlainTableOptions();
      opts.verify_checksums = verify;
      std::shared_ptr<Table> table;
      Status s = test::OpenTable(env_.get(), "/t", opts, nullptr, &table);
      if (!s.ok()) {
        EXPECT_CORRUPTION(s);
        continue;
      }
      auto it = table->NewIterator();
      auto expected = data.begin();
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
        if (verify) {
          ASSERT_NE(expected, data.end());
          EXPECT_EQ(it->key(), expected->first);
          EXPECT_EQ(it->value(), expected->second);
          ++expected;
        }
      }
      EXPECT_TRUE(it->status().ok() || it->status().is_corruption());
      if (verify && it->status().ok()) {
        EXPECT_EQ(expected, data.end());
      }
    }
  }
}

// An intact checksum over a compression that does not exist.
TEST_P(CompressedTableCodecTest, UnknownCompressionIsCorruption) {
  Build({{"a", std::string(1000, 'x')}});
  const uint64_t filter_offset =
      DecodeFixed64(file_.data() + file_.size() - 56);
  file_[filter_offset - 5] = 3;
  EncodeFixed32(file_.data() + filter_offset - 4,
                crc32::Value(file_.data(), filter_offset - 4));
  ASSERT_OK(WriteStringToFile(env_.get(), file_, "/t"));
  std::shared_ptr<Table> table;
  ASSERT_OK(Open(&table));
  Status s;
  EXPECT_TRUE(test::ScanTable(*table, &s).empty());
  EXPECT_CORRUPTION(s);
}

// ------------------------------------------------------------- the engine

TEST(CompressedEngineTest, MissingCodecIsInvalidArgument) {
  for (const auto codec :
       {Compression::kLz4, Compression::kZstd, static_cast<Compression>(3)}) {
    auto env = NewMemEnv();
    Options options;
    options.env = env.get();
    options.compression = codec;
    std::unique_ptr<StorageEngine> db;
    const Status s = StorageEngine::Open("/db", options, &db);
    if (CompressionSupported(codec)) {
      EXPECT_OK(s);
    } else {
      EXPECT_INVALID_ARGUMENT(s);
    }
  }
}

// A database goes on with another codec at each Open, in a directory and in
// an object store: old tables are read, and a compaction rewrites them.
TEST(CompressedEngineTest, CodecMayChangeAtEveryOpen) {
  for (const bool diskless : {false, true}) {
    auto env = NewMemEnv();
    auto store = NewMemObjectStore();
    Options options;
    options.env = env.get();
    if (diskless) {
      options.object_store = store.get();
    }
    options.level0_compaction_trigger = 100;
    options.level0_stop_writes_trigger = 101;
    KVMap model;
    int round = 0;
    for (const Compression codec :
         {Compression::kNone, Compression::kLz4, Compression::kZstd,
          Compression::kNone, Compression::kZstd}) {
      if (!CompressionSupported(codec)) {
        continue;
      }
      options.compression = codec;
      std::unique_ptr<StorageEngine> db;
      ASSERT_OK(StorageEngine::Open(diskless ? "" : "/db", options, &db));
      EXPECT_EQ(test::ScanAll(db.get()), model) << round;
      ++round;
      for (int i = 0; i < 300; ++i) {
        const std::string key = test::NumberKey(i * round);
        const std::string value =
            "a value of round " + std::to_string(round) + std::string(50, 'v');
        ASSERT_OK(db->Put(key, value));
        model[key] = value;
      }
      ASSERT_OK(db->FlushMemTable());
      EXPECT_EQ(test::ScanAll(db.get()), model) << round;
      if (round == 3) {
        ASSERT_OK(db->CompactAll());
        EXPECT_EQ(test::ScanAll(db.get()), model);
      }
      ASSERT_OK(db->CheckInvariants());
      ASSERT_OK(db->Close());
    }
  }
}

}  // namespace
}  // namespace lsm
