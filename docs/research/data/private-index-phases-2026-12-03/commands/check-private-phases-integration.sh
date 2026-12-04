#!/usr/bin/env bash
set -euo pipefail
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-phases
build_dir=/home/imike/.local/state/cupidcoin-validation/private-index-phases-development/gcc
evidence_dir="$source_dir/build/development/gcc-integration-02"
test ! -e "$evidence_dir"
mkdir -p "$evidence_dir"
exec > >(tee "$evidence_dir/command-output.log") 2>&1
preserve_results() {
  local result=$?
  for log in LastTest.log LastTestsFailed.log; do
    if test -f "$build_dir/Testing/Temporary/$log"; then cp "$build_dir/Testing/Temporary/$log" "$evidence_dir/$log"; fi
  done
  printf '%s\n' "$result" > "$evidence_dir/exit-code.txt"
}
trap preserve_results EXIT
set -x
date -u '+%Y-%m-%dT%H:%M:%SZ'
cd "$source_dir"
{ rg --files src include tests benchmarks contrib -g '*.cpp' -g '*.hpp' -g '*.h' -g '*.c' -g '*.py'; printf '%s\n' CMakeLists.txt; } \
  | sort | xargs sha256sum > "$evidence_dir/source-sha256.txt"
cmake --build "$build_dir" -j2 --target private_index_phase_integration_tests
ctest --test-dir "$build_dir" --no-tests=error --output-on-failure \
  --output-junit "$evidence_dir/ctest.xml" -R '^private_index_phase_integration$'
python3 -B "$source_dir/build/check-phase-build-identity.py" \
  --build-dir "$build_dir" --output "$evidence_dir/build-identity.json"
sha256sum -c "$evidence_dir/source-sha256.txt" > "$evidence_dir/source-recheck.txt"
date -u '+%Y-%m-%dT%H:%M:%SZ'
