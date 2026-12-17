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

}  // namespace lsm
