// K-way merge, the compaction filter (newest version only, tombstones
// dropped at the last level), picking the inputs, and running a compaction
// with every file-system call failing in turn.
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

// At the last level a newest tombstone hides nothing any more: it goes too,
// with every older version of its key.
TEST_F(CompactionIteratorTest, NewestTombstoneDropsTheWholeKey) {
  EXPECT_EQ(Kept({DeleteEntry("a", 7), PutEntry("a", 5, "a5"),
                  PutEntry("b", 2, "b2"), DeleteEntry("c", 3)}),
            (std::vector<std::string>{"b@2=b2"}));
  EXPECT_EQ(stats_.entries_dropped, 3u);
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

  Status Run(Env* env, const CompactionInputs& inputs, size_t target,
             CompactionResult* result) {
    return RunCompaction(
        *env, kDb, *topts_, BytewiseComparator(), inputs, target,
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

TEST_F(CompactionTest, PickWaitsForTheTriggerUnlessForced) {
  Version v;
  v.files[0] = {Table(3, {PutEntry("b", 3, "v")}),
                Table(2, {PutEntry("a", 2, "v")})};
  EXPECT_FALSE(PickCompaction(v, BytewiseComparator(), 3, false).has_value());
  const auto at_trigger = PickCompaction(v, BytewiseComparator(), 2, false);
  ASSERT_TRUE(at_trigger.has_value());
  EXPECT_EQ(at_trigger->level0.size(), 2u);
  EXPECT_EQ(at_trigger->level0[0]->meta().number,
            FileNumber(3));  // newest first
  EXPECT_TRUE(PickCompaction(v, BytewiseComparator(), 3, true).has_value());

  Version empty;
  EXPECT_FALSE(
      PickCompaction(empty, BytewiseComparator(), 2, true).has_value());
}

// Every Level-1 file that overlaps the Level-0 key range is an input, so no
// older version of a merged key stays outside the compaction.
TEST_F(CompactionTest, PickTakesExactlyTheOverlappingLevel1Files) {
  // Level 0 covers [d, k]: table 2 ends at d, 3 is inside, 4 starts at k.
  Version v;
  v.files[0] = {Table(10, {PutEntry("d", 10, "v"), PutEntry("f", 10, "v")}),
                Table(9, {PutEntry("e", 9, "v"), PutEntry("k", 9, "v")})};
  v.files[1] = {Table(1, {PutEntry("a", 1, "v"), PutEntry("c", 1, "v")}),
                Table(2, {PutEntry("c1", 1, "v"), PutEntry("d", 1, "v")}),
                Table(3, {PutEntry("g", 1, "v"), PutEntry("h", 1, "v")}),
                Table(4, {PutEntry("k", 1, "v"), PutEntry("m", 1, "v")}),
                Table(5, {PutEntry("n", 1, "v"), PutEntry("z", 1, "v")})};
  const auto inputs = PickCompaction(v, BytewiseComparator(), 2, false);
  ASSERT_TRUE(inputs.has_value());
  std::vector<uint64_t> numbers;
  for (const auto& f : inputs->level1) {
    numbers.push_back(f->meta().number.value);
  }
  EXPECT_EQ(numbers, (std::vector<uint64_t>{2, 3, 4}));
}

// The key range is the one of all Level-0 files, whichever of them has the
// smallest or the largest key.
TEST_F(CompactionTest, PickUsesTheRangeOfEveryLevel0File) {
  const auto narrow_1 = Table(10, {PutEntry("m", 10, "v")});
  const auto narrow_2 = Table(9, {PutEntry("n", 9, "v")});
  const auto wide = Table(8, {PutEntry("c", 8, "v"), PutEntry("x", 8, "v")});
  const auto low = Table(1, {PutEntry("a", 1, "v"), PutEntry("c", 1, "v")});
  const auto high = Table(2, {PutEntry("x", 1, "v"), PutEntry("z", 1, "v")});
  const std::vector<std::shared_ptr<TableFile>> orders[] = {
      {wide, narrow_1, narrow_2},
      {narrow_1, wide, narrow_2},
      {narrow_1, narrow_2, wide}};
  for (size_t i = 0; i < std::size(orders); ++i) {
    Version v;
    v.files[0] = orders[i];
    v.files[1] = {low, high};
    const auto inputs = PickCompaction(v, BytewiseComparator(), 3, false);
    ASSERT_TRUE(inputs.has_value());
    EXPECT_EQ(inputs->level1, v.files[1]) << "the wide file is number " << i;
  }
}

std::vector<uint64_t> Numbers(
    const std::vector<std::shared_ptr<TableFile>>& v) {
  std::vector<uint64_t> numbers;
  for (const auto& f : v) {
    numbers.push_back(f->meta().number.value);
  }
  return numbers;
}

// Level-0 tables that overlap nothing move into Level 1 as they are.
TEST_F(CompactionTest, TablesThatOverlapNothingMove) {
  Version v;
  v.files[0] = {Table(12, {PutEntry("x", 12, "v"), PutEntry("z", 12, "v")}),
                Table(11, {PutEntry("c", 11, "v"), PutEntry("e", 11, "v")}),
                Table(10, {PutEntry("a", 10, "v"), PutEntry("b", 10, "v")})};
  v.files[1] = {Table(1, {PutEntry("f", 1, "v"), PutEntry("g", 1, "v")})};
  auto inputs = PickCompaction(v, BytewiseComparator(), 1, true);
  ASSERT_TRUE(inputs.has_value());
  const auto moved = TakeTrivialMoves(v, BytewiseComparator(), &*inputs);
  EXPECT_EQ(Numbers(moved), (std::vector<uint64_t>{12, 11, 10}));
  EXPECT_TRUE(inputs->level0.empty());
  EXPECT_TRUE(inputs->level1.empty());
}

// A table that overlaps another Level-0 table, or a Level-1 table, is
// merged; so is one within the range of the merge, whose outputs may span
// it. Level 1 stays disjoint.
TEST_F(CompactionTest, TablesThatOverlapOrLieInTheMergeAreMerged) {
  Version v;
  v.files[0] = {
      Table(15, {PutEntry("y", 15, "v"), PutEntry("z", 15, "v")}),  // 14
      Table(14, {PutEntry("w", 14, "v"), PutEntry("y", 14, "v")}),  // 15
      Table(13, {PutEntry("m", 13, "v"), PutEntry("n", 13, "v")}),  // inside
      Table(12, {PutEntry("c", 12, "v"), PutEntry("d", 12, "v")}),  // 11
      Table(11, {PutEntry("a", 11, "v"), PutEntry("c", 11, "v")}),  // 12
      Table(10, {PutEntry("5", 10, "v"), PutEntry("7", 10, "v")}),  // Level 1
  };
  v.files[1] = {Table(1, {PutEntry("6", 1, "v"), PutEntry("8", 1, "v")})};
  // Nothing outside the merge of [a, z] and of [5, 8]: no move.
  auto inputs = PickCompaction(v, BytewiseComparator(), 1, true);
  ASSERT_TRUE(inputs.has_value());
  auto moved = TakeTrivialMoves(v, BytewiseComparator(), &*inputs);
  EXPECT_TRUE(moved.empty());
  EXPECT_EQ(Numbers(inputs->level0),
            (std::vector<uint64_t>{15, 14, 13, 12, 11, 10}));
  EXPECT_EQ(Numbers(inputs->level1), (std::vector<uint64_t>{1}));

  // Without the tables of [w, z], table 13 lies outside [5, d]: it moves.
  v.files[0].erase(v.files[0].begin(), v.files[0].begin() + 2);
  inputs = PickCompaction(v, BytewiseComparator(), 1, true);
  moved = TakeTrivialMoves(v, BytewiseComparator(), &*inputs);
  EXPECT_EQ(Numbers(moved), (std::vector<uint64_t>{13}));
  EXPECT_EQ(Numbers(inputs->level0), (std::vector<uint64_t>{12, 11, 10}));
  EXPECT_EQ(Numbers(inputs->level1), (std::vector<uint64_t>{1}));
}

TEST_F(CompactionTest, MergesLevelsKeepingTheNewestValues) {
  CompactionInputs inputs;
  inputs.level0 = {
      Table(5, {PutEntry("a", 50, "a-new"), DeleteEntry("b", 51)}),
      Table(4, {PutEntry("a", 40, "a-mid"), PutEntry("c", 41, "c-new")})};
  inputs.level1 = {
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
  inputs.level0 = {Table(3, l0)};
  inputs.level1 = {Table(2, l1)};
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
  inputs.level0 = {Table(3, {PutEntry("a", 3, "v"), PutEntry("b", 3, "v"),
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
  inputs.level0 = {Table(3, {DeleteEntry("a", 5), DeleteEntry("b", 6)})};
  inputs.level1 = {Table(2, {PutEntry("a", 1, "v"), PutEntry("b", 1, "v")})};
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
  inputs.level0 = {Table(3, l0)};
  inputs.level1 = {Table(2, l1)};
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
  inputs.level0 = {Table(3, {PutEntry("a", 2, std::string(100, 'v'))})};
  inputs.level1 = {damaged};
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
