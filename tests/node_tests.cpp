// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"

#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace {
using namespace cupid;
std::size_t checks = 0;

void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}

bool path_is(const BlockPath& path, std::initializer_list<Hash> expected) {
    if (path.size() != expected.size()) return false;
    std::uint64_t ordinal = 0;
    for (const auto& id : expected)
        if (path.at(ordinal++) != id) return false;
    return true;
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

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char name[] = "/tmp/cupidcoin-node-XXXXXX";
        const auto result = ::mkdtemp(name);
        if (!result) throw Error("cannot create test directory");
        path = result;
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    std::filesystem::path path;
};

Block next_block(const Chain& chain, const Hash& parent, const Hash& owner,
                 std::uint64_t time, std::uint64_t extra_nonce,
                 std::vector<Transaction> transactions = {}, Amount fees = 0) {
    Block block;
    const auto ancestry = chain.ancestry(parent);
    block.header.network = chain.params().network;
    block.header.previous = parent;
    block.header.height = ancestry.back().height + 1;
    block.header.timestamp = time;
    block.header.bits = required_bits(ancestry, chain.params());
    Transaction reward;
    reward.network = chain.params().network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    reward.coinbase_nonce = extra_nonce;
    const auto amount = subsidy(block.header.height, chain.params()) + fees;
    if (amount != 0) reward.outputs = {{amount, ML_DSA_65, owner}};
    block.transactions.push_back(reward);
    block.transactions.insert(block.transactions.end(), transactions.begin(), transactions.end());
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain.params());
    return block;
}

Transaction spend_coin(const OutPoint& point, const Coin& coin, const KeyPair& wallet,
                       const Hash& recipient, Amount fee = 1000) {
    Transaction tx;
    tx.inputs = {{point, 0xffffffffU, wallet.public_key(), {}}};
    tx.outputs = {{coin.output.amount - fee, ML_DSA_65, recipient}};
    tx.inputs[0].signature = wallet.sign(signing_message(tx, 0, {coin.output}));
    return tx;
}

void remine(Block& block, const ConsensusParams& params) {
    block.header.merkle = merkle_root(block.transactions);
    block.header.nonce = 0;
    mine_header(block.header, params);
}

