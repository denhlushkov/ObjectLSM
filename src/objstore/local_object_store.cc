// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Object store in a directory of the local file system (lsm/object_store.h,
// NewLocalObjectStore).
//
// Layout under the root directory:
//
//   objects/   one file per object; a key "a/b/c" is objects/a.d/b.d/c.o
//   tmp/       objects being written, under random names
//
// Each part of a key is escaped (EscapePart) and gets a suffix: ".d" for a
// directory, ".o" for an object. "." is always escaped, so the suffixes never
// clash with a part, and the key "a" (a.o) and the key "a/b" (a.d/b.o) can
// both exist. Escaping every capital letter keeps keys that differ only in
// case apart on file systems that ignore case, and the suffix keeps names
// such as "con" or "nul", which Windows reserves, off the disk.
//
// A write fills a file in tmp/, syncs it, and then publishes it with one
// atomic step: a rename onto the object (kOverwrite), or a hard link to it,
// which fails if the object exists (kIfAbsent). Readers open the object once
// and read from that handle, so a replace or delete does not disturb a read
// in progress. On Windows that takes a handle opened with FILE_SHARE_DELETE
// and a rename with POSIX semantics (MoveOnto), and the failures that
// scanners of new files cause are retried (RetryPassingErrors). Directories
// are never removed: a writer in another process may be about to publish
// into one.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/object_store.h"
#include "objstore/object_key.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lsm {

