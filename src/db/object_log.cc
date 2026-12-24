// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/object_log.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "util/coding.h"
#include "util/crc32.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace lsm {

namespace {

constexpr std::string_view kManifestDir = "manifest/";
constexpr std::string_view kWalDir = "wal/";
constexpr char kWalMagic[4] = {'L', 'S', 'M', 'W'};
constexpr size_t kNumberDigits = 20;
constexpr size_t kVersionOffset = 4;
constexpr size_t kEpochOffset = 8;
constexpr size_t kIdOffset = 16;
constexpr size_t kCrcOffset = kIdOffset + kWriterIdSize;
static_assert(kCrcOffset + 4 == kWalObjectHeaderSize);

std::string NumberedKey(const std::string& dir, uint64_t number) {
  char buf[kNumberDigits + 1];
  std::snprintf(buf, sizeof(buf), "%020llu",
                static_cast<unsigned long long>(number));
  return dir + buf;
}

class StringSequentialFile final : public SequentialFile {
 public:
  explicit StringSequentialFile(std::string_view data) : data_(data) {}

  Status Read(size_t n, std::string_view* result, char* /*scratch*/) override {
    const size_t len = std::min(n, data_.size() - pos_);
    *result = data_.substr(pos_, len);
    pos_ += len;
    return Status::OK();
  }

  Status Skip(uint64_t n) override {
    pos_ += static_cast<size_t>(std::min<uint64_t>(n, data_.size() - pos_));
    return Status::OK();
  }

 private:
  const std::string_view data_;
  size_t pos_ = 0;
};

}  // namespace

std::string ManifestObjectDir(const std::string& prefix) {
  return prefix + std::string(kManifestDir);
}

std::string WalObjectDir(const std::string& prefix) {
  return prefix + std::string(kWalDir);
}

std::string ManifestObjectKey(const std::string& prefix, uint64_t number) {
  return NumberedKey(ManifestObjectDir(prefix), number);
}

std::string WalObjectKey(const std::string& prefix, uint64_t id) {
  return NumberedKey(WalObjectDir(prefix), id);
}

bool ParseLogObjectKey(std::string_view key, std::string_view dir,
                       uint64_t* number) {
  if (!key.starts_with(dir) || key.size() != dir.size() + kNumberDigits) {
    return false;
  }
  uint64_t value = 0;
  for (const char c : key.substr(dir.size())) {
    if (c < '0' || c > '9') {
      return false;
    }
    const auto digit = static_cast<uint64_t>(c - '0');
    if (value > (UINT64_MAX - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
  }
  *number = value;
  return true;
}

std::string EncodeManifestObject(const VersionEdit& snapshot) {
  std::string record;
  snapshot.EncodeTo(&record);
  assert(record.size() <= kManifestLimits.max_value_size);
  std::string data;
  wal::EncodeFileHeader(&data);
  wal::EncodeRecord(wal::RecordType::kPut, {}, record, &data);
  return data;
}

Status DecodeManifestObject(std::string_view data, VersionEdit* snapshot) {
  *snapshot = VersionEdit();
  StringSequentialFile file(data);
  wal::Reader reader(&file, kManifestLimits);
  wal::Record record;
  if (!reader.ReadRecord(&record)) {
    return reader.status().ok() ? Status::Corruption("holds no version edit")
                                : reader.status();
  }
  if (record.type != wal::RecordType::kPut || !record.key.empty()) {
    return Status::Corruption("the record is not a version edit");
  }
  wal::Record extra;
  if (reader.ReadRecord(&extra)) {
    return Status::Corruption("holds more than one record");
  }
  if (!reader.status().ok()) {
    return reader.status();
  }
  if (reader.end() != wal::LogEnd::kClean) {
    return Status::Corruption("is cut short");
  }
  return snapshot->DecodeFrom(record.value);
}

uint64_t FenceSize() { return kWalObjectHeaderSize + EmptyLog().size(); }

uint64_t WallClockMs() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now);
  return ms.count() > 0 ? static_cast<uint64_t>(ms.count()) : 0;
}

std::string EmptyLog() {
  std::string log;
  wal::EncodeFileHeader(&log);
  return log;
}

