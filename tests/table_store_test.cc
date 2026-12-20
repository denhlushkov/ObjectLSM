// The parts of phase 3 below the engine (docs/OBJECT_STORE.md): the Env that
// keeps the tables of a database in an object store, and the prefix that a
// database claims.
#include "db/table_store.h"

#include <gtest/gtest.h>

#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "db/filename.h"
#include "fault_object_store.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::FaultInjectionObjectStore;
using test::ObjectOp;

constexpr const char* kDir = "/db";
constexpr const char* kPrefix = "dbs/one/";

std::string Table(uint64_t n) { return TableFileName(kDir, FileNumber(n)); }
std::string Temp(uint64_t n) { return TempFileName(kDir, FileNumber(n)); }
std::string Key(uint64_t n) { return TableObjectKey(kPrefix, FileNumber(n)); }

std::set<std::string> Keys(ObjectStore* store, const std::string& prefix) {
  std::vector<ObjectInfo> objects;
  EXPECT_OK(store->List(prefix, "", &objects));
  std::set<std::string> keys;
  for (const auto& o : objects) {
    keys.insert(o.key);
  }
  return keys;
}

class TableStoreEnvTest : public ::testing::Test {
 protected:
  TableStoreEnvTest()
      : base_(NewMemEnv()),
        store_(NewMemObjectStore()),
        faults_(store_.get()),
        env_(NewTableStoreEnv(base_.get(), kDir, &faults_, kPrefix)) {
    EXPECT_OK(base_->CreateDir(kDir));
  }

  // Writes a local .tmp file and renames it into table n.
  Status Publish(uint64_t n, std::string_view contents) {
    Status s = WriteStringToFile(env_.get(), contents, Temp(n), true);
    return s.ok() ? env_->RenameFile(Temp(n), Table(n)) : s;
  }

  std::string ReadTable(uint64_t n, uint64_t offset, size_t len) {
    std::unique_ptr<RandomAccessFile> file;
    EXPECT_OK(env_->NewRandomAccessFile(Table(n), &file));
    std::string scratch(len, '\0');
    std::string_view result;
    EXPECT_OK(file->Read(offset, len, &result, scratch.data()));
    return std::string(result);
  }

  std::unique_ptr<Env> base_;
  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore faults_;
  std::unique_ptr<Env> env_;
};

TEST_F(TableStoreEnvTest, KeysOfTheLayout) {
  EXPECT_EQ(TableObjectKey("p/", FileNumber(123)), "p/sst/000123.sst");
  EXPECT_EQ(TableObjectKey("", FileNumber(1234567)), "sst/1234567.sst");
  EXPECT_EQ(IdentityObjectKey("p/"), "p/IDENTITY");
  EXPECT_EQ(IdentityObjectKey(""), "IDENTITY");
}

TEST_F(TableStoreEnvTest, RenameUploadsTheTableAndRemovesTheLocalFile) {
  ASSERT_OK(Publish(7, "table seven"));
  std::string contents;
  ASSERT_OK(store_->Get(Key(7), &contents));
  EXPECT_EQ(contents, "table seven");
  EXPECT_FALSE(base_->FileExists(Temp(7)));
  EXPECT_FALSE(base_->FileExists(Table(7)));  // nothing local
  EXPECT_TRUE(env_->FileExists(Table(7)));
  uint64_t size = 0;
  ASSERT_OK(env_->GetFileSize(Table(7), &size));
  EXPECT_EQ(size, 11u);
  EXPECT_EQ(faults_.requests(ObjectOp::kWrite), 1u);
}

TEST_F(TableStoreEnvTest, UploadOfALargeTableRoundTrips) {
  Random rnd(5);
  const std::string big = test::RandomBytes(&rnd, (5u << 20) / 2);  // 2.5 MiB
  ASSERT_OK(Publish(8, big));
  std::string contents;
  ASSERT_OK(store_->Get(Key(8), &contents));
  EXPECT_EQ(contents, big);
  EXPECT_EQ(faults_.bytes_written(), big.size());
}

TEST_F(TableStoreEnvTest, ReadsAreRangesOfTheObject) {
  ASSERT_OK(Publish(3, "0123456789"));
  faults_.ResetCounters();
  EXPECT_EQ(ReadTable(3, 2, 5), "23456");
  EXPECT_EQ(ReadTable(3, 8, 5), "89");  // short at the end
  EXPECT_EQ(ReadTable(3, 10, 5), "");
  EXPECT_EQ(faults_.requests(ObjectOp::kRead), 3u);
  EXPECT_EQ(faults_.requests(ObjectOp::kGetSize), 0u);  // opening is free
}

TEST_F(TableStoreEnvTest, MissingTableIsNotFoundBySizeAndCorruptionByRead) {
  uint64_t size = 1;
  EXPECT_NOT_FOUND(env_->GetFileSize(Table(4), &size));
  EXPECT_FALSE(env_->FileExists(Table(4)));
  std::unique_ptr<RandomAccessFile> file;
  ASSERT_OK(env_->NewRandomAccessFile(Table(4), &file));
  char scratch[4];
  std::string_view result;
  const Status s = file->Read(0, 4, &result, scratch);
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(Key(4)), std::string::npos) << s;
}

