// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Compressed blocks of a table (docs/DESIGN.md 4.3, 9.3):
//
//   stored := size of the contents, fixed32 | the output of the codec
//
// LZ4 is its block format, zstd one frame.
#pragma once

#include <string>
#include <string_view>

#include "lsm/compression.h"
#include "lsm/status.h"

namespace lsm {

// Compresses contents into *stored. False, with nothing useful in *stored, if
// that would not save at least an eighth of it, or this build cannot: then the
// block is stored as it is.
bool CompressBlock(Compression compression, std::string_view contents,
                   std::string* stored);

// The inverse. Corruption for anything that CompressBlock does not write;
// NotSupported for a codec that this build lacks. On an error *contents is
// empty. It never allocates more than the codec could have packed into
// stored, whatever size stored claims.
// REQUIRES: compression is kLz4 or kZstd.
Status UncompressBlock(Compression compression, std::string_view stored,
                       std::string* contents);

}  // namespace lsm
