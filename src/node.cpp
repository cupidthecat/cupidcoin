// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include <algorithm>
#include <limits>
#include <numeric>
#include <type_traits>

namespace cupid {
namespace {
void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i=0;i<4;++i) bytes.push_back(static_cast<Byte>(value >> (8*i)));
}
std::uint32_t get32(std::span<const Byte>& bytes) {
    if (bytes.size() < 4) throw Error("truncated mempool file");
    std::uint32_t value=0;
    for (unsigned i=0;i<4;++i) value |= std::uint32_t{bytes[i]} << (8*i);
    bytes=bytes.subspan(4);
    return value;
}
std::uint64_t next_height(const Chain& chain) {
    if (chain.tip_header().height == std::numeric_limits<std::uint64_t>::max())
        throw Error("block height exhausted");
    return chain.tip_header().height + 1;
}
}

Node::Node(std::filesystem::path directory, ConsensusParams params, ChainstateMode mode,
           MempoolLimits limits)
    : directory_(std::move(directory)), chain_(params),
      log_(directory_, chain_.tip(), params.network), chainstate_(directory_, params), limits_(limits) {
    if (limits_.max_transactions == 0 || limits_.max_transactions > MAX_MEMPOOL_TXS ||
        limits_.max_bytes < 4 || limits_.max_bytes > MAX_MEMPOOL_BYTES)
        throw Error("invalid mempool policy limits");
    chainstate_.load(chain_, log_, mode);
    load_pending();
}

Block Node::block(const Hash& id) const {
    chainstate_.require_usable();
    if (!chain_.contains(id)) throw Error("unknown block hash");
    if (id == chain_.genesis_id()) return genesis_block(chain_.params());
    return chainstate_.read_block(id, chain_.entry(id).body_hash);
}

void Node::verify() const {
    chainstate_.require_usable();
    Chain verified(chain_.params());
    for (const auto& id : chain_.arrival_order()) {
        const auto block = this->block(id);
        verified.add(block, std::max(unix_time(), block.header.timestamp));
        const auto& original = chain_.entry(id);
        const auto& checked = verified.entry(id);
        if (encode_header(original.header) != encode_header(checked.header) ||
            original.body_hash != checked.body_hash ||
            original.work != checked.work || original.delta != checked.delta)
            throw Error("cached side-branch work or ledger delta differs from full validation");
    }
    if (verified.tip() != chain_.tip() || verified.work() != chain_.work() ||
        verified.ledger() != chain_.ledger())
        throw Error("cached chainstate differs from full validation");
}

std::set<OutPoint> Node::reserved_inputs(const PendingState& state) {
    std::set<OutPoint> result;
    for (const auto& tx : state.transactions)
        for (const auto& input : tx.inputs) result.insert(input.previous);
    return result;
}

std::set<OutPoint> Node::reserved_inputs() const { return reserved_inputs(pending_); }

bool Node::higher_fee_rate(const PendingScore& left, const PendingScore& right) {
    // Compare exact rational rates without overflowing Amount when multiplying a fee by a size.
    // The remainder products are bounded by (MAX_TX_BYTES + 4)^2.
    static_assert(MAX_TX_BYTES + 4 <= std::numeric_limits<Amount>::max() / (MAX_TX_BYTES + 4));
    const auto a = static_cast<Amount>(left.bytes);
    const auto b = static_cast<Amount>(right.bytes);
    const auto whole_left = left.fee / a;
    const auto whole_right = right.fee / b;
    if (whole_left != whole_right) return whole_left > whole_right;
    return (left.fee % a) * b > (right.fee % b) * a;
}

