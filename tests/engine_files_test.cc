// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The directory of a database as an input of Open: files that are missing,
// cut or damaged, and files that belong to someone else.
//
// One rule for all of them: if Open succeeds, no acknowledged write is
// silently gone or changed (a read may return Corruption); if Open fails, it
// has changed no file. The one exception is the end of the newest WAL: a cut
// there looks exactly like a crash during the last writes.
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "db/filename.h"
#include "db/version_edit.h"
#include "engine_fixtures.h"
#include "fault_env.h"
#include "lsm/db.h"
#include "test_util.h"
#include "wal/log_format.h"
#include "wal/log_writer.h"

namespace lsm {
namespace {

using test::EngineTest;
using test::FileImage;
using test::FilesOfType;
using test::GetString;
using test::kDb;
using test::KVMap;
using test::LoadFiles;
using test::SaveFiles;
using test::ScanAll;
using test::TurnOffAutomaticCompaction;

class EngineFilesTest : public EngineTest {
 protected:
  // A closed database with every kind of file: two Level-1 tables, two
  // Level-0 tables, a closed WAL whose flush failed, and the newest WAL.
  // Each key says where it is stored.
  void SetUp() override {
    options_.target_file_size = 400;
    options_.block_size = 100;
    options_.env = &fault_;
    TurnOffAutomaticCompaction(&options_);
    Open();
    Put("level1-", 10, std::string(60, 'x'));
    ASSERT_OK(db_->CompactAll());
    Put("level0-a", 3, "v");
    ASSERT_OK(db_->FlushMemTable());
    Put("level0-b", 3, "v");
    ASSERT_OK(db_->FlushMemTable());
    Put("log-old", 3, "v");
    fault_.SetFaultSuffix(".tmp");
    fault_.SetFailing(test::FaultOp::kOpenWrite, true);
    ASSERT_IO_ERROR(db_->FlushMemTable());  // the new WAL is already there
    EXPECT_IO_ERROR(db_->Close());
    db_.reset();
    fault_.ClearFaults();
    AddWriteToTheNewestLog("log-new0", "v");
    AddWriteToTheNewestLog("log-new1", "v");
    options_.env = env_.get();

    saved_ = SaveFiles(env_.get(), kDb);
    ASSERT_EQ(FilesOfType(env_.get(), FileType::kWalFile).size(), 2u);
    ASSERT_GE(FilesOfType(env_.get(), FileType::kTableFile).size(), 4u);
    Open();
    ASSERT_EQ(ScanAll(db_.get()), model_);  // undamaged
    db_.reset();
  }

  // A fresh file system with the saved files, except as change makes it.
  void Restore(const std::function<void(FileImage*)>& change) {
    db_.reset();
    image_ = saved_;
    change(&image_);
    env_ = NewMemEnv();
    options_.env = env_.get();
    LoadFiles(env_.get(), kDb, image_);
  }

  // Opens the database and checks the rule at the top of this file.
  // may_lose says which keys may be absent.
  enum class Outcome { kRefused, kOpened };
  Outcome OpenAndCheck(const std::function<bool(const std::string&)>& may_lose =
                           [](const std::string&) { return false; }) {
    const Status s = TryOpen();
    if (!s.ok()) {
      EXPECT_TRUE(s.is_corruption() || s.is_not_supported()) << s;
      FileImage now = SaveFiles(env_.get(), kDb);
      now.erase("LOCK");  // Open creates it if it is missing
      image_.erase("LOCK");
      EXPECT_EQ(now, image_) << "the failed Open changed the files";
      return Outcome::kRefused;
    }
    for (const auto& [key, value] : model_) {
      const std::string got = Get(key);
      const bool as_written = got == value;
      const bool refused = got.starts_with("ERROR: Corruption");
      const bool lost = got == "NOT_FOUND" && may_lose(key);
      EXPECT_TRUE(as_written || refused || lost) << key << ": " << got;
    }
    return Outcome::kOpened;
  }

  std::string OldestLogName() const { return LogNames().front(); }
  std::string NewestLogName() const { return LogNames().back(); }

  KVMap model_;
  FileImage saved_;

