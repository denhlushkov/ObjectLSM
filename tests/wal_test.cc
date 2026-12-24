// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for the Write-Ahead Log (design doc: 4.1, 9.2, U-05, FI-01, F-02).
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "fault_env.h"
#include "format/dbformat.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using wal::LogEnd;
using wal::Record;
using wal::RecordType;

bool SameRecord(const Record& a, const Record& b) {
  return a.type == b.type && a.key == b.key && a.value == b.value;
}

// Everything a caller of the reader can observe.
struct ReadResult {
  std::vector<Record> records;
  Status status;
  LogEnd end = LogEnd::kNotReached;
  uint64_t valid_bytes = 0;
};

// Rewrites the header CRCs of the record at `offset` after a test changed
// a header field, so that only the check of the field itself can fire.
void FixRecordCrcs(std::string* data, size_t offset) {
  char* h = data->data() + offset;
  const uint32_t key_len = DecodeFixed32(h + wal::kKeyLengthOffset);
  const uint32_t value_len = DecodeFixed32(h + wal::kValueLengthOffset);
  const size_t payload = std::min<size_t>(
      size_t{key_len} + value_len, data->size() - offset - wal::kHeaderSize);
  uint32_t crc = crc32::Value(h + wal::kTypeOffset,
                              wal::kHeaderCrcOffset - wal::kTypeOffset);
  crc = crc32::Extend(crc, h + wal::kHeaderSize, payload);
  EncodeFixed32(h + wal::kRecordCrcOffset, crc);
  EncodeFixed32(h + wal::kHeaderCrcOffset,
                crc32::Value(h, wal::kHeaderCrcOffset));
}

size_t EncodedSize(std::string_view key, std::string_view value) {
  return wal::kHeaderSize + key.size() + value.size();
}

class WalTest : public ::testing::Test {
 protected:
  WalTest() : env_(NewMemEnv()) { EXPECT_OK(env_->CreateDir("/wal")); }

  void OpenWriter(bool sync = false, EntryLimits limits = kDefaultEntryLimits) {
    ASSERT_OK(env_->NewWritableFile(kLog, &file_));
    writer_ = std::make_unique<wal::Writer>(file_.get(), sync, limits);
  }

  std::string Contents() {
    std::string data;
    EXPECT_OK(ReadFileToString(env_.get(), kLog, &data));
    return data;
  }

  void Overwrite(const std::string& data) {
    ASSERT_OK(WriteStringToFile(env_.get(), data, kLog));
  }

  ReadResult ReadLog(EntryLimits limits = kDefaultEntryLimits) {
    return ReadLogFrom(env_.get(), limits);
  }
  ReadResult ReadLogFrom(Env* env, EntryLimits limits = kDefaultEntryLimits) {
    ReadResult result;
    std::unique_ptr<SequentialFile> file;
    result.status = env->NewSequentialFile(kLog, &file);
    if (!result.status.ok()) {
      return result;
    }
    wal::Reader reader(file.get(), limits);
    Record r;
    while (reader.ReadRecord(&r)) {
      result.records.push_back(r);
    }
    result.status = reader.status();
    result.end = reader.end();
    result.valid_bytes = reader.valid_bytes();
    return result;
  }

  const std::string kLog = "/wal/000001.log";
  std::unique_ptr<Env> env_;
  std::unique_ptr<WritableFile> file_;
  std::unique_ptr<wal::Writer> writer_;
};

// ------------------------------------------------------ known answers

TEST_F(WalTest, FileHeaderKnownAnswer) {
  OpenWriter();
  ASSERT_OK(writer_->AddDelete("k"));
  EXPECT_EQ(Contents().substr(0, wal::kFileHeaderSize),
            std::string("LSML\x02\x00\x00\x00", 8));
}

// Layout of design doc 4.1, worked out by hand: every field differs.
TEST_F(WalTest, RecordLayoutKnownAnswer) {
  std::string encoded;
  wal::EncodeRecord(RecordType::kPut, "key", "value", &encoded);
  ASSERT_EQ(encoded.size(), 17u + 3 + 5);
  const std::string expected_fields(
      "\x01"              // type PUT
      "\x03\x00\x00\x00"  // key length 3
      "\x05\x00\x00\x00",
      9);  // value length 5
  EXPECT_EQ(encoded.substr(4, 9), expected_fields);
  EXPECT_EQ(encoded.substr(17), "keyvalue");
  // rec CRC covers type, lengths, key and value; hdr CRC covers bytes 0..12.
  EXPECT_EQ(DecodeFixed32(encoded.data()),
            crc32::Value(expected_fields + "keyvalue"));
  EXPECT_EQ(DecodeFixed32(encoded.data() + 13),
            crc32::Value(encoded.data(), 13));
}

TEST_F(WalTest, DeleteRecordKnownAnswer) {
  std::string del;
  wal::EncodeRecord(RecordType::kDelete, "ab", "", &del);
  EXPECT_EQ(del.substr(4, 9),
            std::string("\x02\x02\x00\x00\x00\x00\x00\x00\x00", 9));
}

TEST_F(WalTest, EncodeRecordAppendsToNonEmptyBuffer) {
  std::string alone;
  wal::EncodeRecord(RecordType::kPut, "k", "v", &alone);
  std::string buffer = "prefix";
  wal::EncodeRecord(RecordType::kPut, "k", "v", &buffer);
  EXPECT_EQ(buffer, "prefix" + alone);
}

// ------------------------------------------------------ round trips

TEST_F(WalTest, EmptyLogEndsClean) {
  OpenWriter();
  const ReadResult r = ReadLog();
  EXPECT_TRUE(r.records.empty());
  EXPECT_OK(r.status);
  EXPECT_EQ(r.end, LogEnd::kClean);
}

