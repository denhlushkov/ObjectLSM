// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Writes a key to a database in memory and reads it back.
#include <cstdio>
#include <memory>
#include <string>

#include "lsm/db.h"
#include "lsm/env.h"
#include "lsm/s3_object_store.h"

int main() {
  std::unique_ptr<lsm::Env> env = lsm::NewMemEnv();
  lsm::Options options;
  options.env = env.get();
  std::unique_ptr<lsm::StorageEngine> db;
  lsm::Status s = lsm::StorageEngine::Open("db", options, &db);
  if (s.ok()) s = db->Put("city", "Kyiv");
  if (s.ok()) s = db->FlushMemTable();
  std::string value;
  if (s.ok()) s = db->Get("city", &value);
  if (s.ok()) s = db->Close();
  if (!s.ok() || value != "Kyiv") {
    std::fprintf(stderr, "failed: %s\n", s.to_string().c_str());
    return 1;
  }

  // The S3 store as well, so that its HTTP client is linked, if there is
  // one. Creating a store makes no request.
  lsm::S3Options s3;
  s3.endpoint = "http://127.0.0.1:9000";
  s3.region = "us-east-1";
  s3.bucket = "bucket";
  s3.credentials = {"id", "secret", ""};
  std::unique_ptr<lsm::ObjectStore> store;
  s = lsm::NewS3ObjectStore(s3, &store);
  std::printf("city = %s; S3 store: %s\n", value.c_str(),
              s.to_string().c_str());
  return 0;
}
