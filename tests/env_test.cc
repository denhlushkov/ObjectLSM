// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The Env contract (lsm/env.h), checked with exact status codes against both
// implementations: the real file system and the in-memory one; then what
// only the real file system shows.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "fault_env.h"
#include "lsm/env.h"
#include "test_util.h"

namespace lsm {
namespace {

class EnvContractTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    if (GetParam()) {
      mem_env_ = NewMemEnv();
      env_ = mem_env_.get();
      dir_ = "/mem/envtest";
    } else {
      env_ = Env::Default();
      const auto stamp =
          std::chrono::steady_clock::now().time_since_epoch().count();
      dir_ = (std::filesystem::temp_directory_path() /
              ("lsm_env_test_" + std::to_string(stamp)))
                 .generic_string();
    }
    ASSERT_OK(env_->CreateDir(dir_));
  }

  void TearDown() override {
    if (!GetParam()) {
      std::error_code ec;
      std::filesystem::remove_all(dir_, ec);
    }
  }

  std::string Path(const std::string& name) const { return dir_ + "/" + name; }

  std::unique_ptr<Env> mem_env_;
  Env* env_ = nullptr;
  std::string dir_;
};

// ------------------------------------------------- the table of lsm/env.h

constexpr StatusCode kOk = StatusCode::kOk;
constexpr StatusCode kIOError = StatusCode::kIOError;
constexpr StatusCode kNotFound = StatusCode::kNotFound;

struct PathOfAKind {
  const char* kind;
  const char* path;
};
// Relative to a directory that holds the file "f" and the directory "d".
constexpr PathOfAKind kPathKinds[] = {{"file", "f"},
                                      {"directory", "d"},
                                      {"new name", "new"},
                                      {"missing parent", "no/x"},
                                      {"file as parent", "f/x"}};

struct ContractRow {
  const char* call;
  std::function<Status(Env*, const std::string& path)> run;
  StatusCode expected[std::size(kPathKinds)];
};

const std::vector<ContractRow>& ContractTable() {
  static const std::vector<ContractRow> rows = {
      {"NewSequentialFile",
       [](Env* env, const std::string& path) {
         std::unique_ptr<SequentialFile> file;
         Status s = env->NewSequentialFile(path, &file);
         EXPECT_EQ(file != nullptr, s.ok());
         return s;
       },
       {kOk, kIOError, kNotFound, kNotFound, kNotFound}},
      {"NewRandomAccessFile",
       [](Env* env, const std::string& path) {
         std::unique_ptr<RandomAccessFile> file;
         Status s = env->NewRandomAccessFile(path, &file);
         EXPECT_EQ(file != nullptr, s.ok());
         return s;
       },
       {kOk, kIOError, kNotFound, kNotFound, kNotFound}},
      {"NewWritableFile",
       [](Env* env, const std::string& path) {
         std::unique_ptr<WritableFile> file;
         Status s = env->NewWritableFile(path, &file);
         EXPECT_EQ(file != nullptr, s.ok());
         return s;
       },
       {kOk, kIOError, kOk, kNotFound, kNotFound}},
      {"NewAppendableFile",
       [](Env* env, const std::string& path) {
         std::unique_ptr<WritableFile> file;
         Status s = env->NewAppendableFile(path, &file);
         EXPECT_EQ(file != nullptr, s.ok());
         return s;
       },
       {kOk, kIOError, kOk, kNotFound, kNotFound}},
      {"FileExists",
       [](Env* env, const std::string& path) {
         return env->FileExists(path) ? Status::OK() : Status::NotFound();
       },
       {kOk, kOk, kNotFound, kNotFound, kNotFound}},
      {"GetFileSize",
       [](Env* env, const std::string& path) {
         uint64_t size = 99;
         Status s = env->GetFileSize(path, &size);
         EXPECT_EQ(size, s.ok() ? 4u : 0u);
         return s;
       },
       {kOk, kIOError, kNotFound, kNotFound, kNotFound}},
      {"GetChildren",
       [](Env* env, const std::string& path) {
         std::vector<std::string> names = {"stale"};
         Status s = env->GetChildren(path, &names);
         EXPECT_TRUE(names.empty());
         return s;
       },
       {kIOError, kOk, kNotFound, kNotFound, kNotFound}},
      {"RemoveFile",
       [](Env* env, const std::string& path) { return env->RemoveFile(path); },
       {kOk, kIOError, kNotFound, kNotFound, kNotFound}},
      {"RenameFile, source",
       [](Env* env, const std::string& path) {
         return env->RenameFile(path, DirName(path) + "/target");
       },
       {kOk, kIOError, kNotFound, kNotFound, kNotFound}},
      {"RenameFile, target",
       [](Env* env, const std::string& path) {
         const std::string source = path.substr(0, path.rfind("/w/") + 3) + "g";
         return env->RenameFile(source, path);
       },
       {kOk, kIOError, kOk, kNotFound, kNotFound}},
      {"CreateDir",
       [](Env* env, const std::string& path) { return env->CreateDir(path); },
       {kIOError, kOk, kOk, kOk, kIOError}},
      {"SyncDir",
       [](Env* env, const std::string& path) { return env->SyncDir(path); },
       {kIOError, kOk, kNotFound, kNotFound, kNotFound}},
      {"LockFile",
       [](Env* env, const std::string& path) {
         std::unique_ptr<FileLock> lock;
         Status s = env->LockFile(path, &lock);
         EXPECT_EQ(lock != nullptr, s.ok());
         return s;
       },
       {kOk, kIOError, kOk, kNotFound, kNotFound}},
  };
  return rows;
}

