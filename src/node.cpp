// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "cupid/fee_estimate.hpp"
#include <algorithm>
#include <limits>
#include <numeric>
#include <type_traits>
#include <utility>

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

void check_preparation_deadline(const PaymentPreparationLimits& budget) {
    if (budget.deadline && std::chrono::steady_clock::now() >= *budget.deadline)
        throw Error("payment preparation work deadline exceeded");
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
            for (const auto& input : state.transactions[i].inputs)
                state.reserved.erase(input.previous);
            state.transactions.erase(state.transactions.begin() + static_cast<std::ptrdiff_t>(i));
            state.scores.erase(state.scores.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    state.transactions.push_back(tx);
    state.scores.push_back(incoming);
    for (const auto& input : tx.inputs) state.reserved.insert(input.previous);
    state.bytes = bytes + incoming.bytes;
    return true;
}

void Node::reconsider_pending(PendingState& result, std::span<const Transaction> candidates,
                              const CoinView& view, std::uint64_t selected_height) const {
    if (selected_height == std::numeric_limits<std::uint64_t>::max()) return;
    const auto height = selected_height + 1;
    for (const auto& tx : candidates) {
        if (tx.coinbase) continue;
        const auto id = transaction_id(tx);
        if (std::any_of(result.scores.begin(), result.scores.end(),
                        [&](const auto& score) { return score.id == id; })) continue;
        if (std::any_of(tx.inputs.begin(), tx.inputs.end(), [&](const TxInput& input) {
                return result.reserved.contains(input.previous);
            })) continue;
        Amount fee;
        try {
            fee = check_transaction(tx, view, height, chain_.params());
        } catch (const ConsensusViolation&) {
            // A new tip can spend an input or make a reward immature again.
            continue;
        }
        (void)admit_pending(result, tx, id, fee);
    }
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
    std::vector<std::span<const Byte>> records;
    records.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto length = get32(cursor);
        if (length > MAX_TX_BYTES || length > cursor.size())
            throw Error("invalid mempool transaction length");
        records.push_back(cursor.first(length));
        cursor = cursor.subspan(length);
    }
    if (!cursor.empty()) throw Error("trailing mempool bytes");
    if (records.empty()) return;
    PendingState restored;
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        for (const auto record : records) {
            const auto tx = decode_transaction(record);
            reconsider_pending(restored, std::span(&tx, 1), view, chain_.tip_header().height);
        }
    });
    if (restored.transactions.size() != count) save_pending(restored.transactions);
    pending_ = std::move(restored);
}

