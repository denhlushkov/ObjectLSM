// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Write-Ahead Log format (design doc, sections 4.1 and 9.2).
//
// A log file starts with an 8-byte file header, followed by records:
//
//   file header := magic "LSML" (4 bytes) | format version u32 (LE)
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
//  * Type is 0x01 for PUT, 0x02 for DELETE (value length must be 0) and
//    0x03 for BATCH (key length must be 0).
//  * Key and value sizes are bounded by EntryLimits (kMaxKeySize and
//    kMaxValueSize by default), the value of a BATCH record by its
//    max_batch_size (kMaxBatchSize); the writer and the reader use the same
//    limits.
//
// A BATCH record holds the writes of one WriteBatch, which recovery applies
// all or none. Its value is
//
//   batch := count u32 (LE, >= 1) | entry * count
//   entry := type (1 B, 0x01 PUT or 0x02 DELETE) | key len u32 (LE)
//            | value len u32 (LE) | key | value
//
// with the rules of PUT and DELETE records for each entry, and nothing after
// the last entry.
//
// Format versions: version 1 has no BATCH records. The writer writes version
// 2; the reader reads both, and in a version-1 file 0x03 is an unknown type.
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
#include <vector>

#include "format/dbformat.h"

namespace lsm::wal {

enum class RecordType : uint8_t {
  kPut = 0x01,
  kDelete = 0x02,
  kBatch = 0x03,
};

inline constexpr char kFileMagic[4] = {'L', 'S', 'M', 'L'};
inline constexpr uint32_t kFormatVersion = 2;        // the one written
inline constexpr uint32_t kOldestFormatVersion = 1;  // the oldest one read
inline constexpr uint32_t kFirstVersionWithBatches = 2;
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

// --- The value of a BATCH record ---------------------------------------------

inline constexpr size_t kBatchCountSize = 4;
inline constexpr size_t kBatchEntryHeaderSize = 9;  // type, key len, value len

// One write of a batch; key and value point into the batch encoding.
struct BatchEntry {
  RecordType type = RecordType::kPut;  // kPut or kDelete
  std::string_view key;
  std::string_view value;
};

// A batch encoding without entries: the count 0. A BATCH record needs at
// least one entry.
inline std::string EmptyBatch() { return std::string(kBatchCountSize, '\0'); }

// The count of a batch encoding.
// REQUIRES: batch.size() >= kBatchCountSize.
uint32_t BatchCount(std::string_view batch);

// Appends an entry to the batch encoding *batch and counts it.
// REQUIRES: *batch is an encoding (EmptyBatch() and the entries so far),
// type is kPut or kDelete, a DELETE has no value, the sizes fit in 32 bits
// and the count stays below 2^32.
void AppendBatchEntry(RecordType type, std::string_view key,
                      std::string_view value, std::string* batch);

// Decodes a batch encoding under the limits of its entries (the size of the
// whole batch is the caller's check). Returns nullptr and *entries, in order;
// or the reason why the batch is not the value of a valid BATCH record:
// no entry, an entry the reader would reject as a record, an entry cut short
// by the end, or bytes after the last entry.
const char* ParseBatch(std::string_view batch, const EntryLimits& limits,
                       std::vector<BatchEntry>* entries);

// The MemTable entry type of a PUT or DELETE (a record, or an entry of a
// batch), for recovery. Every record type is handled by the switch (no
// default label), so -Wswitch reports a new one.
inline ValueType ToValueType(RecordType type) {
  switch (type) {
    case RecordType::kPut:
      return kTypeValue;
    case RecordType::kDelete:
      return kTypeDeletion;
    case RecordType::kBatch:
      break;  // holds entries, but is none
  }
  // The reader rejects unknown types before a record gets here, and
  // recovery maps the entries of a batch, not the batch.
  assert(false);
  return kTypeDeletion;
}

}  // namespace lsm::wal
