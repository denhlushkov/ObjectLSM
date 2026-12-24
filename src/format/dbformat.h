// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Internal key format shared by the MemTable and SSTables.
//
//   internal_key := user_key | tag
//   tag          := fixed64(sequence << 8 | type)        (8 bytes, LE)
//
// Internal keys are ordered by user key ascending, then by sequence number
// descending, so the newest version of a key is met first during a scan.
// "Tag" always means these 8 bytes; "trailer" is reserved for the CRC that
// follows an SSTable block.
#pragma once

#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "lsm/comparator.h"
#include "lsm/options.h"

namespace lsm {

using SequenceNumber = uint64_t;

// The low 8 bits of the tag hold the type, so sequence numbers are 56-bit.
// Valid sequence numbers are 1..kMaxSequenceNumber; 0 means "before any
// write" (an empty database).
inline constexpr SequenceNumber kMaxSequenceNumber = (uint64_t{1} << 56) - 1;

// The one enumeration of entry types. Values match the WAL record type byte
// (design doc, section 4.1).
enum ValueType : uint8_t {
  kTypeValue = 0x01,
  kTypeDeletion = 0x02,  // tombstone
};

// With sequence numbers ordered descending and ties broken by the packed
// tag, the seek target must use the largest type value.
inline constexpr ValueType kValueTypeForSeek = kTypeDeletion;

inline constexpr size_t kTagSize = 8;

// What an internal key is has two parts. Every stored key is checked for
// both where it enters the program (block reader, table builder, version
// edit): IsWellFormedInternalKey. The functions that every search passes
// through, ExtractUserKey and InternalKeyComparator::Compare, trust that and
// check only the part that keeps them inside the key: HasTag. They check it
// in every build: a user key passed where an internal key is expected is a
// mistake of the program, so the process stops and names the function.
inline bool HasTag(std::string_view key) { return key.size() >= kTagSize; }
bool IsWellFormedInternalKey(std::string_view key);

// Prints the function and the size of the key and aborts.
[[noreturn]] void FailNotAnInternalKey(const char* function, size_t key_size);

inline bool IsValidValueType(uint8_t t) {
  return t == kTypeValue || t == kTypeDeletion;
}

inline uint64_t PackTag(SequenceNumber seq, ValueType t) {
  assert(seq <= kMaxSequenceNumber);
  return (seq << 8) | static_cast<uint64_t>(t);
}

// Decoding counterpart of PackTag. The type byte is returned unchecked.
struct UnpackedTag {
  SequenceNumber sequence;
  uint8_t type;
};
inline UnpackedTag UnpackTag(uint64_t tag) {
  return UnpackedTag{tag >> 8, static_cast<uint8_t>(tag & 0xFF)};
}

// Size limits shared by every writer and reader pair of a format (WAL
// writer and reader, MemTable, TableBuilder). Tests construct a writer and
// its reader with one small EntryLimits to check the boundary cheaply.
struct EntryLimits {
  size_t max_key_size;
  size_t max_value_size;
  // Of the encoded writes of a WAL batch record; 0 allows no batch record.
  size_t max_batch_size;
};
inline constexpr EntryLimits kDefaultEntryLimits{kMaxKeySize, kMaxValueSize,
                                                 kMaxBatchSize};

// Outcome of a point lookup in one source (MemTable or table): DBImpl::Get
// stops at kFound and kDeleted and goes on to older data otherwise.
enum class LookupResult {
  kFound,       // newest visible version is a value
  kDeleted,     // newest visible version is a tombstone: stop looking
  kNotPresent,  // this source has no visible version: look in older data
};

// A file number (WAL, SSTable or manifest): 1..kMaxFileNumber, 0 means "none".
// A struct rather than an alias, so a file number and a sequence number
// cannot be swapped silently.
struct FileNumber {
  uint64_t value = 0;
  constexpr FileNumber() = default;
  constexpr explicit FileNumber(uint64_t v) : value(v) {}
  auto operator<=>(const FileNumber&) const = default;
};
// A name or a manifest field with a larger number was not written by the
// engine (it would take a million files a second for 36,000 years), so
// counting on from a number that was accepted cannot overflow.
inline constexpr uint64_t kMaxFileNumber = uint64_t{1} << 60;

struct ParsedInternalKey {
  std::string_view user_key;
  SequenceNumber sequence = 0;
  ValueType type = kTypeValue;

  ParsedInternalKey() = default;
  ParsedInternalKey(std::string_view u, SequenceNumber seq, ValueType t)
      : user_key(u), sequence(seq), type(t) {}
};

void AppendInternalKey(std::string* result, const ParsedInternalKey& key);
std::string MakeInternalKey(std::string_view user_key, SequenceNumber seq,
                            ValueType type);

// Returns false if the input is too short or has an unknown type.
bool ParseInternalKey(std::string_view internal_key, ParsedInternalKey* result);

// REQUIRES: HasTag(internal_key); checked in every build.
inline std::string_view ExtractUserKey(std::string_view internal_key) {
  if (!HasTag(internal_key)) {
    FailNotAnInternalKey("ExtractUserKey", internal_key.size());
  }
  return internal_key.substr(0, internal_key.size() - kTagSize);
}

class InternalKeyComparator final : public Comparator {
 public:
  explicit InternalKeyComparator(const Comparator* user_comparator);

  // REQUIRES: both keys are well formed (IsWellFormed); there is no
  // fallback order for malformed keys. A key without a tag stops the
  // process in every build.
  int Compare(std::string_view a, std::string_view b) const override;
  // "lsm.InternalKeyComparator:" + the user comparator's name.
  const char* Name() const override { return name_.c_str(); }
  // IsWellFormedInternalKey.
  bool IsWellFormed(std::string_view key) const override;
  // As the user comparator: the tag is compared byte for byte.
  bool EqualKeysHaveEqualBytes() const override {
    return user_comparator_->EqualKeysHaveEqualBytes();
  }

  const Comparator* user_comparator() const { return user_comparator_; }

 private:
  const Comparator* user_comparator_;
  std::string name_;
};

// The internal key used for a point lookup of user_key at a sequence.
class LookupKey {
 public:
  LookupKey(std::string_view user_key, SequenceNumber sequence)
      : key_(MakeInternalKey(user_key, sequence, kValueTypeForSeek)) {}

  std::string_view internal_key() const { return key_; }
  std::string_view user_key() const { return ExtractUserKey(key_); }

 private:
  std::string key_;
};

}  // namespace lsm
