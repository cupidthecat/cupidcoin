#!/usr/bin/env bash
set -euo pipefail
label=${1:?development label required}
[[ "$label" =~ ^[a-zA-Z0-9_-]+$ ]]
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-phases
build_dir=/home/imike/.local/state/cupidcoin-validation/private-index-phases-development/gcc
evidence_dir="$source_dir/build/development/$label"
test ! -e "$evidence_dir"
mkdir -p "$evidence_dir"
exec > >(tee "$evidence_dir/command-output.log") 2>&1
preserve_results() {
  local result=$?
  for log in LastTest.log LastTestsFailed.log; do
    if test -f "$build_dir/Testing/Temporary/$log"; then cp "$build_dir/Testing/Temporary/$log" "$evidence_dir/$log"; fi
  done
  if test -f "$build_dir/CMakeCache.txt"; then cp "$build_dir/CMakeCache.txt" "$evidence_dir/"; fi
  printf '%s\n' "$result" > "$evidence_dir/exit-code.txt"
}
trap preserve_results EXIT
set -x
date -u '+%Y-%m-%dT%H:%M:%SZ'
cd "$source_dir"
{ rg --files src include tests benchmarks contrib -g '*.cpp' -g '*.hpp' -g '*.h' -g '*.c' -g '*.py'; printf '%s\n' CMakeLists.txt; } \
  | sort | xargs sha256sum > "$evidence_dir/source-sha256.txt"
cmake -S "$source_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_SHARED_LIBS=OFF \
  -DCUPID_SANITIZERS=OFF -DBUILD_TESTING=ON -DCUPID_QT_WALLET=OFF \
  -DCUPID_BENCHMARKS=ON -DCUPID_CRYPTO_INTEROP=OFF -DCUPID_FUZZING=OFF \
  -DOPENSSL_ROOT_DIR=/mnt/c/Users/imike/cupidcoin/.deps/openssl \
  -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH=/mnt/c/Users/imike/cupidcoin/build/wallet-passphrase/.deps/sqlite
cmake --build "$build_dir" -j2 --target \
  private_index_collection_bench private_index_collection_phase_bench \
  private_index_phase_tests private_index_phase_integration_tests \
  owner_collection_tests metadata_collection_tests private_index_collection_tests
ctest --test-dir "$build_dir" --parallel 2 --no-tests=error --output-on-failure \
  --output-junit "$evidence_dir/ctest.xml" \
  -R '^(owner_collection|metadata_collection|private_index_collection|private_index_collection_observer|private_index_collection_phase_observer|private_index_phase|private_index_phase_integration)$'
mkdir "$evidence_dir/smoke"
"$build_dir/private_index_collection_bench" record "$evidence_dir/smoke/input-16.bin" 16 > "$evidence_dir/smoke/record.jsonl"
for variant in control phases; do
  executable="$build_dir/private_index_collection_bench"
  if test "$variant" = phases; then executable="$build_dir/private_index_collection_phase_bench"; fi
  for mode in off collect; do
    "$executable" replay "$evidence_dir/smoke/input-16.bin" "$mode" 4 > "$evidence_dir/smoke/$variant-$mode.jsonl"
  done
done
sha256sum -c "$evidence_dir/source-sha256.txt" > "$evidence_dir/source-recheck.txt"
date -u '+%Y-%m-%dT%H:%M:%SZ'