ChainChange Node::accept_block(const Block& block, std::uint64_t now) {
    chainstate_.require_usable();
    static_assert(std::is_nothrow_move_assignable_v<PendingState>);
    PendingState prepared_pending;
    auto change = chainstate_.accept_block(chain_, block, now,
        [this, &prepared_pending](const ChainUpdate& update) {
            if (update.tip_changed) {
                reconsider_pending(prepared_pending, pending_.transactions,
                                   update.selected_view, update.selected_height);
                // Preserve ancestor-to-tip priority. Only admitted transactions
                // need to survive the lifetime of their disconnected body.
                for (auto it = update.disconnect.rbegin(); it != update.disconnect.rend(); ++it) {
                    const auto disconnected = this->block(*it);
                    reconsider_pending(prepared_pending, disconnected.transactions,
                                       update.selected_view, update.selected_height);
                }
            }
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

const Transaction* Node::pending_transaction(const Hash& id) const {
    chainstate_.require_usable();
    for (std::size_t i = 0; i < pending_.scores.size(); ++i)
        if (pending_.scores[i].id == id) return &pending_.transactions[i];
    return nullptr;
}

TransactionObservation Node::transaction_status(const Hash& id) const {
    chainstate_.require_usable();
    if (is_zero(id)) throw Error("Transaction status requires a nonzero transaction ID");
    auto status = TransactionStatus::unknown;
    if (chain_.ledger().transaction_ids.contains(id)) status = TransactionStatus::confirmed;
    else if (pending_transaction(id)) status = TransactionStatus::pending;
    return {chain_.tip(), chain_.tip_header().height, status};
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
    for (const auto& input : tx.inputs)
        if (pending_.reserved.contains(input.previous)) throw Error("input already reserved by a pending transaction");
    auto candidate = pending_;
    if (!admit_pending(candidate, tx, id, fee)) throw Error("mempool limit or insufficient fee rate");
    save_pending(candidate.transactions);
    pending_ = std::move(candidate);
    return id;
}

Block Node::mining_template(const Hash& reward_owner, std::uint64_t now) const {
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
    return block;
}

Block Node::mine(const Hash& reward_owner, std::uint64_t now) {
    auto block = mining_template(reward_owner, now);
    mine_header(block.header, chain_.params());
    accept_block(block, now);
    return block;
}

Amount Node::balance(const Hash& owner, bool mature_only) const {
    const auto funds = balances(owner);
    return mature_only ? funds.mature_next_block : funds.confirmed;
}

WalletBalance Node::balances(const Hash& owner) const {
    chainstate_.require_usable();
    WalletBalance result;
    const auto height = next_height(chain_);
    chainstate_.for_owner_coins(chain_, owner, [&](const OutPoint&, const Coin& coin) {
        if (coin.height >= height) throw CoinViewError("owner coin height exceeds selected tip");
        if (coin.output.amount > MAX_MONEY - result.confirmed) throw Error("balance exceeds money range");
        result.confirmed += coin.output.amount;
        if (!coin.coinbase || height - coin.height >= chain_.params().coinbase_maturity)
            result.mature_next_block += coin.output.amount;
    });
    return result;
}

Node::PaymentSelection Node::select_payment(const WatchOwners& owners, const Hash& change_owner,
                                            const Hash& recipient, Amount amount, Amount fee) const {
    if (!owners.contains(change_owner)) throw Error("invalid payment change owner");
    bool sent = false;
    return select_payment([&]() -> std::optional<WatchOwners> {
        if (std::exchange(sent, true)) return std::nullopt;
        return owners;
    }, change_owner, recipient, amount, fee);
}

Node::PaymentSelection Node::select_payment(const PaymentOwnerPages& next, const Hash& change_owner,
                                            const Hash& recipient, Amount amount, Amount fee,
                                            const PaymentPreparationLimits& budget,
                                            std::optional<Amount> rate_per_kb) const {
    chainstate_.require_usable();
    if (amount == 0 || amount > MAX_MONEY || fee > MAX_MONEY - amount || is_zero(recipient) ||
        is_zero(change_owner) || !next)
        throw Error("invalid payment amount, fee or recipient");
    PaymentSelection selection;
    auto& tx = selection.transaction;
    tx.network = chain_.params().network;
    const auto height = next_height(chain_);
    const auto tip = chain_.tip();
    // A rate payment may have either one or two outputs. Reject an
    // unaffordable quote without overflowing, even for a hostile rate.
    const auto rate_target = [&](std::size_t inputs, std::size_t outputs) -> std::optional<Amount> {
        static_assert(MAX_MONEY <= std::numeric_limits<Amount>::max() / 1000);
        const auto bytes = quote_fee(inputs, outputs, 0).bytes;
        if (*rate_per_kb > (MAX_MONEY - amount) * 1000 / bytes) return std::nullopt;
        return amount + quote_fee(inputs, outputs, *rate_per_kb).fee;
    };
    const auto single_target = rate_per_kb ? rate_target(1, 1) : std::optional<Amount>(amount + fee);
    if (!single_target) throw Error("payment fee rate exceeds money range");
    const Amount target = *single_target;
    const auto single_change_target = rate_per_kb ? rate_target(1, 2) : std::nullopt;
    struct Candidate { OutPoint point; Coin coin; };
    const auto preferred = [target, rate_per_kb](const Candidate& left, const Candidate& right) {
        const auto a = left.coin.output.amount;
        const auto b = right.coin.output.amount;
        if (a == b) return left.point < right.point;
        if (!rate_per_kb && a >= target && b >= target) return a < b;
        return a > b;
    };
    // A single sufficient coin wins. Otherwise the k largest values cover
    // at least as much as any other k inputs for the same explicit fee.
    std::vector<Candidate> candidates;
    std::optional<Candidate> exact;
    std::optional<Candidate> single_change;
    bool found_change = false;
    std::size_t owner_count = 0;
    std::size_t visited = 0;
    check_preparation_deadline(budget);
    while (const auto page = next()) {
        if (chain().tip() != tip) throw Error("payment selection tip changed");
        if (page->values().size() > MAX_PAYMENT_OWNER_STREAM - owner_count)
            throw Error("payment owner stream exceeds supported limit");
        owner_count += page->values().size();
        found_change = found_change || page->contains(change_owner);
        for (const auto& owner : page->values()) {
            check_preparation_deadline(budget);
            chainstate_.visit_owner_coins_while(chain_, owner, [&](const OutPoint& point, const Coin& coin) {
                check_preparation_deadline(budget);
                if (visited == budget.coin_rows) throw Error("payment preparation coin-row budget exceeded");
                ++visited;
                if (coin.height >= height) throw CoinViewError("owner coin height exceeds selected tip");
                if (pending_.reserved.contains(point) ||
                    (coin.coinbase && height - coin.height < chain_.params().coinbase_maturity)) return true;
                Candidate candidate{point, coin};
                // The first exact coin in an owner's range wins within that range.
                // Compare exact candidates across all owners by outpoint.
                if (coin.output.amount == target) {
                    candidates.clear();
                    if (!exact || point < exact->point) exact = candidate;
                    return false;
                }
                if (exact) return true;
                if (rate_per_kb && single_change_target && coin.output.amount > *single_change_target) {
                    if (!single_change || coin.output.amount < single_change->coin.output.amount ||
                        (coin.output.amount == single_change->coin.output.amount && point < single_change->point))
                        single_change = candidate;
                    candidates.clear();
                    return true;
                }
                if (single_change) return true;
                // Pages need not be disjoint. A duplicate already discarded from
                // the heap cannot outrank its current worst member.
                if (owner_count > page->values().size() &&
                    std::any_of(candidates.begin(), candidates.end(),
                                [&](const Candidate& retained) { return retained.point == point; }))
                    return true;
                if (candidates.size() == MAX_INPUTS) {
                    if (!preferred(candidate, candidates.front())) return true;
                    std::pop_heap(candidates.begin(), candidates.end(), preferred);
                    candidates.pop_back();
                }
                candidates.push_back(candidate);
                std::push_heap(candidates.begin(), candidates.end(), preferred);
                return true;
            });
        }
    }
    check_preparation_deadline(budget);
    if (chain().tip() != tip) throw Error("payment selection tip changed");
    if (!found_change) throw Error("payment change owner is absent from owner stream");
    if (exact) candidates.assign(1, *exact);
    else if (single_change) candidates.assign(1, *single_change);
    else std::sort_heap(candidates.begin(), candidates.end(), preferred);
    Amount total = 0;
    std::optional<Amount> selected_target;
    for (const auto& [outpoint, coin] : candidates) {
        const auto& output = coin.output;
        if (output.amount > MAX_MONEY - total) throw Error("selected inputs exceed money range");
        total += output.amount;
        tx.inputs.push_back({outpoint, 0xffffffffU, {}, {}});
        selection.coins.push_back(coin);
        if (rate_per_kb) {
            const auto no_change = rate_target(tx.inputs.size(), 1);
            if (!no_change) break;
            if (total == *no_change) {
                selected_target = no_change;
                break;
            }
            const auto with_change = rate_target(tx.inputs.size(), 2);
            if (with_change && total > *with_change) {
                selected_target = with_change;
                break;
            }
        } else if (total >= target) {
            selected_target = target;
            break;
        }
    }
    if (!selected_target) {
        if (rate_per_kb) throw Error("no exact fee-rate payment found within the mature, unreserved input budget");
        throw Error("insufficient mature, unreserved funds");
    }
    tx.outputs.push_back({amount, ML_DSA_65, recipient});
    if (total > *selected_target) tx.outputs.push_back({total - *selected_target, ML_DSA_65, change_owner});
    return selection;
}

PaymentRequest Node::prepare_payment(const Hash& owner, const Hash& recipient, Amount amount, Amount fee) const {
    if (chain_.params().network != REGTEST_NETWORK) throw Error("offline payment format is regtest only");
    return prepare_selected_payment(select_payment(WatchOwners(std::span(&owner, 1)), owner, recipient, amount, fee),
                                    PaymentRequestMode::single_owner);
}

PaymentRequest Node::prepare_payment(const WatchOwners& owners, const Hash& change_owner,
                                     const Hash& recipient, Amount amount, Amount fee) const {
    if (!supported_test_network(chain_.params().network)) throw Error("unsupported offline payment network");
    return prepare_selected_payment(select_payment(owners, change_owner, recipient, amount, fee),
                                    PaymentRequestMode::multi_owner);
}

PaymentRequest Node::prepare_payment_batches(const PaymentOwnerPages& next, const Hash& change_owner,
                                             const Hash& recipient, Amount amount, Amount fee) const {
    return prepare_payment_batches(next, change_owner, recipient, amount, fee, {});
}

PaymentRequest Node::prepare_payment_batches(const PaymentOwnerPages& next, const Hash& change_owner,
                                             const Hash& recipient, Amount amount, Amount fee,
                                             const PaymentPreparationLimits& budget) const {
    if (!supported_test_network(chain().params().network)) throw Error("unsupported offline payment network");
    return prepare_selected_payment(select_payment(next, change_owner, recipient, amount, fee, budget),
                                    PaymentRequestMode::multi_owner, budget);
}

PaymentRequest Node::prepare_payment_batches_at_rate(const PaymentOwnerPages& next, const Hash& change_owner,
        const Hash& recipient, Amount amount, Amount rate_per_kb, const PaymentPreparationLimits& budget) const {
    if (!supported_test_network(chain().params().network)) throw Error("unsupported offline payment network");
    auto request = prepare_selected_payment(select_payment(next, change_owner, recipient, amount, 0, budget,
                                             rate_per_kb), PaymentRequestMode::multi_owner, budget);
    const auto checked = inspect_payment_request(request, chain_.params().network);
    if (checked.intent.fee != quote_fee(request.transaction.inputs.size(),
                                        request.transaction.outputs.size(), rate_per_kb).fee)
        throw Error("prepared payment fee differs from rate quote");
    check_preparation_deadline(budget);
    return request;
}

PaymentRequest Node::prepare_selected_payment(PaymentSelection selection, PaymentRequestMode mode,
                                               const PaymentPreparationLimits& budget) const {
    PaymentRequest request{std::move(selection.transaction), {}, mode};
    // Use the indexed creation heights of the selected coins, not a historical
    // full-chain scan. Read at most one body per distinct selected height.
    std::map<std::uint64_t, std::set<Hash>> needed;
    for (std::size_t i = 0; i < request.transaction.inputs.size(); ++i)
        needed[selection.coins[i].height].insert(request.transaction.inputs[i].previous.txid);
    if (needed.size() > budget.parent_blocks)
        throw Error("payment preparation parent-block budget exceeded");
    std::map<Hash, Transaction> parents;
    for (const auto& [height, ids] : needed) {
        check_preparation_deadline(budget);
        const auto body = block(chain_.active_id(height));
        check_preparation_deadline(budget);
        for (const auto& tx : body.transactions) {
            check_preparation_deadline(budget);
            const auto id = transaction_id(tx);
            if (!ids.contains(id)) continue;
            Transaction parent{tx.version, tx.network, tx.coinbase, tx.lock_height,
                               tx.coinbase_height, tx.coinbase_nonce, {}, tx.outputs};
            parent.inputs.reserve(tx.inputs.size());
            for (const auto& input : tx.inputs)
                parent.inputs.push_back({input.previous, input.sequence, {}, {}});
            if (!parents.emplace(id, std::move(parent)).second)
                throw CoinViewError("duplicate selected payment parent");
        }
    }
    std::map<Hash, std::size_t> included;
    for (std::size_t i = 0; i < request.transaction.inputs.size(); ++i) {
        const auto& point = request.transaction.inputs[i].previous;
        auto found = included.find(point.txid);
        if (found == included.end()) {
            auto parent = parents.find(point.txid);
            if (parent == parents.end()) throw CoinViewError("selected payment parent missing from stored block");
            found = included.emplace(point.txid, request.parents.size()).first;
            request.parents.push_back(std::move(parent->second));
        }
        const auto& parent = request.parents[found->second];
        const auto& coin = selection.coins[i];
        if (point.index >= parent.outputs.size() || parent.outputs[point.index] != coin.output ||
            parent.coinbase != coin.coinbase)
            throw CoinViewError("selected coin differs from stored payment parent");
    }
    (void)inspect_payment_request(request, chain_.params().network);
    check_preparation_deadline(budget);
    return request;
}

Transaction Node::payment(const KeyPair& wallet, const Hash& recipient, Amount amount, Amount fee) const {
    return payment(std::span(&wallet, 1), wallet.owner(), recipient, amount, fee);
}

Transaction Node::payment(std::span<const KeyPair> wallets, const Hash& change_owner,
                          const Hash& recipient, Amount amount, Amount fee) const {
    if (wallets.empty() || wallets.size() > MAX_WATCH_OWNERS) throw Error("invalid payment owner count");
    std::vector<Hash> commitments;
    commitments.reserve(wallets.size());
    for (const auto& wallet : wallets) commitments.push_back(wallet.owner());
    auto selection = select_payment(WatchOwners(commitments), change_owner, recipient, amount, fee);
    std::vector<TxOutput> prevouts;
    prevouts.reserve(selection.coins.size());
    for (const auto& coin : selection.coins) prevouts.push_back(coin.output);
    auto tx = sign_selected_payment(std::move(selection.transaction), prevouts, wallets);
    validate_payment(tx);
    return tx;
}

void Node::validate_payment(const Transaction& tx) const {
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        check_transaction(tx, view, next_height(chain_), chain_.params());
    });
}
} // namespace cupid
