// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/wallet_economics.hpp"
#include <iostream>
#include <limits>

namespace {
using namespace branch_test;

PaymentRequest prepare(Node& node, std::span<const Hash> owners, const Hash& change,
    const Hash& recipient, Amount amount, const EconomicalPaymentPolicy& policy,
    const PaymentPreparationLimits& budget = {}) {
    std::size_t offset = 0;
    return node.prepare_payment_batches_economical([&]() -> std::optional<WatchOwners> {
        if (offset == owners.size()) return std::nullopt;
        return WatchOwners(owners.subspan(offset++, 1));
    }, change, recipient, amount, policy, budget);
}

void costs_and_bounds() {
    EconomicalPaymentPolicy policy{1000, 2000, 100000, 0, 128, false};
    const auto costs = wallet_fee_costs(policy);
    require(costs.input_cost == 5325 && costs.future_input_cost == 10650 &&
            costs.dust_threshold == 10766 && costs.minimum_change == 10766,
            "economic thresholds use full signed ML-DSA input and output sizes");
    require(wallet_fee_costs({0, 0, 0, 0}).minimum_change == 1,
            "zero-rate policy permits positive change and zero fees");
    const auto quote = quote_fee(1, 2, policy.rate_per_kb);
    require(economical_payment_terms(policy, costs, 30000, 30000 + quote.fee + costs.minimum_change, 1, true)
                ->change == costs.minimum_change, "minimum viable change is inclusive");
    require(!economical_payment_terms(policy, costs, 30000, 30000 + quote.fee + costs.minimum_change - 1, 1, true),
            "one unit below minimum change is refused");
    require(!economical_payment_terms(policy, costs, costs.dust_threshold - 1, 100000, 1, true),
            "recipient dust is refused");
    // At one atomic unit per kB, both complete shapes round to six units.
    // Creating change costs zero additional units in this particular shape.
    const EconomicalPaymentPolicy fractional{1, 1, 100, 100, 1, false};
    const auto rounded = wallet_fee_costs(fractional);
    require(rounded.input_cost == 6 && rounded.future_input_cost == 6 &&
            rounded.dust_threshold == 6 && rounded.minimum_change == 7,
            "fractional marginal fees round up and change retains positive effective value");
    require(!wallet_coin_economics(6, rounded).economical_now &&
            wallet_coin_economics(7, rounded).effective_value == 1,
            "rounded input cost determines the conservative effective value boundary");
    const auto no_change = economical_payment_terms(fractional, rounded, 100, 112, 1, false);
    require(no_change && no_change->quote.fee == 6 && no_change->fee == 12 && no_change->excess_fee == 6,
            "no-change excess can equal the exact rounded cost of change");
    require(!economical_payment_terms(fractional, rounded, 100, 113, 1, false),
            "no-change excess cannot exceed the exact shape difference plus future cost");
    const auto change = economical_payment_terms(fractional, rounded, 100, 113, 1, true);
    require(change && change->fee == 6 && change->change == 7,
            "a one-unit increase reaches the rounded viable change threshold");
    for (const auto bad : {EconomicalPaymentPolicy{1000, 2000, 10, 11},
                           EconomicalPaymentPolicy{1000, 2000, 100000, 0, 0},
                           EconomicalPaymentPolicy{1000, 2000, 100000, 0, MAX_INPUTS + 1},
                           EconomicalPaymentPolicy{std::numeric_limits<Amount>::max(), 2000, 100000, 0},
                           EconomicalPaymentPolicy{1000, std::numeric_limits<Amount>::max(), 100000, 0},
                           EconomicalPaymentPolicy{2000, 1000, 100000, 0, 128, true}})
        rejects("invalid economic policy", [&] { wallet_fee_costs(bad); });
}

void check_subset(const std::filesystem::path& dir, const KeyPair& alice, const KeyPair& bob) {
    const auto a = alice.owner(), b = bob.owner(), recipient = KeyPair::generate().owner();
    Node node(dir, params);
    constexpr Amount amount = 30000;
    const EconomicalPaymentPolicy policy{1000, 2000, 100000, 0, 128, false};
    const auto funding = candidate(node.chain().tip_header(), a, 1, {}, 0,
                                   std::vector<Amount>{36000, 25000, 23000, 5000});
    node.accept_block(funding, now);
    const auto funding2 = candidate(node.chain().tip_header(), b, 2, {}, 0,
                                    std::vector<Amount>{17753});
    node.accept_block(funding2, now);
    const auto request = prepare(node, std::array{a, b, a}, a, recipient, amount, policy);
    const auto review = inspect_economical_payment(request, policy);
    require(review.payment.input_total == 40753 && request.transaction.inputs.size() == 2 &&
            request.transaction.outputs.size() == 1 && review.terms.fee == 10753 &&
            review.terms.excess_fee == 0 && node.pending().empty(),
            "bounded subset finds exact two-input match missed by largest prefix, avoids dust");
    require(encode_payment_request(request) ==
            encode_payment_request(prepare(node, std::array{b, a}, a, recipient, amount, policy)),
            "selection deterministic over reordered and repeated owner pages");
    auto exact_rate = node.prepare_payment(WatchOwners(std::array{a,b}), a, recipient, amount, 5486);
    require(exact_rate.transaction.inputs.size() == 1, "legacy fixed-fee payment remains compatible");
    const auto signed_tx = sign_payment_request(request, std::array{alice,bob}, a, review.payment.txid,
                                                 recipient, amount, review.terms.fee);
    require(encode_transaction(signed_tx).size() + 4 == review.terms.quote.bytes,
            "actual signed framed size matches economical review");
    node.validate_payment(signed_tx);
    auto limited = policy;
    limited.max_inputs = 1;
    rejects("input limit prevents unauthorised extra inputs", [&] {
        prepare(node, std::array{a,b}, a, recipient, amount, limited);
    }, "no economical payment");
    PaymentPreparationLimits budget;
    budget.parent_blocks = 1;
    const auto single_parent = prepare(node, std::array{a,b}, a, recipient, amount, policy, budget);
    require(single_parent.parents.size() == 1 && single_parent.transaction.outputs.size() == 2,
            "selection honors parent body cap while finding a feasible alternate");
    budget.coin_rows = 1;
    rejects("economical selection row budget", [&] {
        prepare(node, std::array{a,b}, a, recipient, amount, policy, budget);
    }, "coin-row budget");
    budget.coin_rows = 100;
    budget.deadline = std::chrono::steady_clock::now();
    rejects("economical selection deadline", [&] {
        prepare(node, std::array{a,b}, a, recipient, amount, policy, budget);
    }, "deadline");
    node.submit(signed_tx);
    const auto reserved = prepare(node, std::array{a,b}, a, recipient, amount, policy);
    for (const auto& in : reserved.transaction.inputs)
        require(std::none_of(signed_tx.inputs.begin(), signed_tx.inputs.end(),
            [&](const auto& used) { return used.previous == in.previous; }), "never choose reserved inputs");
}

void check_excess(const std::filesystem::path& dir, const KeyPair& alice, const KeyPair& bob) {
    const auto owner = alice.owner(), recipient = bob.owner();
    Node node(dir, params);
    constexpr Amount amount = 30000, rate = 1000;
    const auto base = quote_fee(1, 1, rate).fee;
    node.accept_block(candidate(node.chain().tip_header(), owner, 1, {}, 0,
        std::vector<Amount>{amount + base + 10}), now);
    EconomicalPaymentPolicy policy{rate, 2000, 100000, 0};
    rejects("zero excess cap does not donate the fee gap", [&] {
        prepare(node, std::span(&owner, 1), owner, recipient, amount, policy);
    }, "no economical payment");
    policy.max_no_change_excess = 10;
    const auto request = prepare(node, std::span(&owner, 1), owner, recipient, amount, policy);
    const auto review = inspect_economical_payment(request, policy);
    require(request.transaction.outputs.size() == 1 && review.terms.fee == base + 10 &&
            review.terms.quote.fee == base && review.terms.excess_fee == 10 && review.terms.change == 0,
            "only explicitly capped no-change excess is included and independently visible");
    auto strict = policy;
    strict.max_no_change_excess = 9;
    rejects("independent inspection refuses excess", [&] { inspect_economical_payment(request, strict); });
    strict = policy;
    strict.max_fee = base + 9;
    rejects("independent inspection refuses total fee cap", [&] { inspect_economical_payment(request, strict); });
    rejects("signer does not silently round approved fee down to base", [&] {
        sign_payment_request(request, std::span(&alice, 1), owner, review.payment.txid, recipient, amount, base);
    });
    const auto signed_tx = sign_payment_request(request, std::span(&alice, 1), owner,
        review.payment.txid, recipient, amount, review.terms.fee);
    node.validate_payment(signed_tx);
    const auto tampered = [&] { auto copy = request; ++copy.parents.front().outputs.front().amount; return copy; }();
    rejects("policy inspection authenticates parent output", [&] { inspect_economical_payment(tampered, policy); });
}

void check_consolidation(const std::filesystem::path& dir, const KeyPair& alice, const KeyPair& bob) {
    const auto owner = alice.owner(), recipient = bob.owner();
    Node node(dir, params);
    const auto fund = candidate(node.chain().tip_header(), owner, 1, {}, 0,
                                 std::vector<Amount>{80000, 10000, 9000, 8000, 5325, 1});
    node.accept_block(fund, now);
    const EconomicalPaymentPolicy normal{1000, 4000, 100000, 0, 3, false};
    const auto first = prepare(node, std::span(&owner, 1), owner, recipient, 30000, normal);
    require(first.transaction.inputs.size() == 1, "ordinary spend avoids unnecessary inputs");
    auto policy = normal;
    policy.consolidate = true;
    const auto consolidated = prepare(node, std::span(&owner, 1), owner, recipient, 30000, policy);
    const auto review = inspect_economical_payment(consolidated, policy);
    require(consolidated.transaction.inputs.size() == 3 && review.terms.change >= review.costs.minimum_change &&
            std::all_of(review.payment.prevouts.begin(), review.payment.prevouts.end(),
                [&](const auto& out) { return out.amount > review.costs.input_cost; }) &&
            std::count_if(review.payment.prevouts.begin(), review.payment.prevouts.end(),
                [&](const auto& out) { return out.amount < review.costs.dust_threshold; }) == 2,
            "explicit cheap consolidation combines economic inputs that would be dust at future rate");
    auto limited = policy;
    limited.max_fee = quote_fee(2, 2, 1000).fee;
    require(prepare(node, std::span(&owner, 1), owner, recipient, 30000, limited).transaction.inputs.size() == 2,
            "consolidation respects absolute fee cap");
    auto bad = first;
    bad.transaction.outputs.back().amount = review.costs.minimum_change - 1;
    rejects("client rejects uneconomical change", [&] { inspect_economical_payment(bad, normal); });
    auto changed = consolidated;
    changed.transaction.outputs.back().owner = recipient;
    rejects("signer still rejects foreign change", [&] {
        sign_payment_request(changed, std::span(&alice, 1), owner, transaction_id(changed.transaction),
            recipient, 30000, review.terms.fee);
    });
    const auto tx = sign_payment_request(consolidated, std::span(&alice, 1), owner,
        review.payment.txid, recipient, 30000, review.terms.fee);
    node.submit(tx);
    const auto id = review.payment.txid;
    require(encode_payment_request(node.pending_payment_request(id)) == encode_payment_request(consolidated),
            "pending reconstruction preserves the original base and shared parent");
    PaymentPreparationLimits budget;
    budget.coin_rows = tx.inputs.size() - 1;
    rejects("pending request rejects excessive coin lookups", [&] {
        (void)node.pending_payment_request(id, budget);
    }, "coin lookup budget");
    budget.coin_rows = tx.inputs.size();
    budget.parent_blocks = 0;
    rejects("pending request rejects excessive parent bodies", [&] {
        (void)node.pending_payment_request(id, budget);
    }, "parent-block budget");
    budget.parent_blocks = 1;
    budget.deadline = std::chrono::steady_clock::now();
    rejects("pending request rejects elapsed work deadline", [&] {
        (void)node.pending_payment_request(id, budget);
    }, "deadline");
    require(node.pending().size() == 1 && node.pending_id(0) == id,
            "pending reconstruction leaves the exact original in the pool");
    node.mine(owner, now);
    require(node.transaction_status(review.payment.txid).status == TransactionStatus::confirmed,
            "reviewed consolidation confirms through normal node validation");
}

void check_bounded_search(const std::filesystem::path& dir, const KeyPair& alice, const KeyPair& bob) {
    const auto owner = alice.owner();
    Node node(dir, params);
    // 512 distinct confirmed coins: more than the retained subset union.
    for (unsigned page = 0; page < 4; ++page) {
        std::vector<Amount> amounts;
        for (unsigned i = 0; i < 128; ++i) amounts.push_back(20000 + page * 128 + i);
        node.accept_block(candidate(node.chain().tip_header(), owner, page + 1, {}, 0, amounts), now);
    }
    const EconomicalPaymentPolicy policy{1000, 2000, 1000000, 0, 128, false};
    const auto start = std::chrono::steady_clock::now();
    const auto request = prepare(node, std::span(&owner, 1), owner, bob.owner(), 150000, policy);
    const auto review = inspect_economical_payment(request, policy);
    require(request.transaction.inputs.size() >= 10 && request.transaction.inputs.size() <= 128 &&
            (review.terms.change == 0 || review.terms.change >= review.costs.minimum_change),
            "bounded search falls back to a feasible large prefix on fragmented wallet");
    std::cout << "512-coin bounded policy search: " << std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count() << " ms\n";
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        costs_and_bounds();
        check_subset(temporary.path / "subset", alice, bob);
        check_excess(temporary.path / "excess", alice, bob);
        check_consolidation(temporary.path / "consolidate", alice, bob);
        check_bounded_search(temporary.path / "bounded", alice, bob);
        std::cout << checks << " economical wallet selection checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
