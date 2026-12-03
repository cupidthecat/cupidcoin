// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"
#include "cupid/crypto.hpp"

#include <limits>
#include <utility>

namespace cupid {
namespace {
void add_amount(Amount& total, Amount value) {
    if (value > MAX_MONEY || total > MAX_MONEY - value) {
        throw ConsensusViolation("monetary value exceeds MAX_MONEY");
    }
    total += value;
}

Amount output_total(const std::vector<TxOutput>& outputs) {
    Amount total = 0;
    for (const auto& output : outputs) {
        if (output.amount == 0 || output.scheme != ML_DSA_65 || is_zero(output.owner)) {
            throw ConsensusViolation("invalid output amount, signature scheme, or owner");
        }
        add_amount(total, output.amount);
    }
    return total;
}

void check_shape(const Transaction& tx, const ConsensusParams& params) {
    if (tx.version != 1 || tx.network != params.network) {
        throw ConsensusViolation("unsupported transaction version or wrong network");
    }
    if (tx.inputs.size() > MAX_INPUTS || tx.outputs.size() > MAX_OUTPUTS) {
        throw ConsensusViolation("transaction input or output limit exceeded");
    }
    if (tx.coinbase) {
        if (!tx.inputs.empty() || tx.lock_height != 0) {
            throw ConsensusViolation("coinbase has inputs or a lock height");
        }
    } else {
        if (tx.inputs.empty() || tx.outputs.empty()) {
            throw ConsensusViolation("regular transaction requires inputs and outputs");
        }
        if (tx.coinbase_height != 0 || tx.coinbase_nonce != 0) {
            throw ConsensusViolation("regular transaction has coinbase fields");
        }
    }
    output_total(tx.outputs);
    for (const auto& input : tx.inputs) {
        if (input.sequence != 0xffffffffU) {
            throw ConsensusViolation("sequence semantics are unsupported in version 1");
        }
        if (input.public_key.size() != PUBLIC_KEY_BYTES ||
            input.signature.size() != SIGNATURE_BYTES) {
            throw ConsensusViolation("invalid ML-DSA-65 public key or signature length");
        }
    }
}

/** The optional delta contains preceding transactions. Future outputs and the
 * current coinbase are unavailable until they have been validated and staged.
 */
class CoinOverlay {
public:
    explicit CoinOverlay(const CoinView& parent, const LedgerDelta* delta = nullptr)
        : parent_(parent), delta_(delta) {}
    std::optional<Coin> coin(const OutPoint& point) const {
        if (delta_) {
            const auto created = delta_->created.find(point);
            if (created != delta_->created.end()) return created->second;
            if (delta_->spent.contains(point)) return std::nullopt;
        }
        return parent_.coin(point);
    }
    bool contains_transaction(const Hash& id) const {
        return (delta_ && delta_->transaction_ids.contains(id)) || parent_.contains_transaction(id);
    }
private:
    const CoinView& parent_;
    const LedgerDelta* delta_;
};

// Allocate every new map and set node before modifying the caller's view.
Ledger prepare_outputs(const Transaction& tx, const Hash& id, const CoinOverlay& ledger,
                       std::uint64_t height, const Utxos& spent = {}) {
    if (ledger.contains_transaction(id)) {
        throw ConsensusViolation("transaction identifier already exists in chain history");
    }
    Ledger prepared;
    prepared.transaction_ids.insert(id);
    for (std::size_t index = 0; index < tx.outputs.size(); ++index) {
        const OutPoint point{id, static_cast<std::uint32_t>(index)};
        if (ledger.coin(point) && !spent.contains(point)) {
            throw ConsensusViolation("transaction would overwrite an unspent output");
        }
        prepared.coins.emplace(point, Coin{tx.outputs[index], height, tx.coinbase});
    }
    return prepared;
}

void install_outputs(Ledger& ledger, Ledger& prepared) {
    ledger.coins.merge(prepared.coins);
    ledger.transaction_ids.merge(prepared.transaction_ids);
}

struct PreparedTransaction {
    Amount fee;
    Utxos spent;
    Ledger outputs;
};

PreparedTransaction prepare_transaction(const Transaction& tx, const CoinOverlay& ledger,
                                        std::uint64_t height, const ConsensusParams& params) {
    check_shape(tx, params);
    if (tx.coinbase) throw ConsensusViolation("coinbase is only valid inside a block");
    if (tx.lock_height > height) throw ConsensusViolation("transaction lock height has not been reached");
    if (encode_transaction(tx).size() > MAX_TX_BYTES) throw ConsensusViolation("transaction is too large");
    const auto id = transaction_id(tx);
    if (ledger.contains_transaction(id)) {
        throw ConsensusViolation("transaction identifier already exists in chain history");
    }

    Utxos spent;
    std::vector<TxOutput> prevouts;
    prevouts.reserve(tx.inputs.size());
    Amount value_in = 0;
    for (const auto& input : tx.inputs) {
        if (spent.contains(input.previous)) throw ConsensusViolation("duplicate transaction input");
        const auto coin = ledger.coin(input.previous);
        if (!coin) throw ConsensusViolation("transaction input is missing or spent");
        if (coin->height > height) throw ConsensusViolation("input comes from a future block");
        if (coin->coinbase &&
            height - coin->height < params.coinbase_maturity) {
            throw ConsensusViolation("coinbase output has not matured");
        }
        const auto& output = coin->output;
        if (output.amount == 0 || output.scheme != ML_DSA_65 || is_zero(output.owner)) {
            throw Error("invalid previous output");
        }
        add_amount(value_in, output.amount);
        prevouts.push_back(output);
        spent.emplace(input.previous, *coin);
    }
    const auto value_out = output_total(tx.outputs);
    if (value_out > value_in) throw ConsensusViolation("transaction spends more than its inputs");

    // All referenced values and owners are committed by every input signature.
    for_each_signing_message(tx, prevouts, [&](std::size_t index, std::span<const Byte> message) {
        const auto& input = tx.inputs[index];
        if (key_commitment(input.public_key) != prevouts[index].owner) {
            throw ConsensusViolation("public key does not own the previous output");
        }
        if (!verify_signature(input.public_key, input.signature, message)) {
            throw ConsensusViolation("invalid transaction signature");
        }
    });

    auto outputs = prepare_outputs(tx, id, ledger, height, spent);
    return {value_in - value_out, std::move(spent), std::move(outputs)};
}

void stage_outputs(LedgerDelta& delta, Ledger& outputs) {
    delta.created.merge(outputs.coins);
    delta.transaction_ids.merge(outputs.transaction_ids);
    if (!outputs.coins.empty() || !outputs.transaction_ids.empty())
        throw Error("validated block outputs conflict with staged state");
}

void stage_transaction(LedgerDelta& delta, PreparedTransaction& prepared) {
    // Retain the exact input values used for signature verification. Same-block
    // creations cancel here; remaining map nodes become owned parent undo coins.
    for (auto it = prepared.spent.begin(); it != prepared.spent.end();) {
        if (delta.created.erase(it->first) != 0) it = prepared.spent.erase(it);
        else ++it;
    }
    delta.spent.merge(prepared.spent);
    if (!prepared.spent.empty()) throw Error("validated block input conflicts with staged state");
    stage_outputs(delta, prepared.outputs);
}
} // namespace

std::optional<Coin> LedgerCoinView::coin(const OutPoint& point) const {
    const auto existing = ledger_.coins.find(point);
    if (existing == ledger_.coins.end()) return std::nullopt;
    return existing->second;
}

bool LedgerCoinView::contains_transaction(const Hash& id) const {
    return ledger_.transaction_ids.contains(id);
}

bool LedgerCoinView::empty() const {
    return ledger_.coins.empty() && ledger_.transaction_ids.empty();
}

Amount subsidy(std::uint64_t height, const ConsensusParams& params) {
    if (params.halving_interval == 0) throw Error("halving interval must be positive");
    if (height == 0) return 0;
    const auto halvings = height / params.halving_interval;
    if (halvings >= 64) return 0;
    const Amount reward = INITIAL_SUBSIDY >> halvings;
    if (reward > MAX_MONEY) throw Error("subsidy exceeds MAX_MONEY");
    return reward;
}

Amount check_transaction(const Transaction& tx, const CoinView& view, std::uint64_t height,
                         const ConsensusParams& params) {
    return prepare_transaction(tx, CoinOverlay{view}, height, params).fee;
}

Amount check_transaction(const Transaction& tx, const Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params) {
    const LedgerCoinView view(ledger);
    return check_transaction(tx, view, height, params);
}

Amount apply_transaction(const Transaction& tx, Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params) {
    const LedgerCoinView view(ledger);
    auto prepared = prepare_transaction(tx, CoinOverlay{view}, height, params);
    // All validation and allocation succeeded. Erase and node transfer use
    // the existing nonthrowing value comparisons and require no allocations.
    for (const auto& [point, coin] : prepared.spent) {
        (void)coin;
        ledger.coins.erase(point);
    }
    install_outputs(ledger, prepared.outputs);
    return prepared.fee;
}

void validate_header(const BlockHeader& header, const std::vector<BlockHeader>& ancestry,
                     const ConsensusParams& params, std::uint64_t now) {
    if (ancestry.empty()) throw Error("non-genesis header requires ancestry");
    const auto& previous = ancestry.back();
    if (previous.height == std::numeric_limits<std::uint64_t>::max()) {
        throw Error("block height overflow");
    }
    const auto height = previous.height + 1;
    if (header.version != 1 || header.network != params.network) {
        throw ConsensusViolation("unsupported block version or wrong network");
    }
    if (header.height != height || header.previous != block_id(previous)) {
        throw ConsensusViolation("block height or parent does not match ancestry");
    }
    if (header.bits != required_bits(ancestry, params) || !valid_proof(header, params)) {
        throw ConsensusViolation("invalid block proof of work or required difficulty");
    }
    if (header.timestamp <= median_time(ancestry)) {
        throw ConsensusViolation("block timestamp does not exceed median time");
    }
    if (header.timestamp > now && header.timestamp - now > params.max_future_seconds) {
        throw ConsensusViolation("block timestamp is too far in the future");
    }
}

LedgerDelta validate_block_delta(const Block& block, const std::vector<BlockHeader>& ancestry,
                                const CoinView& parent, const ConsensusParams& params,
                                std::uint64_t now) {
    if (ancestry.empty()) {
        if (!parent.empty() ||
            encode_block(block) != encode_block(genesis_block(params))) {
            throw Error("block is not the configured genesis");
        }
        return {};
    }
    validate_header(block.header, ancestry, params, now);
    const auto height = block.header.height;
    if (block.transactions.empty() || block.transactions.size() > MAX_BLOCK_TXS ||
        !block.transactions.front().coinbase) {
        throw ConsensusViolation("block requires a first coinbase and a bounded transaction count");
    }

    std::size_t bytes = encode_header(block.header).size() + 4;
    std::size_t signatures = 0;
    std::set<Hash> identifiers;
    for (std::size_t index = 0; index < block.transactions.size(); ++index) {
        const auto& tx = block.transactions[index];
        check_shape(tx, params);
        if (index != 0 && tx.coinbase) throw ConsensusViolation("multiple or misplaced coinbase");
        if (tx.inputs.size() > MAX_BLOCK_SIGNATURES - signatures) {
            throw ConsensusViolation("block signature limit exceeded");
        }
        signatures += tx.inputs.size();
        const auto transaction_bytes = encode_transaction(tx).size();
        if (transaction_bytes > MAX_TX_BYTES ||
            transaction_bytes + 4 > MAX_BLOCK_BYTES - bytes) {
            throw ConsensusViolation("block or transaction byte limit exceeded");
        }
        bytes += transaction_bytes + 4;
        const auto id = transaction_id(tx);
        if (!identifiers.insert(id).second || parent.contains_transaction(id)) {
            throw ConsensusViolation("duplicate transaction identifier in block or chain history");
        }
    }
    if (block.header.merkle != merkle_root(block.transactions)) {
        throw ConsensusViolation("block transaction commitment mismatch");
    }
    const auto& coinbase = block.transactions.front();
    if (coinbase.coinbase_height != height) throw ConsensusViolation("coinbase height mismatch");

    LedgerDelta delta;
    const CoinOverlay updated(parent, &delta);
    Amount fees = 0;
    for (std::size_t index = 1; index < block.transactions.size(); ++index) {
        auto prepared = prepare_transaction(block.transactions[index], updated, height, params);
        add_amount(fees, prepared.fee);
        stage_transaction(delta, prepared);
    }
    Amount maximum_reward = subsidy(height, params);
    add_amount(maximum_reward, fees);
    if (output_total(coinbase.outputs) > maximum_reward) {
        throw ConsensusViolation("coinbase exceeds subsidy and transaction fees");
    }
    // Empty coinbase outputs are permitted, including after the subsidy ends.
    auto outputs = prepare_outputs(coinbase, transaction_id(coinbase), updated, height);
    stage_outputs(delta, outputs);
    return delta;
}

LedgerDelta validate_block_delta(const Block& block, const std::vector<BlockHeader>& ancestry,
                                const Ledger& parent, const ConsensusParams& params,
                                std::uint64_t now) {
    const LedgerCoinView view(parent);
    return validate_block_delta(block, ancestry, view, params, now);
}

Ledger validate_block(const Block& block, const std::vector<BlockHeader>& ancestry,
                      const Ledger& parent, const ConsensusParams& params,
                      std::uint64_t now) {
    auto delta = validate_block_delta(block, ancestry, parent, params, now);
    Ledger result = parent;
    for (const auto& [point, coin] : delta.spent) {
        (void)coin;
        result.coins.erase(point);
    }
    result.coins.merge(delta.created);
    result.transaction_ids.merge(delta.transaction_ids);
    return result;
}
} // namespace cupid