// Each cell runs in a directory of its own: w/ with the files f and g and the
// directory d. A call that fails must also leave the directory as it was.
TEST_P(EnvContractTest, EveryCallOnEveryKindOfPath) {
  int cell = 0;
  for (const ContractRow& row : ContractTable()) {
    for (size_t k = 0; k < std::size(kPathKinds); ++k) {
      SCOPED_TRACE(std::string(row.call) + ", " + kPathKinds[k].kind);
      const std::string dir = Path(std::to_string(cell++)) + "/w";
      ASSERT_OK(env_->CreateDir(dir + "/d"));
      ASSERT_OK(WriteStringToFile(env_, "file", dir + "/f"));
      ASSERT_OK(WriteStringToFile(env_, "other", dir + "/g"));
      const Status s = row.run(env_, dir + "/" + kPathKinds[k].path);
      EXPECT_EQ(s.code(), row.expected[k]) << s;
      if (!s.ok()) {
        EXPECT_EQ(test::ListDir(env_, dir),
                  (std::vector<std::string>{"d", "f", "g"}));
        std::string contents;
        EXPECT_OK(ReadFileToString(env_, dir + "/f", &contents));
        EXPECT_EQ(contents, "file");
      }
    }
  }
}

// One entry has many spellings of its path.
TEST_P(EnvContractTest, ExtraSlashesAndDotsNameTheSameEntry) {
  ASSERT_OK(env_->CreateDir(dir_ + "//x/./y/"));
  EXPECT_EQ(test::ListDir(env_, Path("x")), std::vector<std::string>{"y"});
  ASSERT_OK(WriteStringToFile(env_, "v", Path("x/y/f")));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("x//y/./f"), &contents));
  EXPECT_EQ(contents, "v");
  EXPECT_EQ(test::ListDir(env_, Path("x/y/")), std::vector<std::string>{"f"});
  EXPECT_OK(env_->SyncDir(Path("x/y/")));
  std::unique_ptr<FileLock> lock;
  std::unique_ptr<FileLock> second;
  ASSERT_OK(env_->LockFile(Path("x/y/LOCK"), &lock));
  EXPECT_IO_ERROR(env_->LockFile(Path("x//y/LOCK"), &second));
}

// Names are UTF-8 on every system, also where the native encoding is another.
TEST_P(EnvContractTest, NamesOutsideAsciiSurvive) {
  const std::string dir = "\xd0\xb1\xd0\xb0\xd0\xb7\xd0\xb0";  // Cyrillic
  const std::string file = "\xe2\x82\xac.log";                 // the euro sign
  ASSERT_OK(env_->CreateDir(Path(dir)));
  ASSERT_OK(WriteStringToFile(env_, "v", Path(dir) + "/" + file));
  EXPECT_EQ(test::ListDir(env_, dir_), std::vector<std::string>{dir});
  EXPECT_EQ(test::ListDir(env_, Path(dir)), std::vector<std::string>{file});
  ASSERT_OK(env_->RenameFile(Path(dir) + "/" + file, Path(file)));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path(file), &contents));
  EXPECT_EQ(contents, "v");
  std::unique_ptr<FileLock> lock;
  EXPECT_OK(env_->LockFile(Path(dir) + "/" + dir, &lock));
}