bool Node::admit_pending(PendingState& state, const Transaction& tx, const Hash& id, Amount fee) const {
    const PendingScore incoming{id, fee, encode_transaction(tx).size() + 4};
    if (incoming.bytes > limits_.max_bytes - 4) return false;
    auto count = state.transactions.size();
    auto bytes = state.bytes;
    const auto fits = [&] {
        return count < limits_.max_transactions && incoming.bytes <= limits_.max_bytes - bytes;
    };
    if (!fits()) {
        std::vector<std::size_t> order(count);
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            if (higher_fee_rate(state.scores[b], state.scores[a])) return true;
            if (higher_fee_rate(state.scores[a], state.scores[b])) return false;
            return a > b; // Among equal rates, retain the earlier arrival.
        });
        std::vector<bool> evict(count, false);
        for (const auto index : order) {
            if (!higher_fee_rate(incoming, state.scores[index])) return false;
            evict[index] = true;
            bytes -= state.scores[index].bytes;
            --count;
            if (fits()) break;
        }
        if (!fits()) return false;
        for (std::size_t i = evict.size(); i-- > 0;) {
            if (!evict[i]) continue;
            state.transactions.erase(state.transactions.begin() + static_cast<std::ptrdiff_t>(i));
            state.scores.erase(state.scores.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    state.transactions.push_back(tx);
    state.scores.push_back(incoming);
    state.bytes = bytes + incoming.bytes;
    return true;
}

Node::PendingState Node::filter_pending(const std::vector<Transaction>& candidates, const CoinView& view,
                                       std::uint64_t selected_height) const {
    PendingState result;
    if (selected_height == std::numeric_limits<std::uint64_t>::max()) return result;
    const auto height = selected_height + 1;
    for (const auto& tx : candidates) {
        try {
            const auto id = transaction_id(tx);
            if (std::any_of(result.scores.begin(), result.scores.end(),
                            [&](const auto& score) { return score.id == id; })) continue;
            const auto reserved = reserved_inputs(result);
            bool conflict = false;
            for (const auto& input : tx.inputs)
                if (reserved.contains(input.previous)) conflict = true;
            if (conflict) continue;
            // Only confirmed inputs are eligible for this policy.
            const auto fee = check_transaction(tx, view, height, chain_.params());
            (void)admit_pending(result, tx, id, fee);
        } catch (const CoinViewError&) {
            // A failed lookup does not establish that a pending payment is invalid.
            throw;
        } catch (const Error&) {
            // A new tip can spend an input or make a reward immature again.
        }
    }
    return result;
}

void Node::save_pending(const std::vector<Transaction>& transactions) const {
    Bytes data;
    put32(data, static_cast<std::uint32_t>(transactions.size()));
    for (const auto& tx : transactions) {
        const auto encoded = encode_transaction(tx);
        put32(data, static_cast<std::uint32_t>(encoded.size()));
        data.insert(data.end(), encoded.begin(), encoded.end());
    }
    if (data.size() > MAX_MEMPOOL_BYTES) throw Error("mempool byte limit exceeded");
    write_file_atomic(directory_ / "mempool.dat", data);
}

void Node::load_pending() {
    const auto file = directory_ / "mempool.dat";
    if (!std::filesystem::exists(file)) return;
    const auto data = read_file(file, MAX_MEMPOOL_BYTES);
    std::span<const Byte> cursor(data);
    const auto count = get32(cursor);
    if (count > MAX_MEMPOOL_TXS) throw Error("mempool count limit exceeded");
    std::vector<Transaction> candidates;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto length = get32(cursor);
        if (length > MAX_TX_BYTES || length > cursor.size())
            throw Error("invalid mempool transaction length");
        candidates.push_back(decode_transaction(cursor.first(length)));
        cursor=cursor.subspan(length);
    }
    if (!cursor.empty()) throw Error("trailing mempool bytes");
    pending_ = filter_pending(candidates, LedgerCoinView(chain_.ledger()), chain_.tip_header().height);
    if (pending_.transactions.size() != candidates.size()) save_pending(pending_.transactions);
}

ChainChange Node::accept_block(const Block& block, std::uint64_t now) {
    chainstate_.require_usable();
    static_assert(std::is_nothrow_move_assignable_v<PendingState>);
    PendingState prepared_pending;
    auto change = chain_.add_persistent(block, now,
        [this, &prepared_pending](const ChainUpdate& update) {
            if (update.tip_changed) {
                // Preserve pending priority, then recover the old branch in
                // ancestor-to-tip order. Reads and allocations precede commit.
                // This temporary list can still grow with a deep reorganization.
                auto candidates = pending_.transactions;
                for (auto it = update.disconnect.rbegin(); it != update.disconnect.rend(); ++it) {
                    auto disconnected = this->block(*it);
                    for (auto& tx : disconnected.transactions)
                        if (!tx.coinbase) candidates.push_back(std::move(tx));
                }
                prepared_pending = filter_pending(candidates, update.selected_view, update.selected_height);
            }
            chainstate_.commit(chain_, update);
        });
    if (change.tip_changed) {
        // Both Chain and policy state were prepared before durability. Publishing
        // this state cannot allocate; its separate file is written afterward.
        pending_ = std::move(prepared_pending);
        try { save_pending(pending_.transactions); }
        catch (const Error& e) {
            throw Error(std::string("block was saved, but mempool persistence failed: ") + e.what());
        }
    }
    return change;
}

Hash Node::submit(const Transaction& tx) {
    chainstate_.require_usable();
    const auto id = transaction_id(tx);
    Amount fee = 0;
    chainstate_.with_coin_view(chain_.tip(), [&](const CoinView& view) {
        fee = check_transaction(tx, view, next_height(chain_), chain_.params());
    });
    // A failed read or snapshot cleanup must precede every pending-state change.
    for (const auto& score : pending_.scores)
        if (score.id == id) return id;
    const auto reserved = reserved_inputs();
    for (const auto& input : tx.inputs)
        if (reserved.contains(input.previous)) throw Error("input already reserved by a pending transaction");
    auto candidate = pending_;
    if (!admit_pending(candidate, tx, id, fee)) throw Error("mempool limit or insufficient fee rate");
    save_pending(candidate.transactions);
    pending_ = std::move(candidate);
    return id;
}

