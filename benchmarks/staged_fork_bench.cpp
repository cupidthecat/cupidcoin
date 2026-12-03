// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "block_body_alloc.hpp"
#include "../tests/branch_support.hpp"
#include <chrono>
#include <iostream>

namespace {
using namespace branch_test;
using Clock = std::chrono::steady_clock;

struct Reads {
    std::uint64_t coins = 0, history = 0, commits = 0, inserts = 0, undo = 0, tree = 0;
    static int trace(unsigned, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<Reads*>(context);
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        const std::string_view query(sql);
        if (query == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") ++self.coins;
        if (query == "SELECT id FROM transaction_ids WHERE id=?1") ++self.history;
        if (query == "SELECT work,undo,state_hash FROM blocks WHERE id=?1") ++self.undo;
        if (query == "SELECT node FROM branch_nodes WHERE hash=?1") ++self.tree;
        if (query == "COMMIT") ++self.commits;
        if (query.starts_with("INSERT INTO blocks(")) ++self.inserts;
        return 0;
    }
};

struct Workload {
    std::string_view name;
    unsigned depth, side_depth, branches, run, outputs;
};

void run(const std::filesystem::path& directory, const Workload& load,
         bool staged, const Hash& owner, ChainstateMode mode) {
    ConnectionCapture capture;
    StoredChain stored(directory, mode);
    Chain reference(params);
    const auto genesis = stored.chain.tip_header();
    const std::vector<Amount> amounts(load.outputs, 1);
    for (unsigned i = 0; i < load.depth; ++i) {
        const auto block = candidate(stored.chain.tip_header(), owner, 1, {}, 0, amounts);
        stored.add(block);
        reference.add(block, now);
    }
    const auto selected = stored.chain.tip();
    std::vector<BlockHeader> parents(load.branches, genesis);
    std::vector<Block> candidates;
    for (unsigned first = 0; first < load.side_depth; first += load.run) {
        for (unsigned branch = 0; branch < load.branches; ++branch) {
            for (unsigned i = first; i < std::min(first + load.run, load.side_depth); ++i) {
                auto block = candidate(parents[branch], owner, 2 + branch, {}, 0, amounts);
                parents[branch] = block.header;
                require(!reference.add(block, now).tip_changed, "fixture has only losing or tied candidates");
                candidates.push_back(std::move(block));
            }
        }
    }

    Reads reads;
    require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, Reads::trace, &reads) == SQLITE_OK,
            "install lookup trace");
    const auto baseline = block_body_alloc::snapshot()[0];
    block_body_alloc::reset_peaks();
    std::uint64_t peak_transient = 0, peak_increment = 0, max_reads = 0, max_us = 0;
    unsigned accepted_batches = 0, declined_batches = 0, calls = 0;
    const auto start = Clock::now();
    for (std::size_t offset = 0; offset < candidates.size();) {
        std::size_t count = 1;
        if (staged) {
            while (count < MAX_STAGED_FORK_BLOCKS && count < candidates.size() - offset &&
                   candidates[offset + count].header.previous == id(candidates[offset + count - 1]))
                ++count;
        }
        const auto before = block_body_alloc::snapshot()[0];
        block_body_alloc::reset_peaks();
        const auto prior_reads = reads.coins + reads.history + reads.tree;
        const auto begin = Clock::now();
        if (count > 1) {
            const auto accepted = stored.storage.accept_losing_batch(stored.chain,
                std::span(candidates).subspan(offset, count), now);
            if (accepted == 0) {
                ++declined_batches;
                count = 1;
                require(stored.add(candidates[offset]).added, "ordinary fallback accepts candidate");
            } else {
                require(accepted == count, "entire staged batch accepted");
                ++accepted_batches;
            }
        } else require(stored.add(candidates[offset]).added, "ordinary import accepts candidate");
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
        const auto after = block_body_alloc::snapshot()[0];
        max_us = std::max(max_us, static_cast<std::uint64_t>(elapsed));
        max_reads = std::max(max_reads, reads.coins + reads.history + reads.tree - prior_reads);
        peak_transient = std::max(peak_transient, after.peak_bytes - after.live_bytes);
        if (after.peak_bytes >= before.live_bytes)
            peak_increment = std::max(peak_increment, after.peak_bytes - before.live_bytes);
        require_closed(capture.get());
        offset += count;
        ++calls;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    const auto after = block_body_alloc::snapshot()[0];
    sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
    require(stored.chain.tip() == selected && stored.chain.ledger() == reference.ledger() &&
            stored.chain.arrival_order() == reference.arrival_order() &&
            reads.inserts == candidates.size(), "benchmark preserves ordinary selected ledger and every arrival");
    for (const auto& block : candidates)
        require(*stored.chain.delta(id(block)) == *reference.delta(id(block)),
                "benchmark preserves ordinary undo");
    std::cout << load.name << ',' << (staged ? "staged" : "single") << ',' << candidates.size() << ','
              << calls << ',' << accepted_batches << ',' << declined_batches << ',' << reads.coins << ','
              << reads.history << ',' << reads.commits << ',' << max_reads << ','
              << (after.allocation_calls - baseline.allocation_calls) << ','
              << static_cast<std::int64_t>(after.live_bytes) - static_cast<std::int64_t>(baseline.live_bytes) << ','
              << peak_increment << ',' << peak_transient << ',' << elapsed << ',' << max_us << ','
              << reads.undo << ',' << (mode == ChainstateMode::persistent_branches ? 3 : 2) << ','
              << reads.tree << '\n';
    if (load.side_depth == load.depth) {
        const auto winner = candidate(parents.front(), owner, 2, {}, 0, amounts);
        require(stored.add(winner).tip_changed && reference.add(winner, now).tip_changed &&
                stored.chain.ledger() == reference.ledger() && stored.chain.tip() == reference.tip(),
                "ordinary winner follows workload");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        const bool authenticated = argc == 2 && std::string_view(argv[1]) == "--authenticated";
        if (argc != 1 && !authenticated) throw Error("usage: staged_fork_bench [--authenticated]");
        const auto mode = authenticated ? ChainstateMode::persistent_branches : ChainstateMode::normal;
        require_crypto();
        TemporaryDirectory temporary;
        const auto owner = KeyPair::generate().owner();
        const std::array workloads{
            Workload{"adjacent", 32, 32, 1, 32, 128},
            Workload{"burst-churn", 32, 32, 2, 8, 128},
            Workload{"alternating", 32, 32, 2, 1, 128},
            Workload{"budget-fallback", 127, 2, 1, 2, 128}
        };
        std::cout << "workload,mode,blocks,calls,accepted_batches,declined_batches,coin_reads,history_reads,"
                     "commits,max_reads_per_call,allocation_calls,retained_bytes,max_increment_bytes,"
                     "max_transient_bytes,elapsed_us,max_call_us,undo_reads,schema,branch_node_reads\n";
        for (const auto& load : workloads)
            for (const auto staged : {false, true})
                run(temporary.path / (std::string(load.name) + (staged ? "-staged" : "-single")),
                    load, staged, owner, mode);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
