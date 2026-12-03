// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"

namespace cupid {
inline constexpr std::size_t MAX_PAYMENT_REQUEST_BYTES = 16'384;

/** A regtest-only unsigned single-owner payment and its ordered previous outputs.
 * Previous outputs are claims from the preparing node, not proofs of chain membership.
 */
struct PaymentRequest {
    Transaction transaction;
    std::vector<TxOutput> prevouts;
};

struct PaymentIntent {
    Hash owner;
    Hash recipient;
    Amount amount;
    Amount fee;
};

/** Check the restricted payment shape, ownership claims and exact value conservation. */
PaymentIntent payment_intent(const PaymentRequest& request);

/** Canonical bounded offline encoding, separate from network transactions. */
Bytes encode_payment_request(const PaymentRequest& request);
PaymentRequest decode_payment_request(std::span<const Byte> bytes);

/** Sign only after matching the wallet owner and independently supplied payment intent.
 * Every signature commits to every claimed previous output. An online node must
 * still validate existence, maturity, ownership and signatures against its own ledger.
 */
Transaction sign_payment_request(const PaymentRequest& request, const KeyPair& wallet,
                                 const Hash& recipient, Amount amount, Amount fee);
} // namespace cupid
