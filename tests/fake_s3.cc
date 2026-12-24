// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "fake_s3.h"

#include <chrono>
#include <cstdlib>
#include <utility>

#include "objstore/s3_signer.h"
#include "objstore/s3_xml.h"
#include "util/crc32.h"
#include "util/md5.h"
#include "util/sha256.h"

namespace lsm::test {

namespace {

constexpr int64_t kMaxSkewSeconds = 15 * 60;
constexpr int kMaxParts = 10000;
constexpr size_t kMaxDeletedKeys = 1000;

std::string Lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

// The values of the headers with this name, in order.
std::vector<std::string> HeaderValues(const HttpRequest& request,
                                      std::string_view name) {
  std::vector<std::string> values;
  for (const HttpHeader& h : request.headers) {
    if (Lower(h.name) == name) {
      values.push_back(h.value);
    }
  }
  return values;
}

const std::string* FindHeader(const HttpRequest& request,
                              std::string_view name) {
  for (const HttpHeader& h : request.headers) {
    if (Lower(h.name) == name) {
      return &h.value;
    }
  }
  return nullptr;
}

HttpResponse ErrorResponse(int status, const std::string& code,
                           const std::string& message,
                           const std::string& key = "") {
  HttpResponse response;
  response.status = status;
  response.headers.push_back({"Content-Type", "application/xml"});
  response.body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Error><Code>" +
                  code + "</Code><Message>" + s3::XmlEscape(message) +
                  "</Message>" +
                  (key.empty() ? "" : "<Key>" + s3::XmlEscape(key) + "</Key>") +
                  "<RequestId>FAKE</RequestId></Error>";
  return response;
}

// Not the MD5 of S3: any digest serves the tests.
std::string ETagOf(std::string_view data) {
  return "\"" + std::to_string(crc32::Value(data)) + "-" +
         std::to_string(data.size()) + "\"";
}

// "Sun, 06 Nov 1994 08:49:37 GMT" for a time in seconds since the epoch.
std::string HttpDate(int64_t seconds) {
  static constexpr const char* kDays[] = {"Thu", "Fri", "Sat", "Sun",
                                          "Mon", "Tue", "Wed"};
  static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr",
                                            "May", "Jun", "Jul", "Aug",
                                            "Sep", "Oct", "Nov", "Dec"};
  const std::string amz = s3::AmzDate(seconds);  // 20130524T000000Z
  const int month = std::atoi(amz.substr(4, 2).c_str());
  return std::string(kDays[(seconds / 86400) % 7]) + ", " + amz.substr(6, 2) +
         " " + kMonths[month - 1] + " " + amz.substr(0, 4) + " " +
         amz.substr(9, 2) + ":" + amz.substr(11, 2) + ":" + amz.substr(13, 2) +
         " GMT";
}

bool ParseAmzDate(const std::string& amz, int64_t* seconds) {
  static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr",
                                            "May", "Jun", "Jul", "Aug",
                                            "Sep", "Oct", "Nov", "Dec"};
  if (amz.size() != 16 || amz[8] != 'T' || amz[15] != 'Z') {
    return false;
  }
  const int month = std::atoi(amz.substr(4, 2).c_str());
  if (month < 1 || month > 12) {
    return false;
  }
  // ParseHttpDate does not check the day of the week.
  return s3::ParseHttpDate(
      "Xxx, " + amz.substr(6, 2) + " " + kMonths[month - 1] + " " +
          amz.substr(0, 4) + " " + amz.substr(9, 2) + ":" + amz.substr(11, 2) +
          ":" + amz.substr(13, 2) + " GMT",
      seconds);
}

// The URL encoding of keys in a listing with encoding-type=url: a space is
// "+", as S3 does.
std::string FormEncode(std::string_view text) {
  std::string out;
  for (const char c : text) {
    out += c == ' ' ? std::string("+")
                    : s3::UriEncode(std::string_view(&c, 1), true);
  }
  return out;
}

bool ParseInt(const std::string& text, int64_t* value) {
  if (text.empty() || text.size() > 18) {
    return false;
  }
  int64_t v = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    v = v * 10 + (c - '0');
  }
  *value = v;
  return true;
}

}  // namespace

FakeS3::FakeS3() : FakeS3(Options()) {}

