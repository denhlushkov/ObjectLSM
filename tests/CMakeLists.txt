# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

include(FetchContent)

# Older third-party CMake files declare very old minimum versions which
# CMake >= 4.0 rejects; this keeps them building.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

FetchContent_Declare(googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        b514bdc898e2951020cbdca1304b75f5950d1f59)  # v1.15.2
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

set(LSM_UNIT_TESTS
  util_test.cc
  lock_free_ptr_test.cc
  env_test.cc
  object_store_test.cc
  cached_object_store_test.cc
  table_store_test.cc
  object_log_test.cc
  s3_protocol_test.cc
  s3_object_store_test.cc
  fake_s3.cc
  arena_skiplist_test.cc
  memtable_test.cc
  wal_test.cc
  bloom_filter_test.cc
  lru_cache_test.cc
  block_test.cc
  table_test.cc
  compression_test.cc
  buffered_file_test.cc
  prefetching_file_test.cc
  builder_test.cc
  version_test.cc
  compaction_test.cc
  iterator_test.cc
  recovery_test.cc
  file_cache_test.cc
  engine_test.cc
  write_batch_test.cc
  engine_files_test.cc
  engine_levels_test.cc
  engine_fault_test.cc
  engine_concurrency_test.cc
  engine_object_test.cc
  engine_diskless_test.cc
  engine_replica_test.cc
  engine_checkpoint_test.cc
  engine_clone_test.cc
  engine_s3_test.cc
)
if(LSM_HAVE_CURL)
  list(APPEND LSM_UNIT_TESTS http_test_server.cc)
endif()

add_executable(lsm_tests ${LSM_UNIT_TESTS})
target_link_libraries(lsm_tests PRIVATE lsm_internal lsm_compile_options GTest::gtest_main)
if(LSM_HAVE_CURL)
  # The libcurl client against a server on 127.0.0.1.
  target_compile_definitions(lsm_tests PRIVATE LSM_TEST_WITH_CURL)
  if(WIN32)
    target_link_libraries(lsm_tests PRIVATE ws2_32)
  endif()
endif()
# PRE_TEST: list the tests when ctest runs, not as a post-build step, so the
# build never executes (possibly sanitizer-instrumented) test binaries.
gtest_discover_tests(lsm_tests DISCOVERY_TIMEOUT 60 DISCOVERY_MODE PRE_TEST)

# The fake S3 service on a TCP port, to run the tests of a real service
# ("s3-remote") without one.
add_executable(lsm_fake_s3_server fake_s3_server.cc fake_s3.cc http_test_server.cc)
target_link_libraries(lsm_fake_s3_server PRIVATE lsm_internal lsm_compile_options)
if(WIN32)
  target_link_libraries(lsm_fake_s3_server PRIVATE ws2_32)
endif()

# The real file system while system calls fail. Its own program: it defines the
# functions of the C library that wrap them.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(lsm_syscall_tests syscall_test.cc)
  target_link_libraries(lsm_syscall_tests PRIVATE
    lsm_internal lsm_compile_options GTest::gtest_main ${CMAKE_DL_LIBS})
  gtest_discover_tests(lsm_syscall_tests DISCOVERY_TIMEOUT 60
                       DISCOVERY_MODE PRE_TEST)
endif()

if(LSM_WITH_RAPIDCHECK)
  FetchContent_Declare(rapidcheck
    GIT_REPOSITORY https://github.com/emil-e/rapidcheck.git
    GIT_TAG        2c3c4365aca21ef4e612768fdc95b1ce8b39a651)
  set(RC_ENABLE_GTEST ON CACHE BOOL "" FORCE)
  set(RC_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
  set(RC_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(rapidcheck)

  add_executable(lsm_property_tests property_test.cc engine_property_test.cc)
  target_link_libraries(lsm_property_tests PRIVATE
    lsm_internal lsm_compile_options rapidcheck rapidcheck_gtest GTest::gtest_main)
  gtest_discover_tests(lsm_property_tests DISCOVERY_TIMEOUT 60
                       DISCOVERY_MODE PRE_TEST)
endif()

if(LSM_WITH_ROCKSDB)
  find_path(ROCKSDB_INCLUDE_DIR rocksdb/db.h REQUIRED)
  find_library(ROCKSDB_LIBRARY rocksdb REQUIRED)
  add_executable(lsm_rocksdb_tests rocksdb_test.cc)
  target_include_directories(lsm_rocksdb_tests SYSTEM PRIVATE ${ROCKSDB_INCLUDE_DIR})
  target_link_libraries(lsm_rocksdb_tests PRIVATE
    lsm_internal lsm_compile_options ${ROCKSDB_LIBRARY} GTest::gtest_main)
  gtest_discover_tests(lsm_rocksdb_tests DISCOVERY_TIMEOUT 60
                       DISCOVERY_MODE PRE_TEST)
endif()
