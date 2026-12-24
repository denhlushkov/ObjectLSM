// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// F-01: Table::Open, scans and point lookups on arbitrary bytes. The first
// input byte picks the reader's options: plain keys with a filter over the
// whole key, or the engine's internal keys with a filter over user keys. The
// seeds have tables of each codec in the build.
//
// Oracle: Open fails only with Corruption, NotSupported (another format
// version, unknown flags or a codec that is not in the build) or
// InvalidArgument (a table written with another comparator or filter mode); a
// scan ends after at most one entry per byte (that of a table of version 3,
// whose blocks may be compressed, is cut after kMaxEntries) with OK or
// Corruption and keeps a Corruption on later seeks; and when a scan ends with OK and its keys are strictly increasing, a
// lookup of each key returns OK or Corruption, and a value it finds is the
// value the scan returned for that key.
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "format/dbformat.h"
#include "fuzz_util.h"
#include "lsm/compression.h"
#include "lsm/env.h"
#include "sstable/table.h"
#include "sstable/table_builder.h"

namespace {

constexpr size_t kMaxEntries = 100000;

const lsm::InternalKeyComparator* InternalComparator() {
  static const lsm::InternalKeyComparator icmp(lsm::BytewiseComparator());
  return &icmp;
}

lsm::TableOptions OptionsFor(uint8_t mode) {
  lsm::TableOptions options =
      (mode & 1) == 0 ? lsm::TableOptions(lsm::BytewiseComparator(), false)
                      : lsm::TableOptions(InternalComparator(), true);
  options.block_size = 64;  // several data blocks even in small inputs
  options.block_restart_interval = 4;
  return options;
}

}  // namespace

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  std::vector<std::string> seeds;
  auto add = [&seeds](uint8_t mode, Compression compression) {
    for (int n : {0, 1, 12}) {
      auto env = NewMemEnv();
      std::unique_ptr<WritableFile> file;
      FUZZ_CHECK(env->NewWritableFile("/t.sst", &file).ok());
      TableOptions options = OptionsFor(mode);
      options.compression = compression;
      if (compression != Compression::kNone) {
        options.block_size = 512;  // enough to get smaller
      }
      TableBuilder builder(options, file.get());
      for (int i = 0; i < n; ++i) {
        std::string key = "key" + std::to_string(100 + i);
        if (mode == 1) {
          key = MakeInternalKey(key, static_cast<SequenceNumber>(i + 1),
                                i % 3 == 2 ? kTypeDeletion : kTypeValue);
        }
        builder.Add(key, std::string(static_cast<size_t>(i % 5) * 7, 'v'));
      }
      FUZZ_CHECK(builder.Finish().ok());
      FUZZ_CHECK(file->Close().ok());
      std::string contents;
      FUZZ_CHECK(ReadFileToString(env.get(), "/t.sst", &contents).ok());
      seeds.push_back(std::string(1, static_cast<char>(mode)) + contents);
    }
  };
  for (const Compression compression :
       {Compression::kNone, Compression::kLz4, Compression::kZstd}) {
    if (CompressionSupported(compression)) {
      add(0, compression);
      add(1, compression);
    }
  }
  return seeds;
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  if (size == 0) {
    return 0;
  }
  const TableOptions options = OptionsFor(data[0]);
  const std::string contents(reinterpret_cast<const char*>(data) + 1, size - 1);
  auto env = NewMemEnv();
  FUZZ_CHECK(WriteStringToFile(env.get(), contents, "/t.sst", false).ok());
  std::unique_ptr<RandomAccessFile> file;
  FUZZ_CHECK(env->NewRandomAccessFile("/t.sst", &file).ok());
  LRUCache cache(4096, 0);  // small: hits and evictions
  std::shared_ptr<Table> table;
  const Status opened =
      Table::Open(options, std::move(file), contents.size(), &cache, &table);
  if (!opened.ok()) {
    FUZZ_CHECK(opened.is_corruption() || opened.is_not_supported() ||
               opened.is_invalid_argument());
    FUZZ_CHECK(table == nullptr);
    return 0;
  }

  const bool compressed = table->index().format_version > 2;
  std::vector<std::pair<std::string, std::string>> entries;
  bool increasing = true;
  auto it = table->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    if (compressed && entries.size() == kMaxEntries) {
      return 0;
    }
    FUZZ_CHECK(compressed || entries.size() <= size);
    if (!entries.empty() &&
        options.comparator->Compare(entries.back().first, it->key()) >= 0) {
      increasing = false;
    }
    entries.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  const Status scanned = it->status();
  FUZZ_CHECK(scanned.ok() || scanned.is_corruption());
  if (!scanned.ok()) {
    it->SeekToFirst();
    FUZZ_CHECK(!it->Valid());
    FUZZ_CHECK(it->status().is_corruption());
    return 0;
  }
  if (!increasing) {
    return 0;
  }
  for (const auto& [key, value] : entries) {
    std::string found_value;
    bool found = false;
    const Status s = table->Get(key, &found_value, &found);
    FUZZ_CHECK(s.ok() || s.is_corruption());
    if (s.ok() && found) {
      FUZZ_CHECK(found_value == value);
    }
  }
  return 0;
}
