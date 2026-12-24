// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Env backed by the real file system: C stdio for file contents and
// std::filesystem for directory operations. Portable across POSIX and Windows.
// Error codes follow the contract in lsm/env.h.
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>

#include "lsm/env.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace lsm {

namespace {

namespace fs = std::filesystem;

Status ErrnoError(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::strerror(err));
}

Status FsError(const std::string& context, const std::error_code& ec) {
  return Status::IOError(context + ": " + ec.message());
}

// What a path names. Links are followed.
enum class PathKind { kFile, kDirectory, kNothing };

// The one place that tells the cases of the contract apart, so that no code
// below depends on the errors a particular system reports for them. "" is the
// current directory.
Status InspectPath(const std::string& name, fs::path* path, PathKind* kind) {
#if defined(_WIN32)
  try {
    *path = fs::path(std::u8string(name.begin(), name.end()));
  } catch (const std::exception&) {
    return Status::IOError(name + ": the name is not valid UTF-8");
  }
#else
  *path = fs::path(name);
#endif
  if (path->empty()) {
    *path = fs::path(".");
  }
  std::error_code ec;
  switch (fs::status(*path, ec).type()) {
    case fs::file_type::none:
      return FsError(name, ec);  // e.g. a directory that may not be searched
    case fs::file_type::not_found:
      *kind = PathKind::kNothing;
      break;
    case fs::file_type::directory:
      *kind = PathKind::kDirectory;
      break;
    default:
      *kind = PathKind::kFile;
      break;
  }
  return Status::OK();
}

// For calls that need an existing file.
Status InspectFile(const std::string& name, fs::path* path) {
  PathKind kind;
  Status s = InspectPath(name, path, &kind);
  if (s.ok() && kind == PathKind::kNothing) {
    s = Status::NotFound(name);
  }
  if (s.ok() && kind == PathKind::kDirectory) {
    s = Status::IOError(name + ": is a directory");
  }
  return s;
}

// For calls that need an existing directory.
Status InspectDirectory(const std::string& name, fs::path* path) {
  PathKind kind;
  Status s = InspectPath(name, path, &kind);
  if (s.ok() && kind == PathKind::kNothing) {
    s = Status::NotFound(name);
  }
  if (s.ok() && kind == PathKind::kFile) {
    s = Status::IOError(name + ": is not a directory");
  }
  return s;
}

// For calls that create a file or replace an existing one.
Status InspectFileToCreate(const std::string& name, fs::path* path) {
  PathKind kind;
  Status s = InspectPath(name, path, &kind);
  if (s.ok() && kind == PathKind::kDirectory) {
    s = Status::IOError(name + ": is a directory");
  }
  if (s.ok() && kind == PathKind::kNothing) {
    std::error_code ec;
    const fs::path parent = path->parent_path();
    if (!parent.empty() && !fs::is_directory(parent, ec)) {
      s = Status::NotFound(name);
    }
  }
  return s;
}

// No child process inherits the files: it could keep a LOCK file locked after
// the engine is gone.
std::FILE* OpenStream(const fs::path& path, const std::string& mode) {
#if defined(_WIN32)
  const std::wstring wide_mode(mode.begin(), mode.end());
  return _wfopen(path.c_str(), (wide_mode + L"N").c_str());
#else
  return std::fopen(path.c_str(), (mode + "e").c_str());
#endif
}

int SyncStream(std::FILE* f) {
#if defined(_WIN32)
  return _commit(_fileno(f));
#else
  return ::fsync(fileno(f));
#endif
}

class StdSequentialFile final : public SequentialFile {
 public:
  StdSequentialFile(std::string fname, std::FILE* f)
      : fname_(std::move(fname)), file_(f) {}
  ~StdSequentialFile() override { std::fclose(file_); }

  Status Read(size_t n, std::string_view* result, char* scratch) override {
    const size_t r = std::fread(scratch, 1, n, file_);
    *result = std::string_view(scratch, r);
    if (r < n && std::ferror(file_)) {
      const int err = errno;
      std::clearerr(file_);
      return ErrnoError(fname_, err);
    }
    return Status::OK();
  }

  Status Skip(uint64_t n) override {
#if defined(_WIN32)
    const int r = _fseeki64(file_, static_cast<__int64>(n), SEEK_CUR);
#else
    const int r = fseeko(file_, static_cast<off_t>(n), SEEK_CUR);
#endif
    return r == 0 ? Status::OK() : ErrnoError(fname_, errno);
  }

 private:
  std::string fname_;
  std::FILE* file_;
};

