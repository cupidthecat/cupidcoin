// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/fee_estimate.hpp"
#include "cupid/wallet_payment.hpp"

namespace cupid {
struct FeeBumpTerms {
    Hash original_id;
    Amount original_fee;
    std::size_t framed_bytes;
};

/** Prepare a replacement from the original reviewed unsigned request. The
 * extra fee comes from its distinct change output, which is removed if
 * consumed in full. Failure leaves the request intact. The caller must still
 * review, sign and submit the new ID through the normal payment paths. */
FeeBumpTerms prepare_fee_bump(PaymentRequest& request, const Hash& expected_original_id,
                             Amount fee, std::uint32_t network = REGTEST_NETWORK);

/** Explicit wallet-only policy. All rates use atomic units per 1,000 signed
 * framed bytes; fee limits are absolute atomic units. A zero excess cap
 * requires exact fees even when no change is created. */
struct EconomicalPaymentPolicy {
    Amount rate_per_kb{};
    Amount future_rate_per_kb{};
    Amount max_fee{};
    Amount max_no_change_excess{};
    std::size_t max_inputs = MAX_INPUTS;
    bool consolidate = false;
    bool operator==(const EconomicalPaymentPolicy&) const = default;
};

struct WalletFeeCosts {
    Amount input_cost{};
    Amount future_input_cost{};
    Amount dust_threshold{};
    Amount minimum_change{};
};

/** Model marginal input/output costs using the actual fixed ML-DSA sizes.
 * This is wallet policy, not a consensus or mempool relay threshold. */
WalletFeeCosts wallet_fee_costs(const EconomicalPaymentPolicy& policy);

struct WalletCoinEconomics {
    Amount effective_value{};
    bool dust_at_future_rate{};
    bool economical_now{};
};
/** Public amount classification; maturity and reservations must be checked
 * separately against the selected node snapshot. */
WalletCoinEconomics wallet_coin_economics(Amount value, const WalletFeeCosts& costs);

struct EconomicalPaymentTerms {
    Amount fee{};
    Amount change{};
    Amount excess_fee{};
    FeeQuote quote{};
};

/** Return the permitted terms for a particular input sum and shape, or no
 * terms if it violates the policy. Caller supplies independently reviewed
 * policy and recipient amount. */
std::optional<EconomicalPaymentTerms> economical_payment_terms(
    const EconomicalPaymentPolicy& policy, const WalletFeeCosts& costs,
    Amount amount, Amount input_total, std::size_t inputs, bool with_change);

struct EconomicalPaymentInspection {
    PaymentInspection payment;
    WalletFeeCosts costs;
    EconomicalPaymentTerms terms;
};

/** Authenticate parents and independently recompute all policy terms.
 * The caller still authorizes the recipient, amount, exact fee, transaction
 * ID and change address; these checks do not establish chain membership. */
EconomicalPaymentInspection inspect_economical_payment(const PaymentRequest& request,
    const EconomicalPaymentPolicy& policy, std::uint32_t network = REGTEST_NETWORK);
} // namespace cupid
