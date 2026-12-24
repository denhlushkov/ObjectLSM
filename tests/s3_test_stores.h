// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// S3 stores for the tests that run on any store (the contract of
// lsm/object_store.h, the engine):
//
//  * "s3": the S3 store on the fake service of tests/fake_s3.h, in process;
//  * "s3-curl": the same over TCP with the libcurl client, if this build
//    has libcurl;
//  * "s3-remote": a real service, if LSM_TEST_S3_ENDPOINT is set, with
//    LSM_TEST_S3_BUCKET, LSM_TEST_S3_ACCESS_KEY, LSM_TEST_S3_SECRET_KEY,
//    and optionally LSM_TEST_S3_REGION (us-east-1) and
//    LSM_TEST_S3_VIRTUAL_HOSTED=1. Each store keeps its objects under a
//    prefix of its own in the bucket, and deletes them when it closes.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "fake_s3.h"
#include "lsm/object_store.h"
#include "lsm/s3_object_store.h"
#include "objstore/object_key.h"
#include "objstore/s3_object_store.h"
#if defined(LSM_TEST_WITH_CURL)
#include "http_test_server.h"
#endif

namespace lsm::test {

inline std::string Getenv(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? "" : value;
}

inline bool RemoteS3Configured() {
  return !Getenv("LSM_TEST_S3_ENDPOINT").empty() && CurlHttpClientAvailable();
}

// A store whose keys are those of another store under a prefix.
class PrefixedObjectStore final : public ObjectStore {
 public:
  PrefixedObjectStore(std::unique_ptr<ObjectStore> base, std::string prefix)
      : base_(std::move(base)), prefix_(std::move(prefix)) {}

  // Deletes every object under the prefix.
  ~PrefixedObjectStore() override {
    std::vector<ObjectInfo> list;
    if (base_->List(prefix_, "", &list).ok()) {
      std::vector<std::string> keys;
      for (const ObjectInfo& o : list) {
        keys.push_back(o.key);
      }
      base_->DeleteMany(keys, nullptr).IgnoreError();
    }
  }

  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    result->reset();
    Status s = CheckObjectKey(key);
    return s.ok() ? base_->NewWriter(prefix_ + key, mode, result) : s;
  }
  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    data->clear();
    Status s = CheckObjectKey(key);
    return s.ok() ? base_->GetRange(prefix_ + key, offset, n, data) : s;
  }
  Status GetSize(const std::string& key, uint64_t* size) override {
    *size = 0;
    Status s = CheckObjectKey(key);
    return s.ok() ? base_->GetSize(prefix_ + key, size) : s;
  }
  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    result->clear();
    // The base store checks the arguments with the prefix in front; check
    // them as they are too.
    if (prefix.size() > kMaxObjectKeySize ||
        start_after.size() > kMaxObjectKeySize) {
      return Status::InvalidArgument("too long");
    }
    Status s =
        base_->List(prefix_ + prefix,
                    start_after.empty() ? "" : prefix_ + start_after, result);
    for (ObjectInfo& o : *result) {
      o.key.erase(0, prefix_.size());
    }
    return s;
  }
  Status Delete(const std::string& key) override {
    Status s = CheckObjectKey(key);
    return s.ok() ? base_->Delete(prefix_ + key) : s;
  }
  Status DeleteMany(const std::vector<std::string>& keys,
                    std::vector<std::string>* failed) override {
    Status s = CheckObjectKeys(keys, failed);
    if (!s.ok()) {
      return s;
    }
    std::vector<std::string> base_keys;
    for (const std::string& key : keys) {
      base_keys.push_back(prefix_ + key);
    }
    s = base_->DeleteMany(base_keys, failed);
    if (failed != nullptr) {
      for (std::string& key : *failed) {
        key.erase(0, prefix_.size());
      }
    }
    return s;
  }

 private:
  const std::unique_ptr<ObjectStore> base_;
  const std::string prefix_;
};