FakeS3::FakeS3(Options options) : options_(std::move(options)) {}

void FakeS3::CreateBucket(const std::string& name) {
  std::lock_guard<std::mutex> l(mu_);
  buckets_[name];
}

void FakeS3::SetFault(std::function<HttpFault(const HttpRequest&, int)> fault) {
  std::lock_guard<std::mutex> l(fault_mu_);
  fault_ = std::move(fault);
  requests_.store(0);
}

Status FakeS3::Send(const HttpRequest& request, HttpResponse* response) {
  *response = HttpResponse();
  std::function<HttpFault(const HttpRequest&, int)> fault;
  int index;
  {
    std::lock_guard<std::mutex> l(fault_mu_);
    fault = fault_;
    index = requests_.fetch_add(1);
  }
  switch (fault ? fault(request, index) : HttpFault::kNone) {
    case HttpFault::kNone:
      *response = Handle(request);
      return Status::OK();
    case HttpFault::kRefuse:
      return Status::IOError("injected: connection refused");
    case HttpFault::kLoseAnswer:
      Handle(request);
      return Status::IOError("injected: the answer was lost");
    case HttpFault::kServerError:
      *response = ErrorResponse(500, "InternalError", "injected");
      return Status::OK();
    case HttpFault::kSlowDown:
      *response = ErrorResponse(503, "SlowDown", "injected");
      return Status::OK();
    case HttpFault::kErrorIn200:
      *response = ErrorResponse(500, "InternalError", "injected");
      response->status = 200;
      return Status::OK();
  }
  return Status::OK();
}

HttpResponse FakeS3::Handle(const HttpRequest& request) {
  std::lock_guard<std::mutex> l(mu_);
  std::string op, key;
  HttpResponse response = HandleLocked(request, &op, &key);
  if (!op.empty()) {
    ++counts_[op];
    log_.push_back(op + " " + key);
  }
  return response;
}

int FakeS3::Count(const std::string& operation) const {
  std::lock_guard<std::mutex> l(mu_);
  if (operation.empty()) {
    int all = 0;
    for (const auto& [name, n] : counts_) {
      all += n;
    }
    return all;
  }
  const auto it = counts_.find(operation);
  return it == counts_.end() ? 0 : it->second;
}

void FakeS3::ResetCounts() {
  std::lock_guard<std::mutex> l(mu_);
  counts_.clear();
  log_.clear();
  unsigned_bodies_ = 0;
  signed_bodies_ = 0;
}

int FakeS3::UnsignedBodies() const {
  std::lock_guard<std::mutex> l(mu_);
  return unsigned_bodies_;
}

int FakeS3::SignedBodies() const {
  std::lock_guard<std::mutex> l(mu_);
  return signed_bodies_;
}

void FakeS3::RefuseDeletion(const std::string& key, const std::string& code,
                            int times) {
  std::lock_guard<std::mutex> l(mu_);
  refused_deletions_[key] = {code, times};
}

size_t FakeS3::OpenUploads() const {
  std::lock_guard<std::mutex> l(mu_);
  return uploads_.size();
}

std::map<std::string, std::string> FakeS3::Objects(
    const std::string& bucket) const {
  std::lock_guard<std::mutex> l(mu_);
  std::map<std::string, std::string> objects;
  const auto it = buckets_.find(bucket);
  if (it != buckets_.end()) {
    for (const auto& [key, data] : it->second.objects) {
      objects[key] = *data;
    }
  }
  return objects;
}

std::vector<std::string> FakeS3::Log() const {
  std::lock_guard<std::mutex> l(mu_);
  return log_;
}

int64_t FakeS3::Now() const {
  return options_.now ? options_.now()
                      : std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
}

