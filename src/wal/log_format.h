// Write-Ahead Log format (design doc, sections 4.1 and 9.2).
//
// A log file starts with an 8-byte file header, followed by records:
//
//   file header := magic "LSML" (4 bytes) | format version u32 (LE, = 1)
//
//   record:
//   +---------+------+----------+-----------+-----------+---------+---------+
//   | rec CRC | Type | Key len  | Value len | hdr CRC   | Key     | Value   |
//   | 4 B     | 1 B  | 4 B (LE) | 4 B (LE)  | 4 B       | key len | val len |
//   +---------+------+----------+-----------+-----------+---------+---------+
//   offset 0    4      5          9           13          17
//
//  * hdr CRC (IEEE 802.3 CRC-32) covers bytes [0, 13) of the record. The
//    reader checks it before it uses a length, so a damaged length is
//    reported as corruption instead of being mistaken for a torn tail.
//  * rec CRC covers bytes [4, 13) (type and lengths) and the key and value.
//  * Type is 0x01 for PUT and 0x02 for DELETE (value length must be 0).
//  * Key and value sizes are bounded by EntryLimits (kMaxKeySize and
//    kMaxValueSize by default); the writer and the reader use the same one.
//
// The engine never appends to an existing log: every MemTable (and every
// Open) starts a new log file. The manifest uses the same format; each of
// its records is a PUT with an empty key and an encoded VersionEdit value.
#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "format/dbformat.h"

namespace lsm::wal {

enum class RecordType : uint8_t {
  kPut = 0x01,
  kDelete = 0x02,
};

inline constexpr char kFileMagic[4] = {'L', 'S', 'M', 'L'};
inline constexpr uint32_t kFormatVersion = 1;
inline constexpr size_t kFileHeaderSize = 8;

// Named offsets of the record header fields.
inline constexpr size_t kRecordCrcOffset = 0;
inline constexpr size_t kTypeOffset = 4;
inline constexpr size_t kKeyLengthOffset = 5;
inline constexpr size_t kValueLengthOffset = 9;
inline constexpr size_t kHeaderCrcOffset = 13;
inline constexpr size_t kHeaderSize = 17;
inline constexpr size_t kChecksumSize = 4;
static_assert(kTypeOffset == kRecordCrcOffset + kChecksumSize);
static_assert(kKeyLengthOffset == kTypeOffset + 1);
static_assert(kValueLengthOffset == kKeyLengthOffset + 4);
static_assert(kHeaderCrcOffset == kValueLengthOffset + 4);
static_assert(kHeaderSize == kHeaderCrcOffset + kChecksumSize);

struct Record {
  RecordType type = RecordType::kPut;
  std::string key;
  std::string value;
};

// Appends the 8-byte file header to *dst.
void EncodeFileHeader(std::string* dst);

// Appends the binary encoding of one record to *dst (dst may be non-empty).
// REQUIRES: key and value sizes fit in 32 bits.
void EncodeRecord(RecordType type, std::string_view key, std::string_view value,
                  std::string* dst);

// The MemTable entry type of a record, for recovery. Every record type is
// handled by the switch (no default label), so -Wswitch reports a new one.
inline ValueType ToValueType(RecordType type) {
  switch (type) {
    case RecordType::kPut:
      return kTypeValue;
    case RecordType::kDelete:
      return kTypeDeletion;
  }
  // The reader rejects unknown types before a record gets here.
  assert(false);
  return kTypeDeletion;
}

}  // namespace lsm::wal
