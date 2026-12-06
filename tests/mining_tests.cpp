// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "../src/local_rpc_runtime.hpp"
#include "../src/mining_ranges.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <new>
#include <string_view>
#include <poll.h>
#include <unistd.h>

// Count ordinary C++ allocations only. SQLite and OpenSSL retain their allocators.
namespace allocation_fault {
thread_local bool enabled = false;
thread_local std::size_t remaining = 0;
void* allocate(std::size_t size) {
    if (enabled) {
        if (remaining == 0) throw std::bad_alloc();
        --remaining;
    }
    if (auto* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}
class Scope {
public:
    explicit Scope(std::size_t budget = std::numeric_limits<std::size_t>::max()) noexcept
        : previous_(enabled), previous_remaining_(remaining) {
        enabled = budget != std::numeric_limits<std::size_t>::max();
        remaining = budget;
    }
    ~Scope() { enabled = previous_; remaining = previous_remaining_; }
private:
    bool previous_;
    std::size_t previous_remaining_;
};
}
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
using namespace cupid;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action> void rejects(std::string_view label, Action action, std::string_view reason) {
    try { action(); }
    catch (const CoinViewError& error) {
        throw Error("unexpected operational error for " + std::string(label) + ": " + error.what());
    }
    catch (const Error& error) {
        if (std::string_view(error.what()).find(reason) == std::string_view::npos)
            throw Error("wrong rejection for " + std::string(label) + ": " + error.what());
        ++checks;
        return;
    }
    throw Error("accepted invalid mining fixture: " + std::string(label));
}
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char pattern[] = "/tmp/cupidcoin-mining-XXXXXX";
        const auto* name = ::mkdtemp(pattern);
        if (!name) throw Error("cannot create mining test directory");
        path = name;
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};
void range_cursor_test() {
    constexpr auto size = LOCAL_MINING_RANGE_NONCES;
    constexpr auto last = std::numeric_limits<std::uint64_t>::max();
    MiningRangeCursor cursor;
    require(!cursor.issued(0), "unallocated nonce range is not issued");
    require(cursor.allocate() == 0 && cursor.allocate() == size &&
                cursor.issued(0) && cursor.issued(size) && !cursor.issued(2 * size) &&
                !cursor.issued(size + 1), "disjoint aligned ranges advance exactly once");
    cursor.begin_job();
    require(!cursor.issued(0) && !cursor.issued(size) && cursor.allocate() == 2 * size &&
                cursor.issued(2 * size), "job replacement retires ranges without rewinding");
    MiningRangeCursor boundary(MiningRangeCursor::capacity - 1);
    const auto first = boundary.allocate();
    require(first == last - (size - 1) && boundary.issued(first) &&
                mining_range_contains(first, last) && !mining_range_contains(first, first - 1) &&
                !mining_range_contains(first, 0) && !mining_range_contains(first + 1, last),
            "the final aligned range contains UINT64_MAX without wraparound");
    rejects("exhausted range space", [&] { (void)boundary.allocate(); }, "exhausted");
    boundary.begin_job();
    require(!boundary.issued(first), "final range retires on replacement");
    rejects("exhausted replacement", [&] { (void)boundary.allocate(); }, "exhausted");
}
ConsensusParams parameters() {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    return params;
}

