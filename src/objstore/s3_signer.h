// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// AWS Signature Version 4 for S3, and the encodings and dates around it.
// The S3 store signs each request with SignRequest; the fake S3 service of
// the tests checks signatures with the same building blocks.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/http.h"
#include "lsm/s3_object_store.h"
#include "util/sha256.h"

namespace lsm::s3 {

// What a request names instead of the hash of its body if the signature does
// not cover the body.
inline constexpr std::string_view kUnsignedPayload = "UNSIGNED-PAYLOAD";

// The payload hash of a request without a body.
inline constexpr std::string_view kEmptyPayloadHash =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

// Percent-encodes every byte but A-Z, a-z, 0-9, "-", "_", "." and "~", and
// "/" too if keep_slash, with upper-case hexadecimal digits: the encoding
// that Signature Version 4 prescribes.
std::string UriEncode(std::string_view text, bool keep_slash);

// Decodes "%XX" escapes, and "+" as a space if plus_is_space. False if an
// escape is malformed.
bool UriDecode(std::string_view text, bool plus_is_space, std::string* out);

// Base64 with padding (RFC 4648, section 4).
std::string Base64Encode(std::string_view bytes);

// "20130524T000000Z" for a time in seconds since the Unix epoch, in UTC.
std::string AmzDate(int64_t seconds);

// The time of an HTTP-date in the preferred format of RFC 9110,
// "Sun, 06 Nov 1994 08:49:37 GMT", in seconds since the Unix epoch. False if
// the text is not one.
bool ParseHttpDate(std::string_view text, int64_t* seconds);

struct UrlParts {
  std::string scheme;  // "http" or "https"
  std::string host;    // with the port, if the URL has one
  std::string path;    // "/" if the URL has none
  std::string query;   // without the "?"
};

// Splits an absolute http(s) URL. False if it is not one.
bool SplitUrl(std::string_view url, UrlParts* parts);

// The canonical request of a request whose URL path is encoded as
// UriEncode(path, true) encodes it, signing the given headers. Stores the
// list of signed header names in *signed_headers.
std::string CanonicalRequest(std::string_view method, const UrlParts& url,
                             const std::vector<HttpHeader>& headers,
                             std::string_view payload_hash,
                             std::string* signed_headers);

// The signature of a canonical request, in hexadecimal.
std::string Signature(std::string_view secret_access_key,
                      std::string_view amz_date, std::string_view region,
                      std::string_view canonical_request);

// Signs the request: adds x-amz-date, x-amz-content-sha256 (payload_hash,
// the hexadecimal SHA-256 of the body, or kUnsignedPayload),
// x-amz-security-token if the credentials have a session token, and
// Authorization, which covers every header of the request. The request must have a "host" header and an
// absolute URL.
void SignRequest(const S3Credentials& credentials, std::string_view region,
                 int64_t now, std::string_view payload_hash,
                 HttpRequest* request);

// The parts of an Authorization header that SignRequest writes.
struct Authorization {
  std::string access_key_id;
  std::string date;  // "20130524"
  std::string region;
  std::string service;  // "s3"
  std::vector<std::string> signed_headers;
  std::string signature;
};

// False if value is not such a header.
bool ParseAuthorization(std::string_view value, Authorization* result);

}  // namespace lsm::s3