namespace {

namespace fs = std::filesystem;

// Temporary files older than this are left by a crash.
constexpr auto kStaleTempAge = std::chrono::hours(1);

Status ErrorAt(const fs::path& path, const std::string& what,
               const std::error_code& ec) {
  return Status::IOError(path.generic_string() + ": " + what + ": " +
                         ec.message());
}

Status ErrnoAt(const fs::path& path, const std::string& what, int err) {
  return ErrorAt(path, what, std::error_code(err, std::generic_category()));
}

// ----------------------------------------------------------- key <-> path

bool IsPlain(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '-';
}

std::string EscapePart(std::string_view part) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(part.size());
  for (const char c : part) {
    if (IsPlain(c)) {
      out.push_back(c);
    } else {
      const auto b = static_cast<unsigned char>(c);
      out.push_back('%');
      out.push_back(kHex[b >> 4]);
      out.push_back(kHex[b & 0xF]);
    }
  }
  return out;
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// The inverse of EscapePart. False for a name EscapePart cannot produce.
bool UnescapePart(std::string_view name, std::string* part) {
  part->clear();
  for (size_t i = 0; i < name.size(); ++i) {
    if (IsPlain(name[i])) {
      part->push_back(name[i]);
      continue;
    }
    if (name[i] != '%' || i + 2 >= name.size()) {
      return false;
    }
    const int hi = HexValue(name[i + 1]);
    const int lo = HexValue(name[i + 2]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    const char c = static_cast<char>(hi * 16 + lo);
    if (IsPlain(c)) {
      return false;  // EscapePart never escapes a plain byte
    }
    part->push_back(c);
    i += 2;
  }
  return true;
}

constexpr std::string_view kDirSuffix = ".d";
constexpr std::string_view kObjectSuffix = ".o";

// The parts of a key between slashes; "a//b/" has the parts a, "", b, "".
std::vector<std::string_view> SplitKey(std::string_view key) {
  std::vector<std::string_view> parts;
  size_t start = 0;
  while (true) {
    const size_t slash = key.find('/', start);
    if (slash == std::string_view::npos) {
      parts.push_back(key.substr(start));
      return parts;
    }
    parts.push_back(key.substr(start, slash - start));
    start = slash + 1;
  }
}

// Appends the escaped name of one part. False if it is too long.
bool AppendPart(std::string_view part, std::string_view suffix,
                fs::path* path) {
  const std::string name = EscapePart(part);
  if (name.size() > kMaxLocalKeyPartSize) {
    return false;
  }
  *path /= name + std::string(suffix);
  return true;
}

// The file of an object. InvalidArgument for a key the contract refuses or a
// part that is too long.
Status ObjectPath(const fs::path& objects, const std::string& key,
                  fs::path* path) {
  Status s = CheckObjectKey(key);
  if (!s.ok()) {
    return s;
  }
  const std::vector<std::string_view> parts = SplitKey(key);
  fs::path p = objects;
  for (size_t i = 0; i < parts.size(); ++i) {
    const bool last = i + 1 == parts.size();
    if (!AppendPart(parts[i], last ? kObjectSuffix : kDirSuffix, &p)) {
      return Status::InvalidArgument(
          key + ": a part of the key is longer than " +
          std::to_string(kMaxLocalKeyPartSize) + " bytes once escaped");
    }
  }
#if defined(_WIN32)
  // Without long path support Windows refuses longer paths: MAX_PATH (260)
  // with its terminating null, less 12 for a directory.
  constexpr size_t kMaxFilePath = 259;
  constexpr size_t kMaxDirectoryPath = 247;
  if (p.native().size() > kMaxFilePath ||
      p.parent_path().native().size() > kMaxDirectoryPath) {
    return Status::InvalidArgument(
        key + ": its file path would be longer than Windows allows");
  }
#endif
  *path = std::move(p);
  return Status::OK();
}

// The key of the file at path, relative to the objects directory, or false
// if no key maps to it (a stray file).
bool KeyOfPath(const fs::path& relative, std::string* key) {
  key->clear();
  std::vector<std::string> names;
  for (const fs::path& component : relative) {
    names.push_back(component.generic_string());
  }
  std::string part;
  for (size_t i = 0; i < names.size(); ++i) {
    const std::string_view suffix =
        i + 1 == names.size() ? kObjectSuffix : kDirSuffix;
    std::string_view name = names[i];
    if (!name.ends_with(suffix)) {
      return false;
    }
    name.remove_suffix(suffix.size());
    if (!UnescapePart(name, &part)) {
      return false;
    }
    if (i > 0) {
      key->push_back('/');
    }
    key->append(part);
  }
  return !names.empty() && CheckObjectKey(*key).ok();
}

// ------------------------------------------------------- file system calls

fs::path PathFromUtf8(const std::string& name) {
#if defined(_WIN32)
  return fs::path(std::u8string(name.begin(), name.end()));
#else
  return fs::path(name);
#endif
}

// Makes the entries of a directory durable. NTFS journals directory
// metadata and Windows has no fsync for a directory, so there it does
// nothing.
Status SyncDirectory(const fs::path& dir) {
#if defined(_WIN32)
  (void)dir;
  return Status::OK();
#else
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return ErrnoAt(dir, "open directory", errno);
  }
  const int r = ::fsync(fd);
  const int err = errno;
  ::close(fd);
  return r == 0 ? Status::OK() : ErrnoAt(dir, "sync directory", err);
#endif
}

// Creates the directory of an object and its missing parents, and makes
// each new entry durable: a published object must not vanish with the
// directory that holds it.
Status EnsureDirectory(const fs::path& objects, const fs::path& dir) {
  std::error_code ec;
  if (fs::is_directory(dir, ec)) {
    return Status::OK();
  }
  fs::create_directories(dir, ec);
  if (ec && !fs::is_directory(dir)) {
    return ErrorAt(dir, "create directory", ec);
  }
  // Sync every directory from the new one's parent up to objects/: one of
  // them received a new entry.
  for (fs::path p = dir.parent_path();; p = p.parent_path()) {
    Status s = SyncDirectory(p);
    if (!s.ok() || p == objects || !p.has_relative_path()) {
      return s;
    }
  }
}

// A file opened for reading. Positional reads, so that one open file
// serves a whole GetRange whatever happens to the name meanwhile.
class ReadHandle {
 public:
  ReadHandle() = default;
  ReadHandle(const ReadHandle&) = delete;
  ReadHandle& operator=(const ReadHandle&) = delete;
  ~ReadHandle() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) {
      ::CloseHandle(handle_);
    }
#else
    if (fd_ >= 0) {
      ::close(fd_);
    }
#endif
  }

  // NotFound if no file has the name.
  Status Open(const fs::path& path) {
    path_ = path;
#if defined(_WIN32)
    handle_ =
        ::CreateFileW(path.c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      const DWORD err = ::GetLastError();
      if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
        return Status::NotFound(path.generic_string());
      }
      return ErrorAt(
          path, "open",
          std::error_code(static_cast<int>(err), std::system_category()));
    }
