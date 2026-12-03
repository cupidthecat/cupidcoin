// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/chain.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

// Inject ordinary C++ allocation failures in this executable only. OpenSSL and
// SQLite use separate C allocators, which this harness does not intercept.
namespace allocation_fault {
struct State {
    bool enabled = false;
    std::size_t remaining = 0;
};
thread_local State state;

void* allocate(std::size_t size) {
    if (state.enabled) {
        if (state.remaining == 0) throw std::bad_alloc();
        --state.remaining;
    }
    if (auto* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}

class Scope {
public:
    explicit Scope(std::size_t allowed) noexcept : previous_(state) { state = {true, allowed}; }
    ~Scope() { state = previous_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    void forbid_more() noexcept { state.remaining = 0; }
private:
    State previous_;
};
} // namespace allocation_fault

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using namespace cupid;
static_assert(std::is_constructible_v<LedgerCoinView, Ledger&>);
static_assert(std::is_constructible_v<LedgerCoinView, const Ledger&>);
static_assert(!std::is_constructible_v<LedgerCoinView, Ledger&&>);
static_assert(!std::is_constructible_v<LedgerCoinView, const Ledger&&>);
// The shipped profile selector must not expose a mainnet before launch approval.
static_assert(!test_network_params("mainnet").has_value());
static_assert(test_network_params("regtest") == ConsensusParams{});
static_assert(test_network_params("private-test") == private_test_params());
static_assert(test_network_params("testnet-v1") == testnet_v1_params());
std::size_t checks = 0;

void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}

template<class Function>
void rejects(std::string_view label, Function function, std::string_view reason = {}) {
    try {
        function();
    } catch (const CoinViewError& error) {
        throw Error("lookup failure mistaken for invalidity in " + std::string(label) + ": " + error.what());
    } catch (const Error& error) {
        if (!reason.empty() && std::string_view(error.what()).find(reason) == std::string_view::npos) {
            throw Error("wrong rejection for " + std::string(label) + ": " + error.what());
        }
        ++checks;
        return;
    }
    throw Error("accepted invalid case: " + std::string(label));
}

Block candidate(const std::vector<BlockHeader>& ancestry, const ConsensusParams& params,
                const Hash& owner, std::vector<Transaction> transactions = {}, Amount fees = 0) {
    Block block;
    block.header.network = params.network;
    block.header.previous = block_id(ancestry.back());
    block.header.height = ancestry.back().height + 1;
    block.header.timestamp = ancestry.back().timestamp + 1;
    block.header.bits = required_bits(ancestry, params);
    Transaction coinbase;
    coinbase.network = params.network;
    coinbase.coinbase = true;
    coinbase.coinbase_height = block.header.height;
    const auto reward = subsidy(block.header.height, params) + fees;
    if (reward != 0) coinbase.outputs.push_back(TxOutput{reward, ML_DSA_65, owner});
    block.transactions.push_back(coinbase);
    block.transactions.insert(block.transactions.end(), transactions.begin(), transactions.end());
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, params);
    return block;
}

void remine(Block& block, const ConsensusParams& params) {
    block.header.merkle = merkle_root(block.transactions);
    block.header.nonce = 0;
    mine_header(block.header, params);
}

Transaction spend(const OutPoint& previous, const Coin& coin, const KeyPair& key,
                  const Hash& owner, Amount fee = 1) {
    Transaction tx;
    tx.inputs.push_back(TxInput{previous, 0xffffffffU, key.public_key(), {}});
    tx.outputs.push_back(TxOutput{coin.output.amount - fee, ML_DSA_65, owner});
    tx.inputs[0].signature = key.sign(signing_message(tx, 0, {coin.output}));
    return tx;
}

// An independent backing store with one reused read buffer. Every query can
// fail, and the caller can count point reads without exposing iteration to consensus.
class FixtureCoinView final : public CoinView {
public:
    std::vector<std::pair<OutPoint, Coin>> records;
    std::vector<Hash> history;
    mutable std::array<std::size_t, 3> reads{}; // Coins, history, complete emptiness.
    mutable std::vector<OutPoint> coin_queries;

    std::optional<Coin> coin(const OutPoint& point) const override {
        query(0);
        coin_queries.push_back(point);
        const auto found = std::find_if(records.begin(), records.end(),
            [&](const auto& record) { return record.first == point; });
        if (found != records.end()) scratch_ = found->second;
        return scratch_;
    }
    bool contains_transaction(const Hash& id) const override {
        query(1);
        return std::find(history.begin(), history.end(), id) != history.end();
    }
    bool empty() const override {
        query(2);
        return records.empty() && history.empty();
    }
    std::size_t query_count() const { return reads[0] + reads[1] + reads[2]; }
    void reset(std::size_t fail_at = 0) {
        reads = {};
        coin_queries.clear();
        scratch_.reset();
        fail_at_ = fail_at;
    }
private:
    void query(std::size_t kind) const {
        ++reads[kind];
        scratch_.reset();
        if (fail_at_ != 0 && query_count() == fail_at_)
            throw CoinViewError("injected coin-view read failure");
    }
    mutable std::optional<Coin> scratch_;
    std::size_t fail_at_ = 0;
};

