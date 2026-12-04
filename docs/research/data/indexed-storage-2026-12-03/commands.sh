#!/usr/bin/env bash
# Run from a clean checkout of the source revision recorded below.
# Supply the existing pinned dependency installations as absolute paths.
# Requires Python 3.11 or newer, CMake, Ninja, GCC and Clang on Linux.
set -euo pipefail
: "${CUPID_OPENSSL_PREFIX:?Set the OpenSSL 3.5.10 prefix}"
: "${CUPID_SQLITE_PREFIX:?Set the SQLite 3.54.1 prefix}"

source_revision=54c1806a825b1dfee720cfc791dc0f9e469525a8
recipe_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sha256sum -c "$recipe_dir/source-sha256.txt"
selected_suites='^(consensus|node|network|network_server|network_runtime|network_relay|network_download|storage|history_archive|history_archive_cli|lazy_undo|branch|staged_fork|persistent_branch|persistent_branch_cli|persistent_tip|root_authority|restart_anchor|restart_anchor_cli|chain_metadata_index|owner_coin_index|disk_selected|indexed_metadata_cli|staged_sync|cli|endpoint_cli|owner_balance|watch_cli|wallet_history|wallet_history_index|local_rpc|local_rpc_cli|local_rpc_runtime|fee_estimate|wallet_economics|confirmation_fee|mining|mining_work_cli|pending_recovery|hd_submission_cli)$'
targets=(
    cupidcoin cupidcoin-history hd_submission_interrupt_cli block_body_bench
    consensus_tests node_tests network_tests network_server_tests network_runtime_tests
    network_relay_tests network_download_tests storage_tests history_archive_tests
    lazy_undo_tests branch_tests staged_fork_tests persistent_branch_tests persistent_tip_tests
    root_authority_tests restart_anchor_tests chain_metadata_index_tests owner_coin_index_tests
    disk_selected_tests staged_sync_tests owner_balance_tests watch_cli_tests wallet_history_tests
    wallet_history_index_tests local_rpc_tests fee_estimate_tests wallet_economics_tests
    confirmation_fee_tests mining_tests pending_recovery_tests
)

for build_kind in gcc clang; do
    if [[ "$build_kind" == gcc ]]; then
        compiler=g++; configuration=Release; sanitizers=OFF
    else
        compiler=clang++; configuration=Debug; sanitizers=ON
    fi
    build_dir="build/indexed-qualification-$build_kind"
    test ! -e "$build_dir"
    cmake -S . -B "$build_dir" -G Ninja \
        -DCMAKE_CXX_COMPILER="$compiler" -DCMAKE_BUILD_TYPE="$configuration" \
        -DCUPID_SANITIZERS="$sanitizers" -DCUPID_QT_WALLET=OFF \
        -DCUPID_BENCHMARKS=ON -DCUPID_CRYPTO_INTEROP=OFF -DCUPID_FUZZING=OFF \
        -DOPENSSL_ROOT_DIR="$CUPID_OPENSSL_PREFIX" -DOPENSSL_USE_STATIC_LIBS=TRUE \
        -DCMAKE_PREFIX_PATH="$CUPID_SQLITE_PREFIX"
    cmake --build "$build_dir" -j2 --target "${targets[@]}"
    if [[ "$build_kind" == clang ]]; then
        ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
        UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
            ctest --test-dir "$build_dir" --parallel 2 --output-on-failure \
                --output-junit "$PWD/$build_dir/ctest.xml" -R "$selected_suites"
    else
        ctest --test-dir "$build_dir" --parallel 2 --output-on-failure \
            --output-junit "$PWD/$build_dir/ctest.xml" -R "$selected_suites"
    fi
done

# Run without concurrent builds or tests. This creates disposable regtest data.
# The output must not already exist. OS caches are not evicted.
python3 contrib/measure-restart-anchor.py \
    build/indexed-qualification-gcc/block_body_bench \
    build/indexed-qualification-startup.json \
    --blocks 256 1024 --repeats 3 --spends 8 --grow-state \
    --disk-selected --indexed-metadata --revision "$source_revision"
