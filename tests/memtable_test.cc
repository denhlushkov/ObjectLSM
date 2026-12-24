// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for the MemTable (design doc, 2.1.2).
#include "memtable/memtable.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "format/dbformat.h"
#include "test_util.h"

namespace lsm {
namespace {

// The three answers of a lookup, as one comparable value.
struct Answer {
  LookupResult result;
  std::string value;
  bool operator==(const Answer&) const = default;
};
std::ostream& operator<<(std::ostream& os, const Answer& a) {
  switch (a.result) {
    case LookupResult::kFound:
      return os << "Found(" << a.value << ")";
    case LookupResult::kDeleted:
      return os << "Deleted";
    case LookupResult::kNotPresent:
      return os << "NotPresent";
  }
  return os;
}
Answer Found(std::string v) { return {LookupResult::kFound, std::move(v)}; }
const Answer kDeleted{LookupResult::kDeleted, ""};
const Answer kNotPresent{LookupResult::kNotPresent, ""};

class MemTableTest : public ::testing::Test {
 protected:
  MemTableTest() : icmp_(BytewiseComparator()), mem_(MemTable::Create(icmp_)) {}

  Answer Get(std::string_view key, SequenceNumber seq = kMaxSequenceNumber) {
    std::string value;
    const LookupResult r = mem_->Get(LookupKey(key, seq), &value);
    return {r, r == LookupResult::kFound ? value : ""};
  }

