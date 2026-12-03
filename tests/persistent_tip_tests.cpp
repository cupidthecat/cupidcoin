// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "persistent_tip_support.hpp"
#include <iostream>

// These replacements affect this test executable only. SQLite and OpenSSL keep
// their C allocators, so their callbacks can arm the next ordinary C++ allocation.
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
using namespace persistent_test;
ConsensusParams test_params() {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    return params;
}
const auto params = test_params();
const auto now = params.genesis_timestamp + 100'000;

Block candidate(const Chain& chain, const Hash& parent, const Hash& owner, std::uint64_t nonce,
                std::vector<Transaction> transactions = {}, Amount fees = 0, std::size_t outputs = 1) {
    const auto headers = chain.validation_ancestry(parent);
    Block block;
    block.header.network = chain.params().network;
    block.header.previous = parent;
    block.header.height = headers.back().height + 1;
    block.header.timestamp = std::max(headers.back().timestamp, median_time(headers)) + 1 + nonce;
    block.header.bits = required_bits(headers, chain.params());
    Transaction reward;
    reward.network = chain.params().network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    reward.coinbase_nonce = nonce;
    const auto total = subsidy(block.header.height, chain.params()) + fees;
    const auto portion = total / outputs;
    for (std::size_t index = 0; index < outputs; ++index)
        reward.outputs.push_back({index + 1 == outputs ? total - portion * (outputs - 1) : portion,
                                  ML_DSA_65, owner});
    block.transactions.push_back(reward);
    block.transactions.insert(block.transactions.end(), transactions.begin(), transactions.end());
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain.params());
    return block;
}
void remine(Block& block) {
    block.header.merkle = merkle_root(block.transactions);
    block.header.nonce = 0;
    mine_header(block.header, params);
}
Transaction spend(const OutPoint& point, const Coin& coin, const KeyPair& key,
                  const Hash& owner, Amount fee) {
    Transaction transaction;
    transaction.inputs = {{point, 0xffffffffU, key.public_key(), {}}};
    transaction.outputs = {{coin.output.amount - fee, ML_DSA_65, owner}};
    transaction.inputs.front().signature = key.sign(signing_message(transaction, 0, {coin.output}));
    return transaction;
}
std::vector<Bytes> encoded(const std::vector<Transaction>& transactions) {
    std::vector<Bytes> result;
    for (const auto& transaction : transactions) result.push_back(encode_transaction(transaction));
    return result;
}
struct Snapshot {
    Hash tip;
    Ledger ledger;
    std::vector<Hash> arrivals;
    std::vector<Bytes> pending;
    Bytes file;
    explicit Snapshot(const Node& node)
        : tip(node.chain().tip()), ledger(node.chain().ledger()), arrivals(node.chain().arrival_order()),
          pending(encoded(node.pending())), file(cupid::read_file(node.directory() / "mempool.dat", MAX_MEMPOOL_BYTES)) {}
    void unchanged(const Chain& chain, const std::vector<Transaction>& transactions,
                   const std::filesystem::path& directory) const {
        require(chain.tip() == tip && chain.ledger() == ledger && chain.arrival_order() == arrivals,
                "failed acceptance preserves the complete published chain");
        require(encoded(transactions) == pending &&
                    cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == file,
                "failed acceptance preserves pending transactions and their exact file");
    }
};
class StoredChain {
public:
    explicit StoredChain(const std::filesystem::path& directory)
        : chain(params), legacy(directory, chain.tip(), params.network), storage(directory, params) {
        storage.load(chain, legacy, ChainstateMode::normal);
    }
    ChainChange add(const Block& block, const std::function<void(const ChainUpdate&)>& prepare = {}) {
        return storage.accept_block(chain, block, now, prepare);
    }
    Chain chain;
    BlockLog legacy;
    Chainstate storage;
};
class NodeFixture {
public:
    NodeFixture(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob)
        : node(directory, params), held_chain(node.chain()), held_pending(node.pending()) {
        funding = candidate(node.chain(), node.chain().tip(), alice.owner(), 1, {}, 0, 2);
        node.accept_block(funding, now);
        const auto id = transaction_id(funding.transactions.front());
        input = {id, 0};
        other = {id, 1};
        input_coin = {{25 * COIN, ML_DSA_65, alice.owner()}, 1, true};
        p = spend(input, input_coin, alice, bob.owner(), 1000);
        q = spend(other, input_coin, alice, bob.owner(), 2000);
        node.submit(p);
        node.submit(q);
        next = candidate(node.chain(), node.chain().tip(), alice.owner(), 2, {p}, 1000);
    }
    Node node;
    const Chain& held_chain;
    const std::vector<Transaction>& held_pending;
    Block funding, next;
    OutPoint input, other;
    Coin input_coin;
    Transaction p, q;
};
void pending_is(const std::vector<Transaction>& actual, std::initializer_list<Hash> expected) {
    require(actual.size() == expected.size(), "pending count matches the expected selected state");
    auto id = expected.begin();
    for (const auto& transaction : actual)
        require(transaction_id(transaction) == *id++, "pending order and identity match the expected state");
}
void unavailable(Node& node, const Block& known) {
    rejects("unavailable node cannot expose the chain", [&] { (void)node.chain(); }, "reopen");
    rejects("unavailable node cannot expose pending state", [&] { (void)node.pending(); }, "reopen");
    rejects("known-block retry cannot bypass unavailability", [&] { node.accept_block(known, now); }, "reopen");
    rejects("unavailable node cannot read even genesis", [&] { (void)node.block(block_id(genesis_block(params).header)); },
            "reopen");
}

