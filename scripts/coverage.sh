#!/usr/bin/env bash
# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0
#
# Coverage gate G-01 (docs/DESIGN.md 7): runs the whole ctest suite of a
# build configured with clang and -DLSM_COVERAGE=ON, reports source-based
# line and branch coverage of the core library (src/) with llvm-cov, writes
# an HTML report, and fails when a figure is below the gate.
#
#   scripts/coverage.sh BUILD_DIR [MIN_LINES [MIN_BRANCHES]]
#
# The defaults are the thresholds of G-01. Set LLVM_SUFFIX when the LLVM
# tools carry a version suffix (e.g. LLVM_SUFFIX=-18 for llvm-cov-18); it
# must match the clang that built the tests.
set -euo pipefail

if [ $# -lt 1 ]; then
  echo "usage: $0 BUILD_DIR [MIN_LINES [MIN_BRANCHES]]" >&2
  exit 2
fi
build=$(cd "$1" && pwd)
min_lines=${2:-92}
min_branches=${3:-90}
root=$(cd "$(dirname "$0")/.." && pwd)
profdata="llvm-profdata${LLVM_SUFFIX:-}"
cov="llvm-cov${LLVM_SUFFIX:-}"

# One raw profile per process (%p) and binary (%m).
rm -rf "$build/profiles"
mkdir -p "$build/profiles"
LLVM_PROFILE_FILE="$build/profiles/%p-%m.profraw" \
  ctest --test-dir "$build" --output-on-failure --parallel "${JOBS:-4}"
"$profdata" merge -sparse "$build"/profiles/*.profraw -o "$build/coverage.profdata"

# Every test program that ctest runs.
objects=()
for bin in "$build"/tests/lsm_tests "$build"/tests/lsm_property_tests \
           "$build"/tests/lsm_syscall_tests \
           "$build"/fuzz/fuzz_*_standalone; do
  if [ -x "$bin" ]; then
    objects+=(-object "$bin")
  fi
done
if [ ${#objects[@]} -eq 0 ]; then
  echo "no test programs in $build" >&2
  exit 2
fi
args=(-instr-profile="$build/coverage.profdata" "${objects[@]:1}" "$root/src")

"$cov" report "${args[@]}"
"$cov" show -format=html -show-branches=count -output-dir="$build/coverage-html" \
  "${args[@]}"
"$cov" export -summary-only "${args[@]}" > "$build/coverage.json"

python3 - "$build/coverage.json" "$min_lines" "$min_branches" <<'PY'
import json, sys
totals = json.load(open(sys.argv[1]))["data"][0]["totals"]
min_lines, min_branches = float(sys.argv[2]), float(sys.argv[3])
ok = True
for name, minimum in (("lines", min_lines), ("branches", min_branches)):
    t = totals[name]
    verdict = "ok" if t["percent"] >= minimum else "BELOW THE GATE"
    ok = ok and t["percent"] >= minimum
    print(f"G-01 {name}: {t['percent']:.1f}% ({t['covered']} of {t['count']})"
          f", gate {minimum:.1f}%: {verdict}")
sys.exit(0 if ok else 1)
PY