HttpResponse FakeS3::HandleLocked(const HttpRequest& request, std::string* op,
                                  std::string* key_out) {
  // ---- the signature
  s3::UrlParts url;
  if (!s3::SplitUrl(request.url, &url)) {
    return ErrorResponse(400, "InvalidURI", "not an absolute URL");
  }
  const std::string* host = FindHeader(request, "host");
  if (host == nullptr || *host != url.host) {
    return ErrorResponse(400, "InvalidRequest", "no Host header for the URL");
  }
  const std::string* authorization = FindHeader(request, "authorization");
  if (authorization == nullptr) {
    return ErrorResponse(403, "AccessDenied", "no Authorization header");
  }
  s3::Authorization auth;
  if (!s3::ParseAuthorization(*authorization, &auth) ||
      auth.region != options_.region || auth.service != "s3") {
    return ErrorResponse(400, "AuthorizationHeaderMalformed",
                         "a malformed Authorization header");
  }
  if (auth.access_key_id != options_.access_key_id) {
    return ErrorResponse(403, "InvalidAccessKeyId", "an unknown access key");
  }
  const std::string* amz_date = FindHeader(request, "x-amz-date");
  int64_t request_time;
  if (amz_date == nullptr || !ParseAmzDate(*amz_date, &request_time) ||
      auth.date != amz_date->substr(0, 8)) {
    return ErrorResponse(403, "AccessDenied", "no valid x-amz-date");
  }
  if (std::llabs(request_time - Now()) > kMaxSkewSeconds) {
    HttpResponse response = ErrorResponse(
        403, "RequestTimeTooSkewed",
        "The difference between the request time and the current time is "
        "too large.");
    response.headers.push_back({"Date", HttpDate(Now())});
    return response;
  }
  const std::string* payload_hash = FindHeader(request, "x-amz-content-sha256");
  const bool unsigned_body =
      payload_hash != nullptr && *payload_hash == "UNSIGNED-PAYLOAD";
  if (unsigned_body && url.scheme != "https") {
    return ErrorResponse(403, "AccessDenied", "an unsigned body over http");
  }
  if (payload_hash == nullptr ||
      (!unsigned_body && *payload_hash != Sha256Hex(request.body))) {
    return ErrorResponse(400, "XAmzContentSHA256Mismatch",
                         "the body does not have the hash it names");
  }
  std::vector<HttpHeader> signed_headers;
  std::string names;
  for (const std::string& name : auth.signed_headers) {
    for (const std::string& value : HeaderValues(request, name)) {
      signed_headers.push_back({name, value});
    }
    names += (names.empty() ? "" : ";") + name;
  }
  std::string canonical_names;
  const std::string canonical = s3::CanonicalRequest(
      request.method, url, signed_headers, *payload_hash, &canonical_names);
  if (canonical_names != names || names.find("host") == std::string::npos ||
      s3::Signature(options_.secret_access_key, *amz_date, options_.region,
                    canonical) != auth.signature) {
    return ErrorResponse(403, "SignatureDoesNotMatch",
                         "the signature does not match");
  }

  if (unsigned_body) {
    ++unsigned_bodies_;
  } else if (!request.body.empty()) {
    ++signed_bodies_;
  }
  const std::string* content_md5 = FindHeader(request, "content-md5");
  if (content_md5 != nullptr) {
    const Md5Digest md5 = Md5Of(request.body);
    if (*content_md5 !=
        s3::Base64Encode(
            {reinterpret_cast<const char*>(md5.data()), md5.size()})) {
      return ErrorResponse(400, "BadDigest",
                           "the body does not have the MD5 it names");
    }
  }

  // ---- the bucket, the key and the query
  std::string bucket_name, encoded_key;
  const std::string host_name = url.host.substr(0, url.host.find(':'));
  const size_t dot = host_name.find('.');
  if (dot != std::string::npos && buckets_.count(host_name.substr(0, dot))) {
    bucket_name = host_name.substr(0, dot);  // virtual-hosted style
    encoded_key = url.path.substr(1);
  } else {
    const std::string path = url.path.substr(1);
    const size_t slash = path.find('/');
    if (!s3::UriDecode(path.substr(0, slash), false, &bucket_name)) {
      return ErrorResponse(400, "InvalidURI", "a malformed bucket");
    }
    encoded_key = slash == std::string::npos ? "" : path.substr(slash + 1);
  }
  std::string key;
  if (!s3::UriDecode(encoded_key, false, &key)) {
    return ErrorResponse(400, "InvalidURI", "a malformed key");
  }
  *key_out = key;
  std::map<std::string, std::string> query;
  for (std::string_view rest = url.query; !rest.empty();) {
    const size_t amp = rest.find('&');
    const std::string_view param = rest.substr(0, amp);
    rest = amp == std::string_view::npos ? std::string_view()
                                         : rest.substr(amp + 1);
    const size_t eq = param.find('=');
    std::string name, value;
    if (!s3::UriDecode(param.substr(0, eq), false, &name) ||
        (eq != std::string_view::npos &&
         !s3::UriDecode(param.substr(eq + 1), false, &value))) {
      return ErrorResponse(400, "InvalidURI", "a malformed query");
    }
    query[name] = value;
  }
  const std::string& method = request.method;

  if (key.empty() && method == "PUT") {
    *op = "CreateBucket";
    buckets_[bucket_name];
    HttpResponse response;
    response.status = 200;
    return response;
  }
  const auto bucket_it = buckets_.find(bucket_name);
  if (bucket_it == buckets_.end()) {
    return ErrorResponse(404, "NoSuchBucket", "no such bucket", key);
  }
  auto& objects = bucket_it->second.objects;

  // ---- DeleteObjects
  if (key.empty() && method == "POST" && query.count("delete")) {
    *op = "DeleteObjects";
    if (!options_.has_delete_objects) {
      return ErrorResponse(501, "NotImplemented", "no DeleteObjects here");
    }
    if (content_md5 == nullptr) {
      return ErrorResponse(400, "InvalidRequest",
                           "Missing required header for this request: "
                           "Content-MD5");
    }
    s3::XmlElement root;
    if (!s3::ParseXml(request.body, &root).ok() || root.name != "Delete") {
      return ErrorResponse(400, "MalformedXML", "not a list of keys");
    }
    std::vector<std::string> keys;
    bool quiet = false;
    for (const s3::XmlElement& child : root.children) {
      if (child.name == "Quiet") {
        quiet = child.text == "true";
        continue;
      }
      const s3::XmlElement* child_key = child.Child("Key");
      if (child.name != "Object" || child_key == nullptr ||
          child_key->text.empty()) {
        return ErrorResponse(400, "MalformedXML", "a malformed key");
      }
      keys.push_back(child_key->text);
    }
    if (keys.empty() || keys.size() > kMaxDeletedKeys) {
      return ErrorResponse(400, "MalformedXML", "no keys, or too many");
    }
    std::string results;
    for (const std::string& k : keys) {
      const auto refused = refused_deletions_.find(k);
      if (refused != refused_deletions_.end() && refused->second.second > 0) {
        --refused->second.second;
        results += "<Error><Key>" + s3::XmlEscape(k) + "</Key><Code>" +
                   refused->second.first +
                   "</Code><Message>injected</Message></Error>";
        continue;
      }
      objects.erase(k);
      if (!quiet) {
        results += "<Deleted><Key>" + s3::XmlEscape(k) + "</Key></Deleted>";
      }
    }
    HttpResponse response;
    response.status = 200;
    response.headers.push_back({"Content-Type", "application/xml"});
    response.body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<DeleteResult "
        "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">" +
        results + "</DeleteResult>";
    return response;
  }

  // ---- ListObjectsV2
  if (key.empty()) {
    if (method != "GET" || query["list-type"] != "2") {
      return ErrorResponse(405, "MethodNotAllowed", "not supported");
    }
    *op = "ListObjectsV2";
    const std::string prefix = query["prefix"];
    std::string start = query["start-after"];
    const std::string token = query["continuation-token"];
    if (!token.empty()) {
      if (!s3::UriDecode(token, false, &start)) {
        return ErrorResponse(400, "InvalidArgument", "a bad token");
      }
    }
    int64_t max_keys = 1000;
    if (query.count("max-keys") &&
        (!ParseInt(query["max-keys"], &max_keys) || max_keys > 1000)) {
      return ErrorResponse(400, "InvalidArgument", "a bad max-keys");
    }
    const bool url_encoded = query["encoding-type"] == "url";
    const auto encode = [&](const std::string& text) {
      return url_encoded ? FormEncode(text) : s3::XmlEscape(text);
    };
    auto it = start < prefix ? objects.lower_bound(prefix)
                             : objects.upper_bound(start);
    std::string contents;
    int64_t count = 0;
    std::string last;
    for (; it != objects.end() && it->first.starts_with(prefix) &&
           count < max_keys;
         ++it, ++count) {
      contents += "<Contents><Key>" + encode(it->first) +
                  "</Key><LastModified>2026-01-01T00:00:00.000Z</LastModified>"
                  "<ETag>" +
                  s3::XmlEscape(ETagOf(*it->second)) + "</ETag><Size>" +
                  std::to_string(it->second->size()) +
                  "</Size><StorageClass>STANDARD</StorageClass></Contents>";
      last = it->first;
    }
    const bool truncated = it != objects.end() && it->first.starts_with(prefix);
    HttpResponse response;
    response.status = 200;
    response.headers.push_back({"Content-Type", "application/xml"});
    response.body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<ListBucketResult "
        "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Name>" +
        s3::XmlEscape(bucket_name) + "</Name><Prefix>" + encode(prefix) +
        "</Prefix><KeyCount>" + std::to_string(count) + "</KeyCount><MaxKeys>" +
        std::to_string(max_keys) + "</MaxKeys>" +
        (url_encoded ? "<EncodingType>url</EncodingType>" : "") +
        "<IsTruncated>" + (truncated ? "true" : "false") + "</IsTruncated>" +
        contents +
        (truncated ? "<NextContinuationToken>" +
                         s3::XmlEscape(s3::UriEncode(last, false)) +
                         "</NextContinuationToken>"
                   : "") +
        "</ListBucketResult>";
    return response;
  }

  const auto found = objects.find(key);
  const std::string* if_none_match = FindHeader(request, "if-none-match");
  if (if_none_match != nullptr && *if_none_match != "*") {
    return ErrorResponse(501, "NotImplemented", "If-None-Match takes only *");
  }
  const bool conditional =
      if_none_match != nullptr && options_.honour_if_none_match;

  // ---- objects
  if (method == "PUT" && query.count("uploadId")) {
    *op = "UploadPart";
    const auto upload = uploads_.find(query["uploadId"]);
    int64_t number;
    if (upload == uploads_.end() || upload->second.bucket != bucket_name ||
        upload->second.key != key) {
      return ErrorResponse(404, "NoSuchUpload", "no such upload", key);
    }
    if (!ParseInt(query["partNumber"], &number) || number < 1 ||
        number > kMaxParts) {
      return ErrorResponse(400, "InvalidArgument", "a bad part number", key);
    }
    upload->second.parts[static_cast<int>(number)] = std::string(request.body);
    HttpResponse response;
    response.status = 200;
    response.headers.push_back({"ETag", ETagOf(request.body)});
    return response;
  }
  if (method == "PUT") {
    *op = "PutObject";
    if (conditional && found != objects.end()) {
      return ErrorResponse(412, "PreconditionFailed",
                           "At least one of the preconditions you specified "
                           "did not hold.",
                           key);
    }
    objects[key] = std::make_shared<const std::string>(request.body);
    HttpResponse response;
    response.status = 200;
    response.headers.push_back({"ETag", ETagOf(request.body)});
    return response;
  }
  if (method == "GET" || method == "HEAD") {
    *op = method == "GET" ? "GetObject" : "HeadObject";
    if (found == objects.end()) {
      HttpResponse response = ErrorResponse(
          404, "NoSuchKey", "The specified key does not exist.", key);
      if (method == "HEAD") {
        response.body.clear();
      }
      return response;
    }
    const std::string& data = *found->second;
    HttpResponse response;
    response.status = 200;
    response.headers.push_back({"ETag", ETagOf(data)});
    if (method == "HEAD") {
      response.headers.push_back(
          {"Content-Length", std::to_string(data.size())});
      return response;
    }
    const std::string* range = FindHeader(request, "range");
    if (range != nullptr && options_.honour_range &&
        range->starts_with("bytes=")) {
      const std::string spec = range->substr(6);
      const size_t dash = spec.find('-');
      int64_t first = 0, last = -1;
      if (dash != std::string::npos && ParseInt(spec.substr(0, dash), &first) &&
          (dash + 1 == spec.size() || ParseInt(spec.substr(dash + 1), &last)) &&
          (last < 0 || last >= first)) {
        const auto size = static_cast<int64_t>(data.size());
        if (first >= size) {
          HttpResponse invalid =
              ErrorResponse(416, "InvalidRange",
                            "The requested range is not satisfiable", key);
          invalid.headers.push_back(
              {"Content-Range", "bytes */" + std::to_string(size)});
          return invalid;
        }
        if (last < 0 || last >= size) {
          last = size - 1;
        }
        response.status = 206;
        response.headers.push_back(
            {"Content-Range", "bytes " + std::to_string(first) + "-" +
                                  std::to_string(last) + "/" +
                                  std::to_string(size)});
        response.body = data.substr(static_cast<size_t>(first),
                                    static_cast<size_t>(last - first + 1));
        return response;
      }
    }
    response.body = data;
    return response;
  }
  if (method == "DELETE" && query.count("uploadId")) {
    *op = "AbortMultipartUpload";
    const auto upload = uploads_.find(query["uploadId"]);
    if (upload == uploads_.end()) {
      return ErrorResponse(404, "NoSuchUpload", "no such upload", key);
    }
    uploads_.erase(upload);
    HttpResponse response;
    response.status = 204;
    return response;
  }
  if (method == "DELETE") {
    *op = "DeleteObject";
    objects.erase(key);
    HttpResponse response;
    response.status = 204;
    return response;
  }
  if (method == "POST" && query.count("uploads")) {
    *op = "CreateMultipartUpload";
    const std::string id = "upload-" + std::to_string(next_upload_++);
    uploads_[id] = Upload{bucket_name, key, {}};
    HttpResponse response;
    response.status = 200;
    response.body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<InitiateMultipartUploadResult><Bucket>" +
        s3::XmlEscape(bucket_name) + "</Bucket><Key>" + s3::XmlEscape(key) +
        "</Key><UploadId>" + id + "</UploadId></InitiateMultipartUploadResult>";
    return response;
  }
  if (method == "POST" && query.count("uploadId")) {
    *op = "CompleteMultipartUpload";
    const auto upload = uploads_.find(query["uploadId"]);
    if (upload == uploads_.end() || upload->second.bucket != bucket_name ||
        upload->second.key != key) {
      return ErrorResponse(404, "NoSuchUpload", "no such upload", key);
    }
    s3::XmlElement root;
    if (!s3::ParseXml(request.body, &root).ok() ||
        root.name != "CompleteMultipartUpload") {
      return ErrorResponse(400, "MalformedXML", "not a list of parts", key);
    }
    std::string data;
    int previous = 0;
    size_t listed = 0;
    for (const s3::XmlElement& part : root.children) {
      const s3::XmlElement* number = part.Child("PartNumber");
      const s3::XmlElement* etag = part.Child("ETag");
      int64_t n;
      if (part.name != "Part" || number == nullptr || etag == nullptr ||
          !ParseInt(number->text, &n)) {
        return ErrorResponse(400, "MalformedXML", "a malformed part", key);
      }
      if (n <= previous) {
        return ErrorResponse(400, "InvalidPartOrder", "parts out of order",
                             key);
      }
      const auto it = upload->second.parts.find(static_cast<int>(n));
      if (it == upload->second.parts.end() ||
          etag->text != ETagOf(it->second)) {
        return ErrorResponse(400, "InvalidPart", "no such part", key);
      }
      ++listed;
      if (listed < root.children.size() &&
          it->second.size() < options_.min_part_size) {
        return ErrorResponse(400, "EntityTooSmall", "a part is too small", key);
      }
      data += it->second;
      previous = static_cast<int>(n);
    }
    if (listed == 0) {
      return ErrorResponse(400, "MalformedXML", "no parts", key);
    }
    if (conditional && found != objects.end()) {
      return ErrorResponse(412, "PreconditionFailed",
                           "At least one of the preconditions you specified "
                           "did not hold.",
                           key);
    }
    objects[key] = std::make_shared<const std::string>(std::move(data));
    uploads_.erase(upload);
    HttpResponse response;
    response.status = 200;
    response.body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<CompleteMultipartUploadResult><Bucket>" +
        s3::XmlEscape(bucket_name) + "</Bucket><Key>" + s3::XmlEscape(key) +
        "</Key><ETag>&quot;multipart&quot;</ETag>"
        "</CompleteMultipartUploadResult>";
    return response;
  }
  return ErrorResponse(405, "MethodNotAllowed", "not supported", key);
}

}  // namespace lsm::test