void independent_delta_and_ownership(const std::filesystem::path& directory,
                                     const KeyPair& alice, const KeyPair& bob) {
    Hash accepted{};
    Ledger expected;
    LedgerDelta delta;
    Block block;
    std::optional<Coin> retained;
    {
        ConnectionCapture capture;
        StoredChain fixture(directory);
        const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1, {}, 0, 2);
        fixture.add(funding);
        const auto funding_id = transaction_id(funding.transactions.front());
        const OutPoint parent{funding_id, 0};
        const OutPoint untouched{funding_id, 1};
        const Coin input{{25 * COIN, ML_DSA_65, alice.owner()}, 1, true};
        auto payment = spend(parent, input, alice, bob.owner(), 1000);
        payment.outputs = {{10 * COIN, ML_DSA_65, bob.owner()}, {15 * COIN - 1000, ML_DSA_65, alice.owner()}};
        payment.inputs.front().signature = alice.sign(signing_message(payment, 0, {input.output}));
        const auto payment_id = transaction_id(payment);
        const OutPoint intermediate{payment_id, 0};
        const Coin intermediate_coin{{10 * COIN, ML_DSA_65, bob.owner()}, 2, false};
        const auto child = spend(intermediate, intermediate_coin, bob, alice.owner(), 2000);
        const auto child_id = transaction_id(child);
        block = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 2, {payment, child}, 3000);
        accepted = block_id(block.header);
        const auto reward_id = transaction_id(block.transactions.front());
        const Coin reward{{50 * COIN + 3000, ML_DSA_65, alice.owner()}, 2, true};
        const Coin change{{15 * COIN - 1000, ML_DSA_65, alice.owner()}, 2, false};
        const Coin final{{10 * COIN - 2000, ML_DSA_65, alice.owner()}, 2, false};
        delta.spent.emplace(parent, input);
        delta.created = {{{reward_id, 0}, reward}, {{payment_id, 1}, change}, {{child_id, 0}, final}};
        delta.transaction_ids = {reward_id, payment_id, child_id};
        expected.coins = delta.created;
        expected.coins.emplace(untouched, input);
        expected.transaction_ids = {funding_id, reward_id, payment_id, child_id};
        const auto old_tip = fixture.chain.tip();
        const auto old_ledger = fixture.chain.ledger();
        Database writer(directory);
        SqlAudit audit(capture.get());
        std::size_t callbacks = 0;
        const auto result = fixture.add(block, [&](const ChainUpdate& update) {
            ++callbacks;
            require(sqlite3_get_autocommit(capture.get()) == 0 &&
                        sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_WRITE &&
                        sqlite3_next_stmt(capture.get(), nullptr) == nullptr,
                    "policy sees the same exact write transaction with all application queries finalized");
            require(audit.begins == 1 && audit.commits == 0 && audit.rollbacks == 0 &&
                        audit.validation_coin_reads > 0 && audit.validation_history_reads > 0 && audit.exact_write,
                    "parent lookups and policy preparation share one writer acquired before validation");
            require(fixture.chain.tip() == old_tip && fixture.chain.ledger() == old_ledger &&
                        update.entry.resident_delta() == delta && update.previous_tip == old_tip && update.tip_changed &&
                        update.disconnect.empty() && update.connect.empty() && update.selected_height == 2,
                    "callback borrows an exact prepared delta before any live publication");
            Database owned(capture.get());
            require(owned.tip() == accepted && writer.tip() == old_tip,
                    "owner sees the selected SQL tip while other readers still see the old committed tip");
            require(sqlite3_exec(writer.handle, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_BUSY &&
                        sqlite3_get_autocommit(writer.handle) != 0,
                    "a second writer cannot enter between validation and pending preparation");
            require(!update.selected_view.coin(parent) && !update.selected_view.coin(intermediate),
                    "spent parent and same-block intermediate outputs are absent from selected SQL");
            for (const auto& [point, coin] : expected.coins)
                require(update.selected_view.coin(point) == coin, "selected SQL returns the expected owned coin");
            for (const auto& id : expected.transaction_ids)
                require(update.selected_view.contains_transaction(id), "selected SQL retains every expected identifier");
            require(!update.selected_view.empty(), "selected SQL reports nonempty history and coins");
            retained = update.selected_view.coin({child_id, 0});
            owned.ledger(expected);
        });
        audit.stop();
        require(result.added && result.tip_changed && callbacks == 1 && audit.begins == 1 && audit.commits == 1 &&
                    audit.selected_reads > 0 && audit.exact_write,
                "one accepted extension validates and commits in one owned write scope");
        require_closed(capture.get());
        require(fixture.chain.ledger() == expected && *fixture.chain.delta(accepted) == delta &&
                    retained == final && !delta.spent.contains(intermediate) && !delta.created.contains(intermediate),
                "published ledger and net undo match the independent chained-spend expectation");
        writer.ledger(expected);
        require(writer.bytes("SELECT undo FROM blocks WHERE id=" + blob(accepted)) == stored_delta(delta) &&
                    writer.bytes("SELECT body FROM blocks WHERE id=" + blob(accepted)) == encode_block(block),
                "durable body and undo bytes encode the independently specified block changes");
        writer.execute("BEGIN IMMEDIATE");
        writer.execute("ROLLBACK");
        writer.checkpoint();
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == accepted && reopened.chain().ledger() == expected &&
                *reopened.chain().delta(accepted) == delta && retained.has_value(),
            "reopen recovers the exact ledger, undo and owned result after the write scope ends");
    reopened.verify();
}

