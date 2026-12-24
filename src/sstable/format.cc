// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/format.h"

#include <cassert>

#include "sstable/compression.h"
#include "util/coding.h"
#include "util/crc32.h"

namespace lsm {

void BlockHandle::EncodeTo(std::string* dst) const {
  PutVarint64(dst, offset_);
  PutVarint64(dst, size_);
}

Status BlockHandle::DecodeFrom(std::string_view* input) {
  if (GetVarint64(input, &offset_) && GetVarint64(input, &size_)) {
    return Status::OK();
  }
  return Status::Corruption("bad block handle");
}

uint32_t Footer::ComparatorId(std::string_view comparator_name) {
  return crc32::Value(comparator_name);
}

void Footer::EncodeTo(std::string* dst) const {
  const size_t start = dst->size();
  dst->resize(start + kEncodedLength);
  char* p = dst->data() + start;
  EncodeFixed64(p + kFilterHandleOffset, filter_handle_.offset());
  EncodeFixed64(p + kFilterHandleOffset + 8, filter_handle_.size());
  EncodeFixed64(p + kIndexHandleOffset, index_handle_.offset());
  EncodeFixed64(p + kIndexHandleOffset + 8, index_handle_.size());
  EncodeFixed32(p + kVersionOffset, format_version_);
  EncodeFixed32(p + kFlagsOffset, flags_);
  EncodeFixed32(p + kComparatorIdOffset, comparator_id_);
  EncodeFixed32(p + kCrcOffset, crc32::Value(p, kCrcOffset));
  EncodeFixed64(p + kMagicOffset, kTableMagicNumber);
}

Status Footer::DecodeFrom(std::string_view input) {
  if (input.size() != kEncodedLength) {
    return Status::Corruption("footer has wrong length");
  }
  const char* p = input.data();
  if (DecodeFixed64(p + kMagicOffset) != kTableMagicNumber) {
    return Status::Corruption("bad magic number: not an sstable");
  }
  if (DecodeFixed32(p + kCrcOffset) != crc32::Value(p, kCrcOffset)) {
    return Status::Corruption("footer checksum mismatch");
  }
  const uint32_t version = DecodeFixed32(p + kVersionOffset);
  if (version != kPlainVersion && version != kCompressedVersion) {
    return Status::NotSupported("sstable format version " +
                                std::to_string(version));
  }
  const uint32_t flags = DecodeFixed32(p + kFlagsOffset);
  const uint32_t known_flags =
      kFlagFilterOnUserKey |
      (version == kCompressedVersion ? kFlagLz4Blocks | kFlagZstdBlocks : 0);
  if ((flags & ~known_flags) != 0) {
    return Status::NotSupported("unknown sstable flags");
  }
  filter_handle_ = BlockHandle(DecodeFixed64(p + kFilterHandleOffset),
                               DecodeFixed64(p + kFilterHandleOffset + 8));
  index_handle_ = BlockHandle(DecodeFixed64(p + kIndexHandleOffset),
                              DecodeFixed64(p + kIndexHandleOffset + 8));
  format_version_ = version;
  flags_ = flags;
  comparator_id_ = DecodeFixed32(p + kComparatorIdOffset);
  return Status::OK();
}

bool BlockInRange(uint32_t format_version, const BlockHandle& handle,
                  uint64_t data_limit) {
  // offset + size + trailer <= data_limit, written without overflow.
  if (handle.offset() > data_limit) {
    return false;
  }
  const uint64_t available = data_limit - handle.offset();
  return handle.size() <= available &&
         available - handle.size() >= BlockTrailerSize(format_version);
}

Status ReadBlock(const RandomAccessFile* file, uint32_t format_version,
                 uint64_t data_limit, const BlockHandle& handle,
                 bool verify_checksum, std::string* contents) {
  contents->clear();
  if (!BlockInRange(format_version, handle, data_limit)) {
    return Status::Corruption("block handle out of range");
  }
  // Both fit in size_t: they are bounded by data_limit, a file size.
  const auto n = static_cast<size_t>(handle.size());
  const size_t total = n + BlockTrailerSize(format_version);
  const size_t crc_offset = total - 4;  // the CRC covers all before it
  contents->resize(total);
  std::string_view result;
  Status s = file->Read(handle.offset(), total, &result, contents->data());
  if (!s.ok()) {
    contents->clear();
    return s;
  }
  if (result.size() != total) {
    contents->clear();
    return Status::Corruption("truncated block read");
  }
  if (result.data() != contents->data()) {
    // The file returned a view of its own memory; copy it (the regions
    // cannot overlap).
    contents->assign(result.data(), result.size());
  }
  if (verify_checksum) {
    const uint32_t expected = DecodeFixed32(contents->data() + crc_offset);
    const uint32_t actual = crc32::Value(contents->data(), crc_offset);
    if (expected != actual) {
      contents->clear();
      return Status::Corruption("block checksum mismatch");
    }
  }
  const auto type = format_version == Footer::kCompressedVersion
                        ? static_cast<uint8_t>((*contents)[n])
                        : uint8_t{0};
  contents->resize(n);
  if (type == static_cast<uint8_t>(Compression::kNone)) {
    return Status::OK();
  }
  if (type > static_cast<uint8_t>(Compression::kZstd)) {
    contents->clear();
    return Status::Corruption("unknown compression of a block");
  }
  std::string stored;
  stored.swap(*contents);
  return UncompressBlock(static_cast<Compression>(type), stored, contents);
}

}  // namespace lsm