TEST_F(TableStoreEnvTest, RemoveDeletesTheObjectAndIsIdempotent) {
  ASSERT_OK(Publish(5, "x"));
  ASSERT_OK(env_->RemoveFile(Table(5)));
  EXPECT_FALSE(env_->FileExists(Table(5)));
  EXPECT_OK(env_->RemoveFile(Table(5)));
}

TEST_F(TableStoreEnvTest, ExistingTableIsNotReplaced) {
  ASSERT_OK(Publish(6, "first"));
  ASSERT_OK(WriteStringToFile(env_.get(), "second", Temp(6), true));
  EXPECT_ALREADY_EXISTS(env_->RenameFile(Temp(6), Table(6)));
  std::string contents;
  ASSERT_OK(store_->Get(Key(6), &contents));
  EXPECT_EQ(contents, "first");
  EXPECT_TRUE(base_->FileExists(Temp(6)));  // the caller removes it
}

TEST_F(TableStoreEnvTest, FailedUploadPublishesNothing) {
  ASSERT_OK(WriteStringToFile(env_.get(), "data", Temp(9), true));
  faults_.SetFailing(ObjectOp::kWrite, true);
  EXPECT_IO_ERROR(env_->RenameFile(Temp(9), Table(9)));
  faults_.ClearFaults();
  EXPECT_FALSE(env_->FileExists(Table(9)));
  EXPECT_TRUE(base_->FileExists(Temp(9)));
}

TEST_F(TableStoreEnvTest, ChildrenAreTheFilesAndTheTablesOfThePrefix) {
  ASSERT_OK(WriteStringToFile(base_.get(), "", std::string(kDir) + "/CURRENT"));
  ASSERT_OK(
      WriteStringToFile(base_.get(), "", std::string(kDir) + "/000002.log"));
  ASSERT_OK(Publish(12, "t"));
  ASSERT_OK(Publish(10, "t"));
  // Objects that are not tables of this database.
  for (const char* key :
       {"dbs/one/IDENTITY", "dbs/one/sst/x/000011.sst", "dbs/one/sst/0011.sst",
        "dbs/one/sst/000011.log", "dbs/one/000011.sst",
        "dbs/other/sst/000011.sst", "dbs/one2/sst/000011.sst"}) {
    ASSERT_OK(store_->Put(key, "")) << key;
  }
  // A table both local and in the store is listed once.
  ASSERT_OK(WriteStringToFile(base_.get(), "", Table(10)));
  EXPECT_EQ(test::ListDir(env_.get(), kDir),
            (std::vector<std::string>{"000002.log", "000010.sst", "000012.sst",
                                      "CURRENT"}));
}

TEST_F(TableStoreEnvTest, OtherDirectoriesAndFilesStayLocal) {
  ASSERT_OK(base_->CreateDir("/other"));
  ASSERT_OK(WriteStringToFile(env_.get(), "local", "/other/000005.sst"));
  ASSERT_OK(
      WriteStringToFile(env_.get(), "log", std::string(kDir) + "/000005.log"));
  EXPECT_TRUE(base_->FileExists("/other/000005.sst"));
  EXPECT_TRUE(base_->FileExists(std::string(kDir) + "/000005.log"));
  EXPECT_EQ(test::ListDir(env_.get(), "/other"),
            std::vector<std::string>{"000005.sst"});
  EXPECT_TRUE(Keys(store_.get(), "").empty());
  // A name that is not exactly a table name is a local file.
  ASSERT_OK(
      WriteStringToFile(env_.get(), "x", std::string(kDir) + "/0005.sst"));
  EXPECT_TRUE(base_->FileExists(std::string(kDir) + "/0005.sst"));
}

TEST_F(TableStoreEnvTest, TablesAreNeverWrittenInPlace) {
  std::unique_ptr<WritableFile> w;
  EXPECT_NOT_SUPPORTED(env_->NewWritableFile(Table(1), &w));
  EXPECT_NOT_SUPPORTED(env_->NewAppendableFile(Table(1), &w));
  EXPECT_EQ(w, nullptr);
  std::unique_ptr<SequentialFile> r;
  EXPECT_NOT_SUPPORTED(env_->NewSequentialFile(Table(1), &r));
  ASSERT_OK(Publish(1, "x"));
  EXPECT_NOT_SUPPORTED(env_->RenameFile(Table(1), Temp(1)));
  EXPECT_NOT_SUPPORTED(env_->RenameFile(Table(1), Table(2)));
}

// ------------------------------------------------------------------ Prefix