#else
    fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd_ < 0) {
      const int err = errno;
      if (err == ENOENT || err == ENOTDIR) {
        return Status::NotFound(path.generic_string());
      }
      return ErrnoAt(path, "open", err);
    }
#endif
    return Status::OK();
  }

  Status Size(uint64_t* size) const {
#if defined(_WIN32)
    LARGE_INTEGER n;
    if (!::GetFileSizeEx(handle_, &n)) {
      return LastError("size");
    }
    *size = static_cast<uint64_t>(n.QuadPart);
#else
    struct stat st {};
    if (::fstat(fd_, &st) != 0) {
      return ErrnoAt(path_, "stat", errno);
    }
    *size = static_cast<uint64_t>(st.st_size);
#endif
    return Status::OK();
  }

  // Reads exactly n bytes at offset into buf; the caller keeps them within
  // the file.
  Status ReadAt(uint64_t offset, size_t n, char* buf) const {
    while (n > 0) {
#if defined(_WIN32)
      const DWORD chunk = static_cast<DWORD>(
          std::min<size_t>(n, std::numeric_limits<DWORD>::max() / 2));
      OVERLAPPED at{};
      at.Offset = static_cast<DWORD>(offset);
      at.OffsetHigh = static_cast<DWORD>(offset >> 32);
      DWORD got = 0;
      if (!::ReadFile(handle_, buf, chunk, &got, &at)) {
        return LastError("read");
      }
#else
      const ssize_t got = ::pread(fd_, buf, n, static_cast<off_t>(offset));
      if (got < 0) {
        if (errno == EINTR) {
          continue;
        }
        return ErrnoAt(path_, "read", errno);
      }
#endif
      if (got == 0) {
        return Status::IOError(path_.generic_string() +
                               ": the file ended early");
      }
      buf += got;
      offset += static_cast<uint64_t>(got);
      n -= static_cast<size_t>(got);
    }
    return Status::OK();
  }

 private:
#if defined(_WIN32)
  Status LastError(const std::string& what) const {
    return ErrorAt(path_, what,
                   std::error_code(static_cast<int>(::GetLastError()),
                                   std::system_category()));
  }
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
  fs::path path_;
};

// On Windows, programs that scan new files (antivirus, the search indexer)
// open them for a moment without sharing them, and a rename, link or remove
// that meets such a handle fails with "access denied" or a sharing
// violation. Those failures pass: they are retried for up to a second.
bool IsPassingError([[maybe_unused]] const std::error_code& ec) {
#if defined(_WIN32)
  if (ec.category() == std::system_category()) {
    return ec.value() == ERROR_ACCESS_DENIED ||
           ec.value() == ERROR_SHARING_VIOLATION;
  }
  return ec == std::errc::permission_denied;
#else
  return false;
#endif
}

