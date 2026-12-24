// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for data block encoding (design doc: 4.3, 9.2, U-04).
#include "sstable/block.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "format/dbformat.h"
#include "lsm/comparator.h"
#include "sstable/block_builder.h"
#include "test_util.h"
#include "util/coding.h"

namespace lsm {
namespace {

using Entries = std::vector<std::pair<std::string, std::string>>;

std::string BuildBlockContents(const Entries& entries, int restart_interval) {
  BlockBuilder builder(restart_interval);
  for (const auto& [k, v] : entries) {
    builder.Add(k, v);
  }
  return std::string(builder.Finish());
}

std::shared_ptr<const Block> MakeBlock(std::string contents) {
  std::shared_ptr<const Block> block;
  EXPECT_OK(Block::Create(std::move(contents), &block));
  return block;
}

std::shared_ptr<const Block> BuildBlock(const Entries& entries,
                                        int restart_interval) {
  return MakeBlock(BuildBlockContents(entries, restart_interval));
}

Entries ReadAllEntries(const std::shared_ptr<const Block>& block,
                       Status* status = nullptr) {
  Entries out;
  auto it = NewBlockIterator(block, BytewiseComparator());
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  if (status != nullptr) {
    *status = it->status();
  } else {
    EXPECT_OK(it->status());
  }
  return out;
}

Entries SortedRandomEntries(Random* rnd, size_t n) {
  std::map<std::string, std::string> m;
  while (m.size() < n) {
    m[test::RandomString(rnd, 1 + rnd->Uniform(20))] =
        test::RandomString(rnd, rnd->Uniform(30));
  }
  return Entries(m.begin(), m.end());
}

std::string Fixed32(uint32_t v) {
  std::string s;
  PutFixed32(&s, v);
  return s;
}

// A raw entry, for crafting blocks by hand.
std::string Entry(uint8_t shared, uint8_t non_shared, uint8_t value_len,
                  std::string_view bytes) {
  std::string e;
  e.push_back(static_cast<char>(shared));
  e.push_back(static_cast<char>(non_shared));
  e.push_back(static_cast<char>(value_len));
  e.append(bytes);
  return e;
}

// ------------------------------------------------------ known answers

// Design doc 4.3: varint shared | varint non_shared | varint value_len |
// key delta | value; then fixed32 restarts and fixed32 count.
TEST(BlockTest, LayoutKnownAnswer) {
  const std::string expected = std::string(
                                   "\x00\x01\x02"
                                   "a"
                                   "12",
                                   6) +
                               std::string(
                                   "\x01\x02\x04"
                                   "bc"
                                   "3456",
                                   9) +
                               Fixed32(0) + Fixed32(1);
  EXPECT_EQ(BuildBlockContents({{"a", "12"}, {"abc", "3456"}}, 16), expected);
}

TEST(BlockTest, RestartEntryStoresFullKeyKnownAnswer) {
  const std::string expected = std::string(
                                   "\x00\x01\x02"
                                   "a"
                                   "12",
                                   6) +
                               std::string(
                                   "\x00\x03\x04"
                                   "abc"
                                   "3456",
                                   10) +
                               Fixed32(0) + Fixed32(6) + Fixed32(2);
  EXPECT_EQ(BuildBlockContents({{"a", "12"}, {"abc", "3456"}}, 1), expected);
}

TEST(BlockTest, EmptyBlockKnownAnswer) {
  EXPECT_EQ(BuildBlockContents({}, 16), Fixed32(0) + Fixed32(1));
}

// ------------------------------------------------------ round trips

TEST(BlockTest, EmptyBlockHasNoEntries) {
  auto block = BuildBlock({}, 16);
  auto it = NewBlockIterator(block, BytewiseComparator());
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  it->Seek("anything");
  EXPECT_FALSE(it->Valid());
  EXPECT_OK(it->status());
}

TEST(BlockTest, RoundTripForVariousRestartIntervals) {
  Random rnd(11);
  const Entries entries = SortedRandomEntries(&rnd, 500);
  for (int interval : {1, 2, 3, 16, 1000}) {
    auto block = BuildBlock(entries, interval);
    const uint32_t expected_restarts =
        static_cast<uint32_t>((entries.size() + interval - 1) / interval);
    EXPECT_EQ(block->num_restarts(), expected_restarts);
    EXPECT_EQ(ReadAllEntries(block), entries) << "interval " << interval;
  }
}

// Lengths that need a varint of two or more bytes.
TEST(BlockTest, LongKeysAndValuesRoundTrip) {
  Entries entries;
  for (size_t len : test::LengthsAroundVarintBoundary()) {
    entries.emplace_back(std::string(len, 'k') + "#" + std::to_string(len),
                         std::string(len, 'v'));
  }
  std::sort(entries.begin(), entries.end());
  EXPECT_EQ(ReadAllEntries(BuildBlock(entries, 2)), entries);
}

TEST(BlockTest, EmptyKeyWith128ByteValueRoundTrips) {
  const Entries entries = {{"", std::string(128, 'v')}};
  EXPECT_EQ(ReadAllEntries(BuildBlock(entries, 16)), entries);
}

// The smallest possible entry is exactly three bytes.
TEST(BlockTest, SingleEmptyEntryRoundTrips) {
  const Entries entries = {{"", ""}};
  const std::string contents = BuildBlockContents(entries, 16);
  EXPECT_EQ(contents.size(), 3u + 8u);
  EXPECT_EQ(ReadAllEntries(MakeBlock(contents)), entries);
}

// The whole common prefix is shared, however long it is.
TEST(BlockBuilderTest, LongCommonPrefixIsSharedInFull) {
  const std::string prefix(100, 'p');
  const std::string expected = std::string("\x00\x65\x01", 3) + prefix + "a1" +
                               std::string("\x64\x01\x01", 3) + "b2" +
                               Fixed32(0) + Fixed32(1);
  EXPECT_EQ(BuildBlockContents({{prefix + "a", "1"}, {prefix + "b", "2"}}, 16),
            expected);
}

// The table builder cuts blocks by this estimate.
TEST(BlockBuilderTest, SizeEstimateIsTheFinishedSize) {
  BlockBuilder builder(2);
  EXPECT_EQ(builder.CurrentSizeEstimate(), 8u);  // restart 0 and the count
  for (const auto& k : test::KeysWithLongSharedPrefixes(9)) {
    builder.Add(k, "value");
  }
  const size_t estimate = builder.CurrentSizeEstimate();
  EXPECT_EQ(estimate, builder.Finish().size());
}

TEST(BlockTest, PrefixCompressionShrinksSharedPrefixes) {
  Entries entries;
  for (const auto& k : test::KeysWithLongSharedPrefixes(200)) {
    entries.emplace_back(k, "v");
  }
  auto compressed = BuildBlock(entries, 16);
  auto uncompressed = BuildBlock(entries, 1);  // every key stored in full
  EXPECT_LT(compressed->size(), uncompressed->size() * 6 / 10);
  EXPECT_EQ(ReadAllEntries(compressed), entries);
}

// Decodes the raw block and checks the restart rule (the property is
// BlockProperty in property_test.cc).
TEST(BlockTest, RestartPointsAreExactlyEveryIntervalEntries) {
  const auto keys = test::KeysWithLongSharedPrefixes(100);
  Entries entries;
  for (const auto& k : keys) {
    entries.emplace_back(k, "value");
  }
  for (int r : {1, 2, 5, 16, 32}) {
    const std::string contents = BuildBlockContents(entries, r);
    const uint32_t count = DecodeFixed32(contents.data() + contents.size() - 4);
    const size_t restart_offset = contents.size() - 4 * (1 + size_t{count});
    std::vector<uint32_t> restarts;
    for (uint32_t i = 0; i < count; ++i) {
      restarts.push_back(
          DecodeFixed32(contents.data() + restart_offset + 4 * i));
    }
    std::vector<uint32_t> expected_restarts;
    std::string_view in(contents.data(), restart_offset);
    std::string prev;
    for (size_t j = 0; j < entries.size(); ++j) {
      const auto offset = static_cast<uint32_t>(restart_offset - in.size());
      uint32_t shared = 0, non_shared = 0, value_len = 0;
      ASSERT_TRUE(GetVarint32(&in, &shared) && GetVarint32(&in, &non_shared) &&
                  GetVarint32(&in, &value_len));
      size_t lcp = 0;
      while (lcp < prev.size() && lcp < keys[j].size() &&
             prev[lcp] == keys[j][lcp]) {
        ++lcp;
      }
      if (j % static_cast<size_t>(r) == 0) {
        expected_restarts.push_back(offset);
        EXPECT_EQ(shared, 0u) << "r=" << r << " entry " << j;
      } else {
        EXPECT_EQ(shared, lcp) << "r=" << r << " entry " << j;
      }
      in.remove_prefix(non_shared + value_len);
      prev = keys[j];
    }
    EXPECT_EQ(restarts, expected_restarts) << "r=" << r;
  }
}

// ------------------------------------------------------ seek

TEST(BlockTest, SeekCases) {
  Entries entries;
  for (int i = 0; i < 100; ++i) {
    entries.emplace_back(test::NumberKey(2 * i), "v" + std::to_string(2 * i));
  }
  auto block = BuildBlock(entries, 4);
  struct Case {
    std::string target;
    std::string expected;  // "" = not valid
  };
  const Case cases[] = {
      {"", test::NumberKey(0)},                      // before the first key
      {test::NumberKey(0), test::NumberKey(0)},      // the first key
      {test::NumberKey(37), test::NumberKey(38)},    // between two keys
      {test::NumberKey(64), test::NumberKey(64)},    // exactly a restart key
      {test::NumberKey(66), test::NumberKey(66)},    // exactly a key
      {test::NumberKey(198), test::NumberKey(198)},  // the last key
      {test::NumberKey(199), ""},                    // after the last key
      {"zzz", ""},
  };
  auto it = NewBlockIterator(block, BytewiseComparator());
  for (const auto& c : cases) {
    it->Seek(c.target);
    if (c.expected.empty()) {
      EXPECT_FALSE(it->Valid()) << c.target;
    } else {
      ASSERT_TRUE(it->Valid()) << c.target;
      EXPECT_EQ(it->key(), c.expected);
    }
  }
  EXPECT_OK(it->status());
}

TEST(BlockTest, NextAfterSeekContinuesInOrder) {
  auto block = BuildBlock({{"a", "1"}, {"b", "2"}, {"c", "3"}}, 1);
  auto it = NewBlockIterator(block, BytewiseComparator());
  it->Seek("b");
  ASSERT_TRUE(it->Valid());
  it->Next();
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  it->Next();
  EXPECT_FALSE(it->Valid());
}

// ------------------------------------------- malformed restart arrays

TEST(BlockCreateTest, TooShortIsCorruption) {
  std::shared_ptr<const Block> block;
  EXPECT_CORRUPTION(Block::Create("", &block));
  EXPECT_CORRUPTION(Block::Create(std::string("\x01\x00", 2), &block));
  EXPECT_EQ(block, nullptr);
}

TEST(BlockCreateTest, FailureLeavesNoBlock) {
  std::shared_ptr<const Block> block = BuildBlock({{"a", "1"}}, 16);
  ASSERT_NE(block, nullptr);
  EXPECT_CORRUPTION(Block::Create("", &block));
  EXPECT_EQ(block, nullptr);
}

TEST(BlockCreateTest, ZeroRestartsIsCorruption) {
  std::shared_ptr<const Block> block;
  EXPECT_CORRUPTION(Block::Create(Fixed32(0), &block));
}

// A restart count one above the largest that fits.
TEST(BlockCreateTest, RestartCountThatDoesNotFitIsCorruption) {
  std::shared_ptr<const Block> block;
  EXPECT_CORRUPTION(Block::Create(Fixed32(1), &block));
  EXPECT_CORRUPTION(Block::Create(Fixed32(0) + Fixed32(2), &block));
  EXPECT_OK(Block::Create(Fixed32(0) + Fixed32(1), &block));
}

TEST(BlockCreateTest, FirstRestartNotZeroIsCorruption) {
  std::shared_ptr<const Block> block;
  const std::string entries = Entry(0, 1, 1, "a1") + Entry(0, 1, 1, "b2");
  EXPECT_CORRUPTION(Block::Create(entries + Fixed32(4) + Fixed32(1), &block));
}

TEST(BlockCreateTest, DecreasingRestartsAreCorruption) {
  std::shared_ptr<const Block> block;
  const std::string entries = Entry(0, 1, 1, "a1") + Entry(0, 1, 1, "b2");
  EXPECT_CORRUPTION(Block::Create(
      entries + Fixed32(0) + Fixed32(5) + Fixed32(5) + Fixed32(3), &block));
}

TEST(BlockCreateTest, RestartPastTheEntriesIsCorruption) {
  std::shared_ptr<const Block> block;
  const std::string entries = Entry(0, 1, 1, "a1") + Entry(0, 1, 1, "b2");
  EXPECT_CORRUPTION(
      Block::Create(entries + Fixed32(0) + Fixed32(10) + Fixed32(2), &block));
}

// ------------------------------- crafted entries with a valid restart array

class CraftedBlockTest : public ::testing::Test {
 protected:
  // Iterates from the start; returns the keys and the final status.
  std::vector<std::string> Scan(const std::string& contents, Status* status) {
    auto it = NewBlockIterator(MakeBlock(contents), BytewiseComparator());
    std::vector<std::string> keys;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      keys.emplace_back(it->key());
    }
    *status = it->status();
    return keys;
  }
};

// A shared prefix longer than the previous key.
TEST_F(CraftedBlockTest, SharedLongerThanPreviousKeyIsCorruption) {
  const std::string contents =
      Entry(0, 1, 1, "a1") + Entry(5, 1, 1, "b2") + Fixed32(0) + Fixed32(1);
  Status s;
  EXPECT_EQ(Scan(contents, &s), std::vector<std::string>{"a"});
  EXPECT_CORRUPTION(s);
}

TEST_F(CraftedBlockTest, EntryLongerThanRegionIsCorruption) {
  const std::string contents = Entry(0, 50, 1, "a1") + Fixed32(0) + Fixed32(1);
  Status s;
  EXPECT_TRUE(Scan(contents, &s).empty());
  EXPECT_CORRUPTION(s);
}

// Two bytes are left after the last entry: too few for an entry header,
// which must not be read on into the restart array.
TEST_F(CraftedBlockTest, CutEntryHeaderIsCorruption) {
  const std::string contents =
      Entry(0, 1, 1, "a1") + std::string(2, '\0') + Fixed32(0) + Fixed32(1);
  Status s;
  EXPECT_EQ(Scan(contents, &s), std::vector<std::string>{"a"});
  EXPECT_CORRUPTION(s);
}

TEST_F(CraftedBlockTest, RestartEntryWithSharedPrefixIsCorruptionOnScan) {
  const std::string contents = Entry(0, 1, 1, "a1") + Entry(1, 1, 1, "b2") +
                               Fixed32(0) + Fixed32(5) + Fixed32(2);
  Status s;
  EXPECT_EQ(Scan(contents, &s), std::vector<std::string>{"a"});
  EXPECT_CORRUPTION(s);
}

TEST_F(CraftedBlockTest, RestartEntryWithSharedPrefixIsCorruptionOnSeek) {
  const std::string contents = Entry(0, 1, 1, "a1") + Entry(1, 1, 1, "b2") +
                               Fixed32(0) + Fixed32(5) + Fixed32(2);
  auto it = NewBlockIterator(MakeBlock(contents), BytewiseComparator());
  it->Seek("ab");
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// A restart offset inside an entry (not at an entry boundary).
TEST_F(CraftedBlockTest, RestartInsideAnEntryIsCorruptionOnScan) {
  const std::string contents = Entry(0, 1, 1, "a1") + Entry(0, 1, 1, "b2") +
                               Fixed32(0) + Fixed32(3) + Fixed32(2);
  Status s;
  EXPECT_EQ(Scan(contents, &s), std::vector<std::string>{"a"});
  EXPECT_CORRUPTION(s);
}

TEST_F(CraftedBlockTest, RestartInsideAnEntryIsCorruptionOnSeek) {
  const std::string contents = Entry(0, 1, 1, "a1") + Entry(0, 1, 1, "b2") +
                               Fixed32(0) + Fixed32(3) + Fixed32(2);
  auto it = NewBlockIterator(MakeBlock(contents), BytewiseComparator());
  it->Seek("b");
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// Found by the block fuzzer (fuzz/block_fuzzer.cc): a restart point inside
// the LAST entry is never reached by a scan, so the scan accepted the block
// while a Seek through that restart point decoded from the middle of the
// entry. Now the scan reports it when it reaches the end.
TEST_F(CraftedBlockTest, RestartInsideTheLastEntryIsCorruptionOnScan) {
  const std::string contents = Entry(0, 1, 1, "a1") + Entry(0, 1, 5, "bvalue") +
                               Fixed32(0) + Fixed32(8) + Fixed32(2);
  Status s;
  EXPECT_EQ(Scan(contents, &s), (std::vector<std::string>{"a", "b"}));
  EXPECT_CORRUPTION(s);
}

TEST_F(CraftedBlockTest, RestartInsideTheLastEntryIsCorruptionOnSeek) {
  const std::string contents = Entry(0, 1, 1, "a1") + Entry(0, 1, 5, "bvalue") +
                               Fixed32(0) + Fixed32(8) + Fixed32(2);
  auto it = NewBlockIterator(MakeBlock(contents), BytewiseComparator());
  it->Seek("b");
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

TEST_F(CraftedBlockTest, MalformedInternalKeyIsCorruption) {
  // "abc" is too short to be an internal key (no 8-byte tag).
  const std::string contents = Entry(0, 3, 1, "abc1") + Fixed32(0) + Fixed32(1);
  const InternalKeyComparator icmp(BytewiseComparator());
  auto it = NewBlockIterator(MakeBlock(contents), &icmp);
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// The binary search of Seek checks the restart keys it compares.
TEST_F(CraftedBlockTest, MalformedRestartKeyIsCorruptionOnSeek) {
  const std::string key = MakeInternalKey("a", 1, kTypeValue);
  const std::string contents = Entry(0, 9, 1, key + "1") +
                               Entry(0, 3, 1, "abc1") + Fixed32(0) +
                               Fixed32(13) + Fixed32(2);
  const InternalKeyComparator icmp(BytewiseComparator());
  auto it = NewBlockIterator(MakeBlock(contents), &icmp);
  it->Seek(MakeInternalKey("b", 1, kTypeValue));
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// Also for the good entries before the damage.
TEST_F(CraftedBlockTest, ErrorsAreSticky) {
  const std::string contents =
      Entry(0, 1, 1, "a1") + Entry(0, 50, 1, "b1") + Fixed32(0) + Fixed32(1);
  auto it = NewBlockIterator(MakeBlock(contents), BytewiseComparator());
  it->SeekToFirst();
  ASSERT_TRUE(it->Valid());
  it->Next();
  EXPECT_FALSE(it->Valid());
  ASSERT_CORRUPTION(it->status());
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  it->Seek("");
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

// Blocks are protected by a CRC in a table; inside a block, random damage
// must never crash or loop, and any error is Corruption (the crafted tests
// above check the specific rules).
TEST(BlockTest, RandomDamageNeverCrashesAndOnlyReportsCorruption) {
  Random rnd(5);
  const Entries entries = SortedRandomEntries(&rnd, 100);
  const std::string good = BuildBlockContents(entries, 4);
  for (int trial = 0; trial < 2000; ++trial) {
    std::string bad = good;
    const size_t pos = rnd.Uniform(bad.size());
    bad[pos] = static_cast<char>(rnd.Uniform(256));
    std::shared_ptr<const Block> block;
    Status s = Block::Create(bad, &block);
    if (!s.ok()) {
      ASSERT_CORRUPTION(s);
      continue;
    }
    auto it = NewBlockIterator(block, BytewiseComparator());
    size_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ASSERT_LT(++n, 10 * entries.size()) << "scan does not terminate";
    }
    ASSERT_TRUE(it->status().ok() || it->status().is_corruption())
        << it->status();
    it->Seek(entries[rnd.Uniform(entries.size())].first);
    ASSERT_TRUE(it->status().ok() || it->status().is_corruption())
        << it->status();
  }
}

}  // namespace
}  // namespace lsm
