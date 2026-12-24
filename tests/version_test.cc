// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// VersionEdit (the manifest record), VersionSet (the manifest and CURRENT)
// and Version (lookups and invariants of the live file set).
#include <gtest/gtest.h>

#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "db/filename.h"
#include "db/version_edit.h"
#include "db/version_set.h"
#include "fault_env.h"
#include "table_fixtures.h"
#include "test_util.h"
#include "util/coding.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using test::DeleteEntry;
using test::PutEntry;

FileMetaData Meta(uint64_t number, const std::string& smallest,
                  const std::string& largest) {
  FileMetaData m;
  m.number = FileNumber(number);
  m.file_size = 1000;
  m.num_entries = 2;
  m.smallest = MakeInternalKey(smallest, 9, kTypeValue);
  m.largest = MakeInternalKey(largest, 1, kTypeDeletion);
  return m;
}

std::string Encode(const VersionEdit& edit) {
  std::string out;
  edit.EncodeTo(&out);
  return out;
}

// ============================================================ VersionEdit

TEST(VersionEditTest, EmptyEditEncodesToNothing) {
  EXPECT_EQ(Encode(VersionEdit()), "");
  VersionEdit decoded;
  EXPECT_OK(decoded.DecodeFrom(""));
  EXPECT_FALSE(decoded.log_number.has_value());
}

// Design doc 9.2: varint32 tag, then the value.
TEST(VersionEditTest, KnownAnswerForCounters) {
  VersionEdit edit;
  edit.log_number = FileNumber(7);
  edit.next_file_number = FileNumber(300);
  edit.last_sequence = 5;
  EXPECT_EQ(Encode(edit), std::string("\x02\x07"
                                      "\x03\xac\x02"
                                      "\x04\x05",
                                      7));
}

TEST(VersionEditTest, KnownAnswerForFiles) {
  VersionEdit edit;
  edit.DeleteFile(0, FileNumber(3));
  FileMetaData m;
  m.number = FileNumber(4);
  m.file_size = 1000;
  m.num_entries = 2;
  m.smallest = MakeInternalKey("a", 1, kTypeValue);
  m.largest = MakeInternalKey("b", 2, kTypeValue);
  edit.AddFile(1, m);
  const std::string expected = std::string("\x05\x00\x03", 3) +
                               std::string("\x06\x01\x04\xe8\x07\x02", 6) +
                               "\x09" + m.smallest + "\x09" + m.largest;
  EXPECT_EQ(Encode(edit), expected);
}

TEST(VersionEditTest, KnownAnswerForLogs) {
  VersionEdit edit;
  edit.new_logs = {FileNumber(9), FileNumber(200)};
  edit.closed_logs = {{FileNumber(8), 300}};
  EXPECT_EQ(Encode(edit), std::string("\x07\x09"
                                      "\x07\xc8\x01"
                                      "\x08\x08\xac\x02",
                                      9));
}

// Of a diskless database (db/object_log.h): tag 10, the writer (varint64
// epoch, length-prefixed id); tag 11, the WAL start.
TEST(VersionEditTest, KnownAnswerForTheWriterAndTheWalStart) {
  VersionEdit edit;
  edit.writer = WriterTag{300, "id"};
  edit.wal_start = 5;
  EXPECT_EQ(Encode(edit), std::string("\x0a\xac\x02\x02id"
                                      "\x0b\x05",
                                      8));
  VersionEdit decoded;
  ASSERT_OK(decoded.DecodeFrom(Encode(edit)));
  EXPECT_EQ(decoded.writer, edit.writer);
  EXPECT_EQ(decoded.wal_start, edit.wal_start);
}

TEST(VersionEditTest, WriterNeedsAnEpochAndAnIdAndTheWalStartIsPositive) {
  VersionEdit decoded;
  EXPECT_OK(decoded.DecodeFrom(std::string("\x0a\x01\x01x\x0b\x01", 6)));
  EXPECT_CORRUPTION(decoded.DecodeFrom(std::string("\x0a\x00\x01x", 4)));
  EXPECT_CORRUPTION(decoded.DecodeFrom(std::string("\x0a\x01\x00", 3)));
  EXPECT_CORRUPTION(decoded.DecodeFrom(std::string("\x0a\x01", 2)));
  EXPECT_CORRUPTION(decoded.DecodeFrom(std::string("\x0b\x00", 2)));
  EXPECT_CORRUPTION(decoded.DecodeFrom(std::string("\x0b", 1)));
}

// Tag 9, the id of the table store, is not empty.
TEST(VersionEditTest, IdOfTheTableStoreIsNotEmpty) {
  VersionEdit edit;
  edit.table_store_id = "x";
  VersionEdit decoded;
  EXPECT_OK(decoded.DecodeFrom(Encode(edit)));
  edit.table_store_id = "";
  EXPECT_CORRUPTION(decoded.DecodeFrom(Encode(edit)));
}

TEST(VersionEditTest, WritersOfOneEpochDifferInTheirIds) {
  EXPECT_TRUE((WriterTag{1, "a"} == WriterTag{1, "a"}));
  EXPECT_FALSE((WriterTag{1, "a"} == WriterTag{1, "b"}));
  EXPECT_FALSE((WriterTag{1, "a"} == WriterTag{2, "a"}));
}

// Tag 12, an entry of the garbage of a diskless database: varint32 kind,
// then varint64 first, last and since.
TEST(VersionEditTest, KnownAnswerForGarbage) {
  VersionEdit edit;
  edit.garbage = {GarbageEntry{GarbageKind::kTable, 7, 7, 300},
                  GarbageEntry{GarbageKind::kManifest, 4, 4, 0},
                  GarbageEntry{GarbageKind::kWal, 2, 9, 1}};
  EXPECT_EQ(Encode(edit), std::string("\x0c\x01\x07\x07\xac\x02"
                                      "\x0c\x02\x04\x04\x00"
                                      "\x0c\x03\x02\x09\x01",
                                      16));
  VersionEdit decoded;
  ASSERT_OK(decoded.DecodeFrom(Encode(edit)));
  EXPECT_EQ(decoded.garbage, edit.garbage);
}

// A table or a manifest is one number; a range of WAL objects may hold one.
TEST(VersionEditTest, GarbageOfAnUnknownKindOrABadRangeIsCorruption) {
  VersionEdit decoded;
  EXPECT_OK(decoded.DecodeFrom(std::string("\x0c\x03\x05\x05\x00", 5)));
  std::string max_table("\x0c\x01", 2);
  PutVarint64(&max_table, kMaxFileNumber);
  PutVarint64(&max_table, kMaxFileNumber);
  max_table.push_back('\x00');
  EXPECT_OK(decoded.DecodeFrom(max_table));
  std::string above_max("\x0c\x01", 2);
  PutVarint64(&above_max, kMaxFileNumber + 1);
  PutVarint64(&above_max, kMaxFileNumber + 1);
  above_max.push_back('\x00');
  int n = 0;
  for (const std::string& input : {
           std::string("\x0c\x00\x01\x01\x00", 5),  // kind 0
           std::string("\x0c\x09\x01\x01\x00", 5),  // an unknown kind
           std::string("\x0c\x03\x02\x01\x00", 5),  // first after last
           std::string("\x0c\x01\x01\x02\x00", 5),  // two tables
           std::string("\x0c\x02\x01\x02\x00", 5),  // two manifests
           std::string("\x0c\x01\x01\x01", 4),      // no time
           above_max,
       }) {
    EXPECT_CORRUPTION(decoded.DecodeFrom(input)) << "input " << n++;
  }
}

