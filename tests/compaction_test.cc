// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// K-way merge, the compaction filter (newest version only, tombstones
// dropped where nothing older is below), picking the inputs, also next to
// other compactions, and running a compaction with every file-system call
// failing in turn.
#include "compaction/compaction.h"

#include <gtest/gtest.h>

#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "compaction/merging_iterator.h"
#include "db/filename.h"
#include "db/version_set.h"
#include "fault_env.h"
#include "table_fixtures.h"
#include "test_util.h"

namespace lsm {
namespace {

using test::DeleteEntry;
using test::PutEntry;
using test::VectorIterator;
using Entries = VectorIterator::Entries;

Entries Drain(Iterator* it, Status* status = nullptr) {
  Entries out;
  for (; it->Valid(); it->Next()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  if (status != nullptr) {
    *status = it->status();
  } else {
    EXPECT_OK(it->status());
  }
  return out;
}

std::unique_ptr<Iterator> Merge(std::vector<Entries> children,
                                std::vector<Status> final_status = {}) {
  std::vector<std::unique_ptr<Iterator>> its;
  for (size_t i = 0; i < children.size(); ++i) {
    its.push_back(std::make_unique<VectorIterator>(
        std::move(children[i]),
        i < final_status.size() ? final_status[i] : Status::OK()));
  }
  return NewMergingIterator(BytewiseComparator(), std::move(its));
}

// ======================================================== MergingIterator

TEST(MergingIteratorTest, MergesSortedChildrenInOrder) {
  auto it = Merge({{{"a", "1"}, {"d", "4"}, {"g", "7"}},
                   {{"b", "2"}, {"e", "5"}},
                   {{"c", "3"}, {"f", "6"}, {"h", "8"}}});
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()), (Entries{{"a", "1"},
                                      {"b", "2"},
                                      {"c", "3"},
                                      {"d", "4"},
                                      {"e", "5"},
                                      {"f", "6"},
                                      {"g", "7"},
                                      {"h", "8"}}));
}

TEST(MergingIteratorTest, EqualKeysComeNewestChildFirst) {
  auto it = Merge({{{"k", "new"}}, {{"k", "mid"}}, {{"k", "old"}}});
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()),
            (Entries{{"k", "new"}, {"k", "mid"}, {"k", "old"}}));
  // The order does not depend on the order of insertion into the heap.
  auto reversed =
      Merge({{{"a", "x"}, {"k", "new"}}, {{"k", "old"}, {"z", "y"}}});
  reversed->Seek("b");
  EXPECT_EQ(Drain(reversed.get()),
            (Entries{{"k", "new"}, {"k", "old"}, {"z", "y"}}));
}

TEST(MergingIteratorTest, NoChildrenOrOnlyEmptyChildren) {
  auto none = Merge({});
  none->SeekToFirst();
  EXPECT_FALSE(none->Valid());
  EXPECT_OK(none->status());
  auto empty = Merge({{}, {}});
  empty->Seek("a");
  EXPECT_FALSE(empty->Valid());
  EXPECT_OK(empty->status());
}

TEST(MergingIteratorTest, SeekPositionsEveryChild) {
  auto it = Merge({{{"a", ""}, {"c", ""}, {"e", ""}}, {{"b", ""}, {"d", ""}}});
  it->Seek("c");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "c");
  it->Next();
  EXPECT_EQ(it->key(), "d");
  it->Seek("a");  // backwards again
  EXPECT_EQ(it->key(), "a");
  it->Seek("f");
  EXPECT_FALSE(it->Valid());
}

// A child error ends the merge, and stays (lsm/iterator.h).
TEST(MergingIteratorTest, ChildErrorStopsTheMergeAndIsSticky) {
  auto it = Merge({{{"a", ""}, {"c", ""}, {"e", ""}}, {{"b", ""}, {"d", ""}}},
                  {Status::OK(), Status::Corruption("child 1")});
  it->SeekToFirst();
  Status s;
  const Entries got = Drain(it.get(), &s);
  // Child 1 fails when it runs out after "d"; "e" is never returned.
  EXPECT_EQ(got, (Entries{{"a", ""}, {"b", ""}, {"c", ""}, {"d", ""}}));
  EXPECT_CORRUPTION(s);
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_CORRUPTION(it->status());
}

TEST(MergingIteratorTest, ErrorOfAnEmptyChildIsReportedAtOnce) {
  auto it = Merge({{{"a", ""}}, {}}, {Status::OK(), Status::IOError("disk")});
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_IO_ERROR(it->status());
}

// ===================================================== CompactionIterator

class CompactionIteratorTest : public ::testing::Test {
 protected:
  CompactionIteratorTest() : icmp_(BytewiseComparator()) {}

  // Runs the compaction filter over the entries; returns the kept ones as
  // "user@seq=value" (or "user@seq DEL").
  std::vector<std::string> Kept(const std::vector<test::InternalEntry>& in,
                                Status* status = nullptr) {
    auto input = std::make_unique<VectorIterator>(
        test::InternalEntries(icmp_, in), Status::OK(), &icmp_);
    return Run(std::move(input), status);
  }
  std::vector<std::string> Run(std::unique_ptr<Iterator> input,
                               Status* status = nullptr) {
    stats_ = CompactionStats();
    auto it =
        NewCompactionIterator(std::move(input), BytewiseComparator(), &stats_);
    std::vector<std::string> out;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ParsedInternalKey p;
      EXPECT_TRUE(ParseInternalKey(it->key(), &p));
      out.push_back(
          std::string(p.user_key) + "@" + std::to_string(p.sequence) +
          (p.type == kTypeValue ? "=" + std::string(it->value()) : " DEL"));
    }
    if (status != nullptr) {
      *status = it->status();
    } else {
      EXPECT_OK(it->status());
    }
    return out;
  }

  InternalKeyComparator icmp_;
  CompactionStats stats_;
};