void coin_view_tests() {
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    const auto genesis = genesis_block(params);
    std::vector<BlockHeader> ancestry{genesis.header};
    const auto first = candidate(ancestry, params, alice.owner());
    ancestry.push_back(first.header);
    const auto second = candidate(ancestry, params, alice.owner());
    ancestry.push_back(second.header);
    const OutPoint source_a{transaction_id(first.transactions.front()), 0};
    const OutPoint source_b{transaction_id(second.transactions.front()), 0};
    const Coin coin_a{first.transactions.front().outputs.front(), 1, true};
    const Coin coin_b{second.transactions.front().outputs.front(), 2, true};

    // Build the parent and expected changes directly from the fixture's outputs,
    // independently of both the sparse validator and its Ledger wrapper.
    Ledger parent;
    parent.coins = {{source_a, coin_a}, {source_b, coin_b}};
    parent.transaction_ids = {source_a.txid, source_b.txid};
    const auto parent_before = parent;
    FixtureCoinView view;
    view.records = {{source_a, coin_a}, {source_b, coin_b}};
    view.history = {source_a.txid, source_b.txid};
    const auto records_before = view.records;
    const auto history_before = view.history;
    const LedgerCoinView ledger_view(parent);
    require(!ledger_view.empty() && ledger_view.coin(source_a) == coin_a &&
            ledger_view.contains_transaction(source_b.txid) && !ledger_view.coin(OutPoint{}),
            "Ledger adapter reports owned coins, history, and absence");
    const auto held_coin = view.coin(source_a);
    require(view.coin(source_b) == coin_b && view.contains_transaction(source_b.txid) &&
            held_coin == coin_a, "owned coin survives reuse and clearing of a backing read buffer");

    Transaction payment;
    payment.inputs = {{source_a, 0xffffffffU, alice.public_key(), {}},
                      {source_b, 0xffffffffU, alice.public_key(), {}}};
    payment.outputs.push_back({coin_a.output.amount + coin_b.output.amount - 3, ML_DSA_65, bob.owner()});
    const std::vector<TxOutput> prevouts{coin_a.output, coin_b.output};
    for (std::size_t index = 0; index < payment.inputs.size(); ++index)
        payment.inputs[index].signature = alice.sign(signing_message(payment, index, prevouts));
    const OutPoint intermediate{transaction_id(payment), 0};
    const auto child = spend(intermediate, Coin{payment.outputs.front(), 3, false}, bob, alice.owner(), 2);
    const auto block = candidate(ancestry, params, alice.owner(), {payment, child}, 5);
    const OutPoint reward{transaction_id(block.transactions.front()), 0};
    const OutPoint final{transaction_id(child), 0};
    LedgerDelta expected;
    expected.spent = {{source_a, coin_a}, {source_b, coin_b}};
    expected.created = {{reward, Coin{block.transactions.front().outputs.front(), 3, true}},
                        {final, Coin{child.outputs.front(), 3, false}}};
    expected.transaction_ids = {reward.txid, intermediate.txid, final.txid};

    view.reset();
    require(check_transaction(payment, view, 3, params) == 3, "custom view verifies a multiple-input payment");
    const auto transaction_reads = view.query_count();
    require(check_transaction(payment, parent, 3, params) == 3 &&
            check_transaction(payment, ledger_view, 3, params) == 3,
            "Ledger and CoinView entry points use the same transaction rules");
    view.reset();
    require(validate_block_delta(block, ancestry, view, params, now) == expected,
            "custom view preserves exact parent undo coins and same-block spend cancellation");
    const auto block_reads = view.query_count();
    const auto bounded_reads = view.reads;
    require(view.reads[0] <= 6 && view.reads[1] <= 3 * block.transactions.size() && view.reads[2] == 0,
            "block validation uses point lookups bounded by its inputs, outputs, and transaction count");
    require(std::count(view.coin_queries.begin(), view.coin_queries.end(), source_a) == 1 &&
            std::count(view.coin_queries.begin(), view.coin_queries.end(), source_b) == 1,
            "staging retains validated input values without rereading the parent");
    require(validate_block_delta(block, ancestry, parent, params, now) == expected &&
            validate_block_delta(block, ancestry, ledger_view, params, now) == expected,
            "Ledger and CoinView block entry points agree with fixture-derived changes");
    require(parent == parent_before && view.records == records_before && view.history == history_before,
            "successful view validation leaves both backing states unchanged");

    const auto fail_each_read = [&](auto operation, std::size_t count) {
        require(count != 0, "read-failure sweep has lookup sites");
        for (std::size_t index = 1; index <= count; ++index) {
            view.reset(index);
            bool caught = false;
            try {
                operation();
            } catch (const CoinViewError& error) {
                caught = std::string_view(error.what()) == "injected coin-view read failure";
            }
            require(caught && view.query_count() == index,
                    "every backing read failure propagates with its operational type and message");
            require(parent == parent_before && view.records == records_before && view.history == history_before,
                    "failed view validation leaves backing state unchanged");
        }
        view.reset();
    };
    std::optional<Amount> fee_result;
    fail_each_read([&] { fee_result = check_transaction(payment, view, 3, params); }, transaction_reads);
    require(!fee_result, "lookup failure exposes no transaction result");
    std::optional<LedgerDelta> delta_result;
    fail_each_read([&] { delta_result = validate_block_delta(block, ancestry, view, params, now); }, block_reads);
    require(!delta_result, "even a late lookup failure exposes no partial block delta");

    view.records.pop_back();
    rejects("authoritatively missing custom-view input", [&] {
        (void)check_transaction(payment, view, 3, params);
    }, "missing or spent");
    view.records.push_back(records_before.back());
    view.history.push_back(intermediate.txid);
    rejects("custom-view transaction replay", [&] {
        (void)validate_block_delta(block, ancestry, view, params, now);
    }, "chain history");
    view.history.pop_back();
    auto invalid = block;
    invalid.transactions.back().inputs.front().signature.front() ^= 1;
    remine(invalid, params);
    rejects("late signature failure through custom view", [&] {
        (void)validate_block_delta(invalid, ancestry, view, params, now);
    }, "signature");
    require(view.records == records_before && view.history == history_before,
            "consensus-invalid custom-view candidates leave backing state unchanged");

    FixtureCoinView empty_view;
    const Ledger empty_ledger;
    require(validate_block_delta(genesis, {}, empty_view, params, now) == LedgerDelta{} &&
            validate_block_delta(genesis, {}, empty_ledger, params, now) == LedgerDelta{},
            "both APIs accept exact genesis against a completely empty ledger");
    for (const bool has_coin : {false, true}) {
        Ledger nonempty;
        FixtureCoinView nonempty_view;
        if (has_coin) {
            nonempty.coins.emplace(source_a, coin_a);
            nonempty_view.records.emplace_back(source_a, coin_a);
        } else {
            nonempty.transaction_ids.insert(source_a.txid);
            nonempty_view.history.push_back(source_a.txid);
        }
        const LedgerCoinView adapter(nonempty);
        require(!adapter.empty() && !nonempty_view.empty(),
                "either UTXOs or historical identifiers make a genesis parent nonempty");
        rejects("nonempty Ledger genesis parent", [&] {
            (void)validate_block_delta(genesis, {}, nonempty, params, now);
        }, "configured genesis");
        rejects("nonempty custom-view genesis parent", [&] {
            (void)validate_block_delta(genesis, {}, nonempty_view, params, now);
        }, "configured genesis");
    }
    empty_view.reset(1);
    bool empty_failed = false;
    try {
        (void)validate_block_delta(genesis, {}, empty_view, params, now);
    } catch (const CoinViewError& error) {
        empty_failed = std::string_view(error.what()) == "injected coin-view read failure";
    }
    require(empty_failed && empty_view.reads[2] == 1,
            "genesis emptiness read failure propagates instead of accepting or rejecting consensus");

    // This store uses linear searches. Count consensus queries here, without
    // making a claim about lookup latency or the backing store's total memory.
    FixtureCoinView growing = view;
    const auto unrelated_owner = alice.owner();
    std::size_t populated = 0;
    for (const std::size_t unrelated : {0U, 1024U, 16'384U}) {
        for (; populated < unrelated; ++populated) {
            Hash id{};
            id.front() = 0xa5;
            const auto value = static_cast<std::uint32_t>(populated + 1);
            for (unsigned byte = 0; byte < 4; ++byte)
                id[id.size() - 1 - byte] = static_cast<Byte>(value >> (8 * byte));
            growing.records.emplace_back(OutPoint{id, 0}, Coin{{1, ML_DSA_65, unrelated_owner}, 1, false});
            growing.history.push_back(id);
        }
        growing.reset();
        require(validate_block_delta(block, ancestry, growing, params, now) == expected,
                "unrelated coins and history leave the validated delta unchanged");
        require(growing.reads == bounded_reads,
                "lookup counts do not grow with unrelated parent coins or transaction history");
    }
}

void target_tests() {
    Hash one{};
    one.back() = 1;
    require(target_from_bits(0x01010000U) == one, "compact target one");
    require(bits_from_target(one) == 0x01010000U, "encode target one");
    Hash high{};
    high.front() = 0x80;
    require(bits_from_target(high) == 0x31008000U, "sign-padding target encoding");
    require(target_from_bits(0x31008000U) == high, "384-bit sign-padding decoding");
    for (auto bits : {0U, 0x01810000U, 0x01000001U, 0x02000100U,
                      0x03000001U, 0x31010000U, 0xff7fffffU}) {
        rejects("invalid compact target", [&] { (void)target_from_bits(bits); });
    }
    rejects("zero target encoder", [&] { (void)bits_from_target(Hash{}); });
    for (auto bits : {0x01010000U, 0x02012300U, 0x03012345U,
                      0x300fffffU, 0x31008000U, 0x3100ffffU}) {
        require(bits_from_target(target_from_bits(bits)) == bits, "canonical target round trip");
    }

    Work expected{};
    expected[16] = 0x80;
    require(block_work(0x01010000U) == expected, "work for target one is 2^383");
    expected.fill(0);
    std::fill(expected.begin() + 16, expected.end(), Byte{0x55});
    require(block_work(0x01020000U) == expected, "work is floor division, target two");
    Work left{};
    Work right{};
    left.back() = 255;
    right.back() = 1;
    const auto sum = add_work(left, right);
    require(sum[62] == 1 && sum[63] == 0, "chain work carry");
    left.fill(255);
    rejects("chain work overflow", [&] { (void)add_work(left, right); }, "overflow");
}

void difficulty_tests() {
    ConsensusParams params;
    params.no_retarget = false;
    params.retarget_interval = 4;
    params.target_spacing = 10;
    std::vector<BlockHeader> ancestry(4);
    for (std::size_t index = 0; index < ancestry.size(); ++index) {
        ancestry[index].height = index;
        ancestry[index].timestamp = 100 + index * 10;
        ancestry[index].bits = 0x30010000U;
    }
    ancestry.back().timestamp = 140;
    require(required_bits(ancestry, params) == 0x30010000U, "unchanged target at expected timespan");
    ancestry.back().timestamp = 100;
    require(required_bits(ancestry, params) == 0x2f400000U, "fourfold harder clamp");
    ancestry.back().timestamp = 1000;
    require(required_bits(ancestry, params) == 0x30040000U, "fourfold easier clamp");
    ancestry.back().bits = params.pow_limit_bits;
    require(required_bits(ancestry, params) == params.pow_limit_bits, "retarget capped at pow limit");
    ancestry.back().bits = 0x3001ffffU;
    ancestry.back().timestamp = 150;
    require(required_bits(ancestry, params) == 0x30027ffeU, "full precision then compact rounding");
    ancestry.back().bits = 0x01010000U;
    ancestry.back().timestamp = 100;
    require(required_bits(ancestry, params) == 0x01010000U, "target cannot become zero");
    ancestry.back().bits = 0x30010000U;
    params.no_retarget = true;
    require(required_bits(ancestry, params) == ancestry.back().bits, "regtest skips retarget");
    params.no_retarget = false;
    ancestry.pop_back();
    require(required_bits(ancestry, params) == ancestry.back().bits, "target retained between intervals");
    ancestry.back().height = 3;
    rejects("retarget with missing ancestor", [&] { (void)required_bits(ancestry, params); },
            "incomplete ancestry");
    params.retarget_interval = 0;
    rejects("zero retarget interval", [&] { (void)required_bits(ancestry, params); }, "parameters");
    params.retarget_interval = 4;
    params.target_spacing = 0;
    rejects("zero target spacing", [&] { (void)required_bits(ancestry, params); }, "parameters");

    ancestry.assign(12, BlockHeader{});
    for (std::size_t index = 0; index < ancestry.size(); ++index) {
        ancestry[index].timestamp = index + 1;
    }
    require(median_time(ancestry) == 7, "median considers only last eleven");
    require(median_time({}) == 0, "empty ancestry median");
    require(median_time({ancestry[0], ancestry[1]}) == 2, "upper median for early even count");
    params = ConsensusParams{};
    require(subsidy(0, params) == 0, "genesis creates no subsidy");
    require(subsidy(1, params) == 50 * COIN, "initial subsidy");
    require(subsidy(149, params) == 50 * COIN && subsidy(150, params) == 25 * COIN,
            "halving boundary");
    require(subsidy(64 * params.halving_interval, params) == 0, "bounded subsidy shift");
    params.halving_interval = 0;
    rejects("zero halving interval", [&] { (void)subsidy(1, params); }, "interval");
}

void transaction_and_block_tests() {
    require_crypto();
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    ConsensusParams params;
    params.coinbase_maturity = 2;
    const auto genesis = genesis_block(params);
    require(encode_block(genesis) == encode_block(genesis_block(params)), "deterministic genesis");
    require(valid_proof(genesis.header, params), "genesis proof");
    require(genesis.transactions.empty(), "genesis has no spendable output");
    const auto now = params.genesis_timestamp + 100'000;
    Ledger empty;
    require(validate_block(genesis, {}, empty, params, now) == empty, "exact genesis accepted");
    auto wrong_genesis = genesis;
    ++wrong_genesis.header.nonce;
    rejects("different genesis rejected",
            [&] { (void)validate_block(wrong_genesis, {}, empty, params, now); }, "configured genesis");

    std::vector<BlockHeader> ancestry{genesis.header};
    auto first = candidate(ancestry, params, alice.owner());
    auto ledger = validate_block(first, ancestry, empty, params, now);
    ancestry.push_back(first.header);
    const OutPoint first_reward{transaction_id(first.transactions[0]), 0};
    require(ledger.coins.at(first_reward).output.amount == 50 * COIN, "reward creates UTXO");
    const auto first_coin = ledger.coins.at(first_reward);
    auto payment = spend(first_reward, first_coin, alice, bob.owner());
    auto immature = ledger;
    rejects("immature coinbase",
            [&] { (void)apply_transaction(payment, immature, 2, params); }, "not matured");
    require(immature == ledger, "immature rejection is atomic");

    auto second = candidate(ancestry, params, alice.owner());
    ledger = validate_block(second, ancestry, ledger, params, now);
    ancestry.push_back(second.header);
    const auto before = ledger;
    const auto invalid_tx = [&](std::string_view label, const Transaction& tx,
                                std::string_view reason) {
        auto copy = before;
        rejects(label, [&] { (void)check_transaction(tx, before, 3, params); }, reason);
        rejects(label, [&] { (void)apply_transaction(tx, copy, 3, params); }, reason);
        require(copy == before, "rejected transaction preserves ledger");
    };

    auto changed = payment;
    changed.outputs[0].amount -= 1;
    invalid_tx("signature commits recipient amount", changed, "signature");
    changed = payment;
    changed.outputs[0].owner = alice.owner();
    invalid_tx("signature commits recipient owner", changed, "signature");
    changed = payment;
    changed.inputs[0].signature[0] ^= 1;
    invalid_tx("signature byte mutation", changed, "signature");
    changed = payment;
    changed.inputs[0].public_key = bob.public_key();
    invalid_tx("wrong public key", changed, "does not own");
    changed = payment;
    changed.inputs.push_back(changed.inputs[0]);
    invalid_tx("duplicate input inflation", changed, "duplicate");
    changed = payment;
    changed.inputs[0].previous.index = 2;
    invalid_tx("missing input", changed, "missing or spent");
    changed = payment;
    changed.outputs[0].amount = first_coin.output.amount + 1;
    invalid_tx("overspend", changed, "more than");
    changed = payment;
    changed.outputs[0].amount = MAX_MONEY + 1;
    invalid_tx("output beyond money range", changed, "MAX_MONEY");
    changed = payment;
    changed.outputs = {{MAX_MONEY, ML_DSA_65, bob.owner()}, {1, ML_DSA_65, bob.owner()}};
    invalid_tx("output total overflow", changed, "MAX_MONEY");
    changed = payment;
    changed.outputs[0].amount = 0;
    invalid_tx("zero output", changed, "invalid output");
    changed = payment;
    changed.outputs[0].owner = {};
    invalid_tx("zero owner commitment", changed, "invalid output");
    changed = payment;
    changed.outputs[0].scheme = 2;
    invalid_tx("unknown signature scheme", changed, "invalid output");
    changed = payment;
    changed.version = 2;
    invalid_tx("unknown transaction version", changed, "version");
    changed = payment;
    ++changed.network;
    invalid_tx("cross-network transaction", changed, "network");
    changed = payment;
    changed.lock_height = 4;
    invalid_tx("future lock height", changed, "lock height");
    changed = payment;
    changed.coinbase_nonce = 1;
    invalid_tx("regular coinbase metadata", changed, "coinbase fields");
    changed = payment;
    changed.inputs[0].sequence = 0;
    invalid_tx("unsupported sequence semantics", changed, "sequence");
    changed = payment;
    changed.inputs[0].signature.pop_back();
    invalid_tx("short signature", changed, "length");
    changed = payment;
    changed.inputs.clear();
    invalid_tx("empty regular inputs", changed, "requires inputs");
    changed = payment;
    changed.outputs.clear();
    invalid_tx("empty regular outputs", changed, "requires inputs");

    auto applied = before;
    require(check_transaction(payment, applied, 3, params) == 1 && applied == before,
            "read-only validation returns the fee without mutating the ledger");
    require(apply_transaction(payment, applied, 3, params) == 1, "valid ML-DSA spend and fee");
    require(!applied.coins.contains(first_reward), "spend removes old output");
    require(applied.coins.at(OutPoint{transaction_id(payment), 0}).output.owner == bob.owner(),
            "spend pays recipient");
    const auto after_payment = applied;
    rejects("historical transaction replay",
            [&] { (void)apply_transaction(payment, applied, 3, params); }, "already exists");
    require(applied == after_payment, "replay rejection is atomic");
    auto respend = spend(first_reward, first_coin, alice, alice.owner());
    rejects("double spend with different transaction",
            [&] { (void)apply_transaction(respend, applied, 3, params); }, "missing or spent");
    require(applied == after_payment, "double spend rejection is atomic");

    // Changing another input's referenced value must invalidate every signature.
    const OutPoint second_reward{transaction_id(second.transactions[0]), 0};
    const auto second_coin = before.coins.at(second_reward);
    Transaction combined;
    combined.inputs = {{first_reward, 0xffffffffU, alice.public_key(), {}},
                       {second_reward, 0xffffffffU, alice.public_key(), {}}};
    combined.outputs = {{first_coin.output.amount + second_coin.output.amount - 10,
                         ML_DSA_65, bob.owner()}};
    const std::vector<TxOutput> prevouts{first_coin.output, second_coin.output};
    for (std::size_t i = 0; i < combined.inputs.size(); ++i) {
        combined.inputs[i].signature = alice.sign(signing_message(combined, i, prevouts));
    }
    auto combined_view = before;
    require(apply_transaction(combined, combined_view, 4, params) == 10, "multiple signed inputs");
    auto altered_prevout = before;
    --altered_prevout.coins.at(second_reward).output.amount;
    const auto altered_before = altered_prevout;
    rejects("signature commits all previous amounts",
            [&] { (void)apply_transaction(combined, altered_prevout, 4, params); }, "signature");
    require(altered_prevout == altered_before, "previous-value rejection is atomic");
    auto excessive_inputs = before;
    excessive_inputs.coins.at(first_reward).output.amount = MAX_MONEY;
    excessive_inputs.coins.at(second_reward).output.amount = MAX_MONEY;
    rejects("input total overflow",
            [&] { (void)apply_transaction(combined, excessive_inputs, 4, params); }, "MAX_MONEY");

    auto third = candidate(ancestry, params, alice.owner(), {payment}, 1);
    const auto confirmed = validate_block(third, ancestry, before, params, now);
    require(confirmed.coins.at(OutPoint{transaction_id(third.transactions[0]), 0}).output.amount ==
                50 * COIN + 1, "miner may claim subsidy and fees");
    require(confirmed.coins.contains(OutPoint{transaction_id(payment), 0}), "block confirms payment");
    const auto invalid_block = [&](std::string_view label, const Block& block,
                                   std::string_view reason) {
        rejects(label, [&] { (void)validate_block(block, ancestry, before, params, now); }, reason);
        require(before == ledger, "rejected block preserves parent view");
    };
    auto invalid = third;
    ++invalid.transactions[0].outputs[0].amount;
    remine(invalid, params);
    invalid_block("excess coinbase reward", invalid, "exceeds subsidy");
    invalid = third;
    ++invalid.transactions[0].coinbase_height;
    remine(invalid, params);
    invalid_block("wrong coinbase height", invalid, "coinbase height");
    invalid = third;
    invalid.transactions.push_back(invalid.transactions[0]);
    remine(invalid, params);
    invalid_block("multiple coinbases", invalid, "coinbase");
    invalid = third;
    std::swap(invalid.transactions[0], invalid.transactions[1]);
    remine(invalid, params);
    invalid_block("misplaced coinbase", invalid, "first coinbase");
    invalid = third;
    invalid.transactions.push_back(payment);
    remine(invalid, params);
    invalid_block("duplicate transaction in block", invalid, "duplicate transaction");
    invalid = third;
    auto late_bad = spend(second_reward, second_coin, alice, bob.owner());
    late_bad.inputs[0].signature[0] ^= 1;
    invalid.transactions.push_back(late_bad);
    remine(invalid, params);
    invalid_block("late transaction failure", invalid, "not matured");
    invalid = third;
    invalid.header.timestamp = median_time(ancestry);
    mine_header(invalid.header, params);
    invalid_block("timestamp at median", invalid, "median time");
    invalid = third;
    invalid.header.timestamp = now + params.max_future_seconds + 1;
    mine_header(invalid.header, params);
    invalid_block("future timestamp", invalid, "future");
    invalid = third;
    ++invalid.header.height;
    invalid_block("wrong block height", invalid, "height or parent");
    invalid = third;
    invalid.header.previous[0] ^= 1;
    invalid_block("wrong parent", invalid, "height or parent");
    invalid = third;
    ++invalid.header.network;
    invalid_block("wrong block network", invalid, "network");
    invalid = third;
    invalid.header.version = 2;
    invalid_block("wrong block version", invalid, "version");
    invalid = third;
    invalid.header.bits = 0x300ffffeU;
    invalid_block("valid easier-claimed header format but wrong required bits", invalid, "difficulty");
    invalid = third;
    invalid.header.merkle[0] ^= 1;
    mine_header(invalid.header, params);
    invalid_block("wrong Merkle commitment", invalid, "commitment");
    invalid = third;
    invalid.transactions[0].outputs.clear();
    remine(invalid, params);
    require(validate_block(invalid, ancestry, before, params, now).coins.contains(
                OutPoint{transaction_id(payment), 0}), "miner may forfeit all reward");

    // Resource checks run before expensive signature verification.
    invalid = candidate(ancestry, params, alice.owner());
    Transaction oversized = payment;
    oversized.inputs.assign(MAX_INPUTS, payment.inputs[0]);
    for (std::size_t i = 0; i < 5; ++i) {
        oversized.inputs[0].previous.index = static_cast<std::uint32_t>(i);
        invalid.transactions.push_back(oversized);
    }
    invalid.header.merkle = {}; // Rejection precedes commitment and signature checks.
    mine_header(invalid.header, params);
    invalid_block("block signature budget", invalid, "signature limit");
    invalid = candidate(ancestry, params, alice.owner());
    oversized = payment;
    oversized.outputs.assign(MAX_OUTPUTS, TxOutput{1, ML_DSA_65, bob.owner()});
    for (std::size_t i = 0; i < 370; ++i) {
        oversized.inputs[0].previous.index = static_cast<std::uint32_t>(i);
        invalid.transactions.push_back(oversized);
    }
    invalid.header.merkle = {};
    mine_header(invalid.header, params);
    invalid_block("block byte budget", invalid, "byte limit");

    auto invalid_proof = genesis.header;
    invalid_proof.bits = 0;
    require(!valid_proof(invalid_proof, params), "zero proof target rejected");
    invalid_proof.bits = 0x301fffffU;
    require(!valid_proof(invalid_proof, params), "target beyond limit rejected");
    invalid_proof.bits = params.pow_limit_bits;
    rejects("bounded mining", [&] { mine_header(invalid_proof, params, 0); }, "attempt limit");

    // No zero-value output is needed when issuance has ended.
    auto exhausted_params = params;
    exhausted_params.halving_interval = 1;
    auto high_ancestry = ancestry;
    high_ancestry.back().height = 63;
    auto no_reward = candidate(high_ancestry, exhausted_params, alice.owner());
    require(no_reward.transactions[0].outputs.empty(), "zero subsidy uses empty coinbase outputs");
    require(validate_block(no_reward, high_ancestry, before, exhausted_params, now).coins == before.coins,
            "zero subsidy block preserves UTXOs");
    auto far_future = third;
    far_future.header.timestamp = std::numeric_limits<std::uint64_t>::max();
    mine_header(far_future.header, params);
    require(!validate_block(far_future, ancestry, before, params,
                            std::numeric_limits<std::uint64_t>::max()).coins.empty(),
            "future-time comparison cannot overflow");
}
void require_unchanged(const Chain& chain, const Chain& before, const Hash& rejected) {
    require(chain.tip() == before.tip() && chain.work() == before.work() &&
            chain.ledger() == before.ledger() && chain.arrival_order() == before.arrival_order(),
            "failed block acceptance preserves the selected ledger and block order");
    require(!chain.contains(rejected), "failed block acceptance publishes no entry");
    for (std::uint64_t height = 0; height <= before.tip_header().height; ++height)
        require(chain.active_id(height) == before.active_id(height),
                "failed block acceptance preserves every active identifier");
}

void require_selected_view(const ChainUpdate& update, const Ledger& expected, std::uint64_t height) {
    require(update.selected_height == height, "prospective view reports the selected height");
    require(update.selected_view.empty() == (expected.coins.empty() && expected.transaction_ids.empty()),
            "prospective emptiness includes both coins and transaction history");
    for (const auto& [point, coin] : expected.coins)
        require(update.selected_view.coin(point) == coin, "prospective coin matches the independently specified state");
    for (const auto& id : expected.transaction_ids)
        require(update.selected_view.contains_transaction(id), "prospective history includes the specified transaction");
}

void selected_history_view_test() {
    ConsensusParams params;
    Chain chain(params);
    const auto now = params.genesis_timestamp + 100'000;
    Hash owner{};
    owner.back() = 1;
    Ledger expected;
    for (std::uint64_t height = 1; height <= 2; ++height) {
        auto block = candidate(chain.validation_ancestry(chain.tip()), params, owner);
        block.transactions.front().outputs.clear();
        remine(block, params);
        const auto id = transaction_id(block.transactions.front());
        expected.transaction_ids.insert(id);
        chain.add_persistent(block, now, [&](const ChainUpdate& update) {
            require_selected_view(update, expected, height);
            require(!update.selected_view.coin({id, 0}) && !update.selected_view.empty(),
                    "empty-coinbase prospective state retains history without inventing a coin");
        });
    }
    const auto current = chain.tip();
    auto side = candidate(chain.validation_ancestry(chain.genesis_id()), params, owner);
    side.transactions.front().coinbase_nonce = 1;
    remine(side, params);
    const auto side_reward = transaction_id(side.transactions.front());
    chain.add_persistent(side, now, [&](const ChainUpdate& update) {
        require(!update.tip_changed && update.entry.header.height == 1 && chain.tip() == current,
                "losing fixture has a different height from the selected tip");
        require_selected_view(update, expected, 2);
        require(!update.selected_view.coin({side_reward, 0}) &&
                !update.selected_view.contains_transaction(side_reward),
                "losing branch exposes current selected coins and history, not its candidate state");
    });
    require(chain.tip() == current && chain.ledger() == expected, "losing view leaves the selected ledger unchanged");
}

void sparse_validation_tests() {
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Chain chain(params);
    const auto first = candidate(chain.validation_ancestry(chain.tip()), params, alice.owner());
    chain.add(first, now);
    chain.add(candidate(chain.validation_ancestry(chain.tip()), params, alice.owner()), now);
    const auto before = chain;
    const auto ancestry = chain.validation_ancestry(chain.tip());
    const OutPoint original{transaction_id(first.transactions.front()), 0};
    const auto original_coin = chain.ledger().coins.at(original);
    const auto payment = spend(original, original_coin, alice, bob.owner());
    const OutPoint intermediate{transaction_id(payment), 0};
    const Coin intermediate_coin{payment.outputs.front(), 3, false};
    const auto child = spend(intermediate, intermediate_coin, bob, alice.owner());
    const auto block = candidate(ancestry, params, alice.owner(), {payment, child}, 2);
    const auto id = block_id(block.header);
    const OutPoint reward{transaction_id(block.transactions.front()), 0};
    const OutPoint final{transaction_id(child), 0};

    // These expected values come from the fixture, independently of the sparse
    // validator and the compatibility materializer that now shares its rules.
    LedgerDelta expected;
    expected.spent.emplace(original, original_coin);
    expected.created.emplace(reward, Coin{block.transactions.front().outputs.front(), 3, true});
    expected.created.emplace(final, Coin{child.outputs.front(), 3, false});
    expected.transaction_ids = {reward.txid, intermediate.txid, final.txid};
    require(validate_block_delta(block, ancestry, chain.ledger(), params, now) == expected,
            "sparse delta retains only parent spends, unspent creations, and every transaction identifier");
    require(chain.ledger() == before.ledger(), "successful sparse validation leaves its parent unchanged");
    auto resulting = before.ledger();
    resulting.coins.erase(original);
    resulting.coins.emplace(reward, Coin{block.transactions.front().outputs.front(), 3, true});
    resulting.coins.emplace(final, Coin{child.outputs.front(), 3, false});
    resulting.transaction_ids.insert(reward.txid);
    resulting.transaction_ids.insert(intermediate.txid);
    resulting.transaction_ids.insert(final.txid);
    require(validate_block(block, ancestry, chain.ledger(), params, now) == resulting,
            "compatibility validation materializes the expected complete ledger");

    const auto invalid = [&](std::string_view label, const Block& rejected, std::string_view reason) {
        rejects(label, [&] { (void)validate_block_delta(rejected, ancestry, chain.ledger(), params, now); },
                reason);
        bool persisted = false;
        rejects(label, [&] {
            chain.add_persistent(rejected, now, [&](const ChainUpdate&) { persisted = true; });
        }, reason);
        require(!persisted, "invalid sparse block never reaches persistence");
        require_unchanged(chain, before, block_id(rejected.header));
    };
    auto bad_signature = block;
    bad_signature.transactions.back().inputs.front().signature.front() ^= 1;
    remine(bad_signature, params);
    invalid("late signature failure after an accepted in-block parent", bad_signature, "signature");
    invalid("forward spend of a later transaction", candidate(ancestry, params, alice.owner(),
            {child, payment}, 2), "missing or spent");
    const auto repeat_child = spend(intermediate, intermediate_coin, bob, bob.owner(), 2);
    invalid("double spend of a consumed in-block output", candidate(ancestry, params, alice.owner(),
            {payment, child, repeat_child}, 4), "missing or spent");
    const auto repeat_parent = spend(original, original_coin, alice, alice.owner(), 2);
    invalid("double spend of a consumed parent output", candidate(ancestry, params, alice.owner(),
            {payment, child, repeat_parent}, 4), "missing or spent");

    auto zero_maturity = params;
    zero_maturity.coinbase_maturity = 0;
    auto current_reward = candidate(ancestry, zero_maturity, alice.owner(), {}, 1);
    const OutPoint current_point{transaction_id(current_reward.transactions.front()), 0};
    const Coin current_coin{current_reward.transactions.front().outputs.front(), 3, true};
    current_reward.transactions.push_back(spend(current_point, current_coin, alice, bob.owner()));
    remine(current_reward, zero_maturity);
    rejects("current coinbase remains unavailable even with zero maturity", [&] {
        (void)validate_block_delta(current_reward, ancestry, chain.ledger(), zero_maturity, now);
    }, "missing or spent");
    require(chain.ledger() == before.ledger(), "current-coinbase rejection leaves its parent unchanged");

    bool reached_persistence = false;
    rejects("sparse persistence failure", [&] {
        chain.add_persistent(block, now, [&](const ChainUpdate& update) {
            reached_persistence = true;
            require(update.id == id && update.entry.resident_delta() == expected && update.tip_changed,
                    "persistence receives the complete owned delta");
            require_selected_view(update, resulting, 3);
            require(!update.selected_view.coin(original) && !update.selected_view.coin(intermediate) &&
                    update.selected_view.contains_transaction(intermediate.txid),
                    "prospective net state hides consumed outputs but preserves their transaction history");
            require_unchanged(chain, before, id);
            throw Error("injected sparse persistence failure");
        });
    }, "injected sparse persistence failure");
    require(reached_persistence, "valid sparse block reaches persistence");
    require_unchanged(chain, before, id);

    // Each attempt fails one C++ allocation later. Scope unwinds before any
    // assertion or error formatting, and the callback itself does not allocate.
    bool completed = false;
    std::size_t injected_failures = 0;
    for (std::size_t budget = 0; budget < 2048; ++budget) {
        auto trial = before;
        bool persisted = false;
        bool failed = false;
        try {
            allocation_fault::Scope fault(budget);
            trial.add_persistent(block, now, [&](const ChainUpdate&) { persisted = true; });
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        if (failed) {
            ++injected_failures;
            require(!persisted, "allocation failure occurs before the durability callback");
            require_unchanged(trial, before, id);
        } else {
            require(persisted && trial.tip() == id && trial.ledger() == resulting &&
                    *trial.delta(id) == expected, "allocation sweep finishes with the expected state");
            completed = true;
            break;
        }
    }
    require(completed && injected_failures != 0, "allocation sweep covers failures and a successful retry");

    bool old_state_visible = false;
    std::optional<Coin> retained_selected_coin;
    ChainChange change;
    {
        allocation_fault::Scope fault(std::numeric_limits<std::size_t>::max());
        change = chain.add_persistent(block, now, [&](const ChainUpdate& update) {
            old_state_visible = chain.tip() == before.tip() && chain.ledger() == before.ledger() &&
                                !chain.contains(id) && update.entry.resident_delta() == expected;
            require_selected_view(update, resulting, 3);
            retained_selected_coin = update.selected_view.coin(final);
            fault.forbid_more();
        });
    }
    require(old_state_visible && change.added && change.tip_changed,
            "persistence sees the old state and successful publication needs no C++ allocations");
    require(chain.ledger() == resulting && *chain.delta(id) == expected,
            "publication retains the full undo delta and the exact resulting ledger");
    require(retained_selected_coin == resulting.coins.at(final),
            "owning result survives the prospective view and selected-state publication");

    // Reorganize away from both in-block spends. Undo must restore the original
    // parent coin without inventing the intermediate output.
    const auto fork = candidate(ancestry, params, bob.owner());
    const auto fork_id = block_id(fork.header);
    require(!chain.add(fork, now).tip_changed, "equal-work sparse fork remains inactive");
    const auto extension = candidate(chain.validation_ancestry(fork_id), params, bob.owner());
    const auto extension_id = block_id(extension.header);
    const auto before_reorg = chain;
    rejects("sparse reorganization persistence failure", [&] {
        chain.add_persistent(extension, now, [&](const ChainUpdate& update) {
            require(update.selected_height == 4 && update.selected_view.coin(original) == original_coin &&
                    !update.selected_view.coin(intermediate) && !update.selected_view.coin(final) &&
                    !update.selected_view.contains_transaction(intermediate.txid) &&
                    !update.selected_view.contains_transaction(final.txid),
                    "winning fork view restores parent coins and removes disconnected transaction history");
            require_unchanged(chain, before_reorg, extension_id);
            throw Error("injected sparse reorganization failure");
        });
    }, "injected sparse reorganization failure");
    require_unchanged(chain, before_reorg, extension_id);
    auto fork_result = before.ledger();
    for (const auto* fork_block : {&fork, &extension}) {
        const auto& coinbase = fork_block->transactions.front();
        const auto coinbase_id = transaction_id(coinbase);
        fork_result.coins.emplace(OutPoint{coinbase_id, 0},
                                 Coin{coinbase.outputs.front(), fork_block->header.height, true});
        fork_result.transaction_ids.insert(coinbase_id);
    }
    {
        allocation_fault::Scope fault(std::numeric_limits<std::size_t>::max());
        change = chain.add_persistent(extension, now, [&](const ChainUpdate& update) {
            require_selected_view(update, fork_result, 4);
            fault.forbid_more();
        });
    }
    require(change.tip_changed && chain.ledger() == fork_result,
            "sparse reorganization restores exactly the fixture's parent coins without postcommit allocation");
    require(*chain.delta(id) == expected, "reorganization retains the original block's undo delta");
}

void active_tip_allocation_bound_test() {
    ConsensusParams params;
    Chain chain(params);
    const auto now = params.genesis_timestamp + 100'000;
    Hash owner{};
    owner.back() = 1;
    for (unsigned height = 1; height <= 64; ++height) {
        auto block = candidate(chain.validation_ancestry(chain.tip()), params, owner);
        block.transactions.front().outputs.assign(128, TxOutput{subsidy(height, params) / 128,
                                                               ML_DSA_65, owner});
        remine(block, params);
        chain.add(block, now);
    }
    require(chain.ledger().coins.size() == 8192, "large ledger fixture contains untouched outputs");
    const auto block = candidate(chain.validation_ancestry(chain.tip()), params, owner);
    const auto untouched = *chain.ledger().coins.begin();
    const OutPoint reward{transaction_id(block.transactions.front()), 0};
    bool failed = false;
    bool selected = false;
    try {
        // This loose budget permits ordinary block work but cannot copy the
        // 8,192 untouched map nodes. It does not depend on elapsed time.
        allocation_fault::Scope fault(2048);
        chain.add_persistent(block, now, [&](const ChainUpdate& update) {
            selected = update.selected_height == 65 && update.selected_view.coin(untouched.first) == untouched.second &&
                       update.selected_view.coin(reward) == Coin{block.transactions.front().outputs.front(), 65, true} &&
                       update.selected_view.contains_transaction(reward.txid) && !update.selected_view.empty();
        });
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    require(!failed && selected && chain.tip() == block_id(block.header) && chain.ledger().coins.size() == 8193,
            "active-tip acceptance does not allocate a copy of the untouched ledger");
}

void require_active_index(const Chain& chain, const std::vector<Hash>& expected) {
    require(chain.genesis_id() == expected.front(), "active index preserves genesis");
    require(chain.tip_header().height == expected.size() - 1 && chain.tip() == expected.back(),
            "active index agrees with selected height and tip");
    for (std::size_t height = 0; height < expected.size(); ++height) {
        require(chain.active_id(height) == expected[height], "active identifier matches expected branch");
        require(chain.is_active(expected[height]), "active membership includes each selected block");
    }
    require(!chain.is_active(Hash{}), "unknown identifier is not active");
    rejects("active lookup beyond tip", [&] { (void)chain.active_id(expected.size()); }, "outside");
    rejects("active lookup at maximum height", [&] {
        (void)chain.active_id(std::numeric_limits<std::uint64_t>::max());
    }, "outside");
}

void active_index_tests() {
    ConsensusParams params;
    Chain chain(params);
    const auto now = params.genesis_timestamp + 100'000;
    Hash owner{};
    owner.back() = 1;
    auto other = owner;
    other.back() = 2;
    std::vector<CachedBlock> cached;
    const auto remember = [&](const Block& block) {
        const auto& entry = chain.entry(block_id(block.header));
        cached.push_back(CachedBlock{block, entry.work, *chain.delta(block_id(block.header))});
    };
    std::vector<Hash> original{chain.tip()};
    require_active_index(chain, original);
    for (std::uint64_t height = 1; height <= 63; ++height) {
        const auto block = candidate(chain.validation_ancestry(chain.tip()), params, owner);
        require(chain.add(block, now).tip_changed, "active index grows with the selected chain");
        remember(block);
        original.push_back(block_id(block.header));
    }
    require_active_index(chain, original);

    std::vector<Hash> fork(original.begin(), original.begin() + 8);
    while (fork.size() < original.size()) {
        const auto block = candidate(chain.validation_ancestry(fork.back()), params, other);
        require(!chain.add(block, now).tip_changed, "equal or lower work preserves the original index");
        remember(block);
        fork.push_back(block_id(block.header));
        require(!chain.is_active(fork.back()), "side-branch identifier is not active at the same height");
    }
    require_active_index(chain, original);

    // This extension crosses a capacity boundary and replaces a deep suffix.
    // The persistence callback must observe the complete old index.
    const auto extension = candidate(chain.validation_ancestry(fork.back()), params, other);
    const auto arrivals = chain.arrival_order();
    bool attempted = false;
    rejects("active index persistence failure", [&] {
        chain.add_persistent(extension, now, [&](const ChainUpdate& update) {
            attempted = true;
            require(update.tip_changed && update.disconnect.size() == 56 && update.connect.size() == 56,
                    "deep reorganization has the expected suffixes");
            require_active_index(chain, original);
            throw Error("injected index persistence failure");
        });
    }, "injected index persistence failure");
    require(attempted && chain.arrival_order() == arrivals && !chain.contains(block_id(extension.header)),
            "failed persistence publishes neither the block nor its active index");
    require_active_index(chain, original);

    auto invalid = extension;
    ++invalid.transactions.front().outputs.front().amount;
    remine(invalid, params);
    attempted = false;
    rejects("invalid block preserves active index", [&] {
        chain.add_persistent(invalid, now, [&](const ChainUpdate&) { attempted = true; });
    }, "exceeds subsidy");
    require(!attempted, "invalid index update never reaches persistence");
    require_active_index(chain, original);

    require(chain.add(extension, now).tip_changed, "retry publishes the deep fork index");
    remember(extension);
    fork.push_back(block_id(extension.header));
    require_active_index(chain, fork);
    for (std::size_t height = 8; height < original.size(); ++height)
        require(!chain.is_active(original[height]), "disconnected suffix leaves the active index");

    for (unsigned i = 0; i < 2; ++i) {
        const auto block = candidate(chain.validation_ancestry(original.back()), params, owner);
        require(chain.add(block, now).tip_changed == (i == 1), "original branch wins only after exceeding work");
        remember(block);
        original.push_back(block_id(block.header));
        require_active_index(chain, i == 0 ? fork : original);
    }
    require(!chain.is_active(fork.back()), "reverse reorganization removes the former tip");

    const CachedBlockSource source = [&](const CachedBlockConsumer& consume) {
        for (const auto& record : cached) consume(record);
    };
    Chain restored(params);
    restored.restore_cached(source, chain.tip(), chain.ledger());
    require_active_index(restored, original);
    require(!restored.is_active(fork.back()), "cached restoration retains inactive branch distinction");
    rejects("wrong cached selected tip preserves active index", [&] {
        restored.restore_cached(source, fork.back(), chain.ledger());
    }, "selected tip");
    require_active_index(restored, original);

    const auto before = restored;
    std::size_t consumed = 0;
    rejects("late corrupt streamed record preserves the destination", [&] {
        restored.restore_cached([&](const CachedBlockConsumer& consume) {
            for (std::size_t index = 0; index < cached.size(); ++index) {
                auto record = cached[index];
                if (index + 1 == cached.size()) record.work.back() ^= 1;
                ++consumed;
                consume(std::move(record));
            }
        }, chain.tip(), chain.ledger());
    }, "cumulative work");
    require(consumed == cached.size() && restored.tip() == before.tip() &&
            restored.work() == before.work() && restored.ledger() == before.ledger() &&
            restored.arrival_order() == before.arrival_order(),
            "streamed restoration publishes nothing before every record passes");
    require_active_index(restored, original);
    rejects("late source failure preserves the destination", [&] {
        restored.restore_cached([&](const CachedBlockConsumer& consume) {
            source(consume);
            throw Error("injected streamed source failure");
        }, chain.tip(), chain.ledger());
    }, "injected streamed source failure");
    require(restored.ledger() == before.ledger() && restored.arrival_order() == before.arrival_order(),
            "source failure leaves restored coins and arrival order unchanged");
    require_active_index(restored, original);
}

void shorter_active_index_test() {
    ConsensusParams params;
    params.no_retarget = false;
    params.retarget_interval = 2;
    params.target_spacing = 10;
    Chain chain(params);
    const auto start = params.genesis_timestamp;
    const auto now = start + 100'000;
    Hash owner{};
    owner.back() = 1;
    const auto dated = [&](const Hash& parent, std::uint64_t timestamp) {
        auto block = candidate(chain.validation_ancestry(parent), params, owner);
        block.header.timestamp = timestamp;
        remine(block, params);
        return block;
    };
    std::vector<Hash> slow{chain.genesis_id()};
    for (std::uint64_t height = 1; height <= 3; ++height) {
        const auto block = dated(slow.back(), start + height * 80);
        chain.add(block, now);
        slow.push_back(block_id(block.header));
    }
    const auto slow_work = chain.work();
    require_active_index(chain, slow);
    const auto first = dated(slow.front(), start + 1);
    require(!chain.add(first, now).tip_changed, "shorter prefix leaves the active index unchanged");
    std::vector<Hash> fast{slow.front(), block_id(first.header)};
    const auto second = dated(fast.back(), start + 2);
    require(chain.add(second, now).tip_changed && chain.work() > slow_work,
            "shorter branch replaces active index by cumulative work");
    fast.push_back(block_id(second.header));
    require_active_index(chain, fast);
    for (std::size_t height = 1; height < slow.size(); ++height)
        require(!chain.is_active(slow[height]), "shorter winning branch excludes every replaced block");
}

void testnet_v1_identity_test() {
    const auto params = testnet_v1_params();
    const auto genesis = genesis_block(params);
    require(genesis.transactions.empty() && genesis.header.merkle == testnet_v1_rules_hash() &&
            validate_block(genesis, {}, Ledger{}, params, params.genesis_timestamp) == Ledger{},
            "testnet-v1 genesis commits its rules and has no spendable outputs");
    auto altered = genesis;
    altered.header.merkle = merkle_root(altered.transactions);
    rejects("testnet-v1 genesis without rules commitment", [&] {
        (void)validate_block(altered, {}, Ledger{}, params, params.genesis_timestamp);
    }, "configured genesis");
    auto changed = params;
    changed.asert->half_life += 1;
    rejects("testnet-v1 rejects changed half-life", [&] { (void)Chain(changed); }, "parameters are fixed");
    changed = params;
    changed.coinbase_maturity += 1;
    rejects("testnet-v1 rejects changed maturity", [&] { (void)Chain(changed); }, "parameters are fixed");
}
} // namespace

int main() {
    try {
        target_tests();
        difficulty_tests();
        transaction_and_block_tests();
        coin_view_tests();
        selected_history_view_test();
        sparse_validation_tests();
        active_tip_allocation_bound_test();
        active_index_tests();
        shorter_active_index_test();
        testnet_v1_identity_test();
        std::cout << "consensus: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