// Tag 13, an origin of a clone: varint32 id, then the length-prefixed prefix
// and anchor. Tag 14, a table of an origin: varint64 number, varint32 origin,
// varint64 number there.
TEST(VersionEditTest, KnownAnswerForOriginsAndExternalTables) {
  VersionEdit edit;
  edit.origins = {Origin{1, "src/", "clone-ab"}, Origin{2, "", "x"}};
  edit.external_tables = {ExternalTable{FileNumber(2), 1, FileNumber(300)},
                          ExternalTable{FileNumber(3), 2, FileNumber(5)}};
  EXPECT_EQ(Encode(edit), std::string("\x0d\x01\x04src/\x08"
                                      "clone-ab"
                                      "\x0d\x02\x00\x01x"
                                      "\x0e\x02\x01\xac\x02"
                                      "\x0e\x03\x02\x05",
                                      30));
  VersionEdit decoded;
  ASSERT_OK(decoded.DecodeFrom(Encode(edit)));
  EXPECT_EQ(decoded.origins, edit.origins);
  EXPECT_EQ(decoded.external_tables, edit.external_tables);
}

// An origin needs an id of at least 1 and an anchor; its prefix may be
// empty. A table of an origin needs an origin of at least 1.
TEST(VersionEditTest, OriginOrExternalTableOutOfRangeIsCorruption) {
  VersionEdit decoded;
  EXPECT_OK(decoded.DecodeFrom(std::string("\x0d\x01\x00\x01x", 5)));
  EXPECT_OK(decoded.DecodeFrom(std::string("\x0e\x02\x01\x00", 4)));
  std::string above_max("\x0e", 1);
  PutVarint64(&above_max, kMaxFileNumber + 1);
  above_max.append("\x01\x01", 2);
  std::string origin_above_max("\x0e\x02\x01", 3);
  PutVarint64(&origin_above_max, kMaxFileNumber + 1);
  int n = 0;
  for (const std::string& input : {
           std::string("\x0d\x00\x00\x01x", 5),  // origin 0
           std::string("\x0d\x01\x00\x00", 4),   // no anchor
           std::string("\x0d\x01\x00", 3),       // cut short
           std::string("\x0d\x01\x05src", 5),    // a prefix cut short
           std::string("\x0e\x02\x00\x05", 4),   // a table of origin 0
           std::string("\x0e\x02\x01", 3),       // no number in the origin
           above_max,
           origin_above_max,
       }) {
    EXPECT_CORRUPTION(decoded.DecodeFrom(input)) << "input " << n++;
  }
}

TEST(VersionEditTest, RoundTripsEveryField) {
  VersionEdit edit;
  edit.comparator_name = "lsm.BytewiseComparator";
  edit.log_number = FileNumber(12);
  edit.next_file_number = FileNumber(1ull << 40);
  edit.last_sequence = kMaxSequenceNumber;
  edit.DeleteFile(0, FileNumber(4));
  edit.DeleteFile(1, FileNumber(5));
  edit.AddFile(0, Meta(20, "", "zz"));  // empty user key
  edit.AddFile(1, Meta(21, std::string(300, 'k'), std::string(300, 'l')));
  edit.new_logs = {FileNumber(30), FileNumber(31)};
  edit.closed_logs = {{FileNumber(29), 0}, {FileNumber(30), 1ull << 40}};

  VersionEdit decoded;
  ASSERT_OK(decoded.DecodeFrom(Encode(edit)));
  EXPECT_EQ(decoded.comparator_name, edit.comparator_name);
  EXPECT_EQ(decoded.log_number, edit.log_number);
  EXPECT_EQ(decoded.next_file_number, edit.next_file_number);
  EXPECT_EQ(decoded.last_sequence, edit.last_sequence);
  EXPECT_EQ(decoded.deleted_files, edit.deleted_files);
  EXPECT_EQ(decoded.new_logs, edit.new_logs);
  EXPECT_EQ(decoded.closed_logs, edit.closed_logs);
  ASSERT_EQ(decoded.new_files.size(), 2u);
  for (size_t i = 0; i < 2; ++i) {
    const auto& [level, meta] = decoded.new_files[i];
    EXPECT_EQ(level, edit.new_files[i].first);
    EXPECT_EQ(meta.number, edit.new_files[i].second.number);
    EXPECT_EQ(meta.file_size, edit.new_files[i].second.file_size);
    EXPECT_EQ(meta.num_entries, edit.new_files[i].second.num_entries);
    EXPECT_EQ(meta.smallest, edit.new_files[i].second.smallest);
    EXPECT_EQ(meta.largest, edit.new_files[i].second.largest);
  }
  EXPECT_EQ(Encode(decoded), Encode(edit));
}

TEST(VersionEditTest, DecodeReplacesPreviousContents) {
  VersionEdit edit;
  edit.log_number = FileNumber(3);
  edit.AddFile(0, Meta(4, "a", "b"));
  VersionEdit other;
  other.last_sequence = 9;
  ASSERT_OK(edit.DecodeFrom(Encode(other)));
  EXPECT_FALSE(edit.log_number.has_value());
  EXPECT_TRUE(edit.new_files.empty());
  EXPECT_EQ(edit.last_sequence, 9u);
}

// A prefix that ends inside a field is Corruption; one that ends at a field
// boundary is the shorter edit.
TEST(VersionEditTest, EveryPrefixIsCorruptionOrAShorterEdit) {
  VersionEdit edit;
  edit.comparator_name = "cmp";
  edit.log_number = FileNumber(200);
  edit.DeleteFile(1, FileNumber(9));
  edit.AddFile(0, Meta(10, "abc", "abd"));
  const std::string full = Encode(edit);
  int boundaries = 0;
  for (size_t n = 0; n < full.size(); ++n) {
    VersionEdit decoded;
    const Status s = decoded.DecodeFrom(full.substr(0, n));
    if (s.ok()) {
      EXPECT_EQ(Encode(decoded), full.substr(0, n)) << n;
      ++boundaries;
    } else {
      EXPECT_CORRUPTION(s) << n << ": " << s.to_string();
    }
  }
  EXPECT_EQ(boundaries, 4);  // empty, and after each of the first 3 fields
}

TEST(VersionEditTest, UnknownTagIsCorruption) {
  VersionEdit decoded;
  for (const std::string& input :
       {std::string("\x00", 1), std::string("\x09\x01"),
        std::string("\x80\x80\x80\x80\x10")}) {
    EXPECT_CORRUPTION(decoded.DecodeFrom(input));
  }
}

