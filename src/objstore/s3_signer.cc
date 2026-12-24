// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "objstore/s3_signer.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace lsm::s3 {

namespace {

constexpr std::string_view kAlgorithm = "AWS4-HMAC-SHA256";
constexpr std::string_view kService = "s3";

bool IsUnreserved(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

char AsciiLower(char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string Lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), AsciiLower);
  return out;
}

// The value without leading and trailing spaces, and with each run of
// spaces inside as one space.
std::string TrimValue(std::string_view value) {
  std::string out;
  bool space = false;
  for (const char c : value) {
    if (c == ' ' || c == '\t') {
      space = !out.empty();
      continue;
    }
    if (space) {
      out.push_back(' ');
      space = false;
    }
    out.push_back(c);
  }
  return out;
}

// Days from 1970-01-01 to the given date of the proleptic Gregorian
// calendar, and back (H. Hinnant's algorithms).
int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void CivilFromDays(int64_t z, int64_t* y, unsigned* m, unsigned* d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const auto doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  *d = doy - (153 * mp + 2) / 5 + 1;
  *m = mp < 10 ? mp + 3 : mp - 9;
  *y = static_cast<int64_t>(yoe) + era * 400 + (*m <= 2);
}

bool ParseDigits(std::string_view text, int* value) {
  if (text.empty()) {
    return false;
  }
  int v = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    v = v * 10 + (c - '0');
  }
  *value = v;
  return true;
}

std::string CanonicalQuery(std::string_view query) {
  std::vector<std::pair<std::string, std::string>> params;
  while (!query.empty()) {
    const size_t amp = query.find('&');
    const std::string_view param = query.substr(0, amp);
    query = amp == std::string_view::npos ? std::string_view()
                                          : query.substr(amp + 1);
    if (param.empty()) {
      continue;
    }
    const size_t eq = param.find('=');
    std::string name, value;
    // A malformed escape stays as it is; the signature then fails.
    if (!UriDecode(param.substr(0, eq), false, &name)) {
      name = std::string(param.substr(0, eq));
    }
    if (eq != std::string_view::npos &&
        !UriDecode(param.substr(eq + 1), false, &value)) {
      value = std::string(param.substr(eq + 1));
    }
    params.emplace_back(UriEncode(name, false), UriEncode(value, false));
  }
  std::sort(params.begin(), params.end());
  std::string out;
  for (const auto& [name, value] : params) {
    if (!out.empty()) {
      out.push_back('&');
    }
    out += name;
    out.push_back('=');
    out += value;
  }
  return out;
}

}  // namespace

std::string UriEncode(std::string_view text, bool keep_slash) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    if (IsUnreserved(c) || (keep_slash && c == '/')) {
      out.push_back(ch);
    } else {
      out.push_back('%');
      out.push_back(kDigits[c >> 4]);
      out.push_back(kDigits[c & 0x0f]);
    }
  }
  return out;
}

bool UriDecode(std::string_view text, bool plus_is_space, std::string* out) {
  out->clear();
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '%') {
      if (i + 2 >= text.size()) {
        return false;
      }
      const int hi = HexValue(text[i + 1]);
      const int lo = HexValue(text[i + 2]);
      if (hi < 0 || lo < 0) {
        return false;
      }
      out->push_back(static_cast<char>(hi * 16 + lo));
      i += 2;
    } else if (c == '+' && plus_is_space) {
      out->push_back(' ');
    } else {
      out->push_back(c);
    }
  }
  return true;
}

std::string Base64Encode(std::string_view bytes) {
  static constexpr std::string_view kDigits =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const size_t n = std::min<size_t>(3, bytes.size() - i);
    uint32_t group = 0;
    for (size_t k = 0; k < 3; ++k) {
      group = group << 8 | (k < n ? static_cast<uint8_t>(bytes[i + k]) : 0u);
    }
    // n bytes fill n + 1 digits.
    for (size_t k = 0; k < 4; ++k) {
      out.push_back(k <= n ? kDigits[group >> (18 - 6 * k) & 63] : '=');
    }
  }
  return out;
}

