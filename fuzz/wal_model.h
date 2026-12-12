// What a WAL file holds, worked out from the format (design doc 4.1 and 9.2)
// without any code of src/wal or src/util: the reference of the fuzz targets
// wal_reader and recovery. It has the whole file in memory and knows where
// each record begins and ends, so it can tell a record that the end of the
// file cut off from a record that is damaged. A reader that takes the one for
// the other loses the records after it without a word.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lsm::fuzz {

struct WalModel {
  enum class End { kClean, kTorn, kDamaged, kOtherVersion };
  struct Record {
    bool is_delete;
    std::string key;
    std::string value;
  };
  std::vector<Record> records;  // everything before the end
  End end = End::kClean;
  size_t valid_bytes = 0;  // the file header and the records
};

// CRC-32 (IEEE 802.3), bit by bit.
inline uint32_t ModelCrc32(const std::string& bytes) {
  uint32_t crc = 0xffffffffu;
  for (const char c : bytes) {
    crc ^= static_cast<unsigned char>(c);
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xedb88320u : 0u);
    }
  }
  return ~crc;
}

inline WalModel DecodeWal(const std::string& file) {
  using End = WalModel::End;
  auto u32 = [&](size_t at) {
    uint32_t v = 0;
    for (size_t i = 0; i < 4; ++i) {
      v |= uint32_t{static_cast<unsigned char>(file[at + i])} << (8 * i);
    }
    return v;
  };
  WalModel model;
  auto stop = [&](End end) {
    model.end = end;
    return model;
  };
  // Nothing but zeros up to the end: blocks that a crash left unwritten.
  auto zeros_from = [&](size_t at) {
    return file.find_first_not_of('\0', at) == std::string::npos;
  };

  if (file.empty()) {
    return stop(End::kClean);
  }
  if (file.size() < 8 || zeros_from(0)) {
    return stop(End::kTorn);
  }
  if (file.compare(0, 4, "LSML") != 0) {
    return stop(End::kDamaged);
  }
  if (u32(4) != 1) {
    return stop(End::kOtherVersion);
  }
  size_t at = 8;
  while (true) {
    model.valid_bytes = at;
    const size_t left = file.size() - at;
    if (left == 0) {
      return stop(End::kClean);
    }
    if (left < 17 || zeros_from(at)) {
      return stop(End::kTorn);
    }
    if (u32(at + 13) != ModelCrc32(file.substr(at, 13))) {
      return stop(End::kDamaged);
    }
    const int type = file[at + 4];
    const uint32_t key_size = u32(at + 5);
    const uint32_t value_size = u32(at + 9);
    constexpr uint32_t kMaxKey = 65536;
    constexpr uint32_t kMaxValue = 67108864 - kMaxKey;
    if ((type != 1 && type != 2) || (type == 2 && value_size != 0) ||
        key_size > kMaxKey || value_size > kMaxValue) {
      return stop(End::kDamaged);
    }
    if (left - 17 < size_t{key_size} + value_size) {
      return stop(End::kTorn);
    }
    const std::string key = file.substr(at + 17, key_size);
    const std::string value = file.substr(at + 17 + key_size, value_size);
    if (u32(at) != ModelCrc32(file.substr(at + 4, 9) + key + value)) {
      return stop(End::kDamaged);
    }
    model.records.push_back({type == 2, key, value});
    at += 17 + size_t{key_size} + value_size;
  }
}

}  // namespace lsm::fuzz
