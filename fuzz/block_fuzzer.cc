// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// F-01 (data and index blocks): Block::Create and the block iterator on
// arbitrary bytes.
//
// Oracle: Create fails only with Corruption; a scan ends after at most one
// entry per byte, with OK or Corruption; an error is sticky (the iterator
// stays invalid and keeps the status, also after a seek); and when a scan
// ends with OK and its keys are strictly increasing, a Seek to each key
// finds exactly that entry.
//
// The same bytes also go to each codec in the build: UncompressBlock returns
// OK or Corruption, and what CompressBlock makes of them comes back as it was.
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fuzz_util.h"
#include "lsm/comparator.h"
#include "sstable/block.h"
#include "sstable/block_builder.h"
#include "sstable/compression.h"

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  std::vector<std::string> seeds;
  for (int restart_interval : {1, 2, 16}) {
    BlockBuilder builder(restart_interval);
    for (const char* key : {"", "a", "ab", "abc", "abd", "b", "ba", "bb"}) {
      builder.Add(key, std::string(key) + "-value");
    }
    builder.Add("c", std::string(200, 'v'));  // a two-byte varint length
    seeds.emplace_back(builder.Finish());
  }
  BlockBuilder empty(16);
  seeds.emplace_back(empty.Finish());
  BlockBuilder large(16);
  for (int i = 100; i < 200; ++i) {
    large.Add("key" + std::to_string(i), "a value");
  }
  const std::string contents(large.Finish());
  for (const Compression codec : {Compression::kLz4, Compression::kZstd}) {
    std::string stored;
    if (CompressBlock(codec, contents, &stored)) {
      seeds.push_back(stored);
    }
  }
  return seeds;
}

}  // namespace lsm::fuzz

namespace {

void FuzzCodecs(const std::string& input) {
  using namespace lsm;
  for (const Compression codec : {Compression::kLz4, Compression::kZstd}) {
    if (!CompressionSupported(codec)) {
      continue;
    }
    std::string contents;
    const Status s = UncompressBlock(codec, input, &contents);
    FUZZ_CHECK(s.ok() || s.is_corruption());
    FUZZ_CHECK(s.ok() || contents.empty());
    std::string stored;
    if (CompressBlock(codec, input, &stored)) {
      FUZZ_CHECK(stored.size() < input.size());
      FUZZ_CHECK(UncompressBlock(codec, stored, &contents).ok());
      FUZZ_CHECK(contents == input);
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  FuzzCodecs(std::string(reinterpret_cast<const char*>(data), size));
  std::shared_ptr<const Block> block;
  const Status created = Block::Create(
      std::string(reinterpret_cast<const char*>(data), size), &block);
  if (!created.ok()) {
    FUZZ_CHECK(created.is_corruption());
    return 0;
  }
  const Comparator* cmp = BytewiseComparator();
  auto it = NewBlockIterator(block, cmp);
  std::vector<std::pair<std::string, std::string>> entries;
  bool increasing = true;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    FUZZ_CHECK(entries.size() <= size);
    if (!entries.empty() &&
        cmp->Compare(entries.back().first, it->key()) >= 0) {
      increasing = false;
    }
    entries.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  const Status scanned = it->status();
  FUZZ_CHECK(scanned.ok() || scanned.is_corruption());
  if (!scanned.ok()) {
    it->SeekToFirst();  // errors are sticky
    FUZZ_CHECK(!it->Valid());
    FUZZ_CHECK(it->status().is_corruption());
    return 0;
  }
  if (!increasing) {
    return 0;  // seeks assume sorted keys; the scan itself was fine
  }
  for (const auto& [key, value] : entries) {
    it->Seek(key);
    FUZZ_CHECK(it->status().ok());
    FUZZ_CHECK(it->Valid());
    FUZZ_CHECK(it->key() == key);
    FUZZ_CHECK(it->value() == value);
  }
  return 0;
}
