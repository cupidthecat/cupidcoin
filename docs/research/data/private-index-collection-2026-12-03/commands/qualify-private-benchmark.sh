#!/usr/bin/env bash
set -euo pipefail
kind=${1:?compiler required}
revision=${2:?revision required}
[[ "$revision" =~ ^[0-9a-f]{40}$ ]]
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-reclamation
validation_root=/home/imike/.local/state/cupidcoin-validation/private-index-benchmark-${revision:0:12}
build_dir="$validation_root/$kind"
evidence_dir="$source_dir/build/benchmark-validation/$revision/$kind"
archive="$source_dir/build/private-benchmark-${revision:0:12}.tar"
case "$kind" in
  gcc) compiler=g++; configuration=Release; sanitizers=OFF ;;
  clang) compiler=clang++; configuration=Debug; sanitizers=ON ;;
  *) exit 2 ;;
esac
test ! -e "$build_dir"
test ! -e "$evidence_dir"
test -f "$archive"
mkdir -p "$validation_root" "$evidence_dir"
exec > >(tee "$evidence_dir/command-output.log") 2>&1
preserve_results() {
  local result=$?
  if test -f "$build_dir/Testing/Temporary/LastTest.log"; then cp "$build_dir/Testing/Temporary/LastTest.log" "$evidence_dir/"; fi
  if test -f "$build_dir/CMakeCache.txt"; then cp "$build_dir/CMakeCache.txt" "$evidence_dir/"; fi
  printf '%s\n' "$result" > "$evidence_dir/exit-code.txt"
}
trap preserve_results EXIT
set -x
date -u '+%Y-%m-%dT%H:%M:%SZ'
"$compiler" --version
cmake --version
if test ! -e "$validation_root/src"; then
  mkdir "$validation_root/src"
  tar --extract --file="$archive" --directory="$validation_root/src" --no-same-owner
fi
sha256sum "$archive" > "$evidence_dir/archive-sha256.txt"
cd "$validation_root/src"
{ rg --files src include tests benchmarks contrib -g '*.cpp' -g '*.hpp' -g '*.h' -g '*.c' -g '*.py'; printf '%s\n' CMakeLists.txt; } \
  | sort | xargs sha256sum > "$evidence_dir/source-sha256.txt"
printf '%s\n' "$revision" > "$evidence_dir/revision.txt"
sha256sum /mnt/c/Users/imike/cupidcoin/.deps/openssl/lib/libcrypto.a \
  /mnt/c/Users/imike/cupidcoin/build/wallet-passphrase/.deps/sqlite/lib/libsqlite3.a \
  > "$evidence_dir/dependency-sha256.txt"
cmake -S "$validation_root/src" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE="$configuration" -DCMAKE_CXX_COMPILER="$compiler" \
  -DCUPID_SANITIZERS="$sanitizers" -DBUILD_TESTING=ON -DCUPID_QT_WALLET=OFF \
  -DCUPID_BENCHMARKS=ON -DCUPID_CRYPTO_INTEROP=OFF -DCUPID_FUZZING=OFF \
  -DOPENSSL_ROOT_DIR=/mnt/c/Users/imike/cupidcoin/.deps/openssl \
  -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH=/mnt/c/Users/imike/cupidcoin/build/wallet-passphrase/.deps/sqlite
cmake --build "$build_dir" -j2 --target private_index_collection_bench
(
  cd "$build_dir"
  sha256sum libcupid_core.a private_index_collection_bench
) > "$evidence_dir/binary-sha256.txt"
if test "$kind" = clang; then
  export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
  export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
fi
ctest --test-dir "$build_dir" --no-tests=error --output-on-failure --output-junit "$evidence_dir/ctest.xml" \
  -R '^private_index_collection_observer$'
mkdir "$evidence_dir/smoke"
"$build_dir/private_index_collection_bench" vfs-self-check > "$evidence_dir/vfs-self-check.jsonl"
"$build_dir/private_index_collection_bench" record "$evidence_dir/smoke/input-16.bin" 16 > "$evidence_dir/smoke/record.jsonl"
"$build_dir/private_index_collection_bench" replay "$evidence_dir/smoke/input-16.bin" off 4 > "$evidence_dir/smoke/off.jsonl"
"$build_dir/private_index_collection_bench" replay "$evidence_dir/smoke/input-16.bin" collect 4 > "$evidence_dir/smoke/collect.jsonl"
sha256sum -c "$evidence_dir/source-sha256.txt" > "$evidence_dir/source-recheck.txt"
date -u '+%Y-%m-%dT%H:%M:%SZ'