void invalid_candidates(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConnectionCapture capture;
    NodeFixture fixture(directory, alice, bob);
    const Snapshot old(fixture.node);
    Database database(directory);
    const Coin intermediate{fixture.p.outputs.front(), 2, false};
    const auto child = spend({transaction_id(fixture.p), 0}, intermediate, bob, alice.owner(), 2000);
    std::vector<Block> invalid;
    invalid.push_back(candidate(fixture.node.chain(), old.tip, alice.owner(), 3, {child, fixture.p}, 3000));
    auto current = candidate(fixture.node.chain(), old.tip, alice.owner(), 4, {}, 1000);
    current.transactions.push_back(spend({transaction_id(current.transactions.front()), 0},
        {current.transactions.front().outputs.front(), 2, true}, alice, bob.owner(), 1000));
    remine(current);
    invalid.push_back(current);
    auto repeated = fixture.p;
    repeated.inputs.push_back(repeated.inputs.front());
    repeated.outputs.front().amount = 50 * COIN - 1000;
    for (std::size_t index = 0; index < repeated.inputs.size(); ++index)
        repeated.inputs[index].signature = alice.sign(signing_message(repeated, index,
            {fixture.input_coin.output, fixture.input_coin.output}));
    invalid.push_back(candidate(fixture.node.chain(), old.tip, alice.owner(), 5, {repeated}, 1000));
    invalid.push_back(candidate(fixture.node.chain(), old.tip, alice.owner(), 6, {fixture.p, fixture.p}, 2000));
    const auto conflict = spend(fixture.input, fixture.input_coin, alice, bob.owner(), 3000);
    invalid.push_back(candidate(fixture.node.chain(), old.tip, alice.owner(), 7, {fixture.p, conflict}, 4000));
    for (const auto& block : invalid) {
        consensus_rejection("invalid block remains a consensus rejection", [&] { fixture.node.accept_block(block, now); });
        require_closed(capture.get());
        old.unchanged(fixture.held_chain, fixture.held_pending, directory);
        require(database.tip() == old.tip && database.scalar("SELECT count(*) FROM blocks") == 1 &&
                    !fixture.held_chain.contains(block_id(block.header)),
                "invalid ordering, current coinbase and duplicate spends have no durable candidate row");
    }
    require(fixture.node.accept_block(fixture.next, now).tip_changed,
            "ordinary invalid blocks leave the writer usable for a valid candidate");
    const Snapshot confirmed(fixture.node);
    const auto duplicate = candidate(fixture.node.chain(), confirmed.tip, alice.owner(), 8, {fixture.p}, 1000);
    consensus_rejection("a historical transaction identifier is still forbidden", [&] {
        fixture.node.accept_block(duplicate, now);
    });
    confirmed.unchanged(fixture.held_chain, fixture.held_pending, directory);
    require_closed(capture.get());
    const auto next = candidate(fixture.node.chain(), confirmed.tip, alice.owner(), 9, {fixture.q}, 2000);
    require(fixture.node.accept_block(next, now).tip_changed && fixture.node.pending().empty(),
            "historical-ID rejection does not prevent a subsequent valid confirmation");
    fixture.node.verify();
}

void current_coinbase_zero_maturity(const std::filesystem::path& directory,
                                    const KeyPair& alice, const KeyPair& bob) {
    auto immediate = params;
    immediate.coinbase_maturity = 0;
    Node node(directory, immediate);
    const auto funding = candidate(node.chain(), node.chain().tip(), alice.owner(), 1);
    node.accept_block(funding, now);
    const Snapshot old(node);
    auto current = candidate(node.chain(), old.tip, alice.owner(), 2, {}, 1000);
    current.transactions.push_back(spend({transaction_id(current.transactions.front()), 0},
        {current.transactions.front().outputs.front(), 2, true}, alice, bob.owner(), 1000));
    remine(current);
    consensus_rejection("current coinbase remains unavailable even when maturity is zero", [&] {
        node.accept_block(current, now);
    });
    old.unchanged(node.chain(), node.pending(), directory);
    Database probe(directory);
    require(probe.tip() == old.tip && probe.scalar("SELECT count(*) FROM blocks") == 1,
            "same-block coinbase rejection does not depend on the maturity policy");
    const auto valid = candidate(node.chain(), old.tip, alice.owner(), 3);
    require(node.accept_block(valid, now).tip_changed, "zero-maturity rejection leaves a valid candidate retryable");
}

void known_and_parameter_routes(const std::filesystem::path& directory, const KeyPair& alice) {
    ConnectionCapture capture;
    StoredChain fixture(directory);
    const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
    fixture.add(funding);
    const auto old_tip = fixture.chain.tip();
    const auto old_ledger = fixture.chain.ledger();
    const auto old_arrivals = fixture.chain.arrival_order();
    const auto next = candidate(fixture.chain, old_tip, alice.owner(), 2);
    Database database(directory);
    SqlAudit audit(capture.get());
    const auto changes = sqlite3_total_changes64(capture.get());
    std::size_t callbacks = 0;
    database.execute("BEGIN IMMEDIATE");
    const auto known = fixture.add(funding, [&](const ChainUpdate&) { ++callbacks; });
    database.execute("ROLLBACK");
    require(!known.added && !known.tip_changed && callbacks == 0 && audit.begins == 0 &&
                sqlite3_total_changes64(capture.get()) == changes,
            "identical known body neither enters a write transaction nor invokes policy");
    auto altered = funding;
    --altered.transactions.front().outputs.front().amount;
    consensus_rejection("known header cannot acquire a different body", [&] { fixture.add(altered); });
    require(audit.begins == 0, "altered known body is rejected before opening SQL ownership");
    auto unknown = next;
    unknown.header.previous = {};
    unknown.header.nonce = 0;
    mine_header(unknown.header, params);
    rejects("unknown parent remains a validation failure", [&] { fixture.add(unknown); }, "unknown parent");
    require(audit.begins == 0, "unknown branch cannot begin persistent mutation");
    for (int field = 0; field < 6; ++field) {
        auto other_params = params;
        switch (field) {
            case 0: ++other_params.coinbase_maturity; break;
            case 1: ++other_params.target_spacing; break;
            case 2: ++other_params.retarget_interval; break;
            case 3: ++other_params.halving_interval; break;
            case 4: ++other_params.max_future_seconds; break;
            default: other_params.no_retarget = !other_params.no_retarget; break;
        }
        Chain other(other_params);
        other.add(funding, now);
        require(other.genesis_id() == fixture.chain.genesis_id() && other.tip() == old_tip,
                "parameter mismatch fixture shares both genesis and selected tip hashes");
        rejects("complete parameters bind the supplied Chain", [&] {
            fixture.storage.accept_block(other, next, now);
        }, "parameters");
        require(other.tip() == old_tip && other.ledger() == old_ledger && audit.begins == 0 &&
                    sqlite3_total_changes64(capture.get()) == changes,
                "mismatched parameters cannot enter or mutate the store");
    }
    audit.stop();
    require(fixture.chain.tip() == old_tip && fixture.chain.ledger() == old_ledger &&
                fixture.chain.arrival_order() == old_arrivals && database.tip() == old_tip &&
                database.scalar("SELECT count(*) FROM blocks") == 1,
            "route rejections preserve live and persistent state");
    require(fixture.add(next).tip_changed, "parameter rejection leaves the matching store usable");
    require_closed(capture.get());
}

