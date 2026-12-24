// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Shared parts of the fuzz targets (design doc 6.2, L4: F-01 and F-02).
//
// Every target checks an oracle, not only "no crash": the status codes a
// damaged input may produce, and what must hold for the data that is
// returned. A broken oracle aborts, which both libFuzzer and the standalone
// driver report as a failure.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define FUZZ_CHECK(cond)                                                     \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: oracle failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::abort();                                                          \
    }                                                                        \
  } while (0)

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

namespace lsm::fuzz {

// Valid inputs of the target, the starting corpus. Defined by each target.
std::vector<std::string> SeedInputs();

}  // namespace lsm::fuzz
