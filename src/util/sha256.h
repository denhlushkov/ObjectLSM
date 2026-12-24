// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), which signing requests
// to S3 needs (AWS Signature Version 4). Portable code without a dependency;
// tests/sha256_test.cc checks it against the published test vectors.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace lsm {

class Sha256 {
 public:
  static constexpr size_t kDigestSize = 32;
  using Digest = std::array<uint8_t, kDigestSize>;

  Sha256();

  void Update(std::string_view data);
  // The digest of everything passed to Update. The object must not be used
  // afterwards.
  Digest Finish();

 private:
  void Compress(const uint8_t* block);

  std::array<uint32_t, 8> state_;
  std::array<uint8_t, 64> buffer_;
  size_t buffered_ = 0;
  uint64_t length_ = 0;  // bytes passed to Update
};

Sha256::Digest Sha256Of(std::string_view data);

Sha256::Digest HmacSha256(std::string_view key, std::string_view data);

// Lower-case hexadecimal, two digits per byte.
std::string HexEncode(std::string_view bytes);

inline std::string_view AsBytes(const Sha256::Digest& digest) {
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

// The lower-case hexadecimal SHA-256 of data.
inline std::string Sha256Hex(std::string_view data) {
  return HexEncode(AsBytes(Sha256Of(data)));
}

}  // namespace lsm