// Each field with a number: the largest valid one, and one more.
TEST(VersionEditTest, NumbersAboveTheirLimitAreCorruption) {
  struct Field {
    const char* name;
    std::string before;  // the tag, and what precedes the number
    std::string after;
    uint64_t max;
  };
  const std::string key = MakeInternalKey("k", 1, kTypeValue);
  const std::string file_rest =
      std::string("\x01\x01", 2) + "\x09" + key + "\x09" + key;
  const std::vector<Field> fields = {
      {"log number", "\x02", "", kMaxFileNumber},
      {"next file number", "\x03", "", kMaxFileNumber},
      {"last sequence", "\x04", "", kMaxSequenceNumber},
      {"deleted file", "\x05\x01", "", kMaxFileNumber},
      {"new file", "\x06\x01", file_rest, kMaxFileNumber},
      {"new log", "\x07", "", kMaxFileNumber},
      {"closed log", "\x08", "\x05", kMaxFileNumber},
  };
  for (const Field& field : fields) {
    auto encode = [&](uint64_t number) {
      std::string varint;
      PutVarint64(&varint, number);
      return field.before + varint + field.after;
    };
    VersionEdit decoded;
    EXPECT_OK(decoded.DecodeFrom(encode(field.max))) << field.name;
    EXPECT_CORRUPTION(decoded.DecodeFrom(encode(field.max + 1))) << field.name;
    EXPECT_CORRUPTION(decoded.DecodeFrom(encode(UINT64_MAX))) << field.name;
  }
}

// The key range of a file: the type byte of either key must be known.
TEST(VersionEditTest, NewFileKeyWithAnUnknownTypeIsCorruption) {
  for (const bool damage_largest : {false, true}) {
    VersionEdit edit;
    FileMetaData meta = Meta(4, "a", "b");
    std::string& key = damage_largest ? meta.largest : meta.smallest;
    key[key.size() - kTagSize] = 3;  // the tag is little endian: type first
    edit.AddFile(0, meta);
    VersionEdit decoded;
    EXPECT_CORRUPTION(decoded.DecodeFrom(Encode(edit))) << damage_largest;
  }
}

TEST(VersionEditTest, LevelOutOfRangeIsCorruption) {
  VersionEdit decoded;
  EXPECT_CORRUPTION(decoded.DecodeFrom(std::string("\x05\x07\x01")));
  VersionEdit edit;
  edit.AddFile(1, Meta(4, "a", "b"));
  std::string encoded = Encode(edit);
  encoded[1] = kNumLevels;  // the level byte of the new file
  EXPECT_CORRUPTION(decoded.DecodeFrom(encoded));
  encoded[1] = kNumLevels - 1;
  EXPECT_OK(decoded.DecodeFrom(encoded));
}

TEST(VersionEditTest, NewFileWithKeyShorterThanTagIsCorruption) {
  VersionEdit edit;
  FileMetaData m = Meta(4, "a", "b");
  m.smallest = "abc";  // 3 bytes: no room for the 8-byte tag
  edit.AddFile(0, m);
  VersionEdit decoded;
  EXPECT_CORRUPTION(decoded.DecodeFrom(Encode(edit)));
}

// Keys of an empty user key are just the tag; one byte less is corrupt.
TEST(VersionEditTest, NewFileKeysOfTheTagSizeAreAccepted) {
  FileMetaData m = Meta(4, "", "");
  VersionEdit edit;
  edit.AddFile(0, m);
  VersionEdit decoded;
  ASSERT_OK(decoded.DecodeFrom(Encode(edit)));
  ASSERT_EQ(decoded.new_files.size(), 1u);
  EXPECT_EQ(decoded.new_files[0].second.smallest, m.smallest);
  EXPECT_EQ(decoded.new_files[0].second.largest, m.largest);
  m.largest.pop_back();
  VersionEdit short_largest;
  short_largest.AddFile(0, m);
  EXPECT_CORRUPTION(decoded.DecodeFrom(Encode(short_largest)));
}

// ============================================================= VersionSet

class VersionSetTest : public ::testing::Test {
 protected:
  static constexpr const char* kDb = "/db";

  VersionSetTest() : env_(NewMemEnv()), icmp_(BytewiseComparator()) {
    options_.env = env_.get();
    EXPECT_OK(env_->CreateDir(kDb));
  }

  std::unique_ptr<VersionSet> NewSet(Env* env = nullptr) {
    if (env == nullptr) {
      env = env_.get();
    }
    return std::make_unique<VersionSet>(
        kDb, env, options_,
        std::make_shared<const ReadResources>(options_, env));
  }
  // A new database, recovered.
  std::unique_ptr<VersionSet> CreateAndRecover() {
    auto set = NewSet();
    EXPECT_OK(set->CreateNew());
    EXPECT_OK(set->Recover());
    return set;
  }
  TableOptions TableOpts() const {
    return TableOptions::ForEngine(options_, &icmp_);
  }
  FileMetaData Table(uint64_t number,
                     const std::vector<test::InternalEntry>& entries) {
    return test::BuildInternalTable(env_.get(), kDb, TableOpts(), number,
                                    entries);
  }
  std::string Read(const std::string& fname) {
    std::string contents;
    EXPECT_OK(ReadFileToString(env_.get(), fname, &contents));
    return contents;
  }
  void Write(const std::string& fname, const std::string& contents) {
    ASSERT_OK(WriteStringToFile(env_.get(), contents, fname, true));
  }
  // A manifest made of the given records, named by CURRENT.
  void WriteManifest(const std::vector<VersionEdit>& edits) {
    std::unique_ptr<WritableFile> file;
    ASSERT_OK(
        env_->NewWritableFile(ManifestFileName(kDb, FileNumber(1)), &file));
    wal::Writer writer(file.get());
    for (const auto& e : edits) {
      ASSERT_OK(writer.AddPut("", Encode(e)));
    }
    ASSERT_OK(file->Close());
    Write(CurrentFileName(kDb), "MANIFEST-000001\n");
  }
  VersionEdit Header() const {
    VersionEdit e;
    e.comparator_name = BytewiseComparator()->Name();
    e.log_number = FileNumber(0);
    e.next_file_number = FileNumber(2);
    e.last_sequence = 0;
    return e;
  }

  std::unique_ptr<Env> env_;
  InternalKeyComparator icmp_;
  Options options_;
};

TEST_F(VersionSetTest, CreateNewWritesManifestAndCurrent) {
  auto set = NewSet();
  ASSERT_OK(set->CreateNew());
  EXPECT_EQ(Read(CurrentFileName(kDb)), "MANIFEST-000001\n");
  EXPECT_EQ(test::ListDir(env_.get(), kDb),
            (std::vector<std::string>{"CURRENT", "MANIFEST-000001"}));
  auto recovered = NewSet();
  ASSERT_OK(recovered->Recover());
  EXPECT_EQ(recovered->current()->NumFiles(0), 0u);
  EXPECT_EQ(recovered->current()->NumFiles(1), 0u);
  EXPECT_EQ(recovered->last_sequence(), 0u);
  EXPECT_EQ(recovered->log_number(), FileNumber(0));
  EXPECT_EQ(recovered->manifest_number(), FileNumber(1));
  EXPECT_GT(recovered->NewFileNumber(), FileNumber(1));
}