#if defined(_WIN32)
// The C runtime has no positional read, so the reads of one file take turns.
class StdRandomAccessFile final : public RandomAccessFile {
 public:
  StdRandomAccessFile(std::string fname, std::FILE* f)
      : fname_(std::move(fname)), file_(f) {}
  ~StdRandomAccessFile() override { std::fclose(file_); }

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    *result = {};
    std::lock_guard<std::mutex> lock(mu_);
    if (_fseeki64(file_, static_cast<__int64>(offset), SEEK_SET) != 0) {
      return ErrnoError(fname_, errno);
    }
    const size_t r = std::fread(scratch, 1, n, file_);
    if (r < n && std::ferror(file_)) {
      const int err = errno;
      std::clearerr(file_);
      return ErrnoError(fname_, err);
    }
    *result = std::string_view(scratch, r);
    return Status::OK();
  }

 private:
  const std::string fname_;
  mutable std::mutex mu_;
  std::FILE* const file_;
};
#else
// pread keeps no position in the file, so readers do not wait for each other.
class StdRandomAccessFile final : public RandomAccessFile {
 public:
  StdRandomAccessFile(std::string fname, int fd)
      : fname_(std::move(fname)), fd_(fd) {}
  ~StdRandomAccessFile() override { ::close(fd_); }

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    *result = {};
    size_t done = 0;
    while (done < n) {
      const ssize_t r = ::pread(fd_, scratch + done, n - done,
                                static_cast<off_t>(offset + done));
      if (r < 0) {
        return ErrnoError(fname_, errno);
      }
      if (r == 0) {
        break;  // end of file
      }
      done += static_cast<size_t>(r);
    }
    *result = std::string_view(scratch, done);
    return Status::OK();
  }

 private:
  const std::string fname_;
  const int fd_;
};
#endif

class StdWritableFile final : public WritableFile {
 public:
  StdWritableFile(std::string fname, std::FILE* f)
      : fname_(std::move(fname)), file_(f) {}
  ~StdWritableFile() override {
    if (file_ != nullptr) {
      std::fclose(file_);
    }
  }

  Status Append(std::string_view data) override {
    if (file_ == nullptr) {
      return Closed();
    }
    if (std::fwrite(data.data(), 1, data.size(), file_) != data.size()) {
      return ErrnoError(fname_, errno);
    }
    return Status::OK();
  }

  Status Flush() override {
    if (file_ == nullptr) {
      return Closed();
    }
    return std::fflush(file_) == 0 ? Status::OK() : ErrnoError(fname_, errno);
  }

  Status Sync() override {
    Status s = Flush();
    if (s.ok() && SyncStream(file_) != 0) {
      s = ErrnoError(fname_, errno);
    }
    return s;
  }

  Status Close() override {
    if (file_ == nullptr) {
      return Status::OK();
    }
    const int r = std::fclose(file_);
    file_ = nullptr;
    return r == 0 ? Status::OK() : ErrnoError(fname_, errno);
  }

 private:
  Status Closed() const { return Status::IOError(fname_ + ": file is closed"); }

  std::string fname_;
  std::FILE* file_;
};

// The system releases the lock when the descriptor is closed.
class StdFileLock final : public FileLock {
 public:
  explicit StdFileLock(int fd) : fd_(fd) {}
  ~StdFileLock() override {
#if defined(_WIN32)
    _close(fd_);
#else
    ::close(fd_);
#endif
  }

 private:
  const int fd_;
};

class StdEnv final : public Env {
 public:
  Status NewSequentialFile(const std::string& fname,
                           std::unique_ptr<SequentialFile>* result) override {
    result->reset();
    fs::path path;
    Status s = InspectFile(fname, &path);
    if (!s.ok()) {
      return s;
    }
    std::FILE* const f = OpenStream(path, "rb");
    if (f == nullptr) {
      return ErrnoError(fname, errno);
    }
    *result = std::make_unique<StdSequentialFile>(fname, f);
    return Status::OK();
  }

  Status NewRandomAccessFile(
      const std::string& fname,
      std::unique_ptr<RandomAccessFile>* result) override {
    result->reset();
    fs::path path;
    Status s = InspectFile(fname, &path);
    if (!s.ok()) {
      return s;
    }
#if defined(_WIN32)
    std::FILE* const f = OpenStream(path, "rb");
    const bool opened = f != nullptr;
#else
    const int f = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    const bool opened = f >= 0;
#endif
    if (!opened) {
      return ErrnoError(fname, errno);
    }
    *result = std::make_unique<StdRandomAccessFile>(fname, f);
    return Status::OK();
  }

  Status NewWritableFile(const std::string& fname,
                         std::unique_ptr<WritableFile>* result) override {
    return OpenForWrite(fname, "wb", result);
  }

  Status NewAppendableFile(const std::string& fname,
                           std::unique_ptr<WritableFile>* result) override {
    return OpenForWrite(fname, "ab", result);
  }

  bool FileExists(const std::string& fname) override {
    fs::path path;
    PathKind kind;
    return InspectPath(fname, &path, &kind).ok() && kind != PathKind::kNothing;
  }

