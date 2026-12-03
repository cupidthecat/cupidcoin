// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <iostream>

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace branch_test;

void establish_selected(StoredChain& stored, const Forks& fixture) {
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
        require(stored.add(*block).tip_changed, "fixture extends selected chain");
}

std::array<Block, 3> side(const Forks& fixture) { return {fixture.b2, fixture.b3, fixture.b4}; }

void unchanged(StoredChain& stored, const Chain& old, const std::filesystem::path& path,
               std::span<const Block> rejected) {
    for (const auto& block : rejected) chain_is(stored.chain, old, id(block));
    Database database(path);
    require(database.tip() == old.tip() &&
            database.scalar("SELECT count(*) FROM blocks") ==
                static_cast<sqlite3_int64>(old.arrival_order().size()),
            "batch has no durable prefix");
    database.ledger(old.ledger());
}

void same_chain(const Chain& actual, const Chain& expected) {
    require(actual.tip() == expected.tip() && actual.ledger() == expected.ledger() &&
            actual.arrival_order() == expected.arrival_order() && actual.work() == expected.work(),
            "staged result equals ordinary acceptance");
    for (const auto& block : expected.arrival_order()) {
        const auto& a = actual.entry(block);
        const auto& b = expected.entry(block);
        require(encode_header(a.header) == encode_header(b.header) && a.body_hash == b.body_hash && a.work == b.work &&
                *actual.delta(block) == *expected.delta(block), "retained entries are identical");
    }
    for (std::uint64_t height = 0; height <= expected.tip_header().height; ++height)
        require(actual.active_id(height) == expected.active_id(height), "active index is identical");
}

struct BatchTrace {
    sqlite3* db;
    sqlite3* observer = nullptr;
    unsigned inserts = 0, parent_reads = 0, rereads = 0, commits = 0;
    unsigned fail_after_insert = 0;
    bool history_fault = false, armed = false, interrupted = false;
    int writer_result = SQLITE_OK;

    explicit BatchTrace(sqlite3* handle) : db(handle) {
        require(sqlite3_trace_v2(db, SQLITE_TRACE_STMT, trace, this) == SQLITE_OK,
                "install staged import trace");
    }
    ~BatchTrace() { stop(); }
    void stop() noexcept {
        if (!db) return;
        sqlite3_progress_handler(db, 0, nullptr, nullptr);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        db = nullptr;
    }
    void interrupt_reread(unsigned after, bool history) {
        fail_after_insert = after;
        history_fault = history;
        sqlite3_progress_handler(db, 1, progress, this);
    }
    static int trace(unsigned, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<BatchTrace*>(context);
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        const std::string_view query(sql);
        if (query.starts_with("INSERT INTO blocks(")) {
            ++self.inserts;
            if (self.inserts == 1 && self.observer)
                self.writer_result = sqlite3_exec(self.observer,
                    "UPDATE metadata SET value=value WHERE key='tip'", nullptr, nullptr, nullptr);
        } else if (query == "COMMIT") {
            ++self.commits;
        } else {
            const bool coin = query == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1";
            const bool history = query == "SELECT id FROM transaction_ids WHERE id=?1";
            if (coin || history) {
                ++(self.inserts ? self.rereads : self.parent_reads);
                if (self.fail_after_insert && self.inserts >= self.fail_after_insert &&
                    ((self.history_fault && history) || (!self.history_fault && coin)))
                    self.armed = true;
            }
        }
        return 0;
    }
    static int progress(void* context) noexcept {
        auto& self = *static_cast<BatchTrace*>(context);
        if (!self.armed || self.interrupted) return 0;
        self.interrupted = true;
        return 1;
    }
};