TEST_F(VersionSetTest, AppliedEditsAreRecovered) {
  auto set = CreateAndRecover();
  const FileMetaData l0 = Table(5, {PutEntry("b", 2, "v")});
  const FileMetaData l1 =
      Table(6, {PutEntry("a", 1, "v"), PutEntry("c", 1, "v")});
  VersionEdit edit;
  edit.AddFile(0, l0);
  edit.AddFile(1, l1);
  edit.log_number = FileNumber(3);
  set->SetLastSequence(42);
  ASSERT_OK(set->LogAndApply(&edit));
  EXPECT_EQ(set->current()->NumFiles(0), 1u);
  EXPECT_EQ(set->current()->NumFiles(1), 1u);

  auto recovered = NewSet();
  ASSERT_OK(recovered->Recover());
  const auto v = recovered->current();
  ASSERT_EQ(v->NumFiles(0), 1u);
  ASSERT_EQ(v->NumFiles(1), 1u);
  EXPECT_EQ(v->files[0][0]->meta().number, FileNumber(5));
  EXPECT_EQ(v->files[1][0]->meta().number, FileNumber(6));
  EXPECT_EQ(v->files[1][0]->meta().smallest, l1.smallest);
  EXPECT_EQ(recovered->last_sequence(), 42u);
  EXPECT_EQ(recovered->log_number(), FileNumber(3));
  // Numbers are never reused: above every table and manifest.
  const FileNumber next = recovered->NewFileNumber();
  EXPECT_GT(next, FileNumber(6));
  EXPECT_GT(next, set->manifest_number());
}

TEST_F(VersionSetTest, DeletedFilesStayDeletedAfterRecovery) {
  auto set = CreateAndRecover();
  VersionEdit add;
  add.AddFile(0, Table(5, {PutEntry("a", 1, "v")}));
  add.AddFile(0, Table(6, {PutEntry("b", 2, "v")}));
  ASSERT_OK(set->LogAndApply(&add));
  VersionEdit del;
  del.DeleteFile(0, FileNumber(5));
  ASSERT_OK(set->LogAndApply(&del));

  auto recovered = NewSet();
  ASSERT_OK(recovered->Recover());
  ASSERT_EQ(recovered->current()->NumFiles(0), 1u);
  EXPECT_EQ(recovered->current()->files[0][0]->meta().number, FileNumber(6));
}

// Level 0 is newest first, whatever the order of the edits.
TEST_F(VersionSetTest, Level0IsOrderedNewestFirst) {
  auto set = CreateAndRecover();
  for (uint64_t n : {7, 5, 9}) {
    VersionEdit e;
    e.AddFile(0, Table(n, {PutEntry("k", n, "v")}));
    ASSERT_OK(set->LogAndApply(&e));
  }
  const auto& l0 = set->current()->files[0];
  ASSERT_EQ(l0.size(), 3u);
  EXPECT_EQ(l0[0]->meta().number, FileNumber(9));
  EXPECT_EQ(l0[2]->meta().number, FileNumber(5));
  auto recovered = NewSet();
  ASSERT_OK(recovered->Recover());
  EXPECT_EQ(recovered->current()->files[0][0]->meta().number, FileNumber(9));
}

TEST_F(VersionSetTest, EachSessionStartsANewManifest) {
  auto first = CreateAndRecover();
  VersionEdit e1;
  e1.AddFile(0, Table(5, {PutEntry("a", 1, "v")}));
  ASSERT_OK(first->LogAndApply(&e1));
  const FileNumber m1 = first->manifest_number();
  EXPECT_GT(m1, FileNumber(1));

  auto second = NewSet();
  ASSERT_OK(second->Recover());
  VersionEdit e2;
  e2.AddFile(0, Table(9, {PutEntry("b", 2, "v")}));
  ASSERT_OK(second->LogAndApply(&e2));
  EXPECT_GT(second->manifest_number(), m1);
  const std::string newest = ManifestFileName(kDb, second->manifest_number());
  EXPECT_EQ(Read(CurrentFileName(kDb)),
            newest.substr(std::string(kDb).size() + 1) + "\n");

  auto third = NewSet();
  ASSERT_OK(third->Recover());
  EXPECT_EQ(third->current()->NumFiles(0), 2u);
}

TEST_F(VersionSetTest, OverlappingLevel1FilesAreRejected) {
  auto set = CreateAndRecover();
  VersionEdit e1;
  e1.AddFile(1, Table(5, {PutEntry("a", 1, "v"), PutEntry("m", 1, "v")}));
  ASSERT_OK(set->LogAndApply(&e1));
  VersionEdit e2;
  e2.AddFile(1, Table(6, {PutEntry("k", 2, "v"), PutEntry("z", 2, "v")}));
  EXPECT_CORRUPTION(set->LogAndApply(&e2));
  EXPECT_EQ(set->current()->NumFiles(1), 1u);  // unchanged
  auto recovered = NewSet();
  ASSERT_OK(recovered->Recover());
  EXPECT_EQ(recovered->current()->NumFiles(1), 1u);
}

// The edits of one session are appended to one manifest.
TEST_F(VersionSetTest, EditsOfOneSessionShareAManifest) {
  auto set = CreateAndRecover();
  VersionEdit e1;
  e1.AddFile(0, Table(5, {PutEntry("a", 1, "v")}));
  ASSERT_OK(set->LogAndApply(&e1));
  VersionEdit e2;
  e2.AddFile(0, Table(6, {PutEntry("b", 2, "v")}));
  ASSERT_OK(set->LogAndApply(&e2));
  int manifests = 0;
  for (const auto& name : test::ListDir(env_.get(), kDb)) {
    manifests += name.starts_with("MANIFEST-") ? 1 : 0;
  }
  EXPECT_EQ(manifests, 2);  // CreateNew's and this session's
}

// A file number named by an applied edit is not handed out again.
TEST_F(VersionSetTest, NumbersOfAppliedFilesAreNotReused) {
  auto set = CreateAndRecover();
  VersionEdit edit;
  edit.AddFile(0, Table(9, {PutEntry("a", 1, "v")}));
  ASSERT_OK(set->LogAndApply(&edit));
  EXPECT_GT(set->NewFileNumber().value, 9u);
}

// The same for the number of a log that an edit starts.
TEST_F(VersionSetTest, NumbersOfStartedLogsAreNotReused) {
  auto set = CreateAndRecover();
  VersionEdit edit;
  edit.new_logs.push_back(FileNumber(50));
  ASSERT_OK(set->LogAndApply(&edit));
  EXPECT_GT(set->NewFileNumber().value, 50u);
}

TEST_F(VersionSetTest, UsedNumberIsNotHandedOut) {
  auto set = CreateAndRecover();
  const uint64_t next = set->NewFileNumber().value + 1;
  set->MarkFileNumberUsed(FileNumber(next - 1));  // it already is
  set->MarkFileNumberUsed(FileNumber(next));
  EXPECT_EQ(set->NewFileNumber(), FileNumber(next + 1));
  set->MarkFileNumberUsed(FileNumber(3));  // an old one changes nothing
  EXPECT_EQ(set->NewFileNumber(), FileNumber(next + 2));
}

// After recovery, file numbers go on from the manifest's next file number.
TEST_F(VersionSetTest, RecoveryContinuesAtTheNextFileNumber) {
  VersionEdit header = Header();
  header.next_file_number = FileNumber(7);
  WriteManifest({header});
  auto set = NewSet();
  ASSERT_OK(set->Recover());
  EXPECT_EQ(set->NewFileNumber(), FileNumber(7));
}

TEST_F(VersionSetTest, DeletingAFileThatIsNotLiveIsRejected) {
  auto set = CreateAndRecover();
  VersionEdit e;
  e.DeleteFile(0, FileNumber(77));
  EXPECT_INVALID_ARGUMENT(set->LogAndApply(&e));
}