void branch_routes(const std::filesystem::path& directory, const KeyPair& alice) {
    Hash selected{};
    Ledger expected;
    {
        StoredChain fixture(directory);
        const auto first = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
        fixture.add(first);
        const auto second = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 2);
        fixture.add(second);
        const auto old_tip = fixture.chain.tip();
        const auto sibling = candidate(fixture.chain, fixture.chain.genesis_id(), alice.owner(), 3);
        std::size_t callbacks = 0;
        const auto losing = fixture.add(sibling, [&](const ChainUpdate& update) {
            ++callbacks;
            require(!update.tip_changed && update.selected_height == 2 &&
                        update.selected_view.contains_transaction(transaction_id(second.transactions.front())),
                    "losing branch policy retains the selected height and history");
        });
        const auto tied_block = candidate(fixture.chain, block_id(sibling.header), alice.owner(), 4);
        const auto tied = fixture.add(tied_block);
        require(losing.added && !losing.tip_changed && tied.added && !tied.tip_changed &&
                    callbacks == 1 && fixture.chain.tip() == old_tip,
                "losing and equal-work branches preserve existing selection rules");
        const auto winner = candidate(fixture.chain, block_id(tied_block.header), alice.owner(), 5);
        require(fixture.add(winner).tip_changed, "a higher-work side branch still reorganizes through the coordinator");
        selected = block_id(winner.header);
        expected = fixture.chain.ledger();
        Database database(directory);
        require(database.tip() == selected && database.scalar("SELECT count(*) FROM blocks") == 5,
                "all valid branch bodies persist with the winning selected tip");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == selected && reopened.chain().ledger() == expected,
            "branch selection and undo survive reopening");
    reopened.verify();
}
void parent_disagreements(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    for (int kind = 0; kind < 8; ++kind) {
        const auto directory = base / std::to_string(kind);
        Block retry;
        Hash old_tip{};
        Hash surviving{};
        {
            ConnectionCapture capture;
            NodeFixture fixture(directory, alice, bob);
            const Snapshot old(fixture.node);
            old_tip = old.tip;
            retry = fixture.next;
            surviving = transaction_id(fixture.q);
            auto attempted = retry;
            Database database(directory);
            const auto point = blob(stored_point(fixture.input));
            const auto payment_id = blob(transaction_id(fixture.p));
            const auto funding_id = blob(transaction_id(fixture.funding.transactions.front()));
            if (kind == 0) database.execute("DELETE FROM coins WHERE outpoint=" + point);
            if (kind == 1) {
                auto changed = fixture.input_coin;
                --changed.output.amount;
                database.put_coin(fixture.input, changed);
            }
            if (kind == 2) database.execute("INSERT INTO transaction_ids(id) VALUES(" + payment_id + ")");
            if (kind == 3) {
                database.execute("DELETE FROM transaction_ids WHERE id=" + funding_id);
                attempted.transactions.front() = fixture.funding.transactions.front();
                remine(attempted);
            }
            if (kind == 4) database.execute("UPDATE metadata SET value=zeroblob(48) WHERE key='tip'");
            if (kind == 5) database.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + point);
            if (kind == 6) database.execute("UPDATE coins SET value='" + std::string(67, 'x') + "' WHERE outpoint=" + point);
            if (kind == 7) {
                auto changed = fixture.input_coin;
                changed.output.amount = 0;
                database.put_coin(fixture.input, changed);
            }
            const auto tampered_tip = database.tip();
            const auto history_rows = database.scalar("SELECT count(*) FROM transaction_ids");
            operational_rejection("parent storage disagreement is not peer invalidity", [&] {
                fixture.node.accept_block(attempted, now);
            });
            require_closed(capture.get());
            old.unchanged(fixture.held_chain, fixture.held_pending, directory);
            require(database.tip() == tampered_tip && database.scalar("SELECT count(*) FROM blocks") == 1 &&
                        database.scalar("SELECT count(*) FROM transaction_ids") == history_rows &&
                        !fixture.held_chain.contains(block_id(attempted.header)),
                    "parent failure cannot publish a candidate over the preexisting damaged state");
            if (kind < 5) unavailable(fixture.node, fixture.funding);
            database.put_coin(fixture.input, fixture.input_coin);
            database.execute("DELETE FROM transaction_ids WHERE id=" + payment_id);
            database.execute("INSERT OR IGNORE INTO transaction_ids(id) VALUES(" + funding_id + ")");
            database.execute("UPDATE metadata SET value=" + blob(old_tip) + " WHERE key='tip'");
            if (kind < 5)
                rejects("repairing SQL cannot clear a latched mirror disagreement", [&] {
                    fixture.node.accept_block(retry, now);
                }, "reopen");
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == old_tip && reopened.accept_block(retry, now).tip_changed,
                "reopen validates repaired parent state before the saved candidate is retried");
        pending_is(reopened.pending(), {surviving});
        reopened.verify();
    }
}