void signed_batch(const std::filesystem::path& path, const Forks& fixture) {
    const auto blocks = side(fixture);
    Chain reference(params);
    for (const auto* block : fixture.order()) {
        if (block == &fixture.b5) break;
        reference.add(*block, now);
    }
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        establish_selected(stored, fixture);
        const auto selected = stored.chain.ledger();
        Database observer(path);
        BatchTrace trace(capture.get());
        trace.observer = observer.handle;
        const auto count = stored.storage.accept_losing_batch(stored.chain, blocks, now);
        trace.stop();
        require(count == blocks.size() && trace.inserts == blocks.size() && trace.commits == 1 &&
                trace.parent_reads > 0 && trace.rereads > 0,
                "all losing blocks commit together after independent base rereads");
        require(trace.writer_result == SQLITE_BUSY, "external writer cannot alter pinned selected state");
        require(stored.chain.tip() == id(fixture.a4) && stored.chain.ledger() == selected,
                "signed batch preserves selected state");
        same_chain(stored.chain, reference);
        observer.ledger(selected);
        for (const auto& block : blocks)
            require(encode_block(stored.storage.read_block(id(block), stored.chain.entry(id(block)).body_hash))
                    == encode_block(block), "canonical body persists for every staged entry");
        require_closed(capture.get());
    }
    StoredChain reopened(path);
    same_chain(reopened.chain, reference);
    require(reopened.add(fixture.b5).tip_changed && reference.add(fixture.b5, now).tip_changed,
            "winning block uses ordinary reorganization after reopening");
    same_chain(reopened.chain, reference);
    require(reopened.chain.ledger() == fixture.states.at(id(fixture.b5)),
            "winning state includes signed staged spends and undo");
    Database database(path);
    database.ledger(reopened.chain.ledger());
}

void declines_and_invalid_tail(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    StoredChain stored(path);
    establish_selected(stored, fixture);
    const auto old = stored.chain;
    const auto blocks = side(fixture);
    auto decline = [&](std::span<const Block> proposed) {
        BatchTrace trace(capture.get());
        require(stored.storage.accept_losing_batch(stored.chain, proposed, now) == 0,
                "ineligible batch explicitly declines");
        trace.stop();
        require(trace.inserts == 0 && trace.commits == 0, "declined batch performs no candidate write");
        require_closed(capture.get());
        unchanged(stored, old, path, blocks);
    };
    decline({});
    decline(std::span(blocks).first(1));
    const std::vector<Block> oversized(MAX_STAGED_FORK_BLOCKS + 1, fixture.b2);
    decline(oversized);
    const std::array discontinuous{fixture.b2, fixture.b4};
    decline(discontinuous);
    const std::array known{fixture.a2, fixture.a3};
    decline(known);
    const std::array unknown{fixture.b3, fixture.b4};
    decline(unknown);
    const std::array winning{fixture.b2, fixture.b3, fixture.b4, fixture.b5};
    decline(winning);

    auto invalid = blocks;
    invalid.back().transactions.front().outputs.front().amount =
        subsidy(invalid.back().header.height, params) + 100'000;
    remine(invalid.back());
    BatchTrace trace(capture.get());
    rejects("invalid tail cannot publish a valid prefix", [&] {
        stored.storage.accept_losing_batch(stored.chain, invalid, now);
    });
    trace.stop();
    require(trace.inserts == 0 && trace.commits == 0, "entire batch validates before writing");
    require_closed(capture.get());
    unchanged(stored, old, path, invalid);
    for (const auto& block : winning) require(stored.add(block).added, "ordinary fallback imports all blocks");
    require(stored.chain.tip() == id(fixture.b5), "ordinary fallback selects the winner");
}

void reread_faults(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    StoredChain stored(path);
    establish_selected(stored, fixture);
    const auto blocks = side(fixture);
    const auto old = stored.chain;
    for (const bool history : {false, true}) {
        BatchTrace trace(capture.get());
        trace.interrupt_reread(static_cast<unsigned>(blocks.size()), history);
        operational_rejection("interrupt authoritative reread after staging writes", [&] {
            stored.storage.accept_losing_batch(stored.chain, blocks, now);
        });
        trace.stop();
        require(trace.inserts == blocks.size() && trace.interrupted && trace.commits == 0,
                "reread failure is reached after every candidate INSERT, before commit");
        require_closed(capture.get());
        unchanged(stored, old, path, blocks);
    }

    // Corrupt a prefix reward not spent by the next branch. A fresh batch must
    // read it even though an earlier accepted block already checked the key.
    require(stored.add(blocks.front()).added, "accept a first competing block");
    const auto old_prefix = stored.chain;
    const auto prefix = point(fixture.a3.transactions.front());
    const auto original = old_prefix.ledger().coins.at(prefix);
    Database database(path);
    database.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + blob(stored_point(prefix)));
    const auto tail = std::span(blocks).subspan(1);
    operational_rejection("fresh batch detects damaged prefix key", [&] {
        stored.storage.accept_losing_batch(stored.chain, tail, now);
    });
    require_closed(capture.get());
    database.put_coin(prefix, original);
    unchanged(stored, old_prefix, path, tail);
    require(stored.storage.accept_losing_batch(stored.chain, tail, now) == tail.size(),
            "repaired prefix supports exact retry");
    require(stored.add(fixture.b5).tip_changed, "reread retry permits later winner");
    database.ledger(fixture.states.at(id(fixture.b5)));
}