void mempool_fee_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    const auto directory = base / "mempool-fees";
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES};
    Transaction low, middle, high;
    {
        Node node(directory, params, ChainstateMode::normal, limits);
        std::vector<OutPoint> rewards;
        for (std::uint64_t i = 0; i < 5; ++i) {
            const auto block = node.mine(alice.owner(), now + i);
            rewards.push_back({transaction_id(block.transactions.front()), 0});
        }
        const auto spend = [&](std::size_t i, Amount fee) {
            return spend_coin(rewards[i], node.chain().ledger().coins.at(rewards[i]), alice, bob.owner(), fee);
        };
        low = spend(0, 100);
        middle = spend(1, 200);
        high = spend(2, 300);
        node.submit(low);
        node.submit(middle);
        const auto equal = spend(3, 100);
        rejects("equal fee rate cannot displace an existing payment", [&] { node.submit(equal); });
        auto invalid = high;
        invalid.inputs[0].signature[0] ^= 1;
        rejects("invalid signature cannot evict existing payments", [&] { node.submit(invalid); }, "signature");
        const auto conflict = spend(0, 10'000);
        rejects("higher fee does not enable conflicting replacement", [&] { node.submit(conflict); }, "reserved");
        require(node.pending().size() == 2 && transaction_id(node.pending()[0]) == transaction_id(low) &&
                transaction_id(node.pending()[1]) == transaction_id(middle), "rejections preserve the full mempool");
        node.submit(high);
        require(node.pending().size() == 2 && transaction_id(node.pending()[0]) == transaction_id(middle) &&
                transaction_id(node.pending()[1]) == transaction_id(high), "higher fee rate evicts the lowest rate");
        require(node.submit(high) == transaction_id(high) && node.pending().size() == 2,
                "duplicate at capacity does not evict another transaction");
    }
    {
        Node node(directory, params, ChainstateMode::normal, limits);
        require(node.pending().size() == 2 && transaction_id(node.pending()[0]) == transaction_id(middle) &&
                transaction_id(node.pending()[1]) == transaction_id(high), "eviction survives restart");
        const auto block = node.mine(alice.owner(), now + 5);
        require(block.transactions.size() == 3 && transaction_id(block.transactions[1]) == transaction_id(high) &&
                transaction_id(block.transactions[2]) == transaction_id(middle), "miner orders by descending fee rate");
        require(block.transactions[0].outputs[0].amount == subsidy(block.header.height, params) + 500,
                "miner claims exactly the selected fees");
        require(node.pending().empty(), "mining clears selected payments");
        require(node.submit(low) == transaction_id(low), "eviction releases reserved inputs");
    }

    const auto byte_directory = base / "mempool-byte-fees";
    const auto single_bytes = encode_transaction(low).size() + 4;
    const MempoolLimits byte_limits{MAX_MEMPOOL_TXS, 4 + 2 * single_bytes};
    Node node(byte_directory, params, ChainstateMode::normal, byte_limits);
    std::vector<OutPoint> rewards;
    for (std::uint64_t i = 0; i < 5; ++i) {
        const auto block = node.mine(alice.owner(), now + i);
        rewards.push_back({transaction_id(block.transactions.front()), 0});
    }
    const auto& ledger = node.chain().ledger();
    const auto small = spend_coin(rewards[0], ledger.coins.at(rewards[0]), alice, bob.owner(), 100);
    const auto best = spend_coin(rewards[1], ledger.coins.at(rewards[1]), alice, bob.owner(), 300);
    const auto large = [&](Amount fee) {
        Transaction tx;
        std::vector<TxOutput> prevouts;
        Amount total = 0;
        for (const auto i : {2U, 3U}) {
            const auto& output = ledger.coins.at(rewards[i]).output;
            prevouts.push_back(output);
            total += output.amount;
            tx.inputs.push_back({rewards[i], 0xffffffffU, alice.public_key(), {}});
        }
        tx.outputs = {{total - fee, ML_DSA_65, bob.owner()}};
        for (std::size_t i = 0; i < tx.inputs.size(); ++i)
            tx.inputs[i].signature = alice.sign(signing_message(tx, i, prevouts));
        return tx;
    };
    node.submit(small);
    node.submit(best);
    const auto insufficient = large(400);
    const auto large_bytes = encode_transaction(insufficient).size() + 4;
    require(large_bytes > single_bytes && large_bytes <= 2 * single_bytes,
            "two-input payment needs both existing slots under the byte limit");
    rejects("larger absolute fee but lower fee rate cannot evict all required entries",
            [&] { node.submit(insufficient); });
    require(node.pending().size() == 2 && transaction_id(node.pending()[0]) == transaction_id(small) &&
            transaction_id(node.pending()[1]) == transaction_id(best), "failed multi-eviction is atomic");
    const auto valuable = large(1000);
    node.submit(valuable);
    require(node.pending().size() == 1 && transaction_id(node.pending()[0]) == transaction_id(valuable),
            "higher fee rate can evict multiple entries to satisfy the byte limit");
    require(read_file(byte_directory / "mempool.dat", MAX_MEMPOOL_BYTES).size() <= byte_limits.max_bytes,
            "persisted mempool respects its serialized byte budget");
}

