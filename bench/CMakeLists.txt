# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# Benchmarks B-01..B-03 (design doc 6.2, L8). Uses only the public API.
add_executable(lsm_bench lsm_bench.cc)
target_link_libraries(lsm_bench PRIVATE lsm lsm_compile_options)
