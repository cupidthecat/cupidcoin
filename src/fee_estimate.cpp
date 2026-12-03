// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/fee_estimate.hpp"
#include "cupid/node.hpp"
#include <algorithm>
#include <limits>

namespace cupid {
namespace {
constexpr std::uint64_t bytes_per_kb = 1000;
constexpr std::uint64_t max_integer = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t length_prefix = 4;
// Version/network, kind, lock height, coinbase height/nonce, both counts.
constexpr std::size_t transaction_base = 4 + 4 + 1 + 8 + 8 + 8 + 4 + 4;
constexpr std::size_t input_bytes = Hash{}.size() + 4 + 4 +
    length_prefix + PUBLIC_KEY_BYTES + length_prefix + SIGNATURE_BYTES;
constexpr std::size_t output_bytes = 8 + 2 + Hash{}.size();

void add_checked(std::uint64_t& sum, std::uint64_t value) {
    if (value > max_integer - sum) throw Error("Fee observation total overflow");
    sum += value;
}

// ceil(value * scale / divisor). Split value first so the whole numerator
// need not fit in a machine word. Check both products before evaluating them.
std::uint64_t scaled_ceil(std::uint64_t value, std::uint64_t scale, std::uint64_t divisor,
                          std::uint64_t limit) {
    if (divisor == 0 || scale == 0) throw Error("Invalid fee arithmetic scale");
    const auto whole = value / divisor;
    const auto remainder = value % divisor;
    if (whole > limit / scale || remainder > max_integer / scale)
        throw Error("Fee arithmetic exceeds the supported range");
    const auto base = whole * scale;
    const auto product = remainder * scale;
    const auto fractional = product / divisor + (product % divisor != 0 ? 1 : 0);
    if (fractional > limit - base) throw Error("Fee arithmetic exceeds the supported range");
    return base + fractional;
}

/** Only parent outputs consumed by this block are necessary to replay its
 * transaction validation. Historical membership is supplied by the selected
 * Chain, not inferred from this sparse view.
 */
class SpentCoinView final : public CoinView {
public:
    explicit SpentCoinView(const Utxos& spent) : spent_(spent) {}
    std::optional<Coin> coin(const OutPoint& point) const override {
        const auto found = spent_.find(point);
        return found == spent_.end() ? std::nullopt : std::optional<Coin>(found->second);
    }
    bool contains_transaction(const Hash&) const override { return false; }
    bool empty() const override { return spent_.empty(); }
private:
    const Utxos& spent_;
};

void scan_block(const Node& node, const Block& block, const Hash& id, FeeObservation& result) {
    const auto& chain = node.chain();
    const auto& entry = chain.entry(id);
    const auto undo = chain.delta(id);
    const auto& delta = *undo;
    if (block_id(block.header) != id || block.header.height == 0 ||
        block.header.height != entry.header.height)
        throw Error("Fee observation block identity mismatch");
    // External coins must predate this block. Intra-block creations and
    // spends cancel from the delta; the consensus overlay reconstructs them.
    for (const auto& [point, coin] : delta.spent) {
        if (coin.height >= block.header.height || delta.transaction_ids.contains(point.txid) ||
            (chain.disk_selected() ? node.transaction_status(point.txid).status != TransactionStatus::confirmed
                                   : !chain.ledger().transaction_ids.contains(point.txid)))
            throw Error("Fee observation has inconsistent external prevout");
    }
    const SpentCoinView parent(delta.spent);
    // Replay the same consensus validator, including signatures that commit
    // prevout amounts and owners. Reproducing the complete net delta detects
    // missing, unused or altered undo/creation records. Historical chain
    // membership and body identity still rely on the loaded selected index.
    const auto reconstructed = validate_block_delta(block,
        chain.validation_ancestry(block.header.previous), parent, chain.params(), block.header.timestamp);
    if (reconstructed != delta) throw Error("Fee observation block and ledger delta disagree");

    if (block.transactions.size() == 1) return;
    std::uint64_t external_inputs = 0, retained_outputs = 0;
    for (const auto& [point, coin] : delta.spent) {
        (void)point;
        add_checked(external_inputs, coin.output.amount);
    }
    for (const auto& [point, coin] : delta.created) {
        (void)point;
        if (!coin.coinbase) add_checked(retained_outputs, coin.output.amount);
    }
    // Summing every regular fee cancels each same-block output once as an
    // output and once as an input. Coinbase outputs are never part of the sum.
    if (retained_outputs > external_inputs || external_inputs - retained_outputs > MAX_MONEY)
        throw Error("Fee observation block fee exceeds the money range");
    add_checked(result.total_fee, external_inputs - retained_outputs);
    for (std::size_t i = 1; i < block.transactions.size(); ++i) {
        const auto size = encode_transaction(block.transactions[i]).size();
        add_checked(result.total_bytes, size + length_prefix);
        add_checked(result.transactions, 1);
    }
    add_checked(result.sample_blocks, 1);
}
} // namespace

FeeObservation observe_fee_rate(const Node& node, std::uint64_t blocks,
                               std::optional<Hash> expected_tip) {
    if (blocks == 0 || blocks > MAX_FEE_OBSERVATION_BLOCKS)
        throw Error("Fee observation requires a block count in 1..16");
    const auto& chain = node.chain();
    FeeObservation result;
    result.tip = chain.tip();
    result.tip_height = chain.tip_header().height;
    if (expected_tip && *expected_tip != result.tip)
        throw Error("Fee observation tip changed; repeat the query");
    result.scanned_blocks = std::min(blocks, result.tip_height);
    for (std::uint64_t offset = 0; offset < result.scanned_blocks; ++offset) {
        const auto id = chain.active_id(result.tip_height - offset);
        scan_block(node, node.block(id), id, result);
    }
    if (result.transactions == 0) return result;
    result.rate_per_kb = scaled_ceil(result.total_fee, bytes_per_kb, result.total_bytes, max_integer);
    result.status = result.transactions < MIN_FEE_OBSERVATION_TRANSACTIONS ||
        result.sample_blocks < MIN_FEE_OBSERVATION_SAMPLE_BLOCKS
        ? FeeObservationStatus::low_sample : FeeObservationStatus::observed;
    return result;
}

FeeQuote quote_fee(std::size_t inputs, std::size_t outputs, Amount rate_per_kb) {
    if (inputs == 0 || inputs > MAX_INPUTS || outputs == 0 || outputs > MAX_OUTPUTS)
        throw Error("Fee quote requires valid nonzero input and output counts");
    static_assert(MAX_INPUTS <= (std::numeric_limits<std::size_t>::max() - transaction_base) / input_bytes);
    static_assert(MAX_OUTPUTS <= (std::numeric_limits<std::size_t>::max() -
        transaction_base - MAX_INPUTS * input_bytes - length_prefix) / output_bytes);
    const auto size = transaction_base + inputs * input_bytes + outputs * output_bytes;
    if (size > MAX_TX_BYTES) throw Error("Fee quote transaction exceeds the size limit");
    const auto framed = size + length_prefix;
    return {framed, scaled_ceil(rate_per_kb, framed, bytes_per_kb, MAX_MONEY)};
}
} // namespace cupid