void unexpected_write(const std::filesystem::path& path, const Forks& fixture) {
    const auto blocks = side(fixture);
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        establish_selected(stored, fixture);
        const auto old = stored.chain;
        Database database(path);
        // Model an unexpected selected-row mutation during block insertion.
        // This coin is not a member of either branch's transition set.
        const auto untouched = point(fixture.funding.transactions.front(), 2);
        database.execute("CREATE TRIGGER injected_write AFTER INSERT ON blocks BEGIN "
                         "UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" +
                         blob(stored_point(untouched)) + "; END");
        operational_rejection("unexpected writes cannot accompany staged entries", [&] {
            stored.storage.accept_losing_batch(stored.chain, blocks, now);
        });
        require_closed(capture.get());
        unchanged(stored, old, path, blocks);
        rejects("unexpected mutation makes store unavailable", [&] { stored.storage.require_usable(); }, "reopen");
        database.execute("DROP TRIGGER injected_write");
    }
    StoredChain reopened(path);
    require(reopened.storage.accept_losing_batch(reopened.chain, blocks, now) == blocks.size(),
            "reopen after removal of the injected trigger");
}

void write_failure(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    StoredChain stored(path);
    establish_selected(stored, fixture);
    const auto blocks = side(fixture);
    const auto old = stored.chain;
    Database database(path);
    const auto second_arrival = old.arrival_order().size() + 2;
    database.execute("CREATE TRIGGER injected_failure BEFORE INSERT ON blocks WHEN NEW.arrival=" +
        std::to_string(second_arrival) + " BEGIN SELECT RAISE(ABORT,'injected second INSERT failure'); END");
    rejects("second staged INSERT fails after the first", [&] {
        stored.storage.accept_losing_batch(stored.chain, blocks, now);
    }, "injected second INSERT failure");
    require_closed(capture.get());
    unchanged(stored, old, path, blocks);
    database.execute("DROP TRIGGER injected_failure");

    // The original selected coin was checked before any write. Damage it
    // during insertion so only the final authoritative reread can find it.
    const auto touched = point(fixture.a3.transactions.front());
    database.execute("CREATE TRIGGER injected_damage AFTER INSERT ON blocks BEGIN "
                     "UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" +
                     blob(stored_point(touched)) + "; END");
    bool caught = false;
    try { stored.storage.accept_losing_batch(stored.chain, blocks, now); }
    catch (const CoinViewError& error) {
        caught = std::string_view(error.what()).find("checksum") != std::string_view::npos;
    }
    require(caught, "post-insertion reread detects damaged previously checked prefix row");
    require_closed(capture.get());
    unchanged(stored, old, path, blocks);
    database.execute("DROP TRIGGER injected_damage");
    require(stored.storage.accept_losing_batch(stored.chain, blocks, now) == blocks.size(),
            "precommit write and reread failures permit exact retry");
}

void retarget_batch(const std::filesystem::path& path, const Hash& owner) {
    auto interval_params = params;
    interval_params.no_retarget = false;
    interval_params.retarget_interval = 12; // longer than the median-time window
    Chain chain(interval_params), reference(interval_params), alternate(interval_params);
    BlockLog legacy(path, chain.tip(), interval_params.network);
    Chainstate storage(path, interval_params);
    storage.load(chain, legacy, ChainstateMode::normal);
    auto make = [&](const Chain& parent, std::uint64_t salt) {
        Block block;
        const auto& previous = parent.tip_header();
        block.header.network = interval_params.network;
        block.header.previous = parent.tip();
        block.header.height = previous.height + 1;
        block.header.timestamp = previous.timestamp + interval_params.target_spacing;
        block.header.bits = required_bits(parent.validation_ancestry(parent.tip()), interval_params);
        Transaction reward;
        reward.network = interval_params.network;
        reward.coinbase = true;
        reward.coinbase_height = block.header.height;
        reward.coinbase_nonce = salt;
        reward.outputs.push_back({subsidy(block.header.height, interval_params), ML_DSA_65, owner});
        block.transactions.push_back(std::move(reward));
        block.header.merkle = merkle_root(block.transactions);
        mine_header(block.header, interval_params);
        return block;
    };
    std::vector<Block> blocks;
    for (unsigned height = 1; height <= 13; ++height) {
        auto selected = make(reference, 1);
        require(storage.accept_block(chain, selected, now).tip_changed &&
                reference.add(selected, now).tip_changed, "extend interval-adjusted selected branch");
        auto next = make(alternate, 2);
        alternate.add(next, now);
        blocks.push_back(std::move(next));
    }
    require(blocks[11].header.bits != blocks[10].header.bits, "fixture crosses a difficulty adjustment");
    for (const auto& block : blocks)
        require(reference.add(block, now).added && reference.tip() == chain.tip(),
                "equal-work retarget fixture preserves selection");
    require(storage.accept_losing_batch(chain, blocks, now) == blocks.size(),
            "staged ancestry includes the entire difficulty-adjustment window");
    same_chain(chain, reference);
    const auto winner = make(alternate, 2);
    require(storage.accept_block(chain, winner, now).tip_changed && reference.add(winner, now).tip_changed,
            "ordinary path selects winner after staged retarget");
    same_chain(chain, reference);
}

