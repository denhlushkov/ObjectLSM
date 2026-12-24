# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# Tools for the real file system and real processes (README, "Testing in a
# real environment"). They use only the public API.
#   lsm_cli        look at and change a database by hand
#   lsm_crashtest  kill a writing process at random moments, check recovery
#   lsm_soak       long random workload on disk, checked against std::map
foreach(tool lsm_cli lsm_crashtest lsm_soak)
  add_executable(${tool} ${tool}.cc)
  target_link_libraries(${tool} PRIVATE lsm lsm_compile_options)
endforeach()

if(LSM_BUILD_TESTS)
  # Short runs on the real file system; real child processes are killed.
  add_test(NAME tools_crash_loop_smoke
           COMMAND lsm_crashtest loop --rounds=8 --min-ms=20 --max-ms=400)
  add_test(NAME tools_soak_smoke COMMAND lsm_soak --ops=20000 --reopen-every=5000)
  add_test(NAME tools_cli
           COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:lsm_cli>
                   -DDIR=${CMAKE_CURRENT_BINARY_DIR}/cli_test
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_test.cmake)
endif()
