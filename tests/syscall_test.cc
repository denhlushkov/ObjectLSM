// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The engine on the real file system of Linux while system calls fail, return
// less than asked, or end the process (design doc 6.1, level L5). fault_env.h
// does the same at the Env interface; here the code of the StdEnv itself runs.
//
// The interception: this program defines the functions of the C library that
// wrap the system calls. The linker takes a program's own definition before
// the one of the C library, also for the calls from inside libstdc++
// (std::filesystem). Each function below passes the call on, unless a test
// asked for something else.

// Fortified builds replace some of the calls by inline wrappers.
#undef _FORTIFY_SOURCE

#include <dlfcn.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "crash_workload.h"
#include "engine_fixtures.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "test_util.h"

namespace {

enum class Call {
  kAny,
  kOpen,   // open
  kFopen,  // fopen
  kPread,
  kFwrite,
  kFflush,
  kFclose,
  kFseeko,
  kFsync,
  kFlock,
  kRename,
  kRemove,
  kMkdir,
};

// Ends the process as kill -9 does: nothing runs after it.
[[noreturn]] void KillThisProcess() {
  ::kill(::getpid(), SIGKILL);
  ::abort();  // not reached
}

// Ends a forked child without the exit handlers of the test program.
[[noreturn]] void EndChild(bool ok) {
  ::syscall(SYS_exit_group, ok ? 0 : 1);
  ::abort();  // not reached
}

// What to do with the calls. Set it only while no other thread runs.
struct Plan {
  std::atomic<Call> which{Call::kAny};  // calls of other kinds go through
  std::atomic<uint64_t> nth{0};         // the one that fails; 0: none
  std::atomic<int> error{0};            // its errno; 0: it ends the process
  std::atomic<uint64_t> calls{0};       // how many there were so far
  std::atomic<size_t> max_read{SIZE_MAX};
};
constinit Plan plan;

// Whether this call must fail. It has done nothing yet; errno is set.
bool MustFail(Call call) {
  const uint64_t nth = plan.nth.load();
  if (nth == 0 || (plan.which != Call::kAny && plan.which != call) ||
      plan.calls.fetch_add(1) + 1 != nth) {
    return false;
  }
  if (plan.error == 0) {
    KillThisProcess();  // what stdio holds in its buffers is lost
  }
  errno = plan.error;
  return true;
}

void* RealFunction(const char* name) { return ::dlsym(RTLD_NEXT, name); }

// The output of the test program itself.
bool IsConsole(std::FILE* f) { return f == stdout || f == stderr; }

}  // namespace

extern "C" {

int open(const char* path, int flags, ...) {
  static const auto real =
      reinterpret_cast<int (*)(const char*, int, ...)>(RealFunction("open"));
  mode_t mode = 0;
  if ((flags & O_CREAT) != 0) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, mode_t);
    va_end(args);
  }
  return MustFail(Call::kOpen) ? -1 : real(path, flags, mode);
}

std::FILE* fopen(const char* path, const char* mode) {
  static const auto real =
      reinterpret_cast<std::FILE* (*)(const char*, const char*)>(
          RealFunction("fopen"));
  return MustFail(Call::kFopen) ? nullptr : real(path, mode);
}

ssize_t pread(int fd, void* buf, size_t n, off_t offset) {
  static const auto real =
      reinterpret_cast<ssize_t (*)(int, void*, size_t, off_t)>(
          RealFunction("pread"));
  if (MustFail(Call::kPread)) {
    return -1;
  }
  return real(fd, buf, std::min(n, plan.max_read.load()), offset);
}

size_t fwrite(const void* data, size_t size, size_t n, std::FILE* f) {
  static const auto real =
      reinterpret_cast<size_t (*)(const void*, size_t, size_t, std::FILE*)>(
          RealFunction("fwrite"));
  return !IsConsole(f) && MustFail(Call::kFwrite) ? 0 : real(data, size, n, f);
}

int fflush(std::FILE* f) {
  static const auto real =
      reinterpret_cast<int (*)(std::FILE*)>(RealFunction("fflush"));
  return f != nullptr && !IsConsole(f) && MustFail(Call::kFflush) ? EOF
                                                                  : real(f);
}

// As the real one, it closes the file also when it fails.
int fclose(std::FILE* f) {
  static const auto real =
      reinterpret_cast<int (*)(std::FILE*)>(RealFunction("fclose"));
  if (!MustFail(Call::kFclose)) {
    return real(f);
  }
  const int err = errno;
  real(f);
  errno = err;
  return EOF;
}