TEST_F(CompactionIteratorTest, KeepsOnlyTheNewestVersionOfEachKey) {
  EXPECT_EQ(Kept({PutEntry("a", 5, "a5"), PutEntry("a", 3, "a3"),
                  PutEntry("b", 4, "b4"), PutEntry("c", 1, "c1"),
                  PutEntry("c", 9, "c9"), PutEntry("c", 2, "c2")}),
            (std::vector<std::string>{"a@5=a5", "b@4=b4", "c@9=c9"}));
  EXPECT_EQ(stats_.entries_in, 6u);
  EXPECT_EQ(stats_.entries_dropped, 3u);
}

// Where nothing older is below, a newest tombstone hides nothing any more: it goes too,
// with every older version of its key.
TEST_F(CompactionIteratorTest, NewestTombstoneDropsTheWholeKey) {
  EXPECT_EQ(Kept({DeleteEntry("a", 7), PutEntry("a", 5, "a5"),
                  PutEntry("b", 2, "b2"), DeleteEntry("c", 3)}),
            (std::vector<std::string>{"b@2=b2"}));
  EXPECT_EQ(stats_.entries_dropped, 3u);
}

// A tombstone whose key may have an older version below stays, and only it.
TEST_F(CompactionIteratorTest, TombstoneOverAnOlderVersionBelowIsKept) {
  std::vector<std::string> asked;
  auto it = NewCompactionIterator(
      std::make_unique<VectorIterator>(
          test::InternalEntries(icmp_,
                                {DeleteEntry("a", 7), PutEntry("a", 5, "a5"),
                                 DeleteEntry("b", 6), PutEntry("c", 3, "c3")}),
          Status::OK(), &icmp_),
      BytewiseComparator(), &stats_, [&](std::string_view key) {
        asked.emplace_back(key);
        return key == "a";
      });
  std::vector<std::string> kept;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    kept.emplace_back(ExtractUserKey(it->key()));
  }
  ASSERT_OK(it->status());
  EXPECT_EQ(kept, (std::vector<std::string>{"a", "c"}));
  EXPECT_EQ(asked, (std::vector<std::string>{"a", "b"}));
  EXPECT_EQ(stats_.entries_dropped, 2u);  // a@5, b@6
}

// An older tombstone under a newer value is dropped; the value is kept.
TEST_F(CompactionIteratorTest, ValueOverAnOlderTombstoneIsKept) {
  EXPECT_EQ(Kept({PutEntry("a", 9, "new"), DeleteEntry("a", 5),
                  PutEntry("a", 2, "old")}),
            (std::vector<std::string>{"a@9=new"}));
}

// Seek lands on the next kept entry: a key whose newest version is a
// tombstone is skipped.
TEST_F(CompactionIteratorTest, SeekSkipsDroppedEntries) {
  auto it = NewCompactionIterator(
      std::make_unique<VectorIterator>(
          test::InternalEntries(
              icmp_, {PutEntry("a", 1, "a1"), DeleteEntry("b", 4),
                      PutEntry("b", 2, "b2"), PutEntry("c", 3, "c3")}),
          Status::OK(), &icmp_),
      BytewiseComparator(), &stats_);
  it->Seek(MakeInternalKey("b", kMaxSequenceNumber, kValueTypeForSeek));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->value(), "c3");
}

TEST_F(CompactionIteratorTest, EmptyUserKeyAndEmptyInput) {
  EXPECT_EQ(Kept({PutEntry("", 3, "e3"), PutEntry("", 1, "e1")}),
            (std::vector<std::string>{"@3=e3"}));
  EXPECT_TRUE(Kept({}).empty());
  EXPECT_TRUE(Kept({DeleteEntry("x", 1)}).empty());
}

TEST_F(CompactionIteratorTest, MalformedKeyIsCorruption) {
  Entries in = test::InternalEntries(icmp_, {PutEntry("a", 1, "v")});
  in.emplace_back("short", "v");  // under 8 bytes: no tag
  Status s;
  const auto kept = Run(std::make_unique<VectorIterator>(in), &s);
  EXPECT_EQ(kept, (std::vector<std::string>{"a@1=v"}));
  EXPECT_CORRUPTION(s);
}

TEST_F(CompactionIteratorTest, InputErrorIsReported) {
  Status s;
  Run(std::make_unique<VectorIterator>(
          test::InternalEntries(icmp_, {PutEntry("a", 1, "v")}),
          Status::IOError("read failed"), &icmp_),
      &s);
  EXPECT_IO_ERROR(s);
}

// ===================================================== Picking and running

class CompactionTest : public ::testing::Test {
 protected:
  static constexpr const char* kDb = "/db";

  CompactionTest() : env_(NewMemEnv()), icmp_(BytewiseComparator()) {
    EXPECT_OK(env_->CreateDir(kDb));
    topts_.emplace(TableOptions::ForEngine(Options(), &icmp_));
  }

