#!/usr/bin/env bash
# Supply separate prepared checkouts and the pinned dependency installations.
# This creates disposable regtest databases and replays the retained signed blocks.
# Requires Linux, Bash, Python 3.10+, CMake, Ninja, GCC, Clang, gzip and SHA-256 tools.
set -euo pipefail
: "${CUPID_NEW_SOURCE:?Set an absolute checkout path for 36f7fc96a16eecdc703b688fa34b10f2a93bf866}"
: "${CUPID_TEST_SOURCE:?Set an absolute checkout path for 6df18e4d1b5f4dfefddb4f7130ea7b4fc3646076}"
: "${CUPID_BASELINE_SOURCE:?Set an absolute checkout path for 54c1806a825b1dfee720cfc791dc0f9e469525a8}"
: "${CUPID_OPENSSL_PREFIX:?Set the OpenSSL 3.5.10 prefix with lib/libcrypto.a}"
: "${CUPID_SQLITE_PREFIX:?Set the SQLite 3.54.1 prefix with lib/libsqlite3.a}"
: "${CUPID_REORG_OUTPUT:?Set a new absolute output directory}"
recipe_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
for path in "$CUPID_NEW_SOURCE" "$CUPID_TEST_SOURCE" "$CUPID_BASELINE_SOURCE" \
            "$CUPID_OPENSSL_PREFIX" "$CUPID_SQLITE_PREFIX" "$CUPID_REORG_OUTPUT"; do
    [[ "$path" = /* ]]
done
test ! -e "$CUPID_REORG_OUTPUT"
mkdir "$CUPID_REORG_OUTPUT"
(cd "$CUPID_NEW_SOURCE"; sha256sum -c "$recipe_dir/gcc-source-sha256.txt")
(cd "$CUPID_TEST_SOURCE"; sha256sum -c "$recipe_dir/clang-source-sha256.txt")
(cd "$CUPID_BASELINE_SOURCE"; sha256sum -c "$recipe_dir/../indexed-storage-2026-12-03/source-sha256.txt")
(cd "$recipe_dir"; sha256sum -c compressed-fixtures.sha256)
selected_suites='^(consensus|node|network|network_server|network_runtime|network_relay|network_download|storage|history_archive|history_archive_cli|lazy_undo|branch|staged_fork|persistent_branch|persistent_branch_cli|persistent_tip|root_authority|restart_anchor|restart_anchor_cli|chain_metadata_index|owner_coin_index|disk_selected|indexed_metadata_cli|staged_sync|cli|endpoint_cli|owner_balance|watch_cli|wallet_history|wallet_history_index|local_rpc|local_rpc_cli|local_rpc_runtime|fee_estimate|wallet_economics|confirmation_fee|mining|mining_work_cli|pending_recovery|hd_submission_cli|reorg_tree|reorg_workspace|reorg_preparation|reorg_memory)$'
targets=(
    cupidcoin cupidcoin-history hd_submission_interrupt_cli block_body_bench
    consensus_tests node_tests network_tests network_server_tests network_runtime_tests
    network_relay_tests network_download_tests storage_tests history_archive_tests
    lazy_undo_tests branch_tests staged_fork_tests persistent_branch_tests persistent_tip_tests
    root_authority_tests restart_anchor_tests chain_metadata_index_tests owner_coin_index_tests
    disk_selected_tests staged_sync_tests owner_balance_tests watch_cli_tests wallet_history_tests
    wallet_history_index_tests local_rpc_tests fee_estimate_tests wallet_economics_tests
    confirmation_fee_tests mining_tests pending_recovery_tests
    reorg_tree_tests reorg_workspace_tests reorg_preparation_tests reorg_memory_tests
)
for kind in gcc clang baseline; do
    compiler=g++; configuration=Release; sanitizers=OFF; source_dir="$CUPID_NEW_SOURCE"
    if [[ "$kind" == clang ]]; then
        compiler=clang++; configuration=Debug; sanitizers=ON; source_dir="$CUPID_TEST_SOURCE"
    elif [[ "$kind" == baseline ]]; then
        source_dir="$CUPID_BASELINE_SOURCE"
    fi
    build_dir="$CUPID_REORG_OUTPUT/$kind"
    cmake -S "$source_dir" -B "$build_dir" -G Ninja \
        -DCMAKE_CXX_COMPILER="$compiler" -DCMAKE_BUILD_TYPE="$configuration" \
        -DCUPID_SANITIZERS="$sanitizers" -DCUPID_QT_WALLET=OFF \
        -DCUPID_BENCHMARKS=ON -DCUPID_CRYPTO_INTEROP=OFF -DCUPID_FUZZING=OFF \
        -DOPENSSL_ROOT_DIR="$CUPID_OPENSSL_PREFIX" -DOPENSSL_USE_STATIC_LIBS=TRUE \
        -DCMAKE_PREFIX_PATH="$CUPID_SQLITE_PREFIX"
    if [[ "$kind" == baseline ]]; then
        cmake --build "$build_dir" -j2 --target cupid_core
        continue
    fi
    cmake --build "$build_dir" -j2 --target "${targets[@]}"
    if [[ "$kind" == clang ]]; then
        ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
            ctest --test-dir "$build_dir" --parallel 2 --output-on-failure \
                --output-junit "$build_dir/ctest.xml" -R "$selected_suites"
    else
        ctest --test-dir "$build_dir" --parallel 2 --output-on-failure \
            --output-junit "$build_dir/ctest.xml" -R "$selected_suites"
    fi
done

# The baseline fixture uses the old headers and library together to preserve its ABI.
cmp "$CUPID_NEW_SOURCE/tests/branch_support.hpp" "$CUPID_BASELINE_SOURCE/tests/branch_support.hpp"
cmp "$CUPID_NEW_SOURCE/tests/persistent_tip_support.hpp" "$CUPID_BASELINE_SOURCE/tests/persistent_tip_support.hpp"
g++ -I"$CUPID_BASELINE_SOURCE/include" -I"$CUPID_BASELINE_SOURCE/tests" \
    -isystem "$CUPID_OPENSSL_PREFIX/include" -isystem "$CUPID_SQLITE_PREFIX/include" \
    -O3 -DNDEBUG -std=c++20 -Wall -Wextra -Wpedantic \
    "$CUPID_NEW_SOURCE/tests/reorg_memory_tests.cpp" "$CUPID_REORG_OUTPUT/baseline/libcupid_core.a" \
    "$CUPID_OPENSSL_PREFIX/lib/libcrypto.a" "$CUPID_SQLITE_PREFIX/lib/libsqlite3.a" -ldl \
    -o "$CUPID_REORG_OUTPUT/reorg_memory_old"
mkdir "$CUPID_REORG_OUTPUT/raw" "$CUPID_REORG_OUTPUT/fixtures"
for outputs in 1 8; do
    for depth in 64 512; do
        case_id="depth-$depth-outputs-$outputs"
        fixture="$CUPID_REORG_OUTPUT/fixtures/$case_id.blocks"
        gzip -dc "$recipe_dir/fixtures/$case_id.blocks.gz" > "$fixture"
    done
done
(cd "$CUPID_REORG_OUTPUT"; sha256sum -c "$recipe_dir/fixtures.sha256")
# Run these processes sequentially without a competing build or test.
for outputs in 1 8; do
    for depth in 64 512; do
        case_id="depth-$depth-outputs-$outputs"
        fixture="$CUPID_REORG_OUTPUT/fixtures/$case_id.blocks"
        "$CUPID_REORG_OUTPUT/gcc/reorg_memory_tests" --replay "$fixture" "$depth" "$outputs" \
            > "$CUPID_REORG_OUTPUT/raw/$case_id-new-replay.stdout.txt" \
            2> "$CUPID_REORG_OUTPUT/raw/$case_id-new-replay.stderr.txt"
        set +e
        "$CUPID_REORG_OUTPUT/reorg_memory_old" --replay "$fixture" "$depth" "$outputs" \
            > "$CUPID_REORG_OUTPUT/raw/$case_id-old-replay.stdout.txt" \
            2> "$CUPID_REORG_OUTPUT/raw/$case_id-old-replay.stderr.txt"
        status=$?
        set -e
        printf '%s\n' "$status" > "$CUPID_REORG_OUTPUT/raw/$case_id-old-exit.txt"
    done
done
python3 "$recipe_dir/verify-comparison.py" "$CUPID_REORG_OUTPUT" --replay-only