  InternalKeyComparator icmp_;
  std::shared_ptr<MemTable> mem_;
};

TEST_F(MemTableTest, PutThenGetFindsTheValue) {
  EXPECT_TRUE(mem_->Empty());
  ASSERT_OK(mem_->Put(1, "apple", "red"));
  EXPECT_FALSE(mem_->Empty());
  ASSERT_OK(mem_->Put(2, "banana", "yellow"));
  EXPECT_EQ(Get("apple"), Found("red"));
  EXPECT_EQ(Get("banana"), Found("yellow"));
  EXPECT_EQ(mem_->NumEntries(), 2u);
}

TEST_F(MemTableTest, NeighbouringKeysAreNotPresent) {
  ASSERT_OK(mem_->Put(1, "apple", "red"));
  EXPECT_EQ(Get("appl"), kNotPresent);
  EXPECT_EQ(Get("apple1"), kNotPresent);
  EXPECT_EQ(Get("cherry"), kNotPresent);
}

TEST_F(MemTableTest, EmptyKeyAndValueAreSupported) {
  ASSERT_OK(mem_->Put(1, "", "empty-key"));
  ASSERT_OK(mem_->Put(2, "k", ""));
  EXPECT_EQ(Get(""), Found("empty-key"));
  EXPECT_EQ(Get("k"), Found(""));
}

// Entry lengths around the one-byte varint boundary.
TEST_F(MemTableTest, LongKeysAndValuesRoundTrip) {
  SequenceNumber seq = 1;
  for (size_t len : test::LengthsAroundVarintBoundary()) {
    const std::string key = std::string(len, 'k') + "#" + std::to_string(len);
    const std::string value(len, static_cast<char>('a' + len % 26));
    ASSERT_OK(mem_->Put(seq++, key, value));
    EXPECT_EQ(Get(key), Found(value)) << "length " << len;
  }
}

TEST_F(MemTableTest, NewerVersionShadowsOlder) {
  ASSERT_OK(mem_->Put(1, "k", "v1"));
  ASSERT_OK(mem_->Put(2, "k", "v2"));
  ASSERT_OK(mem_->Put(3, "k", "v3"));
  EXPECT_EQ(Get("k"), Found("v3"));
  EXPECT_EQ(mem_->NumEntries(), 3u);  // versions are kept, not overwritten
}

TEST_F(MemTableTest, TombstoneAnswersDeletedNotNotPresent) {
  ASSERT_OK(mem_->Put(1, "k", "v1"));
  ASSERT_OK(mem_->Delete(2, "k"));
  // kDeleted stops the read path; older data must not be consulted.
  EXPECT_EQ(Get("k"), kDeleted);
}

TEST_F(MemTableTest, PutAfterDeleteIsFound) {
  ASSERT_OK(mem_->Delete(1, "k"));
  ASSERT_OK(mem_->Put(2, "k", "v2"));
  EXPECT_EQ(Get("k"), Found("v2"));
}

TEST_F(MemTableTest, LookupAtOlderSequenceSeesOlderVersion) {
  ASSERT_OK(mem_->Put(10, "k", "v10"));
  ASSERT_OK(mem_->Delete(20, "k"));
  ASSERT_OK(mem_->Put(30, "k", "v30"));
  EXPECT_EQ(Get("k", 5), kNotPresent);
  EXPECT_EQ(Get("k", 10), Found("v10"));
  EXPECT_EQ(Get("k", 19), Found("v10"));
  EXPECT_EQ(Get("k", 20), kDeleted);
  EXPECT_EQ(Get("k", 29), kDeleted);
  EXPECT_EQ(Get("k", 30), Found("v30"));
}

// A value is reused across lookups: a later lookup must overwrite it.
TEST_F(MemTableTest, ReusedValueBufferIsOverwritten) {
  ASSERT_OK(mem_->Put(1, "a", "long-value"));
  ASSERT_OK(mem_->Put(2, "b", "s"));
  std::string value;
  ASSERT_EQ(mem_->Get(LookupKey("a", 9), &value), LookupResult::kFound);
  ASSERT_EQ(mem_->Get(LookupKey("b", 9), &value), LookupResult::kFound);
  EXPECT_EQ(value, "s");
}

class MemTableIteratorTest : public MemTableTest {
 protected:
  void SetUp() override {
    ASSERT_OK(mem_->Put(1, "b", "b1"));
    ASSERT_OK(mem_->Put(2, "a", "a2"));
    ASSERT_OK(mem_->Put(3, "b", "b3"));
    ASSERT_OK(mem_->Delete(4, "c"));
  }
};

TEST_F(MemTableIteratorTest, ForwardYieldsInternalKeyOrder) {
  struct Expected {
    std::string user_key;
    SequenceNumber seq;
    ValueType type;
    std::string value;
  };
  const std::vector<Expected> expected = {
      {"a", 2, kTypeValue, "a2"},
      {"b", 3, kTypeValue, "b3"},  // newest version of "b" first
      {"b", 1, kTypeValue, "b1"},
      {"c", 4, kTypeDeletion, ""},
  };
  auto iter = mem_->NewIterator();
  iter->SeekToFirst();
  for (const auto& e : expected) {
    ASSERT_TRUE(iter->Valid());
    ParsedInternalKey parsed;
    ASSERT_TRUE(ParseInternalKey(iter->key(), &parsed));
    EXPECT_EQ(parsed.user_key, e.user_key);
    EXPECT_EQ(parsed.sequence, e.seq);
    EXPECT_EQ(parsed.type, e.type);
    EXPECT_EQ(iter->value(), e.value);
    iter->Next();
  }
  EXPECT_FALSE(iter->Valid());
}

TEST_F(MemTableIteratorTest, BackwardYieldsReverseOrder) {
  auto iter = mem_->NewIterator();
  std::vector<std::string> values;
  for (iter->SeekToLast(); iter->Valid(); iter->Prev()) {
    values.emplace_back(iter->value());
  }
  EXPECT_EQ(values, (std::vector<std::string>{"", "b1", "b3", "a2"}));
}

TEST_F(MemTableIteratorTest, SeekFindsNewestVersionOfKey) {
  auto iter = mem_->NewIterator();
  iter->Seek(MakeInternalKey("b", kMaxSequenceNumber, kValueTypeForSeek));
  ASSERT_TRUE(iter->Valid());
  EXPECT_EQ(iter->value(), "b3");
}

TEST_F(MemTableIteratorTest, SeekForPrevFindsLastSmallerOrEqual) {
  auto iter = mem_->NewIterator();
  iter->SeekForPrev(MakeInternalKey("bb", 1, kTypeValue));
  ASSERT_TRUE(iter->Valid());
  EXPECT_EQ(iter->value(), "b1");
}

// The iterator encodes every seek target into one reused buffer.
TEST_F(MemTableIteratorTest, EachSeekUsesOnlyItsOwnTarget) {
  auto iter = mem_->NewIterator();
  iter->Seek(MakeInternalKey("c", kMaxSequenceNumber, kValueTypeForSeek));
  ASSERT_TRUE(iter->Valid());
  iter->Seek(MakeInternalKey("a", kMaxSequenceNumber, kValueTypeForSeek));
  ASSERT_TRUE(iter->Valid());
  EXPECT_EQ(iter->value(), "a2");
  iter->SeekForPrev(MakeInternalKey("b", 2, kTypeValue));  // after b@3
  ASSERT_TRUE(iter->Valid());
  EXPECT_EQ(iter->value(), "b3");
}

TEST_F(MemTableTest, IteratorKeepsMemTableAlive) {
  ASSERT_OK(mem_->Put(1, "k", "v"));
  auto iter = mem_->NewIterator();
  mem_.reset();  // drop the only external reference
  iter->SeekToFirst();
  ASSERT_TRUE(iter->Valid());
  EXPECT_EQ(iter->value(), "v");
}

TEST_F(MemTableTest, MemoryUsageDrivesFlushPolicy) {
  constexpr size_t kWriteBuffer = 64 * 1024;
  EXPECT_FALSE(mem_->ShouldFlush(kWriteBuffer));
  SequenceNumber seq = 1;
  const std::string value(100, 'v');
  while (!mem_->ShouldFlush(kWriteBuffer)) {
    ASSERT_OK(mem_->Put(seq, test::NumberKey(seq), value));
    ++seq;
    ASSERT_LT(seq, 10000u) << "memory usage does not grow";
  }
  // ~120 bytes per entry: the threshold is reached after a bounded number
  // of writes, not before the buffer could hold them.
  EXPECT_GT(seq, kWriteBuffer / 200);
  EXPECT_GE(mem_->ApproximateMemoryUsage(), kWriteBuffer);
}

// The smallest write buffer holds several entries: it is compared with the
// memory of the entries, not with the 4 KiB block that the arena allocates.
TEST_F(MemTableTest, SmallestWriteBufferHoldsSeveralEntries) {
  EXPECT_FALSE(mem_->ShouldFlush(kMinWriteBufferSize));
  SequenceNumber seq = 0;
  while (!mem_->ShouldFlush(kMinWriteBufferSize)) {
    ++seq;
    ASSERT_OK(mem_->Put(seq, test::NumberKey(seq), "value"));
  }
  EXPECT_GE(seq, 5u);
  EXPECT_LE(seq, 50u);
}

TEST_F(MemTableTest, FlushIsDueExactlyAtTheWriteBufferSize) {
  ASSERT_OK(mem_->Put(1, "k", "v"));
  const size_t usage = mem_->ApproximateMemoryUsage();
  EXPECT_TRUE(mem_->ShouldFlush(usage));
  EXPECT_FALSE(mem_->ShouldFlush(usage + 1));
}

// ----------------------------------------------------- argument checking

TEST_F(MemTableTest, ImmutableTableRejectsWrites) {
  ASSERT_OK(mem_->Put(1, "k", "v"));
  mem_->MarkImmutable();
  EXPECT_TRUE(mem_->IsImmutable());
  EXPECT_INVALID_ARGUMENT(mem_->Put(2, "k2", "v2"));
  EXPECT_EQ(Get("k"), Found("v"));  // reads still work
  EXPECT_EQ(Get("k2"), kNotPresent);
}

TEST_F(MemTableTest, DuplicateEntryIsRejected) {
  ASSERT_OK(mem_->Put(5, "k", "first"));
  EXPECT_INVALID_ARGUMENT(mem_->Put(5, "k", "second"));
  EXPECT_EQ(Get("k"), Found("first"));
  EXPECT_EQ(mem_->NumEntries(), 1u);
}

TEST_F(MemTableTest, SameSequenceWithOtherTypeIsAccepted) {
  // The tag (sequence and type) differs, so the entries differ.
  ASSERT_OK(mem_->Put(5, "k", "v"));
  ASSERT_OK(mem_->Delete(5, "k"));
  EXPECT_EQ(mem_->NumEntries(), 2u);
}

TEST_F(MemTableTest, UnknownTypeIsRejected) {
  EXPECT_INVALID_ARGUMENT(mem_->Add(1, static_cast<ValueType>(7), "k", "v"));
  EXPECT_TRUE(mem_->Empty());
}

TEST_F(MemTableTest, DeletionWithValueIsRejected) {
  EXPECT_INVALID_ARGUMENT(mem_->Add(1, kTypeDeletion, "k", "v"));
}

TEST_F(MemTableTest, SequenceZeroIsRejected) {
  EXPECT_INVALID_ARGUMENT(mem_->Put(0, "k", "v"));
}

TEST_F(MemTableTest, LargestSequenceIsAcceptedAndReadBack) {
  ASSERT_OK(mem_->Put(kMaxSequenceNumber, "k", "v"));
  auto iter = mem_->NewIterator();
  iter->SeekToFirst();
  ASSERT_TRUE(iter->Valid());
  ParsedInternalKey parsed;
  ASSERT_TRUE(ParseInternalKey(iter->key(), &parsed));
  EXPECT_EQ(parsed.sequence, kMaxSequenceNumber);
}

TEST_F(MemTableTest, SequenceAbove56BitsIsRejected) {
  EXPECT_INVALID_ARGUMENT(mem_->Put(kMaxSequenceNumber + 1, "k", "v"));
}

TEST_F(MemTableTest, KeyAtLimitIsAcceptedAboveIsRejected) {
  ASSERT_OK(mem_->Put(1, std::string(kMaxKeySize, 'k'), "v"));
  EXPECT_INVALID_ARGUMENT(mem_->Put(2, std::string(kMaxKeySize + 1, 'k'), "v"));
}

TEST_F(MemTableTest, OversizedValueAloneIsRejected) {
  const std::string huge(kMaxValueSize + 1, 'v');
  EXPECT_INVALID_ARGUMENT(mem_->Put(1, "k", huge));
  EXPECT_TRUE(mem_->Empty());
}

TEST_F(MemTableTest, ValueAtLimitIsAccepted) {
  ASSERT_OK(mem_->Put(1, "k", std::string(kMaxValueSize, 'v')));
  std::string value;
  ASSERT_EQ(mem_->Get(LookupKey("k", 1), &value), LookupResult::kFound);
  EXPECT_EQ(value.size(), kMaxValueSize);
}

// ------------------------------------------- D-01 at MemTable level

// A model of versions: for each key, its history of (sequence, value or
// tombstone). Answers a lookup at any snapshot.
class VersionModel {
 public:
  void Put(SequenceNumber s, const std::string& k, const std::string& v) {
    history_[k].push_back({s, true, v});
  }
  void Delete(SequenceNumber s, const std::string& k) {
    history_[k].push_back({s, false, ""});
  }
  Answer Get(const std::string& k, SequenceNumber snapshot) const {
    auto it = history_.find(k);
    if (it == history_.end()) {
      return kNotPresent;
    }
    for (auto v = it->second.rbegin(); v != it->second.rend(); ++v) {
      if (v->seq <= snapshot) {
        return v->is_value ? Found(v->value) : kDeleted;
      }
    }
    return kNotPresent;
  }