Block reward_block(const Chain& chain, const Hash& owner, std::size_t outputs) {
    const auto ancestry = chain.validation_ancestry(chain.tip());
    Block block;
    block.header.network = chain.params().network;
    block.header.previous = chain.tip();
    block.header.height = chain.tip_header().height + 1;
    block.header.timestamp = chain.tip_header().timestamp + 1;
    block.header.bits = required_bits(ancestry, chain.params());
    Transaction reward;
    reward.network = chain.params().network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    const auto amount = subsidy(block.header.height, chain.params());
    const auto portion = amount / outputs;
    for (std::size_t i = 0; i < outputs; ++i)
        reward.outputs.push_back({i + 1 == outputs ? amount - portion * (outputs - 1) : portion,
                                  ML_DSA_65, owner});
    block.transactions.push_back(std::move(reward));
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain.params());
    return block;
}
std::vector<OutPoint> fund(Node& node, const Hash& owner, std::size_t blocks, std::size_t outputs) {
    std::vector<OutPoint> result;
    for (std::size_t i = 0; i < blocks; ++i) {
        const auto block = reward_block(node.chain(), owner, outputs);
        node.accept_block(block, node.chain().params().genesis_timestamp + 100'000);
        const auto id = transaction_id(block.transactions.front());
        for (std::size_t index = 0; index < outputs; ++index)
            result.push_back({id, static_cast<std::uint32_t>(index)});
    }
    return result;
}

void timestamp_boundary_test(const std::filesystem::path& directory, const Hash& owner) {
    auto params = parameters();
    params.max_future_seconds = 120;
    Node node(directory, params);
    const auto now = params.genesis_timestamp + 100;
    auto first = reward_block(node.chain(), owner, 1);
    first.header.timestamp = now + params.max_future_seconds;
    first.header.nonce = 0;
    mine_header(first.header, params);
    node.accept_block(first, now);
    const auto tip = node.chain().tip();
    const auto headers = node.chain().validation_ancestry(tip);
    require(median_time(headers) == first.header.timestamp, "accepted future-bound block sets median time");
    rejects("no valid template timestamp at current clock", [&] {
        (void)node.mining_template(owner, now);
    }, "future");
    rejects("solo mining cannot begin with an impossible timestamp", [&] {
        (void)node.mine(owner, now);
    }, "future");
    rejects("clock rollback still precludes mining", [&] {
        (void)node.mining_template(owner, now - 1);
    }, "future");
    require(node.chain().tip() == tip && node.chain().arrival_count() == 1,
            "unavailable timestamp leaves chain unchanged");

    auto boundary = node.mining_template(owner, now + 1);
    require(boundary.header.timestamp == now + 1 + params.max_future_seconds,
            "template permits exactly the future-time boundary");
    mine_header(boundary.header, params);
    rejects("consensus rejects the same proof one second earlier", [&] {
        validate_header(boundary.header, headers, params, now);
    }, "future");
    validate_header(boundary.header, headers, params, now + 1);
    require(node.mine(owner, now + 1).header.timestamp == boundary.header.timestamp,
            "solo mining resumes when a valid timestamp exists");

    constexpr auto last = std::numeric_limits<std::uint64_t>::max();
    auto later = node.mining_template(owner, last);
    require(later.header.timestamp == last, "template accepts UINT64_MAX without adding the future window");
    mine_header(later.header, params);
    const auto later_headers = node.chain().validation_ancestry(node.chain().tip());
    validate_header(later.header, later_headers, params, last - params.max_future_seconds);
    rejects("consensus rejects a future timestamp near UINT64_MAX", [&] {
        validate_header(later.header, later_headers, params, last - params.max_future_seconds - 1);
    }, "future");
    node.accept_block(later, last);
    require(node.mining_template(owner, last).header.timestamp == last,
            "near-limit timestamp can be reused while median time is lower");
    (void)node.mine(owner, last);
    (void)node.mine(owner, last);
    rejects("median at UINT64_MAX cannot be incremented", [&] {
        (void)node.mining_template(owner, last);
    }, "timestamp exhausted");
}

template<class Action>
auto mining_rpc(LocalRpcRuntime& runtime, Node& node, Action action) {
    using namespace std::chrono_literals;
    auto request = std::async(std::launch::async, std::move(action));
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (request.wait_for(0ms) != std::future_status::ready) {
        if (std::chrono::steady_clock::now() >= deadline) throw Error("mining RPC fixture exceeded its deadline");
        pollfd descriptor{runtime.fd(), runtime.events(), 0};
        const auto result = ::poll(&descriptor, 1, 10);
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) throw Error("mining RPC fixture poll failed");
        runtime.service(node, result == 0 ? 0 : descriptor.revents);
    }
    return request.get();
}

