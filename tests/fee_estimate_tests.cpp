// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/fee_estimate.hpp"
#include <limits>
#include <iostream>

namespace {
using namespace branch_test;

std::uint64_t framed_size(const Transaction& tx) {
    return encode_transaction(tx).size() + 4;
}

void observation_is(const FeeObservation& observation, const Block& tip,
                    std::uint64_t blocks, std::uint64_t sampled, std::uint64_t transactions,
                    Amount fee, std::uint64_t bytes, FeeObservationStatus status) {
    require(observation.tip == id(tip) && observation.tip_height == tip.header.height &&
            observation.scanned_blocks == blocks && observation.sample_blocks == sampled &&
            observation.transactions == transactions && observation.total_fee == fee &&
            observation.total_bytes == bytes && observation.status == status,
            "observation reports exact selected tip, sample and fee totals");
    if (bytes == 0) {
        require(!observation.rate_per_kb, "no data has no rate");
    } else {
        // Small fixture values: the numerator fits without decomposition.
        require(observation.rate_per_kb == (fee * 1000 + bytes - 1) / bytes,
                "observed rate is the byte-weighted ceiling in atomic units per kB");
    }
}

void check_fork(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    Node node(directory, params);
    observation_is(observe_fee_rate(node), fixture.genesis, 0, 0, 0, 0, 0, FeeObservationStatus::no_data);
    rejects("zero block count", [&] { observe_fee_rate(node, 0); });
    rejects("oversized block count", [&] { observe_fee_rate(node, 17); });
    rejects("wrong tip at genesis", [&] { observe_fee_rate(node, 1, Hash{}); });
    node.accept_block(fixture.funding, now);
    observation_is(observe_fee_rate(node), fixture.funding, 1, 0, 0, 0, 0, FeeObservationStatus::no_data);
    node.accept_block(fixture.a2, now);
    const auto pair_bytes = framed_size(fixture.p) + framed_size(fixture.q);
    observation_is(observe_fee_rate(node, 1), fixture.a2, 1, 1, 2, 3000,
                   pair_bytes, FeeObservationStatus::low_sample);
    // P pays a recipient and returns change; Q spends the recipient output in
    // the same block. Its previous output is absent from the net delta.
    require(!node.chain().entry(id(fixture.a2)).delta.spent.contains(point(fixture.p)) &&
            !node.chain().entry(id(fixture.a2)).delta.created.contains(point(fixture.p)),
            "fixture contains a canceled intra-block output");
    node.accept_block(fixture.a3, now);
    node.accept_block(fixture.a4, now);
    node.submit(fixture.t);
    const auto a_tip = id(fixture.a4);
    observation_is(observe_fee_rate(node, 16, a_tip), fixture.a4, 4, 2, 3, 7000,
                   pair_bytes + framed_size(fixture.s), FeeObservationStatus::low_sample);
    observation_is(observe_fee_rate(node, 1), fixture.a4, 1, 0, 0, 0, 0, FeeObservationStatus::no_data);
    for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4})
        node.accept_block(*block, now);
    observation_is(observe_fee_rate(node), fixture.a4, 4, 2, 3, 7000,
                   pair_bytes + framed_size(fixture.s), FeeObservationStatus::low_sample);
    node.accept_block(fixture.b5, now);
    rejects("stale tip after reorganization", [&] { observe_fee_rate(node, 16, a_tip); }, "tip changed");
    observation_is(observe_fee_rate(node), fixture.b5, 5, 2, 3, 9000,
                   pair_bytes + framed_size(fixture.z), FeeObservationStatus::low_sample);
    observation_is(observe_fee_rate(node, 2), fixture.b5, 2, 1, 1, 6000,
                   framed_size(fixture.z), FeeObservationStatus::low_sample);

    // Corrupt the loaded undo in memory in this disposable fixture. The
    // altered amount still fits MAX_MONEY, but the signature commits the
    // original prevout and must prevent returning a misleading rate.
    auto& delta = const_cast<LedgerDelta&>(node.chain().entry(id(fixture.b4)).delta);
    const auto original = delta;
    ++delta.spent.begin()->second.output.amount;
    rejects("corrupt undo amount", [&] { observe_fee_rate(node); });
    delta = original;
    delta.spent.clear();
    rejects("missing undo input", [&] { observe_fee_rate(node); });
    delta = original;
    delta.created.erase(delta.created.begin());
    rejects("missing delta creation", [&] { observe_fee_rate(node); }, "delta disagree");
    delta = original;

    // A body outside the requested window must not be read; a corrupted body
    // within the window must abort the observation entirely.
    Database database(directory);
    database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE id=" + blob(id(fixture.b3)));
    observation_is(observe_fee_rate(node, 2), fixture.b5, 2, 1, 1, 6000,
                   framed_size(fixture.z), FeeObservationStatus::low_sample);
    rejects("corrupt selected body commitment", [&] { observe_fee_rate(node, 3); });
}

