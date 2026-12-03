// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../tests/branch_support.hpp"
#include "block_body_alloc.hpp"
#include <cstdio>

namespace {
using namespace branch_test;

struct Reads {
    std::size_t coins = 0;
    std::size_t history = 0;
    static int count(unsigned, void* context, void* statement, void*) noexcept {
        const char* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        auto& reads = *static_cast<Reads*>(context);
        const std::string_view text(sql);
        if (text == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") ++reads.coins;
        if (text == "SELECT id FROM transaction_ids WHERE id=?1") ++reads.history;
        return 0;
    }
};

void measure(StoredChain& stored, sqlite3* connection, const Block& block,
             const char* mode, unsigned branch, unsigned step, bool winner) {
    Reads reads;
    require(sqlite3_trace_v2(connection, SQLITE_TRACE_STMT, Reads::count, &reads) == SQLITE_OK,
            "install benchmark trace");
    block_body_alloc::reset_peaks();
    const auto before = block_body_alloc::snapshot().front();
    ChainChange change;
    try {
        change = stored.add(block);
    } catch (...) {
        sqlite3_trace_v2(connection, 0, nullptr, nullptr);
        throw;
    }
    const auto after = block_body_alloc::snapshot().front();
    sqlite3_trace_v2(connection, 0, nullptr, nullptr);
    require(change.added && change.tip_changed == winner, "benchmark selection is consistent");
    std::printf("%s,%u,%u,%zu,%zu,%llu,%llu,%llu,%llu\n", mode, branch, step,
                reads.coins, reads.history, static_cast<unsigned long long>(before.live_bytes),
                static_cast<unsigned long long>(after.live_bytes), static_cast<unsigned long long>(after.peak_bytes),
                static_cast<unsigned long long>(after.allocation_calls - before.allocation_calls));
}

void run(const std::filesystem::path& base, const char* mode, bool churn) {
    ConnectionCapture capture;
    StoredChain stored(base / mode);
    Hash owner{};
    owner.front() = 1;
    constexpr unsigned depth = 20;
    const std::vector<Amount> outputs(128, 1);
    stored.add(candidate(stored.chain.tip_header(), owner, 0));
    std::array<BlockHeader, 2> branches{stored.chain.tip_header(), stored.chain.tip_header()};
    for (unsigned i = 0; i < depth; ++i)
        stored.add(candidate(stored.chain.tip_header(), owner, 1, {}, 0, outputs));
    for (unsigned step = 1; step <= depth; ++step) {
        for (unsigned branch = 0; branch < (churn ? 2U : 1U); ++branch) {
            const auto block = candidate(branches[branch], owner, 2 + branch, {}, 0, outputs);
            measure(stored, capture.get(), block, mode, branch, step, false);
            branches[branch] = block.header;
        }
    }
    const auto winner = candidate(branches.front(), owner, 2);
    measure(stored, capture.get(), winner, mode, 0, depth + 1, true);
}
} // namespace

int main() {
    try {
        cupid::require_crypto();
        branch_test::TemporaryDirectory temporary;
        std::puts("mode,branch,step,coin_reads,history_reads,live_before,live_after,peak_live,allocations");
        run(temporary.path, "adjacent", false);
        run(temporary.path, "churn", true);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "fork overlay benchmark: %s\n", error.what());
        return 1;
    }
}