 private:
  std::vector<std::string> LogNames() const {
    std::vector<std::string> names;
    for (const auto& [name, contents] : saved_) {
      if (name.ends_with(".log")) {
        names.push_back(name);
      }
    }
    return names;
  }
  void Put(const std::string& prefix, int n, const std::string& value) {
    for (int i = 0; i < n; ++i) {
      const std::string key = prefix + std::to_string(i);
      ASSERT_OK(db_->Put(key, value));
      model_[key] = value;
    }
  }
  // As an engine would have done after the switch to this log.
  void AddWriteToTheNewestLog(const std::string& key,
                              const std::string& value) {
    const std::string fname = test::NewestLog(env_.get());
    std::string log;
    ASSERT_OK(ReadFileToString(env_.get(), fname, &log));
    auto scratch = NewMemEnv();
    std::unique_ptr<WritableFile> file;
    ASSERT_OK(scratch->NewWritableFile("/log", &file));
    ASSERT_OK(wal::Writer(file.get()).AddPut(key, value));
    ASSERT_OK(file->Close());
    std::string one_record;
    ASSERT_OK(ReadFileToString(scratch.get(), "/log", &one_record));
    log += log.empty() ? one_record : one_record.substr(wal::kFileHeaderSize);
    ASSERT_OK(WriteStringToFile(env_.get(), log, fname));
    model_[key] = value;
  }

