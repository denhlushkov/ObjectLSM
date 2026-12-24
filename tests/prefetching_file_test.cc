// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Reading in windows, the next one in a thread (sstable/prefetching_file.h).
#include "sstable/prefetching_file.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "test_util.h"

namespace lsm {
namespace {

// A file in memory that notes its reads, can hold them back, and fails the
// ones at chosen offsets.
class RecordingFile final : public RandomAccessFile {
 public:
  explicit RecordingFile(std::string data) : data_(std::move(data)) {}

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    std::unique_lock<std::mutex> lock(mu_);
    reads_.emplace_back(offset, n);
    started_.notify_all();
    if (offset == fail_at_) {
      return Status::IOError("injected");
    }
    const size_t from = std::min(static_cast<size_t>(offset), data_.size());
    const size_t len = std::min(n, data_.size() - from);
    std::copy_n(data_.data() + from, len, scratch);
    *result = std::string_view(scratch, len);
    return Status::OK();
  }
  void FailAt(uint64_t offset) {
    std::lock_guard<std::mutex> lock(mu_);
    fail_at_ = offset;
  }
  using Reads = std::vector<std::pair<uint64_t, size_t>>;
  // Once there have been n reads, at the latest after 30 s.
  Reads WaitForReads(size_t n) const {
    std::unique_lock<std::mutex> lock(mu_);
    started_.wait_for(lock, std::chrono::seconds(30),
                      [&] { return reads_.size() >= n; });
    return reads_;
  }

 private:
  const std::string data_;
  mutable std::mutex mu_;
  mutable std::condition_variable started_;
  mutable Reads reads_;
  uint64_t fail_at_ = UINT64_MAX;
};

std::string TestData(size_t n) {
  std::string data(n, '\0');
  for (size_t i = 0; i < n; ++i) {
    data[i] = static_cast<char>(i * 31 + i / 251);
  }
  return data;
}

std::string ReadAt(const PrefetchingFile& file, uint64_t offset, size_t n,
                   Status* status = nullptr) {
  std::string scratch(n, '\0');
  std::string_view result;
  const Status s = file.Read(offset, n, &result, scratch.data());
  if (status != nullptr) {
    *status = s;
  } else {
    EXPECT_OK(s);
  }
  return std::string(result);
}

using Reads = RecordingFile::Reads;

// The next window is fetched before anyone asks for it, from the constructor
// on, and nothing is read twice.
TEST(PrefetchingFileTest, FetchesOneWindowAhead) {
  const std::string data = TestData(1000);
  const RecordingFile base(data);
  const PrefetchingFile file(&base, data.size(), 300);
  EXPECT_EQ(base.WaitForReads(1), (Reads{{0, 300}}));
  EXPECT_EQ(ReadAt(file, 0, 100), data.substr(0, 100));
  EXPECT_EQ(base.WaitForReads(2), (Reads{{0, 300}, {300, 300}}));
  EXPECT_EQ(ReadAt(file, 100, 200), data.substr(100, 200));
  EXPECT_EQ(ReadAt(file, 300, 10), data.substr(300, 10));
  EXPECT_EQ(base.WaitForReads(3), (Reads{{0, 300}, {300, 300}, {600, 300}}));
  EXPECT_EQ(ReadAt(file, 310, 690), data.substr(310, 690));
  EXPECT_EQ(ReadAt(file, 1000, 5), "");
  EXPECT_EQ(base.WaitForReads(4),
            (Reads{{0, 300}, {300, 300}, {600, 300}, {900, 100}}));
}

// Reads of any size one after another, with gaps, give the file.
TEST(PrefetchingFileTest, AnySequenceOfReadsGivesTheFile) {
  const std::string data = TestData(5000);
  const RecordingFile base(data);
  std::mt19937 rng(7);
  for (const size_t window : {1, 7, 64, 1000, 5000, 9000}) {
    const PrefetchingFile file(&base, data.size(), window);
    size_t at = 0;
    while (at < data.size()) {
      const size_t n = rng() % 400;
      ASSERT_EQ(ReadAt(file, at, n), data.substr(at, n))
          << "window " << window << ", offset " << at;
      at += n + (rng() % 5 == 0 ? rng() % 1500 : 0);
    }
  }
}

TEST(PrefetchingFileTest, ReadsBackwardsAndFarAhead) {
  const std::string data = TestData(5000);
  const RecordingFile base(data);
  const PrefetchingFile file(&base, data.size(), 100);
  EXPECT_EQ(ReadAt(file, 4000, 50), data.substr(4000, 50));
  EXPECT_EQ(ReadAt(file, 10, 50), data.substr(10, 50));
  EXPECT_EQ(ReadAt(file, 4050, 100), data.substr(4050, 100));
}

// The read that needs the window gets its error, and the next one tries
// again.
TEST(PrefetchingFileTest, ErrorOfAFetchIsReturnedByTheReadThatNeedsIt) {
  const std::string data = TestData(1000);
  RecordingFile base(data);
  base.FailAt(300);
  const PrefetchingFile file(&base, data.size(), 300);
  EXPECT_EQ(ReadAt(file, 0, 300), data.substr(0, 300));
  Status s;
  ReadAt(file, 290, 20, &s);
  EXPECT_IO_ERROR(s);
  base.FailAt(UINT64_MAX);
  EXPECT_EQ(ReadAt(file, 290, 20), data.substr(290, 20));
}

TEST(PrefetchingFileTest, FileThatIsShorterThanItsLimitEndsTheRead) {
  const std::string data = TestData(250);
  const RecordingFile base(data);
  const PrefetchingFile file(&base, 1000, 100);
  EXPECT_EQ(ReadAt(file, 0, 400), data);
  EXPECT_EQ(ReadAt(file, 260, 10), "");
}

TEST(PrefetchingFileTest, EmptyFileAndDestructionDuringAFetch) {
  const RecordingFile empty("");
  EXPECT_EQ(ReadAt(PrefetchingFile(&empty, 0, 100), 0, 10), "");
  EXPECT_TRUE(empty.WaitForReads(0).empty());
  const RecordingFile base(TestData(1000));
  { const PrefetchingFile file(&base, 1000, 100); }
  EXPECT_EQ(base.WaitForReads(1).size(), 1u);
}

}  // namespace
}  // namespace lsm
