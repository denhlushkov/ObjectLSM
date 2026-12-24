// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What tests change in the S3 store: the clock, the waits between attempts,
// the size of a listing page and of a deletion, and the smallest part.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "lsm/s3_object_store.h"

namespace lsm::s3 {

struct StoreHooks {
  // Seconds since the Unix epoch. Null: the system clock.
  std::function<int64_t()> now;
  // Waits before a retry. Null: sleeps.
  std::function<void(int milliseconds)> sleep;
  // Seeds the random waits. 0: a random seed.
  uint64_t seed = 0;
  // Keys asked for per page of a listing. [1, 1000]
  int list_page_size = 1000;
  // Keys sent per DeleteObjects request. [1, 1000]
  int delete_batch_size = 1000;
  // The smallest part_size accepted.
  size_t min_part_size = kMinS3PartSize;
};

Status NewS3ObjectStore(const S3Options& options, const StoreHooks& hooks,
                        std::unique_ptr<ObjectStore>* result);

}  // namespace lsm::s3