  FileImage image_;
};

// ========================================================== damaged files

TEST_F(EngineFilesTest, MissingFileIsCorruption) {
  for (const auto& [name, contents] : saved_) {
    SCOPED_TRACE("without " + name);
    Restore([&, n = name](FileImage* files) { files->erase(n); });
    EXPECT_EQ(OpenAndCheck(),
              name == "LOCK" ? Outcome::kOpened : Outcome::kRefused);
  }
}

// Every file cut at every length. Only the newest WAL may be shorter: what it
// lost are the last writes, never one from the middle.
TEST_F(EngineFilesTest, FileCutAtAnyLength) {
  for (const auto& [name, contents] : saved_) {
    const bool newest_log = name == NewestLogName();
    for (size_t length = 0; length < contents.size(); ++length) {
      SCOPED_TRACE(name + " cut to " + std::to_string(length) + " bytes");
      Restore([&, n = name](FileImage* files) { (*files)[n].resize(length); });
      const Outcome outcome = OpenAndCheck([&](const std::string& key) {
        return newest_log && key.starts_with("log-new");
      });
      if (newest_log) {
        EXPECT_EQ(outcome, Outcome::kOpened);
        if (db_ && Get("log-new0") == "NOT_FOUND") {
          EXPECT_EQ(Get("log-new1"), "NOT_FOUND");
        }
      }
      if (::testing::Test::HasFailure()) {
        return;  // one report is enough
      }
    }
  }
}

// One changed byte, anywhere in any file.
TEST_F(EngineFilesTest, AnyChangedByteOfAnyFileIsNoticed) {
  for (const auto& [name, contents] : saved_) {
    for (size_t i = 0; i < contents.size(); ++i) {
      SCOPED_TRACE("byte " + std::to_string(i) + " of " + name);
      const char flip = static_cast<char>(1 << (i % 8));
      Restore([&, n = name](FileImage* files) { (*files)[n][i] ^= flip; });
      const Outcome outcome = OpenAndCheck();
      if (!name.ends_with(".sst")) {
        // Tables are read when a lookup needs them; all else at Open.
        EXPECT_EQ(outcome, Outcome::kRefused);
      }
      if (::testing::Test::HasFailure()) {
        return;
      }
    }
  }
}

// A file that holds the contents of another file of its kind.
TEST_F(EngineFilesTest, SwappedFilesAreCorruption) {
  Restore([&](FileImage* files) {
    std::swap((*files)[OldestLogName()], (*files)[NewestLogName()]);
  });
  EXPECT_EQ(OpenAndCheck(), Outcome::kRefused);
}

TEST_F(EngineFilesTest, MessageNamesTheMissingLog) {
  Restore([&](FileImage* files) { files->erase(OldestLogName()); });
  const Status s = TryOpen();
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(OldestLogName()), std::string::npos) << s;
}

// A damaged database stays damaged, and can be repaired by putting the file
// back: the failed Open did not touch the rest.
TEST_F(EngineFilesTest, DatabaseOpensOnceTheMissingFileIsBack) {
  for (const std::string& name : {std::string("CURRENT"), OldestLogName()}) {
    Restore([&](FileImage* files) { files->erase(name); });
    EXPECT_CORRUPTION(TryOpen());
    EXPECT_CORRUPTION(TryOpen());
    ASSERT_OK(WriteStringToFile(env_.get(), saved_[name],
                                std::string(kDb) + "/" + name));
    Open();
    EXPECT_EQ(ScanAll(db_.get()), model_);
  }
}

// ============================================== missing CURRENT, new or not

TEST_F(EngineFilesTest, MissingCurrentIsCorruptionForEveryOpenMode) {
  for (const bool create_if_missing : {true, false}) {
    options_.create_if_missing = create_if_missing;
    Restore([](FileImage* files) { files->erase("CURRENT"); });
    EXPECT_EQ(OpenAndCheck(), Outcome::kRefused);
  }
}

// Logs alone, of a database that never flushed, or tables alone: neither is a
// new database, whose Open would delete them.
TEST_F(EngineFilesTest, OneKindOfFileWithoutCurrentIsCorruption) {
  for (const char* kind : {".log", ".sst"}) {
    SCOPED_TRACE(kind);
    Restore([&](FileImage* files) {
      std::erase_if(*files, [&](const auto& file) {
        return !file.first.ends_with(kind);
      });
    });
    EXPECT_EQ(OpenAndCheck(), Outcome::kRefused);
  }
}

// Another process creates a database and writes to it after this Open began
// and before it gets the lock: only what Open sees under the lock counts.
TEST_F(EngineTest, DatabaseThatAppearsBeforeTheLockIsKept) {
  fault_.SetLockHook([this] {
    Options options = options_;
    options.env = env_.get();
    std::unique_ptr<StorageEngine> other;
    ASSERT_OK(StorageEngine::Open(kDb, options, &other));
    ASSERT_OK(other->Put("k", "v"));
    ASSERT_OK(other->Close());
  });
  options_.env = &fault_;
  Open();
  EXPECT_EQ(Get("k"), "v");
}

// What a first Open leaves that failed before it wrote CURRENT: nothing was
// acknowledged yet, so the next one starts again.
TEST_F(EngineFilesTest, ManifestWithoutTablesAndLogsIsANewDatabase) {
  Restore([](FileImage* files) {
    *files = {{"MANIFEST-000001", (*files)["MANIFEST-000001"]},
              {"000001.tmp", "MANIFEST-0000"}};
  });
  Open();
  EXPECT_TRUE(ScanAll(db_.get()).empty());
  ASSERT_OK(db_->Put("k", "v"));
  Reopen();
  EXPECT_EQ(Get("k"), "v");
}

// The path is a file, or leads through one.
TEST_F(EngineTest, PathThatIsNotADirectoryIsIOError) {
  ASSERT_OK(WriteStringToFile(env_.get(), "contents", "/file"));
  for (const char* path : {"/file", "/file/db"}) {
    for (const bool create_if_missing : {true, false}) {
      Options options = options_;
      options.create_if_missing = create_if_missing;
      const Status s = StorageEngine::Open(path, options, &db_);
      EXPECT_FALSE(s.ok());
      EXPECT_FALSE(s.is_not_found()) << s;
      EXPECT_EQ(db_, nullptr);
    }
  }
  std::string contents;
  ASSERT_OK(ReadFileToString(env_.get(), "/file", &contents));
  EXPECT_EQ(contents, "contents");
}

TEST_F(EngineTest, PathMayEndWithASlash) {
  ASSERT_OK(StorageEngine::Open("/dir/", options_, &db_));
  ASSERT_OK(db_->Put("k", "v"));
  std::unique_ptr<StorageEngine> second;
  EXPECT_IO_ERROR(StorageEngine::Open("/dir", options_, &second));
  ASSERT_OK(db_->Close());
  ASSERT_OK(StorageEngine::Open("/dir", options_, &db_));
  EXPECT_EQ(Get("k"), "v");
}

// ========================================================== foreign files

// Names that the engine never writes, some of them close to its own. They are
// neither read nor deleted: not at Open, not by a flush or a compaction.
TEST_F(EngineFilesTest, FilesOfOtherProgramsAreIgnoredAndKept) {
  const std::vector<std::string> foreign = {"notes.txt",
                                            "app.log",
                                            "9.log",
                                            "5.tmp",
                                            "7.sst",
                                            "00009.log",
                                            "0000009.log",
                                            "000000.log",
                                            "000123",
                                            "000005.sst.bak",
                                            "000005.SST",
                                            "MANIFEST-old",
                                            "MANIFEST-1",
                                            "current",
                                            "CURRENT.bak",
                                            "-00009.log",
                                            "99999999999999999999.log"};
  Restore([&](FileImage* files) {
    for (const auto& name : foreign) {
      (*files)[name] = "longer than the header of a WAL file: " + name;
    }
  });
  Open();
  EXPECT_EQ(ScanAll(db_.get()), model_);
  ASSERT_OK(db_->Put("later", "v"));
  ASSERT_OK(db_->CompactAll());
  Reopen();
  for (const auto& name : foreign) {
    std::string contents;
    EXPECT_OK(
        ReadFileToString(env_.get(), std::string(kDb) + "/" + name, &contents));
    EXPECT_EQ(contents, "longer than the header of a WAL file: " + name);
  }
  EXPECT_EQ(Get("later"), "v");
}

// They do not make a directory a database either.
TEST_F(EngineTest, DirectoryWithForeignFilesIsANewDatabase) {
  ASSERT_OK(env_->CreateDir(kDb));
  ASSERT_OK(WriteStringToFile(env_.get(), "x", std::string(kDb) + "/9.log"));
  ASSERT_OK(WriteStringToFile(env_.get(), "x", std::string(kDb) + "/5.sst"));
  options_.error_if_exists = true;
  Open();
  EXPECT_TRUE(ScanAll(db_.get()).empty());
  EXPECT_TRUE(env_->FileExists(std::string(kDb) + "/9.log"));
}

// ============================================== databases of older versions

// Versions before this one did not name the logs in the manifest. Such a
// database opens, with all its logs, and is upgraded.
TEST_F(EngineTest, ManifestThatNamesNoLogsIsAccepted) {
  ASSERT_OK(env_->CreateDir(kDb));
  VersionEdit edit;
  edit.comparator_name = BytewiseComparator()->Name();
  edit.log_number = FileNumber(2);
  edit.next_file_number = FileNumber(5);
  edit.last_sequence = 0;
  std::string record;
  edit.EncodeTo(&record);
  std::unique_ptr<WritableFile> file;
  ASSERT_OK(env_->NewWritableFile(ManifestFileName(kDb, FileNumber(1)), &file));
  ASSERT_OK(wal::Writer(file.get()).AddPut("", record));
  ASSERT_OK(file->Close());
  ASSERT_OK(
      WriteStringToFile(env_.get(), "MANIFEST-000001\n", CurrentFileName(kDb)));
  for (const uint64_t number : {3, 4}) {
    ASSERT_OK(
        env_->NewWritableFile(WalFileName(kDb, FileNumber(number)), &file));
    wal::Writer writer(file.get());
    ASSERT_OK(writer.AddPut("k", std::to_string(number)));
    ASSERT_OK(writer.AddPut("from " + std::to_string(number), "v"));
    ASSERT_OK(file->Close());
  }
  Open();
  EXPECT_EQ(ScanAll(db_.get()),
            (KVMap{{"from 3", "v"}, {"from 4", "v"}, {"k", "4"}}));
  // Upgraded: a missing log is noticed from now on.
  ASSERT_OK(db_->Put("k", "5"));
  ASSERT_OK(db_->Close());
  ASSERT_OK(env_->RemoveFile(test::NewestLog(env_.get())));
  EXPECT_CORRUPTION(TryOpen());
}

}  // namespace
}  // namespace lsm
