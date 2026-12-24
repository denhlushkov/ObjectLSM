// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What a WAL file holds, worked out from the format (design doc 4.1 and 9.2,
// src/wal/log_format.h) without any code of src/wal or src/util: the
// reference of the fuzz targets wal_reader and recovery. It has the whole file
// in memory and knows where each record begins and ends, so it can tell a
// record that the end of the file cut off from a record that is damaged. A
// reader that takes the one for the other loses the records after it without
// a word.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace lsm::fuzz {

struct WalModel {
  enum class End { kClean, kTorn, kDamaged, kOtherVersion };
  struct Write {
    bool is_delete;
    std::string key;
    std::string value;
  };
  struct Record {
    int type;  // 1 PUT, 2 DELETE, 3 BATCH
    std::string key;
    std::string value;
    std::vector<Write> writes;  // what the record does, in order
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

// A little-endian u32 at `at`.
inline uint32_t ModelU32(const std::string& s, size_t at) {
  uint32_t v = 0;
  for (size_t i = 0; i < 4; ++i) {
    v |= uint32_t{static_cast<unsigned char>(s[at + i])} << (8 * i);
  }
  return v;
}

constexpr uint32_t kModelMaxKey = 65536;
constexpr uint32_t kModelMaxValue = 67108864 - kModelMaxKey;
constexpr uint32_t kModelMaxBatch = 268435456;

// The writes of the value of a BATCH record: a count of at least 1, then
// that many entries "type | key length | value length | key | value", and
// nothing after them. False if the value is not that.
inline bool DecodeModelBatch(const std::string& batch,
                             std::vector<WalModel::Write>* writes) {
  if (batch.size() < 4 || ModelU32(batch, 0) == 0) {
    return false;
  }
  const uint32_t count = ModelU32(batch, 0);
  size_t at = 4;
  for (uint32_t i = 0; i < count; ++i) {
    if (batch.size() - at < 9) {
      return false;
    }
    const int type = batch[at];
    const uint32_t key_size = ModelU32(batch, at + 1);
    const uint32_t value_size = ModelU32(batch, at + 5);
    if ((type != 1 && type != 2) || (type == 2 && value_size != 0) ||
        key_size > kModelMaxKey || value_size > kModelMaxValue) {
      return false;
    }
    at += 9;
    if (batch.size() - at < uint64_t{key_size} + value_size) {
      return false;
    }
    writes->push_back({type == 2, batch.substr(at, key_size),
                       batch.substr(at + key_size, value_size)});
    at += size_t{key_size} + value_size;
  }
  return at == batch.size();
}

inline WalModel DecodeWal(const std::string& file) {
  using End = WalModel::End;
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
  // Version 1 has no batches; version 2 has them.
  const uint32_t version = ModelU32(file, 4);
  if (version != 1 && version != 2) {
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
    if (ModelU32(file, at + 13) != ModelCrc32(file.substr(at, 13))) {
      return stop(End::kDamaged);
    }
    const int type = file[at + 4];
    const uint32_t key_size = ModelU32(file, at + 5);
    const uint32_t value_size = ModelU32(file, at + 9);
    const bool batch = type == 3 && version == 2;
    if ((type != 1 && type != 2 && !batch) || (type == 2 && value_size != 0) ||
        (batch && key_size != 0) || key_size > kModelMaxKey ||
        value_size > (batch ? kModelMaxBatch : kModelMaxValue)) {
      return stop(End::kDamaged);
    }
    if (left - 17 < size_t{key_size} + value_size) {
      return stop(End::kTorn);
    }
    WalModel::Record record{type,
                            file.substr(at + 17, key_size),
                            file.substr(at + 17 + key_size, value_size),
                            {}};
    if (ModelU32(file, at) !=
        ModelCrc32(file.substr(at + 4, 9) + record.key + record.value)) {
      return stop(End::kDamaged);
    }
    if (!batch) {
      record.writes.push_back({type == 2, record.key, record.value});
    } else if (!DecodeModelBatch(record.value, &record.writes)) {
      return stop(End::kDamaged);
    }
    model.records.push_back(std::move(record));
    at += 17 + size_t{key_size} + value_size;
  }
}

}  // namespace lsm::fuzz
