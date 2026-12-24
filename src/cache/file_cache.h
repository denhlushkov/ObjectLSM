// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Limits how many table files are open at once (Options::max_open_files).
//
// Every live table is read through a file that this cache opened. The cache
// keeps the most recently used files open, closes the least recently used
// one when it needs room, and opens a closed file again, by its name, at its
// next read. The limit is strict: if every open file is being read, the next
// reader waits until one of them is done (a read never holds two files, so
// this cannot deadlock).
//
// The lookup is one short critical section per read. The files are opened,
// read and closed outside it.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>

#include "lsm/env.h"
#include "lsm/status.h"

namespace lsm {

class FileCache : public std::enable_shared_from_this<FileCache> {
 public:
  // At most max_open_files (>= 1) files of env are open at any moment.
  static std::shared_ptr<FileCache> Create(Env* env, size_t max_open_files);

  FileCache(const FileCache&) = delete;
  FileCache& operator=(const FileCache&) = delete;

  // Opens fname and returns a file that reads it through this cache; a file
  // that cannot be opened fails here. The returned object is safe for
  // concurrent use, keeps the cache alive, and closes the file for good when
  // it is destroyed.
  // REQUIRES: fname keeps its name and contents as long as that object lives.
  // A read that finds the name gone returns Corruption (never NotFound, which
  // means "no such key" to the callers of a lookup).
  Status Open(const std::string& fname,
              std::unique_ptr<RandomAccessFile>* file);

  size_t open_files() const;
  // Number of times a file was opened, the first time included.
  uint64_t total_opens() const;

 private:
  class CachedFile;
  struct Entry {
    explicit Entry(std::string name) : fname(std::move(name)) {}
    const std::string fname;
    std::unique_ptr<RandomAccessFile> file;  // null while it is closed
    int readers = 0;
    bool opening = false;  // one reader is opening it, the others wait
    std::list<Entry*>::iterator idle_position;  // if open and readers == 0
  };

  FileCache(Env* env, size_t max_open_files);

  // Makes entry->file open and counts the caller as its reader.
  Status Acquire(Entry* entry);
  void Release(Entry* entry);
  // Closes the file of an entry that nobody reads any more.
  void Close(Entry* entry);

  Env* const env_;
  const size_t max_open_files_;
  mutable std::mutex mu_;
  std::condition_variable changed_;
  size_t open_files_ = 0;  // files that are open, or are being opened
  uint64_t total_opens_ = 0;
  std::list<Entry*> idle_;  // open files without readers, least recent first
};

}  // namespace lsm