TEST_F(VersionSetTest, OtherComparatorIsInvalidArgument) {
  CreateAndRecover();
  static const test::ReverseComparator reverse;
  Options options = options_;
  options.comparator = &reverse;
  VersionSet set(kDb, env_.get(), options,
                 std::make_shared<const ReadResources>(options, env_.get()));
  const Status s = set.Recover();
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find("lsm.BytewiseComparator"), std::string::npos);
}

TEST_F(VersionSetTest, MalformedCurrentIsCorruption) {
  CreateAndRecover();
  for (const std::string& contents :
       {std::string(""), std::string("garbage\n"),
        std::string("MANIFEST-000001"), std::string("000005.log\n"),
        std::string("MANIFEST-000001\nMANIFEST-000002\n")}) {
    Write(CurrentFileName(kDb), contents);
    EXPECT_CORRUPTION(NewSet()->Recover()) << contents;
  }
}

TEST_F(VersionSetTest, MissingCurrentIsNotFound) {
  EXPECT_NOT_FOUND(NewSet()->Recover());
}

TEST_F(VersionSetTest, CurrentNamingAMissingManifestIsCorruption) {
  CreateAndRecover();
  Write(CurrentFileName(kDb), "MANIFEST-000099\n");
  EXPECT_CORRUPTION(NewSet()->Recover());
}

TEST_F(VersionSetTest, MissingOrResizedTableIsCorruption) {
  auto set = CreateAndRecover();
  VersionEdit e;
  e.AddFile(0, Table(5, {PutEntry("a", 1, "v")}));
  ASSERT_OK(set->LogAndApply(&e));
  set.reset();
  const std::string table = TableFileName(kDb, FileNumber(5));
  const std::string contents = Read(table);

  Write(table, contents + "x");
  EXPECT_CORRUPTION(NewSet()->Recover());
  ASSERT_OK(env_->RemoveFile(table));
  const Status s = NewSet()->Recover();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("missing, but the manifest names it"),
            std::string::npos);
}

TEST_F(VersionSetTest, EveryChangedByteOfTheManifestIsDetected) {
  auto set = CreateAndRecover();
  VersionEdit e;
  e.AddFile(0, Table(5, {PutEntry("a", 1, "v")}));
  ASSERT_OK(set->LogAndApply(&e));
  const std::string manifest = ManifestFileName(kDb, set->manifest_number());
  set.reset();
  const std::string contents = Read(manifest);
  for (size_t i = 0; i < contents.size(); ++i) {
    std::string damaged = contents;
    damaged[i] = static_cast<char>(damaged[i] ^ 0x40);
    Write(manifest, damaged);
    const Status s = NewSet()->Recover();
    EXPECT_TRUE(s.is_corruption() || s.is_not_supported())
        << "byte " << i << ": " << s.to_string();
  }
}

// An edit is the value of a put with an empty key.
TEST_F(VersionSetTest, ManifestRecordThatIsNotAnEditIsCorruption) {
  for (const bool put : {false, true}) {
    std::unique_ptr<WritableFile> file;
    ASSERT_OK(
        env_->NewWritableFile(ManifestFileName(kDb, FileNumber(1)), &file));
    wal::Writer writer(file.get());
    ASSERT_OK(writer.AddPut("", Encode(Header())));
    ASSERT_OK(put ? writer.AddPut("x", "") : writer.AddDelete("x"));
    ASSERT_OK(file->Close());
    Write(CurrentFileName(kDb), "MANIFEST-000001\n");
    EXPECT_CORRUPTION(NewSet()->Recover()) << put;
  }
}

TEST_F(VersionSetTest, ManifestDeletingAFileThatIsNotLiveIsCorruption) {
  VersionEdit del;
  del.DeleteFile(0, FileNumber(9));
  WriteManifest({Header(), del});
  EXPECT_CORRUPTION(NewSet()->Recover());
}

// A manifest whose records are intact, but none of them has one of the
// counters.
TEST_F(VersionSetTest, ManifestThatLacksACounterIsCorruption) {
  const std::function<void(VersionEdit*)> remove[] = {
      [](VersionEdit* e) { e->log_number.reset(); },
      [](VersionEdit* e) { e->next_file_number.reset(); },
      [](VersionEdit* e) { e->last_sequence.reset(); },
  };
  const FileMetaData table = Table(5, {PutEntry("a", 1, "v")});
  VersionEdit later;
  later.DeleteFile(0, FileNumber(5));
  for (size_t i = 0; i < std::size(remove); ++i) {
    VersionEdit first = Header();
    remove[i](&first);
    first.AddFile(0, table);
    WriteManifest({first, later});
    const Status s = NewSet()->Recover();
    EXPECT_CORRUPTION(s) << "counter " << i;
    EXPECT_NE(s.message().find("MANIFEST-000001: "), std::string::npos) << s;
  }
  WriteManifest({});
  EXPECT_CORRUPTION(NewSet()->Recover());
}

// What only a manifest in an object store names, in the first of two edits:
// the second, which lacks it, does not take it back.
TEST_F(VersionSetTest, ManifestOfAnObjectStoreInADirectoryIsCorruption) {
  const std::function<void(VersionEdit*)> add[] = {
      [](VersionEdit* e) {
        e->writer = WriterTag{1, "w"};
      },
      [](VersionEdit* e) { e->wal_start = 1; },
      [](VersionEdit* e) {
        e->garbage.push_back(GarbageEntry{GarbageKind::kTable, 7, 7, 0});
      },
      [](VersionEdit* e) {
        e->origins.push_back(Origin{1, "p/", "a"});
      },
  };
  VersionEdit later;
  later.last_sequence = 1;
  WriteManifest({Header(), later});
  EXPECT_OK(NewSet()->Recover());
  for (size_t i = 0; i < std::size(add); ++i) {
    VersionEdit first = Header();
    add[i](&first);
    WriteManifest({first, later});
    EXPECT_CORRUPTION(NewSet()->Recover()) << "field " << i;
  }
}

TEST_F(VersionSetTest, ManifestWithTwoIdsOfTheTableStoreIsCorruption) {
  VersionEdit first = Header();
  first.table_store_id = "a";
  VersionEdit later;
  later.table_store_id = "b";
  WriteManifest({first, later});
  const Status s = NewSet()->Recover();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find("two ids"), std::string::npos) << s;
}

// ------------------------------------------- VersionSet without a directory

class DisklessVersionSetTest : public ::testing::Test {
 protected:
  static constexpr const char* kTables = "p/sst";

  DisklessVersionSetTest() : store_(NewMemObjectStore()) {
    options_.object_store = store_.get();
    options_.object_prefix = "p/";
    resources_ = std::make_shared<const ReadResources>(options_, Env::Default(),
                                                       kTables, true);
    EXPECT_OK(resources_->env->CreateDir(kTables));
    set_ = std::make_unique<VersionSet>(kTables, resources_->env, options_,
                                        resources_, true);
    EXPECT_OK(set_->TakeOver(true, false));
  }

  std::unique_ptr<ObjectStore> store_;
  Options options_;
  std::shared_ptr<const ReadResources> resources_;
  std::unique_ptr<VersionSet> set_;
};