  Status GetChildren(const std::string& dir,
                     std::vector<std::string>* result) override {
    result->clear();
    fs::path path;
    Status s = InspectDirectory(dir, &path);
    if (!s.ok()) {
      return s;
    }
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(path, ec), end; !ec && it != end;
         it.increment(ec)) {
#if defined(_WIN32)
      const std::u8string name = it->path().filename().u8string();
      names.emplace_back(name.begin(), name.end());
#else
      names.push_back(it->path().filename().string());
#endif
    }
    if (ec) {
      return FsError(dir, ec);
    }
    result->swap(names);
    return Status::OK();
  }

  Status RemoveFile(const std::string& fname) override {
    fs::path path;
    Status s = InspectFile(fname, &path);
    std::error_code ec;
    if (s.ok() && !fs::remove(path, ec)) {
      // Without an error, somebody else removed the file in the meantime.
      s = ec ? FsError(fname, ec) : Status::NotFound(fname);
    }
    return s;
  }

  Status CreateDir(const std::string& dirname) override {
    fs::path path;
    PathKind kind;
    Status s = InspectPath(dirname, &path, &kind);
    if (s.ok() && kind == PathKind::kFile) {
      s = Status::IOError(dirname + ": is not a directory");
    }
    if (s.ok() && kind == PathKind::kNothing) {
      std::error_code ec;
      fs::create_directories(path, ec);
      if (ec) {
        s = FsError(dirname, ec);
      }
    }
    return s;
  }

  Status GetFileSize(const std::string& fname, uint64_t* size) override {
    *size = 0;
    fs::path path;
    Status s = InspectFile(fname, &path);
    if (!s.ok()) {
      return s;
    }
    std::error_code ec;
    const std::uintmax_t n = fs::file_size(path, ec);
    if (ec) {
      return FsError(fname, ec);
    }
    *size = static_cast<uint64_t>(n);
    return Status::OK();
  }

  Status RenameFile(const std::string& src,
                    const std::string& target) override {
    fs::path from;
    fs::path to;
    Status s = InspectFile(src, &from);
    if (s.ok()) {
      s = InspectFileToCreate(target, &to);
    }
    if (!s.ok()) {
      return s;
    }
    std::error_code ec;
    fs::rename(from, to, ec);
    return ec ? FsError(src, ec) : Status::OK();
  }

  Status SyncDir(const std::string& dirname) override {
    fs::path path;
    Status s = InspectDirectory(dirname, &path);
#if !defined(_WIN32)
    // NTFS journals directory metadata, and the C runtime has no fsync for a
    // directory, so on Windows there is nothing more to do.
    if (s.ok()) {
      const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (fd < 0 || ::fsync(fd) != 0) {
        s = ErrnoError(dirname, errno);
      }
      if (fd >= 0) {
        ::close(fd);
      }
    }
#endif
    return s;
  }

  // Both systems refuse a second lock of the same file also within one
  // process: flock and the share mode belong to the opened file.
  Status LockFile(const std::string& fname,
                  std::unique_ptr<FileLock>* lock) override {
    lock->reset();
    fs::path path;
    Status s = InspectFileToCreate(fname, &path);
    if (!s.ok()) {
      return s;
    }
    int fd = -1;
#if defined(_WIN32)
    const errno_t err = _wsopen_s(&fd, path.c_str(),
                                  _O_RDWR | _O_CREAT | _O_BINARY | _O_NOINHERIT,
                                  _SH_DENYRW, _S_IREAD | _S_IWRITE);
    if (err != 0) {
      return ErrnoError(fname + ": locked or not writable", err);
    }
#else
    fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
      return ErrnoError(fname, errno);
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
      const int err = errno;
      ::close(fd);
      return ErrnoError(fname + ": cannot be locked", err);
    }
#endif
    *lock = std::make_unique<StdFileLock>(fd);
    return Status::OK();
  }

  size_t MaxOpenFiles() const override {
#if defined(_WIN32)
    return static_cast<size_t>(_getmaxstdio());
#else
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0 ||
        limit.rlim_cur == RLIM_INFINITY) {
      return SIZE_MAX;
    }
    return static_cast<size_t>(limit.rlim_cur);
#endif
  }

 private:
  static Status OpenForWrite(const std::string& fname, const char* mode,
                             std::unique_ptr<WritableFile>* result) {
    result->reset();
    fs::path path;
    Status s = InspectFileToCreate(fname, &path);
    if (!s.ok()) {
      return s;
    }
    std::FILE* const f = OpenStream(path, mode);
    if (f == nullptr) {
      return ErrnoError(fname, errno);
    }
    *result = std::make_unique<StdWritableFile>(fname, f);
    return Status::OK();
  }
};

}  // namespace

Env* Env::Default() {
  static StdEnv env;
  return &env;
}

}  // namespace lsm