  std::shared_ptr<TableFile> Table(uint64_t number,
                                   const std::vector<test::InternalEntry>& in) {
    const FileMetaData meta =
        test::BuildInternalTable(env_.get(), kDb, *topts_, number, in);
    std::shared_ptr<TableFile> f;
    EXPECT_OK(TableFile::Open(env_.get(), kDb, *topts_, resources_, meta, &f));
    return f;
  }

  // version: what the inputs were picked from; only the levels below the
  // output matter.
  Status Run(Env* env, const CompactionInputs& inputs, size_t target,
             CompactionResult* result, const Version& version = {}) {
    return RunCompaction(
        *env, kDb, *topts_, BytewiseComparator(), version, inputs, target,
        [this] { return FileNumber(next_number_++); }, result);
  }

  // Reads the outputs back: user key -> value, checking order and ranges.
  std::map<std::string, std::string> ReadOutputs(const CompactionResult& r) {
    std::map<std::string, std::string> out;
    std::string prev_largest;
    for (const auto& meta : r.outputs) {
      std::shared_ptr<TableFile> f;
      EXPECT_OK(
          TableFile::Open(env_.get(), kDb, *topts_, resources_, meta, &f));
      if (!f) {
        continue;
      }
      if (!prev_largest.empty()) {
        EXPECT_LT(prev_largest, std::string(f->smallest_user_key()));
      }
      prev_largest = std::string(f->largest_user_key());
      auto it = f->table().NewIterator();
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
        ParsedInternalKey p;
        EXPECT_TRUE(ParseInternalKey(it->key(), &p));
        EXPECT_EQ(p.type, kTypeValue);  // no tombstone at the last level
        EXPECT_TRUE(
            out.emplace(std::string(p.user_key), std::string(it->value()))
                .second)
            << "two versions of " << p.user_key;
      }
      EXPECT_OK(it->status());
    }
    return out;
  }

  std::unique_ptr<Env> env_;
  InternalKeyComparator icmp_;
  const ReadResources resources_{Options(), env_.get()};
  std::optional<TableOptions> topts_;
  uint64_t next_number_ = 100;
};

std::vector<uint64_t> Numbers(
    const std::vector<std::shared_ptr<TableFile>>& v) {
  std::vector<uint64_t> numbers;
  for (const auto& f : v) {
    numbers.push_back(f->meta().number.value);
  }
  return numbers;
}
using List = std::vector<uint64_t>;

class PickTest : public CompactionTest {
 protected:
  // A table with the keys `first` and `last`, and about `kib` KiB large.
  std::shared_ptr<TableFile> Span(uint64_t number, const std::string& first,
                                  const std::string& last, size_t kib = 1) {
    std::vector<test::InternalEntry> in = {
        PutEntry(first, number, std::string(kib * 1024, 'v'))};
    if (last != first) {
      in.push_back(PutEntry(last, number, "v"));
    }
    return Table(number, in);
  }
  std::optional<CompactionInputs> Pick(bool move_level0 = false) {
    return PickCompaction(v_, BytewiseComparator(), limits_, running_,
                          move_level0);
  }

  Version v_;
  // Level 1 may have 10 KiB, Level 2 100 KiB.
  LevelLimits limits_{2, 10 * 1024, 10};
  RunningCompactions running_{BytewiseComparator()};
};