 private:
  struct Version {
    SequenceNumber seq;
    bool is_value;
    std::string value;
  };
  std::map<std::string, std::vector<Version>> history_;
};

// Every operation is followed by a lookup of its key at the newest sequence,
// and by a lookup of a random key at a random older snapshot.
TEST_F(MemTableTest, RandomOperationsMatchVersionModelAfterEveryOp) {
  Random rnd(2024);
  VersionModel model;
  for (SequenceNumber seq = 1; seq <= 20000; ++seq) {
    const std::string key = "k" + std::to_string(rnd.Uniform(300));
    if (rnd.OneIn(4)) {
      ASSERT_OK(mem_->Delete(seq, key));
      model.Delete(seq, key);
    } else {
      const std::string value = test::RandomString(&rnd, rnd.Uniform(40));
      ASSERT_OK(mem_->Put(seq, key, value));
      model.Put(seq, key, value);
    }
    ASSERT_EQ(Get(key, seq), model.Get(key, seq)) << key << " @" << seq;
    const std::string probe = "k" + std::to_string(rnd.Uniform(320));
    const SequenceNumber snapshot = rnd.Uniform(seq + 1);
    ASSERT_EQ(Get(probe, snapshot), model.Get(probe, snapshot))
        << probe << " @" << snapshot;
  }
}

}  // namespace
}  // namespace lsm
