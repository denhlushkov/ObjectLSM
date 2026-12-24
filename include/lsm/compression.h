// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Compression of the data blocks of tables (Options::compression).
//
// The codecs are optional dependencies: a build has those whose library CMake
// found (LSM_WITH_LZ4, LSM_WITH_ZSTD). A table names the codecs of its blocks,
// so a database written with one codec is read, and goes on, with another or
// with none, by every build that has the codecs its tables use.
#pragma once

#include <cstdint>

namespace lsm {

// The values are part of the table format.
enum class Compression : uint8_t {
  kNone = 0,
  kLz4 = 1,   // fast; for tables on a local disk
  kZstd = 2,  // smaller, slower; for tables that travel over a network
};

// Whether this build of the library can write and read blocks of this kind.
// Always true for kNone; false for a value that is not listed above.
bool CompressionSupported(Compression compression);

// "none", "LZ4", "zstd"; "unknown" for a value that is not listed above.
const char* CompressionName(Compression compression);

}  // namespace lsm
