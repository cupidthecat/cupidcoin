// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"

namespace cupid {
inline constexpr std::size_t MAX_UNSIGNED_TRANSACTION_BYTES = 41 + MAX_INPUTS * 64 + MAX_OUTPUTS * 58;
inline constexpr std::size_t MAX_PAYMENT_REQUEST_BYTES = 2'097'152;

/** A regtest-only unsigned single-owner payment and its distinct parent transactions.
 * Parents have empty witness fields and follow first input-use order. Their base
 * hashes authenticate referenced output contents, but do not prove chain membership.
 */
struct PaymentRequest {
    Transaction transaction;
    std::vector<Transaction> parents;
};

struct PaymentIntent {
    Hash owner;
    Hash recipient;
    Amount amount;
    Amount fee;
};

struct PaymentInspection {
    PaymentIntent intent;
    Hash txid;
    Amount input_total;
    Amount change;
    std::vector<TxOutput> prevouts;
};

/** Authenticate each referenced output by parent transaction ID and output index,
 * check the restricted payment shape and calculate the exact fee. */
PaymentInspection inspect_payment_request(const PaymentRequest& request);

/** Canonical bounded offline encoding, separate from network transactions. */
Bytes encode_payment_request(const PaymentRequest& request);
PaymentRequest decode_payment_request(std::span<const Byte> bytes);

/** Sign only after matching the wallet owner, reviewed transaction ID and payment intent.
 * Every signature commits to every authenticated previous output. An online node must
 * still validate existence, maturity, ownership and signatures against its own ledger.
 */
Transaction sign_payment_request(const PaymentRequest& request, const KeyPair& wallet,
                                 const Hash& expected_txid, const Hash& recipient, Amount amount, Amount fee);

/** Shared signing operation for an unsigned single-owner transaction with prevouts
 * already authenticated by the caller through the ledger or parent transaction IDs. */
Transaction sign_selected_payment(Transaction tx, const std::vector<TxOutput>& prevouts,
                                  const KeyPair& wallet);
/** Sign each input with its owning key, after resolving every owner in the
 * trusted prevouts. At most 256 distinct keys may be supplied. */
Transaction sign_selected_payment(Transaction tx, const std::vector<TxOutput>& prevouts,
                                  std::span<const KeyPair> wallets);
} // namespace cupid
