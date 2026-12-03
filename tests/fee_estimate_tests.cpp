// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/fee_estimate.hpp"
#include <limits>
#include <iostream>
#include <utility>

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
    const auto pair_undo = node.chain().delta(id(fixture.a2));
    require(!pair_undo->spent.contains(point(fixture.p)) &&
            !pair_undo->created.contains(point(fixture.p)),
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

    // Rewrite the persistent undo with a recomputed checksum. Historical
    // reads must compare it with the independently retained index digest.
    Database database(directory);
    const auto block = id(fixture.b4);
    const auto original = *node.chain().delta(block);
    auto delta = original;
    const auto replace = [&](const LedgerDelta& value) {
        const auto undo = stored_delta(value);
        const auto hash = tagged_hash_parts("CupidCoin/chainstate-record/v1",
                                            {block, node.chain().entry(block).work, undo});
        database.execute("UPDATE blocks SET undo=" + blob(undo) + ",state_hash=" + blob(hash) +
                         " WHERE id=" + blob(block));
    };
    ++delta.spent.begin()->second.output.amount;
    replace(delta);
    rejects("corrupt undo amount", [&] { observe_fee_rate(node); }, "undo commitment");
    delta = original;
    delta.spent.clear();
    replace(delta);
    rejects("missing undo input", [&] { observe_fee_rate(node); }, "undo commitment");
    delta = original;
    delta.created.erase(delta.created.begin());
    replace(delta);
    rejects("missing delta creation", [&] { observe_fee_rate(node); }, "undo commitment");
    replace(original);

    // A body outside the requested window must not be read; a corrupted body
    // within the window must abort the observation entirely.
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

void check_rate_selection(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto change = alice.owner();
    const auto recipient = KeyPair::generate().owner();
    const auto gap_owner = KeyPair::generate().owner();
    constexpr Amount rate = 1000, amount = 10000;
    const auto no_change = quote_fee(1, 1, rate);
    const auto with_change = quote_fee(1, 2, rate);
    Node node(directory / "single", params);
    const auto fund = candidate(node.chain().tip_header(), change, 1, {}, 0,
        std::vector<Amount>{amount + no_change.fee + 1, amount + with_change.fee + 20,
                            amount + with_change.fee + 10});
    node.accept_block(fund, now);
    const auto prepare = [&](Node& source, std::span<const Hash> owners, const Hash& change_owner,
                             Amount value, Amount selected_rate, const PaymentPreparationLimits& budget = {}) {
        std::size_t offset = 0;
        return source.prepare_payment_batches_at_rate([&]() -> std::optional<WatchOwners> {
            if (offset == owners.size()) return std::nullopt;
            return WatchOwners(owners.subspan(offset++, 1));
        }, change_owner, recipient, value, selected_rate, budget);
    };
    const auto request = prepare(node, std::span(&change, 1), change, amount, rate);
    const auto review = inspect_payment_request(request);
    require(request.transaction.inputs.front().previous == point(fund.transactions.front(), 2) &&
            review.change == 10 && review.intent.fee == with_change.fee,
            "smallest valid single coin wins without donating the gap coin");
    const auto tx = sign_payment_request(request, std::span(&alice, 1), change,
                                         review.txid, recipient, amount, review.intent.fee);
    require(framed_size(tx) == with_change.bytes, "reviewed framed bytes match signed transaction");
    node.submit(tx);
    require(inspect_payment_request(prepare(node, std::span(&change, 1), change, amount, rate)).change == 20,
            "rate selection excludes pending reserved inputs");
    const auto exact = candidate(node.chain().tip_header(), bob.owner(), 2, {}, 0,
        std::vector<Amount>{amount + no_change.fee});
    node.accept_block(exact, now);
    const auto exact_request = prepare(node, std::array{change, bob.owner()}, change, amount, rate);
    require(exact_request.transaction.inputs.front().previous == point(exact.transactions.front()) &&
            exact_request.transaction.outputs.size() == 1 &&
            inspect_payment_request(exact_request).intent.fee == no_change.fee,
            "exact no-change coin in another owner page wins");
    node.accept_block(candidate(node.chain().tip_header(), gap_owner, 3, {}, 0,
        std::vector<Amount>{amount + no_change.fee + 1}), now);
    rejects("fee gap without valid change", [&] {
        prepare(node, std::span(&gap_owner, 1), gap_owner, amount, rate);
    }, "no exact fee-rate");
    const auto free_request = prepare(node, std::span(&gap_owner, 1), gap_owner, amount, 0);
    require(inspect_payment_request(free_request).intent.fee == 0,
            "zero rate remains an explicit fee choice");
    rejects("unaffordable rate", [&] {
        prepare(node, std::span(&change, 1), change, amount, std::numeric_limits<Amount>::max());
    }, "money range");
    rejects("missing change owner", [&] {
        prepare(node, std::span(&gap_owner, 1), change, amount, rate);
    }, "change owner");

    Node multi(directory / "multi", params);
    multi.accept_block(candidate(multi.chain().tip_header(), change, 1, {}, 0,
        std::vector<Amount>{30000, 100}), now);
    multi.accept_block(candidate(multi.chain().tip_header(), bob.owner(), 2, {}, 0,
        std::vector<Amount>{20000, 100}), now);
    const auto multiple = prepare(multi, std::array{change, change, bob.owner()}, change, 35000, rate);
    const auto multiple_review = inspect_payment_request(multiple);
    const auto multiple_quote = quote_fee(2, 2, rate);
    require(multiple.transaction.inputs.size() == 2 && multiple_review.input_total == 50000 &&
            multiple_review.intent.fee == multiple_quote.fee &&
            multiple_review.change == 15000 - multiple_quote.fee && multi.pending().empty(),
            "multi-owner pages account for input cost and do not double-count repeated owners");
    const auto signed_multi = sign_payment_request(multiple, std::array{alice, bob}, change,
        multiple_review.txid, recipient, 35000, multiple_review.intent.fee);
    multi.validate_payment(signed_multi);
    require(framed_size(signed_multi) == multiple_quote.bytes, "multi-owner quote matches signed bytes");
    PaymentPreparationLimits budget;
    budget.coin_rows = 1;
    rejects("rate payment row budget", [&] {
        prepare(multi, std::array{change, bob.owner()}, change, 35000, rate, budget);
    }, "coin-row budget");
    budget.coin_rows = 100;
    budget.parent_blocks = 1;
    rejects("rate payment parent budget", [&] {
        prepare(multi, std::array{change, bob.owner()}, change, 35000, rate, budget);
    }, "parent-block budget");
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        check_quote();
        check_rate_selection(temporary.path / "rate", alice, bob);
        check_fork(temporary.path / "fork", alice, bob);
        check_window(temporary.path / "window", alice);
        std::cout << checks << " fee observation and quote checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