std::string AmzDate(int64_t seconds) {
  const int64_t days =
      seconds >= 0 ? seconds / 86400 : (seconds - 86399) / 86400;
  const int64_t rest = seconds - days * 86400;
  int64_t year;
  unsigned month, day;
  CivilFromDays(days, &year, &month, &day);
  char buffer[64];  // for any value of the types: GCC checks
  std::snprintf(buffer, sizeof(buffer), "%04lld%02u%02uT%02d%02d%02dZ",
                static_cast<long long>(year), month, day,
                static_cast<int>(rest / 3600), static_cast<int>(rest / 60 % 60),
                static_cast<int>(rest % 60));
  return buffer;
}

bool ParseHttpDate(std::string_view text, int64_t* seconds) {
  // "Sun, 06 Nov 1994 08:49:37 GMT"
  //  0    5  8   12   17 20 23 26
  static constexpr std::string_view kMonths[] = {"Jan", "Feb", "Mar", "Apr",
                                                 "May", "Jun", "Jul", "Aug",
                                                 "Sep", "Oct", "Nov", "Dec"};
  if (text.size() != 29 || text.substr(3, 2) != ", " || text[7] != ' ' ||
      text[11] != ' ' || text[16] != ' ' || text[19] != ':' ||
      text[22] != ':' || text.substr(25) != " GMT") {
    return false;
  }
  int day, year, hour, minute, second;
  if (!ParseDigits(text.substr(5, 2), &day) ||
      !ParseDigits(text.substr(12, 4), &year) ||
      !ParseDigits(text.substr(17, 2), &hour) ||
      !ParseDigits(text.substr(20, 2), &minute) ||
      !ParseDigits(text.substr(23, 2), &second)) {
    return false;
  }
  const auto month =
      std::find(std::begin(kMonths), std::end(kMonths), text.substr(8, 3)) -
      std::begin(kMonths);
  if (month == 12 || day < 1 || day > 31 || hour > 23 || minute > 59 ||
      second > 60) {
    return false;
  }
  *seconds = DaysFromCivil(year, static_cast<unsigned>(month + 1),
                           static_cast<unsigned>(day)) *
                 86400 +
             hour * 3600 + minute * 60 + second;
  return true;
}

bool SplitUrl(std::string_view url, UrlParts* parts) {
  const size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return false;
  }
  parts->scheme = Lower(url.substr(0, scheme_end));
  if (parts->scheme != "http" && parts->scheme != "https") {
    return false;
  }
  url.remove_prefix(scheme_end + 3);
  const size_t host_end = url.find_first_of("/?");
  parts->host = std::string(url.substr(0, host_end));
  if (parts->host.empty()) {
    return false;
  }
  url = host_end == std::string_view::npos ? std::string_view()
                                           : url.substr(host_end);
  const size_t query_start = url.find('?');
  parts->path = std::string(url.substr(0, query_start));
  if (parts->path.empty()) {
    parts->path = "/";
  }
  parts->query = query_start == std::string_view::npos
                     ? std::string()
                     : std::string(url.substr(query_start + 1));
  return true;
}

std::string CanonicalRequest(std::string_view method, const UrlParts& url,
                             const std::vector<HttpHeader>& headers,
                             std::string_view payload_hash,
                             std::string* signed_headers) {
  std::vector<std::pair<std::string, std::string>> canonical;
  for (const HttpHeader& h : headers) {
    canonical.emplace_back(Lower(h.name), TrimValue(h.value));
  }
  std::stable_sort(
      canonical.begin(), canonical.end(),
      [](const auto& a, const auto& b) { return a.first < b.first; });
  std::string header_block;
  signed_headers->clear();
  for (size_t i = 0; i < canonical.size(); ++i) {
    if (i > 0 && canonical[i].first == canonical[i - 1].first) {
      // Values of one name join with commas, in the order of the request.
      header_block.pop_back();
      header_block += "," + canonical[i].second + "\n";
      continue;
    }
    header_block += canonical[i].first + ":" + canonical[i].second + "\n";
    if (!signed_headers->empty()) {
      signed_headers->push_back(';');
    }
    *signed_headers += canonical[i].first;
  }
  std::string request(method);
  request += "\n" + url.path + "\n" + CanonicalQuery(url.query) + "\n" +
             header_block + "\n" + *signed_headers + "\n";
  request += payload_hash;
  return request;
}