template <typename Op>
std::error_code RetryPassingErrors(Op op) {
  constexpr int kAttempts = 100;
  for (int attempt = 1;; ++attempt) {
    const std::error_code ec = op();
    if (!ec || attempt == kAttempts || !IsPassingError(ec)) {
      return ec;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

#if defined(_WIN32)
std::error_code LastWindowsError() {
  return std::error_code(static_cast<int>(::GetLastError()),
                         std::system_category());
}

// A plain rename cannot replace a file that a reader has open. A rename
// with POSIX semantics can, if every reader opened it with FILE_SHARE_DELETE
// (ReadHandle does): Windows 10 1607 and later, on NTFS.
std::error_code PosixRename(const fs::path& from, const fs::path& to) {
  constexpr DWORD kReplaceIfExists = 0x1;  // FILE_RENAME_FLAG_REPLACE_IF_EXISTS
  constexpr DWORD kPosixSemantics = 0x2;   // FILE_RENAME_FLAG_POSIX_SEMANTICS
  constexpr auto kFileRenameInfoEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
  const HANDLE h =
      ::CreateFileW(from.c_str(), DELETE | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return LastWindowsError();
  }
  const std::wstring target = to.native();
  std::vector<char> buf(sizeof(FILE_RENAME_INFO) +
                        target.size() * sizeof(wchar_t));
  auto* const info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
  const DWORD flags = kReplaceIfExists | kPosixSemantics;
  std::memcpy(info, &flags, sizeof(flags));  // Flags, in a union
  info->RootDirectory = nullptr;
  info->FileNameLength = static_cast<DWORD>(target.size() * sizeof(wchar_t));
  std::memcpy(info->FileName, target.c_str(),
              (target.size() + 1) * sizeof(wchar_t));
  std::error_code ec;
  if (!::SetFileInformationByHandle(h, kFileRenameInfoEx, info,
                                    static_cast<DWORD>(buf.size()))) {
    ec = LastWindowsError();
  }
  ::CloseHandle(h);
  return ec;
}
#endif

// Moves from onto to, replacing it atomically.
Status MoveOnto(const fs::path& from, const fs::path& to) {
#if defined(_WIN32)
  bool posix = true;
  const std::error_code ec = RetryPassingErrors([&] {
    if (posix) {
      std::error_code e = PosixRename(from, to);
      const int v = e.value();
      if (!e || (v != ERROR_INVALID_PARAMETER && v != ERROR_NOT_SUPPORTED &&
                 v != ERROR_INVALID_FUNCTION)) {
        return e;
      }
      posix = false;  // an older system or another file system
    }
    return ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)
               ? std::error_code()
               : LastWindowsError();
  });
#else
  std::error_code ec;
  fs::rename(from, to, ec);
#endif
  return ec ? ErrorAt(to, "rename", ec) : Status::OK();
}

std::FILE* OpenForWrite(const fs::path& path) {
#if defined(_WIN32)
  return _wfopen(path.c_str(), L"wbN");
#else
  return std::fopen(path.c_str(), "wbe");
#endif
}

int SyncFile(std::FILE* f) {
#if defined(_WIN32)
  return _commit(_fileno(f));
#else
  return ::fsync(fileno(f));
#endif
}

// ------------------------------------------------------------------- store

class LocalObjectStore;

class LocalObjectWriter final : public ObjectWriter {
 public:
  LocalObjectWriter(LocalObjectStore* store, fs::path target, WriteMode mode,
                    fs::path temp, std::FILE* file)
      : store_(store),
        target_(std::move(target)),
        mode_(mode),
        temp_(std::move(temp)),
        file_(file) {}

  ~LocalObjectWriter() override {
    if (file_ != nullptr) {
      std::fclose(file_);
    }
    if (!closed_) {
      std::error_code ec;
      fs::remove(temp_, ec);
    }
  }

  Status Append(std::string_view data) override {
    if (closed_) {
      return Status::IOError(target_.generic_string() +
                             ": the writer is closed");
    }
    if (!data.empty() &&
        std::fwrite(data.data(), 1, data.size(), file_) != data.size()) {
      return ErrnoAt(temp_, "write", errno);
    }
    return Status::OK();
  }

  Status Close() override;

 private:
  Status Publish();

  LocalObjectStore* const store_;
  const fs::path target_;
  const WriteMode mode_;
  const fs::path temp_;
  std::FILE* file_;
  bool closed_ = false;
  Status close_status_;
};

class LocalObjectStore final : public ObjectStore {
 public:
  explicit LocalObjectStore(const fs::path& root)
      : objects_(root / "objects"), temp_(root / "tmp") {
    std::random_device device;
    const auto now = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    temp_seed_ = (static_cast<uint64_t>(device()) << 32) ^ device() ^ now ^
                 reinterpret_cast<uintptr_t>(this);
  }

  Status Open() {
    std::error_code ec;
    for (const fs::path& dir : {objects_, temp_}) {
      fs::create_directories(dir, ec);
      if (!fs::is_directory(dir)) {
        return ErrorAt(dir, "create directory", ec);
      }
    }
    RemoveStaleTempFiles();
    return Status::OK();
  }

  const fs::path& objects() const { return objects_; }

  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    result->reset();
    fs::path target;
    Status s = ObjectPath(objects_, key, &target);
    if (!s.ok()) {
      return s;
    }
    const fs::path temp = temp_ / NewTempName();
    std::FILE* const file = OpenForWrite(temp);
    if (file == nullptr) {
      return ErrnoAt(temp, "create", errno);
    }
    *result = std::make_unique<LocalObjectWriter>(this, std::move(target), mode,
                                                  temp, file);
    return Status::OK();
  }

  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    data->clear();
    fs::path path;
    Status s = ObjectPath(objects_, key, &path);
    ReadHandle file;
    uint64_t size = 0;
    if (s.ok()) {
      s = file.Open(path);
    }
    if (s.ok()) {
      s = file.Size(&size);
    }
    if (!s.ok() || offset >= size) {
      return s;
    }
    const size_t len =
        static_cast<size_t>(std::min<uint64_t>(n, size - offset));
    std::string buf(len, '\0');
    s = file.ReadAt(offset, len, buf.data());
    if (s.ok()) {
      *data = std::move(buf);
    }
    return s;
  }

  Status GetSize(const std::string& key, uint64_t* size) override {
    *size = 0;
    fs::path path;
    Status s = ObjectPath(objects_, key, &path);
    ReadHandle file;
    if (s.ok()) {
      s = file.Open(path);
    }
    if (s.ok()) {
      s = file.Size(size);
    }
    return s;
  }

  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override;

  Status Delete(const std::string& key) override {
    fs::path path;
    Status s = ObjectPath(objects_, key, &path);
    if (!s.ok()) {
      return s;
    }
    bool removed = false;
    const std::error_code ec = RetryPassingErrors([&] {
      std::error_code e;
      removed = fs::remove(path, e);
      return e;
    });
    if (ec) {
      return ErrorAt(path, "remove", ec);
    }
    return removed ? SyncDirectory(path.parent_path()) : Status::OK();
  }

 private:
  std::string NewTempName() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string name;
    for (const uint64_t v : {temp_seed_, next_temp_.fetch_add(1)}) {
      for (int shift = 60; shift >= 0; shift -= 4) {
        name.push_back(kHex[(v >> shift) & 0xF]);
      }
      name.push_back('-');
    }
    name.back() = '.';
    return name + "tmp";
  }

  // Best effort: a file that cannot be removed now is tried again by the
  // next store opened here.
  void RemoveStaleTempFiles() {
    std::error_code ec;
    const auto cutoff = fs::file_time_type::clock::now() - kStaleTempAge;
    for (fs::directory_iterator it(temp_, ec), end; !ec && it != end;
         it.increment(ec)) {
      std::error_code entry_ec;
      const auto written = it->last_write_time(entry_ec);
      if (!entry_ec && written < cutoff) {
        fs::remove(it->path(), entry_ec);
      }
    }
  }

  const fs::path objects_;
  const fs::path temp_;
  uint64_t temp_seed_ = 0;
  std::atomic<uint64_t> next_temp_{0};
};

