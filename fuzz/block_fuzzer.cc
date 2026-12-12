// F-01 (data and index blocks): Block::Create and the block iterator on
// arbitrary bytes.
//
// Oracle: Create fails only with Corruption; a scan ends after at most one
// entry per byte, with OK or Corruption; an error is sticky (the iterator
// stays invalid and keeps the status, also after a seek); and when a scan
// ends with OK and its keys are strictly increasing, a Seek to each key
// finds exactly that entry.
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fuzz_util.h"
#include "lsm/comparator.h"
#include "sstable/block.h"
#include "sstable/block_builder.h"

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
  return seeds;
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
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