TEST_F(WalTest, RoundTripManyBinaryRecords) {
  OpenWriter();
  Random rnd(17);
  std::vector<Record> written;
  for (int i = 0; i < 1000; ++i) {
    Record r;
    r.type = rnd.OneIn(5) ? RecordType::kDelete : RecordType::kPut;
    r.key = test::RandomBytes(&rnd, rnd.Uniform(50));
    if (r.type == RecordType::kPut) {
      // Occasionally a large value spanning several read chunks.
      r.value =
          test::RandomBytes(&rnd, rnd.OneIn(100) ? 100000 : rnd.Uniform(200));
    }
    ASSERT_OK(writer_->AddRecord(r.type, r.key, r.value));
    written.push_back(r);
  }
  EXPECT_EQ(writer_->bytes_written(), Contents().size());

  const ReadResult read = ReadLog();
  EXPECT_OK(read.status);
  EXPECT_EQ(read.end, LogEnd::kClean);
  EXPECT_EQ(read.valid_bytes, Contents().size());
  ASSERT_EQ(read.records.size(), written.size());
  for (size_t i = 0; i < written.size(); ++i) {
    EXPECT_TRUE(SameRecord(read.records[i], written[i])) << i;
  }
}

TEST_F(WalTest, LongKeysAndValuesRoundTrip) {
  OpenWriter();
  for (size_t len : test::LengthsAroundVarintBoundary()) {
    ASSERT_OK(writer_->AddPut(std::string(len, 'k'), std::string(len, 'v')));
  }
  const ReadResult read = ReadLog();
  EXPECT_OK(read.status);
  ASSERT_EQ(read.records.size(), test::LengthsAroundVarintBoundary().size());
  size_t i = 0;
  for (size_t len : test::LengthsAroundVarintBoundary()) {
    EXPECT_EQ(read.records[i].key.size(), len);
    EXPECT_EQ(read.records[i].value, std::string(len, 'v'));
    ++i;
  }
}

// -------------------------------------------------------------- size limits

constexpr EntryLimits kSmallLimits{16, 32, 64};

TEST_F(WalTest, RecordAtTheLimitsIsWrittenAndRead) {
  OpenWriter(false, kSmallLimits);
  ASSERT_OK(writer_->AddPut(std::string(16, 'k'), std::string(32, 'v')));
  const ReadResult read = ReadLog(kSmallLimits);
  EXPECT_OK(read.status);
  ASSERT_EQ(read.records.size(), 1u);
  EXPECT_EQ(read.records[0].value.size(), 32u);
}

TEST_F(WalTest, WriterRejectsKeyAboveLimit) {
  OpenWriter(false, kSmallLimits);
  EXPECT_INVALID_ARGUMENT(writer_->AddPut(std::string(17, 'k'), "v"));
  EXPECT_EQ(Contents().size(), 0u);
}

TEST_F(WalTest, WriterRejectsValueAboveLimit) {
  OpenWriter(false, kSmallLimits);
  EXPECT_INVALID_ARGUMENT(writer_->AddPut("k", std::string(33, 'v')));
  EXPECT_EQ(Contents().size(), 0u);
}

// The reader returns every record the writer accepted, with the default
// limits of the engine. The lengths at the limits themselves are checked by
// RecordAtTheLimitsIsWrittenAndRead.
TEST_F(WalTest, ReaderReturnsEveryRecordTheWriterAccepted) {
  OpenWriter();
  const std::string big(kMaxValueSize + 1, 'v');
  const Status big_put = writer_->AddPut("k", big);
  ASSERT_OK(writer_->AddPut("after", "1"));

  const ReadResult read = ReadLog();
  EXPECT_OK(read.status);
  ASSERT_EQ(read.records.size(), big_put.ok() ? 2u : 1u) << big_put;
  EXPECT_EQ(read.records.back().key, "after");
}

// A refused record writes nothing and the writer stays usable (decision
// in design doc 9.2).
TEST_F(WalTest, RefusedRecordIsNotSticky) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("before", "1"));
  EXPECT_INVALID_ARGUMENT(
      writer_->AddRecord(RecordType::kDelete, "k", "value"));
  ASSERT_OK(writer_->AddPut("after", "2"));
  const ReadResult read = ReadLog();
  ASSERT_EQ(read.records.size(), 2u);
  EXPECT_EQ(read.records[0].key, "before");
  EXPECT_EQ(read.records[1].key, "after");
}

TEST_F(WalTest, WriterRejectsUnknownType) {
  OpenWriter();
  EXPECT_INVALID_ARGUMENT(
      writer_->AddRecord(static_cast<RecordType>(7), "k", "v"));
  EXPECT_EQ(Contents().size(), 0u);
}

// ------------------------------------------------------------------ batches

std::string BatchOf(const std::vector<Record>& writes) {
  std::string batch = wal::EmptyBatch();
  for (const Record& w : writes) {
    wal::AppendBatchEntry(w.type, w.key, w.value, &batch);
  }
  return batch;
}

// A batch value of 15 bytes: one PUT of "k" = "v".
const std::string& OneWrite() {
  static const std::string batch = BatchOf({{RecordType::kPut, "k", "v"}});
  return batch;
}

std::string WithCount(std::string batch, uint32_t count) {
  EncodeFixed32(batch.data(), count);
  return batch;
}