TEST_F(DisklessVersionSetTest, EditThatMovesTheWalStartNamesTheLastWrite) {
  VersionEdit edit;
  edit.wal_start = 5;
  EXPECT_INVALID_ARGUMENT(set_->LogAndApply(&edit));
  EXPECT_EQ(set_->wal_start(), 1u);
  edit.last_sequence = 3;
  EXPECT_OK(set_->LogAndApply(&edit));
  EXPECT_EQ(set_->wal_start(), 5u);
}

// Of the garbage, confirmed or not, the entries of the tables named start
// their delay again, and no other one.
TEST_F(DisklessVersionSetTest, RenewedAreTheEntriesOfTheTablesNamedOnly) {
  const TableOptions table_options =
      TableOptions::ForEngine(options_, &resources_->icmp);
  VersionEdit add;
  for (const uint64_t number : {5, 6}) {
    add.AddFile(
        0, test::BuildInternalTable(resources_->env, kTables, table_options,
                                    number, {PutEntry("k", number, "v")}));
  }
  ASSERT_OK(set_->LogAndApply(&add));
  set_->ConfirmGarbage(set_->object_manifest());
  VersionEdit drop;  // makes unconfirmed garbage of both
  drop.DeleteFile(0, FileNumber(5));
  drop.DeleteFile(0, FileNumber(6));
  ASSERT_OK(set_->LogAndApply(&drop));
  set_->SetGarbage({GarbageEntry{GarbageKind::kTable, 3, 3, 1},
                    GarbageEntry{GarbageKind::kTable, 4, 4, 1},
                    GarbageEntry{GarbageKind::kManifest, 3, 3, 1}});

  constexpr uint64_t kLater = uint64_t{1} << 60;
  set_->RenewTableGarbage({3, 5}, kLater);
  set_->ConfirmGarbage(set_->object_manifest());
  size_t tables = 0;
  for (const GarbageEntry& entry : set_->garbage()) {
    const bool table = entry.kind == GarbageKind::kTable;
    tables += table ? 1 : 0;
    EXPECT_EQ(entry.since_ms == kLater,
              table && (entry.first == 3 || entry.first == 5))
        << entry.first;
  }
  EXPECT_EQ(tables, 4u);
}

// A counter that a later edit lacks keeps its value.
TEST_F(VersionSetTest, LaterEditWithoutCountersKeepsTheirValues) {
  VersionEdit first = Header();
  first.log_number = FileNumber(7);
  first.next_file_number = FileNumber(50);
  first.last_sequence = 99;
  VersionEdit later;
  later.AddFile(0, Table(5, {PutEntry("a", 1, "v")}));
  WriteManifest({first, later});
  auto set = NewSet();
  ASSERT_OK(set->Recover());
  EXPECT_EQ(set->log_number(), FileNumber(7));
  EXPECT_EQ(set->last_sequence(), 99u);
  EXPECT_EQ(set->NewFileNumber(), FileNumber(50));
  EXPECT_EQ(set->current()->NumFiles(0), 1u);
}

TEST_F(VersionSetTest, ManifestAddingALiveTableIsCorruption) {
  const FileMetaData meta = Table(5, {PutEntry("a", 1, "v")});
  VersionEdit add;
  add.AddFile(0, meta);
  VersionEdit add_to_other_level;
  add_to_other_level.AddFile(1, meta);
  WriteManifest({Header(), add});
  EXPECT_OK(NewSet()->Recover());
  WriteManifest({Header(), add, add});
  EXPECT_CORRUPTION(NewSet()->Recover());
  WriteManifest({Header(), add, add_to_other_level});
  EXPECT_CORRUPTION(NewSet()->Recover());
}

// ------------------------------------------------- the logs of a manifest

VersionEdit LogEdit(std::vector<uint64_t> started,
                    std::vector<std::pair<uint64_t, uint64_t>> closed,
                    std::optional<uint64_t> log_number = std::nullopt) {
  VersionEdit e;
  for (const uint64_t number : started) {
    e.new_logs.push_back(FileNumber(number));
  }
  for (const auto& [number, size] : closed) {
    e.closed_logs.emplace_back(FileNumber(number), size);
  }
  if (log_number) {
    e.log_number = FileNumber(*log_number);
  }
  return e;
}

TEST_F(VersionSetTest, LiveLogsAreTheStartedOnesFromTheLogNumberOn) {
  WriteManifest({Header(), LogEdit({3}, {}, 3), LogEdit({5}, {{3, 100}}),
                 LogEdit({8}, {{5, 200}})});
  auto set = NewSet();
  ASSERT_OK(set->Recover());
  const LiveLogs all = {{FileNumber(3), 100},
                        {FileNumber(5), 200},
                        {FileNumber(8), std::nullopt}};
  EXPECT_EQ(set->live_logs(), all);
  EXPECT_GT(set->NewFileNumber(), FileNumber(8));  // their numbers are used

  // A flush: the log number moves, the logs below it are no longer live.
  auto edit = LogEdit({}, {}, 8);
  ASSERT_OK(set->LogAndApply(&edit));
  const LiveLogs last = {{FileNumber(8), std::nullopt}};
  EXPECT_EQ(set->live_logs(), last);
  auto reopened = NewSet();
  ASSERT_OK(reopened->Recover());
  EXPECT_EQ(reopened->live_logs(), last);
  EXPECT_EQ(reopened->log_number(), FileNumber(8));
}

// A new manifest starts with a snapshot, which names the live logs and the
// sizes of the closed ones.
TEST_F(VersionSetTest, LiveLogsSurviveANewManifest) {
  WriteManifest({Header(), LogEdit({3}, {}, 3), LogEdit({5}, {{3, 100}})});
  const LiveLogs logs = {{FileNumber(3), 100}, {FileNumber(5), std::nullopt}};
  for (int session = 0; session < 3; ++session) {
    auto set = NewSet();
    ASSERT_OK(set->Recover());
    EXPECT_EQ(set->live_logs(), logs) << session;
    VersionEdit edit;
    ASSERT_OK(set->LogAndApply(&edit));
  }
}

TEST_F(VersionSetTest, LogStartedOrClosedTwiceIsRefused) {
  const std::pair<const char*, VersionEdit> bad[] = {
      {"started twice", LogEdit({5}, {})},
      {"closed, but never started", LogEdit({}, {{4, 10}})},
      {"closed twice", LogEdit({}, {{3, 10}})},
  };
  const std::vector<VersionEdit> good = {Header(), LogEdit({3}, {}, 3),
                                         LogEdit({5}, {{3, 100}})};
  for (const auto& [name, edit] : bad) {
    // In a manifest: Corruption.
    std::vector<VersionEdit> edits = good;
    edits.push_back(edit);
    WriteManifest(edits);
    EXPECT_CORRUPTION(NewSet()->Recover()) << name;
    // From the engine: InvalidArgument, and nothing changes.
    WriteManifest(good);
    auto set = NewSet();
    ASSERT_OK(set->Recover());
    const LiveLogs before = set->live_logs();
    VersionEdit applied = edit;
    EXPECT_INVALID_ARGUMENT(set->LogAndApply(&applied)) << name;
    EXPECT_EQ(set->live_logs(), before) << name;
    ASSERT_OK(NewSet()->Recover()) << name;
  }
}