int fseeko(std::FILE* f, off_t offset, int whence) {
  static const auto real =
      reinterpret_cast<int (*)(std::FILE*, off_t, int)>(RealFunction("fseeko"));
  return MustFail(Call::kFseeko) ? -1 : real(f, offset, whence);
}

// No test here turns the power off, so nothing has to reach the disk.
int fsync(int fd) {
  if (MustFail(Call::kFsync)) {
    return -1;
  }
  return ::fcntl(fd, F_GETFD) < 0 ? -1 : 0;
}

int flock(int fd, int operation) noexcept {
  static const auto real =
      reinterpret_cast<int (*)(int, int)>(RealFunction("flock"));
  return MustFail(Call::kFlock) ? -1 : real(fd, operation);
}

int rename(const char* from, const char* to) noexcept {
  static const auto real = reinterpret_cast<int (*)(const char*, const char*)>(
      RealFunction("rename"));
  return MustFail(Call::kRename) ? -1 : real(from, to);
}

int remove(const char* path) noexcept {
  static const auto real =
      reinterpret_cast<int (*)(const char*)>(RealFunction("remove"));
  return MustFail(Call::kRemove) ? -1 : real(path);
}

int mkdir(const char* path, mode_t mode) noexcept {
  static const auto real =
      reinterpret_cast<int (*)(const char*, mode_t)>(RealFunction("mkdir"));
  return MustFail(Call::kMkdir) ? -1 : real(path, mode);
}

}  // extern "C"

