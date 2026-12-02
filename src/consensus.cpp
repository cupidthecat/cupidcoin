// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"
#include "cupid/crypto.hpp"

#include <limits>
#include <utility>

namespace cupid {
namespace {
void add_amount(Amount& total, Amount value) {
    if (value > MAX_MONEY || total > MAX_MONEY - value) {
        throw Error("monetary value exceeds MAX_MONEY");
    }
    total += value;
}

Amount output_total(const std::vector<TxOutput>& outputs) {
    Amount total = 0;
    for (const auto& output : outputs) {
        if (output.amount == 0 || output.scheme != ML_DSA_65 || is_zero(output.owner)) {
            throw Error("invalid output amount, signature scheme, or owner");
        }
        add_amount(total, output.amount);
    }
    return total;
}

void check_shape(const Transaction& tx, const ConsensusParams& params) {
    if (tx.version != 1 || tx.network != params.network) {
        throw Error("unsupported transaction version or wrong network");
    }
    if (tx.inputs.size() > MAX_INPUTS || tx.outputs.size() > MAX_OUTPUTS) {
        throw Error("transaction input or output limit exceeded");
    }
    if (tx.coinbase) {
        if (!tx.inputs.empty() || tx.lock_height != 0) {
            throw Error("coinbase has inputs or a lock height");
        }
    } else {
        if (tx.inputs.empty() || tx.outputs.empty()) {
            throw Error("regular transaction requires inputs and outputs");
        }
        if (tx.coinbase_height != 0 || tx.coinbase_nonce != 0) {
            throw Error("regular transaction has coinbase fields");
        }
    }
    output_total(tx.outputs);
    for (const auto& input : tx.inputs) {
        if (input.sequence != 0xffffffffU) {
            throw Error("sequence semantics are unsupported in version 1");
        }
        if (input.public_key.size() != PUBLIC_KEY_BYTES ||
            input.signature.size() != SIGNATURE_BYTES) {
            throw Error("invalid ML-DSA-65 public key or signature length");
        }
    }
}

void add_outputs(const Transaction& tx, const Hash& id, Ledger& ledger,
                 std::uint64_t height) {
    if (!ledger.transaction_ids.insert(id).second) {
        throw Error("transaction identifier already exists in chain history");
    }
    for (std::size_t index = 0; index < tx.outputs.size(); ++index) {
        const OutPoint point{id, static_cast<std::uint32_t>(index)};
        if (!ledger.coins.emplace(point, Coin{tx.outputs[index], height, tx.coinbase}).second) {
            throw Error("transaction would overwrite an unspent output");
        }
    }
}
} // namespace

Amount subsidy(std::uint64_t height, const ConsensusParams& params) {
    if (params.halving_interval == 0) throw Error("halving interval must be positive");
    if (height == 0) return 0;
    const auto halvings = height / params.halving_interval;
    if (halvings >= 64) return 0;
    const Amount reward = (50 * COIN) >> halvings;
    if (reward > MAX_MONEY) throw Error("subsidy exceeds MAX_MONEY");
    return reward;
}

Amount apply_transaction(const Transaction& tx, Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params) {
    check_shape(tx, params);
    if (tx.coinbase) throw Error("coinbase is only valid inside a block");
    if (tx.lock_height > height) throw Error("transaction lock height has not been reached");
    if (encode_transaction(tx).size() > MAX_TX_BYTES) throw Error("transaction is too large");
    const auto id = transaction_id(tx);
    if (ledger.transaction_ids.contains(id)) {
        throw Error("transaction identifier already exists in chain history");
    }

    std::set<OutPoint> spent;
    std::vector<TxOutput> prevouts;
    prevouts.reserve(tx.inputs.size());
    Amount value_in = 0;
    for (const auto& input : tx.inputs) {
        if (!spent.insert(input.previous).second) throw Error("duplicate transaction input");
        const auto coin = ledger.coins.find(input.previous);
        if (coin == ledger.coins.end()) throw Error("transaction input is missing or spent");
        if (coin->second.height > height) throw Error("input comes from a future block");
        if (coin->second.coinbase &&
            height - coin->second.height < params.coinbase_maturity) {
            throw Error("coinbase output has not matured");
        }
        const auto& output = coin->second.output;
        if (output.amount == 0 || output.scheme != ML_DSA_65 || is_zero(output.owner)) {
            throw Error("invalid previous output");
        }
        add_amount(value_in, output.amount);
        prevouts.push_back(output);
    }
    const auto value_out = output_total(tx.outputs);
    if (value_out > value_in) throw Error("transaction spends more than its inputs");

    // All referenced values and owners are committed by every input signature.
    for (std::size_t index = 0; index < tx.inputs.size(); ++index) {
        const auto& input = tx.inputs[index];
        if (key_commitment(input.public_key) != prevouts[index].owner) {
            throw Error("public key does not own the previous output");
        }
        if (!verify_signature(input.public_key, input.signature,
                              signing_message(tx, index, prevouts))) {
            throw Error("invalid transaction signature");
        }
    }

    // The caller's view changes only after every check and insertion succeeds.
    Ledger updated = ledger;
    for (const auto& point : spent) updated.coins.erase(point);
    add_outputs(tx, id, updated, height);
    ledger = std::move(updated);
    return value_in - value_out;
}

Ledger validate_block(const Block& block, const std::vector<BlockHeader>& ancestry,
                      const Ledger& parent, const ConsensusParams& params,
                      std::uint64_t now) {
    if (ancestry.empty()) {
        if (!parent.coins.empty() || !parent.transaction_ids.empty() ||
            encode_block(block) != encode_block(genesis_block(params))) {
            throw Error("block is not the configured genesis");
        }
        return {};
    }
    const auto& previous = ancestry.back();
    if (previous.height == std::numeric_limits<std::uint64_t>::max()) {
        throw Error("block height overflow");
    }
    const auto height = previous.height + 1;
    if (block.header.version != 1 || block.header.network != params.network) {
        throw Error("unsupported block version or wrong network");
    }
    if (block.header.height != height || block.header.previous != block_id(previous)) {
        throw Error("block height or parent does not match ancestry");
    }
    if (block.header.bits != required_bits(ancestry, params) ||
        !valid_proof(block.header, params)) {
        throw Error("invalid block proof of work or required difficulty");
    }
    if (block.header.timestamp <= median_time(ancestry)) {
        throw Error("block timestamp does not exceed median time");
    }
    if (block.header.timestamp > now &&
        block.header.timestamp - now > params.max_future_seconds) {
        throw Error("block timestamp is too far in the future");
    }
    if (block.transactions.empty() || block.transactions.size() > MAX_BLOCK_TXS ||
        !block.transactions.front().coinbase) {
        throw Error("block requires a first coinbase and a bounded transaction count");
    }

    std::size_t bytes = encode_header(block.header).size() + 4;
    std::size_t signatures = 0;
    std::set<Hash> identifiers;
    for (std::size_t index = 0; index < block.transactions.size(); ++index) {
        const auto& tx = block.transactions[index];
        check_shape(tx, params);
        if (index != 0 && tx.coinbase) throw Error("multiple or misplaced coinbase");
        if (tx.inputs.size() > MAX_BLOCK_SIGNATURES - signatures) {
            throw Error("block signature limit exceeded");
        }
        signatures += tx.inputs.size();
        const auto transaction_bytes = encode_transaction(tx).size();
        if (transaction_bytes > MAX_TX_BYTES ||
            transaction_bytes + 4 > MAX_BLOCK_BYTES - bytes) {
            throw Error("block or transaction byte limit exceeded");
        }
        bytes += transaction_bytes + 4;
        const auto id = transaction_id(tx);
        if (!identifiers.insert(id).second || parent.transaction_ids.contains(id)) {
            throw Error("duplicate transaction identifier in block or chain history");
        }
    }
    if (block.header.merkle != merkle_root(block.transactions)) {
        throw Error("block transaction commitment mismatch");
    }
    const auto& coinbase = block.transactions.front();
    if (coinbase.coinbase_height != height) throw Error("coinbase height mismatch");

    Ledger updated = parent;
    Amount fees = 0;
    for (std::size_t index = 1; index < block.transactions.size(); ++index) {
        add_amount(fees, apply_transaction(block.transactions[index], updated, height, params));
    }
    Amount maximum_reward = subsidy(height, params);
    add_amount(maximum_reward, fees);
    if (output_total(coinbase.outputs) > maximum_reward) {
        throw Error("coinbase exceeds subsidy and transaction fees");
    }
    // Empty coinbase outputs are permitted, including after the subsidy ends.
    add_outputs(coinbase, transaction_id(coinbase), updated, height);
    return updated;
}
} // namespace cupid