void lifecycle_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 2;
    const auto now = params.genesis_timestamp + 100'000;
    const auto directory = base / "lifecycle";
    Hash expected_tip{};
    Work expected_work{};
    Ledger expected_ledger;
    Transaction payment;
    Hash payment_id{};
    {
        Node node(directory, params);
        require(node.balance(alice.owner()) == 0, "new node has zero balance");
        for (std::uint64_t i = 0; i < 3; ++i) node.mine(alice.owner(), now + i);
        require(node.balance(alice.owner()) == 150 * COIN, "three mined rewards");
        require(node.balance(alice.owner(), true) == 100 * COIN, "maturity uses next block height");
        rejects("exclusive data directory",
                [&] { Node competing(directory, params); }, "already open");
        payment = node.payment(alice, bob.owner(), COIN, 1000);
        payment_id = node.submit(payment);
        require(node.pending().size() == 1, "submitted payment is pending");
        require(node.submit(payment) == payment_id && node.pending().size() == 1,
                "duplicate submission is idempotent");
        const auto source = payment.inputs.front().previous;
        const auto conflict = spend_coin(source, node.chain().ledger().coins.at(source),
                                         alice, alice.owner());
        rejects("mempool double spend",
                [&] { (void)node.submit(conflict); }, "reserved");
        const Coin unconfirmed_coin{payment.outputs[0], node.chain().tip_header().height + 1, false};
        const auto child = spend_coin(OutPoint{payment_id, 0}, unconfirmed_coin, bob, alice.owner());
        rejects("unconfirmed child policy",
                [&] { (void)node.submit(child); }, "missing or spent");
        require(node.pending().size() == 1, "invalid submissions preserve mempool");
        expected_tip = node.chain().tip();
        expected_work = node.chain().work();
        expected_ledger = node.chain().ledger();
    }
    {
        Node restarted(directory, params);
        require(restarted.loaded_chainstate() && restarted.replayed_blocks() == 0,
                "ordinary restart loads indexed state without consensus replay");
        require(restarted.chain().tip() == expected_tip, "restart restores tip");
        require(restarted.chain().work() == expected_work, "restart restores chain work");
        require(restarted.chain().ledger() == expected_ledger, "restart restores ledger");
        require(restarted.pending().size() == 1 &&
                encode_transaction(restarted.pending().front()) == encode_transaction(payment),
                "restart restores authenticated pending transaction");
        const auto mined = restarted.mine(alice.owner(), now + 3);
        require(mined.transactions.size() == 2, "miner includes pending payment");
        require(restarted.pending().empty(), "confirmation removes pending payment");
        require(restarted.balance(bob.owner()) == COIN, "recipient balance after confirmation");
        require(restarted.balance(alice.owner()) == 199 * COIN,
                "payer and miner account for payment, change and fee");
        expected_tip = restarted.chain().tip();
        expected_work = restarted.chain().work();
        expected_ledger = restarted.chain().ledger();
    }
    {
        Node restarted(directory, params);
        require(restarted.chain().tip() == expected_tip &&
                restarted.chain().work() == expected_work &&
                restarted.chain().ledger() == expected_ledger &&
                restarted.pending().empty(), "confirmed state survives restart");
    }
}

