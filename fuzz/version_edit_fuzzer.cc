// The manifest record decoder on arbitrary bytes.
//
// Oracle: DecodeFrom returns OK or Corruption; a decoded edit holds only
// levels in range and file keys with room for the tag; and encoding a
// decoded edit gives bytes that decode to the same edit (encode, decode
// and encode again yield identical bytes).
#include <string>
#include <vector>

#include "db/version_edit.h"
#include "fuzz_util.h"

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  VersionEdit edit;
  edit.comparator_name = "lsm.BytewiseComparator";
  edit.log_number = FileNumber(12);
  edit.next_file_number = FileNumber(300);
  edit.last_sequence = 1u << 20;
  edit.DeleteFile(0, FileNumber(4));
  edit.DeleteFile(1, FileNumber(5));
  FileMetaData meta;
  meta.number = FileNumber(7);
  meta.file_size = 4096;
  meta.num_entries = 10;
  meta.smallest = MakeInternalKey("a", 3, kTypeValue);
  meta.largest = MakeInternalKey("z", 9, kTypeDeletion);
  edit.AddFile(1, meta);
  std::string full;
  edit.EncodeTo(&full);
  VersionEdit counters;
  counters.log_number = FileNumber(3);
  std::string small;
  counters.EncodeTo(&small);
  return {"", full, small};
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  VersionEdit edit;
  const Status s = edit.DecodeFrom(
      std::string_view(reinterpret_cast<const char*>(data), size));
  if (!s.ok()) {
    FUZZ_CHECK(s.is_corruption());
    return 0;
  }
  for (const auto& [level, number] : edit.deleted_files) {
    FUZZ_CHECK(level >= 0 && level < kNumLevels);
  }
  for (const auto& [level, meta] : edit.new_files) {
    FUZZ_CHECK(level >= 0 && level < kNumLevels);
    FUZZ_CHECK(meta.smallest.size() >= kTagSize);
    FUZZ_CHECK(meta.largest.size() >= kTagSize);
  }
  std::string encoded;
  edit.EncodeTo(&encoded);
  VersionEdit again;
  FUZZ_CHECK(again.DecodeFrom(encoded).ok());
  std::string reencoded;
  again.EncodeTo(&reencoded);
  FUZZ_CHECK(reencoded == encoded);
  return 0;
}
