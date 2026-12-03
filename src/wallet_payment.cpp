// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_payment.hpp"
#include <utility>

namespace cupid {
namespace {
bool unsigned_input(const TxInput& input) {
    return input.sequence == 0xffffffffU && input.public_key.empty() && input.signature.empty() &&
           input.previous.index < MAX_OUTPUTS;
}

Amount checked_output_total(const std::vector<TxOutput>& outputs) {
    Amount total = 0;
    for (const auto& output : outputs) {
        if (is_zero(output.owner) || output.scheme != ML_DSA_65 || output.amount == 0 ||
            output.amount > MAX_MONEY - total)
            throw Error("invalid payment output");
        total += output.amount;
    }
    return total;
}

} // namespace

PaymentInspection inspect_payment_request(const PaymentRequest& request, std::uint32_t network) {
    if (request.mode != PaymentRequestMode::single_owner && request.mode != PaymentRequestMode::multi_owner)
        throw Error("unsupported payment request mode");
    const bool single_owner = request.mode == PaymentRequestMode::single_owner;
    const auto& tx = request.transaction;
    if (!supported_test_network(network) || (single_owner && network != REGTEST_NETWORK) ||
        tx.version != 1 || tx.network != network || tx.coinbase ||
        tx.lock_height != 0 || tx.coinbase_height != 0 || tx.coinbase_nonce != 0 ||
        tx.inputs.empty() || tx.inputs.size() > MAX_INPUTS ||
        tx.outputs.empty() || tx.outputs.size() > 2 || request.parents.empty() ||
        request.parents.size() > tx.inputs.size())
        throw Error("invalid unsigned payment shape or network");

    std::map<Hash, const Transaction*> parents;
    std::size_t next_parent = 0;
    std::set<OutPoint> seen;
    std::vector<TxOutput> prevouts;
    prevouts.reserve(tx.inputs.size());
    Amount value_in = 0;
    for (const auto& input : tx.inputs) {
        if (!unsigned_input(input) || !seen.insert(input.previous).second)
            throw Error("invalid or duplicate unsigned payment input");
        auto found = parents.find(input.previous.txid);
        if (found == parents.end()) {
            if (next_parent == request.parents.size()) throw Error("missing payment parent transaction");
            const auto& parent = request.parents[next_parent++];
            if (parent.version != 1 || parent.network != network || parent.outputs.empty() ||
                parent.outputs.size() > MAX_OUTPUTS || parent.inputs.size() > MAX_INPUTS ||
                (parent.coinbase ? !parent.inputs.empty() || parent.lock_height != 0 :
                 parent.inputs.empty() || parent.coinbase_height != 0 || parent.coinbase_nonce != 0))
                throw Error("invalid payment parent transaction shape");
            std::set<OutPoint> parent_inputs;
            for (const auto& parent_input : parent.inputs)
                if (!unsigned_input(parent_input) || !parent_inputs.insert(parent_input.previous).second)
                    throw Error("invalid or duplicate parent input");
            (void)checked_output_total(parent.outputs);
            if (transaction_id(parent) != input.previous.txid)
                throw Error("payment parent hash does not match input outpoint");
            found = parents.emplace(input.previous.txid, &parent).first;
        }
        const auto& outputs = found->second->outputs;
        if (input.previous.index >= outputs.size()) throw Error("payment parent output index out of range");
        const auto& output = outputs[input.previous.index];
        if ((single_owner && !prevouts.empty() && output.owner != prevouts.front().owner) ||
            output.amount > MAX_MONEY - value_in)
            throw Error("invalid payment previous output");
        value_in += output.amount;
        prevouts.push_back(output);
    }
    if (next_parent != request.parents.size()) throw Error("unexpected extra payment parent transaction");
    const auto owner = single_owner ? prevouts.front().owner : Hash{};
    const auto value_out = checked_output_total(tx.outputs);
    if (single_owner && tx.outputs.size() == 2 && tx.outputs[1].owner != owner)
        throw Error("payment change does not return to the input owner");
    if (value_out > value_in) throw Error("payment spends more than its authenticated inputs");
    return {{owner, tx.outputs.front().owner, tx.outputs.front().amount, value_in - value_out},
            transaction_id(tx), value_in, value_out - tx.outputs.front().amount, std::move(prevouts)};
}

Transaction sign_selected_payment(Transaction tx, const std::vector<TxOutput>& prevouts,
                                  const KeyPair& wallet) {
    return sign_selected_payment(std::move(tx), prevouts, std::span(&wallet, 1));
}

Transaction sign_selected_payment(Transaction tx, const std::vector<TxOutput>& prevouts,
                                  std::span<const KeyPair> wallets) {
    if (wallets.empty() || wallets.size() > 256 || tx.inputs.empty() ||
        tx.inputs.size() != prevouts.size()) throw Error("invalid payment signing key or input count");
    struct Signer { const KeyPair* key; Bytes public_key; };
    std::map<Hash, Signer> signers;
    for (const auto& wallet : wallets) {
        auto public_key = wallet.public_key();
        const auto owner = key_commitment(public_key);
        if (!signers.emplace(owner, Signer{&wallet, std::move(public_key)}).second)
            throw Error("duplicate payment signing owner");
    }
    std::vector<const Signer*> selected;
    selected.reserve(prevouts.size());
    for (std::size_t i = 0; i < prevouts.size(); ++i) {
        const auto& output = prevouts[i];
        const auto found = signers.find(output.owner);
        if (!unsigned_input(tx.inputs[i]) || output.scheme != ML_DSA_65 || found == signers.end())
            throw Error("invalid unsigned input or missing owning payment key");
        selected.push_back(&found->second);
    }
    for_each_signing_message(tx, prevouts, [&](std::size_t i, std::span<const Byte> message) {
        tx.inputs[i].public_key = selected[i]->public_key;
        tx.inputs[i].signature = selected[i]->key->sign(message);
    });
    // Check the completed encoding before returning anything to the caller.
    (void)encode_transaction(tx);
    return tx;
}

Transaction sign_payment_request(const PaymentRequest& request, const KeyPair& wallet,
                                 const Hash& expected_txid, const Hash& recipient, Amount amount, Amount fee) {
    const auto checked = inspect_payment_request(request);
    const auto& intent = checked.intent;
    if (request.mode != PaymentRequestMode::single_owner || checked.txid != expected_txid || intent.owner != wallet.owner() ||
        intent.recipient != recipient || intent.amount != amount || intent.fee != fee)
        throw Error("payment request does not match the reviewed transaction, wallet, recipient, amount and fee");
    return sign_selected_payment(request.transaction, checked.prevouts, wallet);
}

Transaction sign_payment_request(const PaymentRequest& request, std::span<const KeyPair> wallets,
                                 const Hash& change_owner, const Hash& expected_txid,
                                 const Hash& recipient, Amount amount, Amount fee, std::uint32_t network) {
    const auto checked = inspect_payment_request(request, network);
    const auto& intent = checked.intent;
    if (request.mode != PaymentRequestMode::multi_owner || checked.txid != expected_txid ||
        intent.recipient != recipient || intent.amount != amount || intent.fee != fee ||
        (request.transaction.outputs.size() == 2 && request.transaction.outputs[1].owner != change_owner))
        throw Error("payment request does not match reviewed transaction, recipient, amount, fee or change owner");
    if (wallets.empty() || wallets.size() > 256 || is_zero(change_owner))
        throw Error("invalid multi-owner signing key set or change owner");
    bool has_change = false;
    for (const auto& wallet : wallets) if (wallet.owner() == change_owner) has_change = true;
    if (!has_change) throw Error("payment change owner is not a locally trusted key");
    return sign_selected_payment(request.transaction, checked.prevouts, wallets);
}
} // namespace cupid