void chain_reorg_test(const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 2;
    Chain chain(params);
    const auto time = params.genesis_timestamp;
    const auto now = time + 100'000;
    const auto first = next_block(chain, chain.tip(), alice.owner(), time + 1, 1);
    chain.add(first, now);
    const auto first_id = chain.tip();
    const OutPoint source{transaction_id(first.transactions[0]), 0};
    const auto coin = chain.ledger().coins.at(source);
    const auto second = next_block(chain, chain.tip(), alice.owner(), time + 2, 2);
    chain.add(second, now);
    const auto fork_point = chain.tip();
    const auto payment = spend_coin(source, coin, alice, bob.owner());
    const auto third = next_block(chain, chain.tip(), alice.owner(), time + 3, 3, {payment}, 1000);
    chain.add(third, now);
    const auto original_tip = chain.tip();
    require(!chain.ledger().coins.contains(source), "confirmed spend consumes reward");
    const auto alternative = next_block(chain, fork_point, alice.owner(), time + 4, 100);
    const auto tied = chain.add(alternative, now);
    require(tied.added && !tied.tip_changed && chain.tip() == original_tip,
            "equal work preserves first received branch");
    const auto alternative_id = block_id(alternative.header);
    const auto extension = next_block(chain, alternative_id, alice.owner(), time + 5, 101);
    bool disconnect_checked = false;
    const auto switched = chain.add_persistent(extension, now, [&](const ChainUpdate& update) {
        require(path_is(update.disconnect, {original_tip}) &&
                path_is(update.connect, {alternative_id}),
                "reorganization exposes ordered block paths before persistence");
        require(encode_header(update.entry.header) == encode_header(extension.header) &&
                update.entry.body_hash == block_body_checksum(encode_block(extension)) &&
                Bytes(update.body.begin(), update.body.end()) == encode_block(extension),
                "persistence receives canonical bytes and matching metadata");
        disconnect_checked = true;
    });
    require(switched.added && switched.tip_changed, "greater work triggers reorganization");
    require(chain.ledger().coins.contains(source) && chain.ledger().coins.at(source) == coin,
            "reorganization restores spent output and metadata");
    require(!chain.ledger().transaction_ids.contains(transaction_id(payment)),
            "disconnected transaction leaves active history");
    require(!chain.ledger().coins.contains(OutPoint{transaction_id(payment), 0}),
            "disconnected recipient output removed");
    require(disconnect_checked, "reorganization provides block paths to its persistence callback");
    require(chain.path(chain.tip())[1] == first_id, "common ancestor survives reorganization");

    const auto snapshot = chain.ledger();
    const auto tip = chain.tip();
    const auto work = chain.work();
    const auto arrivals = chain.arrival_order();
    auto invalid = next_block(chain, tip, alice.owner(), time + 6, 200);
    invalid.transactions[0].outputs[0].amount += 1;
    remine(invalid, params);
    unsigned persisted = 0;
    rejects("invalid block never persisted", [&] {
        chain.add(invalid, now, [&](const Block&) { ++persisted; });
    }, "exceeds subsidy");
    require(persisted == 0 && chain.tip() == tip && chain.work() == work &&
            chain.ledger() == snapshot && chain.arrival_order() == arrivals,
            "invalid block leaves all chain state unchanged");

    const auto valid = next_block(chain, tip, alice.owner(), time + 6, 201);
    rejects("durability failure", [&] {
        chain.add(valid, now, [&](const Block&) { throw Error("injected persistence failure"); });
    }, "injected persistence failure");
    require(chain.tip() == tip && chain.work() == work && chain.ledger() == snapshot &&
            chain.arrival_order() == arrivals && !chain.contains(block_id(valid.header)),
            "failed persistence does not publish block or state");
    const auto accepted = chain.add(valid, now, [&](const Block&) { ++persisted; });
    require(accepted.tip_changed && persisted == 1 && chain.contains(block_id(valid.header)),
            "same block can be retried after persistence failure");
    const auto duplicate = chain.add(valid, now, [&](const Block&) { ++persisted; });
    require(!duplicate.added && persisted == 1, "duplicate block does not append storage");
    auto changed_body = valid;
    changed_body.transactions[0].coinbase_nonce += 1;
    rejects("same header with altered body",
            [&] { chain.add(changed_body, now); }, "different body");
}

