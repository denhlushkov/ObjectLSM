// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// File system abstraction (VFS). Allows fault injection in tests
// (design doc, section 6.1, level L5).
//
// Contract (every implementation; one test runs every cell of the table
// against the real and the in-memory file system).
//
// What a call returns depends on what its path names: a file, a directory,
// nothing (a new name in an existing directory), or a path that cannot exist
// because the directory is missing ("no/x") or is a file ("f/x"):
//
// call                        file      directory  new name  no/x      f/x
// --------------------------  --------  ---------  --------  --------  --------
// NewSequentialFile           OK        IOError    NotFound  NotFound  NotFound
// NewRandomAccessFile         OK        IOError    NotFound  NotFound  NotFound
// NewWritableFile             truncate  IOError    create    NotFound  NotFound
// NewAppendableFile           append    IOError    create    NotFound  NotFound
// FileExists                  true      true       false     false     false
// GetFileSize                 OK        IOError    NotFound  NotFound  NotFound
// GetChildren                 IOError   OK         NotFound  NotFound  NotFound
// RemoveFile                  OK        IOError    NotFound  NotFound  NotFound
// RenameFile, source          OK        IOError    NotFound  NotFound  NotFound
// RenameFile, target          replace   IOError    create    NotFound  NotFound
// CreateDir                   IOError   OK         create    create    IOError
// SyncDir                     IOError   OK         NotFound  NotFound  NotFound
// LockFile                    OK        IOError    create    NotFound  NotFound
//
// So NotFound always means "nothing has this name", and IOError everything
// else that can go wrong: a path of the wrong kind, a refused access, a
// failing device. CreateDir creates the missing parents too, and creates
// nothing if it fails; no other call creates a directory.
//
// Further rules:
//  * RenameFile replaces an existing target atomically.
//  * A rename or a newly created file is durable only after SyncDir() of
//    its directory; file contents are durable only after Sync().
//  * After Close(), Append/Flush/Sync return IOError; Close is idempotent.
//  * Env and RandomAccessFile methods are safe to call from several threads;
//    a SequentialFile or WritableFile is used by one thread at a time.
//  * A path may contain "//", "." and a trailing slash. "" is the current
//    directory. On Windows, names are UTF-8.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// Sequential, forward-only reads (used by WAL replay).
class SequentialFile {
 public:
  virtual ~SequentialFile() = default;
  // Reads up to n bytes. *result may point into scratch (n bytes long).
  // Reaching end of file is not an error: *result is just shorter.
  virtual Status Read(size_t n, std::string_view* result, char* scratch) = 0;
  virtual Status Skip(uint64_t n) = 0;
};

// Positional reads; must be safe for concurrent use (used by SSTables).
class RandomAccessFile {
 public:
  virtual ~RandomAccessFile() = default;
  // *result may point into scratch or elsewhere; it is shorter than n only
  // at the end of the file.
  virtual Status Read(uint64_t offset, size_t n, std::string_view* result,
                      char* scratch) const = 0;
};

// Append-only output file.
class WritableFile {
 public:
  virtual ~WritableFile() = default;
  virtual Status Append(std::string_view data) = 0;
  // Push buffered data to the operating system.
  virtual Status Flush() = 0;
  // Push data to durable storage (fsync).
  virtual Status Sync() = 0;
  virtual Status Close() = 0;
};

// An exclusive lock on a file, held until the object is destroyed.
class FileLock {
 public:
  virtual ~FileLock() = default;
};

// A call that fails leaves its output empty: no file or lock object, an
// empty list of children.
class Env {
 public:
  virtual ~Env() = default;

  // Process-wide environment backed by the real file system. Never deleted.
  static Env* Default();

  virtual Status NewSequentialFile(const std::string& fname,
                                   std::unique_ptr<SequentialFile>* result) = 0;
  virtual Status NewRandomAccessFile(
      const std::string& fname, std::unique_ptr<RandomAccessFile>* result) = 0;
  // Creates (or truncates) a file for writing.
  virtual Status NewWritableFile(const std::string& fname,
                                 std::unique_ptr<WritableFile>* result) = 0;
  // Opens a file for appending, creating it if needed.
  virtual Status NewAppendableFile(const std::string& fname,
                                   std::unique_ptr<WritableFile>* result) = 0;

  virtual bool FileExists(const std::string& fname) = 0;
  // Names (not paths) of the entries of a directory.
  virtual Status GetChildren(const std::string& dir,
                             std::vector<std::string>* result) = 0;
  virtual Status RemoveFile(const std::string& fname) = 0;
  // Creates a directory and its parents; OK if it already exists.
  virtual Status CreateDir(const std::string& dirname) = 0;
  virtual Status GetFileSize(const std::string& fname, uint64_t* size) = 0;
  virtual Status RenameFile(const std::string& src,
                            const std::string& target) = 0;
  // Makes the entries of a directory (creations, renames, removals) durable.
  // "" is the current directory.
  virtual Status SyncDir(const std::string& dirname) = 0;

  // Takes an exclusive lock on fname (creating it). A second lock on the
  // same file, from this or another process, fails with IOError.
  virtual Status LockFile(const std::string& fname,
                          std::unique_ptr<FileLock>* lock) = 0;

  // How many files the process may have open at once, whoever opened them;
  // SIZE_MAX if there is no limit. See Options::max_open_files.
  virtual size_t MaxOpenFiles() const { return SIZE_MAX; }
};

// Purely in-memory environment, used by tests and fault injection.
std::unique_ptr<Env> NewMemEnv();

// The directory that holds the entry a path names: "a/b" and "a/b/" -> "a";
// "b" -> "", the current directory; "/b" and "/" -> "/".
std::string DirName(const std::string& path);

// Helpers.
Status WriteStringToFile(Env* env, std::string_view data,
                         const std::string& fname, bool sync = false);
// Replaces *data by the contents of fname.
Status ReadFileToString(Env* env, const std::string& fname, std::string* data);

}  // namespace lsm
