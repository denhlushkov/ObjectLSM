// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What every object store shares: the key rules of lsm/object_store.h and
// the helpers built on the virtual calls.
#include "lsm/object_store.h"

#include <cstdint>
#include <limits>

#include "objstore/object_key.h"

namespace lsm {

namespace {

// Length of the UTF-8 sequence that starts at text[i], or 0 if no valid one
// does: no overlong forms, no surrogates, nothing above U+10FFFF.
size_t Utf8SequenceLength(std::string_view text, size_t i) {
  const auto byte = [&](size_t k) { return static_cast<uint8_t>(text[i + k]); };
  const auto continuation = [&](size_t k) {
    return i + k < text.size() && (byte(k) & 0xC0) == 0x80;
  };
  const uint8_t b0 = byte(0);
  if (b0 < 0x80) {
    return 1;
  }
  if (b0 >= 0xC2 && b0 <= 0xDF) {
    return continuation(1) ? 2 : 0;
  }
  if (b0 >= 0xE0 && b0 <= 0xEF) {
    if (!continuation(1) || !continuation(2)) {
      return 0;
    }
    const uint8_t b1 = byte(1);
    if ((b0 == 0xE0 && b1 < 0xA0) || (b0 == 0xED && b1 >= 0xA0)) {
      return 0;  // overlong, or a surrogate
    }
    return 3;
  }
  if (b0 >= 0xF0 && b0 <= 0xF4) {
    if (!continuation(1) || !continuation(2) || !continuation(3)) {
      return 0;
    }
    const uint8_t b1 = byte(1);
    if ((b0 == 0xF0 && b1 < 0x90) || (b0 == 0xF4 && b1 >= 0x90)) {
      return 0;  // overlong, or above U+10FFFF
    }
    return 4;
  }
  return 0;
}

}  // namespace

Status CheckObjectKeyText(std::string_view text, const char* what) {
  if (text.size() > kMaxObjectKeySize) {
    return Status::InvalidArgument(std::string(what) + " is longer than " +
                                   std::to_string(kMaxObjectKeySize) +
                                   " bytes");
  }
  for (size_t i = 0; i < text.size();) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    if (c < 0x20 || c == 0x7F) {
      return Status::InvalidArgument(std::string(what) +
                                     " has a control character");
    }
    const size_t len = Utf8SequenceLength(text, i);
    if (len == 0) {
      return Status::InvalidArgument(std::string(what) + " is not valid UTF-8");
    }
    i += len;
  }
  return Status::OK();
}

Status CheckObjectKey(std::string_view key) {
  if (key.empty()) {
    return Status::InvalidArgument("an object key is empty");
  }
  return CheckObjectKeyText(key, "an object key");
}

Status ObjectStore::Put(const std::string& key, std::string_view data,
                        WriteMode mode) {
  std::unique_ptr<ObjectWriter> writer;
  Status s = NewWriter(key, mode, &writer);
  if (s.ok()) {
    s = writer->Append(data);
  }
  if (s.ok()) {
    s = writer->Close();
  }
  return s;
}

Status ObjectStore::Get(const std::string& key, std::string* data) {
  return GetRange(key, 0, std::numeric_limits<size_t>::max(), data);
}

Status CheckObjectKeys(const std::vector<std::string>& keys,
                       std::vector<std::string>* failed) {
  if (failed != nullptr) {
    failed->clear();
  }
  for (const std::string& key : keys) {
    Status s = CheckObjectKey(key);
    if (!s.ok()) {
      if (failed != nullptr) {
        *failed = keys;
      }
      return s;
    }
  }
  return Status::OK();
}

Status ObjectStore::DeleteMany(const std::vector<std::string>& keys,
                               std::vector<std::string>* failed) {
  Status first = CheckObjectKeys(keys, failed);
  if (!first.ok()) {
    return first;
  }
  for (const std::string& key : keys) {
    const Status s = Delete(key);
    if (s.ok()) {
      continue;
    }
    if (failed != nullptr) {
      failed->push_back(key);
    }
    if (first.ok()) {
      first = s;
    }
  }
  return first;
}

Status CheckConditionalWrites(ObjectStore& store, const std::string& key) {
  static constexpr std::string_view kFirst =
      "ObjectLSM: a check of conditional writes";
  Status s = store.Put(key, kFirst, WriteMode::kIfAbsent);
  if (s.is_already_exists()) {
    // This check's own object, if the answer was lost and the store retried
    // the write, or if an earlier check could not delete it; else another.
    std::string data;
    s = store.Get(key, &data);
    if (s.ok() && data != kFirst) {
      return Status::InvalidArgument(key + " names an object already");
    }
  }
  if (!s.ok()) {
    return s;
  }
  s = store.Put(key, "ObjectLSM: a second write", WriteMode::kIfAbsent);
  if (s.ok()) {
    s = Status::NotSupported(
        "the store ignores conditional writes: a second write of " + key +
        " in kIfAbsent mode replaced the object");
  } else if (s.is_already_exists()) {
    std::string data;
    s = store.Get(key, &data);
    if (s.ok() && data != kFirst) {
      s = Status::NotSupported("a refused conditional write changed " + key);
    }
  }
  const Status deleted = store.Delete(key);
  return s.ok() ? deleted : s;
}

}  // namespace lsm