void check_window(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const auto owner = key.owner();
    auto block = candidate(genesis_block(params).header, owner, 1);
    node.accept_block(block, now);
    auto previous = block.transactions.front();
    auto previous_height = block.header.height;
    std::uint64_t total_bytes = 0;
    for (unsigned i = 0; i < 3; ++i) {
        std::vector<Transaction> transactions;
        for (unsigned j = 0; j < (i == 2 ? 2U : 3U); ++j) {
            // Spend the last output in each iteration, with zero fees. This
            // exercises no-data versus a real zero rate and same-block chains.
            auto next = spend(point(previous), coin(previous, previous_height), key, owner, 0);
            total_bytes += framed_size(next);
            transactions.push_back(next);
            previous = std::move(next);
            previous_height = block.header.height + 1;
        }
        block = candidate(block.header, owner, 2 + i, std::move(transactions));
        node.accept_block(block, now);
        if (i == 0) observation_is(observe_fee_rate(node), block, 2, 1, 3, 0,
                                   total_bytes, FeeObservationStatus::low_sample);
    }
    observation_is(observe_fee_rate(node), block, 4, 3, 8, 0,
                   total_bytes, FeeObservationStatus::observed);
    for (unsigned i = 0; i < 16; ++i) {
        block = candidate(block.header, owner, 10 + i);
        node.accept_block(block, now);
    }
    observation_is(observe_fee_rate(node), block, 16, 0, 0, 0, 0, FeeObservationStatus::no_data);
}

void check_quote() {
    for (const auto inputs : {std::size_t{1}, std::size_t{2}, MAX_INPUTS}) {
        for (const auto outputs : {std::size_t{1}, std::size_t{2}, MAX_OUTPUTS}) {
            Transaction tx;
            tx.inputs.resize(inputs);
            tx.outputs.resize(outputs);
            for (auto& input : tx.inputs) {
                input.public_key.resize(PUBLIC_KEY_BYTES);
                input.signature.resize(SIGNATURE_BYTES);
            }
            const auto size = framed_size(tx);
            for (const Amount rate : {Amount{0}, Amount{1}, Amount{1000}, Amount{1234567}}) {
                const auto quote = quote_fee(inputs, outputs, rate);
                require(quote.bytes == size && quote.fee == (rate * size + 999) / 1000,
                        "quote matches actual signed serialization and rounds fee upward");
            }
        }
    }
    rejects("no inputs", [&] { quote_fee(0, 1, 1); });
    rejects("no outputs", [&] { quote_fee(1, 0, 1); });
    rejects("too many inputs", [&] { quote_fee(MAX_INPUTS + 1, 1, 1); });
    rejects("too many outputs", [&] { quote_fee(1, MAX_OUTPUTS + 1, 1); });
    rejects("huge input count", [&] { quote_fee(std::numeric_limits<std::size_t>::max(), 1, 1); });
    rejects("huge rate", [&] { quote_fee(1, 1, std::numeric_limits<Amount>::max()); });
    const auto size = quote_fee(1, 1, 0).bytes;
    const auto near_limit = (MAX_MONEY * 1000) / size;
    require(quote_fee(1, 1, near_limit).fee == (near_limit * size + 999) / 1000,
            "quote accepts fee immediately below money limit");
    rejects("fee beyond money range", [&] { quote_fee(1, 1, near_limit + 1); });
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        check_quote();
        check_fork(temporary.path / "fork", alice, bob);
        check_window(temporary.path / "window", alice);
        std::cout << checks << " fee observation and quote checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