// log_format.h, worked out by hand.
TEST(WalBatchTest, BatchEncodingKnownAnswer) {
  const std::string batch = BatchOf(
      {{RecordType::kPut, "k", "vv"}, {RecordType::kDelete, "abc", ""}});
  const std::string expected =
      std::string("\x02\x00\x00\x00", 4) +                      // count 2
      std::string("\x01\x01\x00\x00\x00\x02\x00\x00\x00", 9) +  // PUT 1, 2
      "kvv" +
      std::string("\x02\x03\x00\x00\x00\x00\x00\x00\x00", 9) +  // DELETE 3
      "abc";
  EXPECT_EQ(batch, expected);
  EXPECT_EQ(wal::BatchCount(batch), 2u);
  EXPECT_EQ(wal::BatchCount(wal::EmptyBatch()), 0u);
  EXPECT_EQ(wal::EmptyBatch().size(), wal::kBatchCountSize);
}

TEST(WalBatchTest, ParseBatchReturnsTheEntriesInOrder) {
  const std::string batch = BatchOf({{RecordType::kPut, "a", "1"},
                                     {RecordType::kDelete, "b", ""},
                                     {RecordType::kPut, "", ""},
                                     {RecordType::kPut, "a", "2"}});
  std::vector<wal::BatchEntry> entries;
  ASSERT_EQ(wal::ParseBatch(batch, kDefaultEntryLimits, &entries), nullptr);
  ASSERT_EQ(entries.size(), 4u);
  EXPECT_EQ(entries[0].type, RecordType::kPut);
  EXPECT_EQ(entries[0].key, "a");
  EXPECT_EQ(entries[0].value, "1");
  EXPECT_EQ(entries[1].type, RecordType::kDelete);
  EXPECT_EQ(entries[1].key, "b");
  EXPECT_EQ(entries[1].value, "");
  EXPECT_EQ(entries[2].key, "");
  EXPECT_EQ(entries[3].value, "2");
  // The entries of an earlier call are replaced.
  ASSERT_EQ(wal::ParseBatch(OneWrite(), kDefaultEntryLimits, &entries),
            nullptr);
  EXPECT_EQ(entries.size(), 1u);
}

TEST(WalBatchTest, EntryAtTheLimitsIsAccepted) {
  const std::string batch =
      BatchOf({{RecordType::kPut, std::string(16, 'k'), std::string(32, 'v')},
               {RecordType::kDelete, std::string(16, 'k'), ""}});
  std::vector<wal::BatchEntry> entries;
  EXPECT_EQ(wal::ParseBatch(batch, kSmallLimits, &entries), nullptr);
  EXPECT_EQ(entries.size(), 2u);
}

struct MalformedBatch {
  const char* what;
  std::string batch;
  const char* reason;
};

// Every way in which a batch value can be malformed, under kSmallLimits.
std::vector<MalformedBatch> MalformedBatches() {
  const std::string& one = OneWrite();
  auto with_byte = [&](size_t at, char c) {
    std::string b = one;
    b[at] = c;
    return b;
  };
  auto entry_header = [](char type, uint32_t key_len, uint32_t value_len) {
    std::string h(1, type);
    PutFixed32(&h, key_len);
    PutFixed32(&h, value_len);
    return h;
  };
  return {
      {"no bytes", "", "batch without a count"},
      {"part of a count", std::string(3, '\0'), "batch without a count"},
      {"no entry", wal::EmptyBatch(), "batch without an entry"},
      {"count above the entries", WithCount(one, 2), "batch entry cut short"},
      {"count below the entries", WithCount(one + one.substr(4), 1),
       "bytes after the last batch entry"},
      {"a byte after the last entry", one + "x",
       "bytes after the last batch entry"},
      {"entry header cut short", one.substr(0, 12), "batch entry cut short"},
      {"entry payload cut short", one.substr(0, one.size() - 1),
       "batch entry cut short"},
      {"count of 2^32 - 1", WithCount(one, 0xFFFFFFFFu),
       "batch entry cut short"},
      {"entry of type 0", with_byte(4, '\0'), "unknown type of a batch entry"},
      {"entry of type BATCH", with_byte(4, '\x03'),
       "unknown type of a batch entry"},
      {"DELETE entry with a value", with_byte(4, '\x02'),
       "DELETE batch entry with a value"},
      {"key above the limit",
       WithCount(
           wal::EmptyBatch() + entry_header(1, 17, 0) + std::string(17, 'k'),
           1),
       "batch entry length exceeds limit"},
      {"value above the limit",
       WithCount(
           wal::EmptyBatch() + entry_header(1, 1, 33) + std::string(34, 'v'),
           1),
       "batch entry length exceeds limit"},
      {"key length of 2^32 - 1",
       WithCount(wal::EmptyBatch() + entry_header(1, 0xFFFFFFFFu, 2) + "kv", 1),
       "batch entry length exceeds limit"},
  };
}

TEST(WalBatchTest, MalformedBatchIsRejectedWithItsReason) {
  for (const MalformedBatch& c : MalformedBatches()) {
    SCOPED_TRACE(c.what);
    std::vector<wal::BatchEntry> entries;
    const char* reason = wal::ParseBatch(c.batch, kSmallLimits, &entries);
    ASSERT_NE(reason, nullptr);
    EXPECT_STREQ(reason, c.reason);
  }
}

// Lengths up to 2^32 - 1 under limits that allow them: a sum of two lengths
// must not wrap around.
TEST(WalBatchTest, LengthsAtTheTopOfTheirRangeAreCutShort) {
  constexpr EntryLimits kHuge{UINT32_MAX, UINT32_MAX, UINT32_MAX};
  std::string batch = wal::EmptyBatch();
  batch.push_back('\x01');
  PutFixed32(&batch, 0xFFFFFFFFu);
  PutFixed32(&batch, 0xFFFFFFFFu);
  batch += "kv";
  batch = WithCount(batch, 1);
  std::vector<wal::BatchEntry> entries;
  EXPECT_STREQ(wal::ParseBatch(batch, kHuge, &entries),
               "batch entry cut short");
}