void node_reorg_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 2;
    const auto now = params.genesis_timestamp + 100'000;
    Node node(base / "node-reorg", params);
    for (std::uint64_t i = 0; i < 3; ++i) node.mine(alice.owner(), now + i);
    const auto fork = node.chain().tip();
    const auto payment = node.payment(alice, bob.owner(), COIN, 1000);
    const auto id = node.submit(payment);
    node.mine(alice.owner(), now + 3);
    require(node.pending().empty(), "original branch confirms payment");
    const Hash paid_block = node.chain().tip();
    const auto proof = make_witness_proof(node.block(paid_block).transactions, 1);
    const auto witness = witness_id(payment);
    require(verify_witness_proof(witness, proof, node.chain().header(paid_block).merkle),
            "stored block proves the signed payment");
    const auto alternative = next_block(node.chain(), fork, alice.owner(), now + 4, 100);
    node.accept_block(alternative, now + 4);
    require(node.pending().empty(), "equal work does not disconnect payment");
    const auto extension = next_block(node.chain(), block_id(alternative.header),
                                      alice.owner(), now + 5, 101);
    node.accept_block(extension, now + 5);
    require(!node.chain().is_active(paid_block) &&
            verify_witness_proof(witness, proof, node.chain().header(paid_block).merkle) &&
            !verify_witness_proof(witness, proof, alternative.header.merkle),
            "proof remains specific to its disconnected block");
    require(node.pending().size() == 1 && transaction_id(node.pending()[0]) == id,
            "reorganization resubmits valid disconnected payment");
    const auto source = payment.inputs[0].previous;
    const auto conflict = spend_coin(source, node.chain().ledger().coins.at(source),
                                     alice, alice.owner(), 1000);
    const auto conflicting_block = next_block(node.chain(), node.chain().tip(), alice.owner(),
                                              now + 6, 102, {conflict}, 1000);
    node.accept_block(conflicting_block, now + 6);
    require(node.pending().empty(), "new chain spend invalidates pending conflict");
    require(!node.chain().ledger().transaction_ids.contains(id) &&
            node.chain().ledger().transaction_ids.contains(transaction_id(conflict)),
            "active history records only winning spend");
}

void reorg_candidate_order_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Node node(base / "reorg-candidate-order", params, ChainstateMode::normal,
              MempoolLimits{2, MAX_MEMPOOL_BYTES});
    std::vector<Block> common;
    for (std::uint64_t height = 0; height < 4; ++height)
        common.push_back(node.mine(alice.owner(), now + height));
    const auto fork = node.chain().tip();
    const auto payment = [&](std::size_t index) {
        const OutPoint point{transaction_id(common[index].transactions.front()), 0};
        return spend_coin(point, node.chain().ledger().coins.at(point), alice, bob.owner(), 1000);
    };
    const auto first_payment = payment(0);
    const auto second_payment = payment(1);
    const auto pending = payment(2);
    const auto first = next_block(node.chain(), fork, alice.owner(), now + 4, 200,
                                  {first_payment}, 1000);
    node.accept_block(first, now + 4);
    const auto second = next_block(node.chain(), node.chain().tip(), alice.owner(), now + 5, 201,
                                   {second_payment}, 1000);
    node.accept_block(second, now + 5);
    node.submit(pending);

    auto parent = fork;
    for (std::uint64_t height = 0; height < 3; ++height) {
        const auto alternative = next_block(node.chain(), parent, bob.owner(), now + 6 + height, 300 + height);
        node.accept_block(alternative, now + 6 + height);
        parent = block_id(alternative.header);
    }
    // All candidates have the same fee rate. Existing pending priority and
    // ancestor-to-tip recovery order decide which two survive the policy cap.
    require(node.pending().size() == 2 &&
            encode_transaction(node.pending()[0]) == encode_transaction(pending) &&
            encode_transaction(node.pending()[1]) == encode_transaction(first_payment),
            "body-backed recovery preserves pending priority and chronological fee ties");
    const auto source = first_payment.inputs.front().previous;
    const auto conflict = spend_coin(source, node.chain().ledger().coins.at(source), alice, alice.owner(), 2000);
    const auto confirmation = next_block(node.chain(), node.chain().tip(), bob.owner(), now + 9, 400,
                                         {conflict}, 2000);
    node.accept_block(confirmation, now + 9);
    require(node.pending().size() == 1 && transaction_id(node.pending().front()) == transaction_id(pending),
            "winning-chain conflict removes a recovered payment without dropping an independent pending payment");
}

Ledger replay_active(const Node& node, std::uint64_t now) {
    const auto& chain = node.chain();
    Ledger result;
    std::vector<BlockHeader> headers;
    for (const auto& id : chain.path(chain.tip())) {
        const auto block = node.block(id);
        result = validate_block(block, headers, result, chain.params(), now);
        headers.push_back(block.header);
    }
    return result;
}

