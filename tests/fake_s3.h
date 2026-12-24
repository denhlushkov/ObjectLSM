// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A fake S3 service for the tests of the S3 store: an HttpClient that
// answers requests as S3 does, from memory. It checks the signature of every
// request (AWS Signature Version 4) and the hash of its body, unless the
// body is not signed, and keeps what the store relies on: conditional writes
// ("If-None-Match: *") of objects and of multipart uploads, range reads,
// ListObjectsV2 with pages, idempotent deletes, of one object or of many
// (DeleteObjects, with its Content-MD5). Faults make a request fail before the service sees it, lose its
// answer after the service did it, or get a 5xx answer.
//
// tests/http_test_server.h serves the same service over TCP, for the libcurl
// client.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "lsm/http.h"
#include "lsm/status.h"

namespace lsm::test {

enum class HttpFault {
  kNone,
  kRefuse,       // fails before the service sees it (IOError)
  kLoseAnswer,   // the service does it, then the answer is lost (IOError)
  kServerError,  // a 500 InternalError answer; nothing is done
  kSlowDown,     // a 503 SlowDown answer; nothing is done
  kErrorIn200,   // a 200 answer with an <Error> InternalError document
};

class FakeS3 final : public HttpClient {
 public:
  struct Options {
    std::string access_key_id = "AKIDFAKE";
    std::string secret_access_key = "fake/secret+key";
    std::string region = "us-east-1";
    // The smallest part of a multipart upload but the last (S3: 5 MiB).
    size_t min_part_size = size_t{5} << 20;
    // Off: a service that ignores "If-None-Match: *" and replaces the
    // object, as some S3-compatible services do.
    bool honour_if_none_match = true;
    // Off: a service that ignores the Range header.
    bool honour_range = true;
    // Off: a service without DeleteObjects, which answers 501.
    bool has_delete_objects = true;
    // The service's clock, in seconds since the epoch. Null: the system's.
    // A request whose time is more than 15 minutes off fails with 403
    // RequestTimeTooSkewed.
    std::function<int64_t()> now;
  };

  FakeS3();
  explicit FakeS3(Options options);

  void CreateBucket(const std::string& name);

  // Sends a request to the service, with the fault that the fault function
  // chooses for it.
  Status Send(const HttpRequest& request, HttpResponse* response) override;

  // The service's answer, without faults.
  HttpResponse Handle(const HttpRequest& request);

  // Chooses the fault of each request, by its number from 0 (counted from
  // the last SetFault). Runs outside the service's lock: it may send
  // requests itself.
  void SetFault(std::function<HttpFault(const HttpRequest&, int)> fault);

  // How many requests of an operation ("PutObject", "GetObject",
  // "HeadObject", "DeleteObject", "DeleteObjects", "ListObjectsV2", "CreateMultipartUpload",
  // "UploadPart", "CompleteMultipartUpload", "AbortMultipartUpload") reached
  // the service, a request whose answer was lost included, an injected
  // answer not; "" counts all.
  int Count(const std::string& operation = "") const;
  void ResetCounts();
  // The requests among them whose body was not signed (UNSIGNED-PAYLOAD),
  // which the service takes only over https; and those whose body was, and
  // was not empty.
  int UnsignedBodies() const;
  int SignedBodies() const;

  // DeleteObjects does not delete the object `key`, but names it in an error
  // with this code, the next `times` times.
  void RefuseDeletion(const std::string& key, const std::string& code,
                      int times);

  // Multipart uploads begun and neither completed nor aborted.
  size_t OpenUploads() const;

  // The objects of a bucket: key -> data.
  std::map<std::string, std::string> Objects(const std::string& bucket) const;

  // The requests the service answered, as "<operation> <key>", in order.
  std::vector<std::string> Log() const;

 private:
  struct Upload {
    std::string bucket;
    std::string key;
    std::map<int, std::string> parts;  // number -> data
  };
  struct Bucket {
    std::map<std::string, std::shared_ptr<const std::string>> objects;
  };

  HttpResponse HandleLocked(const HttpRequest& request, std::string* op,
                            std::string* key);
  int64_t Now() const;

  const Options options_;
  mutable std::mutex mu_;
  std::map<std::string, Bucket> buckets_;
  std::map<std::string, Upload> uploads_;
  uint64_t next_upload_ = 1;
  std::map<std::string, int> counts_;
  std::vector<std::string> log_;
  int unsigned_bodies_ = 0;
  int signed_bodies_ = 0;
  std::map<std::string, std::pair<std::string, int>> refused_deletions_;

  std::mutex fault_mu_;
  std::function<HttpFault(const HttpRequest&, int)> fault_;
  std::atomic<int> requests_{0};
};

}  // namespace lsm::test