TEST_F(WalTest, BatchRecordIsWrittenAndRead) {
  OpenWriter();
  const std::string batch =
      BatchOf({{RecordType::kPut, "a", "1"}, {RecordType::kDelete, "b", ""}});
  ASSERT_OK(writer_->AddPut("before", "0"));
  ASSERT_OK(writer_->AddBatch(batch));
  ASSERT_OK(writer_->AddDelete("after"));
  const ReadResult read = ReadLog();
  EXPECT_OK(read.status);
  EXPECT_EQ(read.end, LogEnd::kClean);
  ASSERT_EQ(read.records.size(), 3u);
  EXPECT_TRUE(
      SameRecord(read.records[1], Record{RecordType::kBatch, "", batch}));
  EXPECT_EQ(read.records[2].key, "after");
  EXPECT_EQ(read.valid_bytes, Contents().size());
}

TEST_F(WalTest, BatchRecordKnownAnswer) {
  OpenWriter();
  ASSERT_OK(writer_->AddBatch(OneWrite()));
  const std::string record = Contents().substr(wal::kFileHeaderSize);
  ASSERT_EQ(record.size(), wal::kHeaderSize + 15);
  EXPECT_EQ(record.substr(wal::kTypeOffset, 9),
            std::string("\x03\x00\x00\x00\x00\x0f\x00\x00\x00", 9));
  EXPECT_EQ(record.substr(wal::kHeaderSize), OneWrite());
}

TEST_F(WalTest, WriterRefusesMalformedBatchesAndStaysUsable) {
  OpenWriter(false, kSmallLimits);
  for (const MalformedBatch& c : MalformedBatches()) {
    SCOPED_TRACE(c.what);
    const Status s = writer_->AddBatch(c.batch);
    EXPECT_INVALID_ARGUMENT(s);
    EXPECT_EQ(s.message(), c.reason);
  }
  EXPECT_INVALID_ARGUMENT(
      writer_->AddRecord(RecordType::kBatch, "k", OneWrite()));
  EXPECT_EQ(Contents().size(), 0u);
  ASSERT_OK(writer_->AddBatch(OneWrite()));
  EXPECT_EQ(ReadLog(kSmallLimits).records.size(), 1u);
}

// kSmallLimits allows a batch of 64 bytes: a DELETE of a 10-byte key and a
// PUT of 16 + 16 bytes.
std::string BatchOfSize(size_t size) {
  return BatchOf({{RecordType::kDelete, std::string(10, 'd'), ""},
                  {RecordType::kPut, std::string(16, 'k'),
                   std::string(size - 4 - 19 - 25, 'v')}});
}

TEST_F(WalTest, BatchAtTheSizeLimitIsWrittenAndRead) {
  OpenWriter(false, kSmallLimits);
  ASSERT_EQ(BatchOfSize(64).size(), 64u);
  ASSERT_OK(writer_->AddBatch(BatchOfSize(64)));
  EXPECT_INVALID_ARGUMENT(writer_->AddBatch(BatchOfSize(65)));
  const ReadResult read = ReadLog(kSmallLimits);
  EXPECT_OK(read.status);
  ASSERT_EQ(read.records.size(), 1u);
  EXPECT_EQ(read.records[0].value, BatchOfSize(64));
}

// A batch larger than a value is fine; limits that allow no batch (those of
// the manifest) refuse every one.
TEST_F(WalTest, BatchLimitIsItsOwn) {
  OpenWriter(false, kSmallLimits);
  ASSERT_GT(BatchOfSize(64).size(), kSmallLimits.max_value_size);
  ASSERT_OK(writer_->AddBatch(BatchOfSize(64)));
  writer_.reset();
  constexpr EntryLimits kNoBatches{16, 32, 0};
  OpenWriter(false, kNoBatches);
  EXPECT_INVALID_ARGUMENT(writer_->AddBatch(OneWrite()));
  OpenWriter(false, kSmallLimits);
  ASSERT_OK(writer_->AddBatch(OneWrite()));
  const ReadResult read = ReadLog(kNoBatches);
  EXPECT_TRUE(read.records.empty());
  EXPECT_CORRUPTION(read.status);
}

TEST_F(WalTest, CutInsideABatchIsTornTail) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  const size_t before = Contents().size();
  ASSERT_OK(writer_->AddBatch(
      BatchOf({{RecordType::kPut, "b", "2"}, {RecordType::kPut, "c", "3"}})));
  const std::string full = Contents();
  for (size_t cut = before + 1; cut < full.size(); ++cut) {
    Overwrite(full.substr(0, cut));
    const ReadResult read = ReadLog();
    EXPECT_OK(read.status);
    EXPECT_EQ(read.records.size(), 1u) << "cut at " << cut;
    EXPECT_EQ(read.end, LogEnd::kTornTail) << "cut at " << cut;
    EXPECT_EQ(read.valid_bytes, before);
  }
}

// Version 1 had no batches; its logs are still read.
TEST_F(WalTest, Version1LogIsRead) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  ASSERT_OK(writer_->AddDelete("a"));
  std::string data = Contents();
  EncodeFixed32(data.data() + 4, 1);
  Overwrite(data);
  const ReadResult read = ReadLog();
  EXPECT_OK(read.status);
  EXPECT_EQ(read.end, LogEnd::kClean);
  EXPECT_EQ(read.records.size(), 2u);
}