TEST_P(EnvContractTest, RenameOntoItselfKeepsTheFile) {
  ASSERT_OK(WriteStringToFile(env_, "v", Path("f")));
  ASSERT_OK(env_->RenameFile(Path("f"), Path("f")));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("f"), &contents));
  EXPECT_EQ(contents, "v");
}

// Readers of one RandomAccessFile do not disturb each other.
TEST_P(EnvContractTest, ConcurrentReadsOfOneFileSeeTheirOwnOffsets) {
  std::string data;
  for (uint32_t i = 0; i < 20000; ++i) {
    data.append(reinterpret_cast<const char*>(&i), sizeof(i));
  }
  ASSERT_OK(WriteStringToFile(env_, data, Path("f")));
  std::unique_ptr<RandomAccessFile> file;
  ASSERT_OK(env_->NewRandomAccessFile(Path("f"), &file));
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (uint32_t t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      Random rnd(t + 1);
      char scratch[256];
      for (int i = 0; i < 2000; ++i) {
        const size_t offset = rnd.Uniform(static_cast<uint32_t>(data.size()));
        std::string_view result;
        const Status s = file->Read(offset, sizeof(scratch), &result, scratch);
        if (!s.ok() || result != data.substr(offset, sizeof(scratch))) {
          ++wrong;
        }
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(wrong, 0);
}

// ------------------------------------------------------ files and contents

TEST_P(EnvContractTest, WrittenBytesReadBackSequentially) {
  const std::string fname = Path("data.bin");
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(fname, &w));
  ASSERT_OK(w->Append("hello "));
  ASSERT_OK(w->Append("world"));
  ASSERT_OK(w->Close());

  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(fname, &seq));
  ASSERT_OK(seq->Skip(6));
  char scratch[16];
  std::string_view result;
  ASSERT_OK(seq->Read(16, &result, scratch));
  EXPECT_EQ(result, "world");
  ASSERT_OK(seq->Read(16, &result, scratch));
  EXPECT_TRUE(result.empty());  // end of file is not an error
}

TEST_P(EnvContractTest, RandomReadsAreShortOnlyAtEndOfFile) {
  const std::string fname = Path("data.bin");
  ASSERT_OK(WriteStringToFile(env_, "hello world", fname));
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(fname, &r));
  char scratch[16];
  std::string_view result;
  ASSERT_OK(r->Read(6, 5, &result, scratch));
  EXPECT_EQ(result, "world");
  ASSERT_OK(r->Read(8, 10, &result, scratch));
  EXPECT_EQ(result, "rld");
  ASSERT_OK(r->Read(100, 4, &result, scratch));
  EXPECT_TRUE(result.empty());
}

TEST_P(EnvContractTest, LongFileReadsBackFromEveryOffset) {
  const std::string fname = Path("long.bin");
  std::string data;
  for (int i = 0; i < 1000; ++i) {
    data.push_back(static_cast<char>(i * 7 % 251));
  }
  ASSERT_OK(WriteStringToFile(env_, data, fname));

  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(fname, &seq));
  char scratch[128];
  std::string_view result;
  std::string read_back;
  do {
    ASSERT_OK(seq->Read(sizeof(scratch), &result, scratch));
    read_back.append(result);
  } while (!result.empty());
  EXPECT_EQ(read_back, data);

  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(fname, &r));
  ASSERT_OK(r->Read(500, 100, &result, scratch));
  EXPECT_EQ(result, data.substr(500, 100));
  ASSERT_OK(r->Read(990, 100, &result, scratch));
  EXPECT_EQ(result, data.substr(990));
}

TEST_P(EnvContractTest, GetFileSizeCountsAppendedBytes) {
  const std::string fname = Path("sized");
  ASSERT_OK(WriteStringToFile(env_, std::string(1234, 'x'), fname));
  uint64_t size = 0;
  ASSERT_OK(env_->GetFileSize(fname, &size));
  EXPECT_EQ(size, 1234u);
}