TEST_F(VersionSetTest, ManifestWithOverlappingLevel1IsCorruption) {
  VersionEdit e = Header();
  e.AddFile(1, Table(5, {PutEntry("a", 1, "v"), PutEntry("m", 1, "v")}));
  e.AddFile(1, Table(6, {PutEntry("k", 2, "v"), PutEntry("z", 2, "v")}));
  WriteManifest({e});
  EXPECT_CORRUPTION(NewSet()->Recover());
}

// Fail each file-system call of LogAndApply in turn (the first edit of a
// session also writes a new manifest and CURRENT). A failed edit changes
// nothing in memory; recovery afterwards succeeds and shows the edit or
// not; and the next edit in the same session succeeds.
// One record of the manifest describes many tables, with two keys of each.
// With enough tables and the longest keys it is larger than any record of a
// WAL. (A suite of its own: too slow to run for every mutant.)
class ManifestSizeTest : public VersionSetTest {};
TEST_F(ManifestSizeTest, RecordMayBeLargerThanTheLargestValue) {
  constexpr uint64_t kTables = kMaxValueSize / (2 * kMaxKeySize) + 1;
  const std::string tail(kMaxKeySize - test::NumberKey(0).size(), 'k');
  VersionEdit edit;
  for (uint64_t i = 0; i < kTables; ++i) {
    FileMetaData meta = Table(10 + i, {PutEntry("k", 1, "v")});
    meta.smallest = MakeInternalKey(test::NumberKey(i) + tail, 1, kTypeValue);
    meta.largest = meta.smallest;
    edit.AddFile(1, meta);
  }
  ASSERT_OK(CreateAndRecover()->LogAndApply(&edit));
  {
    auto set = NewSet();
    ASSERT_OK(set->Recover());
    EXPECT_EQ(set->current()->NumFiles(1), kTables);
    VersionEdit nothing;
    ASSERT_OK(set->LogAndApply(&nothing));  // after a snapshot of all tables
  }
  auto set = NewSet();
  ASSERT_OK(set->Recover());
  EXPECT_EQ(set->current()->NumFiles(1), kTables);
}

// CURRENT does not name the new manifest yet, so nobody would miss it.
TEST_F(VersionSetTest, ManifestThatCannotBeWrittenIsRemoved) {
  test::FaultInjectionEnv faulty(env_.get());
  for (const auto op :
       {test::FaultOp::kAppend, test::FaultOp::kSync, test::FaultOp::kClose}) {
    faulty.SetFailing(op, true);
    EXPECT_IO_ERROR(NewSet(&faulty)->CreateNew());
    faulty.ClearFaults();
    EXPECT_TRUE(test::ListDir(env_.get(), kDb).empty());
  }

  CreateAndRecover();
  const std::vector<std::string> files = test::ListDir(env_.get(), kDb);
  auto set = NewSet(&faulty);
  ASSERT_OK(set->Recover());
  for (const auto op : {test::FaultOp::kAppend, test::FaultOp::kSync}) {
    faulty.SetFailing(op, true);
    VersionEdit edit;
    EXPECT_IO_ERROR(set->LogAndApply(&edit));
    faulty.ClearFaults();
    EXPECT_EQ(test::ListDir(env_.get(), kDb), files);
  }
}

TEST_F(VersionSetTest, EveryFailedCallOfLogAndApplyIsRecoverable) {
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 200u);
    env_ = NewMemEnv();
    options_.env = env_.get();
    ASSERT_OK(env_->CreateDir(kDb));
    CreateAndRecover();
    const FileMetaData m5 = Table(5, {PutEntry("a", 1, "v")});
    const FileMetaData m6 = Table(6, {PutEntry("b", 2, "v")});
    test::FaultInjectionEnv faulty(env_.get());
    auto set = NewSet(&faulty);
    ASSERT_OK(set->Recover());

    faulty.FailNthCall(k);
    VersionEdit e1;
    e1.AddFile(0, m5);
    const Status s = set->LogAndApply(&e1);
    const bool injected = faulty.fault_injected();
    faulty.ClearFaults();
    if (!injected) {
      ASSERT_OK(s);
      break;
    }
    ASSERT_FALSE(s.ok()) << "call " << k;
    EXPECT_EQ(set->current()->NumFiles(0), 0u) << "call " << k;

    {
      auto recovered = NewSet();
      ASSERT_OK(recovered->Recover()) << "call " << k;
      EXPECT_LE(recovered->current()->NumFiles(0), 1u);
    }
    VersionEdit e2;
    e2.AddFile(0, m5);
    e2.AddFile(0, m6);
    ASSERT_OK(set->LogAndApply(&e2)) << "call " << k;
    auto recovered = NewSet();
    ASSERT_OK(recovered->Recover()) << "call " << k;
    EXPECT_EQ(recovered->current()->NumFiles(0), 2u) << "call " << k;
  }
  EXPECT_GT(k, 5u);  // the loop reached the manifest, CURRENT and SyncDir
}

// ================================================================ Version

class VersionTest : public VersionSetTest {
 protected:
  const ReadResources resources_{options_, env_.get()};

  std::shared_ptr<TableFile> Open(const FileMetaData& meta) {
    std::shared_ptr<TableFile> f;
    EXPECT_OK(
        TableFile::Open(env_.get(), kDb, TableOpts(), resources_, meta, &f));
    return f;
  }
  struct Answer {
    LookupResult result;
    std::string value;
    bool operator==(const Answer&) const = default;
  };
  Answer Get(const Version& v, const std::string& key,
             SequenceNumber seq = kMaxSequenceNumber) {
    Answer a{LookupResult::kNotPresent, ""};
    EXPECT_OK(
        v.Get(LookupKey(key, seq), BytewiseComparator(), &a.value, &a.result));
    return a;
  }
};

TEST_F(VersionTest, GetReadsLevel0NewestFirstThenLevel1) {
  Version v;
  v.files[0].push_back(
      Open(Table(7, {PutEntry("k", 7, "v7"), DeleteEntry("d", 6)})));
  v.files[0].push_back(
      Open(Table(5, {PutEntry("k", 5, "v5"), PutEntry("x", 4, "x4")})));
  v.files[1].push_back(
      Open(Table(2, {PutEntry("a", 1, "a1"), PutEntry("d", 1, "d1")})));
  v.files[1].push_back(
      Open(Table(3, {PutEntry("k", 2, "k2"), PutEntry("z", 2, "z2")})));
  ASSERT_OK(v.CheckInvariants(BytewiseComparator()));

  const Answer found_k{LookupResult::kFound, "v7"};
  EXPECT_EQ(Get(v, "k"), found_k);
  EXPECT_EQ(Get(v, "d").result, LookupResult::kDeleted);  // L0 tombstone wins
  EXPECT_EQ(Get(v, "x"), (Answer{LookupResult::kFound, "x4"}));
  EXPECT_EQ(Get(v, "a"), (Answer{LookupResult::kFound, "a1"}));
  EXPECT_EQ(Get(v, "z"), (Answer{LookupResult::kFound, "z2"}));
  EXPECT_EQ(Get(v, "e").result, LookupResult::kNotPresent);  // between L1 files
  EXPECT_EQ(Get(v, "zz").result, LookupResult::kNotPresent);
  EXPECT_EQ(Get(v, "").result, LookupResult::kNotPresent);
  // Older snapshots see older versions.
  EXPECT_EQ(Get(v, "k", 5), (Answer{LookupResult::kFound, "v5"}));
  EXPECT_EQ(Get(v, "k", 3), (Answer{LookupResult::kFound, "k2"}));
  EXPECT_EQ(Get(v, "k", 1).result, LookupResult::kNotPresent);
  EXPECT_EQ(Get(v, "d", 5), (Answer{LookupResult::kFound, "d1"}));
}