TEST_F(WalTest, BatchInAVersion1LogIsAnUnknownType) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  ASSERT_OK(writer_->AddBatch(OneWrite()));
  std::string data = Contents();
  EncodeFixed32(data.data() + 4, 1);
  Overwrite(data);
  const ReadResult read = ReadLog();
  EXPECT_EQ(read.records.size(), 1u);
  EXPECT_CORRUPTION(read.status);
  EXPECT_NE(read.status.message().find("unknown record type"),
            std::string::npos)
      << read.status;
}

// ------------------------------------------------- damaged logs (U-05)

// U-05: a changed byte anywhere in a record that intact records follow is
// reported as Corruption, and only the records before it are returned.
TEST_F(WalTest, ChangedByteAnywhereInMiddleRecordIsCorruption) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("first", "value-1"));
  ASSERT_OK(writer_->AddPut("second", "value-2"));
  ASSERT_OK(writer_->AddPut("third", "value-3"));
  const std::string original = Contents();
  const size_t second = wal::kFileHeaderSize + EncodedSize("first", "value-1");
  const size_t third = second + EncodedSize("second", "value-2");

  for (size_t pos = second; pos < third; ++pos) {
    std::string damaged = original;
    damaged[pos] = static_cast<char>(damaged[pos] ^ 0x40);
    Overwrite(damaged);
    const ReadResult read = ReadLog();
    ASSERT_EQ(read.records.size(), 1u) << "byte " << pos;
    EXPECT_EQ(read.records[0].key, "first");
    EXPECT_CORRUPTION(read.status) << "byte " << pos << ": " << read.status;
    EXPECT_EQ(read.end, LogEnd::kCorruption);
  }
}

// A damaged length before an intact record.
TEST_F(WalTest, DamagedLengthBeforeIntactRecordIsCorruption) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("first", "value-1"));
  ASSERT_OK(writer_->AddPut("second", "value-2"));
  ASSERT_OK(writer_->AddPut("third", "value-3"));
  std::string data = Contents();
  const size_t second = wal::kFileHeaderSize + EncodedSize("first", "value-1");
  // Key length 6 becomes 262, which runs past the end of the file.
  data[second + wal::kKeyLengthOffset + 1] ^= 0x01;
  Overwrite(data);

  const ReadResult read = ReadLog();
  ASSERT_EQ(read.records.size(), 1u);
  EXPECT_EQ(read.records[0].key, "first");
  EXPECT_CORRUPTION(read.status);
  EXPECT_NE(read.end, LogEnd::kTornTail);
}

class WalFieldTest : public WalTest {
 protected:
  // A log of [first, second(put with value), third]; returns the offset of
  // the second record.
  size_t WriteThree() {
    OpenWriter(false, kSmallLimits);
    EXPECT_OK(writer_->AddPut("first", "1"));
    EXPECT_OK(writer_->AddPut("second", "22"));
    EXPECT_OK(writer_->AddPut("third", "3"));
    return wal::kFileHeaderSize + EncodedSize("first", "1");
  }
  void ExpectCorruptionAfterFirst(const std::string& data,
                                  const std::string& message) {
    Overwrite(data);
    const ReadResult read = ReadLog(kSmallLimits);
    ASSERT_EQ(read.records.size(), 1u);
    EXPECT_CORRUPTION(read.status);
    EXPECT_NE(read.status.message().find(message), std::string::npos)
        << read.status;
  }
};

// The CRCs are recomputed, so only the type check can reject.
TEST_F(WalFieldTest, DeleteWithValueIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents();
  data[second + wal::kTypeOffset] = static_cast<char>(RecordType::kDelete);
  FixRecordCrcs(&data, second);
  ExpectCorruptionAfterFirst(data, "DELETE record with a value");
}

TEST_F(WalFieldTest, UnknownTypeIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents();
  data[second + wal::kTypeOffset] = 0x04;
  FixRecordCrcs(&data, second);
  ExpectCorruptionAfterFirst(data, "unknown record type");
}

// A record with intact checksums whose writes do not decode, the reason
// named in the status.
TEST_F(WalFieldTest, MalformedBatchIsCorruption) {
  for (const MalformedBatch& c : MalformedBatches()) {
    SCOPED_TRACE(c.what);
    const size_t second = WriteThree();
    std::string data = Contents().substr(0, second);
    wal::EncodeRecord(RecordType::kBatch, "", c.batch, &data);
    wal::EncodeRecord(RecordType::kPut, "third", "3", &data);
    ExpectCorruptionAfterFirst(data, c.reason);
  }
}

TEST_F(WalFieldTest, BatchWithAKeyIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents().substr(0, second);
  wal::EncodeRecord(RecordType::kBatch, "k", OneWrite(), &data);
  ExpectCorruptionAfterFirst(data, "BATCH record with a key");
}

TEST_F(WalFieldTest, BatchAboveTheSizeLimitIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents().substr(0, second);
  wal::EncodeRecord(RecordType::kBatch, "", BatchOfSize(65), &data);
  ExpectCorruptionAfterFirst(data, "record length exceeds limit");
}

TEST_F(WalFieldTest, KeyLengthAboveLimitIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents();
  EncodeFixed32(data.data() + second + wal::kKeyLengthOffset, 17);
  FixRecordCrcs(&data, second);
  ExpectCorruptionAfterFirst(data, "record length exceeds limit");
}

TEST_F(WalFieldTest, ValueLengthAboveLimitIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents();
  EncodeFixed32(data.data() + second + wal::kValueLengthOffset, 33);
  FixRecordCrcs(&data, second);
  ExpectCorruptionAfterFirst(data, "record length exceeds limit");
}