TEST_P(EnvContractTest, AppendableFileKeepsExistingContents) {
  const std::string fname = Path("append.log");
  ASSERT_OK(WriteStringToFile(env_, "abc", fname));
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewAppendableFile(fname, &w));
  ASSERT_OK(w->Append("def"));
  ASSERT_OK(w->Close());
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, fname, &contents));
  EXPECT_EQ(contents, "abcdef");
}

TEST_P(EnvContractTest, NewWritableFileTruncates) {
  const std::string fname = Path("t");
  ASSERT_OK(WriteStringToFile(env_, "long old contents", fname));
  ASSERT_OK(WriteStringToFile(env_, "new", fname));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, fname, &contents));
  EXPECT_EQ(contents, "new");
}

TEST_P(EnvContractTest, GetChildrenListsNames) {
  ASSERT_OK(WriteStringToFile(env_, "1", Path("a.sst")));
  ASSERT_OK(WriteStringToFile(env_, "2", Path("b.log")));
  EXPECT_EQ(test::ListDir(env_, dir_),
            (std::vector<std::string>{"a.sst", "b.log"}));
}

TEST_P(EnvContractTest, GetChildrenListsNamesInADirectoryWithALongPath) {
  const std::string deep = Path(std::string(50, 'd'));
  ASSERT_OK(env_->CreateDir(deep));
  ASSERT_OK(WriteStringToFile(env_, "1", deep + "/a"));
  EXPECT_EQ(test::ListDir(env_, deep), (std::vector<std::string>{"a"}));
}

TEST_P(EnvContractTest, OutputsAreReplacedNotAppended) {
  ASSERT_OK(WriteStringToFile(env_, "abc", Path("f")));
  std::vector<std::string> names = {"stale"};
  ASSERT_OK(env_->GetChildren(dir_, &names));
  EXPECT_EQ(names, std::vector<std::string>{"f"});
  std::string data = "stale";
  ASSERT_OK(ReadFileToString(env_, Path("f"), &data));
  EXPECT_EQ(data, "abc");
}

// A failed call leaves no object behind, not even one passed in.
TEST_P(EnvContractTest, FailedOpenOrLockLeavesNoObject) {
  ASSERT_OK(WriteStringToFile(env_, "x", Path("f")));
  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(Path("f"), &seq));
  EXPECT_NOT_FOUND(env_->NewSequentialFile(Path("missing"), &seq));
  EXPECT_EQ(seq, nullptr);
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(Path("f"), &r));
  EXPECT_NOT_FOUND(env_->NewRandomAccessFile(Path("missing"), &r));
  EXPECT_EQ(r, nullptr);
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(Path("g"), &w));
  EXPECT_NOT_FOUND(env_->NewWritableFile(Path("nodir/g"), &w));
  EXPECT_EQ(w, nullptr);
  std::unique_ptr<FileLock> held;
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &held));
  ASSERT_OK(env_->LockFile(Path("LOCK2"), &lock));
  EXPECT_IO_ERROR(env_->LockFile(Path("LOCK"), &lock));
  EXPECT_EQ(lock, nullptr);
}

TEST_P(EnvContractTest, CreateDirMakesParentsAndAcceptsExisting) {
  const std::string nested = Path("p/q/r");
  ASSERT_OK(env_->CreateDir(nested));
  ASSERT_OK(env_->CreateDir(nested));
  ASSERT_OK(WriteStringToFile(env_, "x", nested + "/f"));
  EXPECT_TRUE(env_->FileExists(nested + "/f"));
}

// Also when the file is not the direct parent.
TEST_P(EnvContractTest, CreateDirUnderAFileFailsAndCreatesNothing) {
  ASSERT_OK(WriteStringToFile(env_, "x", Path("f")));
  EXPECT_IO_ERROR(env_->CreateDir(Path("f/sub/deeper")));
  EXPECT_FALSE(env_->FileExists(Path("f/sub")));
}

TEST_P(EnvContractTest, RemoveFileDeletesTheName) {
  ASSERT_OK(WriteStringToFile(env_, "1", Path("gone")));
  ASSERT_OK(env_->RemoveFile(Path("gone")));
  EXPECT_FALSE(env_->FileExists(Path("gone")));
  EXPECT_NOT_FOUND(env_->RemoveFile(Path("gone")));
}