void selected_disagreements(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    for (int kind = 0; kind < 5; ++kind) {
        const auto directory = base / std::to_string(kind);
        Block retry;
        Hash old_tip{};
        Hash surviving{};
        {
            ConnectionCapture capture;
            NodeFixture fixture(directory, alice, bob);
            const Snapshot old(fixture.node);
            old_tip = old.tip;
            retry = fixture.next;
            surviving = transaction_id(fixture.q);
            Database owned(capture.get());
            Database probe(directory);
            std::string corruption;
            const auto point = blob(stored_point(fixture.other));
            if (kind == 0) corruption = "DELETE FROM coins WHERE outpoint=" + point;
            if (kind == 1) {
                auto coin = fixture.input_coin;
                --coin.output.amount;
                const auto bytes = stored_coin(coin);
                corruption = "UPDATE coins SET value=" + blob(bytes) + ",checksum=" +
                    blob(coin_checksum(fixture.other, bytes)) + " WHERE outpoint=" + point;
            }
            if (kind == 2) corruption = "DELETE FROM transaction_ids WHERE id=" + blob(transaction_id(fixture.p));
            if (kind == 3) corruption = "INSERT INTO transaction_ids(id) VALUES(" + blob(surviving) + ")";
            if (kind == 4) corruption = "UPDATE metadata SET value=zeroblob(48) WHERE key='tip'";
            // The trigger runs after the candidate delta is applied. Normal Node
            // policy must read these SQL rows, not substitute its resident mirror.
            owned.execute("CREATE TEMP TRIGGER corrupt_selected AFTER UPDATE OF value ON metadata "
                "WHEN NEW.key='tip' AND NEW.value=" + blob(block_id(retry.header)) + " BEGIN " + corruption + "; END");
            operational_rejection("selected SQL disagreement aborts actual pending preparation", [&] {
                fixture.node.accept_block(retry, now);
            });
            require_closed(capture.get());
            old.unchanged(fixture.held_chain, fixture.held_pending, directory);
            require(probe.tip() == old.tip && probe.scalar("SELECT count(*) FROM blocks") == 1,
                    "selected-state corruption and the candidate roll back together");
            probe.ledger(old.ledger);
            unavailable(fixture.node, fixture.funding);
            owned.execute("DROP TRIGGER corrupt_selected");
            rejects("removing the trigger cannot bypass required reopen", [&] {
                fixture.node.accept_block(retry, now);
            }, "reopen");
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == old_tip && reopened.accept_block(retry, now).tip_changed,
                "selected-state rollback reopens at the old state and permits a valid retry");
        pending_is(reopened.pending(), {surviving});
        reopened.verify();
    }
}

void callback_cleanup(const std::filesystem::path& directory, const KeyPair& alice) {
    ConnectionCapture capture;
    StoredChain fixture(directory);
    const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
    fixture.add(funding);
    const auto old_tip = fixture.chain.tip();
    const auto old_ledger = fixture.chain.ledger();
    const auto old_arrivals = fixture.chain.arrival_order();
    const auto next = candidate(fixture.chain, old_tip, alice.owner(), 2);
    Database database(directory);
    struct CallerFailure { const int* identity; };
    int marker = 0;
    try {
        fixture.add(next, [&](const ChainUpdate&) { throw CallerFailure{&marker}; });
        throw Error("policy exception was swallowed");
    } catch (const CallerFailure& failure) {
        require(failure.identity == &marker, "policy exceptions preserve their type and identity");
    }
    require_closed(capture.get());
    require(fixture.chain.tip() == old_tip && fixture.chain.ledger() == old_ledger &&
                fixture.chain.arrival_order() == old_arrivals && database.tip() == old_tip &&
                database.scalar("SELECT count(*) FROM blocks") == 1,
            "a policy exception rolls back already applied SQL before live publication");
    const auto accepted = fixture.add(next, [&](const ChainUpdate& update) {
        operational_rejection("nested writer is rejected before disturbing its owner", [&] { fixture.add(next); });
        operational_rejection("read scope cannot enter the owned writer", [&] {
            fixture.storage.with_coin_view(old_tip, [](const CoinView&) {});
        });
        rejects("cache load cannot enter the owned writer", [&] {
            fixture.storage.load(fixture.chain, fixture.legacy, ChainstateMode::normal);
        });
        require(update.selected_view.contains_transaction(transaction_id(next.transactions.front())) &&
                    sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_WRITE,
                "caught reentrant operations leave the original selected view usable");
    });
    require(accepted.tip_changed && fixture.chain.tip() == block_id(next.header),
            "verified cleanup preserves retryability and successful outer ownership");
    require_closed(capture.get());
    database.checkpoint();
}

