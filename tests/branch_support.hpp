// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "persistent_tip_support.hpp"
#include <array>

namespace branch_test {
using namespace persistent_test;
inline const ConsensusParams params = [] {
    ConsensusParams value;
    value.coinbase_maturity = 1;
    return value;
}();
inline const auto now = params.genesis_timestamp + 1'000'000;

inline Hash id(const Block& block) { return block_id(block.header); }

// Tests stage markers directly. The migration itself preserves all undo bytes.
inline Bytes mark_undo_omitted(Database& db, const Hash& block, std::size_t items) {
    const auto condition = " WHERE id=" + blob(block);
    const auto arrival = db.scalar("SELECT arrival FROM blocks" + condition);
    const auto state_hash = db.bytes("SELECT state_hash FROM blocks" + condition);
    Bytes position, count;
    append_integer(position, static_cast<std::uint64_t>(arrival), 8);
    append_integer(count, items, 8);
    const auto digest = tagged_hash_parts("CupidCoin/chainstate-undo-omission/v1", {position, block, state_hash, count});
    Bytes marker{'U', 'N', 'D', '1'};
    marker.insert(marker.end(), count.begin(), count.end());
    marker.insert(marker.end(), digest.begin(), digest.end());
    db.execute("UPDATE blocks SET undo=" + blob(marker) + condition);
    return marker;
}

inline OutPoint point(const Transaction& transaction, std::uint32_t index = 0) {
    return {transaction_id(transaction), index};
}
inline Coin coin(const Transaction& transaction, std::uint64_t height, std::size_t index = 0) {
    return {transaction.outputs.at(index), height, transaction.coinbase};
}
inline void remine(Block& block) {
    block.header.merkle = merkle_root(block.transactions);
    block.header.nonce = 0;
    mine_header(block.header, params);
}
inline Block candidate(const BlockHeader& parent, const Hash& owner, std::uint64_t salt,
                       std::vector<Transaction> transactions = {}, Amount fees = 0,
                       std::optional<std::vector<Amount>> amounts = std::nullopt) {
    Block block;
    block.header.network = params.network;
    block.header.previous = block_id(parent);
    block.header.height = parent.height + 1;
    block.header.timestamp = parent.timestamp + 1 + salt % 97;
    block.header.bits = params.pow_limit_bits;
    Transaction reward;
    reward.network = params.network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    reward.coinbase_nonce = salt;
    if (!amounts) amounts = std::vector<Amount>{subsidy(block.header.height, params) + fees};
    for (const auto amount : *amounts) reward.outputs.push_back({amount, ML_DSA_65, owner});
    block.transactions.push_back(std::move(reward));
    block.transactions.insert(block.transactions.end(), transactions.begin(), transactions.end());
    remine(block);
    return block;
}
inline Transaction spend(const OutPoint& input, const Coin& previous, const KeyPair& key,
                         std::vector<TxOutput> outputs) {
    Transaction transaction;
    transaction.network = params.network;
    transaction.inputs = {{input, 0xffffffffU, key.public_key(), {}}};
    transaction.outputs = std::move(outputs);
    transaction.inputs.front().signature = key.sign(signing_message(transaction, 0, {previous.output}));
    return transaction;
}
inline Transaction spend(const OutPoint& input, const Coin& previous, const KeyPair& key,
                         const Hash& owner, Amount fee) {
    return spend(input, previous, key, {{previous.output.amount - fee, ML_DSA_65, owner}});
}
inline LedgerDelta reward_delta(const Block& block) {
    LedgerDelta delta;
    const auto& reward = block.transactions.front();
    delta.transaction_ids.insert(transaction_id(reward));
    for (std::uint32_t index = 0; index < reward.outputs.size(); ++index)
        delta.created.emplace(point(reward, index), coin(reward, block.header.height, index));
    return delta;
}
inline void apply_expected(Ledger& ledger, const LedgerDelta& delta) {
    for (const auto& [outpoint, value] : delta.spent) {
        require(ledger.coins.contains(outpoint) && ledger.coins.at(outpoint) == value,
                "fixture delta names the exact previous coin");
        ledger.coins.erase(outpoint);
    }
    for (const auto& value : delta.created)
        require(ledger.coins.insert(value).second, "fixture adds a distinct output");
    for (const auto& transaction : delta.transaction_ids)
        require(ledger.transaction_ids.insert(transaction).second, "fixture adds a distinct identifier");
}
inline std::vector<Bytes> encoded(const std::vector<Transaction>& transactions) {
    std::vector<Bytes> result;
    for (const auto& transaction : transactions) result.push_back(encode_transaction(transaction));
    return result;
}
inline std::vector<Hash> arrival_ids(const Chain& chain) {
    std::vector<Hash> result;
    result.reserve(chain.arrival_count());
    chain.visit_arrivals([&](const Hash& id) { result.push_back(id); });
    return result;
}
inline void pending_is(const std::vector<Transaction>& actual, std::initializer_list<Hash> expected) {
    require(actual.size() == expected.size(), "pending count matches the selected branch");
    auto next = expected.begin();
    for (const auto& transaction : actual)
        require(transaction_id(transaction) == *next++, "pending order and transaction identity are preserved");
}
inline void chain_is(const Chain& actual, const Chain& expected, const Hash& absent) {
    require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
                actual.ledger() == expected.ledger() && actual.same_arrivals(expected) &&
                !actual.contains(absent), "failed candidate leaves the complete selected chain and arrival order unchanged");
    for (std::uint64_t height = 0; height <= expected.tip_header().height; ++height)
        require(actual.active_id(height) == expected.active_id(height), "failure preserves every active index entry");
    expected.visit_arrivals([&](const Hash& block) {
        const auto& left = actual.entry(block);
        const auto& right = expected.entry(block);
        // A failed commit can deliberately latch the store unavailable.
        // Compare the immutable retained metadata without reusing that store.
        const bool same_undo = left.undo_hash() && right.undo_hash()
            ? left.undo_hash() == right.undo_hash() && left.undo_items() == right.undo_items() &&
                !left.has_resident_delta() && !right.has_resident_delta()
            : *actual.delta(block) == *expected.delta(block);
        require(left.body_hash == right.body_hash && left.work == right.work && same_undo,
                "failure preserves every previously retained body digest and undo delta");
    });
}
struct Snapshot {
    Chain chain;
    std::vector<Bytes> pending;
    Bytes file;
    explicit Snapshot(const Node& node)
        : chain(node.chain()), pending(encoded(node.pending())),
          file(read_file(node.directory() / "mempool.dat", MAX_MEMPOOL_BYTES)) {}
    void unchanged(const Chain& selected, const std::vector<Transaction>& transactions,
                   const std::filesystem::path& directory, const Hash& absent) const {
        chain_is(selected, chain, absent);
        require(encoded(transactions) == pending &&
                    read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == file,
                "failed candidate leaves pending transactions and their file unchanged");
    }
};
class StoredChain {
public:
    explicit StoredChain(const std::filesystem::path& directory, ChainstateMode mode = ChainstateMode::normal)
        : chain(params), legacy(directory, chain.tip(), params.network), storage(directory, params) {
        storage.load(chain, legacy, mode);
    }
    ChainChange add(const Block& block, const std::function<void(const ChainUpdate&)>& prepare = {}) {
        return storage.accept_block(chain, block, now, prepare);
    }
    Chain chain;
    BlockLog legacy;
    Chainstate storage;
};

