// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Reading a table from start to end while the next part is on its way: for a
// compaction, which would otherwise wait for a request to the object store
// for every part it reads (docs/OBJECT_STORE.md 9.5).
//
// A PrefetchingFile reads through another file in windows of a fixed size. It
// keeps the current one and fetches the one after it in a thread, from the
// constructor on, so that several files that are opened together fetch their
// first windows at the same time. It holds up to two windows in memory.
//
// Like a BufferedFile it is for one thread at a time. The file below it is
// read from other threads, which RandomAccessFile allows.
#pragma once

#include <cstddef>
#include <cstdint>
#include <future>
#include <string>
#include <string_view>

#include "lsm/env.h"
#include "lsm/status.h"

namespace lsm {

class PrefetchingFile final : public RandomAccessFile {
 public:
  // file must outlive this object. Windows end at `limit`, the end of the
  // file at most. window > 0.
  PrefetchingFile(const RandomAccessFile* file, uint64_t limit, size_t window);
  // Waits for the fetch under way.
  ~PrefetchingFile() override;

  // *result points into the window or into scratch, and is valid until the
  // next Read. A read before the current window goes to the file; one past the
  // next window makes the windows go on from there. An error of a fetch is
  // returned by the read that needs its window.
  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override;

 private:
  struct Window {
    uint64_t offset = 0;
    std::string data;
    Status status;
    uint64_t end() const { return offset + data.size(); }
  };
  Window Fetch(uint64_t offset) const;
  // Starts to fetch the window at offset, if there is one.
  void StartFetch(uint64_t offset) const;
  // Makes the window that is being fetched, or else the one at offset, the
  // current one, and starts to fetch the one after it.
  void Advance(uint64_t offset) const;

  const RandomAccessFile* const file_;
  const uint64_t limit_;
  const size_t window_;
  mutable Window current_;
  mutable std::future<Window> next_;  // valid() while one is fetched
  mutable uint64_t next_offset_ = 0;  // of it
};

}  // namespace lsm