TEST_F(WalFieldTest, RecordCrcMismatchIsCorruption) {
  const size_t second = WriteThree();
  std::string data = Contents();
  data[second + wal::kHeaderSize] ^= 0x01;  // first key byte
  ExpectCorruptionAfterFirst(data, "record checksum mismatch");
}

TEST_F(WalTest, BadMagicIsCorruption) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("k", "v"));
  std::string data = Contents();
  data[0] = 'X';
  Overwrite(data);
  const ReadResult read = ReadLog();
  EXPECT_TRUE(read.records.empty());
  EXPECT_CORRUPTION(read.status);
}

TEST_F(WalTest, OtherFormatVersionIsNotSupported) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("k", "v"));
  std::string data = Contents();
  for (const uint32_t version : {0, 3}) {
    SCOPED_TRACE(version);
    EncodeFixed32(data.data() + 4, version);
    Overwrite(data);
    const ReadResult read = ReadLog();
    EXPECT_TRUE(read.records.empty());
    EXPECT_NOT_SUPPORTED(read.status);
    EXPECT_EQ(read.end, LogEnd::kNotSupported);
  }
}

TEST_F(WalTest, ImplausibleLengthIsCorruptionNotAllocation) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("k", "v"));
  std::string data = Contents();
  EncodeFixed32(data.data() + wal::kFileHeaderSize + wal::kKeyLengthOffset,
                0xFFFFFFF0u);
  FixRecordCrcs(&data, wal::kFileHeaderSize);
  Overwrite(data);
  const ReadResult read = ReadLog();
  EXPECT_TRUE(read.records.empty());
  EXPECT_CORRUPTION(read.status);
  EXPECT_NE(read.status.message().find("exceeds limit"), std::string::npos);
}

// Reading stops for good: records appended after the damage stay unread.
TEST_F(WalTest, ReaderStaysStoppedWhenRecordsAreAppended) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  ASSERT_OK(writer_->AddPut("b", "2"));
  std::string data = Contents();
  data.back() ^= 0x10;  // damage b's value
  Overwrite(data);

  std::unique_ptr<SequentialFile> file;
  ASSERT_OK(env_->NewSequentialFile(kLog, &file));
  wal::Reader reader(file.get());
  Record r;
  ASSERT_TRUE(reader.ReadRecord(&r));
  ASSERT_FALSE(reader.ReadRecord(&r));
  const Status first_status = reader.status();
  ASSERT_CORRUPTION(first_status);

  std::unique_ptr<WritableFile> appender;
  ASSERT_OK(env_->NewAppendableFile(kLog, &appender));
  std::string more;
  wal::EncodeRecord(RecordType::kPut, "c", "3", &more);
  ASSERT_OK(appender->Append(more));
  ASSERT_OK(appender->Close());

  EXPECT_FALSE(reader.ReadRecord(&r));
  EXPECT_EQ(reader.status(), first_status);
  EXPECT_EQ(reader.end(), LogEnd::kCorruption);
}

// --------------------------------------------- torn writes (FI-01)

TEST_F(WalTest, CutInsideLastRecordIsTornTail) {
  OpenWriter();
  for (int i = 0; i < 5; ++i) {
    ASSERT_OK(writer_->AddPut("key" + std::to_string(i), "value"));
  }
  const std::string full = Contents();
  const size_t last = full.size() - EncodedSize("key4", "value");

  for (size_t cut = last + 1; cut < full.size(); ++cut) {
    Overwrite(full.substr(0, cut));
    const ReadResult read = ReadLog();
    EXPECT_OK(read.status);
    EXPECT_EQ(read.records.size(), 4u) << "cut at " << cut;
    EXPECT_EQ(read.end, LogEnd::kTornTail) << "cut at " << cut;
    EXPECT_EQ(read.valid_bytes, last);
  }
}

TEST_F(WalTest, CutAtRecordBoundaryIsClean) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  const size_t boundary = Contents().size();
  ASSERT_OK(writer_->AddPut("b", "2"));
  Overwrite(Contents().substr(0, boundary));
  const ReadResult read = ReadLog();
  EXPECT_EQ(read.records.size(), 1u);
  EXPECT_EQ(read.end, LogEnd::kClean);
}

TEST_F(WalTest, CutFileHeaderIsTornTail) {
  Overwrite(std::string("LSML\x01", 5));
  const ReadResult read = ReadLog();
  EXPECT_TRUE(read.records.empty());
  EXPECT_OK(read.status);
  EXPECT_EQ(read.end, LogEnd::kTornTail);
}

TEST_F(WalTest, ZeroFilledTailIsTornTail) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  Overwrite(Contents() + std::string(100, '\0'));
  const ReadResult read = ReadLog();
  EXPECT_EQ(read.records.size(), 1u);
  EXPECT_OK(read.status);
  EXPECT_EQ(read.end, LogEnd::kTornTail);
}

TEST_F(WalTest, ZerosFollowedByDataAreCorruption) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  Overwrite(Contents() + std::string(40, '\0') + "x");
  const ReadResult read = ReadLog();
  EXPECT_EQ(read.records.size(), 1u);
  EXPECT_CORRUPTION(read.status);
}

// The reader checks a zero tail in 32 KiB chunks: data after full chunks of
// zeros is found too.
TEST_F(WalTest, ZerosLongerThanAReadChunkFollowedByDataAreCorruption) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  Overwrite(Contents() + std::string(wal::kHeaderSize + 64 * 1024, '\0') + "x");
  const ReadResult read = ReadLog();
  EXPECT_EQ(read.records.size(), 1u);
  EXPECT_CORRUPTION(read.status);
}

