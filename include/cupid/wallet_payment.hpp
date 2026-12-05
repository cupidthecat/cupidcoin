// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"

namespace cupid {
inline constexpr std::size_t MAX_UNSIGNED_TRANSACTION_BYTES = 41 + MAX_INPUTS * 64 + MAX_OUTPUTS * 58;
inline constexpr std::size_t MAX_PAYMENT_REQUEST_BYTES = 2'097'152;

/** Version two retains the original single-owner policy. Version three permits
 * several owners, with change authorized separately by the signing wallet. */
enum class PaymentRequestMode : std::uint32_t { single_owner = 2, multi_owner = 3 };

/** A test-network unsigned payment and its distinct parent transactions.
 * Parents have empty witness fields and follow first input-use order. Their base
 * hashes authenticate referenced output contents, but do not prove chain membership.
 */
struct PaymentRequest {
    Transaction transaction;
    std::vector<Transaction> parents;
    PaymentRequestMode mode = PaymentRequestMode::single_owner;
};

struct PaymentIntent {
    Hash owner; // Single-owner mode only; zero in multi-owner mode.
    Hash recipient;
    Amount amount;
    Amount fee;
};

/** The original payment's identity and fee, kept with a reviewed replacement. */
struct ReplacedPayment {
    Hash txid;
    Amount fee;
    bool operator==(const ReplacedPayment&) const = default;
};

struct PaymentInspection {
    PaymentIntent intent;
    Hash txid;
    Amount input_total;
    Amount change;
    std::vector<TxOutput> prevouts;
};

/** Authenticate each referenced output by parent transaction ID and output index,
 * check the restricted payment shape and calculate the exact fee. Require the
 * independently selected network; single-owner requests remain regtest-only.
 */
PaymentInspection inspect_payment_request(const PaymentRequest& request,
                                         std::uint32_t network = REGTEST_NETWORK);

/** Canonical bounded offline encoding, separate from network transactions. */
Bytes encode_payment_request(const PaymentRequest& request, std::uint32_t network = REGTEST_NETWORK);
PaymentRequest decode_payment_request(std::span<const Byte> bytes, std::uint32_t network = REGTEST_NETWORK);

/** Sign only after matching the wallet owner, reviewed transaction ID and payment intent.
 * Every signature commits to every authenticated previous output. An online node must
 * still validate existence, maturity, ownership and signatures against its own ledger.
 */
Transaction sign_payment_request(const PaymentRequest& request, const KeyPair& wallet,
                                 const Hash& expected_txid, const Hash& recipient, Amount amount, Amount fee);

/** Sign a reviewed multi-owner request with locally trusted keys. The caller
 * must establish the change owner independently (e.g. a reserved HD change
 * index). The exact change owner must be among the signing keys, even if the
 * selected inputs happen to cover the amount plus fee exactly. */
Transaction sign_payment_request(const PaymentRequest& request, std::span<const KeyPair> wallets,
                                 const Hash& change_owner, const Hash& expected_txid,
                                 const Hash& recipient, Amount amount, Amount fee,
                                 std::uint32_t network = REGTEST_NETWORK);

/** Shared signing operation for an unsigned single-owner transaction with prevouts
 * already authenticated by the caller through the ledger or parent transaction IDs. */
Transaction sign_selected_payment(Transaction tx, const std::vector<TxOutput>& prevouts,
                                  const KeyPair& wallet);
/** Sign each input with its owning key, after resolving every owner in the
 * trusted prevouts. At most 256 distinct keys may be supplied. */
Transaction sign_selected_payment(Transaction tx, const std::vector<TxOutput>& prevouts,
                                  std::span<const KeyPair> wallets);
} // namespace cupid
