# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# Uses the library as other projects do: builds and runs examples/consumer
# with this source tree through FetchContent, then with an installed copy
# through find_package. Fails if the library brings its tests, tools or
# install rules along, or chooses the build type of the project.
#
#   cmake [-DPART=fetch|find] [-DGENERATOR=Ninja] [-DWORK_DIR=<dir>] \
#         [-DARGS=<cmake options>] -P scripts/consumer_test.cmake
#
# The two parts share nothing and may run at the same time; without PART, one
# runs after the other. CMAKE_BUILD_PARALLEL_LEVEL limits the jobs of each.
cmake_minimum_required(VERSION 3.21)

get_filename_component(SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT WORK_DIR)
  set(WORK_DIR ${SOURCE_DIR}/build-consumer)
endif()
get_filename_component(WORK_DIR "${WORK_DIR}" ABSOLUTE)
set(CONFIGURE ${CMAKE_COMMAND})
if(GENERATOR)
  list(APPEND CONFIGURE -G ${GENERATOR})
endif()
list(APPEND CONFIGURE ${ARGS})

function(run)
  execute_process(COMMAND ${ARGV} COMMAND_ERROR_IS_FATAL ANY)
endfunction()

# Runs the program of a build tree, wherever the generator put it.
function(run_consumer build_dir)
  file(GLOB_RECURSE programs
    ${build_dir}/consumer ${build_dir}/consumer.exe)
  list(LENGTH programs count)
  if(NOT count EQUAL 1)
    message(FATAL_ERROR "${build_dir}: expected one program, got '${programs}'")
  endif()
  run(${programs})
endfunction()

if(PART AND NOT PART MATCHES "^(fetch|find)$")
  message(FATAL_ERROR "PART is fetch or find, not '${PART}'")
endif()

if(NOT PART OR PART STREQUAL "fetch")
message(STATUS "FetchContent")
file(REMOVE_RECURSE ${WORK_DIR}/fetch)
run(${CONFIGURE} -S ${SOURCE_DIR}/examples/consumer -B ${WORK_DIR}/fetch
  -DFETCHCONTENT_SOURCE_DIR_OBJECTLSM=${SOURCE_DIR})
run(${CMAKE_COMMAND} --build ${WORK_DIR}/fetch)
run_consumer(${WORK_DIR}/fetch)
load_cache(${WORK_DIR}/fetch READ_WITH_PREFIX consumer_
  CMAKE_BUILD_TYPE LSM_BUILD_TESTS LSM_BUILD_FUZZERS LSM_BUILD_BENCHMARKS
  LSM_BUILD_TOOLS LSM_INSTALL)
if(NOT ARGS MATCHES "CMAKE_BUILD_TYPE" AND consumer_CMAKE_BUILD_TYPE)
  message(FATAL_ERROR "the library set CMAKE_BUILD_TYPE to "
    "'${consumer_CMAKE_BUILD_TYPE}'")
endif()
foreach(option LSM_BUILD_TESTS LSM_BUILD_FUZZERS LSM_BUILD_BENCHMARKS
               LSM_BUILD_TOOLS LSM_INSTALL)
  if(consumer_${option})
    message(FATAL_ERROR "${option} is on in a project that uses the library")
  endif()
endforeach()
if(EXISTS ${WORK_DIR}/fetch/_deps/googletest-src)
  message(FATAL_ERROR "the library fetched GoogleTest")
endif()

message(STATUS "FetchContent works")
endif()

if(NOT PART OR PART STREQUAL "find")
message(STATUS "find_package")
file(REMOVE_RECURSE ${WORK_DIR}/lib ${WORK_DIR}/prefix ${WORK_DIR}/find)
run(${CONFIGURE} -S ${SOURCE_DIR} -B ${WORK_DIR}/lib
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_INSTALL_PREFIX=${WORK_DIR}/prefix
  -DLSM_BUILD_TESTS=OFF -DLSM_BUILD_FUZZERS=OFF -DLSM_BUILD_BENCHMARKS=OFF
  -DLSM_BUILD_TOOLS=OFF)
run(${CMAKE_COMMAND} --build ${WORK_DIR}/lib --config Debug)
run(${CMAKE_COMMAND} --install ${WORK_DIR}/lib --config Debug
  --component objectlsm)
# The package must not need the tree it was built in.
file(REMOVE_RECURSE ${WORK_DIR}/lib)
run(${CONFIGURE} -S ${SOURCE_DIR}/examples/consumer -B ${WORK_DIR}/find
  -DUSE_INSTALLED=ON -DCMAKE_PREFIX_PATH=${WORK_DIR}/prefix
  -DCMAKE_BUILD_TYPE=Debug)
run(${CMAKE_COMMAND} --build ${WORK_DIR}/find --config Debug)
run_consumer(${WORK_DIR}/find)
message(STATUS "find_package works")
endif()