void commit_boundaries(const std::filesystem::path& base, const Forks& fixture,
                       ChainstateMode mode = ChainstateMode::normal) {
    const auto blocks = side(fixture);
    for (const bool acknowledged : {false, true}) {
        const auto path = base / (acknowledged ? "wal" : "veto");
        {
            ConnectionCapture capture;
            StoredChain stored(path, mode);
            establish_selected(stored, fixture);
            const auto old = stored.chain;
            if (acknowledged) {
                WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                rejects("batch WAL acknowledgement failure", [&] {
                    stored.storage.accept_losing_batch(stored.chain, blocks, now);
                });
                require(hook.calls == 1, "batch reached WAL acknowledgement");
            } else {
                CommitHook hook(capture.get(), true);
                rejects("batch COMMIT veto", [&] {
                    stored.storage.accept_losing_batch(stored.chain, blocks, now);
                });
                require(hook.calls == 1, "batch reached COMMIT veto");
            }
            require_closed(capture.get());
            for (const auto& block : blocks) chain_is(stored.chain, old, id(block));
            rejects("ambiguous batch requires reopen", [&] { stored.storage.require_usable(); }, "reopen");
            Database database(path);
            require(database.tip() == old.tip() &&
                    database.scalar("SELECT count(*) FROM blocks") ==
                        static_cast<sqlite3_int64>(old.arrival_order().size() +
                            (acknowledged ? blocks.size() : 0)),
                    "durable state contains the whole batch or none");
            database.ledger(old.ledger());
            if (mode == ChainstateMode::persistent_branches)
                require(database.scalar("SELECT count(*) FROM branch_roots") ==
                            database.scalar("SELECT count(*) FROM blocks"),
                        "durable authenticated roots follow the whole batch commit outcome");
        }
        StoredChain reopened(path);
        for (const auto& block : blocks)
            require(reopened.chain.contains(id(block)) == acknowledged, "reopen recovers exact batch outcome");
        require(reopened.storage.accept_losing_batch(reopened.chain, blocks, now) ==
                    (acknowledged ? 0 : blocks.size()), "known batch declines, vetoed batch retries");
        require(reopened.add(fixture.b5).tip_changed, "winner accepted after recovery");
        require(reopened.chain.ledger() == fixture.states.at(id(fixture.b5)), "recovered winning ledger");
    }
    {
        ConnectionCapture capture;
        StoredChain stored(base / "allocation-after-ack", mode);
        establish_selected(stored, fixture);
        WalHook hook(capture.get(), WalAction::deny_allocation);
        std::size_t count = 0;
        {
            allocation_fault::Scope scope;
            count = stored.storage.accept_losing_batch(stored.chain, blocks, now);
        }
        hook.stop();
        require(hook.calls == 1 && count == blocks.size(), "batch publishes without allocation after acknowledgement");
        require_closed(capture.get());
        for (const auto& block : blocks)
            require(stored.chain.contains(id(block)), "all acknowledged nodes were published");
    }
}

