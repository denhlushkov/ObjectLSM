// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// MD5 (RFC 1321), which S3 demands of a request that deletes several objects
// (its Content-MD5 header): a checksum against damage on the way, not a
// protection against an attacker. Portable code without a dependency;
// tests/s3_protocol_test.cc checks it against the published test vectors.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lsm {

inline constexpr size_t kMd5DigestSize = 16;
using Md5Digest = std::array<uint8_t, kMd5DigestSize>;

Md5Digest Md5Of(std::string_view data);

}  // namespace lsm