TEST_F(VersionTest, GetReadsOnlyTablesThatCanHoldTheKey) {
  options_.bloom_bits_per_key = 0;  // a filter would hide a wrong choice
  options_.block_cache_capacity = 0;
  test::FaultInjectionEnv counting(env_.get());
  const ReadResources resources(options_, &counting);
  auto open = [&](const FileMetaData& meta) {
    std::shared_ptr<TableFile> f;
    EXPECT_OK(
        TableFile::Open(&counting, kDb, TableOpts(), resources, meta, &f));
    return f;
  };
  Version v;
  v.files[0] = {open(Table(5, {PutEntry("p", 9, "v"), PutEntry("t", 8, "v")})),
                open(Table(4, {PutEntry("b", 7, "v"), PutEntry("d", 6, "v")}))};
  v.files[1] = {open(Table(2, {PutEntry("b", 2, "v"), PutEntry("g", 1, "v")})),
                open(Table(3, {PutEntry("p", 4, "v"), PutEntry("z", 3, "v")}))};
  const std::pair<const char*, uint64_t> reads[] = {
      {"a", 0}, {"c", 2}, {"f", 1}, {"m", 0}, {"q", 2}, {"x", 1}, {"zz", 0}};
  for (const auto& [key, expected] : reads) {
    counting.ResetCounters();
    EXPECT_EQ(Get(v, key).result, LookupResult::kNotPresent) << key;
    EXPECT_EQ(counting.random_reads(), expected) << key;
  }
}

TEST_F(VersionTest, CheckInvariantsFindsOverlapsAndBadOrder) {
  const auto a_m =
      Open(Table(2, {PutEntry("a", 1, "v"), PutEntry("m", 1, "v")}));
  const auto k_z =
      Open(Table(3, {PutEntry("k", 1, "v"), PutEntry("z", 1, "v")}));
  const auto n_z =
      Open(Table(4, {PutEntry("n", 1, "v"), PutEntry("z", 1, "v")}));
  {
    Version v;
    v.files[1] = {a_m, k_z};
    EXPECT_CORRUPTION(v.CheckInvariants(BytewiseComparator()));
  }
  {
    Version v;
    v.files[1] = {n_z, a_m};  // unsorted
    EXPECT_CORRUPTION(v.CheckInvariants(BytewiseComparator()));
  }
  {
    Version v;
    v.files[1] = {a_m, n_z};
    EXPECT_OK(v.CheckInvariants(BytewiseComparator()));
    v.files[0] = {a_m, k_z};  // oldest first
    EXPECT_CORRUPTION(v.CheckInvariants(BytewiseComparator()));
  }
}

TEST_F(VersionTest, CheckInvariantsFindsAnInvertedKeyRange) {
  FileMetaData meta = Table(2, {PutEntry("a", 1, "v"), PutEntry("m", 1, "v")});
  std::swap(meta.smallest, meta.largest);
  for (int level = 0; level < kNumLevels; ++level) {
    Version v;
    v.files[level] = {Open(meta)};
    EXPECT_CORRUPTION(v.CheckInvariants(BytewiseComparator())) << level;
  }
}

// Two Level-1 files that share a user key overlap, even at their ends.
TEST_F(VersionTest, Level1FilesSharingAUserKeyOverlap) {
  const auto a_m =
      Open(Table(2, {PutEntry("a", 1, "v"), PutEntry("m", 2, "v")}));
  const auto m_z =
      Open(Table(3, {PutEntry("m", 1, "v"), PutEntry("z", 1, "v")}));
  Version v;
  v.files[1] = {a_m, m_z};
  EXPECT_CORRUPTION(v.CheckInvariants(BytewiseComparator()));
}

TEST_F(VersionTest, TableTailCoversTheFilterAndTheIndex) {
  FileMetaData meta;
  meta.smallest = MakeInternalKey("a", 1, kTypeValue);
  meta.largest = MakeInternalKey(std::string(92, 'z'), 1, kTypeValue);
  TableOptions options(&icmp_, true);
  // 640,000 entries in 4096 blocks of 16 KiB: a filter of 800,000 bytes, and
  // at least a key of 100 bytes for each block.
  options.block_size = 16 << 10;
  meta.file_size = 64 << 20;
  meta.num_entries = 640000;
  EXPECT_GE(TableTailSize(options, meta), 800000u + 4096 * 100);
  EXPECT_LE(TableTailSize(options, meta), 800000u + 4096 * 160);
  // Exactly: 40 bytes for each block besides its key, a block more than the
  // size needs, and 1 KiB.
  EXPECT_EQ(TableTailSize(options, meta), 800000u + 4097 * 140 + 1024);
  std::swap(meta.smallest, meta.largest);  // the longer of the two counts
  EXPECT_EQ(TableTailSize(options, meta), 800000u + 4097 * 140 + 1024);
  options.bloom_bits_per_key = 0;
  EXPECT_GE(TableTailSize(options, meta), 4096u * 100);
  EXPECT_LE(TableTailSize(options, meta), 4096u * 160);

  // Never less than the least, more than the most, or more than the table.
  meta.num_entries = 1;
  meta.file_size = 1 << 20;
  EXPECT_EQ(TableTailSize(options, meta), kMinTableTail);
  meta.file_size = 1000;
  EXPECT_EQ(TableTailSize(options, meta), 1000u);
  options.bloom_bits_per_key = kMaxBloomBitsPerKey;
  meta.num_entries = UINT64_MAX;
  EXPECT_EQ(TableTailSize(options, meta), 1000u);
  meta.file_size = UINT64_MAX;
  EXPECT_EQ(TableTailSize(options, meta), kMaxTableTail);
}

TEST_F(VersionTest, FailedOpenLeavesNoTableFile) {
  const FileMetaData meta = Table(5, {PutEntry("a", 1, "v")});
  auto f = Open(meta);
  FileMetaData missing = meta;
  missing.number = FileNumber(9);
  EXPECT_CORRUPTION(
      TableFile::Open(env_.get(), kDb, TableOpts(), resources_, missing, &f));
  EXPECT_EQ(f, nullptr);
}

TEST_F(VersionTest, TableFileIsDeletedOnlyWhenObsoleteAndUnreferenced) {
  const FileMetaData meta = Table(5, {PutEntry("a", 1, "v")});
  const std::string fname = TableFileName(kDb, FileNumber(5));
  Open(meta).reset();
  EXPECT_TRUE(env_->FileExists(fname));  // not obsolete

  auto f = Open(meta);
  auto reader = f;  // e.g. an iterator's Version
  f->MarkObsolete();
  f.reset();
  EXPECT_TRUE(env_->FileExists(fname));
  reader.reset();
  EXPECT_FALSE(env_->FileExists(fname));
}

}  // namespace
}  // namespace lsm