namespace lsm {
namespace {

using test::ApplyOp;
using test::CrashWorkload;
using test::Execute;
using test::KVMap;
using test::ModelAfter;
using test::ScanAll;
using test::SmallOptions;
using test::WorkOp;

// The nth call of this kind fails with this errno, or ends the process.
void FailCall(Call which, uint64_t nth, int error) {
  plan.which = which;
  plan.error = error;
  plan.calls = 0;
  plan.nth = nth;
}

// Ends the interception. Returns whether the call came.
bool StopFailing() {
  const bool came = plan.calls >= plan.nth;
  plan.nth = 0;
  plan.max_read = SIZE_MAX;
  return came;
}

class SyscallTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("lsm_syscall_test_" + std::to_string(stamp));
    std::filesystem::create_directories(dir_);
    fname_ = (dir_ / "f").string();
  }
  void TearDown() override {
    StopFailing();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  // A new place for the database of each round.
  std::string FreshDb() {
    std::error_code ec;
    std::filesystem::remove_all(dir_ / "db", ec);
    return (dir_ / "db").string();
  }

  size_t OpenDescriptors() const {
    const std::filesystem::directory_iterator fds("/proc/self/fd");
    return static_cast<size_t>(std::distance(begin(fds), end(fds)));
  }

  // The state of the database after a failure: it opens, its files agree, and
  // it takes writes that a further Open finds.
  KVMap Recover(const std::string& db_dir) {
    const Options options = SmallOptions(env_);
    std::unique_ptr<StorageEngine> db;
    const Status s = StorageEngine::Open(db_dir, options, &db);
    EXPECT_OK(s);
    if (!s.ok()) {
      return {{"<open failed>", s.to_string()}};
    }
    const KVMap state = ScanAll(db.get());
    EXPECT_OK(db->CheckInvariants());
    EXPECT_OK(db->Put("zzz-after", "x"));
    EXPECT_OK(db->Close());
    EXPECT_OK(StorageEngine::Open(db_dir, options, &db));
    if (db) {
      KVMap expected = state;
      expected["zzz-after"] = "x";
      EXPECT_EQ(ScanAll(db.get()), expected);
    }
    return state;
  }

  Env* const env_ = Env::Default();
  std::filesystem::path dir_;
  std::string fname_;
};

// Every system call that an Env call makes: its error is the IOError of the
// Env call, with the name of the file and the reason, and no descriptor stays
// open.
TEST_F(SyscallTest, EveryErrorIsReportedWithItsReason) {
  const std::string other = (dir_ / "other").string();
  const std::string sub = (dir_ / "sub").string();
  ASSERT_OK(WriteStringToFile(env_, "0123456789", fname_));

  const auto open_sequential = [&] {
    std::unique_ptr<SequentialFile> f;
    return env_->NewSequentialFile(fname_, &f);
  };
  const auto open_random = [&] {
    std::unique_ptr<RandomAccessFile> f;
    return env_->NewRandomAccessFile(fname_, &f);
  };
  const auto open_writable = [&] {
    std::unique_ptr<WritableFile> f;
    return env_->NewWritableFile(other, &f);
  };
  const auto open_appendable = [&] {
    std::unique_ptr<WritableFile> f;
    return env_->NewAppendableFile(other, &f);
  };
  const auto skip = [&] {
    std::unique_ptr<SequentialFile> f;
    Status s = env_->NewSequentialFile(fname_, &f);
    return s.ok() ? f->Skip(3) : s;
  };
  const auto read = [&] {
    std::unique_ptr<RandomAccessFile> f;
    Status s = env_->NewRandomAccessFile(fname_, &f);
    char scratch[10];
    std::string_view result = "left from before";
    if (s.ok()) {
      s = f->Read(0, sizeof(scratch), &result, scratch);
      EXPECT_EQ(result, s.ok() ? "0123456789" : "");
    }
    return s;
  };
  // Each call on a file that has unwritten bytes.
  const auto with_file = [&](Status (*call)(WritableFile*)) {
    std::unique_ptr<WritableFile> f;
    Status s = env_->NewWritableFile(other, &f);
    if (s.ok()) {
      s = call(f.get());
    }
    return s;
  };
  const auto append = [](WritableFile* f) { return f->Append("x"); };
  const auto flush = [](WritableFile* f) {
    const Status s = f->Append("x");
    return s.ok() ? f->Flush() : s;
  };
  const auto sync = [](WritableFile* f) {
    const Status s = f->Append("x");
    return s.ok() ? f->Sync() : s;
  };
  const auto close = [](WritableFile* f) {
    const Status s = f->Close();
    EXPECT_OK(f->Close()) << "the file is closed, whatever the first said";
    return s;
  };
  const auto lock = [&] {
    std::unique_ptr<FileLock> l;
    return env_->LockFile(other, &l);
  };

  const struct {
    const char* what;
    Call call;
    int error;
    std::function<Status()> run;
    std::string name;  // the file or directory that the message names
  } kCases[] = {
      {"open to read", Call::kFopen, EMFILE, open_sequential, fname_},
      {"open to read anywhere", Call::kOpen, EMFILE, open_random, fname_},
      {"open to write", Call::kFopen, ENOSPC, open_writable, other},
      {"open to append", Call::kFopen, EROFS, open_appendable, other},
      {"skip", Call::kFseeko, EIO, skip, fname_},
      {"read", Call::kPread, EIO, read, fname_},
      {"append", Call::kFwrite, ENOSPC, [&] { return with_file(append); },
       other},
      {"flush", Call::kFflush, ENOSPC, [&] { return with_file(flush); }, other},
      {"sync, stdio buffer", Call::kFflush, ENOSPC,
       [&] { return with_file(sync); }, other},
      {"sync", Call::kFsync, EIO, [&] { return with_file(sync); }, other},
      {"close", Call::kFclose, EDQUOT, [&] { return with_file(close); }, other},
      {"open the lock", Call::kOpen, EACCES, lock, other},
      {"lock", Call::kFlock, EWOULDBLOCK, lock, other},
      {"rename", Call::kRename, EXDEV,
       [&] { return env_->RenameFile(fname_, other); }, fname_},
      {"remove", Call::kRemove, EBUSY, [&] { return env_->RemoveFile(fname_); },
       fname_},
      {"make a directory", Call::kMkdir, ENOSPC,
       [&] { return env_->CreateDir(sub); }, sub},
      {"open a directory to sync", Call::kOpen, EMFILE,
       [&] { return env_->SyncDir(dir_.string()); }, dir_.string()},
      {"sync a directory", Call::kFsync, EIO,
       [&] { return env_->SyncDir(dir_.string()); }, dir_.string()},
  };
  for (const auto& c : kCases) {
    SCOPED_TRACE(c.what);
    const size_t descriptors = OpenDescriptors();
    FailCall(c.call, 1, c.error);
    const Status s = c.run();
    EXPECT_TRUE(StopFailing()) << "the call never came";
    EXPECT_IO_ERROR(s);
    EXPECT_NE(s.message().find(c.name), std::string::npos) << s;
    EXPECT_NE(s.message().find(std::strerror(c.error)), std::string::npos) << s;
    EXPECT_EQ(OpenDescriptors(), descriptors);
    EXPECT_OK(c.run()) << "the same call once more, without the failure";
    // The successful calls moved or removed files.
    ASSERT_OK(WriteStringToFile(env_, "0123456789", fname_));
  }
}

// pread may return less than asked before the end of the file.
TEST_F(SyscallTest, ShortReadsAreContinued) {
  ASSERT_OK(WriteStringToFile(env_, "0123456789", fname_));
  std::unique_ptr<RandomAccessFile> f;
  ASSERT_OK(env_->NewRandomAccessFile(fname_, &f));
  plan.max_read = 3;
  char scratch[16];
  std::string_view result;
  ASSERT_OK(f->Read(1, 8, &result, scratch));
  EXPECT_EQ(result, "12345678");
  ASSERT_OK(f->Read(4, sizeof(scratch), &result, scratch));
  EXPECT_EQ(result, "456789");
  // An error after the first bytes: no half of a block looks like a block.
  FailCall(Call::kPread, 2, EIO);
  EXPECT_IO_ERROR(f->Read(0, 10, &result, scratch));
  EXPECT_EQ(result, "");
}

// The workloads, with and without sync_wal: what a process gave to the system
// outlives it, so a write that returned is there in both cases.
class SyscallSweepTest : public SyscallTest,
                         public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(SyncWal, SyscallSweepTest, ::testing::Bool(),
                         [](const auto& param) -> std::string {
                           return param.param ? "On" : "Off";
                         });

// Fail each system call of a workload in turn, the calls of Open included.
// Every operation returns OK or the I/O error. The next Open succeeds with the
// acknowledged writes, plus at most the write that failed while it was logged.
TEST_P(SyscallSweepTest, EveryFailedCallKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(40);
  bool came = true;
  uint64_t n = 0;
  while (came) {
    ++n;
    SCOPED_TRACE("call " + std::to_string(n));
    ASSERT_LT(n, 50000u);
    const std::string db_dir = FreshDb();
    Options options = SmallOptions(env_);
    options.sync_wal = GetParam();
    KVMap acked;
    std::optional<WorkOp> in_flight;  // failed write that may be logged
    std::unique_ptr<StorageEngine> db;
    FailCall(Call::kAny, n, n % 3 == 0 ? ENOSPC : EIO);
    const Status open = StorageEngine::Open(db_dir, options, &db);
    if (!open.ok()) {
      EXPECT_IO_ERROR(open);
    } else {
      for (const auto& op : ops) {
        const Status s = Execute(db.get(), op);
        if (s.ok()) {
          ApplyOp(&acked, op);
          in_flight.reset();
          continue;
        }
        EXPECT_IO_ERROR(s);
        if (!in_flight && test::IsWrite(op)) {
          in_flight = op;
        }
      }
      db->Close().IgnoreError();
      db.reset();
    }
    came = StopFailing();
    const KVMap state = Recover(db_dir);
    KVMap with_in_flight = acked;
    if (in_flight) {
      ApplyOp(&with_in_flight, *in_flight);
    }
    ASSERT_TRUE(state == acked || state == with_in_flight);
  }
  EXPECT_GT(n, 200u);
}

// A process that ends before each system call of a workload in turn. What it
// held in its own buffers is gone, what it gave to the system stays.
TEST_P(SyscallSweepTest, ProcessThatEndsAtAnyCallKeepsTheAcknowledgedWrites) {
  const auto ops = CrashWorkload(40);
  bool killed = true;
  uint64_t n = 0;
  while (killed) {
    ++n;
    SCOPED_TRACE("call " + std::to_string(n));
    ASSERT_LT(n, 50000u);
    const std::string db_dir = FreshDb();
    int acks[2];
    ASSERT_EQ(::pipe(acks), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
      FailCall(Call::kAny, n, /*error=*/0);
      Options options = SmallOptions(env_);
      options.sync_wal = GetParam();
      std::unique_ptr<StorageEngine> db;
      if (!StorageEngine::Open(db_dir, options, &db).ok()) {
        EndChild(false);
      }
      for (const auto& op : ops) {
        if (!Execute(db.get(), op).ok() || ::write(acks[1], "+", 1) != 1) {
          EndChild(false);
        }
      }
      EndChild(db->Close().ok());
    }
    ::close(acks[1]);
    size_t acked = 0;
    char ack;
    while (::read(acks[0], &ack, 1) == 1) {
      ++acked;
    }
    ::close(acks[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    ASSERT_TRUE(killed || status == 0) << "status " << status;
    const KVMap state = Recover(db_dir);
    ASSERT_TRUE(state == ModelAfter(ops, acked) ||
                state == ModelAfter(ops, acked + 1))
        << acked << " operations returned";
  }
  EXPECT_GT(n, 200u);
}

}  // namespace
}  // namespace lsm
