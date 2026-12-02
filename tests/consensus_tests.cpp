// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/chain.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <iostream>
#include <limits>
#include <string_view>

namespace {
using namespace cupid;
std::size_t checks = 0;

void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}

template<class Function>
void rejects(std::string_view label, Function function, std::string_view reason = {}) {
    try {
        function();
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
    std::vector<Hash> original{chain.tip()};
    require_active_index(chain, original);
    for (std::uint64_t height = 1; height <= 63; ++height) {
        const auto block = candidate(chain.validation_ancestry(chain.tip()), params, owner);
        require(chain.add(block, now).tip_changed, "active index grows with the selected chain");
        original.push_back(block_id(block.header));
    }
    require_active_index(chain, original);

    std::vector<Hash> fork(original.begin(), original.begin() + 8);
    while (fork.size() < original.size()) {
        const auto block = candidate(chain.validation_ancestry(fork.back()), params, other);
        require(!chain.add(block, now).tip_changed, "equal or lower work preserves the original index");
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
    fork.push_back(block_id(extension.header));
    require_active_index(chain, fork);
    for (std::size_t height = 8; height < original.size(); ++height)
        require(!chain.is_active(original[height]), "disconnected suffix leaves the active index");

    for (unsigned i = 0; i < 2; ++i) {
        const auto block = candidate(chain.validation_ancestry(original.back()), params, owner);
        require(chain.add(block, now).tip_changed == (i == 1), "original branch wins only after exceeding work");
        original.push_back(block_id(block.header));
        require_active_index(chain, i == 0 ? fork : original);
    }
    require(!chain.is_active(fork.back()), "reverse reorganization removes the former tip");

    std::vector<ChainEntry> cached;
    for (const auto& id : chain.arrival_order()) cached.push_back(chain.entry(id));
    Chain restored(params);
    restored.restore_cached(cached, chain.tip(), chain.ledger());
    require_active_index(restored, original);
    require(!restored.is_active(fork.back()), "cached restoration retains inactive branch distinction");
    rejects("wrong cached selected tip preserves active index", [&] {
        restored.restore_cached(cached, fork.back(), chain.ledger());
    }, "selected tip");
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
} // namespace

int main() {
    try {
        target_tests();
        difficulty_tests();
        transaction_and_block_tests();
        active_index_tests();
        shorter_active_index_test();
        std::cout << "consensus: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
