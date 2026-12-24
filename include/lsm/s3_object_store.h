// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// An object store in an S3 bucket: Amazon S3 or an S3-compatible service.
// It keeps the contract of lsm/object_store.h, with these mappings
// (docs/OBJECT_STORE.md, section 7):
//
//  * kIfAbsent is "If-None-Match: *" on the PUT, or on the request that
//    completes a multipart upload; a 412 answer is AlreadyExists. The store
//    must honour that header: a service that ignores it breaks the single
//    writer of a database. CheckConditionalWrites (lsm/object_store.h) tells.
//  * An object up to part_size bytes is one PUT; a larger one is a multipart
//    upload in parts of part_size bytes, which a writer streams, several at
//    a time.
//  * DeleteMany is DeleteObjects, up to 1000 keys per request; a service
//    that has no such request gets a DELETE for each key.
//  * Requests are signed with AWS Signature Version 4, and retried with
//    random exponential backoff on network errors, 5xx answers, throttling
//    (429, 503 SlowDown) and the other answers that S3 asks to retry. A
//    write or delete that still fails is IOError, and may have taken effect.
//  * A missing object is NotFound. A missing bucket, refused credentials and
//    other errors are IOError, with the code and message of the answer.
//
// Keys go into the URL path percent-encoded, as they are: "a/../b" and
// "a//b" are keys of their own, which S3 keeps apart. Some services refuse
// such keys; the engine never makes them.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "lsm/http.h"
#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm {

struct S3Credentials {
  std::string access_key_id;
  std::string secret_access_key;
  // Of temporary credentials; empty otherwise.
  std::string session_token;
};

// Bounds of S3Options.
inline constexpr size_t kMinS3PartSize = size_t{5} << 20;  // what S3 needs
inline constexpr size_t kMaxS3PartSize = size_t{5} << 30;
inline constexpr int kMaxS3Attempts = 100;
inline constexpr int kMaxS3UploadParallelism = 64;

struct S3Options {
  // Scheme, host and optional port, without a path:
  // "https://s3.eu-central-1.amazonaws.com", "http://127.0.0.1:9000".
  std::string endpoint;
  // The region the signature names. Services that have none take any.
  std::string region = "us-east-1";
  std::string bucket;
  // Off: path style, <endpoint>/<bucket>/<key>, which every S3-compatible
  // service takes. On: virtual-hosted style, <scheme>://<bucket>.<host>/<key>,
  // which Amazon S3 recommends; a bucket whose name has a dot then fails the
  // check of the TLS certificate.
  bool virtual_hosted_style = false;

  S3Credentials credentials;
  // Called before each request when set, for credentials that expire: its
  // result is used instead of `credentials`. Called from several threads at
  // once; an error fails the request.
  std::function<Status(S3Credentials*)> credentials_provider;

  // On: the signature of a request covers the SHA-256 of its body, so the
  // service refuses a body that was damaged or changed on the way. Off: it
  // does not (UNSIGNED-PAYLOAD), which saves hashing every uploaded byte and
  // leaves the check to TLS; the endpoint must be https then.
  bool sign_payload = true;

  // Sends the requests. Null: a libcurl client with default options, if
  // this build has libcurl (else NewS3ObjectStore fails with NotSupported).
  std::shared_ptr<HttpClient> http;

  // Attempts of one request, the first included. [1, kMaxS3Attempts]
  int max_attempts = 10;
  // The wait before retry k (from 0) is random in
  // [0, min(max_backoff_ms, initial_backoff_ms * 2^k)].
  // initial_backoff_ms in [1, max_backoff_ms], max_backoff_ms in
  // [1, 600000].
  int initial_backoff_ms = 50;
  int max_backoff_ms = 5000;

  // An object up to this size is one PUT; a larger one is uploaded in parts
  // of this size.
  // [kMinS3PartSize, kMaxS3PartSize]
  size_t part_size = size_t{16} << 20;
  // Parts of one object uploaded at the same time, each on a thread of the
  // writer. The writer keeps these parts in memory, and the one it fills.
  // 1: one after another, on the thread that calls the writer.
  // [1, kMaxS3UploadParallelism]
  int upload_parallelism = 4;
};

Status NewS3ObjectStore(const S3Options& options,
                        std::unique_ptr<ObjectStore>* result);

}  // namespace lsm
