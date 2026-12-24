// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The fake S3 service of tests/fake_s3.h on a free port of 127.0.0.1, for
// the tests of a real service ("s3-remote" in tests/s3_test_stores.h) where
// there is none:
//
//   lsm_fake_s3_server [BUCKET] > s3.env &
//   set -a; . ./s3.env; set +a
//   lsm_tests --gtest_filter='*s3_remote*'
//
// It prints the LSM_TEST_S3_* variables that name the service, one per line,
// then serves until it is killed.
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "fake_s3.h"
#include "http_test_server.h"

int main(int argc, char** argv) {
  using namespace lsm::test;
  const std::string bucket = argc > 1 ? argv[1] : "lsm-test";
  auto fake = std::make_shared<FakeS3>();
  fake->CreateBucket(bucket);
  HttpTestServer server(
      [fake](const lsm::HttpRequest& r) { return fake->Handle(r); });
  const lsm::Status s = server.Start();
  if (!s.ok()) {
    std::fprintf(stderr, "%s\n", s.to_string().c_str());
    return 1;
  }
  const FakeS3::Options options;
  std::printf(
      "LSM_TEST_S3_ENDPOINT=%s\nLSM_TEST_S3_BUCKET=%s\n"
      "LSM_TEST_S3_ACCESS_KEY=%s\nLSM_TEST_S3_SECRET_KEY=%s\n"
      "LSM_TEST_S3_REGION=%s\n",
      server.endpoint().c_str(), bucket.c_str(), options.access_key_id.c_str(),
      options.secret_access_key.c_str(), options.region.c_str());
  std::fflush(stdout);
  while (true) {
    std::this_thread::sleep_for(std::chrono::hours(1));
  }
}
