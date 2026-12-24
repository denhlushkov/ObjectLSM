# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.21)

project(objectlsm
  VERSION 0.2.0
  DESCRIPTION "Embedded LSM-tree key-value storage engine"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# In a project that takes the library in (FetchContent, add_subdirectory) the
# build type is that project's choice, and it gets the library only: no tests,
# no tools, no install rules, unless it asks for them.
if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
  endif()
endif()

option(LSM_BUILD_TESTS "Build the test suite" ${PROJECT_IS_TOP_LEVEL})
option(LSM_WITH_RAPIDCHECK "Build property-based tests (RapidCheck)" ON)
option(LSM_WITH_ROCKSDB "Compare scans with RocksDB (D-02; needs librocksdb-dev)" OFF)
option(LSM_BUILD_FUZZERS "Build the fuzz targets with their standalone driver"
  ${PROJECT_IS_TOP_LEVEL})
option(LSM_LIBFUZZER "Also build libFuzzer binaries of the fuzz targets (clang)" OFF)
option(LSM_BUILD_BENCHMARKS "Build the benchmark program (B-01..B-04)"
  ${PROJECT_IS_TOP_LEVEL})
option(LSM_BUILD_TOOLS "Build lsm_cli, lsm_crashtest and lsm_soak"
  ${PROJECT_IS_TOP_LEVEL})
option(LSM_INSTALL "Install the library and its CMake package"
  ${PROJECT_IS_TOP_LEVEL})
option(LSM_COVERAGE "Instrument for coverage (llvm-cov with clang, gcov with gcc)" OFF)
option(LSM_MULL "Mutation testing of the core library with Mull (clang)" OFF)
set(LSM_MULL_PLUGIN "" CACHE FILEPATH
  "Mull IR frontend plugin, e.g. /usr/lib/mull-ir-frontend-17")
option(LSM_WERROR "Treat compiler warnings as errors" OFF)
set(LSM_WITH_CURL "AUTO" CACHE STRING
  "HTTP client of the S3 store on libcurl: AUTO (if found), ON or OFF")
set_property(CACHE LSM_WITH_CURL PROPERTY STRINGS AUTO ON OFF)
set(LSM_WITH_LZ4 "AUTO" CACHE STRING
  "LZ4 compression of table blocks: AUTO (if found), ON or OFF")
set_property(CACHE LSM_WITH_LZ4 PROPERTY STRINGS AUTO ON OFF)
set(LSM_WITH_ZSTD "AUTO" CACHE STRING
  "zstd compression of table blocks: AUTO (if found), ON or OFF")
set_property(CACHE LSM_WITH_ZSTD PROPERTY STRINGS AUTO ON OFF)
set(LSM_SANITIZE "" CACHE STRING
  "Comma separated list of sanitizers (e.g. address,undefined or thread)")

# ---------------------------------------------------------------------------
# Compiler flags
# ---------------------------------------------------------------------------
add_library(lsm_compile_options INTERFACE)
if(MSVC)
  target_compile_options(lsm_compile_options INTERFACE /W4 /permissive-)
  if(LSM_WERROR)
    target_compile_options(lsm_compile_options INTERFACE /WX)
  endif()
else()
  target_compile_options(lsm_compile_options INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor)
  if(LSM_WERROR)
    target_compile_options(lsm_compile_options INTERFACE -Werror)
  endif()
  if(LSM_SANITIZE)
    target_compile_options(lsm_compile_options INTERFACE
      -fsanitize=${LSM_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    target_link_options(lsm_compile_options INTERFACE -fsanitize=${LSM_SANITIZE})
  endif()
  if(LSM_LIBFUZZER)
    # Coverage feedback for libFuzzer from every object, not only the
    # fuzz target itself (fuzz/CMakeLists.txt links with -fsanitize=fuzzer).
    target_compile_options(lsm_compile_options INTERFACE -fsanitize=fuzzer-no-link)
  endif()
  if(LSM_COVERAGE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Source-based coverage for llvm-cov (scripts/coverage.sh, gate G-01).
    target_compile_options(lsm_compile_options INTERFACE
      -fprofile-instr-generate -fcoverage-mapping -O0 -g)
    target_link_options(lsm_compile_options INTERFACE -fprofile-instr-generate)
  elseif(LSM_COVERAGE)
    # gcov/lcov. Atomic counters: the engine and its tests are multi-threaded.
    target_compile_options(lsm_compile_options INTERFACE
      --coverage -fprofile-update=atomic -O0 -g)
    target_link_options(lsm_compile_options INTERFACE --coverage)
  endif()
endif()

if(MINGW)
  # Link libstdc++/libgcc/winpthread statically so executables run without
  # the MinGW runtime DLLs on PATH.
  add_link_options(-static)
endif()

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Core library
# ---------------------------------------------------------------------------
add_library(lsm STATIC
  src/util/arena.cc
  src/util/coding.cc
  src/util/comparator.cc
  src/util/crc32.cc
  src/util/hash.cc
  src/util/md5.cc
  src/util/iterator.cc
  src/util/status.cc
  src/util/sha256.cc
  src/env/env.cc
  src/env/env_std.cc
  src/env/mem_env.cc
  src/objstore/object_store.cc
  src/objstore/mem_object_store.cc
  src/objstore/local_object_store.cc
  src/objstore/cached_object_store.cc
  src/objstore/http.cc
  src/objstore/s3_signer.cc
  src/objstore/s3_xml.cc
  src/objstore/s3_object_store.cc
  src/format/dbformat.cc
  src/db/filename.cc
  src/db/object_log.cc
  src/db/builder.cc
  src/db/version_edit.cc
  src/db/version_set.cc
  src/db/level_iterator.cc
  src/db/recovery.cc
  src/db/db_iter.cc
  src/db/db_impl.cc
  src/db/db_replica.cc
  src/db/db_checkpoint.cc
  src/db/checkpoint.cc
  src/db/clone.cc
  src/db/write_batch.cc
  src/db/table_store.cc
  src/compaction/merging_iterator.cc
  src/compaction/compaction.cc
  src/memtable/memtable.cc
  src/wal/log_format.cc
  src/wal/log_writer.cc
  src/wal/log_reader.cc
  src/filter/bloom_filter.cc
  src/cache/lru_cache.cc
  src/cache/file_cache.cc
  src/sstable/compression.cc
  src/sstable/format.cc
  src/sstable/block_builder.cc
  src/sstable/block.cc
  src/sstable/table_builder.cc
  src/sstable/table.cc
  src/sstable/buffered_file.cc
  src/sstable/prefetching_file.cc
)
# The name to link with, the same in a build tree and after find_package.
add_library(objectlsm::lsm ALIAS lsm)
target_compile_features(lsm PUBLIC cxx_std_20)
target_include_directories(lsm
  PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
          $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lsm
  PUBLIC  Threads::Threads
  PRIVATE $<BUILD_INTERFACE:lsm_compile_options>)

# The libcurl client of the S3 store (lsm/http.h). Without it the S3 store
# still builds, and takes an HttpClient of the application.
set(LSM_HAVE_CURL OFF)
if(NOT LSM_WITH_CURL STREQUAL "OFF")
  if(LSM_WITH_CURL STREQUAL "ON")
    find_package(CURL REQUIRED)
  else()
    find_package(CURL QUIET)
  endif()
  if(CURL_FOUND)
    target_sources(lsm PRIVATE src/objstore/curl_http_client.cc)
    target_link_libraries(lsm PRIVATE CURL::libcurl)
    target_compile_definitions(lsm PRIVATE LSM_WITH_CURL)
    set(LSM_HAVE_CURL ON)
    message(STATUS "ObjectLSM: S3 over libcurl ${CURL_VERSION_STRING}")
  else()
    message(STATUS "ObjectLSM: no libcurl; the S3 store needs an HttpClient")
  endif()
endif()

# The codecs of table blocks (lsm/compression.h). Without one the library
# still builds; Open refuses to write with it, and to read its blocks.
list(PREPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
foreach(codec Lz4 Zstd)
  string(TOUPPER ${codec} CODEC)
  set(LSM_HAVE_${CODEC} OFF)
  if(NOT LSM_WITH_${CODEC} STREQUAL "OFF")
    if(LSM_WITH_${CODEC} STREQUAL "ON")
      find_package(ObjectLSM${codec} REQUIRED)
    else()
      find_package(ObjectLSM${codec} QUIET)
    endif()
    if(ObjectLSM${codec}_FOUND)
      target_link_libraries(lsm PRIVATE ObjectLSM::${codec})
      target_compile_definitions(lsm PRIVATE LSM_WITH_${CODEC})
      set(LSM_HAVE_${CODEC} ON)
    endif()
  endif()
  message(STATUS "ObjectLSM: ${codec} compression: ${LSM_HAVE_${CODEC}}")
endforeach()
list(POP_FRONT CMAKE_MODULE_PATH)

if(LSM_MULL)
  # Mutants are taken from the core sources only (mull.yml excludes tests,
  # fuzz targets, benchmarks and tools). Inline functions and templates of
  # the core headers are compiled into the test programs as well, and the
  # linker keeps one copy of each, so every program gets the plugin: else
  # the tests could run an unmutated copy. mull-runner then runs a test
  # binary once per mutant.
  if(NOT LSM_MULL_PLUGIN)
    message(FATAL_ERROR "LSM_MULL needs LSM_MULL_PLUGIN (the Mull IR frontend)")
  endif()
  target_compile_options(lsm_compile_options INTERFACE
    -fpass-plugin=${LSM_MULL_PLUGIN} -g -grecord-command-line -O0)
endif()

# Internal headers are needed by white-box tests.
add_library(lsm_internal INTERFACE)
target_include_directories(lsm_internal INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lsm_internal INTERFACE lsm)

# ---------------------------------------------------------------------------
# Installation: find_package(objectlsm) gives the target objectlsm::lsm
# ---------------------------------------------------------------------------
if(LSM_INSTALL)
  include(CMakePackageConfigHelpers)
  # A component of its own: "cmake --install" without one also installs what
  # the projects fetched for the tests install (RapidCheck does).
  set(LSM_PACKAGE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/objectlsm)

  install(TARGETS lsm EXPORT objectlsmTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT objectlsm)
  install(DIRECTORY include/lsm DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    COMPONENT objectlsm)
  install(FILES LICENSE NOTICE
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/objectlsm COMPONENT objectlsm)

  install(EXPORT objectlsmTargets NAMESPACE objectlsm::
    DESTINATION ${LSM_PACKAGE_DIR} COMPONENT objectlsm)
  configure_package_config_file(cmake/objectlsmConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/objectlsmConfig.cmake
    INSTALL_DESTINATION ${LSM_PACKAGE_DIR}
    NO_SET_AND_CHECK_MACRO)
  # Before 1.0 a minor version may change the API.
  write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/objectlsmConfigVersion.cmake
    COMPATIBILITY SameMinorVersion)
  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/objectlsmConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/objectlsmConfigVersion.cmake
    cmake/FindObjectLSMLz4.cmake
    cmake/FindObjectLSMZstd.cmake
    DESTINATION ${LSM_PACKAGE_DIR} COMPONENT objectlsm)
endif()

# ---------------------------------------------------------------------------
# Tests, fuzz targets and benchmarks
# ---------------------------------------------------------------------------
if(LSM_BUILD_TESTS OR LSM_BUILD_FUZZERS)
  enable_testing()
endif()
if(LSM_BUILD_TESTS)
  add_subdirectory(tests)
endif()
if(LSM_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()
if(LSM_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()
if(LSM_BUILD_TOOLS)
  add_subdirectory(tools)
endif()
