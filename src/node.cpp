// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include <algorithm>
#include <limits>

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

Node::Node(std::filesystem::path directory, ConsensusParams params)
    : directory_(std::move(directory)), chain_(params),
      log_(directory_, chain_.tip(), params.network) {
    log_.replay([this](const Block& block) {
        chain_.add(block, std::max(unix_time(), block.header.timestamp));
    });
    load_pending();
}

std::set<OutPoint> Node::reserved_inputs() const {
    std::set<OutPoint> result;
    for (const auto& tx : pending_)
        for (const auto& input : tx.inputs) result.insert(input.previous);
    return result;
}

std::vector<Transaction> Node::filter_pending(const std::vector<Transaction>& candidates) const {
    std::vector<Transaction> result;
    std::set<OutPoint> reserved;
    std::set<Hash> ids;
    std::size_t bytes = 4;
    for (const auto& tx : candidates) {
        if (result.size() == MAX_MEMPOOL_TXS) break;
        try {
            const auto id = transaction_id(tx);
            if (ids.contains(id)) continue;
            bool conflict = false;
            for (const auto& input : tx.inputs)
                if (reserved.contains(input.previous)) conflict = true;
            if (conflict) continue;
            // Policy accepts confirmed inputs only; unconfirmed chains are not
            // needed for the first regtest node and are rejected consistently.
            auto view = chain_.ledger();
            apply_transaction(tx, view, next_height(chain_), chain_.params());
            const auto size = encode_transaction(tx).size() + 4;
            if (size > MAX_MEMPOOL_BYTES - bytes) continue;
            bytes += size;
            ids.insert(id);
            for (const auto& input : tx.inputs) reserved.insert(input.previous);
            result.push_back(tx);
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
    pending_=filter_pending(candidates);
}

ChainChange Node::accept_block(const Block& block, std::uint64_t now) {
    auto change = chain_.add(block, now, [this](const Block& valid) { log_.append(valid); });
    if (change.tip_changed) {
        auto candidates = pending_;
        candidates.insert(candidates.end(), change.disconnected.begin(), change.disconnected.end());
        pending_ = filter_pending(candidates);
        try { save_pending(pending_); }
        catch (const Error& e) {
            throw Error(std::string("block was saved, but mempool persistence failed: ") + e.what());
        }
    }
    return change;
}

Hash Node::submit(const Transaction& tx) {
    const auto id = transaction_id(tx);
    auto view = chain_.ledger();
    apply_transaction(tx, view, next_height(chain_), chain_.params());
    for (const auto& pending : pending_)
        if (transaction_id(pending) == id) return id;
    const auto reserved = reserved_inputs();
    for (const auto& input : tx.inputs)
        if (reserved.contains(input.previous)) throw Error("input already reserved by a pending transaction");
    if (pending_.size() >= MAX_MEMPOOL_TXS) throw Error("mempool transaction limit reached");
    auto candidate = pending_;
    candidate.push_back(tx);
    save_pending(candidate);
    pending_ = std::move(candidate);
    return id;
}

Block Node::mine(const Hash& reward_owner, std::uint64_t now) {
    if (is_zero(reward_owner)) throw Error("reward owner must be nonzero");
    const auto height = next_height(chain_);
    const auto headers = chain_.ancestry(chain_.tip());
    const auto median = median_time(headers);
    if (median == std::numeric_limits<std::uint64_t>::max()) throw Error("timestamp exhausted");
    Block block;
    block.header.network = chain_.params().network;
    block.header.previous = chain_.tip();
    block.header.height = height;
    block.header.timestamp = std::max(now, median + 1);
    block.header.bits = required_bits(headers, chain_.params());
    Transaction reward;
    reward.network = chain_.params().network;
    reward.coinbase = true;
    reward.coinbase_height = height;
    block.transactions.push_back(reward);
    auto view = chain_.ledger();
    Amount fees = 0;
    std::size_t bytes = 512;
    std::size_t signatures = 0;
    for (const auto& tx : pending_) {
        const auto size = encode_transaction(tx).size() + 4;
        if (size > MAX_BLOCK_BYTES - bytes || tx.inputs.size() > MAX_BLOCK_SIGNATURES - signatures)
            continue;
        const auto fee = apply_transaction(tx, view, height, chain_.params());
        if (fee > MAX_MONEY - fees) throw Error("block fees exceed money range");
        fees += fee;
        bytes += size;
        signatures += tx.inputs.size();
        block.transactions.push_back(tx);
    }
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
    auto view = chain_.ledger();
    apply_transaction(tx, view, height, chain_.params());
    return tx;
}
} // namespace cupid
