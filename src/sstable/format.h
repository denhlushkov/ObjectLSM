// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// SSTable file layout (design doc, sections 4.3 and 9.2):
//
//   [data block 0][trailer] ... [data block N][trailer]
//   [filter block][trailer]            (absent if filters are disabled)
//   [index block][trailer]
//   [footer: 56 bytes]
//
// Every block is followed by a trailer, so corruption is detected before a
// block is parsed:
//   version 2:  CRC32 of the block u32
//   version 3:  compression u8 (lsm/compression.h) | CRC32 u32 of the block as
//               it is stored and of the compression byte
// Version 3 is for tables with compressed data blocks (sstable/compression.h);
// the filter and the index are never compressed. A table written without
// compression has version 2, which older versions of the library read too.
//
// Footer (fixed 56 bytes, little-endian):
//   offset  0  filter handle  offset u64 | size u64   (size 0 = no filter)
//   offset 16  index handle   offset u64 | size u64
//   offset 32  format version u32                     (2 or 3)
//   offset 36  flags          u32  bit 0: filter built over user keys
//                                  version 3: bit 1: has LZ4 blocks,
//                                             bit 2: has zstd blocks
//   offset 40  comparator id  u32  CRC32 of the comparator's Name()
//   offset 44  footer CRC32   u32  over bytes [0, 44)
//   offset 48  magic number   u64  0xDB47534D5F4B5631
// On disk the magic number is the bytes 31 56 4B 5F 4D 53 47 DB
// ("1VK_MSG" followed by 0xDB).
//
// The flags and the comparator id record how the table was written: a
// table opened with a different comparator or filter mode is rejected.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "lsm/env.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr uint64_t kTableMagicNumber = 0xDB47534D5F4B5631ULL;

// Of a table of this format version.
constexpr size_t BlockTrailerSize(uint32_t format_version) {
  return format_version >= 3 ? 5 : 4;
}

// Location of a block inside the file. Index entries store it as two
// varint64 values.
class BlockHandle {
 public:
  static constexpr size_t kMaxEncodedLength = 10 + 10;

  BlockHandle() = default;
  BlockHandle(uint64_t offset, uint64_t size) : offset_(offset), size_(size) {}

  uint64_t offset() const { return offset_; }
  uint64_t size() const { return size_; }
  void set_offset(uint64_t offset) { offset_ = offset; }
  void set_size(uint64_t size) { size_ = size; }

  void EncodeTo(std::string* dst) const;
  // Corruption for a truncated or malformed encoding.
  Status DecodeFrom(std::string_view* input);

 private:
  uint64_t offset_ = 0;
  uint64_t size_ = 0;
};

class Footer {
 public:
  // Named offsets of the footer fields.
  static constexpr size_t kFilterHandleOffset = 0;
  static constexpr size_t kIndexHandleOffset = 16;
  static constexpr size_t kVersionOffset = 32;
  static constexpr size_t kFlagsOffset = 36;
  static constexpr size_t kComparatorIdOffset = 40;
  static constexpr size_t kCrcOffset = 44;
  static constexpr size_t kMagicOffset = 48;
  static constexpr size_t kEncodedLength = 56;
  static_assert(kIndexHandleOffset == kFilterHandleOffset + 16);
  static_assert(kVersionOffset == kIndexHandleOffset + 16);
  static_assert(kFlagsOffset == kVersionOffset + 4);
  static_assert(kComparatorIdOffset == kFlagsOffset + 4);
  static_assert(kCrcOffset == kComparatorIdOffset + 4);
  static_assert(kMagicOffset == kCrcOffset + 4);
  static_assert(kEncodedLength == kMagicOffset + 8);

  static constexpr uint32_t kPlainVersion = 2;
  static constexpr uint32_t kCompressedVersion = 3;
  static constexpr uint32_t kFlagFilterOnUserKey = 1u << 0;
  static constexpr uint32_t kFlagLz4Blocks = 1u << 1;
  static constexpr uint32_t kFlagZstdBlocks = 1u << 2;

  const BlockHandle& filter_handle() const { return filter_handle_; }
  const BlockHandle& index_handle() const { return index_handle_; }
  uint32_t format_version() const { return format_version_; }
  uint32_t flags() const { return flags_; }
  uint32_t comparator_id() const { return comparator_id_; }
  void set_filter_handle(const BlockHandle& h) { filter_handle_ = h; }
  void set_index_handle(const BlockHandle& h) { index_handle_ = h; }
  // REQUIRES: kPlainVersion or kCompressedVersion.
  void set_format_version(uint32_t version) { format_version_ = version; }
  void set_flags(uint32_t flags) { flags_ = flags; }
  void set_comparator_id(uint32_t id) { comparator_id_ = id; }

  // Appends exactly kEncodedLength bytes to *dst (dst may be non-empty).
  void EncodeTo(std::string* dst) const;
  // input must be exactly kEncodedLength bytes. Corruption for a bad magic
  // number or CRC; NotSupported for another format version or flags unknown
  // in its version.
  Status DecodeFrom(std::string_view input);

  // The fingerprint stored in the comparator id field.
  static uint32_t ComparatorId(std::string_view comparator_name);

 private:
  BlockHandle filter_handle_;
  BlockHandle index_handle_;
  uint32_t format_version_ = kPlainVersion;
  uint32_t flags_ = 0;
  uint32_t comparator_id_ = 0;
};

// True if the block at handle plus its trailer lies inside [0, data_limit).
// Overflow safe for any handle.
bool BlockInRange(uint32_t format_version, const BlockHandle& handle,
                  uint64_t data_limit);

// Reads the block identified by handle into *contents (reusing its memory),
// verifies its trailer CRC if verify_checksum, and uncompresses it.
// format_version is that of the table. data_limit is the end of
// the block area (file size minus footer); handles pointing outside of it
// are rejected (Corruption) before anything is allocated. On an error
// *contents is empty.
Status ReadBlock(const RandomAccessFile* file, uint32_t format_version,
                 uint64_t data_limit, const BlockHandle& handle,
                 bool verify_checksum, std::string* contents);

}  // namespace lsm