// A power cut can leave a new log with its length but none of its bytes: that
// is a log without records, not a damaged one.
TEST_F(WalTest, LogOfZerosIsTornTail) {
  for (const size_t size : {1, 7, 8, 9, 100, 32 * 1024, 70000}) {
    Overwrite(std::string(size, '\0'));
    const ReadResult read = ReadLog();
    EXPECT_TRUE(read.records.empty()) << size;
    EXPECT_OK(read.status) << size;
    EXPECT_EQ(read.end, LogEnd::kTornTail) << size;
    if (size >= wal::kFileHeaderSize) {
      Overwrite(std::string(size, '\0') + "x");
      EXPECT_CORRUPTION(ReadLog().status) << size;
    }
  }
}

TEST_F(WalTest, FailedReadInAZeroTailIsIOError) {
  OpenWriter();
  ASSERT_OK(writer_->AddPut("a", "1"));
  Overwrite(Contents() + std::string(100 * 1024, '\0'));
  test::FaultInjectionEnv fenv(env_.get());
  uint64_t k = 1;
  for (;; ++k) {
    fenv.FailNthCall(k);
    const ReadResult read = ReadLogFrom(&fenv);
    if (!fenv.fault_injected()) {
      EXPECT_EQ(read.end, LogEnd::kTornTail);
      break;
    }
    EXPECT_IO_ERROR(read.status) << "call " << k;
  }
  EXPECT_GT(k, 6u);
}

// ------------------------------------------------ failed file calls

TEST_F(WalTest, EveryFailedReadIsReportedAsIOError) {
  OpenWriter();
  for (int i = 0; i < 20; ++i) {
    ASSERT_OK(
        writer_->AddPut("key" + std::to_string(i), std::string(i * 50, 'v')));
  }
  test::FaultInjectionEnv fenv(env_.get());
  for (uint64_t k = 1;; ++k) {
    fenv.FailNthCall(k);
    const ReadResult read = ReadLogFrom(&fenv);
    if (!fenv.fault_injected()) {
      EXPECT_OK(read.status);
      EXPECT_EQ(read.records.size(), 20u);
      break;
    }
    EXPECT_IO_ERROR(read.status) << "call " << k << ": " << read.status;
    for (size_t i = 0; i < read.records.size(); ++i) {
      ASSERT_EQ(read.records[i].key, "key" + std::to_string(i));
    }
    ASSERT_LT(k, 1000u);
  }
}

TEST_F(WalTest, DiskFullErrorIsSticky) {
  test::FaultInjectionEnv fenv(env_.get());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(fenv.NewWritableFile(kLog, &file));
  wal::Writer writer(file.get());
  ASSERT_OK(writer.AddPut("a", "1"));
  fenv.SetWriteBudget(5);  // the next record only half fits: disk full
  EXPECT_IO_ERROR(writer.AddPut("b", "2"));
  fenv.SetWriteBudget(-1);  // space is back, but the log tail is torn
  EXPECT_IO_ERROR(writer.AddPut("c", "3"));

  const ReadResult read = ReadLog();
  EXPECT_OK(read.status);
  EXPECT_EQ(read.end, LogEnd::kTornTail);
  ASSERT_EQ(read.records.size(), 1u);
  EXPECT_EQ(read.records[0].key, "a");
}

TEST_F(WalTest, FailedFlushIsSticky) {
  test::FaultInjectionEnv fenv(env_.get());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(fenv.NewWritableFile(kLog, &file));
  wal::Writer writer(file.get(), /*sync_each_record=*/false);
  fenv.SetFailing(test::FaultOp::kFlush, true);
  EXPECT_IO_ERROR(writer.AddPut("a", "1"));
  fenv.SetFailing(test::FaultOp::kFlush, false);
  EXPECT_IO_ERROR(writer.AddPut("b", "2"));
}

TEST_F(WalTest, FailedSyncOfSyncedWriterIsSticky) {
  test::FaultInjectionEnv fenv(env_.get());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(fenv.NewWritableFile(kLog, &file));
  wal::Writer writer(file.get(), /*sync_each_record=*/true);
  fenv.SetFailSync(true);
  EXPECT_IO_ERROR(writer.AddPut("a", "1"));
  fenv.SetFailSync(false);
  EXPECT_IO_ERROR(writer.AddPut("b", "2"));
}

TEST_F(WalTest, FailedWriterSyncIsSticky) {
  test::FaultInjectionEnv fenv(env_.get());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(fenv.NewWritableFile(kLog, &file));
  wal::Writer writer(file.get());
  ASSERT_OK(writer.AddPut("a", "1"));
  fenv.SetFailSync(true);
  EXPECT_IO_ERROR(writer.Sync());
  fenv.SetFailSync(false);
  EXPECT_IO_ERROR(writer.AddPut("b", "2"));
  EXPECT_IO_ERROR(writer.Sync());
}

TEST_F(WalTest, SyncedWriterSyncsEveryRecord) {
  test::FaultInjectionEnv fenv(env_.get());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(fenv.NewWritableFile(kLog, &file));
  wal::Writer synced(file.get(), /*sync_each_record=*/true);
  ASSERT_OK(synced.AddPut("a", "1"));
  ASSERT_OK(synced.AddDelete("a"));
  EXPECT_EQ(fenv.sync_calls(), 2u);
}

TEST_F(WalTest, UnsyncedWriterSyncsOnlyOnRequest) {
  test::FaultInjectionEnv fenv(env_.get());
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(fenv.NewWritableFile(kLog, &file));
  wal::Writer unsynced(file.get(), /*sync_each_record=*/false);
  ASSERT_OK(unsynced.AddPut("a", "1"));
  ASSERT_OK(unsynced.AddPut("b", "2"));
  EXPECT_EQ(fenv.sync_calls(), 0u);
  ASSERT_OK(unsynced.Sync());
  EXPECT_EQ(fenv.sync_calls(), 1u);
}