Status LocalObjectWriter::Close() {
  if (closed_) {
    return close_status_;
  }
  closed_ = true;
  close_status_ = Publish();
  if (!close_status_.ok()) {
    std::error_code ec;
    fs::remove(temp_, ec);
  }
  return close_status_;
}

Status LocalObjectWriter::Publish() {
  std::FILE* const f = file_;
  file_ = nullptr;
  if (std::fflush(f) != 0 || SyncFile(f) != 0) {
    const int err = errno;
    std::fclose(f);
    return ErrnoAt(temp_, "sync", err);
  }
  if (std::fclose(f) != 0) {
    return ErrnoAt(temp_, "close", errno);
  }
  const fs::path dir = target_.parent_path();
  Status s = EnsureDirectory(store_->objects(), dir);
  if (!s.ok()) {
    return s;
  }
  std::error_code ec;
  if (mode_ == WriteMode::kOverwrite) {
    s = MoveOnto(temp_, target_);
    if (!s.ok()) {
      return s;
    }
  } else {
    // A hard link fails if the name is taken, and is atomic: of racing
    // writers exactly one creates the name.
    ec = RetryPassingErrors([&] {
      std::error_code e;
      fs::create_hard_link(temp_, target_, e);
      return e;
    });
    if (ec) {
      std::error_code exists_ec;
      if (fs::exists(target_, exists_ec)) {
        return Status::AlreadyExists(target_.generic_string());
      }
      return ErrorAt(target_, "link", ec);
    }
    fs::remove(temp_, ec);  // the object stays under its own name
  }
  return SyncDirectory(dir);
}

