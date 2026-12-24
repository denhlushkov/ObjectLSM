# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# Fuzz targets (design doc 6.2, L4: F-01 and F-02). Each target is built as
#  * fuzz_<name>_standalone: a driver that runs the target on its seed
#    inputs and on deterministic random mutations of them. It builds with
#    any compiler, and ctest runs it (fuzz_<name>_smoke);
#  * fuzz_<name>: a libFuzzer binary, with LSM_LIBFUZZER=ON (clang only).
#    Start it on the seed corpus:
#      build/fuzz/fuzz_table_standalone --write-seeds=corpus/table
#      build/fuzz/fuzz_table -max_total_time=3600 corpus/table

set(LSM_FUZZ_TARGETS wal_reader block table version_edit recovery s3_xml)

# Mutations per ctest run (recovery opens an engine per input: fewer).
set(LSM_FUZZ_RUNS_wal_reader 20000)
set(LSM_FUZZ_RUNS_block 20000)
set(LSM_FUZZ_RUNS_table 10000)
set(LSM_FUZZ_RUNS_version_edit 20000)
set(LSM_FUZZ_RUNS_recovery 1500)
set(LSM_FUZZ_RUNS_s3_xml 100000)

foreach(name ${LSM_FUZZ_TARGETS})
  add_executable(fuzz_${name}_standalone ${name}_fuzzer.cc standalone_main.cc)
  target_link_libraries(fuzz_${name}_standalone PRIVATE lsm_internal lsm_compile_options)
  add_test(NAME fuzz_${name}_smoke
           COMMAND fuzz_${name}_standalone -runs=${LSM_FUZZ_RUNS_${name}})

  if(LSM_LIBFUZZER)
    add_executable(fuzz_${name} ${name}_fuzzer.cc)
    target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
    target_link_libraries(fuzz_${name} PRIVATE lsm_internal lsm_compile_options)
  endif()
endforeach()
