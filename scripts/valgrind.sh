#!/usr/bin/env bash
# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0
#
# The Valgrind part of gate G-03 (docs/DESIGN.md 7): runs every test program
# of a Debug build under memcheck, each in JOBS shards at once, and fails when
# a test fails or memcheck reports an error or a leak.
#
#   scripts/valgrind.sh BUILD_DIR
#
# memcheck runs the code 20 to 50 times slower, so the property tests get 10
# cases each and the fuzz targets their seeds and 200 mutations. Set VALGRIND
# to use another valgrind than the one on the PATH.
set -uo pipefail

if [ $# -ne 1 ]; then
  echo "usage: $0 BUILD_DIR" >&2
  exit 2
fi
build=$(cd "$1" && pwd) || exit 2
jobs=${JOBS:-4}
logs="$build/valgrind"
rm -rf "$logs"
mkdir -p "$logs"
memcheck=("${VALGRIND:-valgrind}" --quiet --error-exitcode=99 --leak-check=full
          --errors-for-leak-kinds=definite,possible
          # By turns: else one busy thread may keep the others from running.
          --fair-sched=try
          # The tests kill child processes on purpose.
          --child-silent-after-fork=yes)

failed=0
programs=0
check() {  # check NAME PID
  if ! wait "$2"; then
    failed=1
    echo "FAILED: $1"
    # First why: after a crash, the leaks of what was alive fill the tail.
    grep -nE -A 12 ': Failure$|terminate called|Process terminating' \
      "$logs/$1.log" | head -n 60
    echo "--- the end of the log"
    tail -n 60 "$logs/$1.log"
  else
    echo "ok: $1: $(grep -E '^\[  PASSED|runs' "$logs/$1.log" | tail -n 1)"
  fi
}

export RC_PARAMS="max_success=10"
for bin in "$build"/tests/lsm_tests "$build"/tests/lsm_property_tests \
           "$build"/tests/lsm_syscall_tests; do
  [ -x "$bin" ] || continue
  programs=$((programs + 1))
  name=$(basename "$bin")
  pids=()
  for ((i = 0; i < jobs; ++i)); do
    GTEST_TOTAL_SHARDS=$jobs GTEST_SHARD_INDEX=$i GTEST_BRIEF=1 \
      "${memcheck[@]}" "$bin" > "$logs/$name-$i.log" 2>&1 &
    pids+=($!)
  done
  for ((i = 0; i < jobs; ++i)); do
    check "$name-$i" "${pids[$i]}"
  done
done
for bin in "$build"/fuzz/fuzz_*_standalone; do
  [ -x "$bin" ] || continue
  programs=$((programs + 1))
  name=$(basename "$bin")
  "${memcheck[@]}" "$bin" -runs=200 > "$logs/$name.log" 2>&1 &
  check "$name" $!
done
if [ "$programs" -eq 0 ]; then
  echo "no test programs in $build" >&2
  exit 2
fi
exit "$failed"