void delta_reorg_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto start = params.genesis_timestamp;
    const auto now = start + 100'000;
    const auto directory = base / "delta-reorg";
    Ledger expected;
    Hash expected_tip{};
    {
        Node node(directory, params);
        for (std::uint64_t i = 1; i <= 64; ++i)
            node.mine(alice.owner(), start + i);
        const auto& chain = node.chain();
        require(chain.validation_ancestry(chain.tip()).size() == 11, "fixed difficulty uses eleven headers");
        const auto parent = chain.tip();
        const auto payment = node.payment(alice, bob.owner(), COIN, 1000);
        const auto paid = transaction_id(payment);
        const OutPoint intermediate{paid, 0};
        const Coin output{payment.outputs[0], 65, false};
        const auto child = spend_coin(intermediate, output, bob, alice.owner());
        const auto child_id = transaction_id(child);
        const auto a1 = next_block(chain, parent, alice.owner(), start + 65, 100, {payment, child}, 2000);
        node.accept_block(a1, now);
        require(!chain.ledger().coins.contains(intermediate) && chain.ledger().transaction_ids.contains(paid),
                "in-block spend leaves historical transaction but no intermediate coin");
        require(chain.ledger() == replay_active(node, now), "initial net delta agrees with full replay");

        const auto b1 = next_block(chain, parent, bob.owner(), start + 66, 101, {payment}, 1000);
        require(!node.accept_block(b1, now).tip_changed, "equal work branch with shared payment stays inactive");
        const auto b2 = next_block(chain, block_id(b1.header), bob.owner(), start + 67, 102, {child}, 1000);
        require(node.accept_block(b2, now).tip_changed, "side branch can spend its own intermediate output");
        require(chain.ledger().coins.at(OutPoint{child_id, 0}).height == 66,
                "shared transaction gets winning branch creation height");
        require(chain.ledger() == replay_active(node, now), "first fork switch agrees with full replay");

        const auto a2 = next_block(chain, block_id(a1.header), alice.owner(), start + 68, 103);
        require(!node.accept_block(a2, now).tip_changed, "old branch can be extended after disconnect");
        const auto a3 = next_block(chain, block_id(a2.header), alice.owner(), start + 69, 104);
        require(node.accept_block(a3, now).tip_changed, "old branch can win again");
        require(chain.ledger().coins.at(OutPoint{child_id, 0}).height == 65 &&
                !chain.ledger().coins.contains(intermediate), "switch back restores original in-block spend metadata");
        require(chain.ledger() == replay_active(node, now), "second fork switch agrees with full replay");
        expected = chain.ledger();
        expected_tip = chain.tip();
    }
    Node restarted(directory, params);
    require(restarted.chain().tip() == expected_tip && restarted.chain().ledger() == expected,
            "indexed restart reconstructs fork deltas and the same active state");
    restarted.verify();
}

void validation_window_test(const KeyPair& alice) {
    ConsensusParams params;
    params.no_retarget = false;
    params.retarget_interval = 16;
    params.target_spacing = 10;
    Chain chain(params);
    const auto start = params.genesis_timestamp;
    const auto now = start + 100'000;
    std::vector<Block> records{genesis_block(params)};
    for (std::uint64_t i = 1; i <= 36; ++i) {
        const auto full = chain.ancestry(chain.tip());
        const auto window = chain.validation_ancestry(chain.tip());
        const auto limit = i % params.retarget_interval == 0 ? 16U : 11U;
        require(window.size() == std::min<std::size_t>(full.size(), limit), "bounded validation header window");
        require(median_time(window) == median_time(full) &&
                required_bits(window, params) == required_bits(full, params),
                "bounded header window produces identical median and difficulty");
        records.push_back(next_block(chain, chain.tip(), alice.owner(), start + i * 10, i));
        chain.add(records.back(), now);
    }
    Ledger replayed;
    std::vector<BlockHeader> headers;
    for (const auto& block : records) {
        replayed = validate_block(block, headers, replayed, params, now);
        headers.push_back(block.header);
    }
    require(chain.ledger() == replayed, "retargeted chain agrees with full replay");
}

