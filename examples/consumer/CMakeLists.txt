# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# A project that uses ObjectLSM. It takes the library in one of two ways:
#
#   cmake -S . -B build                          downloads and builds it
#   cmake -S . -B build -DUSE_INSTALLED=ON \
#         -DCMAKE_PREFIX_PATH=<install prefix>   uses an installed one
#
# scripts/consumer_test.cmake builds and runs it both ways.
cmake_minimum_required(VERSION 3.21)
project(objectlsm_consumer LANGUAGES CXX)

option(USE_INSTALLED "Find an installed ObjectLSM instead of downloading it" OFF)

if(USE_INSTALLED)
  find_package(objectlsm 0.2 REQUIRED)
else()
  include(FetchContent)
  FetchContent_Declare(objectlsm
    GIT_REPOSITORY https://github.com/denhlushkov/lsm-hdv.git
    GIT_TAG        main)  # name a tag or a commit in a real project
  FetchContent_MakeAvailable(objectlsm)
endif()

add_executable(consumer main.cc)
target_link_libraries(consumer PRIVATE objectlsm::lsm)