void lost_owner_continuation(const std::filesystem::path& directory, const KeyPair& alice) {
    Hash old_tip{};
    Block next;
    {
        ConnectionCapture capture;
        StoredChain fixture(directory);
        const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
        fixture.add(funding);
        old_tip = fixture.chain.tip();
        const auto old_ledger = fixture.chain.ledger();
        const auto old_arrivals = fixture.chain.arrival_order();
        next = candidate(fixture.chain, old_tip, alice.owner(), 2);
        Database database(directory);
        operational_rejection("an automatically rolled-back owner cannot resume implicitly", [&] {
            fixture.add(next, [&](const ChainUpdate& update) {
                // Test-only use of the captured connection reaches SQLite's
                // automatic rollback. Public callbacks have no SQL mutation handle.
                const auto duplicate = "INSERT OR ROLLBACK INTO transaction_ids(id) VALUES(" +
                    blob(transaction_id(next.transactions.front())) + ")";
                const auto result = sqlite3_exec(capture.get(), duplicate.c_str(), nullptr, nullptr, nullptr);
                require((result & 0xff) == SQLITE_CONSTRAINT && sqlite3_get_autocommit(capture.get()) != 0 &&
                            sqlite3_txn_state(capture.get(), nullptr) == SQLITE_TXN_NONE,
                        "constraint fixture reaches SQLite's automatic transaction rollback");
                operational_rejection("selected view refuses the lost write owner", [&] {
                    (void)update.selected_view.coin({transaction_id(funding.transactions.front()), 0});
                });
                // Catching the lookup failure cannot authorize later continuation.
            });
        });
        require_closed(capture.get());
        require(fixture.chain.tip() == old_tip && fixture.chain.ledger() == old_ledger &&
                    fixture.chain.arrival_order() == old_arrivals && database.tip() == old_tip &&
                    database.scalar("SELECT count(*) FROM blocks") == 1,
                "lost ownership leaves no accepted candidate or replacement implicit transaction");
        rejects("observed lost ownership latches unavailability", [&] { fixture.storage.require_usable(); }, "reopen");
        rejects("an ended transaction cannot bypass the required reopen", [&] { fixture.add(funding); }, "reopen");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == old_tip && reopened.accept_block(next, now).tip_changed,
            "reopen safely retries the candidate after a caught automatic rollback");
    reopened.verify();
}

void unexpected_owner(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    Hash old_tip{};
    Block retry;
    {
        ConnectionCapture capture;
        NodeFixture fixture(directory, alice, bob);
        const Snapshot old(fixture.node);
        old_tip = old.tip;
        retry = fixture.next;
        Database owned(capture.get());
        owned.execute("BEGIN IMMEDIATE");
        operational_rejection("an unexpected writer is never adopted", [&] {
            fixture.node.accept_block(retry, now);
        });
        require(sqlite3_get_autocommit(capture.get()) == 0 &&
                    sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_WRITE,
                "rejected ownership does not roll back a transaction it never acquired");
        old.unchanged(fixture.held_chain, fixture.held_pending, directory);
        unavailable(fixture.node, fixture.funding);
        owned.execute("ROLLBACK");
        require_closed(capture.get());
        rejects("manual closure cannot reset the unavailable-store decision", [&] {
            fixture.node.accept_block(retry, now);
        }, "reopen");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == old_tip && reopened.accept_block(retry, now).tip_changed,
            "an unexpected-owner failure requires and survives reopening");
    reopened.verify();
}
void busy_writer(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConnectionCapture capture;
    NodeFixture fixture(directory, alice, bob);
    const Snapshot old(fixture.node);
    Database writer(directory);
    writer.execute("BEGIN IMMEDIATE");
    operational_rejection("busy acquisition leaves the prior writer alone", [&] {
        fixture.node.accept_block(fixture.next, now);
    });
    require_closed(capture.get());
    old.unchanged(fixture.held_chain, fixture.held_pending, directory);
    require(sqlite3_txn_state(writer.handle, "main") == SQLITE_TXN_WRITE && writer.tip() == old.tip,
            "failed acquisition does not disturb the independent write owner");
    writer.execute("ROLLBACK");
    require(fixture.node.accept_block(fixture.next, now).tip_changed,
            "a released competing writer permits a normal retry without reopen");
    pending_is(fixture.node.pending(), {transaction_id(fixture.q)});
}

void allocation_failures(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    int index = 0;
    for (const auto site : {AllocationSite::parent_coin, AllocationSite::insert_block, AllocationSite::selected_coin}) {
        const auto directory = base / std::to_string(index++);
        Hash accepted{};
        {
            ConnectionCapture capture;
            NodeFixture fixture(directory, alice, bob);
            const Snapshot old(fixture.node);
            Database database(directory);
            SqlAudit audit(capture.get());
            audit.allocation = site;
            bool failed = false;
            {
                allocation_fault::Scope restore;
                try { fixture.node.accept_block(fixture.next, now); }
                catch (const std::bad_alloc&) { failed = true; }
            }
            audit.stop();
            require(audit.armed && failed && audit.commits == 0 && audit.begins == 1,
                    "selected precommit allocation boundary is reached and preserves bad_alloc");
            require_closed(capture.get());
            old.unchanged(fixture.held_chain, fixture.held_pending, directory);
            require(database.tip() == old.tip && database.scalar("SELECT count(*) FROM blocks") == 1,
                    "allocation failure in validation, SQL preparation or policy publishes no durable candidate");
            database.ledger(old.ledger);
            require(fixture.node.accept_block(fixture.next, now).tip_changed,
                    "clean allocation rollback leaves the same node retryable");
            accepted = block_id(fixture.next.header);
            pending_is(fixture.node.pending(), {transaction_id(fixture.q)});
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == accepted && reopened.pending().size() == 1,
                "successful retry after precommit allocation failure survives reopen");
        reopened.verify();
    }
}