void shorter_work_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.no_retarget = false;
    params.retarget_interval = 2;
    params.target_spacing = 10;
    params.coinbase_maturity = 2;
    Chain chain(params);
    const auto genesis = chain.tip();
    const auto time = params.genesis_timestamp;
    const auto now = time + 100'000;
    std::vector<Block> slow;
    for (std::uint64_t height = 1; height <= 3; ++height) {
        slow.push_back(next_block(chain, chain.tip(), alice.owner(), time + height * 80, height));
        chain.add(slow.back(), now);
    }
    const auto slow_tip = chain.tip();
    const auto slow_work = chain.work();
    const auto fast_first = next_block(chain, genesis, alice.owner(), time + 1, 100);
    const auto side = chain.add(fast_first, now);
    require(!side.tip_changed && chain.tip() == slow_tip, "shorter equal-difficulty prefix is a side branch");
    const auto fast_second = next_block(chain, block_id(fast_first.header), alice.owner(), time + 2, 101);
    require(target_from_bits(fast_second.header.bits) < target_from_bits(slow.back().header.bits),
            "fast branch requires harder target");
    const auto change = chain.add(fast_second, now);
    require(change.tip_changed && chain.tip_header().height == 2 && chain.work() > slow_work,
            "shorter branch wins by greater cumulative work");

    Node node(base / "shorter-work", params);
    for (const auto& block : slow) node.accept_block(block, now);
    const auto payment = node.payment(alice, bob.owner(), COIN, 1000);
    node.submit(payment);
    require(node.pending().size() == 1, "old-branch reward can fund pending transaction");
    node.accept_block(fast_first, now);
    node.accept_block(fast_second, now);
    require(node.chain().tip_header().height == 2 && node.pending().empty(),
            "shorter winning branch removes pending spend of disconnected reward");
}

void write_log_case(const std::filesystem::path& directory, const Bytes& bytes) {
    std::filesystem::create_directories(directory);
    write_file_new(directory / "blocks.log", bytes);
}