TEST_F(PickTest, LimitsGrowByTheMultiplierAndTheLastLevelHasNone) {
  EXPECT_EQ(limits_.MaxBytes(1), 10u * 1024);
  EXPECT_EQ(limits_.MaxBytes(2), 100u * 1024);
  EXPECT_EQ(limits_.MaxBytes(5), 100'000u * 1024);
  EXPECT_EQ(limits_.MaxBytes(kNumLevels - 1), UINT64_MAX);
  const LevelLimits huge{2, UINT64_MAX / 2, 1000};
  EXPECT_EQ(huge.MaxBytes(2), UINT64_MAX);  // no overflow

  Options options;
  options.level0_compaction_trigger = 3;
  options.write_buffer_size = 1 << 20;
  options.target_file_size = 1 << 20;
  options.level_size_multiplier = 7;
  LevelLimits limits = LevelLimits::Of(options);
  EXPECT_EQ(limits.level0_trigger, 3);
  EXPECT_EQ(limits.level1_size, uint64_t{3} << 20);
  EXPECT_EQ(limits.size_multiplier, 7u);
  options.target_file_size = 4 << 20;  // at least one whole table
  EXPECT_EQ(LevelLimits::Of(options).level1_size, uint64_t{4} << 20);
  options.level1_size = 5;
  EXPECT_EQ(LevelLimits::Of(options).level1_size, 5u);
}

TEST_F(PickTest, Level0WaitsForTheTrigger) {
  v_.files[0] = {Span(3, "b", "b")};
  EXPECT_FALSE(Pick().has_value());
  v_.files[0].push_back(Span(2, "a", "a"));
  const auto inputs = Pick();
  ASSERT_TRUE(inputs.has_value());
  EXPECT_EQ(inputs->level, 0);
  EXPECT_EQ(Numbers(inputs->upper), (List{3, 2}));  // newest first
  EXPECT_TRUE(inputs->lower.empty());
  EXPECT_TRUE(inputs->moved.empty());  // not in a directory
  EXPECT_EQ(Numbers(Pick(/*move_level0=*/true)->moved), (List{3, 2}));
}

TEST_F(PickTest, WholeLevelIgnoresTheLimits) {
  EXPECT_FALSE(PickWholeLevel(v_, BytewiseComparator(), 0, false).has_value());
  v_.files[0] = {Span(3, "b", "b")};
  EXPECT_EQ(Numbers(PickWholeLevel(v_, BytewiseComparator(), 0, false)->upper),
            (List{3}));
  v_.files[2] = {Span(4, "a", "c"), Span(5, "e", "f")};
  v_.files[3] = {Span(6, "b", "b")};
  const auto inputs = PickWholeLevel(v_, BytewiseComparator(), 2, true);
  EXPECT_EQ(inputs->level, 2);
  EXPECT_EQ(Numbers(inputs->upper), (List{4}));
  EXPECT_EQ(Numbers(inputs->lower), (List{6}));
  EXPECT_EQ(Numbers(inputs->moved), (List{5}));
}

// Every Level-1 file that overlaps the Level-0 key range is an input, so no
// older version of a merged key stays outside the compaction.
TEST_F(PickTest, TakesExactlyTheOverlappingFilesOfTheNextLevel) {
  // Level 0 covers [d, k]: table 2 ends at d, 3 is inside, 4 starts at k.
  v_.files[0] = {Span(10, "d", "f"), Span(9, "e", "k")};
  v_.files[1] = {Span(1, "a", "c"), Span(2, "c1", "d"), Span(3, "g", "h"),
                 Span(4, "k", "m"), Span(5, "n", "z")};
  const auto inputs = Pick();
  ASSERT_TRUE(inputs.has_value());
  EXPECT_EQ(Numbers(inputs->lower), (List{2, 3, 4}));
}

// The key range is the one of all Level-0 files, whichever of them has the
// smallest or the largest key.
TEST_F(PickTest, UsesTheRangeOfEveryLevel0File) {
  const auto narrow_1 = Span(10, "m", "m");
  const auto narrow_2 = Span(9, "n", "n");
  const auto wide = Span(8, "c", "x");
  const std::vector<std::shared_ptr<TableFile>> orders[] = {
      {wide, narrow_1, narrow_2},
      {narrow_1, wide, narrow_2},
      {narrow_1, narrow_2, wide}};
  v_.files[1] = {Span(1, "a", "c"), Span(2, "x", "z")};
  for (size_t i = 0; i < std::size(orders); ++i) {
    v_.files[0] = orders[i];
    const auto inputs = Pick();
    ASSERT_TRUE(inputs.has_value());
    EXPECT_EQ(inputs->lower, v_.files[1]) << "the wide file is number " << i;
  }
}

// Of a level over its limit, the table that rewrites the least of the next
// level in proportion to its own size.
TEST_F(PickTest, TakesTheTableWithTheSmallestOverlapRatio) {
  v_.files[1] = {Span(1, "a", "c", 4), Span(2, "d", "f", 8),
                 Span(3, "g", "i", 1)};
  v_.files[2] = {Span(4, "b", "b", 8), Span(5, "e", "e", 10),
                 Span(6, "h", "h", 3)};  // ratios 2, 1.25 and 3
  const auto inputs = Pick();
  ASSERT_TRUE(inputs.has_value());
  EXPECT_EQ(inputs->level, 1);
  EXPECT_EQ(Numbers(inputs->upper), (List{2}));
  EXPECT_EQ(Numbers(inputs->lower), (List{5}));
  EXPECT_TRUE(inputs->moved.empty());

  limits_.level1_size = 20 * 1024;  // the same tables within the limit
  EXPECT_FALSE(Pick().has_value());
}

// Tables that overlap nothing move: as many as bring the level to its limit.
TEST_F(PickTest, MovesOnlyAsManyTablesAsItTakes) {
  v_.files[1] = {Span(1, "a", "b", 6), Span(2, "c", "d", 6),
                 Span(3, "e", "f", 6), Span(4, "g", "h", 6)};
  v_.files[2] = {Span(5, "a", "a", 1)};
  const auto inputs = Pick();
  ASSERT_TRUE(inputs.has_value());
  EXPECT_TRUE(inputs->upper.empty());
  EXPECT_TRUE(inputs->lower.empty());
  EXPECT_EQ(Numbers(inputs->moved), (List{2, 3, 4}));  // 24 - 18 <= 10
  v_.files[1].pop_back();
  v_.files[1].pop_back();
  EXPECT_EQ(Numbers(Pick()->moved), (List{2}));  // 12 - 6
}

// A level of exactly its limit is not over it: nothing is compacted, and no
// more tables move than it takes to get there.
TEST_F(PickTest, ALevelMayBeExactlyAtItsLimit) {
  v_.files[1] = {Span(1, "a", "b", 6), Span(2, "c", "d", 6)};
  const uint64_t size = v_.files[1][0]->meta().file_size;
  ASSERT_EQ(v_.files[1][1]->meta().file_size, size);
  limits_.level1_size = 2 * size;
  EXPECT_FALSE(Pick().has_value());
  limits_.level1_size = size;
  EXPECT_EQ(Numbers(Pick()->moved), (List{1}));
}

TEST_F(PickTest, TheLevelWithTheHighestScoreGoesFirst) {
  v_.files[0] = {Span(9, "a", "z"), Span(8, "a", "z")};  // score 1
  v_.files[1] = {Span(1, "a", "c", 15)};                 // 1.5
  v_.files[2] = {Span(2, "a", "c", 120)};                // 1.2
  v_.files[3] = {Span(3, "a", "c", 1)};
  EXPECT_EQ(Pick()->level, 1);
  v_.files[1] = {Span(4, "a", "c", 9)};
  EXPECT_EQ(Pick()->level, 2);
  v_.files[2].clear();
  EXPECT_EQ(Pick()->level, 0);
  v_.files[0].clear();
  EXPECT_FALSE(Pick().has_value());
}

// The last level is never compacted, however large it is.
TEST_F(PickTest, TheLastLevelStays) {
  limits_ = {2, 1, 2};
  v_.files[kNumLevels - 1] = {Span(1, "a", "c", 100)};
  EXPECT_FALSE(Pick().has_value());
  v_.files[kNumLevels - 2] = {Span(2, "a", "c", 100)};
  EXPECT_EQ(Pick()->level, kNumLevels - 2);
}

// ------------------------------------------------ next to other compactions

TEST_F(PickTest, TablesOfARunningCompactionAreNotTakenNorCounted) {
  v_.files[1] = {Span(1, "a", "c", 9), Span(2, "d", "f", 8)};
  v_.files[2] = {Span(3, "b", "b"), Span(4, "e", "e")};
  const auto first = Pick();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(Numbers(first->upper), (List{1}));
  const uint64_t id = running_.Add(*first);
  EXPECT_TRUE(running_.Uses(*v_.files[1][0]));
  EXPECT_TRUE(running_.Uses(*v_.files[2][0]));
  EXPECT_FALSE(running_.Uses(*v_.files[1][1]));
  EXPECT_FALSE(Pick().has_value());  // 8 KiB are left: within the limit

  limits_.level1_size = 4 * 1024;
  const auto second = Pick();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(Numbers(second->upper), (List{2}));
  EXPECT_EQ(Numbers(second->lower), (List{4}));
  running_.Remove(id);
  EXPECT_FALSE(running_.Uses(*v_.files[1][0]));
  EXPECT_TRUE(running_.empty());
}

// Two compactions that write to one level need disjoint ranges, also where
// they share no table: the outputs of one may span the gap that the other
// writes into.
TEST_F(PickTest, OverlappingOutputRangesDoNotRunTogether) {
  CompactionInputs wide;
  wide.level = 1;
  wide.upper = {Span(1, "d", "e")};
  wide.lower = {Span(2, "a", "d"), Span(3, "e", "m")};
  const uint64_t id = running_.Add(wide);
  CompactionInputs inside;
  inside.level = 1;
  inside.upper = {Span(4, "f", "g")};
  EXPECT_FALSE(running_.Allows(inside));
  inside.level = 2;  // writes to another level
  EXPECT_TRUE(running_.Allows(inside));
  CompactionInputs touching;
  touching.level = 1;
  touching.moved = {Span(5, "m", "n")};
  EXPECT_FALSE(running_.Allows(touching));
  touching.moved = {Span(6, "m1", "n")};
  EXPECT_TRUE(running_.Allows(touching));
  touching.moved = {Span(7, "0", "a")};
  EXPECT_FALSE(running_.Allows(touching));
  running_.Remove(id);
  EXPECT_TRUE(running_.Allows(inside));
}

// A move into a range that a running compaction writes has to wait too.
TEST_F(PickTest, NoMoveIntoTheRangeOfARunningCompaction) {
  CompactionInputs run;
  run.level = 1;
  run.upper = {Span(1, "c", "p", 1)};
  run.lower = {Span(2, "d", "d", 1)};
  v_.files[2] = run.lower;
  v_.files[1] = {run.upper[0], Span(3, "q", "r", 12)};
  running_.Add(run);
  EXPECT_EQ(Numbers(Pick()->moved), (List{3}));
  v_.files[1][1] = Span(4, "o", "r", 12);
  EXPECT_FALSE(Pick().has_value());
}

TEST_F(PickTest, OneCompactionOfLevel0AtATime) {
  v_.files[0] = {Span(9, "a", "b"), Span(8, "a", "b")};
  const auto first = Pick();
  running_.Add(*first);
  EXPECT_TRUE(running_.RunsFrom(0));
  EXPECT_FALSE(running_.RunsFrom(1));
  v_.files[0].insert(v_.files[0].begin(),
                     {Span(11, "x", "y"), Span(10, "x", "y")});
  EXPECT_FALSE(Pick().has_value());
}

// Level 0 has to wait for a compaction of Level 1: no other one of Level 1
// starts, or they could keep Level 0 waiting for good. A deeper one may.
TEST_F(PickTest, Level0ThatWaitsHoldsLevel1Back) {
  v_.files[1] = {Span(1, "a", "c", 12), Span(2, "x", "z", 12)};
  v_.files[2] = {Span(3, "b", "b"), Span(4, "y", "y")};
  running_.Add(*Pick());
  const auto next = Pick();
  ASSERT_TRUE(next.has_value());  // another one of Level 1, by itself
  EXPECT_EQ(next->level, 1);
  v_.files[0] = {Span(9, "a", "b"), Span(8, "a", "b")};
  EXPECT_FALSE(Pick().has_value());
  v_.files[2].push_back(Span(5, "zz", "zzz", 120));
  v_.files[3] = {Span(6, "zz", "zz")};
  ASSERT_TRUE(Pick().has_value());
  EXPECT_EQ(Pick()->level, 2);
  // Also when the score of Level 0 is the highest.
  v_.files[0].push_back(Span(7, "a", "b"));
  v_.files[0].push_back(Span(10, "a", "b"));
  ASSERT_TRUE(Pick().has_value());
  EXPECT_EQ(Pick()->level, 2);
}

// The level with the highest score has nothing that may run now: the next
// one goes.
TEST_F(PickTest, ALevelThatCannotRunDoesNotKeepOthersBack) {
  CompactionInputs run;
  run.level = 1;
  run.upper = {Span(1, "a", "z")};
  running_.Add(run);
  v_.files[1] = {run.upper[0], Span(2, "c", "d", 50)};
  v_.files[2] = {Span(3, "0", "1", 120)};
  const auto inputs = Pick();
  ASSERT_TRUE(inputs.has_value());
  EXPECT_EQ(inputs->level, 2);
}

// ------------------------------------------------------------ trivial moves

// Level-0 tables that overlap nothing move into Level 1 as they are.
TEST_F(PickTest, TablesThatOverlapNothingMove) {
  v_.files[0] = {Span(12, "x", "z"), Span(11, "c", "e"), Span(10, "a", "b")};
  v_.files[1] = {Span(1, "f", "g")};
  const auto inputs = Pick(/*move_level0=*/true);
  ASSERT_TRUE(inputs.has_value());
  EXPECT_EQ(Numbers(inputs->moved), (List{12, 11, 10}));
  EXPECT_TRUE(inputs->upper.empty());
  EXPECT_TRUE(inputs->lower.empty());
}

// A table that overlaps another Level-0 table, or a Level-1 table, is
// merged; so is one within the range of the merge, whose outputs may span
// it. Level 1 stays disjoint.
TEST_F(PickTest, TablesThatOverlapOrLieInTheMergeAreMerged) {
  v_.files[0] = {
      Span(15, "y", "z"),  // 14
      Span(14, "w", "y"),  // 15
      Span(13, "m", "n"),  // inside
      Span(12, "c", "d"),  // 11
      Span(11, "a", "c"),  // 12
      Span(10, "5", "7"),  // Level 1
  };
  v_.files[1] = {Span(1, "6", "8")};
  // Nothing outside the merge of [a, z] and of [5, 8]: no move.
  auto inputs = Pick(/*move_level0=*/true);
  ASSERT_TRUE(inputs.has_value());
  EXPECT_TRUE(inputs->moved.empty());
  EXPECT_EQ(Numbers(inputs->upper), (List{15, 14, 13, 12, 11, 10}));
  EXPECT_EQ(Numbers(inputs->lower), (List{1}));

  // Without the tables of [w, z], table 13 lies outside [5, d]: it moves.
  v_.files[0].erase(v_.files[0].begin(), v_.files[0].begin() + 2);
  inputs = Pick(/*move_level0=*/true);
  EXPECT_EQ(Numbers(inputs->moved), (List{13}));
  EXPECT_EQ(Numbers(inputs->upper), (List{12, 11, 10}));
  EXPECT_EQ(Numbers(inputs->lower), (List{1}));
}

// ---------------------------------------------------- what may be below

TEST_F(PickTest, KeyMayBeBelowLooksAtEveryDeeperLevel) {
  const auto below = [&](int level, const char* key) {
    return KeyMayBeBelow(v_, BytewiseComparator(), level, key);
  };
  EXPECT_FALSE(below(1, "k"));
  v_.files[0] = {Span(9, "a", "z")};
  v_.files[1] = {Span(1, "a", "z")};
  EXPECT_FALSE(below(1, "k"));  // the output level itself does not count
  v_.files[3] = {Span(2, "b", "d"), Span(3, "k", "m")};
  EXPECT_TRUE(below(1, "k"));
  EXPECT_TRUE(below(2, "m"));
  EXPECT_FALSE(below(3, "k"));
  EXPECT_FALSE(below(1, "a"));
  EXPECT_FALSE(below(1, "e"));  // between two tables
  EXPECT_FALSE(below(1, "n"));
  v_.files[kNumLevels - 1] = {Span(4, "n", "n")};
  EXPECT_TRUE(below(1, "n"));
}

// A deleted key whose older version is two levels down stays deleted: the
// compaction in between keeps the tombstone. Where nothing is below, it goes.
TEST_F(PickTest, TombstoneStaysUntilNothingOlderIsBelow) {
  CompactionInputs inputs;
  inputs.upper = {Table(5, {DeleteEntry("a", 50), DeleteEntry("k", 51)})};
  inputs.lower = {Table(4, {PutEntry("k", 40, "mid")})};
  v_.files[3] = {Table(1, {PutEntry("k", 1, "old")})};
  CompactionResult result;
  ASSERT_OK(Run(env_.get(), inputs, 1 << 20, &result, v_));
  ASSERT_EQ(result.outputs.size(), 1u);
  EXPECT_EQ(result.outputs[0].num_entries, 1u);  // k@51; a had none below
  EXPECT_EQ(result.outputs[0].smallest,
            MakeInternalKey("k", 51, kTypeDeletion));

  std::shared_ptr<TableFile> tombstone;
  ASSERT_OK(TableFile::Open(env_.get(), kDb, *topts_, resources_,
                            result.outputs[0], &tombstone));
  inputs.level = 2;
  inputs.upper = {tombstone};
  inputs.lower = v_.files[3];
  ASSERT_OK(Run(env_.get(), inputs, 1 << 20, &result, v_));
  EXPECT_TRUE(result.outputs.empty());
  EXPECT_EQ(result.stats.entries_dropped, 2u);
}

// Of a level below 0 the inputs are read as one sorted sequence.
TEST_F(PickTest, MergesSeveralTablesOfALowerLevel) {
  CompactionInputs inputs;
  inputs.level = 1;
  inputs.upper = {Table(5, {PutEntry("a", 50, "new"), PutEntry("c", 51, "c")}),
                  Table(6, {PutEntry("d", 52, "d")})};
  inputs.lower = {Table(4, {PutEntry("a", 1, "old"), PutEntry("b", 2, "b")})};
  CompactionResult result;
  ASSERT_OK(Run(env_.get(), inputs, 1 << 20, &result));
  EXPECT_EQ(ReadOutputs(result),
            (std::map<std::string, std::string>{
                {"a", "new"}, {"b", "b"}, {"c", "c"}, {"d", "d"}}));
}

// Where a read is a request, a compaction reads each table in windows, not
// block by block, from Level 0 and from the levels below.
TEST_F(PickTest, ReadsTablesInWindowsInAnObjectStore) {
  test::FaultInjectionEnv counting(env_.get());
  const ReadResources resources(Options(), &counting);
  const auto open = [&](uint64_t number, int first) {
    std::vector<test::InternalEntry> in;
    for (int i = 0; i < 100; ++i) {
      in.push_back(
          PutEntry(test::NumberKey(first + i), number, std::string(1000, 'v')));
    }
    const FileMetaData meta =
        test::BuildInternalTable(env_.get(), kDb, *topts_, number, in);
    std::shared_ptr<TableFile> f;
    EXPECT_OK(TableFile::Open(&counting, kDb, *topts_, resources, meta, &f));
    return f;
  };
  for (const size_t readahead : {size_t{0}, size_t{1} << 20}) {
    topts_->readahead_size = readahead;
    const uint64_t base = readahead == 0 ? 1 : 11;
    for (const int level : {0, 1}) {
      CompactionInputs inputs;
      inputs.level = level;
      const uint64_t n = base + 3 * static_cast<uint64_t>(level);
      inputs.upper = {open(n, 0), open(n + 1, 200)};
      inputs.lower = {open(n + 2, 100)};
      counting.ResetCounters();
      CompactionResult result;
      ASSERT_OK(Run(env_.get(), inputs, 1 << 20, &result));
      EXPECT_EQ(result.stats.entries_in, 300u);
      if (readahead == 0) {
        EXPECT_GT(counting.random_reads(), 50u);  // a block has five entries
      } else {
        EXPECT_EQ(counting.random_reads(), 3u);
      }
    }
  }
}

// All sources together stay within the budget, two windows each.
TEST_F(PickTest, WindowsShareTheBudget) {
  EXPECT_EQ(CompactionWindow(2), kMaxCompactionWindow);
  EXPECT_EQ(CompactionWindow(4), kMaxCompactionWindow);
  EXPECT_EQ(CompactionWindow(16), kCompactionReadBudget / 32);
  EXPECT_EQ(CompactionWindow(1000), kMinCompactionWindow);
}

TEST_F(CompactionTest, MergesLevelsKeepingTheNewestValues) {
  CompactionInputs inputs;
  inputs.upper = {
      Table(5, {PutEntry("a", 50, "a-new"), DeleteEntry("b", 51)}),
      Table(4, {PutEntry("a", 40, "a-mid"), PutEntry("c", 41, "c-new")})};
  inputs.lower = {
      Table(1, {PutEntry("a", 1, "a-old"), PutEntry("b", 2, "b-old"),
                PutEntry("c", 3, "c-old"), PutEntry("d", 4, "d-old")})};
  CompactionResult result;
  ASSERT_OK(Run(env_.get(), inputs, 1 << 20, &result));
  ASSERT_EQ(result.outputs.size(), 1u);
  EXPECT_EQ(ReadOutputs(result),
            (std::map<std::string, std::string>{
                {"a", "a-new"}, {"c", "c-new"}, {"d", "d-old"}}));
  EXPECT_EQ(result.stats.entries_in, 8u);
  EXPECT_EQ(result.stats.entries_dropped, 5u);  // a@40, a@1, b@51, b@2, c@3
  EXPECT_EQ(result.outputs[0].num_entries, 3u);
  // Inputs are untouched: deleting them is the caller's job.
  EXPECT_TRUE(env_->FileExists(TableFileName(kDb, FileNumber(5))));
}

TEST_F(CompactionTest, SplitsOutputsAtTheTargetSize) {
  std::vector<test::InternalEntry> l0, l1;
  std::map<std::string, std::string> expected;
  for (int i = 0; i < 400; ++i) {
    const std::string key = test::NumberKey(i);
    l1.push_back(PutEntry(key, 1, std::string(50, 'o')));
    if (i % 3 == 0) {
      l0.push_back(PutEntry(key, 2, std::string(50, 'n')));
    }
    if (i % 7 == 0) {
      l0.push_back(DeleteEntry(key, 3));
    }
  }
  for (int i = 0; i < 400; ++i) {
    if (i % 7 != 0) {
      expected[test::NumberKey(i)] = std::string(50, i % 3 == 0 ? 'n' : 'o');
    }
  }
  CompactionInputs inputs;
  inputs.upper = {Table(3, l0)};
  inputs.lower = {Table(2, l1)};
  CompactionResult result;
  ASSERT_OK(Run(env_.get(), inputs, 4096, &result));
  EXPECT_GT(result.outputs.size(), 3u);
  for (const auto& meta : result.outputs) {
    EXPECT_LT(meta.file_size, 4096u + 4096u);  // cut near the target
  }
  EXPECT_EQ(ReadOutputs(result), expected);
}

// An output is closed as soon as its size reaches the target, so a target
// of 0 gives every entry a file of its own.
TEST_F(CompactionTest, ZeroTargetSizeGivesOneEntryPerOutput) {
  CompactionInputs inputs;
  inputs.upper = {Table(3, {PutEntry("a", 3, "v"), PutEntry("b", 3, "v"),
                            PutEntry("c", 3, "v")})};
  CompactionResult result;
  ASSERT_OK(Run(env_.get(), inputs, 0, &result));
  ASSERT_EQ(result.outputs.size(), 3u);
  for (const auto& meta : result.outputs) {
    EXPECT_EQ(meta.num_entries, 1u);
  }
}

TEST_F(CompactionTest, OnlyTombstonesWriteNoFile) {
  CompactionInputs inputs;
  inputs.upper = {Table(3, {DeleteEntry("a", 5), DeleteEntry("b", 6)})};
  inputs.lower = {Table(2, {PutEntry("a", 1, "v"), PutEntry("b", 1, "v")})};
  const auto before = test::ListDir(env_.get(), kDb);
  CompactionResult result;
  ASSERT_OK(Run(env_.get(), inputs, 1 << 20, &result));
  EXPECT_TRUE(result.outputs.empty());
  EXPECT_EQ(result.stats.entries_dropped, 4u);
  EXPECT_EQ(test::ListDir(env_.get(), kDb), before);
}

// Fail each file-system call of a compaction with several outputs in turn:
// the compaction returns the error and leaves no output or temporary file.
TEST_F(CompactionTest, EveryFailedCallLeavesNoOutput) {
  std::vector<test::InternalEntry> l0, l1;
  for (int i = 0; i < 300; ++i) {
    l1.push_back(PutEntry(test::NumberKey(i), 1, std::string(40, 'x')));
    if (i % 2 == 0) {
      l0.push_back(PutEntry(test::NumberKey(i), 2, std::string(40, 'y')));
    }
  }
  CompactionInputs inputs;
  inputs.upper = {Table(3, l0)};
  inputs.lower = {Table(2, l1)};
  const auto before = test::ListDir(env_.get(), kDb);

  test::FaultInjectionEnv faulty(env_.get());
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 2000u);
    faulty.FailNthCall(k);
    CompactionResult result;
    const Status s = Run(&faulty, inputs, 1024, &result);
    const bool injected = faulty.fault_injected();
    faulty.ClearFaults();
    if (!injected) {
      ASSERT_OK(s);
      EXPECT_GE(result.outputs.size(), 3u);
      EXPECT_EQ(ReadOutputs(result).size(), 300u);
      break;
    }
    EXPECT_FALSE(s.ok()) << "call " << k;
    EXPECT_TRUE(result.outputs.empty()) << "call " << k;
    EXPECT_EQ(test::ListDir(env_.get(), kDb), before) << "call " << k;
  }
  EXPECT_GT(k, 20u);
}