std::string EncodeWalObject(const WriterTag& writer, std::string_view log) {
  assert(writer.id.size() == kWriterIdSize);
  std::string data;
  data.reserve(kWalObjectHeaderSize + log.size());
  data.append(kWalMagic, sizeof(kWalMagic));
  PutFixed32(&data, kWalObjectVersion);
  PutFixed64(&data, writer.epoch);
  data.append(writer.id, 0, kWriterIdSize);
  PutFixed32(&data, crc32::Value(data.data(), kCrcOffset));
  data.append(log.data(), log.size());
  return data;
}

Status DecodeWalObject(std::string_view data, WalObject* object) {
  *object = WalObject();
  if (data.size() < kWalObjectHeaderSize) {
    return Status::Corruption("shorter than the header of a WAL object");
  }
  if (std::memcmp(data.data(), kWalMagic, sizeof(kWalMagic)) != 0) {
    return Status::Corruption("not a WAL object (bad magic)");
  }
  if (DecodeFixed32(data.data() + kCrcOffset) !=
      crc32::Value(data.data(), kCrcOffset)) {
    return Status::Corruption("header checksum mismatch");
  }
  const uint32_t version = DecodeFixed32(data.data() + kVersionOffset);
  if (version != kWalObjectVersion) {
    return Status::NotSupported("WAL object of format version " +
                                std::to_string(version));
  }
  object->writer.epoch = DecodeFixed64(data.data() + kEpochOffset);
  if (object->writer.epoch == 0) {
    return Status::Corruption("WAL object of epoch 0");
  }
  object->writer.id = std::string(data.substr(kIdOffset, kWriterIdSize));
  object->log = data.substr(kWalObjectHeaderSize);
  return Status::OK();
}

std::unique_ptr<SequentialFile> NewStringSequentialFile(std::string_view data) {
  return std::make_unique<StringSequentialFile>(data);
}

Status CreateObject(ObjectStore& store, const std::string& key,
                    std::string_view data, std::string* existing) {
  const Status s = store.Put(key, data, WriteMode::kIfAbsent);
  if (s.ok() || (!s.is_already_exists() && !s.is_io_error())) {
    return s;
  }
  // AlreadyExists: an earlier attempt of this writer may have written the
  // object, e.g. a retry inside the store. IOError: the write may have taken
  // effect, its answer lost.
  std::string found;
  const Status read = store.Get(key, &found);
  if (read.ok()) {
    if (found == data) {
      return Status::OK();
    }
    if (existing != nullptr) {
      *existing = std::move(found);
    }
    return Status::AlreadyExists(key + ": written by another writer");
  }
  if (s.is_already_exists() && read.is_not_found()) {
    return Status::IOError(key + ": existed when it was written, then not");
  }
  return read.is_not_found() ? s : read;
}

Status ListLogObjects(ObjectStore& store, const std::string& dir,
                      uint64_t after, std::vector<uint64_t>* numbers,
                      std::vector<uint64_t>* sizes) {
  numbers->clear();
  if (sizes != nullptr) {
    sizes->clear();
  }
  std::vector<ObjectInfo> objects;
  Status s = store.List(
      dir, after == 0 ? std::string() : NumberedKey(dir, after), &objects);
  if (!s.ok()) {
    return s;
  }
  for (const ObjectInfo& object : objects) {
    uint64_t number = 0;
    if (ParseLogObjectKey(object.key, dir, &number) && number > after) {
      numbers->push_back(number);
      if (sizes != nullptr) {
        sizes->push_back(object.size);
      }
    }
  }
  return Status::OK();
}

Status CheckNoNewerManifest(ObjectStore& store, const std::string& prefix,
                            uint64_t number) {
  std::vector<uint64_t> newer;
  Status s = ListLogObjects(store, ManifestObjectDir(prefix), number, &newer);
  if (!s.ok()) {
    return s;
  }
  if (!newer.empty()) {
    return Status::Fenced(ManifestObjectKey(prefix, newer.front()) +
                          ": another writer has taken the database over");
  }
  return Status::OK();
}

}  // namespace lsm