Block Node::mine(const Hash& reward_owner, std::uint64_t now) {
    chainstate_.require_usable();
    if (is_zero(reward_owner)) throw Error("reward owner must be nonzero");
    const auto parent = chain_.tip();
    const auto height = next_height(chain_);
    const auto headers = chain_.validation_ancestry(parent);
    const auto median = median_time(headers);
    if (median == std::numeric_limits<std::uint64_t>::max()) throw Error("timestamp exhausted");
    Block block;
    block.header.network = chain_.params().network;
    block.header.previous = parent;
    block.header.height = height;
    block.header.timestamp = std::max(now, median + 1);
    block.header.bits = required_bits(headers, chain_.params());
    Transaction reward;
    reward.network = chain_.params().network;
    reward.coinbase = true;
    reward.coinbase_height = height;
    block.transactions.push_back(reward);
    Amount fees = 0;
    chainstate_.with_coin_view(parent, [&](const CoinView& view) {
        // Derive mining order and fees from validated transactions in one snapshot.
        std::vector<PendingScore> scores;
        scores.reserve(pending_.transactions.size());
        for (const auto& tx : pending_.transactions) {
            const auto fee = check_transaction(tx, view, height, chain_.params());
            scores.push_back({transaction_id(tx), fee, encode_transaction(tx).size() + 4});
        }
        std::vector<std::size_t> order(scores.size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return higher_fee_rate(scores[a], scores[b]);
        });
        // Pending policy permits only confirmed inputs. These sets track conflicts
        // between selected transactions without materializing a resulting ledger.
        std::set<OutPoint> selected_inputs;
        std::set<Hash> selected_ids;
        std::size_t bytes = 512;
        std::size_t signatures = 0;
        for (const auto index : order) {
            if (block.transactions.size() >= MAX_BLOCK_TXS) break;
            const auto& tx = pending_.transactions[index];
            const auto& score = scores[index];
            if (score.bytes > MAX_BLOCK_BYTES - bytes ||
                tx.inputs.size() > MAX_BLOCK_SIGNATURES - signatures) continue;
            if (!selected_ids.insert(score.id).second)
                throw Error("duplicate transaction selected for mining");
            for (const auto& input : tx.inputs)
                if (!selected_inputs.insert(input.previous).second)
                    throw Error("mining transactions spend the same input");
            if (score.fee > MAX_MONEY - fees) throw Error("block fees exceed money range");
            fees += score.fee;
            bytes += score.bytes;
            signatures += tx.inputs.size();
            block.transactions.push_back(tx);
        }
    });
    // Snapshot cleanup must finish before proof of work or persistent acceptance.
    const auto reward_amount = subsidy(height, chain_.params());
    if (fees > MAX_MONEY - reward_amount) throw Error("reward exceeds money range");
    if (reward_amount + fees != 0)
        block.transactions.front().outputs.push_back({reward_amount + fees, ML_DSA_65, reward_owner});
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain_.params());
    accept_block(block, now);
    return block;
}

Amount Node::balance(const Hash& owner, bool mature_only) const {
    chainstate_.require_usable();
    Amount result = 0;
    const auto height = next_height(chain_);
    for (const auto& [outpoint, coin] : chain_.ledger().coins) {
        (void)outpoint;
        if (coin.output.owner != owner) continue;
        if (mature_only && coin.coinbase && height - coin.height < chain_.params().coinbase_maturity)
            continue;
        if (coin.output.amount > MAX_MONEY - result) throw Error("balance exceeds money range");
        result += coin.output.amount;
    }
    return result;
}

Transaction Node::payment(const KeyPair& wallet, const Hash& recipient, Amount amount, Amount fee) const {
    chainstate_.require_usable();
    if (amount == 0 || amount > MAX_MONEY || fee > MAX_MONEY - amount || is_zero(recipient))
        throw Error("invalid payment amount, fee or recipient");
    Transaction tx;
    tx.network = chain_.params().network;
    const auto owner = wallet.owner();
    const auto public_key = wallet.public_key();
    const auto reserved = reserved_inputs();
    const auto height = next_height(chain_);
    std::vector<TxOutput> prevouts;
    Amount total = 0;
    for (const auto& [outpoint, coin] : chain_.ledger().coins) {
        if (coin.output.owner != owner || reserved.contains(outpoint)) continue;
        if (coin.coinbase && height - coin.height < chain_.params().coinbase_maturity) continue;
        if (tx.inputs.size() == MAX_INPUTS) break;
        if (coin.output.amount > MAX_MONEY - total) throw Error("selected inputs exceed money range");
        total += coin.output.amount;
        tx.inputs.push_back({outpoint, 0xffffffffU, public_key, {}});
        prevouts.push_back(coin.output);
        if (total >= amount + fee) break;
    }
    if (total < amount + fee) throw Error("insufficient mature, unreserved funds");
    tx.outputs.push_back({amount, ML_DSA_65, recipient});
    if (total > amount + fee) tx.outputs.push_back({total - amount - fee, ML_DSA_65, owner});
    for (std::size_t i = 0; i < tx.inputs.size(); ++i)
        tx.inputs[i].signature = wallet.sign(signing_message(tx, i, prevouts));
    check_transaction(tx, chain_.ledger(), height, chain_.params());
    return tx;
}
} // namespace cupid