TEST_P(EnvContractTest, RenameMovesTheFile) {
  ASSERT_OK(WriteStringToFile(env_, "payload", Path("a")));
  ASSERT_OK(env_->RenameFile(Path("a"), Path("b")));
  EXPECT_FALSE(env_->FileExists(Path("a")));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("b"), &contents));
  EXPECT_EQ(contents, "payload");
}

TEST_P(EnvContractTest, RenameReplacesAnExistingTarget) {
  ASSERT_OK(WriteStringToFile(env_, "new", Path("src")));
  ASSERT_OK(WriteStringToFile(env_, "old", Path("dst")));
  ASSERT_OK(env_->RenameFile(Path("src"), Path("dst")));
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("dst"), &contents));
  EXPECT_EQ(contents, "new");
  EXPECT_EQ(test::ListDir(env_, dir_), std::vector<std::string>{"dst"});
}

TEST_P(EnvContractTest, WritesAfterCloseAreIOErrors) {
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(Path("closed"), &w));
  ASSERT_OK(w->Append("x"));
  ASSERT_OK(w->Close());
  EXPECT_IO_ERROR(w->Append("y"));
  EXPECT_IO_ERROR(w->Flush());
  EXPECT_IO_ERROR(w->Sync());
  EXPECT_OK(w->Close());  // idempotent
  std::string contents;
  ASSERT_OK(ReadFileToString(env_, Path("closed"), &contents));
  EXPECT_EQ(contents, "x");
}

TEST_P(EnvContractTest, SyncDirOfExistingDirectorySucceeds) {
  ASSERT_OK(WriteStringToFile(env_, "x", Path("f"), /*sync=*/true));
  EXPECT_OK(env_->SyncDir(dir_));
}

TEST_P(EnvContractTest, SecondLockOnSameFileFails) {
  std::unique_ptr<FileLock> first;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &first));
  std::unique_ptr<FileLock> second;
  EXPECT_IO_ERROR(env_->LockFile(Path("LOCK"), &second));
  EXPECT_EQ(second, nullptr);
}

TEST_P(EnvContractTest, ReleasedLockCanBeTakenAgain) {
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
  lock.reset();
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
}

// A lock that could not be taken is not held either.
TEST_P(EnvContractTest, FailedLockCanBeRetried) {
  std::unique_ptr<FileLock> lock;
  EXPECT_NOT_FOUND(env_->LockFile(Path("sub/LOCK"), &lock));
  ASSERT_OK(env_->CreateDir(Path("sub")));
  EXPECT_OK(env_->LockFile(Path("sub/LOCK"), &lock));
}

TEST_P(EnvContractTest, LockCreatesAnEmptyFile) {
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
  lock.reset();
  uint64_t size = 1;
  EXPECT_OK(env_->GetFileSize(Path("LOCK"), &size));
  EXPECT_EQ(size, 0u);
}

TEST_P(EnvContractTest, LockKeepsTheFileContents) {
  ASSERT_OK(WriteStringToFile(env_, "contents", Path("LOCK")));
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
  lock.reset();  // Windows does not share a locked file
  std::string data;
  ASSERT_OK(ReadFileToString(env_, Path("LOCK"), &data));
  EXPECT_EQ(data, "contents");
}

// Windows drops a last byte 0x1A (Ctrl-Z) from a file opened as text.
TEST_P(EnvContractTest, LockKeepsALastCtrlZ) {
  const std::string contents = "a\r\n\x1a";
  ASSERT_OK(WriteStringToFile(env_, contents, Path("LOCK")));
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile(Path("LOCK"), &lock));
  lock.reset();
  std::string data;
  ASSERT_OK(ReadFileToString(env_, Path("LOCK"), &data));
  EXPECT_EQ(data, contents);
}

TEST_P(EnvContractTest, EmptyNameIsTheCurrentDirectory) {
  std::vector<std::string> names;
  EXPECT_OK(env_->GetChildren("", &names));
  EXPECT_OK(env_->SyncDir(""));
  EXPECT_OK(env_->CreateDir(""));
  EXPECT_TRUE(env_->FileExists(""));
  EXPECT_IO_ERROR(env_->RemoveFile(""));
  std::unique_ptr<WritableFile> w;
  EXPECT_IO_ERROR(env_->NewWritableFile("", &w));
}

