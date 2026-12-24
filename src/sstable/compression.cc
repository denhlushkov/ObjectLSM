// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/compression.h"

#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>

#ifdef LSM_WITH_LZ4
#include <lz4.h>
#endif
#ifdef LSM_WITH_ZSTD
#include <zstd.h>
#endif

#include "util/coding.h"

namespace lsm {

namespace {

constexpr size_t kSizePrefix = 4;

#ifdef LSM_WITH_LZ4
// A byte of an LZ4 block stands for 255 bytes of a match at most, and the few
// bytes around it for less than 64 more.
uint64_t MaxLz4Contents(size_t packed) { return uint64_t{packed} * 255 + 64; }

bool Lz4Compress(std::string_view contents, std::string* stored) {
  if (contents.size() > LZ4_MAX_INPUT_SIZE) {
    return false;
  }
  const int size = static_cast<int>(contents.size());
  const int bound = LZ4_compressBound(size);
  stored->resize(kSizePrefix + static_cast<size_t>(bound));
  const int packed = LZ4_compress_default(
      contents.data(), stored->data() + kSizePrefix, size, bound);
  stored->resize(kSizePrefix + static_cast<size_t>(packed));
  return packed > 0;
}

bool Lz4Uncompress(std::string_view packed, std::string* contents) {
  if (packed.size() > std::numeric_limits<int>::max() ||
      contents->size() > std::numeric_limits<int>::max()) {
    return false;
  }
  const int size = static_cast<int>(contents->size());
  return LZ4_decompress_safe(packed.data(), contents->data(),
                             static_cast<int>(packed.size()), size) == size;
}
#endif

#ifdef LSM_WITH_ZSTD
// A block of a frame is at least 3 bytes and holds at most 128 KiB.
uint64_t MaxZstdContents(size_t packed) {
  return (uint64_t{packed} / 3 + 1) * ZSTD_BLOCKSIZE_MAX;
}

// A context is costly to make, so each thread keeps its own.
struct FreeZstd {
  void operator()(ZSTD_CCtx* context) const { ZSTD_freeCCtx(context); }
  void operator()(ZSTD_DCtx* context) const { ZSTD_freeDCtx(context); }
};

bool ZstdCompress(std::string_view contents, std::string* stored) {
  thread_local const std::unique_ptr<ZSTD_CCtx, FreeZstd> context(
      ZSTD_createCCtx());
  const size_t bound = ZSTD_compressBound(contents.size());
  if (context == nullptr || ZSTD_isError(bound)) {
    return false;
  }
  stored->resize(kSizePrefix + bound);
  const size_t packed =
      ZSTD_compressCCtx(context.get(), stored->data() + kSizePrefix, bound,
                        contents.data(), contents.size(), ZSTD_CLEVEL_DEFAULT);
  if (ZSTD_isError(packed)) {
    return false;
  }
  stored->resize(kSizePrefix + packed);
  return true;
}

bool ZstdUncompress(std::string_view packed, std::string* contents) {
  thread_local const std::unique_ptr<ZSTD_DCtx, FreeZstd> context(
      ZSTD_createDCtx());
  return context != nullptr &&
         ZSTD_decompressDCtx(context.get(), contents->data(), contents->size(),
                             packed.data(), packed.size()) == contents->size();
}
#endif

}  // namespace

bool CompressionSupported(Compression compression) {
  switch (compression) {
    case Compression::kNone:
      return true;
    case Compression::kLz4:
#ifdef LSM_WITH_LZ4
      return true;
#else
      return false;
#endif
    case Compression::kZstd:
#ifdef LSM_WITH_ZSTD
      return true;
#else
      return false;
#endif
  }
  return false;
}

const char* CompressionName(Compression compression) {
  switch (compression) {
    case Compression::kNone:
      return "none";
    case Compression::kLz4:
      return "LZ4";
    case Compression::kZstd:
      return "zstd";
  }
  return "unknown";
}

bool CompressBlock([[maybe_unused]] Compression compression,
                   std::string_view contents, std::string* stored) {
  if (contents.size() > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  bool packed = false;
#ifdef LSM_WITH_LZ4
  if (compression == Compression::kLz4) {
    packed = Lz4Compress(contents, stored);
  }
#endif
#ifdef LSM_WITH_ZSTD
  if (compression == Compression::kZstd) {
    packed = ZstdCompress(contents, stored);
  }
#endif
  if (!packed || stored->size() > contents.size() - contents.size() / 8) {
    return false;
  }
  EncodeFixed32(stored->data(), static_cast<uint32_t>(contents.size()));
  return true;
}

Status UncompressBlock(Compression compression, std::string_view stored,
                       std::string* contents) {
  assert(compression != Compression::kNone);
  contents->clear();
  if (!CompressionSupported(compression)) {
    return Status::NotSupported(std::string("this build has no ") +
                                CompressionName(compression));
  }
  if (stored.size() < kSizePrefix) {
    return Status::Corruption("compressed block is too short");
  }
  [[maybe_unused]] const uint32_t size = DecodeFixed32(stored.data());
  [[maybe_unused]] const std::string_view packed = stored.substr(kSizePrefix);
  bool ok = false;
#ifdef LSM_WITH_LZ4
  if (compression == Compression::kLz4 &&
      size <= MaxLz4Contents(packed.size())) {
    contents->resize(size);
    ok = Lz4Uncompress(packed, contents);
  }
#endif
#ifdef LSM_WITH_ZSTD
  if (compression == Compression::kZstd &&
      size <= MaxZstdContents(packed.size())) {
    contents->resize(size);
    ok = ZstdUncompress(packed, contents);
  }
#endif
  if (!ok) {
    contents->clear();
    return Status::Corruption(std::string("damaged ") +
                              CompressionName(compression) + " block");
  }
  return Status::OK();
}

}  // namespace lsm