// A store of one of the kinds above, and what it runs on.
struct S3TestStore {
  std::shared_ptr<FakeS3> fake;  // null for "s3-remote"
#if defined(LSM_TEST_WITH_CURL)
  std::unique_ptr<HttpTestServer> server;
#endif
  std::unique_ptr<ObjectStore> store;

  ~S3TestStore() {
    store.reset();  // before the service it talks to
#if defined(LSM_TEST_WITH_CURL)
    server.reset();
#endif
  }
};

inline std::vector<std::string> S3TestStoreKinds() {
  std::vector<std::string> kinds = {"s3"};
#if defined(LSM_TEST_WITH_CURL)
  kinds.push_back("s3-curl");
#endif
  if (RemoteS3Configured()) {
    kinds.push_back("s3-remote");
  }
  return kinds;
}

// Opens a store of a kind of S3TestStoreKinds(). Objects up to part_size
// bytes are one PUT ("s3": any size; else at least 5 MiB).
inline Status OpenS3TestStore(const std::string& kind, size_t part_size,
                              S3TestStore* out) {
  S3Options options;
  options.part_size = part_size;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 20;
  s3::StoreHooks hooks;
  hooks.min_part_size = 1;
  if (kind == "s3-remote") {
    options.endpoint = Getenv("LSM_TEST_S3_ENDPOINT");
    options.bucket = Getenv("LSM_TEST_S3_BUCKET");
    options.credentials = {Getenv("LSM_TEST_S3_ACCESS_KEY"),
                           Getenv("LSM_TEST_S3_SECRET_KEY"), ""};
    if (!Getenv("LSM_TEST_S3_REGION").empty()) {
      options.region = Getenv("LSM_TEST_S3_REGION");
    }
    options.virtual_hosted_style = Getenv("LSM_TEST_S3_VIRTUAL_HOSTED") == "1";
    options.part_size = std::max(part_size, kMinS3PartSize);
    options.initial_backoff_ms = 50;
    options.max_backoff_ms = 2000;
    std::unique_ptr<ObjectStore> base;
    Status s = s3::NewS3ObjectStore(options, hooks, &base);
    if (!s.ok()) {
      return s;
    }
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::system_clock::now().time_since_epoch();
    out->store = std::make_unique<PrefixedObjectStore>(
        std::move(base),
        "lsm-test/" +
            std::to_string(
                std::chrono::duration_cast<std::chrono::microseconds>(stamp)
                    .count()) +
            "-" + std::to_string(counter++) + "/");
    return Status::OK();
  }
  FakeS3::Options fake_options;
  fake_options.min_part_size = std::min(part_size, size_t{5} << 20);
  out->fake = std::make_shared<FakeS3>(fake_options);
  out->fake->CreateBucket("bucket");
  options.bucket = "bucket";
  options.credentials = {fake_options.access_key_id,
                         fake_options.secret_access_key, ""};
  if (kind == "s3") {
    options.endpoint = "http://s3.test";
    options.http = out->fake;
    hooks.list_page_size = 7;  // listings of several pages
    hooks.delete_batch_size = 7;
    return s3::NewS3ObjectStore(options, hooks, &out->store);
  }
#if defined(LSM_TEST_WITH_CURL)
  if (kind == "s3-curl") {
    auto fake = out->fake;
    out->server = std::make_unique<HttpTestServer>(
        [fake](const HttpRequest& r) { return fake->Handle(r); });
    Status s = out->server->Start();
    if (!s.ok()) {
      return s;
    }
    std::unique_ptr<HttpClient> http;
    s = NewCurlHttpClient(CurlHttpOptions(), &http);
    if (!s.ok()) {
      return s;
    }
    options.endpoint = out->server->endpoint();
    options.http = std::move(http);
    return s3::NewS3ObjectStore(options, hooks, &out->store);
  }
#endif
  return Status::InvalidArgument("no S3 test store " + kind);
}

}  // namespace lsm::test
