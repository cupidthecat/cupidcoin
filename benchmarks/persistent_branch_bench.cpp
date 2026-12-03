// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "block_body_alloc.hpp"
#include "../tests/branch_support.hpp"
#include <chrono>
#include <iostream>

namespace {
using namespace branch_test;
using Clock = std::chrono::steady_clock;

struct Reads {
    std::uint64_t selected = 0, nodes = 0, roots = 0, undo = 0, node_inserts = 0;
    static int trace(unsigned, void* opaque, void* statement, void*) noexcept {
        auto& self = *static_cast<Reads*>(opaque);
        const auto* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!text) return 0;
        const std::string_view sql(text);
        if (sql == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1" ||
            sql == "SELECT id FROM transaction_ids WHERE id=?1") ++self.selected;
        else if (sql == "SELECT node FROM branch_nodes WHERE hash=?1") ++self.nodes;
        else if (sql == "SELECT root FROM branch_roots WHERE block_id=?1") ++self.roots;
        else if (sql == "SELECT work,undo,state_hash FROM blocks WHERE id=?1") ++self.undo;
        else if (sql.starts_with("INSERT INTO branch_nodes(")) ++self.node_inserts;
        return 0;
    }
    std::uint64_t total() const { return selected + nodes + roots + undo; }
};

struct Fixture {
    unsigned depth, branches, outputs;
};

void run(const std::filesystem::path& path, const Fixture& fixture, bool persistent, const Hash& owner) {
    const auto mode = persistent ? ChainstateMode::persistent_branches : ChainstateMode::normal;
    std::vector<BlockHeader> parents(fixture.branches, genesis_block(params).header);
    std::vector<Ledger> expected(fixture.branches);
    const std::vector<Amount> amounts(fixture.outputs, 1);
    Hash selected{};
    Reads reads;
    std::uint64_t max_reads = 0, peak_transient = 0, allocation_calls = 0;
    std::uint64_t db_bytes = 0, node_rows = 0, node_bytes = 0;
    std::int64_t import_us = 0, restart_us = 0;
    {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(path, chain.tip(), params.network);
        Chainstate storage(path, params);
        storage.load(chain, log, mode);
        for (unsigned i = 0; i < fixture.depth; ++i)
            storage.accept_block(chain, candidate(chain.tip_header(), owner, 1, {}, 0, amounts), now);
        selected = chain.tip();
        const auto selected_ledger = chain.ledger();
        require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, Reads::trace, &reads) == SQLITE_OK,
                "trace actual point queries");
        const auto start = Clock::now();
        for (unsigned i = 0; i < fixture.depth; ++i) {
            for (unsigned branch = 0; branch < fixture.branches; ++branch) {
                const auto block = candidate(parents[branch], owner, 2 + branch, {}, 0, amounts);
                const auto delta = reward_delta(block);
                const auto before = block_body_alloc::snapshot()[0];
                block_body_alloc::reset_peaks();
                const auto previous_reads = reads.total();
                const auto change = storage.accept_block(chain, block, now);
                const auto after = block_body_alloc::snapshot()[0];
                peak_transient = std::max(peak_transient, after.peak_bytes - after.live_bytes);
                allocation_calls += after.allocation_calls - before.allocation_calls;
                max_reads = std::max(max_reads, reads.total() - previous_reads);
                const auto import_reads = reads;
                require(change.added && !change.tip_changed && chain.tip() == selected &&
                        *chain.delta(id(block)) == delta,
                        "competing import retains exact independently specified delta and selected tip");
                // The independent post-import check is not part of acceptance.
                reads = import_reads;
                require_closed(capture.get());
                apply_expected(expected[branch], delta);
                parents[branch] = block.header;
            }
        }
        import_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
        sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
        require(chain.ledger() == selected_ledger, "all losing/tied imports preserve selected ledger");
        Database db(path);
        db.checkpoint();
        db_bytes = static_cast<std::uint64_t>(db.scalar("PRAGMA page_count")) *
                   static_cast<std::uint64_t>(db.scalar("PRAGMA page_size"));
        if (persistent) {
            node_rows = static_cast<std::uint64_t>(db.scalar("SELECT count(*) FROM branch_nodes"));
            node_bytes = static_cast<std::uint64_t>(db.scalar("SELECT coalesce(sum(length(hash)+length(node)),0) FROM branch_nodes"));
        }
    }
    {
        Chain chain(params);
        BlockLog log(path, chain.tip(), params.network);
        Chainstate storage(path, params);
        const auto start = Clock::now();
        storage.load(chain, log, ChainstateMode::normal);
        restart_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
        require(chain.tip() == selected && storage.persistent_branches() == persistent,
                "restart preserves exact selected state and format");
        const auto winner = candidate(parents.front(), owner, 2, {}, 0, amounts);
        apply_expected(expected.front(), reward_delta(winner));
        require(storage.accept_block(chain, winner, now).tip_changed &&
                chain.ledger() == expected.front(), "winner after restart materializes exact competing ledger");
    }
    std::cout << fixture.depth << ',' << fixture.branches << ',' << fixture.outputs << ','
              << (persistent ? "tree" : "reference") << ',' << reads.selected << ',' << reads.nodes << ','
              << reads.roots << ',' << reads.undo << ',' << reads.node_inserts << ',' << max_reads << ',' << node_rows << ','
              << node_bytes << ',' << db_bytes << ',' << peak_transient << ',' << allocation_calls << ','
              << import_us << ',' << restart_us << '\n';
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto owner = KeyPair::generate().owner();
        const std::array fixtures{
            Fixture{32, 1, 8}, Fixture{128, 1, 8}, Fixture{512, 1, 8},
            Fixture{128, 2, 8}, Fixture{512, 2, 8}, Fixture{128, 2, 128}
        };
        std::cout << "depth,competing_branches,outputs,mode,selected_reads,node_reads,root_reads,undo_reads,node_insert_attempts,"
                     "max_reads_per_import,node_rows,node_payload_bytes,database_bytes,peak_transient_cpp_bytes,"
                     "allocation_calls,import_us,reopen_us\n";
        for (const auto& fixture : fixtures)
            for (const bool persistent : {false, true})
                run(temporary.path / (std::to_string(fixture.depth) + "-" + std::to_string(fixture.branches) + "-" +
                    std::to_string(fixture.outputs) + (persistent ? "-tree" : "-reference")), fixture, persistent, owner);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