std::string Signature(std::string_view secret_access_key,
                      std::string_view amz_date, std::string_view region,
                      std::string_view canonical_request) {
  const std::string_view date = amz_date.substr(0, 8);
  const std::string scope = std::string(date) + "/" + std::string(region) +
                            "/" + std::string(kService) + "/aws4_request";
  const std::string string_to_sign = std::string(kAlgorithm) + "\n" +
                                     std::string(amz_date) + "\n" + scope +
                                     "\n" + Sha256Hex(canonical_request);
  Sha256::Digest key =
      HmacSha256("AWS4" + std::string(secret_access_key), date);
  key = HmacSha256(AsBytes(key), region);
  key = HmacSha256(AsBytes(key), kService);
  key = HmacSha256(AsBytes(key), "aws4_request");
  return HexEncode(AsBytes(HmacSha256(AsBytes(key), string_to_sign)));
}

void SignRequest(const S3Credentials& credentials, std::string_view region,
                 int64_t now, std::string_view payload_hash,
                 HttpRequest* request) {
  const std::string amz_date = AmzDate(now);
  request->headers.push_back({"x-amz-date", amz_date});
  request->headers.push_back(
      {"x-amz-content-sha256", std::string(payload_hash)});
  if (!credentials.session_token.empty()) {
    request->headers.push_back(
        {"x-amz-security-token", credentials.session_token});
  }
  UrlParts url;
  SplitUrl(request->url, &url);
  std::string signed_headers;
  const std::string canonical = CanonicalRequest(
      request->method, url, request->headers, payload_hash, &signed_headers);
  const std::string signature =
      Signature(credentials.secret_access_key, amz_date, region, canonical);
  request->headers.push_back(
      {"Authorization",
       std::string(kAlgorithm) + " Credential=" + credentials.access_key_id +
           "/" + amz_date.substr(0, 8) + "/" + std::string(region) + "/" +
           std::string(kService) + "/aws4_request, SignedHeaders=" +
           signed_headers + ", Signature=" + signature});
}

bool ParseAuthorization(std::string_view value, Authorization* result) {
  *result = Authorization();
  if (!value.starts_with(kAlgorithm) || value.size() == kAlgorithm.size() ||
      value[kAlgorithm.size()] != ' ') {
    return false;
  }
  value.remove_prefix(kAlgorithm.size() + 1);
  bool have_credential = false, have_headers = false, have_signature = false;
  while (!value.empty()) {
    const size_t comma = value.find(',');
    std::string_view field = value.substr(0, comma);
    value = comma == std::string_view::npos ? std::string_view()
                                            : value.substr(comma + 1);
    while (!field.empty() && field.front() == ' ') {
      field.remove_prefix(1);
    }
    const size_t eq = field.find('=');
    if (eq == std::string_view::npos) {
      return false;
    }
    const std::string_view name = field.substr(0, eq);
    std::string_view text = field.substr(eq + 1);
    if (name == "Credential") {
      // AKID/20130524/us-east-1/s3/aws4_request
      std::vector<std::string> parts;
      while (true) {
        const size_t slash = text.find('/');
        parts.emplace_back(text.substr(0, slash));
        if (slash == std::string_view::npos) {
          break;
        }
        text.remove_prefix(slash + 1);
      }
      if (parts.size() != 5 || parts[4] != "aws4_request" || parts[0].empty()) {
        return false;
      }
      result->access_key_id = parts[0];
      result->date = parts[1];
      result->region = parts[2];
      result->service = parts[3];
      have_credential = true;
    } else if (name == "SignedHeaders") {
      while (!text.empty()) {
        const size_t semicolon = text.find(';');
        result->signed_headers.emplace_back(text.substr(0, semicolon));
        text = semicolon == std::string_view::npos ? std::string_view()
                                                   : text.substr(semicolon + 1);
      }
      have_headers = !result->signed_headers.empty();
    } else if (name == "Signature") {
      result->signature = std::string(text);
      have_signature = !text.empty();
    } else {
      return false;
    }
  }
  return have_credential && have_headers && have_signature;
}

}  // namespace lsm::s3