void storage_test(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    params.coinbase_maturity = 2;
    const auto now = params.genesis_timestamp + 100'000;
    const auto seed = base / "storage-seed";
    Bytes first_bytes;
    Bytes full_bytes;
    Hash first_tip{};
    Hash final_tip{};
    Ledger final_ledger;
    Block first;
    Block second;
    {
        Node node(seed, params);
        first = node.mine(alice.owner(), now);
        first_tip = node.chain().tip();
        second = node.mine(alice.owner(), now + 1);
        final_tip = node.chain().tip();
        final_ledger = node.chain().ledger();
    }
    // Legacy journal fixtures remain independently constructed: new nodes store
    // accepted blocks in SQLite and keep blocks.log only for migration and locking.
    const auto legacy = base / "legacy-seed";
    {
        BlockLog log(legacy, block_id(genesis_block(params).header), params.network);
        log.append(first);
        first_bytes = read_file(legacy / "blocks.log", MAX_BLOCK_BYTES);
        log.append(second);
        full_bytes = read_file(legacy / "blocks.log", MAX_BLOCK_BYTES);
    }
    auto partial_header = full_bytes;
    partial_header.insert(partial_header.end(), {Byte{'C'}, Byte{'U'}, Byte{'P'}});
    const auto header_tail = base / "partial-header";
    write_log_case(header_tail, partial_header);
    {
        Node recovered(header_tail, params);
        require(recovered.recovered_tail() && recovered.chain().tip() == final_tip &&
                recovered.chain().ledger() == final_ledger, "partial header recovery preserves committed state");
    }
    require(read_file(header_tail / "blocks.log", MAX_BLOCK_BYTES) == full_bytes,
            "partial header recovery truncates only tail");

    auto partial_payload = full_bytes;
    partial_payload.pop_back();
    const auto payload_tail = base / "partial-payload";
    write_log_case(payload_tail, partial_payload);
    {
        Node recovered(payload_tail, params);
        require(recovered.recovered_tail() && recovered.chain().tip() == first_tip,
                "partial payload recovery restores preceding tip");
    }
    require(read_file(payload_tail / "blocks.log", MAX_BLOCK_BYTES) == first_bytes,
            "partial payload removes only incomplete final record");

    const auto corrupt_case = [&](std::string_view name, const Bytes& bytes,
                                  std::string_view reason) {
        const auto directory = base / std::string(name);
        write_log_case(directory, bytes);
        rejects(name, [&] { Node failed(directory, params); }, reason);
        require(read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == bytes,
                "complete corrupt record bytes preserved");
    };
    auto corrupted = full_bytes;
    corrupted[first_bytes.size() + 8] ^= 1;
    corrupt_case("corrupt-record-header", corrupted, "header checksum");
    corrupted = full_bytes;
    corrupted.back() ^= 1;
    corrupt_case("corrupt-record-payload", corrupted, "record checksum");
    corrupted = full_bytes;
    corrupted[first_bytes.size()] ^= 1;
    corrupt_case("corrupt-record-magic", corrupted, "magic");
    corrupted = full_bytes;
    corrupted[0] ^= 1;
    corrupt_case("corrupt-prologue", corrupted, "corrupt header");

    const auto invalid_chain = base / "invalid-consensus-log";
    {
        const auto genesis = genesis_block(params);
        BlockLog log(invalid_chain, block_id(genesis.header), params.network);
        log.append(first);
        second.transactions[0].outputs[0].amount += 1;
        remine(second, params);
        log.append(second);
    }
    const auto invalid_bytes = read_file(invalid_chain / "blocks.log", MAX_BLOCK_BYTES);
    rejects("valid record checksum does not bypass consensus",
            [&] { Node failed(invalid_chain, params); }, "exceeds subsidy");
    require(read_file(invalid_chain / "blocks.log", MAX_BLOCK_BYTES) == invalid_bytes,
            "consensus-invalid stored bytes preserved");

    auto other_params = params;
    ++other_params.network;
    rejects("cross-network storage",
            [&] { Node failed(seed, other_params); }, "another network");
    {
        Node unchanged(seed, params);
        require(unchanged.chain().tip() == final_tip && unchanged.chain().ledger() == final_ledger,
                "wrong-network open leaves indexed state unchanged");
    }

    const auto excessive_count = base / "mempool-count";
    std::filesystem::create_directories(excessive_count);
    write_file_new(excessive_count / "mempool.dat", Bytes{1, 1, 0, 0});
    rejects("mempool serialized count limit",
            [&] { Node failed(excessive_count, params); }, "count limit");
    const auto excessive_bytes = base / "mempool-bytes";
    std::filesystem::create_directories(excessive_bytes);
    write_file_new(excessive_bytes / "mempool.dat", Bytes(MAX_MEMPOOL_BYTES + 1, 0));
    rejects("mempool serialized byte limit",
            [&] { Node failed(excessive_bytes, params); }, "size limit");
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        alice.save(temporary.path / "alice.pem");
        bob.save(temporary.path / "bob.pem");
        require(KeyPair::load(temporary.path / "alice.pem").owner() == alice.owner() &&
                KeyPair::load(temporary.path / "bob.pem").owner() == bob.owner(),
                "wallet keys save and load with private filesystem permissions");
        lifecycle_test(temporary.path, alice, bob);
        mempool_fee_test(temporary.path, alice, bob);
        chain_reorg_test(alice, bob);
        node_reorg_test(temporary.path, alice, bob);
        reorg_candidate_order_test(temporary.path, alice, bob);
        delta_reorg_test(temporary.path, alice, bob);
        validation_window_test(alice);
        shorter_work_test(temporary.path, alice, bob);
        storage_test(temporary.path, alice);
        std::cout << "node: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