void rpc_timestamp_test(const std::filesystem::path& directory, const Hash& owner) {
    auto params = parameters();
    params.max_future_seconds = 120;
    prepare_local_rpc_directory(directory);
    Node node(directory, params);
    const auto now = params.genesis_timestamp + 100;
    auto first = reward_block(node.chain(), owner, 1);
    first.header.timestamp = now + params.max_future_seconds;
    first.header.nonce = 0;
    mine_header(first.header, params);
    node.accept_block(first, now);
    const auto tip = node.chain().tip();
    const auto genesis = node.chain().genesis_id();
    auto wall_time = now + 1;
    unsigned reads_until_rollback = 0;
    LocalRpcRuntime runtime(directory, false, owner, [&] {
        if (reads_until_rollback != 0 && --reads_until_rollback == 0) --wall_time;
        return wall_time;
    });
    const LocalRpcClient client(directory);
    const auto allocate = [&] { return mining_rpc(runtime, node, [&] {
        return client.allocate_mining_range(params.network, genesis);
    }); };
    const auto fetch = [&] { return mining_rpc(runtime, node, [&] {
        return client.mining_header(params.network, genesis);
    }); };
    const auto submit = [&](const LocalMiningRange& range, const BlockHeader& solved) {
        return mining_rpc(runtime, node, [&] {
            return client.submit_mining_range_proof(solved, genesis, range.epoch, range.first);
        });
    };
    const auto original = allocate();
    require(original.header.timestamp == wall_time + params.max_future_seconds &&
                encode_header(fetch()) == encode_header(original.header),
            "RPC caches a job at the permitted timestamp boundary");
    auto solved = original.header;
    solved.nonce = original.first;
    mine_header(solved, params, original.count);
    --wall_time;
    rejects("cached mining header cannot be served after clock rollback", [&] { (void)fetch(); }, "rejected");
    rejects("range allocation cannot publish impossible work", [&] { (void)allocate(); }, "rejected");
    rejects("full template cannot publish impossible work", [&] {
        (void)mining_rpc(runtime, node, [&] { return client.mining_template(params.network, genesis); });
    }, "rejected");
    require(!submit(original, solved) && node.chain().tip() == tip,
            "retired job proof is stale and cannot change the chain");

    ++wall_time;
    const auto recovered = allocate();
    require(encode_header(recovered.header) == encode_header(original.header) &&
                recovered.epoch != original.epoch && recovered.first > original.first,
            "recovery reissues the header with a fresh epoch and range");
    require(!submit(original, solved), "old range remains stale even with identical recovered header");
    solved = recovered.header;
    solved.nonce = recovered.first;
    mine_header(solved, params, recovered.count);
    --wall_time;
    require(!submit(recovered, solved) && node.chain().tip() == tip,
            "proof request itself retires a cached job after clock rollback");
    ++wall_time;
    const auto next = allocate();
    require(next.epoch != recovered.epoch && next.first > recovered.first,
            "proof-triggered retirement also excludes old nonce allocations");
    solved = next.header;
    solved.nonce = next.first;
    mine_header(solved, params, next.count);
    reads_until_rollback = 2;
    require(!submit(next, solved) && wall_time == now && node.chain().tip() == tip,
            "rollback during proof processing prevents acceptance");
    ++wall_time;
    reads_until_rollback = 2;
    rejects("rollback during template assembly prevents publication", [&] { (void)allocate(); }, "rejected");
    require(wall_time == now, "template publication fixture reached the second clock sample");
    ++wall_time;
    const auto final = allocate();
    require(final.first > next.first && final.epoch != next.epoch,
            "no nonce range from a retired job can be reused");
    solved = final.header;
    solved.nonce = final.first;
    mine_header(solved, params, final.count);
    require(submit(final, solved) == block_id(solved) && node.chain().tip() == block_id(solved),
            "RPC accepts a valid recovered proof once the clock reaches the boundary");
}
struct Payment {
    Transaction tx;
    Amount fee;
    std::size_t bytes;
};
Payment spend(const Ledger& ledger, std::span<const OutPoint> points, const KeyPair& key,
              const Hash& owner, std::size_t outputs, Amount rate) {
    Transaction tx;
    std::vector<TxOutput> prevouts;
    Amount total = 0;
    for (const auto& point : points) {
        const auto& output = ledger.coins.at(point).output;
        total += output.amount;
        prevouts.push_back(output);
        tx.inputs.push_back({point, 0xffffffffU, key.public_key(), Bytes(SIGNATURE_BYTES)});
    }
    tx.outputs.assign(outputs, TxOutput{1, ML_DSA_65, owner});
    // Fixed-width amounts and witnesses let the fixture choose an exact rate
    // before signing. Every placeholder witness is replaced by a real signature.
    const auto bytes = encode_transaction(tx).size() + 4;
    const auto fee = static_cast<Amount>(bytes) * rate;
    require(total > fee && (total - fee) / outputs != 0, "funded payment has positive outputs after its exact fee");
    const auto available = total - fee;
    const auto portion = available / outputs;
    for (std::size_t i = 0; i < outputs; ++i)
        tx.outputs[i].amount = i + 1 == outputs ? available - portion * (outputs - 1) : portion;
    for (std::size_t i = 0; i < tx.inputs.size(); ++i)
        tx.inputs[i].signature = key.sign(signing_message(tx, i, prevouts));
    require(encode_transaction(tx).size() + 4 == bytes, "real signatures preserve the fixture's canonical size");
    return {std::move(tx), fee, bytes};
}
std::vector<Hash> identifiers(const std::vector<Transaction>& transactions, std::size_t first = 0) {
    std::vector<Hash> result;
    for (std::size_t i = first; i < transactions.size(); ++i) result.push_back(transaction_id(transactions[i]));
    return result;
}
void require_reward(const Block& block, const ConsensusParams& params, const Hash& owner, Amount fees) {
    require(block.transactions.front().outputs ==
                std::vector<TxOutput>{{subsidy(block.header.height, params) + fees, ML_DSA_65, owner}},
            "coinbase claims exactly the independently specified selected fees");
}
void write_pending(const std::filesystem::path& directory, const std::vector<Payment>& payments) {
    Bytes bytes;
    const auto append = [&](std::size_t value) {
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<Byte>(value >> (8 * i)));
    };
    append(payments.size());
    for (const auto& payment : payments) {
        const auto encoded = encode_transaction(payment.tx);
        append(encoded.size());
        bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    }
    require(bytes.size() <= MAX_MEMPOOL_BYTES && payments.size() <= MAX_MEMPOOL_TXS,
            "bulk fixture stays within ordinary pending-file policy limits");
    write_file_atomic(directory / "mempool.dat", bytes);
}

