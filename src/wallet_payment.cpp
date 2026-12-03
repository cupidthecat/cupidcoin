// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_payment.hpp"

namespace cupid {
PaymentIntent payment_intent(const PaymentRequest& request) {
    const auto& tx = request.transaction;
    if (tx.version != 1 || tx.network != REGTEST_NETWORK || tx.coinbase ||
        tx.lock_height != 0 || tx.coinbase_height != 0 || tx.coinbase_nonce != 0 ||
        tx.inputs.empty() || tx.inputs.size() > MAX_INPUTS ||
        tx.outputs.empty() || tx.outputs.size() > 2 || request.prevouts.size() != tx.inputs.size())
        throw Error("invalid unsigned regtest payment shape");

    const auto owner = request.prevouts.front().owner;
    if (is_zero(owner)) throw Error("invalid payment owner");
    std::set<OutPoint> seen;
    Amount value_in = 0;
    for (std::size_t i = 0; i < tx.inputs.size(); ++i) {
        const auto& input = tx.inputs[i];
        const auto& output = request.prevouts[i];
        if (input.sequence != 0xffffffffU || !input.public_key.empty() || !input.signature.empty() ||
            input.previous.index >= MAX_OUTPUTS || !seen.insert(input.previous).second)
            throw Error("invalid or duplicate unsigned payment input");
        if (output.owner != owner || output.scheme != ML_DSA_65 || output.amount == 0 ||
            output.amount > MAX_MONEY - value_in)
            throw Error("invalid payment previous output");
        value_in += output.amount;
    }
    Amount value_out = 0;
    for (const auto& output : tx.outputs) {
        if (is_zero(output.owner) || output.scheme != ML_DSA_65 || output.amount == 0 ||
            output.amount > MAX_MONEY - value_out)
            throw Error("invalid payment output");
        value_out += output.amount;
    }
    if (tx.outputs.size() == 2 && tx.outputs[1].owner != owner)
        throw Error("payment change does not return to the input owner");
    if (value_out > value_in) throw Error("payment spends more than its claimed inputs");
    return {owner, tx.outputs.front().owner, tx.outputs.front().amount, value_in - value_out};
}

Transaction sign_payment_request(const PaymentRequest& request, const KeyPair& wallet,
                                 const Hash& recipient, Amount amount, Amount fee) {
    const auto intent = payment_intent(request);
    if (intent.owner != wallet.owner() || intent.recipient != recipient ||
        intent.amount != amount || intent.fee != fee)
        throw Error("payment request does not match the wallet, recipient, amount and fee");
    auto tx = request.transaction;
    const auto public_key = wallet.public_key();
    for_each_signing_message(tx, request.prevouts, [&](std::size_t i, std::span<const Byte> message) {
        tx.inputs[i].public_key = public_key;
        tx.inputs[i].signature = wallet.sign(message);
    });
    // Check the completed encoding before returning anything to the caller.
    (void)encode_transaction(tx);
    return tx;
}
} // namespace cupid