/** The amounts and per-block changes below are specified independently of validation.
 * The same P/Q transactions occur on A at height 2 and B at height 3. A surviving
 * P output therefore keeps its key while its Coin height changes in both reorgs.
 */
struct Forks {
    Block genesis = genesis_block(params);
    Block funding, a2, a3, a4, b2, b3, b4, b5, a5, a6;
    Transaction p, q, s, t, z;
    std::map<Hash, Block> bodies;
    std::map<Hash, LedgerDelta> deltas;
    std::map<Hash, Ledger> states;
    std::set<OutPoint> points;
    std::set<Hash> transactions;

    Forks(const KeyPair& alice, const KeyPair& bob) {
        states.emplace(id(genesis), Ledger{});
        bodies.emplace(id(genesis), genesis);
        funding = candidate(genesis.header, alice.owner(), 1, {}, 0,
                            std::vector<Amount>{20 * COIN, 20 * COIN, 10 * COIN});
        record(funding, reward_delta(funding));
        const auto& reward = funding.transactions.front();
        const Coin twenty{{20 * COIN, ML_DSA_65, alice.owner()}, 1, true};
        const Coin ten{{10 * COIN, ML_DSA_65, alice.owner()}, 1, true};
        p = spend(point(reward), twenty, alice,
                  {{7 * COIN, ML_DSA_65, bob.owner()}, {13 * COIN - 1000, ML_DSA_65, alice.owner()}});
        q = spend(point(p), Coin{{7 * COIN, ML_DSA_65, bob.owner()}, 2, false},
                  bob, alice.owner(), 2000);
        s = spend(point(reward, 1), twenty, alice, bob.owner(), 4000);
        t = spend(point(reward, 2), ten, alice, bob.owner(), 5000);
        z = spend(point(q), Coin{{7 * COIN - 2000, ML_DSA_65, alice.owner()}, 3, false},
                  alice, bob.owner(), 6000);

        a2 = candidate(funding.header, alice.owner(), 2, {p, q}, 3000);
        auto a2_delta = reward_delta(a2);
        a2_delta.spent.emplace(point(reward), twenty);
        a2_delta.created.emplace(point(p, 1), Coin{{13 * COIN - 1000, ML_DSA_65, alice.owner()}, 2, false});
        a2_delta.created.emplace(point(q), Coin{{7 * COIN - 2000, ML_DSA_65, alice.owner()}, 2, false});
        a2_delta.transaction_ids.insert(transaction_id(p));
        a2_delta.transaction_ids.insert(transaction_id(q));
        record(a2, a2_delta);
        a3 = candidate(a2.header, alice.owner(), 3, {s}, 4000);
        auto a3_delta = reward_delta(a3);
        a3_delta.spent.emplace(point(reward, 1), twenty);
        a3_delta.created.emplace(point(s), Coin{{20 * COIN - 4000, ML_DSA_65, bob.owner()}, 3, false});
        a3_delta.transaction_ids.insert(transaction_id(s));
        record(a3, a3_delta);
        a4 = candidate(a3.header, alice.owner(), 4);
        record(a4, reward_delta(a4));

        b2 = candidate(funding.header, bob.owner(), 12);
        record(b2, reward_delta(b2));
        b3 = candidate(b2.header, bob.owner(), 13, {p, q}, 3000);
        auto b3_delta = reward_delta(b3);
        b3_delta.spent.emplace(point(reward), twenty);
        b3_delta.created.emplace(point(p, 1), Coin{{13 * COIN - 1000, ML_DSA_65, alice.owner()}, 3, false});
        b3_delta.created.emplace(point(q), Coin{{7 * COIN - 2000, ML_DSA_65, alice.owner()}, 3, false});
        b3_delta.transaction_ids.insert(transaction_id(p));
        b3_delta.transaction_ids.insert(transaction_id(q));
        record(b3, b3_delta);
        b4 = candidate(b3.header, bob.owner(), 14, {z}, 6000);
        auto b4_delta = reward_delta(b4);
        b4_delta.spent.emplace(point(q), Coin{{7 * COIN - 2000, ML_DSA_65, alice.owner()}, 3, false});
        b4_delta.created.emplace(point(z), Coin{{7 * COIN - 8000, ML_DSA_65, bob.owner()}, 4, false});
        b4_delta.transaction_ids.insert(transaction_id(z));
        record(b4, b4_delta);
        b5 = candidate(b4.header, bob.owner(), 15);
        record(b5, reward_delta(b5));
        a5 = candidate(a4.header, alice.owner(), 5);
        record(a5, reward_delta(a5));
        a6 = candidate(a5.header, alice.owner(), 6);
        record(a6, reward_delta(a6));
    }
    std::array<const Block*, 10> order() const {
        return {&funding, &a2, &a3, &a4, &b2, &b3, &b4, &b5, &a5, &a6};
    }
    void record(const Block& block, const LedgerDelta& delta) {
        auto resulting = states.at(block.header.previous);
        apply_expected(resulting, delta);
        states.emplace(id(block), std::move(resulting));
        deltas.emplace(id(block), delta);
        bodies.emplace(id(block), block);
        for (const auto& transaction : block.transactions) {
            transactions.insert(transaction_id(transaction));
            for (std::uint32_t index = 0; index < transaction.outputs.size(); ++index)
                points.insert(point(transaction, index));
            for (const auto& input : transaction.inputs) points.insert(input.previous);
        }
    }
    Ledger reference(const Hash& selected) const {
        std::vector<const Block*> reverse;
        auto current = selected;
        while (current != id(genesis)) {
            const auto& block = bodies.at(current);
            reverse.push_back(&block);
            current = block.header.previous;
        }
        Ledger result;
        std::vector<BlockHeader> headers{genesis.header};
        for (auto entry = reverse.rbegin(); entry != reverse.rend(); ++entry) {
            result = validate_block(**entry, headers, result, params, now);
            headers.push_back((*entry)->header);
        }
        return result;
    }
    void view_is(const CoinView& view, const Ledger& expected) const {
        require(view.empty() == (expected.coins.empty() && expected.transaction_ids.empty()),
                "selected view has exact coin/history emptiness");
        for (const auto& outpoint : points) {
            const auto found = expected.coins.find(outpoint);
            const auto value = found == expected.coins.end() ? std::nullopt : std::optional<Coin>(found->second);
            require(view.coin(outpoint) == value, "selected view resolves every fixture output exactly");
        }
        for (const auto& transaction : transactions)
            require(view.contains_transaction(transaction) == expected.transaction_ids.contains(transaction),
                    "selected view resolves both retained and removed transaction identifiers");
        require(!view.coin(OutPoint{}) && !view.contains_transaction(Hash{}),
                "selected view preserves unrelated absence");
    }
    Chain before_win() const {
        Chain chain(params);
        for (const auto* block : order()) {
            if (block == &b5) break;
            chain.add(*block, now);
        }
        return chain;
    }
    void before_win(Node& node) const {
        for (const auto* block : {&funding, &a2, &a3, &a4}) node.accept_block(*block, now);
        node.submit(t);
        for (const auto* block : {&b2, &b3, &b4}) node.accept_block(*block, now);
    }
};
} // namespace branch_test