INSTANTIATE_TEST_SUITE_P(BothEnvs, EnvContractTest,
                         ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& param_info) {
                           return param_info.param ? "MemEnv" : "StdEnv";
                         });

// The real file system only.
class StdEnvTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("lsm_stdenv_test_" + std::to_string(stamp));
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  Env* const env_ = Env::Default();
  std::filesystem::path dir_;
};

// A name without a directory part lives in the working directory.
TEST_F(StdEnvTest, RelativeNamesAreInTheWorkingDirectory) {
  const std::filesystem::path cwd = std::filesystem::current_path();
  std::filesystem::current_path(dir_);
  ASSERT_OK(WriteStringToFile(env_, "payload", "a"));
  const Status s = env_->RenameFile("a", "b");
  const bool moved = env_->FileExists("b");
  std::filesystem::current_path(cwd);
  EXPECT_OK(s);
  EXPECT_TRUE(moved);
}

#if defined(_WIN32)
TEST_F(StdEnvTest, NameThatIsNotUtf8IsIOError) {
  const std::string bad = dir_.string() + "/\xff\xfe";
  EXPECT_IO_ERROR(WriteStringToFile(env_, "x", bad));
  EXPECT_IO_ERROR(env_->CreateDir(bad));
  EXPECT_FALSE(env_->FileExists(bad));
}
#else
TEST_F(StdEnvTest, MaxOpenFilesIsTheLimitOfTheProcess) {
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &saved), 0);
  const rlimit low{100, saved.rlim_max};
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);
  const size_t limit = env_->MaxOpenFiles();
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &saved), 0);
  EXPECT_EQ(limit, 100u);
}

#if defined(__linux__)
// Descriptors that a program started with exec would inherit.
size_t InheritedDescriptors() {
  size_t n = 0;
  for (const auto& entry :
       std::filesystem::directory_iterator("/proc/self/fd")) {
    const int flags =
        ::fcntl(std::stoi(entry.path().filename().string()), F_GETFD);
    n += flags >= 0 && (flags & FD_CLOEXEC) == 0 ? 1 : 0;
  }
  return n;
}

// The memory of a process is a file whose first page cannot be read.
TEST_F(StdEnvTest, FailedReadIsNotTheEndOfTheFile) {
  char scratch[16];
  std::string_view result;
  std::unique_ptr<SequentialFile> sequential;
  ASSERT_OK(env_->NewSequentialFile("/proc/self/mem", &sequential));
  EXPECT_IO_ERROR(sequential->Read(sizeof(scratch), &result, scratch));
  std::unique_ptr<RandomAccessFile> random;
  ASSERT_OK(env_->NewRandomAccessFile("/proc/self/mem", &random));
  EXPECT_IO_ERROR(random->Read(0, sizeof(scratch), &result, scratch));
  EXPECT_EQ(result, "");
}

// Makes the reads of a pipe that this process has open under this name fail
// while the pipe is empty.
void MakeReadsFailWhenEmpty(const std::string& pipe) {
  for (const auto& entry :
       std::filesystem::directory_iterator("/proc/self/fd")) {
    std::error_code ec;
    if (std::filesystem::read_symlink(entry.path(), ec) == pipe) {
      const int fd = std::stoi(entry.path().filename().string());
      ASSERT_EQ(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK), 0);
    }
  }
}

// An error is reported once: the read after it is judged by what it returns.
TEST_F(StdEnvTest, ReadAfterAFailedReadIsNotAnError) {
  const std::string pipe = (std::filesystem::canonical(dir_) / "pipe").string();
  ASSERT_EQ(::mkfifo(pipe.c_str(), 0600), 0);
  const int writer = ::open(pipe.c_str(), O_RDWR | O_CLOEXEC);
  ASSERT_GE(writer, 0);
  std::unique_ptr<SequentialFile> file;
  ASSERT_OK(env_->NewSequentialFile(pipe, &file));
  MakeReadsFailWhenEmpty(pipe);
  char scratch[16];
  std::string_view result;
  EXPECT_IO_ERROR(file->Read(sizeof(scratch), &result, scratch));
  ASSERT_EQ(::write(writer, "abc", 3), 3);
  ::close(writer);
  EXPECT_OK(file->Read(sizeof(scratch), &result, scratch));
  EXPECT_EQ(result, "abc");
}

