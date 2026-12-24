// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Reads of a table through a buffer (sstable/buffered_file.h): a prefetched
// range, and readahead that grows while the reads go on in sequence.
#include "sstable/buffered_file.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>

#include "fault_env.h"
#include "lsm/env.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

// A file of 1 MiB of known bytes that counts its reads.
class BufferedFileTest : public ::testing::Test {
 protected:
  BufferedFileTest() : env_(NewMemEnv()), faults_(env_.get()) {
    Random rnd(3);
    contents_ = test::RandomBytes(&rnd, 1 << 20);
    EXPECT_OK(WriteStringToFile(env_.get(), contents_, "/f"));
    EXPECT_OK(faults_.NewRandomAccessFile("/f", &file_));
  }

  // Reads n bytes at offset through buffered and checks them.
  void Read(const BufferedFile& buffered, uint64_t offset, size_t n) {
    std::string scratch(n, '\0');
    std::string_view result;
    ASSERT_OK(buffered.Read(offset, n, &result, scratch.data()));
    ASSERT_EQ(result, std::string_view(contents_).substr(offset, n))
        << "offset " << offset;
  }

  std::unique_ptr<Env> env_;
  test::FaultInjectionEnv faults_;
  std::string contents_;
  std::unique_ptr<RandomAccessFile> file_;
};

TEST_F(BufferedFileTest, WithoutReadaheadEveryReadGoesToTheFile) {
  BufferedFile buffered(file_.get(), 0);
  for (uint64_t offset = 0; offset < 40960; offset += 4096) {
    Read(buffered, offset, 4096);
  }
  EXPECT_EQ(buffered.file_reads(), 10u);
}

TEST_F(BufferedFileTest, SequentialReadsGrowTheReadahead) {
  BufferedFile buffered(file_.get(), 256 * 1024);
  for (uint64_t offset = 0; offset < contents_.size(); offset += 4096) {
    Read(buffered, offset, 4096);
  }
  // 16 + 32 + 64 + 128 KiB, then 256 KiB at a time: 4 + 4 reads for 1 MiB.
  EXPECT_EQ(buffered.file_reads(), 8u);
  EXPECT_EQ(faults_.random_reads(), 8u);
}

TEST_F(BufferedFileTest, ReadsThatSkipALittleStillCountAsSequential) {
  BufferedFile buffered(file_.get(), 64 * 1024);
  // Every other block: as a scan whose other blocks are in the block cache.
  for (uint64_t offset = 0; offset < 512 * 1024; offset += 8192) {
    Read(buffered, offset, 4096);
  }
  EXPECT_LE(buffered.file_reads(), 12u);
}

TEST_F(BufferedFileTest, JumpsReadOnlyWhatIsAskedFor) {
  BufferedFile buffered(file_.get(), 256 * 1024);
  Random rnd(9);
  for (int i = 0; i < 50; ++i) {
    const uint64_t offset = 4096 * (1 + rnd.Uniform(200));
    Read(buffered, offset, 100);
    Read(buffered, offset + 100000, 100);  // never sequential
  }
  EXPECT_EQ(buffered.file_reads(), 100u);
}

TEST_F(BufferedFileTest, PrefetchServesTheReadsInsideIt) {
  BufferedFile buffered(file_.get(), 0);
  ASSERT_OK(buffered.Prefetch(1000, 5000));
  Read(buffered, 1000, 10);
  Read(buffered, 3000, 3000);
  Read(buffered, 5990, 10);
  EXPECT_EQ(buffered.file_reads(), 1u);
  Read(buffered, 5995, 10);  // reaches past the buffer
  Read(buffered, 999, 10);
  EXPECT_EQ(buffered.file_reads(), 3u);
}

TEST_F(BufferedFileTest, ExtendBackReadsOnlyWhatIsMissing) {
  BufferedFile buffered(file_.get(), 0);
  ASSERT_OK(buffered.Prefetch(5000, 1000));
  EXPECT_EQ(buffered.buffer_end(), 6000u);
  ASSERT_OK(buffered.ExtendBack(5000));  // nothing is missing
  ASSERT_OK(buffered.ExtendBack(5500));
  EXPECT_EQ(buffered.file_reads(), 1u);
  EXPECT_EQ(buffered.buffer_end(), 6000u);

  ASSERT_OK(buffered.ExtendBack(4999));  // one byte
  EXPECT_EQ(buffered.file_reads(), 2u);
  ASSERT_OK(buffered.ExtendBack(1000));
  EXPECT_EQ(buffered.file_reads(), 3u);
  EXPECT_EQ(buffered.buffer_end(), 6000u);
  Read(buffered, 1000, 5000);
  Read(buffered, 4990, 20);
  EXPECT_EQ(buffered.file_reads(), 3u);
}

TEST_F(BufferedFileTest, FailedExtendBackLeavesAnEmptyBuffer) {
  BufferedFile buffered(file_.get(), 0);
  ASSERT_OK(buffered.Prefetch(5000, 1000));
  faults_.SetFailing(test::FaultOp::kRead, true);
  EXPECT_IO_ERROR(buffered.ExtendBack(1000));
  faults_.ClearFaults();
  Read(buffered, 1000, 5000);
  EXPECT_EQ(buffered.file_reads(), 3u);

  ASSERT_OK(buffered.Prefetch(5000, 1000));
  faults_.SetShortReads(true);
  EXPECT_CORRUPTION(buffered.ExtendBack(1000));
  faults_.SetShortReads(false);
  Read(buffered, 1000, 5000);
}

TEST_F(BufferedFileTest, EndOfTheFileAndErrors) {
  BufferedFile buffered(file_.get(), 64 * 1024);
  const uint64_t size = contents_.size();
  Read(buffered, size - 100, 50);
  std::string scratch(100, '\0');
  std::string_view result;
  ASSERT_OK(buffered.Read(size - 50, 100, &result, scratch.data()));
  EXPECT_EQ(result, std::string_view(contents_).substr(size - 50));
  ASSERT_OK(buffered.Read(size, 100, &result, scratch.data()));
  EXPECT_TRUE(result.empty());

  faults_.SetFailing(test::FaultOp::kRead, true);
  BufferedFile failing(file_.get(), 64 * 1024);
  EXPECT_IO_ERROR(failing.Read(0, 100, &result, scratch.data()));
  EXPECT_TRUE(result.empty());
  EXPECT_IO_ERROR(failing.Prefetch(0, 100));
  faults_.ClearFaults();
  ASSERT_OK(failing.Read(0, 100, &result, scratch.data()));
  EXPECT_EQ(result, std::string_view(contents_).substr(0, 100));
}

}  // namespace
}  // namespace lsm
