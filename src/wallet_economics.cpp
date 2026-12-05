// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_economics.hpp"
#include <algorithm>
#include <limits>

namespace cupid {
namespace {
Amount marginal_cost(Amount rate, std::size_t bytes) {
    static_assert(MAX_MONEY <= std::numeric_limits<Amount>::max() / 1000);
    if (bytes == 0 || rate > MAX_MONEY * 1000 / bytes)
        throw Error("wallet marginal fee exceeds money range");
    const auto scaled = rate * bytes;
    return scaled / 1000 + (scaled % 1000 != 0 ? 1 : 0);
}
}

FeeBumpTerms prepare_fee_bump(PaymentRequest& request, const Hash& expected_original_id,
                             Amount fee, std::uint32_t network) {
    const auto original = inspect_payment_request(request, network);
    if (original.txid != expected_original_id)
        throw Error("payment request does not match the reviewed original transaction ID");
    auto& tx = request.transaction;
    if (tx.outputs.size() != 2 || tx.outputs[1].owner == original.intent.recipient)
        throw Error("fee bump requires a distinct change output");
    if (fee <= original.intent.fee || fee - original.intent.fee > original.change)
        throw Error("the additional fee must come from the original change");

    const auto increase = fee - original.intent.fee;
    const auto remaining_change = original.change - increase;
    const auto bytes = quote_fee(tx.inputs.size(), remaining_change == 0 ? 1 : 2, 0).bytes;
    // A smaller or equal signed size also guarantees that the fee rate increases.
    if (increase < bytes * REPLACEMENT_INCREMENT_PER_BYTE)
        throw Error("fee bump does not cover the incremental framed-byte fee");
    if (remaining_change == 0) tx.outputs.pop_back();
    else tx.outputs[1].amount = remaining_change;
    return {{original.txid, original.intent.fee}, bytes};
}

WalletFeeCosts wallet_fee_costs(const EconomicalPaymentPolicy& policy) {
    if (policy.max_inputs == 0 || policy.max_inputs > MAX_INPUTS ||
        policy.max_fee > MAX_MONEY || policy.max_no_change_excess > policy.max_fee)
        throw Error("invalid wallet fee policy bounds");
    if (policy.consolidate && policy.future_rate_per_kb <= policy.rate_per_kb)
        throw Error("consolidation requires a future fee rate above the current rate");
    // Validate the complete permitted shape and bound future opportunity cost.
    (void)quote_fee(policy.max_inputs, 2, policy.rate_per_kb);
    (void)quote_fee(policy.max_inputs, 2, policy.future_rate_per_kb);
    const auto one = quote_fee(1, 1, 0).bytes;
    const auto input_bytes = quote_fee(2, 1, 0).bytes - one;
    const auto output_bytes = quote_fee(1, 2, 0).bytes - one;
    WalletFeeCosts costs;
    costs.input_cost = marginal_cost(policy.rate_per_kb, input_bytes);
    costs.future_input_cost = marginal_cost(policy.future_rate_per_kb, input_bytes);
    costs.dust_threshold = marginal_cost(policy.future_rate_per_kb, input_bytes + output_bytes);
    costs.minimum_change = std::max(costs.dust_threshold, costs.future_input_cost + 1);
    return costs;
}

WalletCoinEconomics wallet_coin_economics(Amount value, const WalletFeeCosts& costs) {
    return {value > costs.input_cost ? value - costs.input_cost : 0,
        value < costs.dust_threshold, value > costs.input_cost};
}

std::optional<EconomicalPaymentTerms> economical_payment_terms(
    const EconomicalPaymentPolicy& policy, const WalletFeeCosts& costs,
    Amount amount, Amount input_total, std::size_t inputs, bool with_change) {
    if (amount == 0 || amount < costs.dust_threshold || amount > MAX_MONEY ||
        input_total > MAX_MONEY || input_total < amount || inputs == 0 ||
        inputs > policy.max_inputs || inputs > MAX_INPUTS)
        return std::nullopt;
    const auto quote = quote_fee(inputs, with_change ? 2 : 1, policy.rate_per_kb);
    const auto available = input_total - amount;
    if (available < quote.fee || quote.fee > policy.max_fee) return std::nullopt;
    const auto remainder = available - quote.fee;
    if (with_change) {
        if (remainder < costs.minimum_change) return std::nullopt;
        return EconomicalPaymentTerms{quote.fee, remainder, 0, quote};
    }
    if (available > policy.max_fee || remainder > policy.max_no_change_excess) return std::nullopt;
    // Even explicitly authorized excess must not cost more than making
    // change now and spending its input at the independent future rate.
    const auto creation = quote_fee(inputs, 2, policy.rate_per_kb).fee - quote.fee;
    if (remainder > creation + costs.future_input_cost) return std::nullopt;
    return EconomicalPaymentTerms{available, 0, remainder, quote};
}

EconomicalPaymentInspection inspect_economical_payment(const PaymentRequest& request,
    const EconomicalPaymentPolicy& policy, std::uint32_t network) {
    const auto costs = wallet_fee_costs(policy);
    auto payment = inspect_payment_request(request, network);
    if (request.mode != PaymentRequestMode::multi_owner ||
        std::any_of(payment.prevouts.begin(), payment.prevouts.end(), [&](const auto& output) {
            return !wallet_coin_economics(output.amount, costs).economical_now;
        }))
        throw Error("payment contains an uneconomical input or unsupported request mode");
    const auto terms = economical_payment_terms(policy, costs, payment.intent.amount,
        payment.input_total, request.transaction.inputs.size(), request.transaction.outputs.size() == 2);
    if (!terms || terms->fee != payment.intent.fee || terms->change != payment.change)
        throw Error("payment violates the reviewed economical fee policy");
    return {std::move(payment), costs, *terms};
}
} // namespace cupid