TEST_F(CompactionTest, InputCorruptionFailsTheCompaction) {
  // A Level-1 input of two data blocks, the second of them damaged (Open reads
  // only the index, the filter and the footer, so it succeeds).
  const std::string block_size_value(topts_->block_size, 'w');
  const FileMetaData meta = test::BuildInternalTable(
      env_.get(), kDb, *topts_, 2,
      {PutEntry("b", 1, block_size_value), PutEntry("c", 1, block_size_value)});
  const std::string fname = TableFileName(kDb, FileNumber(2));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), fname, &contents));
  contents[topts_->block_size * 3 / 2] ^= 0x01;
  ASSERT_OK(WriteStringToFile(env_.get(), contents, fname, false));
  std::shared_ptr<TableFile> damaged;
  ASSERT_OK(
      TableFile::Open(env_.get(), kDb, *topts_, resources_, meta, &damaged));

  CompactionInputs inputs;
  inputs.upper = {Table(3, {PutEntry("a", 2, std::string(100, 'v'))})};
  inputs.lower = {damaged};
  const auto before = test::ListDir(env_.get(), kDb);

  // The output that was begun is given up, not published and then deleted: a
  // rename would fail with another error.
  test::FaultInjectionEnv no_rename(env_.get());
  no_rename.SetFailing(test::FaultOp::kRename, true);
  CompactionResult result;
  const Status s = Run(&no_rename, inputs, 1 << 20, &result);
  EXPECT_CORRUPTION(s);
  EXPECT_TRUE(result.outputs.empty());
  EXPECT_EQ(test::ListDir(env_.get(), kDb), before);
}

}  // namespace
}  // namespace lsm