void refused_cleanup(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    Hash old_tip{};
    Block retry;
    {
        ConnectionCapture capture;
        NodeFixture fixture(directory, alice, bob);
        const Snapshot old(fixture.node);
        old_tip = old.tip;
        retry = fixture.next;
        Database probe(directory);
        SqlAudit audit(capture.get());
        audit.allocation = AllocationSite::parent_coin;
        audit.deny_rollback = true;
        bool failed = false;
        {
            allocation_fault::Scope restore;
            try { fixture.node.accept_block(retry, now); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        require(audit.armed && failed && audit.rollbacks > 0 &&
                    sqlite3_get_autocommit(capture.get()) == 0 &&
                    sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_WRITE,
                "refused cleanup preserves the primary exception and leaves a reached write transaction");
        old.unchanged(fixture.held_chain, fixture.held_pending, directory);
        require(probe.tip() == old.tip && probe.scalar("SELECT count(*) FROM blocks") == 1,
                "unresolved cleanup has not published the candidate to other readers");
        unavailable(fixture.node, fixture.funding);
        audit.stop();
        Database owned(capture.get());
        owned.execute("ROLLBACK");
        require_closed(capture.get());
        rejects("manually ending a refused rollback cannot restore availability", [&] {
            fixture.node.accept_block(retry, now);
        }, "reopen");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == old_tip && reopened.pending().size() == 2 &&
                reopened.accept_block(retry, now).tip_changed,
            "reopen resolves the failed cleanup at the complete old state");
    reopened.verify();
}

void pager_failures(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    for (const auto kind : {PagerFault::read, PagerFault::wal_write}) {
        const auto directory = base / (kind == PagerFault::read ? "read" : "write");
        Hash accepted{};
        {
            FaultVfs vfs;
            ConnectionCapture capture;
            NodeFixture fixture(directory, alice, bob);
            const Snapshot old(fixture.node);
            Database probe(directory);
            Database owned(capture.get());
            auto next = fixture.next;
            if (kind == PagerFault::wal_write) {
                // A large valid coinbase and a tiny pager cache force WAL spill
                // while applying SQL, before either policy or COMMIT begins.
                next = candidate(fixture.node.chain(), old.tip, alice.owner(), 2, {fixture.p}, 1000, MAX_OUTPUTS);
                owned.execute("PRAGMA cache_size=1");
                owned.execute("PRAGMA cache_spill=ON");
            }
            probe.checkpoint();
            const auto root = probe.scalar("SELECT rootpage FROM sqlite_schema WHERE name='coins'");
            const auto page_size = probe.scalar("PRAGMA page_size");
            require(root > 1 && page_size > 0 && sqlite3_db_release_memory(capture.get()) == SQLITE_OK,
                    "pager fixture identifies and evicts the selected coins page");
            SqlAudit audit(capture.get());
            CommitHook commit(capture.get());
            {
                pager_injection = {kind, true, false, (root - 1) * page_size};
                DisablePagerFault restore;
                if (kind == PagerFault::read) {
                    operational_rejection("parent validation propagates an actual coin-page read error", [&] {
                        fixture.node.accept_block(next, now);
                    });
                } else {
                    rejects("SQL application propagates an actual WAL write failure", [&] {
                        fixture.node.accept_block(next, now);
                    });
                }
            }
            commit.stop();
            audit.stop();
            require(pager_injection.fired && audit.begins == 1 && audit.commits == 0 && commit.calls == 0,
                    "selected pager failure is reached before the commit acknowledgement boundary");
            if (kind == PagerFault::wal_write)
                require(audit.writes > 0 && audit.selected_reads == 0,
                        "WAL write fault occurs during application before pending preparation");
            require_closed(capture.get());
            old.unchanged(fixture.held_chain, fixture.held_pending, directory);
            require(probe.tip() == old.tip && probe.scalar("SELECT count(*) FROM blocks") == 1,
                    "clean pager rollback preserves the exact durable selected state");
            probe.ledger(old.ledger);
            require(fixture.node.accept_block(next, now).tip_changed,
                    "a precommit pager failure with verified rollback is retryable");
            accepted = block_id(next.header);
            pending_is(fixture.node.pending(), {transaction_id(fixture.q)});
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == accepted && reopened.pending().size() == 1,
                "valid retry after a reached pager fault survives reopen");
        reopened.verify();
    }
}

Ledger after_confirmation(const NodeFixture& fixture) {
    Ledger result;
    const auto p_id = transaction_id(fixture.p);
    const auto reward_id = transaction_id(fixture.next.transactions.front());
    result.coins = {{fixture.other, fixture.input_coin},
                    {{p_id, 0}, {fixture.p.outputs.front(), 2, false}},
                    {{reward_id, 0}, {fixture.next.transactions.front().outputs.front(), 2, true}}};
    result.transaction_ids = {transaction_id(fixture.funding.transactions.front()), p_id, reward_id};
    return result;
}

void failed_commit_outcomes(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    for (const bool committed : {false, true}) {
        const auto directory = base / (committed ? "wal-error" : "commit-veto");
        Block retry;
        Hash durable_tip{}, p_id{}, q_id{};
        Ledger durable_ledger;
        {
            ConnectionCapture capture;
            NodeFixture fixture(directory, alice, bob);
            const Snapshot old(fixture.node);
            retry = fixture.next;
            p_id = transaction_id(fixture.p);
            q_id = transaction_id(fixture.q);
            durable_tip = committed ? block_id(retry.header) : old.tip;
            durable_ledger = committed ? after_confirmation(fixture) : old.ledger;
            if (committed) {
                WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                rejects("a WAL callback error can follow a durable commit", [&] {
                    fixture.node.accept_block(retry, now);
                });
                require(hook.calls == 1, "postcommit WAL error is actually reached");
            } else {
                CommitHook hook(capture.get(), true);
                rejects("commit-hook veto reports the rolled-back outcome", [&] {
                    fixture.node.accept_block(retry, now);
                });
                require(hook.calls == 1, "commit veto is actually reached");
            }
            require_closed(capture.get());
            old.unchanged(fixture.held_chain, fixture.held_pending, directory);
            require(!fixture.held_chain.contains(block_id(retry.header)),
                    "failed acknowledgement withholds every live candidate publication");
            Database probe(directory);
            require(probe.tip() == durable_tip && probe.scalar("SELECT count(*) FROM blocks") == (committed ? 2 : 1),
                    "independent reader distinguishes the actual old and new durable commit outcomes");
            probe.ledger(durable_ledger);
            unavailable(fixture.node, fixture.funding);
            rejects("ambiguous candidate retry also requires reopen", [&] {
                fixture.node.accept_block(retry, now);
            }, "reopen");
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == durable_tip && reopened.chain().ledger() == durable_ledger,
                "reopen recovers SQLite's actual outcome without guessing from the commit error");
        if (committed) {
            pending_is(reopened.pending(), {q_id});
            const auto known = reopened.accept_block(retry, now);
            require(!known.added && !known.tip_changed, "reopened postcommit error recognizes the durable body");
        } else {
            pending_is(reopened.pending(), {p_id, q_id});
            require(reopened.accept_block(retry, now).tip_changed,
                    "reopened veto can accept the previously rolled-back candidate");
        }
        reopened.verify();
    }
}

void publication_after_acknowledgement(const std::filesystem::path& base,
                                      const KeyPair& alice, const KeyPair& bob) {
    {
        ConnectionCapture capture;
        StoredChain fixture(base / "chain");
        const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
        fixture.add(funding);
        const auto next = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 2);
        const auto id = block_id(next.header);
        const auto old_arrivals = fixture.chain.arrival_order().size();
        WalHook hook(capture.get(), WalAction::deny_allocation);
        bool failed = false;
        ChainChange result;
        {
            allocation_fault::Scope restore;
            try { result = fixture.add(next); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        hook.stop();
        require(hook.calls == 1 && !failed && result.added && result.tip_changed && fixture.chain.tip() == id &&
                    fixture.chain.arrival_order().size() == old_arrivals + 1 && fixture.chain.is_active(id) &&
                    fixture.chain.active_id(next.header.height) == id && fixture.chain.ledger().coins.size() == 2,
                "successful acknowledgement completes all Chain publication with later allocations denied");
        require_closed(capture.get());
        Database probe(base / "chain");
        require(probe.tip() == id, "allocation-free live publication agrees with the acknowledged SQL commit");
    }
    const auto directory = base / "node";
    Hash accepted{}, surviving{};
    {
        ConnectionCapture capture;
        NodeFixture fixture(directory, alice, bob);
        const Snapshot old(fixture.node);
        const auto expected = after_confirmation(fixture);
        accepted = block_id(fixture.next.header);
        surviving = transaction_id(fixture.q);
        WalHook hook(capture.get(), WalAction::deny_allocation);
        bool failed = false;
        {
            allocation_fault::Scope restore;
            try { fixture.node.accept_block(fixture.next, now); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        hook.stop();
        require(hook.calls == 1 && failed && fixture.held_chain.tip() == accepted &&
                    fixture.held_chain.ledger() == expected && fixture.held_chain.contains(accepted) &&
                    fixture.held_chain.active_id(2) == accepted && fixture.held_chain.arrival_order().size() == 2,
                "later file serialization failure follows complete prepared Chain publication");
        pending_is(fixture.held_pending, {surviving});
        require(fixture.node.chain().tip() == accepted &&
                    cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old.file,
                "acknowledged node remains usable with coherent pending state and the earlier complete file");
        require_closed(capture.get());
        Database probe(directory);
        require(probe.tip() == accepted, "postcommit allocation failure does not undo durable acceptance");
        probe.ledger(expected);
        const auto known = fixture.node.accept_block(fixture.next, now);
        require(!known.added && !known.tip_changed &&
                    cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old.file,
                "known-body retry remains a no-op and does not promise a new mempool file");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == accepted, "reopen preserves acknowledged acceptance after file allocation failure");
    pending_is(reopened.pending(), {surviving});
    const auto mined = reopened.mine(alice.owner(), now + 10);
    require(mined.transactions.size() == 2 && transaction_id(mined.transactions[1]) == surviving &&
                reopened.pending().empty(),
            "restarted pending state can mine the surviving payment after the earlier file failure");
    reopened.verify();
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        independent_delta_and_ownership(temporary.path / "delta", alice, bob);
        invalid_candidates(temporary.path / "invalid", alice, bob);
        current_coinbase_zero_maturity(temporary.path / "current-coinbase", alice, bob);
        known_and_parameter_routes(temporary.path / "routes", alice);
        branch_routes(temporary.path / "branches", alice);
        parent_disagreements(temporary.path / "parent", alice, bob);
        selected_disagreements(temporary.path / "selected", alice, bob);
        callback_cleanup(temporary.path / "callback", alice);
        lost_owner_continuation(temporary.path / "lost-owner", alice);
        unexpected_owner(temporary.path / "unexpected", alice, bob);
        busy_writer(temporary.path / "busy", alice, bob);
        allocation_failures(temporary.path / "allocation", alice, bob);
        refused_cleanup(temporary.path / "cleanup", alice, bob);
        pager_failures(temporary.path / "pager", alice, bob);
        failed_commit_outcomes(temporary.path / "commit", alice, bob);
        publication_after_acknowledgement(temporary.path / "publication", alice, bob);
        std::cout << "persistent_tip: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
