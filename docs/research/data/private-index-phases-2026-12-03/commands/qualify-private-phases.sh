#!/usr/bin/env bash
set -euo pipefail
kind=${1:?compiler required}
revision=${2:?committed revision required}
[[ "$revision" =~ ^[0-9a-f]{40}$ ]]
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-phases
validation_root=/home/imike/.local/state/cupidcoin-validation/private-index-phases-${revision:0:12}
build_dir="$validation_root/$kind"
evidence_dir="$source_dir/build/qualification/$revision/$kind"
archive="$source_dir/build/private-index-phases-${revision:0:12}.tar"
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
  for log in LastTest.log LastTestsFailed.log CTestCostData.txt; do
    if test -f "$build_dir/Testing/Temporary/$log"; then cp "$build_dir/Testing/Temporary/$log" "$evidence_dir/$log"; fi
  done
  for config in CMakeCache.txt compile_commands.json; do
    if test -f "$build_dir/$config"; then cp "$build_dir/$config" "$evidence_dir/"; fi
  done
  printf '%s\n' "$result" > "$evidence_dir/exit-code.txt"
}
trap preserve_results EXIT
set -x
date -u '+%Y-%m-%dT%H:%M:%SZ'
"$compiler" --version
cmake --version
uname -a
lscpu > "$evidence_dir/cpu.txt"
python3 - "$archive" "$revision" <<'PY'
import sys, tarfile
with tarfile.open(sys.argv[1]) as archive:
    if archive.pax_headers.get('comment') != sys.argv[2]:
        raise SystemExit('Git archive revision differs from the requested qualification')
PY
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
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_SHARED_LIBS=OFF \
  -DCUPID_SANITIZERS="$sanitizers" -DBUILD_TESTING=ON -DCUPID_QT_WALLET=OFF \
  -DCUPID_BENCHMARKS=ON -DCUPID_CRYPTO_INTEROP=OFF -DCUPID_FUZZING=OFF \
  -DOPENSSL_ROOT_DIR=/mnt/c/Users/imike/cupidcoin/.deps/openssl \
  -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH=/mnt/c/Users/imike/cupidcoin/build/wallet-passphrase/.deps/sqlite
cmake --build "$build_dir" -j2 --target \
  cupidcoin cupidcoin-history hd_submission_interrupt_cli block_body_bench \
  consensus_tests node_tests network_tests network_server_tests network_runtime_tests \
  network_relay_tests network_download_tests storage_tests history_archive_tests \
  lazy_undo_tests branch_tests staged_fork_tests persistent_branch_tests persistent_tip_tests \
  root_authority_tests restart_anchor_tests chain_metadata_index_tests owner_coin_index_tests \
  disk_selected_tests staged_sync_tests owner_balance_tests watch_cli_tests wallet_history_tests \
  wallet_history_index_tests local_rpc_tests fee_estimate_tests wallet_economics_tests \
  confirmation_fee_tests mining_tests pending_recovery_tests \
  reorg_tree_tests reorg_workspace_tests reorg_preparation_tests reorg_memory_tests \
  owner_collection_tests metadata_collection_tests private_index_collection_tests \
  local_rpc_collection_tests private_index_collection_bench \
  private_index_collection_phase_bench private_index_phase_tests private_index_phase_integration_tests
ninja -C "$build_dir" -t commands private_index_collection_bench private_index_collection_phase_bench \
  private_index_phase_tests private_index_phase_integration_tests > "$evidence_dir/build-commands.txt"
(
  cd "$build_dir"
  sha256sum cupidcoin libcupid_core.a libcupid_core_phase_timing.a \
    owner_collection_tests metadata_collection_tests private_index_collection_tests \
    local_rpc_collection_tests private_index_collection_bench \
    private_index_collection_phase_bench private_index_phase_tests private_index_phase_integration_tests
) > "$evidence_dir/binary-sha256.txt"
if test "$kind" = clang; then
  export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
  export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
fi
ctest --test-dir "$build_dir" --parallel 2 --no-tests=error --output-on-failure \
  --output-junit "$evidence_dir/ctest.xml" \
  -R '^(consensus|node|network|network_server|network_runtime|network_relay|network_download|storage|history_archive|history_archive_cli|lazy_undo|branch|staged_fork|persistent_branch|persistent_branch_cli|persistent_tip|root_authority|restart_anchor|restart_anchor_cli|chain_metadata_index|owner_coin_index|disk_selected|indexed_metadata_cli|staged_sync|cli|endpoint_cli|owner_balance|watch_cli|wallet_history|wallet_history_index|local_rpc|local_rpc_cli|local_rpc_runtime|fee_estimate|wallet_economics|confirmation_fee|mining|mining_work_cli|pending_recovery|hd_submission_cli|reorg_tree|reorg_workspace|reorg_preparation|reorg_memory|owner_collection|metadata_collection|private_index_collection|local_rpc_collection|private_index_collection_cli|private_index_collection_observer|private_index_collection_phase_observer|private_index_phase|private_index_phase_integration)$'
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
