// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "format/dbformat.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "util/coding.h"

namespace lsm {

void AppendInternalKey(std::string* result, const ParsedInternalKey& key) {
  result->append(key.user_key.data(), key.user_key.size());
  PutFixed64(result, PackTag(key.sequence, key.type));
}

std::string MakeInternalKey(std::string_view user_key, SequenceNumber seq,
                            ValueType type) {
  std::string result;
  result.reserve(user_key.size() + kTagSize);
  AppendInternalKey(&result, ParsedInternalKey(user_key, seq, type));
  return result;
}

bool ParseInternalKey(std::string_view internal_key,
                      ParsedInternalKey* result) {
  if (!HasTag(internal_key)) {
    return false;
  }
  const size_t n = internal_key.size();
  const UnpackedTag tag =
      UnpackTag(DecodeFixed64(internal_key.data() + n - kTagSize));
  if (!IsValidValueType(tag.type)) {
    return false;
  }
  result->user_key = internal_key.substr(0, n - kTagSize);
  result->sequence = tag.sequence;
  result->type = static_cast<ValueType>(tag.type);
  return true;
}

bool IsWellFormedInternalKey(std::string_view key) {
  ParsedInternalKey parsed;
  return ParseInternalKey(key, &parsed);
}

void FailNotAnInternalKey(const char* function, size_t key_size) {
  std::fprintf(
      stderr,
      "lsm: %s: not an internal key: %zu bytes, the tag alone has %zu\n",
      function, key_size, kTagSize);
  std::abort();
}

InternalKeyComparator::InternalKeyComparator(const Comparator* user_comparator)
    : user_comparator_(user_comparator),
      name_(std::string("lsm.InternalKeyComparator:") +
            user_comparator->Name()) {}

bool InternalKeyComparator::IsWellFormed(std::string_view key) const {
  return IsWellFormedInternalKey(key);
}

int InternalKeyComparator::Compare(std::string_view a,
                                   std::string_view b) const {
  if (!HasTag(a) || !HasTag(b)) {
    FailNotAnInternalKey("InternalKeyComparator::Compare",
                         std::min(a.size(), b.size()));
  }
  int r = user_comparator_->Compare(a.substr(0, a.size() - kTagSize),
                                    b.substr(0, b.size() - kTagSize));
  if (r == 0) {
    const uint64_t atag = DecodeFixed64(a.data() + a.size() - kTagSize);
    const uint64_t btag = DecodeFixed64(b.data() + b.size() - kTagSize);
    if (atag > btag) {
      r = -1;  // newer (larger sequence) sorts first
    } else if (atag < btag) {
      r = +1;
    }
  }
  return r;
}

}  // namespace lsm