Status LocalObjectStore::List(const std::string& prefix,
                              const std::string& start_after,
                              std::vector<ObjectInfo>* result) {
  result->clear();
  Status s = CheckObjectKeyText(prefix, "the prefix");
  if (s.ok()) {
    s = CheckObjectKeyText(start_after, "start_after");
  }
  if (!s.ok()) {
    return s;
  }
  // Every key with the prefix lies under the directory of the prefix's
  // complete parts: "a/b/c" -> objects/a.d/b.d.
  fs::path dir = objects_;
  const size_t last_slash = prefix.rfind('/');
  if (last_slash != std::string::npos) {
    const std::vector<std::string_view> parts =
        SplitKey(std::string_view(prefix).substr(0, last_slash));
    for (const std::string_view part : parts) {
      if (!AppendPart(part, kDirSuffix, &dir)) {
        return Status::OK();  // no key can have this prefix here
      }
    }
  }
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) {
    return Status::OK();
  }
  std::vector<ObjectInfo> found;
  std::string key;
  fs::recursive_directory_iterator it(dir, ec);
  for (const fs::recursive_directory_iterator end; !ec && it != end;
       it.increment(ec)) {
    const fs::path relative = it->path().lexically_relative(objects_);
    std::error_code entry_ec;
    if (it->is_directory(entry_ec)) {
      // Skip a directory none of whose keys can have the prefix.
      if (KeyOfPath(relative / "x.o", &key)) {
        key.pop_back();  // "x": what remains is the directory's key prefix
        if (!key.starts_with(prefix) && !prefix.starts_with(key)) {
          it.disable_recursion_pending();
        }
      }
      continue;
    }
    if (!KeyOfPath(relative, &key) || !key.starts_with(prefix) ||
        key <= start_after) {
      continue;
    }
    const uint64_t size = it->file_size(entry_ec);
    if (!entry_ec) {  // else it was deleted meanwhile
      found.push_back({key, size});
    }
  }
  if (ec) {
    return ErrorAt(dir, "list", ec);
  }
  std::sort(
      found.begin(), found.end(),
      [](const ObjectInfo& a, const ObjectInfo& b) { return a.key < b.key; });
  *result = std::move(found);
  return Status::OK();
}

}  // namespace

Status NewLocalObjectStore(const std::string& dir,
                           std::unique_ptr<ObjectStore>* result) {
  result->reset();
  fs::path root;
  try {
    root = PathFromUtf8(dir.empty() ? std::string(".") : dir);
  } catch (const std::exception&) {
    return Status::InvalidArgument(dir + ": the name is not valid UTF-8");
  }
  // Absolute, so that a later change of the working directory does not move
  // the store, and the path limit of Windows is measured on the real path.
  std::error_code ec;
  root = fs::absolute(root, ec).lexically_normal();
  if (ec) {
    return ErrorAt(dir, "absolute path", ec);
  }
  auto store = std::make_unique<LocalObjectStore>(root);
  Status s = store->Open();
  if (s.ok()) {
    *result = std::move(store);
  }
  return s;
}

}  // namespace lsm