// ------------------------------------------------------ replay
// Recovery itself (records to MemTable entries, sequence numbers, a torn or
// damaged log) is tested through the engine: EngineTest.ReopenReplaysTheWal,
// SequenceNumbersContinueAcrossReopen, TornWalTailIsRecoveredAndLater-
// WritesSurvive, DamagedWalRecordFailsOpenAndChangesNothing, and the
// recovery fuzz target.

TEST(WalRecordTypeTest, MapsToTheEntryTypeOfTheSameByte) {
  EXPECT_EQ(wal::ToValueType(RecordType::kPut), kTypeValue);
  EXPECT_EQ(wal::ToValueType(RecordType::kDelete), kTypeDeletion);
  // The WAL and the MemTable use the same byte for each type (9.2).
  EXPECT_EQ(static_cast<int>(RecordType::kPut), static_cast<int>(kTypeValue));
  EXPECT_EQ(static_cast<int>(RecordType::kDelete),
            static_cast<int>(kTypeDeletion));
}

// --------------------------------------------- F-02 with its oracle

class WalRandomDamageTest : public WalTest {
 protected:
  void SetUp() override {
    OpenWriter();
    Random rnd(99);
    size_t offset = wal::kFileHeaderSize;
    for (int i = 0; i < 50; ++i) {
      Record r;
      r.type = rnd.OneIn(4) ? RecordType::kDelete : RecordType::kPut;
      r.key = "key-" + std::to_string(i);
      if (r.type == RecordType::kPut) {
        r.value = test::RandomBytes(&rnd, rnd.Uniform(60));
      }
      if (rnd.OneIn(5)) {  // a batch of up to four writes
        std::vector<Record> writes;
        const uint64_t n = 1 + rnd.Uniform(4);
        for (uint64_t w = 0; w < n; ++w) {
          writes.push_back({RecordType::kPut, r.key + "-" + std::to_string(w),
                            test::RandomBytes(&rnd, rnd.Uniform(30))});
        }
        r = {RecordType::kBatch, "", BatchOf(writes)};
      }
      ASSERT_OK(writer_->AddRecord(r.type, r.key, r.value));
      written_.push_back(r);
      offset += EncodedSize(r.key, r.value);
      ends_.push_back(offset);
    }
    original_ = Contents();
  }

  // Index of the record holding byte pos (-1 for the file header).
  int RecordAt(size_t pos) const {
    if (pos < wal::kFileHeaderSize) {
      return -1;
    }
    return static_cast<int>(std::upper_bound(ends_.begin(), ends_.end(), pos) -
                            ends_.begin());
  }

  void ExpectPrefix(const ReadResult& read, size_t n) {
    ASSERT_EQ(read.records.size(), n);
    for (size_t i = 0; i < n; ++i) {
      ASSERT_TRUE(SameRecord(read.records[i], written_[i])) << i;
    }
  }

  std::vector<Record> written_;
  std::vector<size_t> ends_;  // end offset of each record
  std::string original_;
};

// Changed bytes: exactly the records before the first changed one come
// back, and the status is Corruption (NotSupported for the version field).
TEST_F(WalRandomDamageTest, ChangedBytesAreCorruptionAfterExactPrefix) {
  Random rnd(4242);
  for (int trial = 0; trial < 300; ++trial) {
    std::string damaged = original_;
    const int flips = 1 + static_cast<int>(rnd.Uniform(4));
    size_t first = damaged.size();
    for (int f = 0; f < flips; ++f) {
      const size_t pos = rnd.Uniform(damaged.size());
      const char old = damaged[pos];
      damaged[pos] = static_cast<char>(old ^ (1 + rnd.Uniform(255)));
      first = std::min(first, pos);
    }
    const uint32_t version = DecodeFixed32(damaged.data() + 4);
    if (version != wal::kFormatVersion &&
        version >= wal::kOldestFormatVersion &&
        version <= wal::kFormatVersion) {
      continue;  // another version that is read (Version1LogIsRead)
    }
    Overwrite(damaged);
    const ReadResult read = ReadLog();
    const int record = RecordAt(first);
    SCOPED_TRACE("trial " + std::to_string(trial) + ", first changed byte " +
                 std::to_string(first));
    ExpectPrefix(read, record < 0 ? 0 : static_cast<size_t>(record));
    if (first >= 4 && first < wal::kFileHeaderSize) {
      EXPECT_NOT_SUPPORTED(read.status);
    } else {
      EXPECT_CORRUPTION(read.status);
    }
  }
}

// Cuts: every complete record comes back, the status is OK, and the end is
// clean exactly at a record boundary.
TEST_F(WalRandomDamageTest, CutsAreTornTailsAfterEveryCompleteRecord) {
  Random rnd(4343);
  for (int trial = 0; trial < 300; ++trial) {
    const size_t cut = rnd.Uniform(original_.size() + 1);
    Overwrite(original_.substr(0, cut));
    const ReadResult read = ReadLog();
    const size_t complete = static_cast<size_t>(
        std::upper_bound(ends_.begin(), ends_.end(), cut) - ends_.begin());
    SCOPED_TRACE("cut at " + std::to_string(cut));
    ExpectPrefix(read, complete);
    EXPECT_OK(read.status);
    const bool boundary = cut == 0 || cut == wal::kFileHeaderSize ||
                          std::binary_search(ends_.begin(), ends_.end(), cut);
    EXPECT_EQ(read.end, boundary ? LogEnd::kClean : LogEnd::kTornTail);
  }
}

}  // namespace
}  // namespace lsm