// A child process that outlives the engine must not keep its LOCK file locked,
// nor its other files open.
TEST_F(StdEnvTest, ChildProcessesInheritNoFile) {
  const size_t before = InheritedDescriptors();
  const std::string fname = (dir_ / "f").string();
  std::unique_ptr<WritableFile> w;
  ASSERT_OK(env_->NewWritableFile(fname, &w));
  std::unique_ptr<WritableFile> a;
  ASSERT_OK(env_->NewAppendableFile(fname, &a));
  std::unique_ptr<SequentialFile> seq;
  ASSERT_OK(env_->NewSequentialFile(fname, &seq));
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env_->NewRandomAccessFile(fname, &r));
  std::unique_ptr<FileLock> lock;
  ASSERT_OK(env_->LockFile((dir_ / "LOCK").string(), &lock));
  EXPECT_EQ(InheritedDescriptors(), before);
}
#endif

// Where a directory cannot be searched, nobody knows what a path in it names:
// that is an IOError, and not "nothing has this name".
TEST_F(StdEnvTest, UnsearchableDirectoryIsIOErrorNotNotFound) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores directory permissions";
  }
  const std::string fname = (dir_ / "f").string();
  ASSERT_OK(WriteStringToFile(env_, "x", fname));
  namespace fs = std::filesystem;
  fs::permissions(dir_, fs::perms::none);
  std::unique_ptr<SequentialFile> seq;
  const Status open = env_->NewSequentialFile(fname, &seq);
  const Status remove = env_->RemoveFile(fname);
  const Status sync = env_->SyncDir(dir_.string());
  std::vector<std::string> names;
  const Status list = env_->GetChildren(dir_.string(), &names);
  fs::permissions(dir_, fs::perms::owner_all);
  EXPECT_IO_ERROR(open);
  EXPECT_IO_ERROR(remove);
  EXPECT_IO_ERROR(sync);
  EXPECT_IO_ERROR(list);
}

size_t OpenDescriptors() {
#if defined(__linux__)
  return static_cast<size_t>(
      std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                    std::filesystem::directory_iterator()));
#else
  return 0;  // not counted
#endif
}

// A lock held through another open file description, as by another process,
// makes LockFile fail until it is released. The failed call keeps no
// descriptor open.
TEST_F(StdEnvTest, LockHeldElsewhereFailsUntilReleased) {
  const std::string fname = (dir_ / "LOCK").string();
  const int fd = ::open(fname.c_str(), O_RDWR | O_CREAT, 0644);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(::flock(fd, LOCK_EX | LOCK_NB), 0);
  std::unique_ptr<FileLock> lock;
  const size_t fds = OpenDescriptors();
  EXPECT_IO_ERROR(env_->LockFile(fname, &lock));
  EXPECT_EQ(OpenDescriptors(), fds);
  ::flock(fd, LOCK_UN);
  ::close(fd);
  EXPECT_OK(env_->LockFile(fname, &lock));
}

// Each SyncDir opens the directory: an engine calls it for every new file.
TEST_F(StdEnvTest, SyncDirLeavesNoDescriptorOpen) {
  const size_t before = OpenDescriptors();
  EXPECT_OK(env_->SyncDir(dir_.string()));
  EXPECT_EQ(OpenDescriptors(), before);
}

// Closes the standard input, as a service may do, until the end of the scope.
class NoStandardInput {
 public:
  NoStandardInput() : saved_(::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3)) {
    ::close(STDIN_FILENO);
  }
  ~NoStandardInput() {
    ::dup2(saved_, STDIN_FILENO);
    ::close(saved_);
  }
  NoStandardInput(const NoStandardInput&) = delete;
  NoStandardInput& operator=(const NoStandardInput&) = delete;

 private:
  const int saved_;
};