void allocation_sweep(const std::filesystem::path& base, const Forks& fixture) {
    const auto source = base / "source";
    const std::array blocks{fixture.b2, fixture.b3};
    {
        StoredChain stored(source);
        establish_selected(stored, fixture);
    }
    std::size_t failures = 0;
    bool succeeded = false;
    for (std::size_t budget = 0; budget < 4096 && !succeeded; ++budget) {
        const auto path = base / "trial";
        std::filesystem::copy(source, path, std::filesystem::copy_options::recursive);
        {
            ConnectionCapture capture;
            StoredChain stored(path);
            const auto old = stored.chain;
            WalHook hook(capture.get(), WalAction::deny_allocation);
            std::size_t count = 0;
            bool failed = false;
            {
                allocation_fault::Scope scope(budget);
                try { count = stored.storage.accept_losing_batch(stored.chain, blocks, now); }
                catch (const std::bad_alloc&) { failed = true; }
            }
            hook.stop();
            require_closed(capture.get());
            if (failed) {
                ++failures;
                require(hook.calls == 0, "allocation failure cannot follow acknowledged batch commit");
                unchanged(stored, old, path, blocks);
            } else {
                require(count == blocks.size() && hook.calls == 1, "allocation sweep reaches full publication");
                succeeded = true;
            }
        }
        {
            StoredChain reopened(path);
            for (const auto& block : blocks)
                require(reopened.chain.contains(id(block)) == succeeded, "reopen matches allocation outcome");
        }
        std::filesystem::remove_all(path);
    }
    require(failures > 0 && succeeded, "allocation sweep reaches all preparation sites");
    std::cout << "staged import allocation failures: " << failures << '\n';
}

void item_budget_fallback(const std::filesystem::path& path, const Hash& owner) {
    const auto genesis = genesis_block(params).header;
    constexpr auto outputs = MAX_OUTPUTS;
    const auto depth = MAX_STAGED_FORK_ITEMS / (outputs + 2) + 1;
    const auto first = candidate(genesis, owner, 2);
    const std::array blocks{first, candidate(first.header, owner, 2)};
    const auto third = candidate(blocks.back().header, owner, 2);
    const std::array next{third, candidate(third.header, owner, 2)};
    Hash old_tip{};
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        for (std::size_t i = 0; i < depth; ++i)
            stored.add(candidate(stored.chain.tip_header(), owner, 1, {}, 0, std::vector<Amount>(outputs, 1)));
        old_tip = stored.chain.tip();
        BatchTrace trace(capture.get());
        require(stored.storage.accept_losing_batch(stored.chain, blocks, now) == 0,
                "fork transition item budget declines a wide/deep competing branch");
        trace.stop();
        require(trace.inserts == 0 && trace.parent_reads == 0 && trace.rereads == 0 &&
                stored.chain.tip() == old_tip && !stored.chain.contains(id(first)),
                "initial transition budget is checked before materialization");
        require_closed(capture.get());
        for (const auto& block : blocks)
            require(stored.add(block).added && stored.chain.tip() == old_tip,
                    "same deep branch remains eligible for ordinary acceptance");
        require(stored.storage.accept_losing_batch(stored.chain, next, now) == 0,
                "v2 still declines the same deep fork from its retained side parent");
        require_closed(capture.get());
    }
    {
        StoredChain upgraded(path, ChainstateMode::persistent_branches);
        require(upgraded.chain.tip() == old_tip && upgraded.chain.contains(id(blocks.back())),
                "v3 activation preserves the selected chain and losing prefix");
        const auto selected = upgraded.chain.ledger();
        require(upgraded.storage.accept_losing_batch(upgraded.chain, next, now) == next.size(),
                "v3 stages the same deep-prefix batch using its authenticated parent");
        require(upgraded.chain.tip() == old_tip && upgraded.chain.ledger() == selected,
                "deep authenticated batch leaves selected state unchanged");
        for (const auto& block : next)
            require(*upgraded.chain.delta(id(block)) == reward_delta(block),
                    "deep authenticated candidate undo matches its reward");
    }
    StoredChain reopened(path);
    require(reopened.chain.tip() == old_tip && reopened.chain.contains(id(next.back())),
            "normal reopen verifies the deep authenticated batch");
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temp;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        signed_batch(temp.path / "signed", fixture);
        declines_and_invalid_tail(temp.path / "declines", fixture);
        reread_faults(temp.path / "rereads", fixture);
        unexpected_write(temp.path / "unexpected", fixture);
        write_failure(temp.path / "write-failure", fixture);
        retarget_batch(temp.path / "retarget", alice.owner());
        commit_boundaries(temp.path / "commit", fixture);
        commit_boundaries(temp.path / "authenticated-commit", fixture, ChainstateMode::persistent_branches);
        allocation_sweep(temp.path / "alloc", fixture);
        item_budget_fallback(temp.path / "budget", alice.owner());
        std::cout << "staged fork: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
