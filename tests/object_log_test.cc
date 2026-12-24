// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The logs of a diskless database (db/object_log.h): the keys of manifest
// and WAL objects, their formats, and the conditional write that tells a
// writer whether it won.
#include "db/object_log.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "db/version_edit.h"
#include "fault_object_store.h"
#include "lsm/object_store.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"
#include "wal/log_format.h"

namespace lsm {
namespace {

using test::FaultInjectionObjectStore;
using test::ObjectOp;

const WriterTag kWriter{7, std::string(kWriterIdSize, 'w')};

std::string SomeLog() {
  std::string log = EmptyLog();
  wal::EncodeRecord(wal::RecordType::kPut, "key", "value", &log);
  return log;
}

// ------------------------------------------------------------------- Keys

TEST(ObjectLogTest, KeysSortInNumericOrder) {
  EXPECT_EQ(ManifestObjectKey("p/", 42), "p/manifest/00000000000000000042");
  EXPECT_EQ(WalObjectKey("", 1337), "wal/00000000000000001337");
  EXPECT_EQ(WalObjectKey("p/", UINT64_MAX), "p/wal/18446744073709551615");
  EXPECT_LT(WalObjectKey("p/", 9), WalObjectKey("p/", 10));
}

TEST(ObjectLogTest, OnlyTheKeysOfADirectoryParse) {
  const std::string dir = WalObjectDir("p/");
  uint64_t number = 0;
  ASSERT_TRUE(ParseLogObjectKey(WalObjectKey("p/", 1337), dir, &number));
  EXPECT_EQ(number, 1337u);
  ASSERT_TRUE(ParseLogObjectKey(WalObjectKey("p/", UINT64_MAX), dir, &number));
  EXPECT_EQ(number, UINT64_MAX);
  for (const std::string& key : {
           std::string("p/wal/42"),                     // too short
           std::string("p/wal/000000000000000000042"),  // too long
           std::string("p/wal/0000000000000000004x"),   // not a digit
           std::string("p/wal/18446744073709551616"),   // above UINT64_MAX
           std::string("p/wal/99999999999999999999"),
           ManifestObjectKey("p/", 42),  // another directory
           WalObjectKey("q/", 42),
       }) {
    EXPECT_FALSE(ParseLogObjectKey(key, dir, &number)) << key;
  }
}

// -------------------------------------------------------------- Manifests

TEST(ObjectLogTest, ManifestObjectRoundTrips) {
  VersionEdit snapshot;
  snapshot.comparator_name = "lsm.BytewiseComparator";
  snapshot.writer = kWriter;
  snapshot.wal_start = 5;
  snapshot.next_file_number = FileNumber(9);
  VersionEdit decoded;
  ASSERT_OK(DecodeManifestObject(EncodeManifestObject(snapshot), &decoded));
  std::string a;
  std::string b;
  snapshot.EncodeTo(&a);
  decoded.EncodeTo(&b);
  EXPECT_EQ(a, b);
}

TEST(ObjectLogTest, ManifestObjectMustHoldOneWholeEdit) {
  VersionEdit snapshot;
  snapshot.wal_start = 5;
  std::string edit;
  snapshot.EncodeTo(&edit);
  const std::string good = EncodeManifestObject(snapshot);
  VersionEdit decoded;

  for (size_t n = 0; n < good.size(); ++n) {  // every prefix
    EXPECT_CORRUPTION(DecodeManifestObject(good.substr(0, n), &decoded)) << n;
  }
  for (size_t i = 0; i < good.size(); ++i) {  // every changed byte
    std::string bad = good;
    bad[i] ^= 0x01;
    EXPECT_FALSE(DecodeManifestObject(bad, &decoded).ok()) << i;
  }
  std::string two = good;
  wal::EncodeRecord(wal::RecordType::kPut, {}, edit, &two);
  EXPECT_CORRUPTION(DecodeManifestObject(two, &decoded));

  std::string with_key = EmptyLog();
  wal::EncodeRecord(wal::RecordType::kPut, "k", edit, &with_key);
  EXPECT_CORRUPTION(DecodeManifestObject(with_key, &decoded));

  std::string not_an_edit = EmptyLog();
  wal::EncodeRecord(wal::RecordType::kPut, {}, "\xff", &not_an_edit);
  EXPECT_CORRUPTION(DecodeManifestObject(not_an_edit, &decoded));

  EXPECT_CORRUPTION(DecodeManifestObject(good + "x", &decoded));
}

// ------------------------------------------------------------ WAL objects

TEST(ObjectLogTest, WalObjectRoundTrips) {
  const std::string log = SomeLog();
  const std::string data = EncodeWalObject(kWriter, log);
  EXPECT_EQ(data.size(), kWalObjectHeaderSize + log.size());
  EXPECT_EQ(data.substr(0, 4), "LSMW");
  WalObject object;
  ASSERT_OK(DecodeWalObject(data, &object));
  EXPECT_EQ(object.writer, kWriter);
  EXPECT_EQ(object.log, log);

  const std::string fence = EncodeWalObject(kWriter, EmptyLog());
  ASSERT_OK(DecodeWalObject(fence, &object));  // object.log points into it
  EXPECT_EQ(object.log, EmptyLog());
}

TEST(ObjectLogTest, KnownAnswerForTheWalObjectHeader) {
  const std::string data = EncodeWalObject(kWriter, "");
  std::string expected = "LSMW";
  PutFixed32(&expected, 1);
  PutFixed64(&expected, 7);
  expected += std::string(kWriterIdSize, 'w');
  PutFixed32(&expected, crc32::Value(expected.data(), expected.size()));
  EXPECT_EQ(data, expected);
}

TEST(ObjectLogTest, DamagedWalObjectHeaderIsCorruption) {
  const std::string good = EncodeWalObject(kWriter, SomeLog());
  WalObject object;
  for (size_t n = 0; n < kWalObjectHeaderSize; ++n) {
    EXPECT_CORRUPTION(DecodeWalObject(good.substr(0, n), &object)) << n;
  }
  for (size_t i = 0; i < kWalObjectHeaderSize; ++i) {
    std::string bad = good;
    bad[i] ^= 0x01;
    EXPECT_CORRUPTION(DecodeWalObject(bad, &object)) << i;
  }
}

TEST(ObjectLogTest, WalObjectOfANewerVersionIsNotSupported) {
  std::string data = EncodeWalObject(kWriter, "");
  EncodeFixed32(data.data() + 4, 2);
  EncodeFixed32(data.data() + kWalObjectHeaderSize - 4,
                crc32::Value(data.data(), kWalObjectHeaderSize - 4));
  WalObject object;
  EXPECT_NOT_SUPPORTED(DecodeWalObject(data, &object));
}

TEST(ObjectLogTest, WalObjectOfEpochZeroIsCorruption) {
  const WriterTag zero{0, std::string(kWriterIdSize, 'w')};
  WalObject object;
  EXPECT_CORRUPTION(DecodeWalObject(EncodeWalObject(zero, ""), &object));
}

// --------------------------------------------------------- Conditional write

class CreateObjectTest : public ::testing::Test {
 protected:
  CreateObjectTest() : store_(NewMemObjectStore()), faults_(store_.get()) {}

  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore faults_;
};

TEST_F(CreateObjectTest, WritesANewObject) {
  ASSERT_OK(CreateObject(faults_, "k", "data", nullptr));
  std::string data;
  ASSERT_OK(store_->Get("k", &data));
  EXPECT_EQ(data, "data");
}

TEST_F(CreateObjectTest, SameBytesAgainAreOk) {
  ASSERT_OK(CreateObject(faults_, "k", "data", nullptr));
  EXPECT_OK(CreateObject(faults_, "k", "data", nullptr));
}

TEST_F(CreateObjectTest, OtherBytesAreAlreadyExistsAndReturned) {
  ASSERT_OK(store_->Put("k", "theirs"));
  std::string existing;
  EXPECT_ALREADY_EXISTS(CreateObject(faults_, "k", "mine", &existing));
  EXPECT_EQ(existing, "theirs");
  EXPECT_ALREADY_EXISTS(CreateObject(faults_, "k", "mine", nullptr));
}

TEST_F(CreateObjectTest, LostAnswerIsFoundOut) {
  faults_.SetLoseAnswers(true);
  faults_.FailNthCall(1);  // the write takes effect, its answer is lost
  EXPECT_OK(CreateObject(faults_, "k", "data", nullptr));
  EXPECT_TRUE(faults_.fault_injected());
  EXPECT_EQ(faults_.requests(ObjectOp::kRead), 1u);
}

TEST_F(CreateObjectTest, FailedWriteIsAnError) {
  faults_.FailNthCall(1);  // the write takes no effect
  EXPECT_IO_ERROR(CreateObject(faults_, "k", "data", nullptr));
  std::string data;
  EXPECT_NOT_FOUND(store_->Get("k", &data));
}

TEST_F(CreateObjectTest, FailedWriteAndFailedReadIsAnError) {
  faults_.SetLoseAnswers(true);
  faults_.SetFailing(ObjectOp::kWrite, true);
  faults_.SetFailing(ObjectOp::kRead, true);
  EXPECT_IO_ERROR(CreateObject(faults_, "k", "data", nullptr));
}

// ------------------------------------------------------------ Listing

TEST(ObjectLogTest, ListingSkipsOtherKeysAndStartsAfter) {
  auto store = NewMemObjectStore();
  for (const uint64_t n : {3u, 1u, 12u, 2u}) {
    ASSERT_OK(store->Put(ManifestObjectKey("p/", n), "m"));
  }
  ASSERT_OK(store->Put("p/manifest/junk", "x"));
  ASSERT_OK(store->Put(WalObjectKey("p/", 5), "w"));
  ASSERT_OK(store->Put(ManifestObjectKey("q/", 7), "m"));
  std::vector<uint64_t> numbers;
  ASSERT_OK(ListLogObjects(*store, ManifestObjectDir("p/"), 0, &numbers));
  EXPECT_EQ(numbers, (std::vector<uint64_t>{1, 2, 3, 12}));
  ASSERT_OK(ListLogObjects(*store, ManifestObjectDir("p/"), 2, &numbers));
  EXPECT_EQ(numbers, (std::vector<uint64_t>{3, 12}));
  ASSERT_OK(ListLogObjects(*store, ManifestObjectDir("p/"), 12, &numbers));
  EXPECT_TRUE(numbers.empty());
}

TEST(ObjectLogTest, NewerManifestMeansFenced) {
  auto store = NewMemObjectStore();
  ASSERT_OK(store->Put(ManifestObjectKey("p/", 4), "m"));
  EXPECT_OK(CheckNoNewerManifest(*store, "p/", 4));
  EXPECT_OK(CheckNoNewerManifest(*store, "p/", 5));
  EXPECT_FENCED(CheckNoNewerManifest(*store, "p/", 3));
}

// The listing starts after the number instead of dropping the ones before
// it: a store returns, and bills, up to 1000 keys a request.
TEST(ObjectLogTest, ListingAsksOnlyForTheNumbersAfter) {
  class Recorder final : public test::ForwardingObjectStore {
   public:
    using ForwardingObjectStore::ForwardingObjectStore;
    Status List(const std::string& prefix, const std::string& start_after,
                std::vector<ObjectInfo>* result) override {
      start_after_ = start_after;
      return ForwardingObjectStore::List(prefix, start_after, result);
    }
    std::string start_after_;
  };
  auto store = NewMemObjectStore();
  ASSERT_OK(store->Put(WalObjectKey("p/", 1), "a"));
  ASSERT_OK(store->Put(WalObjectKey("p/", 2), "bb"));
  Recorder recorder(store.get());
  std::vector<uint64_t> numbers = {9};
  std::vector<uint64_t> sizes = {9};  // replaced, not added to
  ASSERT_OK(ListLogObjects(recorder, WalObjectDir("p/"), 1, &numbers, &sizes));
  EXPECT_EQ(recorder.start_after_, WalObjectKey("p/", 1));
  EXPECT_EQ(numbers, std::vector<uint64_t>{2});
  EXPECT_EQ(sizes, std::vector<uint64_t>{2});
}

// The checksum of the header fits, so only the magic tells.
TEST(ObjectLogTest, WalObjectWithAnotherMagicIsCorruption) {
  std::string header = EncodeWalObject(kWriter, "")
                           .substr(0, kWalObjectHeaderSize - sizeof(uint32_t));
  header[0] = 'X';
  PutFixed32(&header, crc32::Value(header.data(), header.size()));
  WalObject object;
  EXPECT_CORRUPTION(DecodeWalObject(header + SomeLog(), &object));
}

TEST(ObjectLogTest, StringFileSkipsToItsEndAtMost) {
  auto file = NewStringSequentialFile("0123456789");
  std::string_view result;
  char scratch[4];
  ASSERT_OK(file->Skip(3));
  ASSERT_OK(file->Read(2, &result, scratch));
  EXPECT_EQ(result, "34");
  ASSERT_OK(file->Skip(100));
  ASSERT_OK(file->Read(2, &result, scratch));
  EXPECT_EQ(result, "");
}

}  // namespace
}  // namespace lsm