// Then the next file that the process opens has the descriptor 0.
TEST_F(StdEnvTest, DescriptorZeroIsLikeAnyOther) {
  const std::string fname = (dir_ / "f").string();
  ASSERT_OK(WriteStringToFile(env_, "contents", fname));
  auto zero_is_open = [] { return ::fcntl(STDIN_FILENO, F_GETFD) != -1; };
  const NoStandardInput closed;
  ASSERT_FALSE(zero_is_open());

  std::unique_ptr<RandomAccessFile> file;
  ASSERT_OK(env_->NewRandomAccessFile(fname, &file));
  EXPECT_TRUE(zero_is_open());
  char scratch[8];
  std::string_view result;
  EXPECT_OK(file->Read(0, 8, &result, scratch));
  EXPECT_EQ(result, "contents");
  file.reset();
  EXPECT_FALSE(zero_is_open());

  EXPECT_OK(env_->SyncDir(dir_.string()));
  EXPECT_FALSE(zero_is_open());

  std::unique_ptr<FileLock> lock;
  EXPECT_OK(env_->LockFile((dir_ / "LOCK").string(), &lock));
  EXPECT_TRUE(zero_is_open());
  lock.reset();
  EXPECT_FALSE(zero_is_open());
}

// A change that the file system refuses (here: in a read-only directory) is an
// IOError, not NotFound.
TEST_F(StdEnvTest, RefusedRemoveAndRenameAreIOErrors) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores directory permissions";
  }
  const std::string fname = (dir_ / "f").string();
  ASSERT_OK(WriteStringToFile(env_, "x", fname));
  namespace fs = std::filesystem;
  fs::permissions(dir_, fs::perms::owner_read | fs::perms::owner_exec);
  const Status remove = env_->RemoveFile(fname);
  const Status rename = env_->RenameFile(fname, fname + "2");
  fs::permissions(dir_, fs::perms::owner_all);
  EXPECT_IO_ERROR(remove);
  EXPECT_IO_ERROR(rename);
  EXPECT_TRUE(env_->FileExists(fname));
}
#endif

TEST(MemEnvTest, OpenFilesHaveNoLimit) {
  EXPECT_EQ(NewMemEnv()->MaxOpenFiles(), SIZE_MAX);
}

TEST(MemEnvTest, RemovedFileStaysReadableThroughOpenHandle) {
  auto env = NewMemEnv();
  ASSERT_OK(WriteStringToFile(env.get(), "payload", "/f"));
  std::unique_ptr<RandomAccessFile> r;
  ASSERT_OK(env->NewRandomAccessFile("/f", &r));
  ASSERT_OK(env->RemoveFile("/f"));
  char scratch[8];
  std::string_view result;
  ASSERT_OK(r->Read(0, 7, &result, scratch));
  EXPECT_EQ(result, "payload");
}

TEST(WriteStringToFileTest, FailedWriteLeavesNoFile) {
  auto base = NewMemEnv();
  test::FaultInjectionEnv env(base.get());
  uint64_t k = 1;
  for (;; ++k) {
    ASSERT_LT(k, 20u);
    env.FailNthCall(k);
    const Status s = WriteStringToFile(&env, "contents", "/f", /*sync=*/true);
    if (!env.fault_injected()) {
      ASSERT_OK(s);
      break;
    }
    EXPECT_IO_ERROR(s);
    EXPECT_FALSE(base->FileExists("/f")) << "call " << k;
  }
  EXPECT_GE(k, 5u);  // open, append, sync, close
  std::string contents;
  ASSERT_OK(ReadFileToString(base.get(), "/f", &contents));
  EXPECT_EQ(contents, "contents");
}

TEST(DirNameTest, ReturnsTheDirectoryThatHoldsTheEntry) {
  EXPECT_EQ(DirName("db/000001.log"), "db");
  EXPECT_EQ(DirName("/a/b/c"), "/a/b");
  EXPECT_EQ(DirName("a/b/"), "a");
  EXPECT_EQ(DirName("a//b//"), "a");
  EXPECT_EQ(DirName("plain"), "");
  EXPECT_EQ(DirName("plain/"), "");
  EXPECT_EQ(DirName("/plain"), "/");
  EXPECT_EQ(DirName("//plain"), "/");
  EXPECT_EQ(DirName("/"), "/");
  EXPECT_EQ(DirName(""), "");
#if defined(_WIN32)
  EXPECT_EQ(DirName("a\\b\\c"), "a\\b");
#else
  EXPECT_EQ(DirName("dir/a\\b"), "dir");  // a backslash is part of the name
#endif
}

}  // namespace
}  // namespace lsm