void allocation_bound_test(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    Hash final_tip{};
    {
        Node node(directory, params);
        const auto points = fund(node, alice.owner(), 64, 128);
        require(node.chain().ledger().coins.size() == 8192, "mining allocation fixture contains 8192 UTXOs");
        const auto payment = spend(node.chain().ledger(), std::span(points).first(1), alice, bob.owner(), 1, 1);
        node.submit(payment.tx);
        const auto height = node.chain().tip_header().height + 1;
        Block expected;
        expected.header.network = params.network;
        expected.header.previous = node.chain().tip();
        expected.header.height = height;
        expected.header.bits = required_bits(node.chain().validation_ancestry(node.chain().tip()), params);
        expected.header.timestamp = params.genesis_timestamp + 100'000;
        Transaction reward;
        reward.network = params.network;
        reward.coinbase = true;
        reward.coinbase_height = height;
        reward.outputs = {{subsidy(height, params) + payment.fee, ML_DSA_65, alice.owner()}};
        expected.transactions = {reward, payment.tx};
        expected.header.merkle = merkle_root(expected.transactions);
        const auto deadline = expected.header.timestamp + 10'000;
        while (!valid_proof(expected.header, params) && expected.header.timestamp < deadline)
            ++expected.header.timestamp;
        require(valid_proof(expected.header, params), "fixture independently finds a nonce-zero timestamp");
        auto expected_ledger = node.chain().ledger();
        expected_ledger.coins.erase(points.front());
        const auto payment_id = transaction_id(payment.tx);
        const auto reward_id = transaction_id(reward);
        expected_ledger.coins.emplace(OutPoint{payment_id, 0}, Coin{payment.tx.outputs.front(), height, false});
        expected_ledger.coins.emplace(OutPoint{reward_id, 0}, Coin{reward.outputs.front(), height, true});
        expected_ledger.transaction_ids.insert(payment_id);
        expected_ledger.transaction_ids.insert(reward_id);
        Block mined;
        bool failed = false;
        std::size_t allocations = 0;
        {
            // The budget includes template work and ordinary acceptance, but not
            // fixture setup or assertions. Copying 8192 map nodes cannot fit.
            allocation_fault::Scope limit(2048);
            try { mined = node.mine(alice.owner(), expected.header.timestamp); }
            catch (const std::bad_alloc&) { failed = true; }
            allocations = 2048 - allocation_fault::remaining;
        }
        require(!failed, "mining does not allocate a copy of the untouched ledger");
        require(mined.header.nonce == 0 && encode_block(mined) == encode_block(expected),
                "bounded mining returns the independently prepared nonce-zero block");
        require(node.chain().ledger() == expected_ledger && node.pending().empty(),
                "bounded mining publishes every expected coin and history change and clears confirmed pending state");
        final_tip = node.chain().tip();
        std::cout << "mining: 8192 UTXOs, " << allocations << " ordinary allocations within 2048 budget\n";
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == final_tip && reopened.chain().ledger().coins.size() == 8193 &&
                reopened.pending().empty(), "bounded mining result survives restart");
}