TEST(ObjectPrefixTest, EmptyOrEndingInASlashAndShortEnough) {
  EXPECT_OK(CheckObjectPrefix(""));
  EXPECT_OK(CheckObjectPrefix("a/"));
  EXPECT_OK(CheckObjectPrefix("tenant 1/db.orders/"));
  EXPECT_INVALID_ARGUMENT(CheckObjectPrefix("a"));
  EXPECT_INVALID_ARGUMENT(CheckObjectPrefix("a/b"));
  EXPECT_INVALID_ARGUMENT(CheckObjectPrefix(std::string("a\x01/", 3)));
  EXPECT_INVALID_ARGUMENT(CheckObjectPrefix("\xff/"));
  // The longest key is a table with the largest number: "sst/" + 19 digits
  // + ".sst".
  const size_t longest = kMaxObjectKeySize - 27;
  EXPECT_OK(CheckObjectPrefix(std::string(longest - 1, 'p') + "/"));
  EXPECT_INVALID_ARGUMENT(CheckObjectPrefix(std::string(longest, 'p') + "/"));
}

TEST(DatabaseIdTest, IsThirtyTwoHexDigitsAndNew) {
  std::set<std::string> ids;
  for (int i = 0; i < 100; ++i) {
    const std::string id = NewDatabaseId();
    ASSERT_EQ(id.size(), 32u);
    EXPECT_EQ(id.find_first_not_of("0123456789abcdef"), std::string::npos);
    ids.insert(id);
  }
  EXPECT_EQ(ids.size(), 100u);
}

class ClaimTest : public ::testing::Test {
 protected:
  ClaimTest() : store_(NewMemObjectStore()), faults_(store_.get()) {}

  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore faults_;
};

TEST_F(ClaimTest, NewPrefixIsClaimedOnce) {
  ASSERT_OK(ClaimObjectPrefix(faults_, "p/", "id-a", false));
  std::string contents;
  ASSERT_OK(store_->Get("p/IDENTITY", &contents));
  EXPECT_EQ(contents, "id-a");
  faults_.ResetCounters();
  EXPECT_OK(ClaimObjectPrefix(faults_, "p/", "id-a", true));
  EXPECT_EQ(faults_.requests(ObjectOp::kRead), 1u);  // a read, no write
  EXPECT_EQ(faults_.requests(ObjectOp::kWrite), 0u);
}

TEST_F(ClaimTest, PrefixOfAnotherDatabaseIsRefused) {
  ASSERT_OK(ClaimObjectPrefix(faults_, "p/", "id-a", false));
  const Status s = ClaimObjectPrefix(faults_, "p/", "id-b", false);
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find("another database"), std::string::npos) << s;
  // Other prefixes are free, a nested one too.
  EXPECT_OK(ClaimObjectPrefix(faults_, "q/", "id-b", false));
  EXPECT_OK(ClaimObjectPrefix(faults_, "p/sub/", "id-b", false));
}

TEST_F(ClaimTest, MissingIdentityOfADatabaseWithTablesIsCorruption) {
  EXPECT_CORRUPTION(ClaimObjectPrefix(faults_, "p/", "id-a", true));
  EXPECT_TRUE(Keys(store_.get(), "").empty());  // nothing claimed
}

TEST_F(ClaimTest, PrefixWithTablesButNoIdentityIsRefused) {
  ASSERT_OK(store_->Put("p/sst/000007.sst", "a table of nobody"));
  const Status s = ClaimObjectPrefix(faults_, "p/", "id-a", false);
  EXPECT_INVALID_ARGUMENT(s);
  EXPECT_NE(s.message().find("p/sst/000007.sst"), std::string::npos) << s;
  EXPECT_EQ(Keys(store_.get(), ""), std::set<std::string>{"p/sst/000007.sst"});
  // Other objects of the prefix are no tables.
  ASSERT_OK(store_->Put("q/notes.txt", ""));
  EXPECT_OK(ClaimObjectPrefix(faults_, "q/", "id-a", false));
}

TEST_F(ClaimTest, RivalThatComesFirstWins) {
  faults_.SetHook([this](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kWrite && key == "p/IDENTITY") {
      ASSERT_OK(store_->Put(key, "rival", WriteMode::kIfAbsent));
    }
  });
  EXPECT_INVALID_ARGUMENT(ClaimObjectPrefix(faults_, "p/", "id-a", false));
}

TEST_F(ClaimTest, LostAnswerIsTakenUpByTheNextAttempt) {
  faults_.SetLoseAnswers(true);
  faults_.SetFailing(ObjectOp::kWrite, true);
  EXPECT_IO_ERROR(ClaimObjectPrefix(faults_, "p/", "id-a", false));
  faults_.ClearFaults();
  EXPECT_OK(ClaimObjectPrefix(faults_, "p/", "id-a", false));
}

TEST_F(ClaimTest, FailedRequestsAreErrors) {
  for (ObjectOp op : {ObjectOp::kRead, ObjectOp::kList, ObjectOp::kWrite}) {
    faults_.SetFailing(op, true);
    EXPECT_IO_ERROR(ClaimObjectPrefix(faults_, "p/", "id-a", false));
    faults_.ClearFaults();
  }
  EXPECT_OK(ClaimObjectPrefix(faults_, "p/", "id-a", false));
}

}  // namespace
}  // namespace lsm