void ordering_test(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    Node node(directory, params);
    const auto points = fund(node, alice.owner(), 1, 8);
    const auto small = spend(node.chain().ledger(), std::span(points).subspan(0, 1), alice, bob.owner(), 1, 2);
    const auto tied_large = spend(node.chain().ledger(), std::span(points).subspan(1, 2), alice, bob.owner(), 4, 2);
    const auto higher = spend(node.chain().ledger(), std::span(points).subspan(3, 1), alice, bob.owner(), 1, 3);
    require(tied_large.fee > higher.fee && higher.bytes < tied_large.bytes,
            "different-size fixture distinguishes absolute fees from fee rates");
    node.submit(small.tx);
    node.submit(tied_large.tx);
    node.submit(higher.tx);
    const auto mined = node.mine(alice.owner(), params.genesis_timestamp + 100'000);
    require(identifiers(mined.transactions, 1) == std::vector<Hash>{transaction_id(higher.tx),
                transaction_id(small.tx), transaction_id(tied_large.tx)},
            "miner orders exact fee rates and preserves arrival order across different-size ties");
    require_reward(mined, params, alice.owner(), small.fee + tied_large.fee + higher.fee);
}

void fresh_metadata_test(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    Node node(directory, params);
    const auto points = fund(node, alice.owner(), 1, 8);
    const auto early = spend(node.chain().ledger(), std::span(points).subspan(0, 1), alice, bob.owner(), 1, 3);
    const auto old = spend(node.chain().ledger(), std::span(points).subspan(1, 1), alice, bob.owner(), 1, 1);
    const auto replacement = spend(node.chain().ledger(), std::span(points).subspan(1, 1), alice, bob.owner(), 128, 2);
    const auto old_high = spend(node.chain().ledger(), std::span(points).subspan(2, 1), alice, bob.owner(), 1, 1);
    const auto new_high = spend(node.chain().ledger(), std::span(points).subspan(2, 1), alice, bob.owner(), 1, 4);
    node.submit(early.tx);
    node.submit(old.tx);
    node.submit(old_high.tx);
    // The actual object is nonconst. This controlled fixture changes only public
    // transaction storage and deliberately leaves admission-time scores stale.
    auto& pending = const_cast<std::vector<Transaction>&>(node.pending());
    pending[1] = replacement.tx;
    pending[2] = new_high.tx;
    const auto mined = node.mine(alice.owner(), params.genesis_timestamp + 100'000);
    require(identifiers(mined.transactions, 1) == std::vector<Hash>{transaction_id(new_high.tx),
                transaction_id(early.tx), transaction_id(replacement.tx)},
            "mining derives fees, canonical sizes and identifiers from current signed transactions");
    require_reward(mined, params, alice.owner(), early.fee + replacement.fee + new_high.fee);
    require(encode_transaction(replacement.tx).size() > encode_transaction(old.tx).size() && node.pending().empty(),
            "changed canonical sizes and identifiers do not retain the replaced pending transaction");
}

void conflicting_pending_test(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    for (const bool duplicate : {false, true}) {
        Node node(base / (duplicate ? "duplicate" : "conflict"), params);
        const auto points = fund(node, alice.owner(), 1, 4);
        const auto first = spend(node.chain().ledger(), std::span(points).subspan(0, 1), alice, bob.owner(), 1, 3);
        const auto second = spend(node.chain().ledger(), std::span(points).subspan(1, 1), alice, bob.owner(), 1, 2);
        const auto conflict = spend(node.chain().ledger(), std::span(points).subspan(0, 1), alice, alice.owner(), 1, 2);
        node.submit(first.tx);
        node.submit(second.tx);
        auto& pending = const_cast<std::vector<Transaction>&>(node.pending());
        pending[1] = duplicate ? first.tx : conflict.tx;
        const auto before = identifiers(pending);
        const auto tip = node.chain().tip();
        const auto ledger = node.chain().ledger();
        const auto arrivals = node.chain().arrival_order();
        const auto file = read_file(node.directory() / "mempool.dat", MAX_MEMPOOL_BYTES);
        rejects("selected pending conflicts abort assembly", [&] {
            (void)node.mine(alice.owner(), params.genesis_timestamp + 100'000);
        }, duplicate ? "duplicate transaction" : "same input");
        require(node.chain().tip() == tip && node.chain().ledger() == ledger &&
                    node.chain().arrival_order() == arrivals && identifiers(pending) == before &&
                    read_file(node.directory() / "mempool.dat", MAX_MEMPOOL_BYTES) == file,
                "rejected assembly leaves the selected chain and pending publication unchanged");
        pending[1] = second.tx;
        const auto mined = node.mine(alice.owner(), params.genesis_timestamp + 100'000);
        require(identifiers(mined.transactions, 1) == std::vector<Hash>{transaction_id(first.tx), transaction_id(second.tx)},
                "valid replacement can be mined after conflict rejection");
    }
}

void signature_limit_test(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    std::vector<Payment> payments;
    {
        Node node(directory, params);
        const auto points = fund(node, alice.owner(), 5, 128);
        std::size_t first = 0;
        for (const auto count : {128U, 128U, 128U, 127U, 2U, 1U}) {
            const auto rate = payments.size() < 4 ? 10U : payments.size() == 4 ? 9U : 8U;
            payments.push_back(spend(node.chain().ledger(), std::span(points).subspan(first, count),
                                     alice, bob.owner(), 1, rate));
            first += count;
        }
    }
    write_pending(directory, payments);
    Node node(directory, params);
    require(node.pending().size() == payments.size(), "all signature-limit candidates are valid confirmed-input payments");
    const auto tip = node.chain().tip();
    const auto ledger = node.chain().ledger();
    const auto arrivals = node.chain().arrival_order();
    const auto saved = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
    auto& pending = const_cast<std::vector<Transaction>&>(node.pending());
    std::fill(pending[4].inputs.front().signature.begin(), pending[4].inputs.front().signature.end(), Byte{0});
    const auto corrupted = encode_transaction(pending[4]);
    rejects("all candidates are validated before capacity selection", [&] {
        (void)node.mine(alice.owner(), params.genesis_timestamp + 100'000);
    }, "invalid transaction signature");
    require(node.chain().tip() == tip && node.chain().ledger() == ledger &&
                node.chain().arrival_order() == arrivals && pending.size() == payments.size() &&
                encode_transaction(pending[4]) == corrupted &&
                read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == saved,
            "an invalid candidate that would not fit still aborts mining without publication");
    pending[4] = payments[4].tx;
    std::vector<Hash> expected;
    Amount fees = 0;
    for (const auto index : {0U, 1U, 2U, 3U, 5U}) {
        expected.push_back(transaction_id(payments[index].tx));
        fees += payments[index].fee;
    }
    const auto mined = node.mine(alice.owner(), params.genesis_timestamp + 100'000);
    std::size_t signatures = 0;
    for (const auto& tx : mined.transactions) signatures += tx.inputs.size();
    require(identifiers(mined.transactions, 1) == expected && signatures == MAX_BLOCK_SIGNATURES,
            "miner fills 511 signatures, skips two-input candidate, then fills the last slot");
    require(encode_block(mined).size() + payments[4].bytes < MAX_BLOCK_BYTES,
            "signature fixture is constrained by signatures rather than block bytes");
    require(identifiers(node.pending()) == std::vector<Hash>{transaction_id(payments[4].tx)},
            "signature-limited candidate remains pending for a later block");
    require_reward(mined, params, alice.owner(), fees);
}

void byte_limit_test(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    std::vector<Payment> payments;
    {
        Node node(directory, params);
        const auto points = fund(node, alice.owner(), 4, 128);
        for (std::size_t i = 0; i < 232; ++i)
            payments.push_back(spend(node.chain().ledger(), std::span(points).subspan(i * 2, 2),
                                     alice, bob.owner(), 128, i < 231 ? 3 : 2));
        payments.push_back(spend(node.chain().ledger(), std::span(points).subspan(464, 1), alice, bob.owner(), 1, 1));
    }
    require(payments.front().bytes == 18119 && payments.back().bytes == 5428,
            "byte-limit fixture uses the expected real post-quantum transaction sizes");
    write_pending(directory, payments);
    Node node(directory, params);
    require(node.pending().size() == payments.size(), "all byte-limit candidates survive ordinary pending-file validation");
    std::vector<Hash> expected;
    Amount fees = payments.back().fee;
    for (std::size_t i = 0; i < 231; ++i) {
        expected.push_back(transaction_id(payments[i].tx));
        fees += payments[i].fee;
    }
    expected.push_back(transaction_id(payments.back().tx));
    const auto mined = node.mine(alice.owner(), params.genesis_timestamp + 100'000);
    std::size_t signatures = 0;
    for (const auto& tx : mined.transactions) signatures += tx.inputs.size();
    const auto bytes = encode_block(mined).size();
    require(identifiers(mined.transactions, 1) == expected && signatures == 463,
            "miner skips the oversized payment then admits the later smaller payment");
    require(bytes <= MAX_BLOCK_BYTES && bytes + payments[231].bytes > MAX_BLOCK_BYTES &&
                signatures + payments[231].tx.inputs.size() <= MAX_BLOCK_SIGNATURES,
            "real block bytes are the effective bound while signatures would still fit");
    require(identifiers(node.pending()) == std::vector<Hash>{transaction_id(payments[231].tx)},
            "byte-limited candidate remains pending without losing its confirmed inputs");
    require_reward(mined, params, alice.owner(), fees);
    std::cout << "mining: byte fixture " << bytes << " block bytes, " << signatures << " signatures\n";
}

sqlite3* captured_connection = nullptr;
int capture_connection(sqlite3* database, char**, const sqlite3_api_routines*) {
    if (!captured_connection) captured_connection = database;
    return SQLITE_OK;
}
class ConnectionCapture {
public:
    ConnectionCapture() {
        if (captured_connection || sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_connection)) != SQLITE_OK)
            throw Error("cannot capture mining test connection");
    }
    ~ConnectionCapture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_connection));
        captured_connection = nullptr;
    }
    sqlite3* get() const {
        if (!captured_connection) throw Error("mining connection was not captured");
        return captured_connection;
    }
};
struct ReadAllocationFault {
    bool fired = false;
    static int authorize(void* context, int action, const char* table, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<ReadAllocationFault*>(context);
        if (!self.fired && action == SQLITE_READ && table && std::string_view(table) == "coins") {
            self.fired = true;
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
        }
        return SQLITE_OK;
    }
};
void assembly_allocation_failure(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto params = parameters();
    Hash final_tip{};
    {
        ConnectionCapture capture;
        Node node(directory, params);
        const auto points = fund(node, alice.owner(), 1, 1);
        const auto payment = spend(node.chain().ledger(), points, alice, bob.owner(), 1, 1);
        node.submit(payment.tx);
        const auto tip = node.chain().tip();
        const auto ledger = node.chain().ledger();
        const auto arrivals = node.chain().arrival_order();
        const auto file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        const auto changes = sqlite3_total_changes64(capture.get());
        ReadAllocationFault fault;
        struct ClearAuthorizer {
            sqlite3* database;
            ~ClearAuthorizer() { sqlite3_set_authorizer(database, nullptr, nullptr); }
        } clear{capture.get()};
        require(sqlite3_set_authorizer(capture.get(), ReadAllocationFault::authorize, &fault) == SQLITE_OK,
                "allocation fixture installs a test-only coin-read boundary");
        bool failed = false;
        {
            allocation_fault::Scope restore;
            try { (void)node.mine(alice.owner(), params.genesis_timestamp + 100'000); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK,
                "allocation fixture removes its coin-read boundary");
        require(fault.fired && failed && sqlite3_get_autocommit(capture.get()) != 0 &&
                    sqlite3_txn_state(capture.get(), nullptr) == SQLITE_TXN_NONE,
                "allocation failure inside the selected snapshot preserves its type and closes the transaction");
        require(node.chain().tip() == tip && node.chain().ledger() == ledger &&
                    node.chain().arrival_order() == arrivals &&
                    identifiers(node.pending()) == std::vector<Hash>{transaction_id(payment.tx)} &&
                    read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == file &&
                    sqlite3_total_changes64(capture.get()) == changes,
                "failed snapshot assembly publishes no chain, SQL, pending or file changes");
        const auto mined = node.mine(alice.owner(), params.genesis_timestamp + 100'000);
        require(identifiers(mined.transactions, 1) == std::vector<Hash>{transaction_id(payment.tx)},
                "same node can retry mining after recoverable allocation failure");
        final_tip = node.chain().tip();
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == final_tip && reopened.pending().empty(),
            "successful retry after failed assembly survives restart");
}
}

int main(int argc, char** argv) {
    try {
        const bool allocation_only = argc == 2 && std::string_view(argv[1]) == "--allocation-only";
        if (argc != 1 && !allocation_only) throw Error("usage: mining_tests [--allocation-only]");
        require_crypto();
        range_cursor_test();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        if (!allocation_only) {
            timestamp_boundary_test(temporary.path / "timestamp-boundary", alice.owner());
            rpc_timestamp_test(temporary.path / "rpc-timestamp", alice.owner());
        }
        allocation_bound_test(temporary.path / "allocation-bound", alice, bob);
        if (!allocation_only) {
            ordering_test(temporary.path / "ordering", alice, bob);
            fresh_metadata_test(temporary.path / "fresh-metadata", alice, bob);
            conflicting_pending_test(temporary.path / "conflicting-pending", alice, bob);
            signature_limit_test(temporary.path / "signature-limit", alice, bob);
            byte_limit_test(temporary.path / "byte-limit", alice, bob);
            assembly_allocation_failure(temporary.path / "allocation-failure", alice, bob);
        }
        std::cout << "mining: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
